/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Independent userspace provider for the migration shared-buffer ABI. */
#ifndef VFIO_SHMEM_TEST_DRIVER_H
#define VFIO_SHMEM_TEST_DRIVER_H

#include <sys/mman.h>
#include "qemu/lockable.h"
#include "qemu/memfd.h"
#include "qemu/thread.h"
#include "hw/vfio/gim-mig-shmem.h"
#include "hw/vfio/migration-shmem.h"

typedef struct SimLease {
    struct gim_mig_shmem_span span;
    uint64_t position;
    bool done;
} SimLease;

/*
 * Deliberately use absolute byte counters and a GLib queue, independently of
 * GIM's modulo cursors and production lease queue. This models ABI ownership,
 * not a VFIO device, AMD frame parser, GPU, DMA, or cache-coherency behavior.
 */
typedef struct SimRing {
    QemuMutex lock;
    QemuCond cond;
    GQueue leases;
    bool source;
    bool retries;
    bool interrupted_poll;
    bool cancelled;
    const uint8_t *expected;
    size_t total;
    size_t capacity;
    size_t max_transfer;
    unsigned max_leases;
    uint64_t generation;
    uint64_t produced;
    uint64_t acquired;
    uint64_t retired;
    uint64_t next_token;
    unsigned acquire_calls;
    unsigned completes;
    unsigned unmaps;
    unsigned closes;
    unsigned peak_slots;
    size_t peak_bytes;
    int control_fd;
    int memory_fd;
    int duplicated_fd;
    int exported_fd;
    uint8_t *device_map;
    uint8_t *user_map;
    GArray *completion_order;
    GChecksum *checksum;
    VFIOMigrationShmem *session;
} SimRing;

/* Simulated GPU production, refilling only bytes no longer leased to QEMU. */
static void sim_ring_produce(SimRing *r)
{
    while (r->source && r->produced < r->total &&
           r->produced - r->retired < r->capacity) {
        size_t offset = r->produced % r->capacity;
        size_t len = MIN(r->total - r->produced,
                          r->capacity - (r->produced - r->retired));

        len = MIN(len, r->capacity - offset);
        memcpy(r->device_map + offset, r->expected + r->produced, len);
        r->produced += len;
    }
}

static size_t sim_ring_available(SimRing *r)
{
    if (g_queue_get_length(&r->leases) == r->max_leases) {
        return 0;
    }
    return r->source ? r->produced - r->acquired :
                       r->capacity - (r->acquired - r->retired);
}

static bool sim_ring_eof(SimRing *r)
{
    return r->source && r->acquired == r->total &&
           g_queue_is_empty(&r->leases);
}

static int sim_ring_control(void *opaque, int fd, unsigned long cmd, void *arg)
{
    SimRing *r = opaque;
    QEMU_LOCK_GUARD(&r->lock);

    if (cmd == GIM_MIG_SHMEM_QUERY) {
        g_assert_cmpint(fd, ==, r->control_fd);
        *(struct gim_mig_shmem_info *)arg = (struct gim_mig_shmem_info) {
            .argsz = sizeof(struct gim_mig_shmem_info),
            .flags = r->source ? GIM_MIG_SHMEM_SOURCE : GIM_MIG_SHMEM_TARGET,
            .version = GIM_MIG_SHMEM_VERSION,
            .signature = GIM_MIG_SHMEM_SIGNATURE,
            .features = GIM_MIG_SHMEM_CAP_SHARED | GIM_MIG_SHMEM_CAP_MULTI,
            .size = r->capacity,
            .max_transfer = r->max_transfer,
            .generation = r->generation,
        };
        return 0;
    }
    if (cmd == GIM_MIG_SHMEM_QUERY_MULTI) {
        g_assert_cmpint(fd, ==, r->control_fd);
        ((struct gim_mig_shmem_multi_info *)arg)->max_leases = r->max_leases;
        return 0;
    }
    g_assert_cmpint(fd, ==, r->duplicated_fd);
    g_assert_cmpint(fcntl(fd, F_GETFD), >=, 0);
    switch (cmd) {
    case GIM_MIG_SHMEM_GET_BUFFER:
        r->exported_fd = fcntl(r->memory_fd, F_DUPFD_CLOEXEC, 0);
        g_assert_cmpint(r->exported_fd, >=, 0);
        ((struct gim_mig_shmem_buffer *)arg)->fd = r->exported_fd;
        return 0;
    case GIM_MIG_SHMEM_SET_MODE:
        g_assert_cmpuint(((struct gim_mig_shmem_mode *)arg)->mode, ==,
                         GIM_MIG_SHMEM_MODE_SHARED_MULTI);
        return 0;
    case GIM_MIG_SHMEM_PEEK:
    case GIM_MIG_SHMEM_RESERVE:
    {
        struct gim_mig_shmem_span *span = arg;
        SimLease *lease;
        size_t available;

        g_assert_cmpuint(cmd, ==, r->source ? GIM_MIG_SHMEM_PEEK :
                                             GIM_MIG_SHMEM_RESERVE);
        r->acquire_calls++;
        if (r->retries && r->acquire_calls == 2) {
            return -EINTR;
        }
        if (r->retries && r->acquire_calls == 3) {
            return -EAGAIN;
        }
        available = sim_ring_available(r);
        if (!available) {
            if (sim_ring_eof(r)) {
                span->flags = GIM_MIG_SHMEM_SPAN_EOF;
                span->token = span->offset = span->length = 0;
                return 0;
            }
            return -EAGAIN;
        }
        span->offset = r->acquired % r->capacity;
        span->length = MIN(span->length, available);
        span->length = MIN(span->length, r->capacity - span->offset);
        span->token = ++r->next_token;
        lease = g_new0(SimLease, 1);
        lease->span = *span;
        lease->position = r->acquired;
        g_queue_push_tail(&r->leases, lease);
        r->acquired += span->length;
        r->peak_slots = MAX(r->peak_slots, g_queue_get_length(&r->leases));
        r->peak_bytes = MAX(r->peak_bytes, r->acquired - r->retired);
        g_assert_cmpuint(r->peak_bytes, <=, r->capacity);
        return 0;
    }
    case GIM_MIG_SHMEM_RELEASE:
    case GIM_MIG_SHMEM_COMMIT:
    {
        struct gim_mig_shmem_span *span = arg;
        SimLease *lease = NULL;

        g_assert_cmpuint(cmd, ==, r->source ? GIM_MIG_SHMEM_RELEASE :
                                             GIM_MIG_SHMEM_COMMIT);
        for (GList *item = r->leases.head; item; item = item->next) {
            SimLease *candidate = item->data;

            if (candidate->span.token == span->token) {
                lease = candidate;
                break;
            }
        }
        g_assert_nonnull(lease);
        g_assert_false(lease->done);
        g_assert_cmpmem(span, sizeof(*span), &lease->span, sizeof(lease->span));
        lease->done = true;
        r->completes++;
        g_array_append_val(r->completion_order, span->token);
        while ((lease = g_queue_peek_head(&r->leases)) && lease->done) {
            g_assert_cmpuint(lease->position, ==, r->retired);
            if (!r->source) {
                g_assert_cmpuint(r->retired + lease->span.length, <=, r->total);
                g_assert_cmpmem(r->device_map + lease->span.offset,
                                lease->span.length,
                                r->expected + r->retired, lease->span.length);
                g_checksum_update(r->checksum,
                                   r->device_map + lease->span.offset,
                                   lease->span.length);
            }
            r->retired += lease->span.length;
            g_free(g_queue_pop_head(&r->leases));
        }
        sim_ring_produce(r);
        qemu_cond_broadcast(&r->cond);
        return 0;
    }
    default:
        g_assert_not_reached();
    }
}

static int sim_ring_duplicate(void *opaque, int fd)
{
    SimRing *r = opaque;

    g_assert_cmpint(fd, ==, r->control_fd);
    r->duplicated_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    g_assert_cmpint(r->duplicated_fd, >=, 0);
    return r->duplicated_fd;
}

static void *sim_ring_map(void *opaque, int fd, size_t size, int prot,
                          Error **errp)
{
    SimRing *r = opaque;

    g_assert_cmpint(fd, ==, r->exported_fd);
    g_assert_cmpuint(size, ==, r->capacity);
    g_assert_cmpint(prot, ==, r->source ? PROT_READ : PROT_READ | PROT_WRITE);
    r->user_map = mmap(NULL, size, prot, MAP_SHARED, fd, 0);
    g_assert_true(r->user_map != MAP_FAILED);
    g_assert_true(r->user_map != r->device_map);
    return r->user_map;
}

static void sim_ring_unmap(void *opaque, void *addr, size_t size)
{
    SimRing *r = opaque;

    g_assert_true(addr == r->user_map);
    g_assert_cmpuint(size, ==, r->capacity);
    g_assert_cmpint(munmap(addr, size), ==, 0);
    r->unmaps++;
    r->user_map = NULL;
}

static void sim_ring_close(void *opaque, int fd)
{
    SimRing *r = opaque;

    g_assert_true(fd == r->duplicated_fd || fd == r->exported_fd);
    g_assert_cmpint(close(fd), ==, 0);
    r->closes++;
}

static int sim_ring_wait(void *opaque, int fd, bool source, int timeout_ms)
{
    SimRing *r = opaque;
    int64_t deadline = g_get_monotonic_time() + timeout_ms * 1000LL;
    QEMU_LOCK_GUARD(&r->lock);

    g_assert_cmpint(fd, ==, r->duplicated_fd);
    g_assert_cmpint(source, ==, r->source);
    if (r->retries && !r->interrupted_poll) {
        r->interrupted_poll = true;
        return -EINTR;
    }
    while (!r->cancelled && !sim_ring_available(r) && !sim_ring_eof(r)) {
        int64_t remaining = deadline - g_get_monotonic_time();

        if (remaining <= 0) {
            return 0;
        }
        /* A suffix completion can wake us without making the head ready. */
        qemu_cond_timedwait(&r->cond, &r->lock, (remaining + 999) / 1000);
    }
    if (r->cancelled) {
        return -EIO;
    }
    return sim_ring_available(r) || sim_ring_eof(r);
}

static const VFIOMigrationShmemOps sim_ring_ops = {
    .control = sim_ring_control,
    .duplicate = sim_ring_duplicate,
    .map = sim_ring_map,
    .unmap = sim_ring_unmap,
    .close = sim_ring_close,
    .wait = sim_ring_wait,
};

static void sim_ring_init(SimRing *r, bool source, const uint8_t *expected,
                          size_t total, size_t max_transfer, unsigned slots,
                          uint64_t generation, bool retries)
{
    *r = (SimRing) {
        .source = source, .expected = expected, .total = total,
        .capacity = 2 * qemu_real_host_page_size(),
        .max_transfer = max_transfer, .max_leases = slots,
        .generation = generation, .retries = retries,
    };
    qemu_mutex_init(&r->lock);
    qemu_cond_init(&r->cond);
    g_queue_init(&r->leases);
    r->completion_order = g_array_new(false, false, sizeof(uint64_t));
    r->checksum = g_checksum_new(G_CHECKSUM_SHA256);
    r->control_fd = qemu_memfd_create("vfio-test-control", 0, false, 0, 0,
                                      &error_abort);
    r->memory_fd = qemu_memfd_create("vfio-test-ring", r->capacity,
                                     false, 0, 0, &error_abort);
    g_assert_cmpint(r->control_fd, >=, 0);
    g_assert_cmpint(r->memory_fd, >=, 0);
    r->device_map = mmap(NULL, r->capacity, PROT_READ | PROT_WRITE,
                         MAP_SHARED, r->memory_fd, 0);
    g_assert_true(r->device_map != MAP_FAILED);
    sim_ring_produce(r);
    g_assert_cmpint(vfio_migration_shmem_open_multi(&r->session, r->control_fd,
                     source, false, &sim_ring_ops, r, &error_abort), ==, 1);
    vfio_migration_shmem_set_name(r->session, source ? "sim-source" :
                                                      "sim-target");
}

static void sim_ring_destroy(SimRing *r)
{
    vfio_migration_shmem_close(&r->session);
    g_assert_cmpuint(r->unmaps, ==, 1);
    g_assert_cmpuint(r->closes, ==, 2);
    g_assert_null(r->user_map);
    /* Failed transfers leave unpublished leases in the simulated driver. */
    g_queue_clear_full(&r->leases, g_free);
    g_array_unref(r->completion_order);
    g_checksum_free(r->checksum);
    munmap(r->device_map, r->capacity);
    close(r->memory_fd);
    close(r->control_fd);
    qemu_cond_destroy(&r->cond);
    qemu_mutex_destroy(&r->lock);
}

#endif
