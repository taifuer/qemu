/*
 * Multifd device state migration
 *
 * Copyright (C) 2024,2025 Oracle and/or its affiliates.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/lockable.h"
#include "qemu/main-loop.h"
#include "qemu/queue.h"
#include "block/thread-pool.h"
#include "migration.h"
#include "migration/misc.h"
#include "multifd.h"
#include "options.h"

typedef struct MultiFDDeviceStateWaiter {
    QTAILQ_ENTRY(MultiFDDeviceStateWaiter) next;
} MultiFDDeviceStateWaiter;

static struct {
    QemuMutex queue_job_mutex;
    QemuCond queue_job_cond;
    QTAILQ_HEAD(, MultiFDDeviceStateWaiter) waiters;

    MultiFDSendData *send_data;

    ThreadPool *threads;
    bool threads_abort;
} *multifd_send_device_state;

void multifd_device_state_send_setup(void)
{
    assert(!multifd_send_device_state);
    multifd_send_device_state = g_malloc(sizeof(*multifd_send_device_state));

    qemu_mutex_init(&multifd_send_device_state->queue_job_mutex);
    qemu_cond_init(&multifd_send_device_state->queue_job_cond);
    QTAILQ_INIT(&multifd_send_device_state->waiters);

    multifd_send_device_state->send_data = multifd_send_data_alloc();

    multifd_send_device_state->threads = thread_pool_new();
    multifd_send_device_state->threads_abort = false;
}

void multifd_device_state_send_cleanup(void)
{
    g_clear_pointer(&multifd_send_device_state->threads, thread_pool_free);
    g_clear_pointer(&multifd_send_device_state->send_data,
                    multifd_send_data_free);

    assert(QTAILQ_EMPTY(&multifd_send_device_state->waiters));
    qemu_cond_destroy(&multifd_send_device_state->queue_job_cond);
    qemu_mutex_destroy(&multifd_send_device_state->queue_job_mutex);

    g_clear_pointer(&multifd_send_device_state, g_free);
}

void multifd_send_data_clear_device_state(MultiFDDeviceState_t *device_state)
{
    /* An accepted job left at teardown has not completed transmission. */
    multifd_device_state_send_complete(device_state, -ECANCELED);
    g_clear_pointer(&device_state->idstr, g_free);
    memset(device_state, 0, sizeof(*device_state));
}

void multifd_device_state_send_complete(MultiFDDeviceState_t *device_state,
                                       int status)
{
    MultiFDDeviceStateDone done = device_state->done;
    void *opaque = device_state->opaque;

    device_state->done = NULL;
    device_state->opaque = NULL;
    if (done) {
        done(opaque, status);
    }
}

static void multifd_device_state_fill_packet(MultiFDSendParams *p)
{
    MultiFDDeviceState_t *device_state = &p->data->u.device_state;
    MultiFDPacketDeviceState_t *packet = p->packet_device_state;

    packet->hdr.flags = cpu_to_be32(p->flags);
    strncpy(packet->idstr, device_state->idstr, sizeof(packet->idstr) - 1);
    packet->idstr[sizeof(packet->idstr) - 1] = 0;
    packet->instance_id = cpu_to_be32(device_state->instance_id);
    packet->next_packet_size = cpu_to_be32(p->next_packet_size);
}

static void multifd_prepare_header_device_state(MultiFDSendParams *p)
{
    p->iov[0].iov_len = sizeof(*p->packet_device_state);
    p->iov[0].iov_base = p->packet_device_state;
    p->iovs_num++;
}

void multifd_device_state_send_prepare(MultiFDSendParams *p)
{
    MultiFDDeviceState_t *device_state = &p->data->u.device_state;

    assert(multifd_payload_device_state(p->data));

    multifd_prepare_header_device_state(p);

    assert(!(p->flags & MULTIFD_FLAG_SYNC));

    p->next_packet_size = device_state->buf_len;
    for (unsigned i = 0; i < device_state->niov; i++) {
        p->iov[p->iovs_num++] = device_state->iov[i];
    }

    p->flags |= MULTIFD_FLAG_NOCOMP | MULTIFD_FLAG_DEVICE_STATE;

    multifd_device_state_fill_packet(p);
}

void multifd_device_state_send_wake(void)
{
    QEMU_LOCK_GUARD(&multifd_send_device_state->queue_job_mutex);

    qemu_cond_broadcast(&multifd_send_device_state->queue_job_cond);
}

static bool multifd_queue_device_state_iov_full(const char *idstr,
                                               uint32_t instance_id,
                                               const struct iovec *iov,
                                               unsigned niov,
                                               MultiFDDeviceStateDone done,
                                               void *opaque, bool copy)
{
    MultiFDDeviceStateWaiter waiter;
    MultiFDDeviceState_t *device_state;
    size_t len = 0;
    bool ret;

    assert(!bql_locked());
    if (!niov || niov > 2 || !done) {
        return false;
    }
    for (unsigned i = 0; i < niov; i++) {
        if (iov[i].iov_len > UINT32_MAX - len ||
            (iov[i].iov_len && !iov[i].iov_base)) {
            return false;
        }
        len += iov[i].iov_len;
    }

    /*
     * One waiter per producer, admitted in FIFO order. Do not hold this lock
     * while waiting for a channel: other VFs must be able to join the queue,
     * and completion/abort must be able to wake them.
     */
    qemu_mutex_lock(&multifd_send_device_state->queue_job_mutex);
    QTAILQ_INSERT_TAIL(&multifd_send_device_state->waiters, &waiter, next);
    while (QTAILQ_FIRST(&multifd_send_device_state->waiters) != &waiter &&
           !multifd_device_state_save_thread_should_exit()) {
        qemu_cond_wait(&multifd_send_device_state->queue_job_cond,
                       &multifd_send_device_state->queue_job_mutex);
    }
    if (multifd_device_state_save_thread_should_exit()) {
        QTAILQ_REMOVE(&multifd_send_device_state->waiters, &waiter, next);
        qemu_cond_broadcast(&multifd_send_device_state->queue_job_cond);
        qemu_mutex_unlock(&multifd_send_device_state->queue_job_mutex);
        return false;
    }
    qemu_mutex_unlock(&multifd_send_device_state->queue_job_mutex);

    assert(multifd_payload_empty(multifd_send_device_state->send_data));

    multifd_set_payload_type(multifd_send_device_state->send_data,
                             MULTIFD_PAYLOAD_DEVICE_STATE);
    device_state = &multifd_send_device_state->send_data->u.device_state;
    device_state->idstr = g_strdup(idstr);
    device_state->instance_id = instance_id;
    memcpy(device_state->iov, iov, niov * sizeof(*iov));
    if (copy) {
        /* Keep legacy allocation bounded to the current admitted request. */
        assert(niov == 1);
        opaque = g_memdup2(iov[0].iov_base, len);
        device_state->iov[0].iov_base = opaque;
    }
    device_state->niov = niov;
    device_state->buf_len = len;
    device_state->done = done;
    device_state->opaque = opaque;

    ret = multifd_send(&multifd_send_device_state->send_data);
    if (!ret) {
        /* Rejection leaves all caller-owned payload references intact. */
        if (copy) {
            g_free(opaque);
        }
        device_state->done = NULL;
        device_state->opaque = NULL;
        multifd_send_data_clear(multifd_send_device_state->send_data);
    }

    qemu_mutex_lock(&multifd_send_device_state->queue_job_mutex);
    QTAILQ_REMOVE(&multifd_send_device_state->waiters, &waiter, next);
    qemu_cond_broadcast(&multifd_send_device_state->queue_job_cond);
    qemu_mutex_unlock(&multifd_send_device_state->queue_job_mutex);
    return ret;
}

bool multifd_queue_device_state_iov(const char *idstr, uint32_t instance_id,
                                   const struct iovec *iov, unsigned niov,
                                   MultiFDDeviceStateDone done, void *opaque)
{
    return multifd_queue_device_state_iov_full(idstr, instance_id, iov, niov,
                                              done, opaque, false);
}

static void multifd_device_state_free_copy(void *opaque, int status)
{
    g_free(opaque);
}

bool multifd_queue_device_state(char *idstr, uint32_t instance_id,
                                char *data, size_t len)
{
    struct iovec iov = { .iov_base = data, .iov_len = len };

    return multifd_queue_device_state_iov_full(idstr, instance_id, &iov, 1,
                                              multifd_device_state_free_copy,
                                              NULL, true);
}

bool multifd_device_state_supported(void)
{
    return migrate_multifd() && !migrate_mapped_ram() &&
        migrate_multifd_compression() == MULTIFD_COMPRESSION_NONE;
}

static void multifd_device_state_save_thread_data_free(void *opaque)
{
    SaveCompletePrecopyThreadData *data = opaque;

    g_clear_pointer(&data->idstr, g_free);
    g_free(data);
}

static int multifd_device_state_save_thread(void *opaque)
{
    SaveCompletePrecopyThreadData *data = opaque;
    Error *local_err = NULL;

    if (!data->hdlr(data, &local_err)) {
        /*
         * Can't call abort_device_state_save_threads() here since new
         * save threads could still be in process of being launched
         * (if, for example, the very first save thread launched exited
         * with an error very quickly).
         */

        assert(local_err);

        /*
         * In case of multiple save threads failing which thread error
         * return we end setting is purely arbitrary.
         */
        migrate_error_propagate(migrate_get_current(), local_err);
        /* Abort I/O without preventing the remaining workers from spawning. */
        multifd_send_abort();
    }

    return 0;
}

bool multifd_device_state_save_thread_should_exit(void)
{
    return qatomic_read(&multifd_send_device_state->threads_abort) ||
           multifd_send_should_exit() ||
           migration_has_failed(migrate_get_current());
}

void
multifd_spawn_device_state_save_thread(SaveCompletePrecopyThreadHandler hdlr,
                                       char *idstr, uint32_t instance_id,
                                       void *opaque)
{
    SaveCompletePrecopyThreadData *data;

    assert(multifd_device_state_supported());
    assert(multifd_send_device_state);

    assert(!qatomic_read(&multifd_send_device_state->threads_abort));

    data = g_new(SaveCompletePrecopyThreadData, 1);
    data->hdlr = hdlr;
    data->idstr = g_strdup(idstr);
    data->instance_id = instance_id;
    data->handler_opaque = opaque;

    thread_pool_submit_immediate(multifd_send_device_state->threads,
                                 multifd_device_state_save_thread,
                                 data,
                                 multifd_device_state_save_thread_data_free);
}

void multifd_abort_device_state_save_threads(void)
{
    assert(multifd_device_state_supported());

    qatomic_set(&multifd_send_device_state->threads_abort, true);
    multifd_send_abort();
}

bool multifd_join_device_state_save_threads(void)
{
    MigrationState *s = migrate_get_current();
    bool bql_was_locked = bql_locked();

    assert(multifd_device_state_supported());

    if (bql_was_locked) {
        bql_unlock();
    }
    thread_pool_wait(multifd_send_device_state->threads);
    if (bql_was_locked) {
        bql_lock();
    }

    return !migrate_has_error(s);
}
