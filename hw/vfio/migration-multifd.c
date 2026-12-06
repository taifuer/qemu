/*
 * Multifd VFIO migration
 *
 * Copyright (C) 2024,2025 Oracle and/or its affiliates.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/vfio/vfio-device.h"
#include "migration/misc.h"
#include "migration/options.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/lockable.h"
#include "qemu/main-loop.h"
#include "qemu/target-info.h"
#include "qemu/thread.h"
#include "io/channel-buffer.h"
#include "migration/qemu-file.h"
#include "migration-multifd.h"
#include "migration-multifd-recv.h"
#include "migration-shmem.h"
#include "vfio-migration-internal.h"
#include "trace.h"
#include "vfio-helpers.h"

#define VFIO_DEVICE_STATE_CONFIG_STATE (1)
#define VFIO_DEVICE_STATE_ORDERED_ADMISSION (1U << 1)

#define VFIO_DEVICE_STATE_PACKET_VER_CURRENT (0)

typedef struct VFIODeviceStatePacket {
    uint32_t version;
    uint32_t idx;
    uint32_t flags;
    uint8_t data[0];
} QEMU_PACKED VFIODeviceStatePacket;

bool vfio_load_config_after_iter(VFIODevice *vbasedev)
{
    if (vbasedev->migration_load_config_after_iter == ON_OFF_AUTO_ON) {
        return true;
    } else if (vbasedev->migration_load_config_after_iter == ON_OFF_AUTO_OFF) {
        return false;
    }

    assert(vbasedev->migration_load_config_after_iter == ON_OFF_AUTO_AUTO);

    /*
     * Starting the config load only after all iterables were loaded (during
     * non-iterables loading phase) is required for ARM64 due to this platform
     * VFIO dependency on interrupt controller being loaded first.
     *
     * See commit d329f5032e17 ("vfio: Move the saving of the config space to
     * the right place in VFIO migration").
     */
    return target_base_arm();
}

typedef struct VFIOStateBuffer {
    bool is_present;
    bool direct;
    char *data;
    size_t len;
} VFIOStateBuffer;

/* Charge each entry as well as its payload against the configured budget. */
#define VFIO_STATE_BUFFER_METADATA_SIZE \
    (sizeof(VFIOStateBuffer) + 3 * sizeof(void *))

typedef struct VFIOMultifd {
    bool load_bufs_thread_running;
    bool load_bufs_thread_want_exit;

    bool load_bufs_iter_done;
    QemuCond load_bufs_iter_done_cond;

    /* Only outstanding packets are retained, rather than all past indices. */
    GHashTable *load_bufs;
    VFIOMultifdRecv *recv;
    bool ordering_known;
    bool ordered;
    bool received_packet;
    uint32_t highest_received_idx;
    QemuCond load_bufs_buffer_ready_cond;
    QemuCond load_bufs_thread_finished_cond;
    QemuMutex load_bufs_mutex; /* Lock order: this lock -> BQL */
    uint32_t load_buf_idx;
    uint32_t load_buf_idx_last;
    uint64_t load_buf_queued_pending_buffers_size;
} VFIOMultifd;

static void vfio_state_buffer_clear(gpointer data)
{
    VFIOStateBuffer *lb = data;

    g_free(lb->data);
    g_free(lb);
}

static VFIOStateBuffer *vfio_state_buffers_at(VFIOMultifd *multifd,
                                             uint32_t idx)
{
    return g_hash_table_lookup(multifd->load_bufs, GUINT_TO_POINTER(idx));
}

/* called with load_bufs_mutex locked */
static VFIOStateBuffer *vfio_load_state_buffer_begin(
    VFIODevice *vbasedev, VFIODeviceStatePacket *packet, size_t data_size,
    Error **errp)
{
    VFIOMultifd *multifd = vbasedev->migration->multifd;
    bool ordered = packet->flags & VFIO_DEVICE_STATE_ORDERED_ADMISSION;
    bool config = packet->flags & VFIO_DEVICE_STATE_CONFIG_STATE;
    VFIOStateBuffer *lb;

    if (multifd->load_bufs_thread_want_exit) {
        error_setg(errp, "%s: state buffer reception cancelled",
                   vbasedev->name);
        return NULL;
    }
    if (packet->idx < multifd->load_buf_idx ||
        vfio_state_buffers_at(multifd, packet->idx)) {
        error_setg(errp, "%s: duplicate state buffer %" PRIu32,
                   vbasedev->name, packet->idx);
        return NULL;
    }
    if (multifd->ordering_known && multifd->ordered != ordered) {
        error_setg(errp, "%s: mixed multifd admission modes", vbasedev->name);
        return NULL;
    }
    if ((config && (multifd->load_buf_idx_last != UINT32_MAX ||
                    (multifd->received_packet &&
                     packet->idx <= multifd->highest_received_idx))) ||
        (!config && packet->idx >= multifd->load_buf_idx_last)) {
        error_setg(errp, "%s: invalid final state buffer index %" PRIu32,
                   vbasedev->name, packet->idx);
        return NULL;
    }
    if (VFIO_STATE_BUFFER_METADATA_SIZE >
        vbasedev->migration_max_queued_buffers_size -
        multifd->load_buf_queued_pending_buffers_size ||
        data_size > vbasedev->migration_max_queued_buffers_size -
                    multifd->load_buf_queued_pending_buffers_size -
                    VFIO_STATE_BUFFER_METADATA_SIZE) {
        error_setg(errp,
                   "%s: queuing state buffer %" PRIu32
                   " would exceed the size max of %" PRIu64,
                   vbasedev->name, packet->idx,
                   vbasedev->migration_max_queued_buffers_size);
        return NULL;
    }
    multifd->ordering_known = true;
    multifd->ordered = ordered;
    multifd->highest_received_idx = MAX(multifd->highest_received_idx,
                                       packet->idx);
    multifd->received_packet = true;
    if (config) {
        multifd->load_buf_idx_last = packet->idx;
        vfio_multifd_recv_set_final(multifd->recv, packet->idx);
    }
    multifd->load_buf_queued_pending_buffers_size +=
        (uint64_t)data_size + VFIO_STATE_BUFFER_METADATA_SIZE;
    lb = g_new0(VFIOStateBuffer, 1);
    lb->len = data_size;
    g_hash_table_insert(multifd->load_bufs, GUINT_TO_POINTER(packet->idx), lb);
    return lb;
}

/* Called with load_bufs_mutex locked, after the complete payload arrived. */
static void vfio_load_state_buffer_complete(VFIOMultifd *multifd,
                                            VFIOStateBuffer *lb)
{
    uint32_t old_idx = multifd->load_buf_idx;

    lb->is_present = true;
    /*
     * Direct packets are already committed. Retire their completed prefix here
     * without waiting for the loader thread. The admission window separately
     * bounds metadata if a receiver is preempted after COMMIT but before this
     * notification, when the driver could already have reclaimed the ring.
     */
    while (multifd->load_buf_idx < multifd->load_buf_idx_last) {
        lb = vfio_state_buffers_at(multifd, multifd->load_buf_idx);
        if (!lb || !lb->is_present || !lb->direct) {
            break;
        }
        multifd->load_buf_queued_pending_buffers_size -=
            (uint64_t)lb->len + VFIO_STATE_BUFFER_METADATA_SIZE;
        g_hash_table_remove(multifd->load_bufs,
                            GUINT_TO_POINTER(multifd->load_buf_idx++));
    }
    if (multifd->load_buf_idx != old_idx) {
        vfio_multifd_recv_complete(multifd->recv, multifd->load_buf_idx);
    }
    qemu_cond_signal(&multifd->load_bufs_buffer_ready_cond);
}

static bool vfio_state_packet_decode(VFIODevice *vbasedev,
                                     VFIODeviceStatePacket *packet,
                                     size_t data_size, Error **errp)
{
    if (!vfio_multifd_transfer_enabled(vbasedev) ||
        !vbasedev->migration->multifd) {
        error_setg(errp,
                   "%s: got device state packet but not doing multifd transfer",
                   vbasedev->name);
        return false;
    }

    if (data_size < sizeof(*packet)) {
        error_setg(errp, "%s: packet too short at %zu (min is %zu)",
                   vbasedev->name, data_size, sizeof(*packet));
        return false;
    }

    packet->version = be32_to_cpu(packet->version);
    if (packet->version != VFIO_DEVICE_STATE_PACKET_VER_CURRENT) {
        error_setg(errp, "%s: packet has unknown version %" PRIu32,
                   vbasedev->name, packet->version);
        return false;
    }

    packet->idx = be32_to_cpu(packet->idx);
    packet->flags = be32_to_cpu(packet->flags);

    if (packet->idx == UINT32_MAX) {
        error_setg(errp, "%s: packet index is invalid", vbasedev->name);
        return false;
    }

    if (packet->flags & ~(VFIO_DEVICE_STATE_CONFIG_STATE |
                          VFIO_DEVICE_STATE_ORDERED_ADMISSION)) {
        error_setg(errp, "%s: packet has unknown flags 0x%x",
                   vbasedev->name, packet->flags);
        return false;
    }
    if (data_size == sizeof(*packet) &&
        !(packet->flags & VFIO_DEVICE_STATE_CONFIG_STATE)) {
        error_setg(errp, "%s: empty multifd device data packet",
                   vbasedev->name);
        return false;
    }

    trace_vfio_load_state_device_buffer_incoming(vbasedev->name, packet->idx);

    /*
     * Holding BQL here would violate the lock order and can cause
     * a deadlock once we attempt to lock load_bufs_mutex below.
     */
    assert(!bql_locked());

    return true;
}

bool vfio_multifd_load_state_buffer(void *opaque, char *data, size_t data_size,
                                    Error **errp)
{
    VFIODevice *vbasedev = opaque;
    VFIOMultifd *multifd = vbasedev->migration->multifd;
    VFIODeviceStatePacket *packet = (VFIODeviceStatePacket *)data;
    VFIOStateBuffer *lb;

    if (!vfio_state_packet_decode(vbasedev, packet, data_size, errp)) {
        return false;
    }
    QEMU_LOCK_GUARD(&multifd->load_bufs_mutex);
    lb = vfio_load_state_buffer_begin(vbasedev, packet,
                                      data_size - sizeof(*packet), errp);
    if (!lb) {
        return false;
    }
    lb->data = g_memdup2(packet->data, lb->len);
    vfio_load_state_buffer_complete(multifd, lb);
    return true;
}

bool vfio_multifd_load_state_buffer_channel(void *opaque, QIOChannel *ioc,
                                            size_t len, Error **errp)
{
    VFIODevice *vbasedev = opaque;
    VFIOMultifd *multifd = vbasedev->migration->multifd;
    VFIODeviceStatePacket packet;
    VFIOStateBuffer *lb;
    bool direct;

    if (len < sizeof(packet)) {
        error_setg(errp, "%s: short multifd device packet", vbasedev->name);
        return false;
    }
    if (qio_channel_read_all(ioc, (char *)&packet, sizeof(packet), errp) ||
        !vfio_state_packet_decode(vbasedev, &packet, len, errp)) {
        return false;
    }
    len -= sizeof(packet);
    direct = (packet.flags & VFIO_DEVICE_STATE_ORDERED_ADMISSION) &&
             !(packet.flags & VFIO_DEVICE_STATE_CONFIG_STATE);

    /* Check and bind the mode before an ordered packet can start waiting. */
    WITH_QEMU_LOCK_GUARD(&multifd->load_bufs_mutex) {
        bool ordered = packet.flags & VFIO_DEVICE_STATE_ORDERED_ADMISSION;

        if (multifd->ordering_known && multifd->ordered != ordered) {
            error_setg(errp, "%s: mixed multifd admission modes",
                       vbasedev->name);
            return false;
        }
        multifd->ordering_known = true;
        multifd->ordered = ordered;
    }

    if (direct) {
        /* Setup attaches the shared backend before the switchover marker. */
        if (!vfio_multifd_recv_wait_ready(multifd->recv, packet.idx, errp)) {
            return false;
        }
        direct = vfio_multifd_recv_has_shared(multifd->recv);
    }
    if (direct && !vfio_multifd_recv_wait_window(multifd->recv, packet.idx,
                                               errp)) {
        return false;
    }
    qemu_mutex_lock(&multifd->load_bufs_mutex);
    lb = vfio_load_state_buffer_begin(vbasedev, &packet, len, errp);
    qemu_mutex_unlock(&multifd->load_bufs_mutex);
    if (!lb) {
        return false;
    }
    if (direct) {
        if (!vfio_multifd_recv_read(multifd->recv, packet.idx, ioc,
                                    len, errp)) {
            return false;
        }
    } else {
        /*
         * An unmarked sender may dispatch across an inconsistent SYNC cut.
         * Buffer its complete payload before any index wait. Config packets
         * must also leave their channel free before the main-channel ready
         * gate.
         */
        lb->data = g_malloc(len);
        if (qio_channel_read_all(ioc, lb->data, len, errp)) {
            return false;
        }
    }
    qemu_mutex_lock(&multifd->load_bufs_mutex);
    lb->direct = direct;
    vfio_load_state_buffer_complete(multifd, lb);
    qemu_mutex_unlock(&multifd->load_bufs_mutex);
    return true;
}

static bool vfio_load_bufs_thread_load_config(VFIODevice *vbasedev,
                                              Error **errp)
{
    VFIOMigration *migration = vbasedev->migration;
    VFIOMultifd *multifd = migration->multifd;
    VFIOStateBuffer *lb;
    g_autoptr(QIOChannelBuffer) bioc = NULL;
    g_autoptr(QEMUFile) f_out = NULL, f_in = NULL;
    uint64_t mig_header;
    int ret;

    assert(multifd->load_buf_idx == multifd->load_buf_idx_last);
    lb = vfio_state_buffers_at(multifd, multifd->load_buf_idx);
    assert(lb->is_present);

    bioc = qio_channel_buffer_new(lb->len);
    qio_channel_set_name(QIO_CHANNEL(bioc), "vfio-device-config-load");

    f_out = qemu_file_new_output(QIO_CHANNEL(bioc));
    qemu_put_buffer(f_out, (uint8_t *)lb->data, lb->len);

    ret = qemu_fflush(f_out);
    if (ret) {
        error_setg(errp, "%s: load config state flush failed: %d",
                   vbasedev->name, ret);
        return false;
    }

    qio_channel_io_seek(QIO_CHANNEL(bioc), 0, 0, NULL);
    f_in = qemu_file_new_input(QIO_CHANNEL(bioc));

    mig_header = qemu_get_be64(f_in);
    if (mig_header != VFIO_MIG_FLAG_DEV_CONFIG_STATE) {
        error_setg(errp, "%s: expected FLAG_DEV_CONFIG_STATE but got %" PRIx64,
                   vbasedev->name, mig_header);
        return false;
    }

    bql_lock();
    ret = vfio_load_device_config_state(f_in, vbasedev);
    bql_unlock();

    if (ret < 0) {
        error_setg(errp, "%s: vfio_load_device_config_state() failed: %d",
                   vbasedev->name, ret);
        return false;
    }

    return true;
}

static VFIOStateBuffer *vfio_load_state_buffer_get(VFIOMultifd *multifd)
{
    VFIOStateBuffer *lb = vfio_state_buffers_at(multifd, multifd->load_buf_idx);

    if (!lb || !lb->is_present) {
        return NULL;
    }

    return lb;
}

static bool vfio_load_state_buffer_write(VFIODevice *vbasedev,
                                         VFIOStateBuffer *lb,
                                         Error **errp)
{
    VFIOMigration *migration = vbasedev->migration;
    VFIOMultifd *multifd = migration->multifd;
    g_autofree char *buf = NULL;
    char *buf_cur;
    size_t buf_len;

    if (!lb->len) {
        return true;
    }

    trace_vfio_load_state_device_buffer_load_start(vbasedev->name,
                                                   multifd->load_buf_idx);

    buf = g_steal_pointer(&lb->data);
    buf_cur = buf;
    buf_len = lb->len;
    if (vfio_multifd_recv_has_shared(multifd->recv)) {
        bool ret;

        /* Legacy source packets were buffered to avoid waiting across SYNC. */
        qemu_mutex_unlock(&multifd->load_bufs_mutex);
        ret = vfio_multifd_recv_write(multifd->recv, (uint8_t *)buf, buf_len,
                                      errp);
        qemu_mutex_lock(&multifd->load_bufs_mutex);
        if (!ret) {
            return false;
        }
        multifd->load_buf_queued_pending_buffers_size -= buf_len;
        return true;
    }
    while (buf_len > 0) {
        ssize_t wr_ret;
        int errno_save;

        /*
         * Loading data to the device takes a while,
         * drop the lock during this process.
         */
        qemu_mutex_unlock(&multifd->load_bufs_mutex);
        wr_ret = write(migration->data_fd, buf_cur, buf_len);
        errno_save = errno;
        qemu_mutex_lock(&multifd->load_bufs_mutex);

        if (wr_ret < 0 && errno_save == EINTR) {
            continue;
        }
        if (wr_ret <= 0) {
            error_setg(errp,
                       "%s: writing state buffer %" PRIu32 " failed: %d",
                       vbasedev->name, multifd->load_buf_idx,
                       wr_ret < 0 ? errno_save : EIO);
            return false;
        }

        assert(wr_ret <= buf_len);
        buf_len -= wr_ret;
        buf_cur += wr_ret;

        assert(multifd->load_buf_queued_pending_buffers_size >= wr_ret);
        multifd->load_buf_queued_pending_buffers_size -= wr_ret;
    }

    trace_vfio_load_state_device_buffer_load_end(vbasedev->name,
                                                 multifd->load_buf_idx);

    return true;
}

static bool vfio_load_bufs_thread_want_exit(VFIOMultifd *multifd,
                                            bool *should_quit)
{
    return multifd->load_bufs_thread_want_exit || qatomic_read(should_quit);
}

/*
 * This thread is spawned by vfio_multifd_switchover_start() which gets
 * called upon encountering the switchover point marker in main migration
 * stream.
 *
 * It exits after either:
 * * completing loading the remaining device state and device config, OR:
 * * encountering some error while doing the above, OR:
 * * being forcefully aborted by the migration core by it setting should_quit
 *   or by vfio_load_cleanup_load_bufs_thread() setting
 *   multifd->load_bufs_thread_want_exit.
 */
static bool vfio_load_bufs_thread(void *opaque, bool *should_quit, Error **errp)
{
    VFIODevice *vbasedev = opaque;
    VFIOMigration *migration = vbasedev->migration;
    VFIOMultifd *multifd = migration->multifd;
    bool ret = false;

    trace_vfio_load_bufs_thread_start(vbasedev->name);

    assert(multifd);
    QEMU_LOCK_GUARD(&multifd->load_bufs_mutex);

    assert(multifd->load_bufs_thread_running);

    while (true) {
        VFIOStateBuffer *lb;

        /*
         * Always check cancellation first after the buffer_ready wait below in
         * case that cond was signalled by vfio_load_cleanup_load_bufs_thread().
         */
        if (vfio_load_bufs_thread_want_exit(multifd, should_quit)) {
            error_setg(errp, "operation cancelled");
            goto thread_exit;
        }

        assert(multifd->load_buf_idx <= multifd->load_buf_idx_last);

        lb = vfio_load_state_buffer_get(multifd);
        if (!lb) {
            trace_vfio_load_state_device_buffer_starved(vbasedev->name,
                                                        multifd->load_buf_idx);
            qemu_cond_wait(&multifd->load_bufs_buffer_ready_cond,
                           &multifd->load_bufs_mutex);
            continue;
        }

        if (multifd->load_buf_idx == multifd->load_buf_idx_last) {
            break;
        }

        if (multifd->load_buf_idx == 0) {
            trace_vfio_load_state_device_buffer_start(vbasedev->name);
        }

        if (!vfio_load_state_buffer_write(vbasedev, lb, errp)) {
            goto thread_exit;
        }

        if (multifd->load_buf_idx == multifd->load_buf_idx_last - 1) {
            trace_vfio_load_state_device_buffer_end(vbasedev->name);
        }

        multifd->load_buf_queued_pending_buffers_size -=
            VFIO_STATE_BUFFER_METADATA_SIZE;
        g_hash_table_remove(multifd->load_bufs,
                            GUINT_TO_POINTER(multifd->load_buf_idx++));
    }

    if (vfio_load_config_after_iter(vbasedev)) {
        while (!multifd->load_bufs_iter_done) {
            qemu_cond_wait(&multifd->load_bufs_iter_done_cond,
                           &multifd->load_bufs_mutex);

            /*
             * Need to re-check cancellation immediately after wait in case
             * cond was signalled by vfio_load_cleanup_load_bufs_thread().
             */
            if (vfio_load_bufs_thread_want_exit(multifd, should_quit)) {
                error_setg(errp, "operation cancelled");
                goto thread_exit;
            }
        }
    }

    if (!vfio_load_bufs_thread_load_config(vbasedev, errp)) {
        goto thread_exit;
    }

    ret = true;

thread_exit:
    if (!ret) {
        multifd->load_bufs_thread_want_exit = true;
        vfio_multifd_recv_abort(multifd->recv);
    }
    /*
     * Notify possibly waiting vfio_load_cleanup_load_bufs_thread() that
     * this thread is exiting.
     */
    multifd->load_bufs_thread_running = false;
    qemu_cond_signal(&multifd->load_bufs_thread_finished_cond);

    trace_vfio_load_bufs_thread_end(vbasedev->name);

    return ret;
}

int vfio_load_state_config_load_ready(VFIODevice *vbasedev)
{
    VFIOMigration *migration = vbasedev->migration;
    VFIOMultifd *multifd = migration->multifd;
    int ret = 0;

    if (!vfio_multifd_transfer_enabled(vbasedev)) {
        error_report("%s: got DEV_CONFIG_LOAD_READY outside multifd transfer",
                     vbasedev->name);
        return -EINVAL;
    }

    if (!vfio_load_config_after_iter(vbasedev)) {
        error_report("%s: got DEV_CONFIG_LOAD_READY but was disabled",
                     vbasedev->name);
        return -EINVAL;
    }

    assert(multifd);

    /* The lock order is load_bufs_mutex -> BQL so unlock BQL here first */
    bql_unlock();
    WITH_QEMU_LOCK_GUARD(&multifd->load_bufs_mutex) {
        if (multifd->load_bufs_iter_done) {
            /* Can't print error here as we're outside BQL */
            ret = -EINVAL;
            break;
        }

        multifd->load_bufs_iter_done = true;
        qemu_cond_signal(&multifd->load_bufs_iter_done_cond);
    }
    bql_lock();

    if (ret) {
        error_report("%s: duplicate DEV_CONFIG_LOAD_READY",
                     vbasedev->name);
    }

    return ret;
}

static VFIOMultifd *vfio_multifd_new(void)
{
    VFIOMultifd *multifd = g_new0(VFIOMultifd, 1);

    multifd->load_bufs = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                              NULL, vfio_state_buffer_clear);
    multifd->recv = vfio_multifd_recv_new();

    qemu_mutex_init(&multifd->load_bufs_mutex);

    multifd->load_buf_idx = 0;
    multifd->load_buf_idx_last = UINT32_MAX;
    multifd->load_buf_queued_pending_buffers_size = 0;
    qemu_cond_init(&multifd->load_bufs_buffer_ready_cond);

    multifd->load_bufs_iter_done = false;
    qemu_cond_init(&multifd->load_bufs_iter_done_cond);

    multifd->load_bufs_thread_running = false;
    multifd->load_bufs_thread_want_exit = false;
    qemu_cond_init(&multifd->load_bufs_thread_finished_cond);

    return multifd;
}

void vfio_multifd_set_shared(VFIODevice *vbasedev, VFIOMigrationShmem *shmem)
{
    VFIOMultifd *multifd = vbasedev->migration->multifd;

    if (multifd) {
        vfio_multifd_recv_set_shared(multifd->recv, shmem);
    }
}

void vfio_multifd_load_state_buffer_abort(void *opaque)
{
    VFIODevice *vbasedev = opaque;
    VFIOMultifd *multifd = vbasedev->migration->multifd;

    if (!multifd) {
        return;
    }
    assert(!bql_locked());
    QEMU_LOCK_GUARD(&multifd->load_bufs_mutex);
    multifd->load_bufs_thread_want_exit = true;
    vfio_multifd_recv_abort(multifd->recv);
    qemu_cond_broadcast(&multifd->load_bufs_buffer_ready_cond);
    qemu_cond_broadcast(&multifd->load_bufs_iter_done_cond);
}

/*
 * Terminates vfio_load_bufs_thread by setting
 * multifd->load_bufs_thread_want_exit and signalling all the conditions
 * the thread could be blocked on.
 *
 * Waits for the thread to signal that it had finished.
 */
static void vfio_load_cleanup_load_bufs_thread(VFIOMultifd *multifd)
{
    /* The lock order is load_bufs_mutex -> BQL so unlock BQL here first */
    bql_unlock();
    WITH_QEMU_LOCK_GUARD(&multifd->load_bufs_mutex) {
        multifd->load_bufs_thread_want_exit = true;
        vfio_multifd_recv_abort(multifd->recv);
        while (multifd->load_bufs_thread_running) {
            qemu_cond_signal(&multifd->load_bufs_buffer_ready_cond);
            qemu_cond_signal(&multifd->load_bufs_iter_done_cond);
            qemu_cond_wait(&multifd->load_bufs_thread_finished_cond,
                           &multifd->load_bufs_mutex);
        }
    }
    bql_lock();
}

static void vfio_multifd_free(VFIOMultifd *multifd)
{
    vfio_load_cleanup_load_bufs_thread(multifd);

    qemu_cond_destroy(&multifd->load_bufs_thread_finished_cond);
    qemu_cond_destroy(&multifd->load_bufs_iter_done_cond);
    g_hash_table_unref(multifd->load_bufs);
    vfio_multifd_recv_free(multifd->recv);
    qemu_cond_destroy(&multifd->load_bufs_buffer_ready_cond);
    qemu_mutex_destroy(&multifd->load_bufs_mutex);

    g_free(multifd);
}

void vfio_multifd_cleanup(VFIODevice *vbasedev)
{
    VFIOMigration *migration = vbasedev->migration;

    g_clear_pointer(&migration->multifd, vfio_multifd_free);
}

bool vfio_multifd_transfer_supported(void)
{
    return multifd_device_state_supported() &&
        migrate_send_switchover_start();
}

bool vfio_multifd_transfer_enabled(VFIODevice *vbasedev)
{
    VFIOMigration *migration = vbasedev->migration;

    return migration->multifd_transfer;
}

bool vfio_multifd_setup(VFIODevice *vbasedev, bool alloc_multifd, Error **errp)
{
    VFIOMigration *migration = vbasedev->migration;

    /*
     * Make a copy of this setting at the start in case it is changed
     * mid-migration.
     */
    if (vbasedev->migration_multifd_transfer == ON_OFF_AUTO_AUTO) {
        migration->multifd_transfer = vfio_multifd_transfer_supported();
    } else {
        migration->multifd_transfer =
            vbasedev->migration_multifd_transfer == ON_OFF_AUTO_ON;
    }

    if (!vfio_multifd_transfer_enabled(vbasedev)) {
        /* Nothing further to check or do */
        return true;
    }

    if (!vfio_multifd_transfer_supported()) {
        error_setg(errp,
                   "%s: Multifd device transfer requested but unsupported in the current config",
                   vbasedev->name);
        return false;
    }

    if (alloc_multifd) {
        assert(!migration->multifd);
        migration->multifd = vfio_multifd_new();
    }

    return true;
}

void vfio_multifd_emit_dummy_eos(VFIODevice *vbasedev, QEMUFile *f)
{
    assert(vfio_multifd_transfer_enabled(vbasedev));

    /*
     * Emit dummy NOP data on the main migration channel since the actual
     * device state transfer is done via multifd channels.
     */
    qemu_put_be64(f, VFIO_MIG_FLAG_END_OF_STATE);
}

static bool
vfio_save_complete_precopy_thread_config_state(VFIODevice *vbasedev,
                                               char *idstr,
                                               uint32_t instance_id,
                                               uint32_t idx,
                                               Error **errp)
{
    g_autoptr(QIOChannelBuffer) bioc = NULL;
    g_autoptr(QEMUFile) f = NULL;
    int ret;
    g_autofree VFIODeviceStatePacket *packet = NULL;
    size_t packet_len;

    bioc = qio_channel_buffer_new(0);
    qio_channel_set_name(QIO_CHANNEL(bioc), "vfio-device-config-save");

    f = qemu_file_new_output(QIO_CHANNEL(bioc));

    if (vfio_save_device_config_state(f, vbasedev, errp)) {
        return false;
    }

    ret = qemu_fflush(f);
    if (ret) {
        error_setg(errp, "%s: save config state flush failed: %d",
                   vbasedev->name, ret);
        return false;
    }

    packet_len = sizeof(*packet) + bioc->usage;
    packet = g_malloc0(packet_len);
    packet->version = cpu_to_be32(VFIO_DEVICE_STATE_PACKET_VER_CURRENT);
    packet->idx = cpu_to_be32(idx);
    packet->flags = cpu_to_be32(VFIO_DEVICE_STATE_CONFIG_STATE |
        (vbasedev->migration->shmem ? VFIO_DEVICE_STATE_ORDERED_ADMISSION : 0));
    memcpy(&packet->data, bioc->data, bioc->usage);

    if (!multifd_queue_device_state(idstr, instance_id,
                                    (char *)packet, packet_len)) {
        error_setg(errp, "%s: multifd config data queuing failed",
                   vbasedev->name);
        return false;
    }

    vfio_migration_add_bytes_transferred(packet_len);

    return true;
}

typedef struct VFIOMultifdSharedSend {
    QemuMutex mutex;
    QemuCond cond;
    VFIOMigrationShmem *shmem;
    unsigned pending;
    int error;
} VFIOMultifdSharedSend;

typedef struct VFIOMultifdSharedPacket {
    VFIODeviceStatePacket header;
    VFIOMigrationShmemLease *lease;
    VFIOMultifdSharedSend *send;
} VFIOMultifdSharedPacket;

static void vfio_multifd_shared_send_done(void *opaque, int status)
{
    VFIOMultifdSharedPacket *packet = opaque;
    VFIOMultifdSharedSend *send = packet->send;
    int ret;

    if (!status && multifd_device_state_save_thread_should_exit()) {
        status = -ECANCELED;
    }
    ret = vfio_migration_shmem_finish_lease(&packet->lease, !status);
    qemu_mutex_lock(&send->mutex);
    if (!send->error) {
        send->error = status ?: ret;
    }
    assert(send->pending);
    send->pending--;
    qemu_cond_broadcast(&send->cond);
    qemu_mutex_unlock(&send->mutex);
    g_free(packet);

    if (status || ret) {
        multifd_send_abort();
    }
}

static int vfio_multifd_shared_send_wait(VFIOMultifdSharedSend *send,
                                        unsigned limit,
                                        VFIOMigrationShmemWait kind)
{
    QEMU_LOCK_GUARD(&send->mutex);

    while (send->pending >= limit && !send->error &&
           !multifd_device_state_save_thread_should_exit()) {
        int64_t start = g_get_monotonic_time();

        qemu_cond_timedwait(&send->cond, &send->mutex, 50);
        vfio_migration_shmem_account_wait(send->shmem, kind,
                                          (g_get_monotonic_time() - start) *
                                          1000);
    }
    if (send->error) {
        return send->error;
    }
    return multifd_device_state_save_thread_should_exit() ? -ECANCELED : 0;
}

static bool vfio_multifd_save_shared(SaveCompletePrecopyThreadData *d,
                                    uint32_t *idx, Error **errp)
{
    VFIODevice *vbasedev = d->handler_opaque;
    VFIOMigration *migration = vbasedev->migration;
    VFIOMultifdSharedSend send = { 0 };
    unsigned window;
    int ret;

    /* Save workers are joined before the device's save_cleanup callback. */
    send.shmem = vfio_migration_shmem_ref(migration->shmem);
    window = MIN(vfio_migration_shmem_max_leases(send.shmem),
                 migrate_multifd_channels());
    assert(window);
    qemu_mutex_init(&send.mutex);
    qemu_cond_init(&send.cond);

    for (*idx = 0; ; (*idx)++) {
        VFIOMigrationShmemLease *lease = NULL;
        VFIOMultifdSharedPacket *packet;
        struct iovec iov[2];
        uint8_t *buf;
        size_t size;

        ret = vfio_multifd_shared_send_wait(&send, window,
                                            VFIO_MIG_SHMEM_WAIT_SEND_WINDOW);
        if (ret) {
            break;
        }
        for (;;) {
            if (multifd_device_state_save_thread_should_exit()) {
                ret = -ECANCELED;
                break;
            }
            ret = vfio_migration_shmem_acquire_lease(send.shmem,
                        migration->data_buffer_size, &lease, &buf, &size);
            if (ret != -EAGAIN && ret != -EINTR) {
                break;
            }
            ret = vfio_migration_shmem_wait(send.shmem, 50);
            if (ret < 0 && ret != -EINTR) {
                break;
            }
        }
        if (ret <= 0) {
            break;
        }
        /* Leave a representable final index for the config packet. */
        if (*idx == UINT32_MAX - 1) {
            vfio_migration_shmem_finish_lease(&lease, false);
            ret = -EOVERFLOW;
            break;
        }
        packet = g_new0(VFIOMultifdSharedPacket, 1);
        packet->header.version =
            cpu_to_be32(VFIO_DEVICE_STATE_PACKET_VER_CURRENT);
        packet->header.idx = cpu_to_be32(*idx);
        packet->header.flags = cpu_to_be32(VFIO_DEVICE_STATE_ORDERED_ADMISSION);
        packet->lease = lease;
        packet->send = &send;
        iov[0] = (struct iovec) {
            .iov_base = &packet->header,
            .iov_len = sizeof(packet->header),
        };
        iov[1] = (struct iovec) { .iov_base = buf, .iov_len = size };
        qemu_mutex_lock(&send.mutex);
        send.pending++;
        qemu_mutex_unlock(&send.mutex);
        if (!multifd_queue_device_state_iov(d->idstr, d->instance_id, iov, 2,
                                            vfio_multifd_shared_send_done,
                                            packet)) {
            vfio_multifd_shared_send_done(packet, -ECANCELED);
            ret = -ECANCELED;
            break;
        }
        vfio_migration_add_bytes_transferred(sizeof(VFIODeviceStatePacket) +
                                             size);
    }

    if (!ret) {
        ret = vfio_multifd_shared_send_wait(&send, 1,
                                            VFIO_MIG_SHMEM_WAIT_SEND_DRAIN);
    }
    if (ret) {
        vfio_migration_shmem_abort(send.shmem);
        multifd_send_abort();
    }
    /* Abort wakes I/O; all accepted jobs must complete before we return. */
    qemu_mutex_lock(&send.mutex);
    while (send.pending) {
        int64_t start = g_get_monotonic_time();

        qemu_cond_wait(&send.cond, &send.mutex);
        vfio_migration_shmem_account_wait(send.shmem,
                                          VFIO_MIG_SHMEM_WAIT_SEND_DRAIN,
                                          (g_get_monotonic_time() - start) *
                                          1000);
    }
    ret = ret ?: send.error;
    qemu_mutex_unlock(&send.mutex);
    qemu_cond_destroy(&send.cond);
    qemu_mutex_destroy(&send.mutex);
    vfio_migration_shmem_unref(send.shmem);
    if (ret) {
        error_setg_errno(errp, -ret, "%s: shared multifd transfer failed",
                         vbasedev->name);
    }
    return ret == 0;
}

/*
 * This thread is spawned by the migration core directly via
 * .save_complete_precopy_thread SaveVMHandler.
 *
 * It exits after either:
 * * completing saving the remaining device state and device config, OR:
 * * encountering some error while doing the above, OR:
 * * being forcefully aborted by the migration core by
 *   multifd_device_state_save_thread_should_exit() returning true.
 */
bool
vfio_multifd_save_complete_precopy_thread(SaveCompletePrecopyThreadData *d,
                                          Error **errp)
{
    VFIODevice *vbasedev = d->handler_opaque;
    VFIOMigration *migration = vbasedev->migration;
    bool ret = false;
    g_autofree VFIODeviceStatePacket *packet = NULL;
    uint32_t idx;

    if (!vfio_multifd_transfer_enabled(vbasedev)) {
        /* Nothing to do, vfio_save_complete_precopy() does the transfer. */
        return true;
    }

    trace_vfio_save_complete_precopy_thread_start(vbasedev->name,
                                                  d->idstr, d->instance_id);

    /* We reach here with device state STOP or STOP_COPY only */
    if (vfio_migration_set_state(vbasedev, VFIO_DEVICE_STATE_STOP_COPY,
                                 VFIO_DEVICE_STATE_STOP, errp)) {
        goto thread_exit;
    }

    if (migration->shmem) {
        if (!vfio_multifd_save_shared(d, &idx, errp)) {
            goto thread_exit;
        }
        goto config_state;
    }

    packet = g_malloc0(sizeof(*packet) + migration->data_buffer_size);
    packet->version = cpu_to_be32(VFIO_DEVICE_STATE_PACKET_VER_CURRENT);

    for (idx = 0; ; idx++) {
        ssize_t data_size;
        size_t packet_size;

        if (multifd_device_state_save_thread_should_exit()) {
            error_setg(errp, "operation cancelled");
            goto thread_exit;
        }

        data_size = read(migration->data_fd, &packet->data,
                         migration->data_buffer_size);
        if (data_size < 0) {
            error_setg_errno(errp, errno,
                             "%s: reading state buffer %" PRIu32 " failed",
                             vbasedev->name, idx);
            goto thread_exit;
        } else if (data_size == 0) {
            break;
        }

        packet->idx = cpu_to_be32(idx);
        packet_size = sizeof(*packet) + data_size;

        if (!multifd_queue_device_state(d->idstr, d->instance_id,
                                        (char *)packet, packet_size)) {
            error_setg(errp, "%s: multifd data queuing failed", vbasedev->name);
            goto thread_exit;
        }

        vfio_migration_add_bytes_transferred(packet_size);
    }

config_state:
    if (!vfio_save_complete_precopy_thread_config_state(vbasedev,
                                                        d->idstr,
                                                        d->instance_id,
                                                        idx, errp)) {
        goto thread_exit;
   }

    ret = true;

thread_exit:
    trace_vfio_save_complete_precopy_thread_end(vbasedev->name, ret);

    return ret;
}

int vfio_multifd_switchover_start(VFIODevice *vbasedev)
{
    VFIOMigration *migration = vbasedev->migration;
    VFIOMultifd *multifd = migration->multifd;
    int ret = 0;

    assert(multifd);

    /* The lock order is load_bufs_mutex -> BQL so unlock BQL here first */
    bql_unlock();
    WITH_QEMU_LOCK_GUARD(&multifd->load_bufs_mutex) {
        if (multifd->load_bufs_thread_want_exit) {
            ret = -ECANCELED;
            break;
        }
        if (multifd->load_bufs_thread_running) {
            ret = -EINVAL;
            break;
        }
        multifd->load_bufs_thread_running = true;
        /* Main-channel pre-copy bytes must precede any direct multifd data. */
        vfio_multifd_recv_ready(multifd->recv);
    }
    bql_lock();

    if (ret) {
        return ret;
    }
    qemu_loadvm_start_load_thread(vfio_load_bufs_thread, vbasedev);

    return 0;
}
