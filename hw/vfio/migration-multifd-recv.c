/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ordered admission of multifd payloads to a bounded migration ring. */
#include "qemu/osdep.h"
#include "qemu/lockable.h"
#include "qemu/thread.h"
#include "migration-multifd-recv.h"

struct VFIOMultifdRecv {
    QemuMutex lock;
    QemuCond cond;
    VFIOMigrationShmem *shmem;
    uint32_t next_idx;
    uint32_t completed_idx;
    uint32_t final_idx;
    unsigned window;
    bool admission_busy;
    bool ready;
    bool aborted;
};

/* Called with r->lock held, and only when a condition really needs waiting. */
static void vfio_multifd_recv_wait(VFIOMultifdRecv *r,
                                 VFIOMigrationShmemWait kind)
{
    int64_t start = g_get_monotonic_time();

    qemu_cond_wait(&r->cond, &r->lock);
    vfio_migration_shmem_account_wait(r->shmem, kind,
                                      (g_get_monotonic_time() - start) * 1000);
}

VFIOMultifdRecv *vfio_multifd_recv_new(void)
{
    VFIOMultifdRecv *r = g_new0(VFIOMultifdRecv, 1);

    qemu_mutex_init(&r->lock);
    qemu_cond_init(&r->cond);
    r->final_idx = UINT32_MAX;
    return r;
}

void vfio_multifd_recv_set_shared(VFIOMultifdRecv *r,
                                 VFIOMigrationShmem *shmem)
{
    QEMU_LOCK_GUARD(&r->lock);

    assert(!r->shmem);
    assert(vfio_migration_shmem_is_multi(shmem));
    r->shmem = vfio_migration_shmem_ref(shmem);
    r->window = vfio_migration_shmem_max_leases(shmem);
    if (r->aborted) {
        vfio_migration_shmem_abort(r->shmem);
    }
}

bool vfio_multifd_recv_has_shared(VFIOMultifdRecv *r)
{
    QEMU_LOCK_GUARD(&r->lock);

    return r->shmem != NULL;
}

void vfio_multifd_recv_ready(VFIOMultifdRecv *r)
{
    QEMU_LOCK_GUARD(&r->lock);

    r->ready = true;
    qemu_cond_broadcast(&r->cond);
}

bool vfio_multifd_recv_wait_ready(VFIOMultifdRecv *r, uint32_t idx,
                                Error **errp)
{
    QEMU_LOCK_GUARD(&r->lock);

    while (!r->ready && !r->aborted && idx < r->final_idx) {
        vfio_multifd_recv_wait(r, VFIO_MIG_SHMEM_WAIT_RECV_READY);
    }
    if (r->aborted) {
        error_setg(errp, "VFIO multifd reception cancelled");
        return false;
    }
    if (idx >= r->final_idx) {
        error_setg(errp, "VFIO data index exceeds the config boundary");
        return false;
    }
    return true;
}

void vfio_multifd_recv_set_final(VFIOMultifdRecv *r, uint32_t idx)
{
    QEMU_LOCK_GUARD(&r->lock);

    assert(r->final_idx == UINT32_MAX);
    r->final_idx = idx;
    qemu_cond_broadcast(&r->cond);
}

bool vfio_multifd_recv_wait_window(VFIOMultifdRecv *r, uint32_t idx,
                                 Error **errp)
{
    QEMU_LOCK_GUARD(&r->lock);

    assert(r->window);
    while (!r->aborted && idx < r->final_idx &&
           idx >= (uint64_t)r->completed_idx + r->window) {
        vfio_multifd_recv_wait(r, VFIO_MIG_SHMEM_WAIT_RECV_WINDOW);
    }
    if (r->aborted) {
        error_setg(errp, "VFIO multifd reception cancelled");
        return false;
    }
    if (idx >= r->final_idx) {
        error_setg(errp, "VFIO data index exceeds the config boundary");
        return false;
    }
    return true;
}

void vfio_multifd_recv_complete(VFIOMultifdRecv *r, uint32_t next_idx)
{
    QEMU_LOCK_GUARD(&r->lock);

    assert(next_idx >= r->completed_idx && next_idx <= r->next_idx);
    r->completed_idx = next_idx;
    qemu_cond_broadcast(&r->cond);
}

void vfio_multifd_recv_abort(VFIOMultifdRecv *r)
{
    QEMU_LOCK_GUARD(&r->lock);

    r->aborted = true;
    vfio_migration_shmem_abort(r->shmem);
    qemu_cond_broadcast(&r->cond);
}

void vfio_multifd_recv_free(VFIOMultifdRecv *r)
{
    if (!r) {
        return;
    }
    vfio_migration_shmem_unref(r->shmem);
    qemu_cond_destroy(&r->cond);
    qemu_mutex_destroy(&r->lock);
    g_free(r);
}

/* Called with r->lock held. RESERVE itself is nonblocking. */
static int vfio_multifd_recv_reserve(VFIOMultifdRecv *r, size_t len,
                                   VFIOMigrationShmemLease **lease,
                                   uint8_t **buf, size_t *size)
{
    int ret;

    while (!r->aborted) {
        ret = vfio_migration_shmem_acquire_lease(r->shmem, len,
                                               lease, buf, size);
        if (ret == -EINTR) {
            continue;
        }
        if (ret != -EAGAIN) {
            return ret;
        }
        /*
         * Outstanding leases may be filled on other channels. Drop our lock
         * while waiting for device consumption or a lease slot to become free.
         * The bounded wait also observes abort without depending on driver poll
         * being woken by a userspace cancellation.
         */
        qemu_mutex_unlock(&r->lock);
        ret = vfio_migration_shmem_wait(r->shmem, 100);
        qemu_mutex_lock(&r->lock);
        if (ret < 0 && ret != -EINTR) {
            return ret;
        }
    }
    return -ECANCELED;
}

static bool vfio_multifd_recv_transfer(VFIOMultifdRecv *r, uint32_t idx,
                                     QIOChannel *ioc, const uint8_t *buffer,
                                     size_t len, Error **errp)
{
    bool ordered = ioc != NULL;
    int ret = 0;

    qemu_mutex_lock(&r->lock);
    assert(r->shmem);
    while (!r->aborted && (!ordered || idx < r->final_idx) &&
           (!r->ready ||
            (ordered && (idx > r->next_idx ||
                         idx >= (uint64_t)r->completed_idx + r->window)))) {
        VFIOMigrationShmemWait kind;

        if (!r->ready) {
            kind = VFIO_MIG_SHMEM_WAIT_RECV_READY;
        } else if (idx >= (uint64_t)r->completed_idx + r->window) {
            kind = VFIO_MIG_SHMEM_WAIT_RECV_WINDOW;
        } else {
            kind = VFIO_MIG_SHMEM_WAIT_RECV_ORDER;
        }
        vfio_multifd_recv_wait(r, kind);
    }
    if (r->aborted) {
        ret = -ECANCELED;
        goto unlock_fail;
    }
    if (ordered && (idx != r->next_idx || idx >= r->final_idx ||
                    r->admission_busy)) {
        ret = -EINVAL;
        goto unlock_fail;
    }
    if (ordered) {
        r->admission_busy = true;
    }

    if (!len && ordered) {
        r->admission_busy = false;
        r->next_idx++;
        qemu_cond_broadcast(&r->cond);
    }
    while (len) {
        VFIOMigrationShmemLease *lease = NULL;
        uint8_t *target;
        size_t size;

        ret = vfio_multifd_recv_reserve(r, len, &lease, &target, &size);
        if (ret != 1) {
            ret = ret < 0 ? ret : -EIO;
            goto unlock_fail;
        }

        /*
         * A packet may wrap or exceed the ring capacity. Commit each partial
         * span so the consumer can free space, retaining admission until the
         * LAST span has been reserved. Advancing any earlier would interleave
         * different packets in the device stream. Advancing after its network
         * read would unnecessarily serialize channels.
         */
        if (ordered && size == len) {
            r->admission_busy = false;
            r->next_idx++;
            qemu_cond_broadcast(&r->cond);
        }
        qemu_mutex_unlock(&r->lock);

        if (ioc) {
            ret = qio_channel_read_all(ioc, (char *)target, size, errp);
        } else {
            memcpy(target, buffer, size);
            vfio_migration_shmem_lease_mark_copied(lease);
            buffer += size;
            ret = 0;
        }
        if (ret) {
            vfio_migration_shmem_finish_lease(&lease, false);
            vfio_multifd_recv_abort(r);
            return false;
        }
        ret = vfio_migration_shmem_finish_lease(&lease, true);
        if (ret) {
            goto fail;
        }
        len -= size;
        qemu_mutex_lock(&r->lock);
    }
    qemu_mutex_unlock(&r->lock);
    return true;

unlock_fail:
    qemu_mutex_unlock(&r->lock);
fail:
    error_setg_errno(errp, -ret, "Failed to receive shared VFIO state");
    vfio_multifd_recv_abort(r);
    return false;
}

bool vfio_multifd_recv_read(VFIOMultifdRecv *r, uint32_t idx,
                          QIOChannel *ioc, size_t len, Error **errp)
{
    return vfio_multifd_recv_transfer(r, idx, ioc, NULL, len, errp);
}

bool vfio_multifd_recv_write(VFIOMultifdRecv *r, const void *buf, size_t len,
                           Error **errp)
{
    return vfio_multifd_recv_transfer(r, 0, NULL, buf, len, errp);
}
