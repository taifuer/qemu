/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Experimental AMD migration transport; device payload bytes are unchanged. */
#include "qemu/osdep.h"
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <poll.h>
#include "qemu/lockable.h"
#include "qemu/queue.h"
#include "qemu/thread.h"
#include "migration-shmem.h"
#include "gim-mig-shmem.h"
#include "trace.h"

struct VFIOMigrationShmemLease {
    VFIOMigrationShmem *session;
    struct gim_mig_shmem_span span;
    bool copied;
    QLIST_ENTRY(VFIOMigrationShmemLease) next;
};

struct VFIOMigrationShmem {
    const VFIOMigrationShmemOps *ops;
    void *opaque;
    int data_fd;
    int buffer_fd;
    uint8_t *mapping;
    size_t mapping_size;
    size_t max_transfer;
    uint64_t generation;
    bool source;
    bool multi;
    bool failed;
    bool aborted;
    bool enabled;
    char *name;
    QemuMutex lock;
    unsigned refs;
    unsigned max_leases;
    unsigned nr_leases;
    QLIST_HEAD(, VFIOMigrationShmemLease) leases;
    VFIOMigrationShmemLease *single_lease;
    VFIOMigrationShmemStats stats;
};

static int shmem_control(void *opaque, int fd, unsigned long cmd, void *arg)
{
    return ioctl(fd, cmd, arg) < 0 ? -errno : 0;
}

static void *shmem_map(void *opaque, int fd, size_t size, int prot,
                       Error **errp)
{
    void *addr = mmap(NULL, size, prot, MAP_SHARED, fd, 0);

    if (addr == MAP_FAILED) {
        error_setg_errno(errp, errno, "Failed to map VFIO migration buffer");
        return NULL;
    }
    return addr;
}

static void shmem_unmap(void *opaque, void *addr, size_t size)
{
    munmap(addr, size);
}

static void shmem_close_fd(void *opaque, int fd)
{
    close(fd);
}

static int shmem_duplicate(void *opaque, int fd)
{
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);

    return copy < 0 ? -errno : copy;
}

static int shmem_wait(void *opaque, int fd, bool source, int timeout_ms)
{
    struct pollfd pfd = {
        .fd = fd,
        .events = source ? POLLIN : POLLOUT,
    };
    int ret = poll(&pfd, 1, timeout_ms);

    if (ret < 0) {
        return -errno;
    }
    if (pfd.revents & (POLLNVAL | POLLERR | POLLHUP)) {
        return -EIO;
    }
    return !!(pfd.revents & pfd.events);
}

static const VFIOMigrationShmemOps host_ops = {
    .control = shmem_control,
    .map = shmem_map,
    .unmap = shmem_unmap,
    .close = shmem_close_fd,
    .wait = shmem_wait,
    .duplicate = shmem_duplicate,
};

/* No references remain, so the counters are stable without taking the lock. */
static void shmem_trace_stats(VFIOMigrationShmem *s)
{
    static const char *const wait_names[VFIO_MIG_SHMEM_WAIT_COUNT] = {
        [VFIO_MIG_SHMEM_WAIT_SEND_WINDOW] = "send-window",
        [VFIO_MIG_SHMEM_WAIT_SEND_DRAIN] = "send-drain",
        [VFIO_MIG_SHMEM_WAIT_RECV_READY] = "recv-ready",
        [VFIO_MIG_SHMEM_WAIT_RECV_WINDOW] = "recv-window",
        [VFIO_MIG_SHMEM_WAIT_RECV_ORDER] = "recv-order",
    };
    const char *name = s->name ?: "unnamed";
    VFIOMigrationShmemStats *stats = &s->stats;

    trace_vfio_migration_shmem_summary(name, s->source, s->generation,
                                       stats->shared_bytes, stats->compat_bytes,
                                       stats->copied_bytes);
    trace_vfio_migration_shmem_leases(name, s->source, s->generation,
                                      stats->acquired_leases,
                                      stats->completed_leases,
                                      stats->peak_leases,
                                      stats->abandoned_leases,
                                      stats->failed_leases);
    trace_vfio_migration_shmem_driver(name, s->source, s->generation,
                                      stats->acquire_errors,
                                      stats->finish_errors,
                                      stats->driver_eagain,
                                      stats->lease_limit_hits,
                                      stats->precopy_empty);
    trace_vfio_migration_shmem_poll(name, s->source, s->generation,
                                    stats->poll_calls, stats->poll_timeouts,
                                    stats->poll_errors, stats->poll_interrupts,
                                    stats->poll_cancelled, stats->poll_wait_ns);
    for (unsigned i = 0; i < VFIO_MIG_SHMEM_WAIT_COUNT; i++) {
        trace_vfio_migration_shmem_wait(name, s->source, s->generation,
                                        wait_names[i], stats->waits[i].calls,
                                        stats->waits[i].wait_ns);
    }
}

static void shmem_destroy(VFIOMigrationShmem *s)
{
    assert(!s->refs && !s->nr_leases);
    if (s->enabled) {
        shmem_trace_stats(s);
    }
    if (s->data_fd >= 0) {
        s->ops->close(s->opaque, s->data_fd);
    }
    if (s->mapping) {
        s->ops->unmap(s->opaque, s->mapping, s->mapping_size);
    }
    if (s->buffer_fd >= 0) {
        s->ops->close(s->opaque, s->buffer_fd);
    }
    qemu_mutex_destroy(&s->lock);
    g_free(s->name);
    g_free(s);
}

void vfio_migration_shmem_abort(VFIOMigrationShmem *s)
{
    if (s) {
        QEMU_LOCK_GUARD(&s->lock);

        s->aborted = true;
    }
}

VFIOMigrationShmem *vfio_migration_shmem_ref(VFIOMigrationShmem *s)
{
    QEMU_LOCK_GUARD(&s->lock);

    assert(s->refs);
    s->refs++;
    return s;
}

void vfio_migration_shmem_unref(VFIOMigrationShmem *s)
{
    bool destroy;

    if (!s) {
        return;
    }
    qemu_mutex_lock(&s->lock);
    assert(s->refs);
    destroy = !--s->refs;
    qemu_mutex_unlock(&s->lock);
    if (destroy) {
        shmem_destroy(s);
    }
}

void vfio_migration_shmem_close(VFIOMigrationShmem **sp)
{
    VFIOMigrationShmem *s = *sp;

    if (!s) {
        return;
    }
    *sp = NULL;
    vfio_migration_shmem_abort(s);
    if (s->single_lease) {
        vfio_migration_shmem_finish_lease(&s->single_lease, false);
    }
    vfio_migration_shmem_unref(s);
}

static int shmem_open(VFIOMigrationShmem **out, int data_fd,
                      bool source, bool legacy_amd, bool multi,
                      const VFIOMigrationShmemOps *ops,
                      void *opaque, Error **errp)
{
    struct gim_mig_shmem_info info = { .argsz = sizeof(info) };
    struct gim_mig_shmem_multi_info limits = { .argsz = sizeof(limits) };
    struct gim_mig_shmem_buffer buffer = {
        .argsz = sizeof(buffer),
        .fd = -1,
    };
    struct gim_mig_shmem_mode mode = {
        .argsz = sizeof(mode),
        .mode = multi ? GIM_MIG_SHMEM_MODE_SHARED_MULTI :
                        GIM_MIG_SHMEM_MODE_SHARED,
    };
    VFIOMigrationShmem *s;
    uint32_t direction = source ? GIM_MIG_SHMEM_SOURCE : GIM_MIG_SHMEM_TARGET;
    int ret;

    assert(!*out);
    ops = ops ?: &host_ops;
    assert(ops->control && ops->map && ops->unmap && ops->close &&
           ops->wait && ops->duplicate);
    ret = ops->control(opaque, data_fd, GIM_MIG_SHMEM_QUERY, &info);
    if (ret == -ENOTTY || ret == -EOPNOTSUPP ||
        (ret == -EINVAL && legacy_amd)) {
        return 0;
    }
    if (ret < 0) {
        error_setg_errno(errp, -ret,
                        "Failed to query VFIO shared migration ABI");
        return ret;
    }
    if (info.signature != GIM_MIG_SHMEM_SIGNATURE ||
        info.version != GIM_MIG_SHMEM_VERSION ||
        !(info.features & GIM_MIG_SHMEM_CAP_SHARED) ||
        (multi && !(info.features & GIM_MIG_SHMEM_CAP_MULTI))) {
        return 0;
    }
    if (info.argsz < sizeof(info) || info.flags != direction ||
        !info.generation || !info.size || info.size > SIZE_MAX ||
        info.size % qemu_real_host_page_size() || !info.max_transfer ||
        info.max_transfer > info.size || info.max_transfer > SSIZE_MAX) {
        error_setg(errp, "Invalid VFIO shared migration buffer description");
        return -EINVAL;
    }
    if (multi) {
        limits.generation = info.generation;
        ret = ops->control(opaque, data_fd, GIM_MIG_SHMEM_QUERY_MULTI, &limits);
        if (ret < 0) {
            error_setg_errno(errp, -ret,
                            "Failed to query VFIO shared multi-lease limits");
            return ret;
        }
        if (limits.argsz < sizeof(limits) || limits.flags || limits.reserved ||
            limits.generation != info.generation || limits.max_leases < 2 ||
            limits.max_leases > 65536) {
            error_setg(errp, "Invalid VFIO shared multi-lease limits");
            return -EINVAL;
        }
    }

    s = g_new0(VFIOMigrationShmem, 1);
    s->ops = ops;
    s->opaque = opaque;
    s->data_fd = -1;
    s->buffer_fd = -1;
    s->mapping_size = info.size;
    s->max_transfer = info.max_transfer;
    s->generation = info.generation;
    s->source = source;
    s->multi = multi;
    s->max_leases = multi ? limits.max_leases : 1;
    s->refs = 1;
    qemu_mutex_init(&s->lock);
    QLIST_INIT(&s->leases);
    ret = ops->duplicate(opaque, data_fd);
    if (ret < 0) {
        error_setg_errno(errp, -ret, "Failed to retain VFIO migration data fd");
        goto fail;
    }
    s->data_fd = ret;
    buffer.generation = s->generation;
    ret = ops->control(opaque, s->data_fd, GIM_MIG_SHMEM_GET_BUFFER, &buffer);
    if (ret < 0) {
        error_setg_errno(errp, -ret, "Failed to export VFIO migration buffer");
        goto fail;
    }
    s->buffer_fd = buffer.fd;
    if (buffer.fd < 0 || buffer.argsz < sizeof(buffer) || buffer.flags ||
        buffer.reserved || buffer.generation != s->generation) {
        error_setg(errp, "Invalid exported VFIO migration buffer");
        ret = -EINVAL;
        goto fail;
    }
    s->mapping = ops->map(opaque, buffer.fd, s->mapping_size,
                         source ? PROT_READ : PROT_READ | PROT_WRITE, errp);
    if (!s->mapping) {
        ret = -EIO;
        goto fail;
    }
    mode.generation = s->generation;
    ret = ops->control(opaque, s->data_fd, GIM_MIG_SHMEM_SET_MODE, &mode);
    if (ret < 0) {
        error_setg_errno(errp, -ret, "Failed to enable VFIO shared migration");
        goto fail;
    }
    s->enabled = true;
    *out = s;
    return 1;

fail:
    vfio_migration_shmem_close(&s);
    return ret;
}

int vfio_migration_shmem_open(VFIOMigrationShmem **out, int data_fd,
                              bool source, bool legacy_amd,
                              const VFIOMigrationShmemOps *ops,
                              void *opaque, Error **errp)
{
    return shmem_open(out, data_fd, source, legacy_amd, false,
                      ops, opaque, errp);
}

int vfio_migration_shmem_open_multi(VFIOMigrationShmem **out, int data_fd,
                                    bool source, bool legacy_amd,
                                    const VFIOMigrationShmemOps *ops,
                                    void *opaque, Error **errp)
{
    return shmem_open(out, data_fd, source, legacy_amd, true,
                      ops, opaque, errp);
}

bool vfio_migration_shmem_is_multi(VFIOMigrationShmem *s)
{
    return s && s->multi;
}

unsigned vfio_migration_shmem_max_leases(VFIOMigrationShmem *s)
{
    return s->max_leases;
}

void vfio_migration_shmem_set_name(VFIOMigrationShmem *s, const char *name)
{
    QEMU_LOCK_GUARD(&s->lock);

    assert(!s->name && name);
    s->name = g_strdup(name);
    trace_vfio_migration_shmem_session(s->name, s->source, s->generation,
                                       s->multi, s->mapping_size,
                                       s->max_transfer, s->max_leases);
}

void vfio_migration_shmem_get_stats(VFIOMigrationShmem *s,
                                   VFIOMigrationShmemStats *stats)
{
    QEMU_LOCK_GUARD(&s->lock);

    *stats = s->stats;
    stats->active_leases = s->nr_leases;
}

void vfio_migration_shmem_account_wait(VFIOMigrationShmem *s,
                                      VFIOMigrationShmemWait kind,
                                      uint64_t wait_ns)
{
    assert((unsigned)kind < VFIO_MIG_SHMEM_WAIT_COUNT);
    if (s) {
        QEMU_LOCK_GUARD(&s->lock);

        s->stats.waits[kind].calls++;
        s->stats.waits[kind].wait_ns += wait_ns;
    }
}

void vfio_migration_shmem_lease_mark_copied(VFIOMigrationShmemLease *lease)
{
    /* The caller exclusively owns this lease until finish consumes it. */
    assert(!lease->session->source && !lease->copied);
    lease->copied = true;
}

int vfio_migration_shmem_acquire_lease(VFIOMigrationShmem *s, size_t max_size,
                                      VFIOMigrationShmemLease **out,
                                      uint8_t **buf, size_t *size)
{
    struct gim_mig_shmem_span span = {
        .argsz = sizeof(span),
        .generation = s->generation,
        .length = MIN(max_size, s->max_transfer),
    };
    size_t requested = span.length;
    VFIOMigrationShmemLease *lease;
    int ret;
    QEMU_LOCK_GUARD(&s->lock);

    assert(!*out);
    *buf = NULL;
    *size = 0;
    if (s->aborted) {
        return -ECANCELED;
    }
    if (s->failed) {
        return -EIO;
    }
    if (s->nr_leases == s->max_leases) {
        s->stats.lease_limit_hits++;
        return s->multi ? -EAGAIN : -EBUSY;
    }
    if (!requested) {
        return -EINVAL;
    }
    ret = s->ops->control(s->opaque, s->data_fd,
                         s->source ? GIM_MIG_SHMEM_PEEK : GIM_MIG_SHMEM_RESERVE,
                         &span);
    if (ret < 0) {
        if (ret == -EAGAIN) {
            s->stats.driver_eagain++;
        } else if (ret == -ENOMSG && s->source) {
            s->stats.precopy_empty++;
        } else if (ret != -EINTR) {
            s->stats.acquire_errors++;
            s->failed = true;
        }
        return ret;
    }
    if (span.argsz < sizeof(span) || span.generation != s->generation) {
        goto invalid;
    }
    if (span.flags == GIM_MIG_SHMEM_SPAN_EOF && s->source &&
        !span.token && !span.offset && !span.length && !s->nr_leases) {
        return 0;
    }
    if (span.flags || !span.token || !span.length || span.length > requested ||
        span.offset >= s->mapping_size ||
        span.length > s->mapping_size - span.offset) {
        goto invalid;
    }
    QLIST_FOREACH(lease, &s->leases, next) {
        if (span.token == lease->span.token ||
            (span.offset < lease->span.offset + lease->span.length &&
             lease->span.offset < span.offset + span.length)) {
            goto invalid;
        }
    }
    lease = g_new0(VFIOMigrationShmemLease, 1);
    lease->session = s;
    lease->span = span;
    QLIST_INSERT_HEAD(&s->leases, lease, next);
    s->nr_leases++;
    s->stats.acquired_leases++;
    s->stats.peak_leases = MAX(s->stats.peak_leases, s->nr_leases);
    s->refs++;
    *out = lease;
    *buf = s->mapping + span.offset;
    *size = span.length;
    return 1;

invalid:
    s->stats.acquire_errors++;
    s->failed = true;
    return -EINVAL;
}

int vfio_migration_shmem_finish_lease(VFIOMigrationShmemLease **lp,
                                     bool success)
{
    VFIOMigrationShmemLease *lease = *lp;
    VFIOMigrationShmem *s;
    bool destroy;
    int ret;

    if (!lease) {
        return -EINVAL;
    }
    *lp = NULL;
    s = lease->session;
    qemu_mutex_lock(&s->lock);
    if (!success) {
        s->aborted = true;
    }
    if (s->aborted) {
        ret = -ECANCELED;
    } else if (s->failed) {
        ret = -EIO;
    } else {
        ret = s->ops->control(s->opaque, s->data_fd,
                             s->source ? GIM_MIG_SHMEM_RELEASE :
                                         GIM_MIG_SHMEM_COMMIT,
                             &lease->span);
        if (ret < 0) {
            s->stats.finish_errors++;
            s->failed = true;
        }
    }
    if (lease->copied) {
        s->stats.copied_bytes += lease->span.length;
    }
    if (!ret) {
        s->stats.completed_leases++;
        if (lease->copied) {
            s->stats.compat_bytes += lease->span.length;
        } else {
            s->stats.shared_bytes += lease->span.length;
        }
    } else if (ret == -ECANCELED) {
        s->stats.abandoned_leases++;
    } else {
        s->stats.failed_leases++;
    }
    QLIST_REMOVE(lease, next);
    s->nr_leases--;
    destroy = !--s->refs;
    qemu_mutex_unlock(&s->lock);
    g_free(lease);
    if (destroy) {
        shmem_destroy(s);
    }
    return ret;
}

int vfio_migration_shmem_acquire(VFIOMigrationShmem *s, size_t max_size,
                                uint8_t **buf, size_t *size)
{
    if (s->single_lease) {
        *buf = NULL;
        *size = 0;
        return -EBUSY;
    }
    return vfio_migration_shmem_acquire_lease(s, max_size, &s->single_lease,
                                             buf, size);
}

int vfio_migration_shmem_finish(VFIOMigrationShmem *s)
{
    if (!s->single_lease) {
        QEMU_LOCK_GUARD(&s->lock);

        return s->aborted ? -ECANCELED : s->failed ? -EIO : -EINVAL;
    }
    return vfio_migration_shmem_finish_lease(&s->single_lease, true);
}

int vfio_migration_shmem_wait(VFIOMigrationShmem *s, int timeout_ms)
{
    int64_t start;
    uint64_t wait_ns;
    int ret;

    /* The caller owns a reference throughout this bounded poll. */
    WITH_QEMU_LOCK_GUARD(&s->lock) {
        if (s->aborted) {
            s->stats.poll_cancelled++;
            return -ECANCELED;
        }
        if (s->failed) {
            return -EIO;
        }
    }
    /* Read the monotonic clock only when actually entering the slow path. */
    start = g_get_monotonic_time();
    ret = s->ops->wait(s->opaque, s->data_fd, s->source, timeout_ms);
    wait_ns = (g_get_monotonic_time() - start) * 1000;
    WITH_QEMU_LOCK_GUARD(&s->lock) {
        s->stats.poll_calls++;
        s->stats.poll_wait_ns += wait_ns;
        if (!ret) {
            s->stats.poll_timeouts++;
        } else if (ret == -EINTR) {
            s->stats.poll_interrupts++;
        } else if (ret < 0) {
            s->stats.poll_errors++;
        }
        if (s->aborted) {
            s->stats.poll_cancelled++;
            return -ECANCELED;
        }
    }
    return ret;
}
