/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include <sys/mman.h>
#include "qapi/error.h"
#include "qemu/memfd.h"
#include "qemu/thread.h"
#include "hw/vfio/migration-shmem.h"
#include "hw/vfio/gim-mig-shmem.h"

typedef struct FakeDriver {
    struct gim_mig_shmem_info info;
    struct gim_mig_shmem_span lease;
    struct gim_mig_shmem_span leases[16];
    int memfd;
    int control_fd;
    int exported_fd;
    uint8_t *driver_map;
    bool source;
    bool active;
    bool multi;
    bool duplicate_error;
    bool eof;
    bool mapped;
    bool map_error;
    unsigned long fail_cmd;
    int fail_errno;
    int malformed;
    int finish_count;
    int mode_count;
    int close_count;
    int data_close_count;
    int unmap_count;
    int prot;
    int wait_timeout;
    int wait_result;
    unsigned wait_delay_us;
    uint64_t next_token;
    unsigned max_leases;
    unsigned active_leases;
    size_t offset;
} FakeDriver;

static void fake_init(FakeDriver *d, bool source)
{
    memset(d, 0, sizeof(*d));
    d->source = source;
    d->control_fd = -1;
    d->exported_fd = -1;
    d->max_leases = 4;
    d->info = (struct gim_mig_shmem_info) {
        .argsz = sizeof(d->info),
        .flags = source ? GIM_MIG_SHMEM_SOURCE : GIM_MIG_SHMEM_TARGET,
        .version = GIM_MIG_SHMEM_VERSION,
        .signature = GIM_MIG_SHMEM_SIGNATURE,
        .features = GIM_MIG_SHMEM_CAP_SHARED,
        .size = 2 * qemu_real_host_page_size(),
        .max_transfer = qemu_real_host_page_size(),
        .generation = 7,
    };
    d->memfd = qemu_memfd_create("vfio-migration-test", d->info.size,
                                 false, 0, 0, &error_abort);
    g_assert_cmpint(d->memfd, >=, 0);
    d->driver_map = mmap(NULL, d->info.size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, d->memfd, 0);
    g_assert_true(d->driver_map != MAP_FAILED);
}

static void fake_destroy(FakeDriver *d)
{
    g_assert_false(d->mapped);
    g_assert_cmpint(d->control_fd, ==, -1);
    munmap(d->driver_map, 2 * qemu_real_host_page_size());
    close(d->memfd);
}

static int fake_control(void *opaque, int fd, unsigned long cmd, void *arg)
{
    FakeDriver *d = opaque;

    g_assert_cmpint(fd, ==, cmd == GIM_MIG_SHMEM_QUERY ||
                            cmd == GIM_MIG_SHMEM_QUERY_MULTI ?
                            12345 : d->control_fd);
    if (cmd == d->fail_cmd) {
        return -d->fail_errno;
    }
    switch (cmd) {
    case GIM_MIG_SHMEM_QUERY:
        *(struct gim_mig_shmem_info *)arg = d->info;
        return 0;
    case GIM_MIG_SHMEM_QUERY_MULTI:
        *(struct gim_mig_shmem_multi_info *)arg =
            (struct gim_mig_shmem_multi_info) {
                .argsz = sizeof(struct gim_mig_shmem_multi_info),
                .generation = d->info.generation,
                .max_leases = d->max_leases,
            };
        return 0;
    case GIM_MIG_SHMEM_GET_BUFFER:
    {
        struct gim_mig_shmem_buffer *b = arg;

        g_assert_cmpuint(b->generation, ==, d->info.generation);
        d->exported_fd = fcntl(d->memfd, F_DUPFD_CLOEXEC, 0);
        g_assert_cmpint(d->exported_fd, >=, 0);
        b->fd = d->exported_fd;
        return 0;
    }
    case GIM_MIG_SHMEM_SET_MODE:
    {
        struct gim_mig_shmem_mode *m = arg;

        g_assert_true(d->mapped);
        g_assert_cmpuint(m->generation, ==, d->info.generation);
        d->multi = m->mode == GIM_MIG_SHMEM_MODE_SHARED_MULTI;
        g_assert_cmpuint(m->mode, ==, d->multi ?
                        GIM_MIG_SHMEM_MODE_SHARED_MULTI :
                        GIM_MIG_SHMEM_MODE_SHARED);
        d->mode_count++;
        return 0;
    }
    case GIM_MIG_SHMEM_PEEK:
    case GIM_MIG_SHMEM_RESERVE:
    {
        struct gim_mig_shmem_span *span = arg;

        g_assert_cmpuint(cmd, ==, d->source ? GIM_MIG_SHMEM_PEEK :
                                             GIM_MIG_SHMEM_RESERVE);
        if (!d->multi) {
            g_assert_false(d->active);
        }
        if (d->eof) {
            span->flags = GIM_MIG_SHMEM_SPAN_EOF;
            span->token = span->offset = span->length = 0;
            return 0;
        }
        span->token = ++d->next_token;
        span->offset = d->offset;
        span->length = MIN(span->length, d->info.size - d->offset);
        switch (d->malformed) {
        case 1:
            span->offset = UINT64_MAX;
            break;
        case 2:
            span->length = 0;
            break;
        case 3:
            span->generation++;
            break;
        case 4:
            span->length++;
            break;
        case 5:
            span->flags = GIM_MIG_SHMEM_SPAN_EOF;
            break;
        }
        d->lease = *span;
        if (d->multi) {
            g_assert_cmpuint(d->active_leases, <, d->max_leases);
            d->leases[span->token % G_N_ELEMENTS(d->leases)] = *span;
            d->active_leases++;
            d->offset = (span->offset + span->length) % d->info.size;
        }
        d->active = true;
        return 0;
    }
    case GIM_MIG_SHMEM_RELEASE:
    case GIM_MIG_SHMEM_COMMIT:
        g_assert_cmpuint(cmd, ==, d->source ? GIM_MIG_SHMEM_RELEASE :
                                             GIM_MIG_SHMEM_COMMIT);
        g_assert_true(d->active);
        if (d->multi) {
            struct gim_mig_shmem_span *span = arg;
            struct gim_mig_shmem_span *saved =
                &d->leases[span->token % G_N_ELEMENTS(d->leases)];

            g_assert_cmpmem(arg, sizeof(*saved), saved, sizeof(*saved));
            memset(saved, 0, sizeof(*saved));
            d->active_leases--;
            d->active = d->active_leases != 0;
        } else {
            g_assert_cmpmem(arg, sizeof(d->lease), &d->lease, sizeof(d->lease));
            d->offset = (d->lease.offset + d->lease.length) % d->info.size;
            d->active = false;
        }
        d->finish_count++;
        return 0;
    default:
        g_assert_not_reached();
    }
}

static void *fake_map(void *opaque, int fd, size_t size, int prot, Error **errp)
{
    FakeDriver *d = opaque;
    void *ptr;

    g_assert_cmpint(fd, ==, d->exported_fd);
    if (d->map_error) {
        error_setg(errp, "injected mapping failure");
        return NULL;
    }
    ptr = mmap(NULL, size, prot, MAP_SHARED, fd, 0);
    g_assert_true(ptr != MAP_FAILED);
    d->mapped = true;
    d->prot = prot;
    return ptr;
}

static void fake_unmap(void *opaque, void *addr, size_t size)
{
    FakeDriver *d = opaque;

    g_assert_true(d->mapped);
    g_assert_cmpint(munmap(addr, size), ==, 0);
    d->mapped = false;
    d->unmap_count++;
}

static void fake_close(void *opaque, int fd)
{
    FakeDriver *d = opaque;

    if (fd == d->control_fd) {
        g_assert_cmpint(close(fd), ==, 0);
        d->control_fd = -1;
        d->data_close_count++;
        return;
    }
    g_assert_cmpint(fd, ==, d->exported_fd);
    g_assert_cmpint(close(fd), ==, 0);
    d->close_count++;
}

static int fake_wait(void *opaque, int fd, bool source, int timeout_ms)
{
    FakeDriver *d = opaque;

    g_assert_cmpint(fd, ==, d->control_fd);
    g_assert_cmpint(source, ==, d->source);
    d->wait_timeout = timeout_ms;
    if (d->wait_delay_us) {
        g_usleep(d->wait_delay_us);
    }
    return d->wait_result;
}

static int fake_duplicate(void *opaque, int fd)
{
    FakeDriver *d = opaque;

    g_assert_cmpint(fd, ==, 12345);
    if (d->duplicate_error) {
        return -EMFILE;
    }
    d->control_fd = fcntl(d->memfd, F_DUPFD_CLOEXEC, 0);
    g_assert_cmpint(d->control_fd, >=, 0);
    return d->control_fd;
}

static const VFIOMigrationShmemOps fake_ops = {
    .control = fake_control,
    .map = fake_map,
    .unmap = fake_unmap,
    .close = fake_close,
    .wait = fake_wait,
    .duplicate = fake_duplicate,
};

static VFIOMigrationShmem *open_fake(FakeDriver *d)
{
    VFIOMigrationShmem *s = NULL;

    g_assert_cmpint(vfio_migration_shmem_open(&s, 12345, d->source, false,
                                             &fake_ops, d, &error_abort),
                    ==, 1);
    g_assert_nonnull(s);
    vfio_migration_shmem_set_name(s, "test-vfio");
    return s;
}

static void test_transfer(gconstpointer opaque)
{
    bool source = GPOINTER_TO_INT(opaque);
    FakeDriver d;
    VFIOMigrationShmem *s;
    VFIOMigrationShmemStats stats;
    uint8_t *buf, *other;
    size_t size, other_size;

    fake_init(&d, source);
    s = open_fake(&d);
    g_assert_cmpint(d.prot, ==, source ? PROT_READ : PROT_READ | PROT_WRITE);
    d.offset = d.info.size - 128;
    memset(d.driver_map + d.offset, 0x5a, 128);
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size), ==, 1);
    g_assert_cmpuint(size, ==, 128);
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &other, &other_size),
                    ==, -EBUSY);
    if (source) {
        g_assert_cmpmem(buf, size, d.driver_map + d.offset, size);
    } else {
        memset(buf, 0xa5, size);
        g_assert_cmpmem(buf, size, d.driver_map + d.offset, size);
    }
    g_assert_cmpint(vfio_migration_shmem_finish(s), ==, 0);
    g_assert_cmpint(vfio_migration_shmem_finish(s), ==, -EINVAL);
    g_assert_cmpuint(d.offset, ==, 0);
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size), ==, 1);
    g_assert_cmpuint(size, ==, 512);
    g_assert_cmpint(vfio_migration_shmem_finish(s), ==, 0);
    vfio_migration_shmem_get_stats(s, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 640);
    g_assert_cmpuint(stats.compat_bytes, ==, 0);
    g_assert_cmpuint(stats.copied_bytes, ==, 0);
    g_assert_cmpuint(stats.acquired_leases, ==, 2);
    g_assert_cmpuint(stats.completed_leases, ==, 2);
    g_assert_cmpuint(stats.active_leases, ==, 0);
    g_assert_cmpuint(stats.peak_leases, ==, 1);
    g_assert_cmpuint(stats.abandoned_leases, ==, 0);
    g_assert_cmpuint(stats.failed_leases, ==, 0);
    g_assert_cmpuint(stats.poll_calls, ==, 0);
    vfio_migration_shmem_close(&s);
    vfio_migration_shmem_close(&s);
    g_assert_null(s);
    g_assert_cmpint(d.finish_count, ==, 2);
    g_assert_cmpint(d.close_count, ==, 1);
    g_assert_cmpint(d.unmap_count, ==, 1);
    fake_destroy(&d);
}

static void test_setup_failures(void)
{
    const unsigned long cmds[] = {
        GIM_MIG_SHMEM_QUERY, GIM_MIG_SHMEM_GET_BUFFER, GIM_MIG_SHMEM_SET_MODE,
    };

    for (size_t i = 0; i < G_N_ELEMENTS(cmds); i++) {
        FakeDriver d;
        VFIOMigrationShmem *s = NULL;
        Error *err = NULL;
        int ret;

        fake_init(&d, true);
        d.fail_cmd = cmds[i];
        d.fail_errno = ENOTTY;
        ret = vfio_migration_shmem_open(&s, 12345, true, false,
                                        &fake_ops, &d, &err);
        g_assert_cmpint(ret, ==, i ? -ENOTTY : 0);
        g_assert_null(s);
        g_assert_cmpint(d.close_count, ==, i == 2);
        g_assert_cmpint(d.unmap_count, ==, i == 2);
        if (i) {
            g_assert_nonnull(err);
            error_free(err);
        } else {
            g_assert_null(err);
        }
        fake_destroy(&d);
    }
}

static void test_mapping_failure(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s = NULL;
    Error *err = NULL;

    fake_init(&d, true);
    d.map_error = true;
    g_assert_cmpint(vfio_migration_shmem_open(&s, 12345, true, false,
                                             &fake_ops, &d, &err), ==, -EIO);
    g_assert_nonnull(err);
    error_free(err);
    g_assert_null(s);
    g_assert_cmpint(d.mode_count, ==, 0);
    g_assert_cmpint(d.close_count, ==, 1);
    fake_destroy(&d);
}

static void test_legacy_query(void)
{
    for (int legacy = 0; legacy < 2; legacy++) {
        FakeDriver d;
        VFIOMigrationShmem *s = NULL;
        Error *err = NULL;

        fake_init(&d, true);
        d.fail_cmd = GIM_MIG_SHMEM_QUERY;
        d.fail_errno = EINVAL;
        g_assert_cmpint(vfio_migration_shmem_open(&s, 12345, true, legacy,
                                                 &fake_ops, &d, &err),
                        ==, legacy ? 0 : -EINVAL);
        g_assert_null(s);
        g_assert_cmpint(d.mode_count, ==, 0);
        if (legacy) {
            g_assert_null(err);
        } else {
            g_assert_nonnull(err);
            error_free(err);
        }
        fake_destroy(&d);
    }
}

static void test_invalid_info(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s = NULL;
    Error *err = NULL;

    fake_init(&d, true);
    d.info.max_transfer = d.info.size + 1;
    g_assert_cmpint(vfio_migration_shmem_open(&s, 12345, true, false,
                                             &fake_ops, &d, &err), ==, -EINVAL);
    g_assert_nonnull(err);
    error_free(err);
    g_assert_cmpint(d.close_count, ==, 0);
    g_assert_cmpint(d.mode_count, ==, 0);
    fake_destroy(&d);
}

static void test_invalid_span(void)
{
    for (int bad = 1; bad <= 5; bad++) {
        FakeDriver d;
        VFIOMigrationShmem *s;
        VFIOMigrationShmemStats stats;
        uint8_t *buf;
        size_t size;

        fake_init(&d, true);
        s = open_fake(&d);
        d.malformed = bad;
        g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size),
                        ==, -EINVAL);
        g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size),
                        ==, -EIO);
        vfio_migration_shmem_get_stats(s, &stats);
        g_assert_cmpuint(stats.acquire_errors, ==, 1);
        g_assert_cmpuint(stats.acquired_leases, ==, 0);
        g_assert_cmpuint(stats.shared_bytes, ==, 0);
        vfio_migration_shmem_close(&s);
        g_assert_cmpint(d.finish_count, ==, 0);
        fake_destroy(&d);
    }
}

static void test_unfinished_lease(gconstpointer opaque)
{
    bool source = GPOINTER_TO_INT(opaque);
    FakeDriver d;
    VFIOMigrationShmem *s;
    uint8_t *buf;
    size_t size;

    fake_init(&d, source);
    s = open_fake(&d);
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size), ==, 1);
    /* Model failed network I/O: do not acknowledge any bytes to the driver. */
    if (!source) {
        memset(buf, 0xcc, size / 2);
    }
    vfio_migration_shmem_close(&s);
    g_assert_true(d.active);
    g_assert_cmpint(d.finish_count, ==, 0);
    fake_destroy(&d);
}

static void test_finish_failure(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s;
    VFIOMigrationShmemStats stats;
    uint8_t *buf;
    size_t size;

    fake_init(&d, false);
    s = open_fake(&d);
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size), ==, 1);
    d.fail_cmd = GIM_MIG_SHMEM_COMMIT;
    d.fail_errno = EIO;
    g_assert_cmpint(vfio_migration_shmem_finish(s), ==, -EIO);
    vfio_migration_shmem_get_stats(s, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 0);
    g_assert_cmpuint(stats.completed_leases, ==, 0);
    g_assert_cmpuint(stats.failed_leases, ==, 1);
    g_assert_cmpuint(stats.finish_errors, ==, 1);
    g_assert_cmpuint(stats.abandoned_leases, ==, 0);
    d.fail_cmd = 0;
    g_assert_cmpint(vfio_migration_shmem_finish(s), ==, -EIO);
    vfio_migration_shmem_close(&s);
    g_assert_cmpint(d.finish_count, ==, 0);
    fake_destroy(&d);
}

static void test_empty_and_wait(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s;
    VFIOMigrationShmemStats stats;
    uint8_t *buf;
    size_t size;

    fake_init(&d, true);
    s = open_fake(&d);
    d.fail_cmd = GIM_MIG_SHMEM_PEEK;
    d.fail_errno = ENOMSG;
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size),
                    ==, -ENOMSG);
    d.fail_errno = EAGAIN;
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size),
                    ==, -EAGAIN);
    d.wait_delay_us = 1000;
    g_assert_cmpint(vfio_migration_shmem_wait(s, 50), ==, 0);
    d.wait_delay_us = 0;
    g_assert_cmpint(d.wait_timeout, ==, 50);
    d.wait_result = -EIO;
    g_assert_cmpint(vfio_migration_shmem_wait(s, 50), ==, -EIO);
    d.wait_result = -EINTR;
    g_assert_cmpint(vfio_migration_shmem_wait(s, 50), ==, -EINTR);
    d.wait_result = 1;
    g_assert_cmpint(vfio_migration_shmem_wait(s, 50), ==, 1);
    d.fail_cmd = 0;
    d.eof = true;
    g_assert_cmpint(vfio_migration_shmem_acquire(s, 512, &buf, &size), ==, 0);
    g_assert_null(buf);
    g_assert_cmpuint(size, ==, 0);
    vfio_migration_shmem_get_stats(s, &stats);
    g_assert_cmpuint(stats.driver_eagain, ==, 1);
    g_assert_cmpuint(stats.precopy_empty, ==, 1);
    g_assert_cmpuint(stats.acquire_errors, ==, 0);
    g_assert_cmpuint(stats.poll_calls, ==, 4);
    g_assert_cmpuint(stats.poll_timeouts, ==, 1);
    g_assert_cmpuint(stats.poll_errors, ==, 1);
    g_assert_cmpuint(stats.poll_interrupts, ==, 1);
    g_assert_cmpuint(stats.poll_cancelled, ==, 0);
    g_assert_cmpuint(stats.poll_wait_ns, >, 0);
    vfio_migration_shmem_close(&s);
    fake_destroy(&d);
}

static VFIOMigrationShmem *open_fake_multi(FakeDriver *d)
{
    VFIOMigrationShmem *s = NULL;

    d->info.features |= GIM_MIG_SHMEM_CAP_MULTI;
    g_assert_cmpint(vfio_migration_shmem_open_multi(&s, 12345, d->source,
                                                  false, &fake_ops, d,
                                                  &error_abort), ==, 1);
    g_assert_true(vfio_migration_shmem_is_multi(s));
    g_assert_cmpuint(vfio_migration_shmem_max_leases(s), ==, d->max_leases);
    vfio_migration_shmem_set_name(s, "test-vfio-multi");
    return s;
}

static void test_multi_transfer(gconstpointer opaque)
{
    bool source = GPOINTER_TO_INT(opaque);
    FakeDriver d;
    VFIOMigrationShmem *s;
    VFIOMigrationShmemLease *first = NULL, *second = NULL, *extra = NULL;
    VFIOMigrationShmemStats stats;
    uint8_t *a, *b, *unused;
    size_t len, unused_len;

    fake_init(&d, source);
    d.max_leases = 2;
    s = open_fake_multi(&d);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &first,
                                                     &a, &len), ==, 1);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &second,
                                                     &b, &len), ==, 1);
    g_assert_true(b == a + 512);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &extra,
                                                     &unused, &unused_len),
                    ==, -EAGAIN);
    g_assert_null(extra);
    vfio_migration_shmem_get_stats(s, &stats);
    g_assert_cmpuint(stats.active_leases, ==, 2);
    g_assert_cmpuint(stats.peak_leases, ==, 2);
    g_assert_cmpuint(stats.lease_limit_hits, ==, 1);
    g_assert_cmpuint(stats.driver_eagain, ==, 0);
    if (!source) {
        memset(a, 0x12, 512);
        memset(b, 0x34, 512);
        g_assert_cmpmem(d.driver_map, 512, a, 512);
        g_assert_cmpmem(d.driver_map + 512, 512, b, 512);
    }
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&second, true), ==, 0);
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&first, true), ==, 0);
    g_assert_null(first);
    g_assert_null(second);
    g_assert_cmpint(d.finish_count, ==, 2);
    vfio_migration_shmem_get_stats(s, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 1024);
    g_assert_cmpuint(stats.completed_leases, ==, 2);
    g_assert_cmpuint(stats.active_leases, ==, 0);
    g_assert_cmpuint(stats.peak_leases, ==, 2);
    vfio_migration_shmem_close(&s);
    g_assert_cmpint(d.data_close_count, ==, 1);
    fake_destroy(&d);
}

static void test_multi_close_pending(gconstpointer opaque)
{
    FakeDriver d;
    VFIOMigrationShmem *s;
    VFIOMigrationShmemLease *first = NULL, *second = NULL;
    uint8_t *a, *b;
    size_t len;

    fake_init(&d, GPOINTER_TO_INT(opaque));
    s = open_fake_multi(&d);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &first,
                                                     &a, &len), ==, 1);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &second,
                                                     &b, &len), ==, 1);
    vfio_migration_shmem_close(&s);
    g_assert_null(s);
    g_assert_true(d.mapped);
    g_assert_cmpint(fcntl(d.control_fd, F_GETFD), >=, 0);
    g_assert_cmpmem(a, 512, d.driver_map, 512);
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&second, true),
                    ==, -ECANCELED);
    g_assert_true(d.mapped);
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&first, true),
                    ==, -ECANCELED);
    g_assert_cmpint(d.finish_count, ==, 0);
    g_assert_cmpint(d.unmap_count, ==, 1);
    g_assert_cmpint(d.data_close_count, ==, 1);
    fake_destroy(&d);
}

static void test_multi_failed_transfer(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s;
    VFIOMigrationShmemLease *first = NULL, *second = NULL;
    VFIOMigrationShmemStats stats;
    uint8_t *buf;
    size_t len;

    fake_init(&d, false);
    s = open_fake_multi(&d);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &first,
                                                     &buf, &len), ==, 1);
    memset(buf, 0x9a, 128); /* Model a truncated network transfer. */
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &second,
                                                     &buf, &len), ==, 1);
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&first, false),
                    ==, -ECANCELED);
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&second, true),
                    ==, -ECANCELED);
    g_assert_cmpint(vfio_migration_shmem_wait(s, 50), ==, -ECANCELED);
    vfio_migration_shmem_get_stats(s, &stats);
    g_assert_cmpuint(stats.acquired_leases, ==, 2);
    g_assert_cmpuint(stats.abandoned_leases, ==, 2);
    g_assert_cmpuint(stats.completed_leases, ==, 0);
    g_assert_cmpuint(stats.shared_bytes, ==, 0);
    g_assert_cmpuint(stats.active_leases, ==, 0);
    g_assert_cmpuint(stats.failed_leases, ==, 0);
    g_assert_cmpuint(stats.poll_calls, ==, 0);
    g_assert_cmpuint(stats.poll_cancelled, ==, 1);
    g_assert_cmpint(d.finish_count, ==, 0);
    vfio_migration_shmem_close(&s);
    fake_destroy(&d);
}

static void test_multi_invalid_span(void)
{
    for (int bad = 0; bad < 3; bad++) {
        FakeDriver d;
        VFIOMigrationShmem *s;
        VFIOMigrationShmemLease *first = NULL, *second = NULL;
        uint8_t *buf;
        size_t len;

        fake_init(&d, true);
        s = open_fake_multi(&d);
        g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &first,
                                                         &buf, &len), ==, 1);
        if (bad == 0) {
            d.offset = 0; /* Overlap an outstanding network read. */
        } else if (bad == 1) {
            d.next_token = 0; /* Duplicate a live identity. */
        } else {
            d.eof = true; /* EOF while a borrowed span is outstanding. */
        }
        g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512, &second,
                                                         &buf, &len),
                        ==, -EINVAL);
        g_assert_null(second);
        g_assert_cmpint(vfio_migration_shmem_finish_lease(&first, true),
                        ==, -EIO);
        g_assert_cmpint(d.finish_count, ==, 0);
        vfio_migration_shmem_close(&s);
        fake_destroy(&d);
    }
}

static void test_multi_negotiation(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s = NULL;
    Error *err = NULL;

    fake_init(&d, true);
    g_assert_cmpint(vfio_migration_shmem_open_multi(&s, 12345, true, false,
                                                  &fake_ops, &d, &err), ==, 0);
    g_assert_null(err);
    d.info.features |= GIM_MIG_SHMEM_CAP_MULTI;
    d.max_leases = 1;
    g_assert_cmpint(vfio_migration_shmem_open_multi(&s, 12345, true, false,
                                                  &fake_ops, &d, &err),
                    ==, -EINVAL);
    g_clear_pointer(&err, error_free);
    d.max_leases = 4;
    d.fail_cmd = GIM_MIG_SHMEM_QUERY_MULTI;
    d.fail_errno = EOPNOTSUPP;
    g_assert_cmpint(vfio_migration_shmem_open_multi(&s, 12345, true, false,
                                                  &fake_ops, &d, &err),
                    ==, -EOPNOTSUPP);
    g_assert_nonnull(err);
    error_free(err);
    g_assert_cmpint(d.mode_count, ==, 0);
    g_assert_cmpint(d.control_fd, ==, -1);
    fake_destroy(&d);
}

static void test_duplicate_failure(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s = NULL;
    Error *err = NULL;

    fake_init(&d, true);
    d.duplicate_error = true;
    g_assert_cmpint(vfio_migration_shmem_open(&s, 12345, true, false,
                                             &fake_ops, &d, &err), ==, -EMFILE);
    g_assert_nonnull(err);
    error_free(err);
    g_assert_null(s);
    g_assert_cmpint(d.mode_count, ==, 0);
    g_assert_cmpint(d.close_count, ==, 0);
    fake_destroy(&d);
}

static void test_wait_reference(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s, *waiter;

    fake_init(&d, true);
    s = open_fake_multi(&d);
    waiter = vfio_migration_shmem_ref(s);
    vfio_migration_shmem_close(&s);
    g_assert_true(d.mapped);
    g_assert_cmpint(vfio_migration_shmem_wait(waiter, 50), ==, -ECANCELED);
    vfio_migration_shmem_unref(waiter);
    g_assert_cmpint(d.unmap_count, ==, 1);
    fake_destroy(&d);
}

typedef struct FinishThread {
    QemuThread thread;
    QemuSemaphore *start;
    VFIOMigrationShmemLease *lease;
    int result;
} FinishThread;

static void *finish_thread(void *opaque)
{
    FinishThread *thread = opaque;

    qemu_sem_wait(thread->start);
    thread->result = vfio_migration_shmem_finish_lease(&thread->lease, true);
    return NULL;
}

static void test_multi_concurrent_close(void)
{
    FakeDriver d;
    VFIOMigrationShmem *s;
    QemuSemaphore start;
    FinishThread threads[4] = { 0 };
    uint8_t *buf;
    size_t len;

    fake_init(&d, true);
    s = open_fake_multi(&d);
    qemu_sem_init(&start, 0);
    for (size_t i = 0; i < G_N_ELEMENTS(threads); i++) {
        threads[i].start = &start;
        g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 512,
                                  &threads[i].lease, &buf, &len), ==, 1);
        qemu_thread_create(&threads[i].thread, "shmem-completion",
                           finish_thread, &threads[i], QEMU_THREAD_JOINABLE);
    }
    vfio_migration_shmem_close(&s);
    g_assert_true(d.mapped);
    for (size_t i = 0; i < G_N_ELEMENTS(threads); i++) {
        qemu_sem_post(&start);
    }
    for (size_t i = 0; i < G_N_ELEMENTS(threads); i++) {
        qemu_thread_join(&threads[i].thread);
        g_assert_cmpint(threads[i].result, ==, -ECANCELED);
    }
    qemu_sem_destroy(&start);
    g_assert_cmpint(d.finish_count, ==, 0);
    g_assert_cmpint(d.data_close_count, ==, 1);
    g_assert_cmpint(d.unmap_count, ==, 1);
    fake_destroy(&d);
}

static void test_copied_stats(gconstpointer opaque)
{
    int result = GPOINTER_TO_INT(opaque);
    FakeDriver d;
    VFIOMigrationShmem *s, *observer;
    VFIOMigrationShmemLease *lease = NULL;
    VFIOMigrationShmemStats stats;
    uint8_t *buf;
    size_t size;

    fake_init(&d, false);
    s = open_fake_multi(&d);
    observer = vfio_migration_shmem_ref(s);
    g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 128, &lease,
                                                     &buf, &size), ==, 1);
    memset(buf, 0x23, size);
    vfio_migration_shmem_lease_mark_copied(lease);
    if (result == -EIO) {
        d.fail_cmd = GIM_MIG_SHMEM_COMMIT;
        d.fail_errno = EIO;
    } else if (result == -ECANCELED) {
        /* The copy happened, but owner cleanup prevents its late COMMIT. */
        vfio_migration_shmem_close(&s);
    }
    g_assert_cmpint(vfio_migration_shmem_finish_lease(&lease, true),
                    ==, result);
    if (!result) {
        /* A shared session can contain direct and compatibility traffic. */
        g_assert_cmpint(vfio_migration_shmem_acquire_lease(s, 128, &lease,
                                                         &buf, &size), ==, 1);
        g_assert_cmpint(vfio_migration_shmem_finish_lease(&lease, true), ==, 0);
    }
    vfio_migration_shmem_close(&s);
    vfio_migration_shmem_get_stats(observer, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, result ? 0 : 128);
    g_assert_cmpuint(stats.compat_bytes, ==, result ? 0 : 128);
    g_assert_cmpuint(stats.copied_bytes, ==, 128);
    g_assert_cmpuint(stats.completed_leases, ==, result ? 0 : 2);
    g_assert_cmpuint(stats.abandoned_leases, ==, result == -ECANCELED);
    g_assert_cmpuint(stats.failed_leases, ==, result == -EIO);
    g_assert_cmpuint(stats.finish_errors, ==, result == -EIO);
    g_assert_cmpuint(stats.active_leases, ==, 0);
    g_assert_cmpuint(stats.peak_leases, ==, 1);
    /* Normal close after successful completion does not invent a cancel. */
    g_assert_cmpuint(stats.poll_cancelled, ==, 0);
    vfio_migration_shmem_unref(observer);
    fake_destroy(&d);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_data_func("/vfio-shmem/source", GINT_TO_POINTER(true),
                         test_transfer);
    g_test_add_data_func("/vfio-shmem/target", GINT_TO_POINTER(false),
                         test_transfer);
    g_test_add_func("/vfio-shmem/setup-failures", test_setup_failures);
    g_test_add_func("/vfio-shmem/mapping-failure", test_mapping_failure);
    g_test_add_func("/vfio-shmem/legacy-query", test_legacy_query);
    g_test_add_func("/vfio-shmem/invalid-info", test_invalid_info);
    g_test_add_func("/vfio-shmem/invalid-span", test_invalid_span);
    g_test_add_data_func("/vfio-shmem/source-abort", GINT_TO_POINTER(true),
                         test_unfinished_lease);
    g_test_add_data_func("/vfio-shmem/target-abort", GINT_TO_POINTER(false),
                         test_unfinished_lease);
    g_test_add_func("/vfio-shmem/finish-failure", test_finish_failure);
    g_test_add_func("/vfio-shmem/empty-and-wait", test_empty_and_wait);
    g_test_add_data_func("/vfio-shmem/multi/source", GINT_TO_POINTER(true),
                         test_multi_transfer);
    g_test_add_data_func("/vfio-shmem/multi/target", GINT_TO_POINTER(false),
                         test_multi_transfer);
    g_test_add_data_func("/vfio-shmem/multi/source-close",
                         GINT_TO_POINTER(true),
                         test_multi_close_pending);
    g_test_add_data_func("/vfio-shmem/multi/target-close",
                         GINT_TO_POINTER(false),
                         test_multi_close_pending);
    g_test_add_func("/vfio-shmem/multi/truncated", test_multi_failed_transfer);
    g_test_add_func("/vfio-shmem/multi/invalid-span", test_multi_invalid_span);
    g_test_add_func("/vfio-shmem/multi/negotiation", test_multi_negotiation);
    g_test_add_func("/vfio-shmem/duplicate-failure", test_duplicate_failure);
    g_test_add_func("/vfio-shmem/multi/wait-reference", test_wait_reference);
    g_test_add_func("/vfio-shmem/multi/concurrent-close",
                     test_multi_concurrent_close);
    g_test_add_data_func("/vfio-shmem/stats/copied", GINT_TO_POINTER(0),
                         test_copied_stats);
    g_test_add_data_func("/vfio-shmem/stats/copied-failure",
                         GINT_TO_POINTER(-EIO), test_copied_stats);
    g_test_add_data_func("/vfio-shmem/stats/copied-close",
                         GINT_TO_POINTER(-ECANCELED), test_copied_stats);
    return g_test_run();
}
