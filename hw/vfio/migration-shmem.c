/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Experimental AMD migration transport; the migration stream is unchanged. */
#include "qemu/osdep.h"
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <poll.h>
#include "migration-shmem.h"
#include "gim-mig-shmem.h"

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
    bool leased;
    bool failed;
    struct gim_mig_shmem_span span;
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
};

void vfio_migration_shmem_close(VFIOMigrationShmem **sp)
{
    VFIOMigrationShmem *s = *sp;

    if (!s) {
        return;
    }
    *sp = NULL;
    if (s->mapping) {
        s->ops->unmap(s->opaque, s->mapping, s->mapping_size);
    }
    if (s->buffer_fd >= 0) {
        s->ops->close(s->opaque, s->buffer_fd);
    }
    g_free(s);
}

int vfio_migration_shmem_open(VFIOMigrationShmem **out, int data_fd,
                             bool source, bool legacy_amd,
                             const VFIOMigrationShmemOps *ops,
                             void *opaque, Error **errp)
{
    struct gim_mig_shmem_info info = { .argsz = sizeof(info) };
    struct gim_mig_shmem_buffer buffer = {
        .argsz = sizeof(buffer),
        .fd = -1,
    };
    struct gim_mig_shmem_mode mode = {
        .argsz = sizeof(mode),
        .mode = GIM_MIG_SHMEM_MODE_SHARED,
    };
    VFIOMigrationShmem *s;
    uint32_t direction = source ? GIM_MIG_SHMEM_SOURCE : GIM_MIG_SHMEM_TARGET;
    int ret;

    assert(!*out);
    ops = ops ?: &host_ops;
    assert(ops->control && ops->map && ops->unmap && ops->close && ops->wait);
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
        !(info.features & GIM_MIG_SHMEM_CAP_SHARED)) {
        return 0;
    }
    if (info.argsz < sizeof(info) || info.flags != direction ||
        !info.generation || !info.size || info.size > SIZE_MAX ||
        info.size % qemu_real_host_page_size() || !info.max_transfer ||
        info.max_transfer > info.size || info.max_transfer > SSIZE_MAX) {
        error_setg(errp, "Invalid VFIO shared migration buffer description");
        return -EINVAL;
    }

    s = g_new0(VFIOMigrationShmem, 1);
    s->ops = ops;
    s->opaque = opaque;
    s->data_fd = data_fd;
    s->buffer_fd = -1;
    s->mapping_size = info.size;
    s->max_transfer = info.max_transfer;
    s->generation = info.generation;
    s->source = source;
    buffer.generation = s->generation;
    ret = ops->control(opaque, data_fd, GIM_MIG_SHMEM_GET_BUFFER, &buffer);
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
    ret = ops->control(opaque, data_fd, GIM_MIG_SHMEM_SET_MODE, &mode);
    if (ret < 0) {
        error_setg_errno(errp, -ret, "Failed to enable VFIO shared migration");
        goto fail;
    }
    *out = s;
    return 1;

fail:
    vfio_migration_shmem_close(&s);
    return ret;
}

int vfio_migration_shmem_acquire(VFIOMigrationShmem *s, size_t max_size,
                                uint8_t **buf, size_t *size)
{
    struct gim_mig_shmem_span span = {
        .argsz = sizeof(span),
        .generation = s->generation,
        .length = MIN(max_size, s->max_transfer),
    };
    size_t requested = span.length;
    int ret;

    *buf = NULL;
    *size = 0;
    if (s->failed) {
        return -EIO;
    }
    if (s->leased) {
        return -EBUSY;
    }
    if (!requested) {
        return -EINVAL;
    }
    ret = s->ops->control(s->opaque, s->data_fd,
                         s->source ? GIM_MIG_SHMEM_PEEK : GIM_MIG_SHMEM_RESERVE,
                         &span);
    if (ret < 0) {
        if (ret != -EAGAIN && ret != -EINTR &&
            !(ret == -ENOMSG && s->source)) {
            s->failed = true;
        }
        return ret;
    }
    if (span.argsz < sizeof(span) || span.generation != s->generation) {
        goto invalid;
    }
    if (span.flags == GIM_MIG_SHMEM_SPAN_EOF && s->source &&
        !span.token && !span.offset && !span.length) {
        return 0;
    }
    if (span.flags || !span.token || !span.length || span.length > requested ||
        span.offset >= s->mapping_size ||
        span.length > s->mapping_size - span.offset) {
        goto invalid;
    }
    s->span = span;
    s->leased = true;
    *buf = s->mapping + span.offset;
    *size = span.length;
    return 1;

invalid:
    s->failed = true;
    return -EINVAL;
}

int vfio_migration_shmem_finish(VFIOMigrationShmem *s)
{
    unsigned long cmd = s->source ? GIM_MIG_SHMEM_RELEASE :
                                    GIM_MIG_SHMEM_COMMIT;
    int ret;

    if (s->failed) {
        return -EIO;
    }
    if (!s->leased) {
        return -EINVAL;
    }
    ret = s->ops->control(s->opaque, s->data_fd, cmd, &s->span);
    if (ret < 0) {
        s->failed = true;
        return ret;
    }
    s->leased = false;
    memset(&s->span, 0, sizeof(s->span));
    return 0;
}

int vfio_migration_shmem_wait(VFIOMigrationShmem *s, int timeout_ms)
{
    if (s->failed) {
        return -EIO;
    }
    return s->ops->wait(s->opaque, s->data_fd, s->source, timeout_ms);
}
