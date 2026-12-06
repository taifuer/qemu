/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise the production receive scheduler through real QIO channel reads. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/lockable.h"
#include "qemu/module.h"
#include "qemu/thread.h"
#include "io/channel-buffer.h"
#include "hw/vfio/gim-mig-shmem.h"
#include "hw/vfio/migration-multifd-recv.h"

#define RING_SLOTS 4
#define DATA_FD 101
#define DUP_FD 102
#define BUFFER_FD 103
#define NEXT_TAG UINT64_C(0x70dce1229ab35f48)

typedef struct RingSlot {
    struct gim_mig_shmem_span span;
    bool done;
} RingSlot;

/*
 * The host double implements only bounded reserve/commit/prefix consumption.
 * It does not emulate VFIO, GPU commands or DMA. Backend validation, mapping
 * references, admission and all channel I/O are the production implementation.
 */
typedef struct TestRing {
    QemuMutex lock;
    QemuCond cond;
    QemuSemaphore waiting;
    uint8_t *memory;
    size_t capacity;
    size_t max_transfer;
    size_t cursor;
    size_t used;
    uint64_t token;
    RingSlot slots[RING_SLOTS];
    unsigned head;
    unsigned count;
    unsigned reserves;
    unsigned commits;
    unsigned unmaps;
    unsigned closes;
    bool hold_consumer;
    bool interrupt_reserve;
    bool fail_commit;
    GByteArray *consumed;
    GArray *commit_order;
    VFIOMigrationShmem *shmem;
    VFIOMultifdRecv *recv;
} TestRing;

static void ring_consume(TestRing *r)
{
    while (r->count && r->slots[r->head].done && !r->hold_consumer) {
        RingSlot *slot = &r->slots[r->head];

        g_byte_array_append(r->consumed, r->memory + slot->span.offset,
                            slot->span.length);
        r->used -= slot->span.length;
        memset(slot, 0, sizeof(*slot));
        r->head = (r->head + 1) % RING_SLOTS;
        r->count--;
    }
    qemu_cond_broadcast(&r->cond);
}

static int ring_control(void *opaque, int fd, unsigned long cmd, void *arg)
{
    TestRing *r = opaque;
    QEMU_LOCK_GUARD(&r->lock);

    if (cmd == GIM_MIG_SHMEM_QUERY) {
        g_assert_cmpint(fd, ==, DATA_FD);
        *(struct gim_mig_shmem_info *)arg = (struct gim_mig_shmem_info) {
            .argsz = sizeof(struct gim_mig_shmem_info),
            .flags = GIM_MIG_SHMEM_TARGET,
            .version = GIM_MIG_SHMEM_VERSION,
            .signature = GIM_MIG_SHMEM_SIGNATURE,
            .features = GIM_MIG_SHMEM_CAP_SHARED | GIM_MIG_SHMEM_CAP_MULTI,
            .size = r->capacity,
            .max_transfer = r->max_transfer,
            .generation = 1,
        };
        return 0;
    }
    if (cmd == GIM_MIG_SHMEM_QUERY_MULTI) {
        g_assert_cmpint(fd, ==, DATA_FD);
        ((struct gim_mig_shmem_multi_info *)arg)->max_leases = RING_SLOTS;
        return 0;
    }
    g_assert_cmpint(fd, ==, DUP_FD);
    switch (cmd) {
    case GIM_MIG_SHMEM_GET_BUFFER:
        ((struct gim_mig_shmem_buffer *)arg)->fd = BUFFER_FD;
        return 0;
    case GIM_MIG_SHMEM_SET_MODE:
        g_assert_cmpuint(((struct gim_mig_shmem_mode *)arg)->mode, ==,
                         GIM_MIG_SHMEM_MODE_SHARED_MULTI);
        return 0;
    case GIM_MIG_SHMEM_RESERVE:
    {
        struct gim_mig_shmem_span *span = arg;
        RingSlot *slot;

        if (r->interrupt_reserve) {
            r->interrupt_reserve = false;
            return -EINTR;
        }
        if (r->used == r->capacity || r->count == RING_SLOTS) {
            return -EAGAIN;
        }
        span->length = MIN(span->length, r->capacity - r->used);
        span->length = MIN(span->length, r->capacity - r->cursor);
        span->offset = r->cursor;
        span->token = ++r->token;
        r->cursor = (r->cursor + span->length) % r->capacity;
        r->used += span->length;
        slot = &r->slots[(r->head + r->count++) % RING_SLOTS];
        slot->span = *span;
        slot->done = false;
        r->reserves++;
        return 0;
    }
    case GIM_MIG_SHMEM_COMMIT:
    {
        struct gim_mig_shmem_span *span = arg;

        if (r->fail_commit) {
            return -EIO;
        }
        for (unsigned i = 0; i < r->count; i++) {
            RingSlot *slot = &r->slots[(r->head + i) % RING_SLOTS];

            if (slot->span.token == span->token) {
                g_assert_false(slot->done);
                g_assert_cmpmem(span, sizeof(*span),
                                &slot->span, sizeof(slot->span));
                slot->done = true;
                r->commits++;
                g_array_append_val(r->commit_order, span->token);
                ring_consume(r);
                return 0;
            }
        }
        g_assert_not_reached();
    }
    default:
        g_assert_not_reached();
    }
}

static void *ring_map(void *opaque, int fd, size_t size, int prot, Error **errp)
{
    TestRing *r = opaque;

    g_assert_cmpint(fd, ==, BUFFER_FD);
    g_assert_cmpuint(size, ==, r->capacity);
    return r->memory;
}

static void ring_unmap(void *opaque, void *addr, size_t size)
{
    TestRing *r = opaque;

    g_assert_true(addr == r->memory);
    g_assert_cmpuint(size, ==, r->capacity);
    r->unmaps++;
}

static int ring_duplicate(void *opaque, int fd)
{
    g_assert_cmpint(fd, ==, DATA_FD);
    return DUP_FD;
}

static void ring_close(void *opaque, int fd)
{
    TestRing *r = opaque;

    g_assert_true(fd == DUP_FD || fd == BUFFER_FD);
    r->closes++;
}

static int ring_wait(void *opaque, int fd, bool source, int timeout_ms)
{
    TestRing *r = opaque;
    QEMU_LOCK_GUARD(&r->lock);

    g_assert_cmpint(fd, ==, DUP_FD);
    g_assert_false(source);
    qemu_sem_post(&r->waiting);
    if (r->used == r->capacity || r->count == RING_SLOTS) {
        qemu_cond_timedwait(&r->cond, &r->lock, timeout_ms);
    }
    return r->used < r->capacity && r->count < RING_SLOTS;
}

static const VFIOMigrationShmemOps ring_ops = {
    .control = ring_control,
    .map = ring_map,
    .unmap = ring_unmap,
    .close = ring_close,
    .wait = ring_wait,
    .duplicate = ring_duplicate,
};

static void ring_init(TestRing *r, size_t max_transfer)
{
    memset(r, 0, sizeof(*r));
    qemu_mutex_init(&r->lock);
    qemu_cond_init(&r->cond);
    qemu_sem_init(&r->waiting, 0);
    r->capacity = qemu_real_host_page_size();
    r->max_transfer = max_transfer ?: r->capacity;
    r->memory = g_malloc0(r->capacity);
    r->consumed = g_byte_array_new();
    r->commit_order = g_array_new(false, false, sizeof(uint64_t));
    g_assert_cmpint(vfio_migration_shmem_open_multi(&r->shmem, DATA_FD,
                     false, false, &ring_ops, r, &error_abort), ==, 1);
    vfio_migration_shmem_set_name(r->shmem, "test-receiver");
    r->recv = vfio_multifd_recv_new();
    vfio_multifd_recv_set_shared(r->recv, r->shmem);
}

static void ring_destroy(TestRing *r)
{
    vfio_multifd_recv_free(r->recv);
    vfio_migration_shmem_close(&r->shmem);
    g_assert_cmpuint(r->unmaps, ==, 1);
    g_assert_cmpuint(r->closes, ==, 2);
    g_byte_array_unref(r->consumed);
    g_array_unref(r->commit_order);
    g_free(r->memory);
    qemu_sem_destroy(&r->waiting);
    qemu_cond_destroy(&r->cond);
    qemu_mutex_destroy(&r->lock);
}

#define TYPE_RING_INPUT "test-vfio-ring-input"
OBJECT_DECLARE_SIMPLE_TYPE(RingInput, RING_INPUT)

struct RingInput {
    QIOChannelBuffer parent;
    TestRing *ring;
    QemuSemaphore read_entered;
    QemuSemaphore allow_read;
    bool block_once;
    size_t max_chunk;
    size_t direct_bytes;
};

static QIOChannelClass *ring_input_parent_class;

static ssize_t ring_input_readv(QIOChannel *ioc, const struct iovec *iov,
                               size_t niov, int **fds, size_t *nfds,
                               int flags, Error **errp)
{
    RingInput *in = RING_INPUT(ioc);
    struct iovec part;
    ssize_t ret;

    g_assert_cmpuint(niov, ==, 1);
    if (in->block_once) {
        in->block_once = false;
        qemu_sem_post(&in->read_entered);
        qemu_sem_wait(&in->allow_read);
    }
    part = iov[0];
    if (in->max_chunk) {
        part.iov_len = MIN(part.iov_len, in->max_chunk);
    }
    ret = ring_input_parent_class->io_readv(ioc, &part, 1, fds, nfds,
                                            flags, errp);
    if (ret > 0) {
        uintptr_t target = (uintptr_t)part.iov_base;
        uintptr_t base = (uintptr_t)in->ring->memory;

        if (target >= base && target - base < in->ring->capacity) {
            g_assert_cmpuint(ret, <=, in->ring->capacity - (target - base));
            in->direct_bytes += ret;
        }
    }
    return ret;
}

static void ring_input_class_init(ObjectClass *klass, const void *data)
{
    ring_input_parent_class = QIO_CHANNEL_CLASS(object_class_get_parent(klass));
    QIO_CHANNEL_CLASS(klass)->io_readv = ring_input_readv;
}

static const TypeInfo ring_input_info = {
    .name = TYPE_RING_INPUT,
    .parent = TYPE_QIO_CHANNEL_BUFFER,
    .instance_size = sizeof(RingInput),
    .class_init = ring_input_class_init,
};

static RingInput *input_new(TestRing *r, size_t len, uint8_t seed)
{
    RingInput *in = RING_INPUT(object_new(TYPE_RING_INPUT));
    QIOChannelBuffer *bioc = QIO_CHANNEL_BUFFER(in);

    in->ring = r;
    qemu_sem_init(&in->read_entered, 0);
    qemu_sem_init(&in->allow_read, 0);
    bioc->data = g_malloc(len + sizeof(uint64_t));
    bioc->capacity = bioc->usage = len + sizeof(uint64_t);
    for (size_t i = 0; i < len; i++) {
        bioc->data[i] = seed + i * 37 + i / 251;
    }
    stq_be_p(bioc->data + len, NEXT_TAG);
    return in;
}

static void input_free(RingInput *in)
{
    qemu_sem_destroy(&in->read_entered);
    qemu_sem_destroy(&in->allow_read);
    object_unref(in);
}

typedef struct ReceiveJob {
    TestRing *ring;
    RingInput *input;
    uint32_t idx;
    size_t len;
    QemuThread thread;
    QemuSemaphore started;
    QemuSemaphore done;
    bool result;
    Error *err;
} ReceiveJob;

static void *receive_thread(void *opaque)
{
    ReceiveJob *job = opaque;
    bool direct;

    qemu_sem_post(&job->started);
    job->result = vfio_multifd_recv_prepare(job->ring->recv, job->idx,
                                           &direct, &job->err) && direct &&
                  vfio_multifd_recv_read(job->ring->recv, job->idx,
                                        QIO_CHANNEL(job->input), job->len,
                                        &job->err);
    qemu_sem_post(&job->done);
    return NULL;
}

static void job_start(ReceiveJob *job, TestRing *r, RingInput *in,
                      uint32_t idx, size_t len)
{
    *job = (ReceiveJob) { .ring = r, .input = in, .idx = idx, .len = len };
    qemu_sem_init(&job->started, 0);
    qemu_sem_init(&job->done, 0);
    qemu_thread_create(&job->thread, "vfio-recv-test", receive_thread, job,
                        QEMU_THREAD_JOINABLE);
    g_assert_cmpint(qemu_sem_timedwait(&job->started, 2000), ==, 0);
}

static void job_join(ReceiveJob *job, bool success)
{
    /* A progress regression fails instead of hanging the test suite. */
    g_assert_cmpint(qemu_sem_timedwait(&job->done, 2000), ==, 0);
    qemu_thread_join(&job->thread);
    g_assert_cmpint(job->result, ==, success);
    g_assert_cmpint(job->err != NULL, ==, !success);
    error_free(job->err);
    qemu_sem_destroy(&job->started);
    qemu_sem_destroy(&job->done);
}

/*
 * Wake without advancing the completed prefix until the worker has really
 * entered its condition wait. This avoids testing scheduler timing by sleep.
 * Call only while the test still holds the completed prefix at zero.
 */
static void wait_for_wait_stats(TestRing *r, VFIOMigrationShmemWait kind)
{
    int64_t deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    VFIOMigrationShmemStats stats;

    do {
        vfio_multifd_recv_complete(r->recv, 0);
        vfio_migration_shmem_get_stats(r->shmem, &stats);
        if (stats.waits[kind].calls && stats.waits[kind].wait_ns) {
            return;
        }
        g_usleep(1000);
    } while (g_get_monotonic_time() < deadline);
    g_error("Receive worker did not record its condition wait");
}

static void assert_consumed(TestRing *r, RingInput *first, size_t first_len,
                           RingInput *second, size_t second_len)
{
    g_assert_cmpuint(r->consumed->len, ==, first_len + second_len);
    g_assert_cmpmem(r->consumed->data, first_len,
                    QIO_CHANNEL_BUFFER(first)->data, first_len);
    if (second) {
        g_assert_cmpmem(r->consumed->data + first_len, second_len,
                        QIO_CHANNEL_BUFFER(second)->data, second_len);
    }
}

static void test_exact(void)
{
    TestRing r;
    RingInput *in;
    VFIOMigrationShmemStats stats;
    uint64_t tag;

    ring_init(&r, 1024);
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, 3107, 17);
    in->max_chunk = 127;
    g_assert_true(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 3107,
                                         &error_abort));
    g_assert_cmpuint(in->direct_bytes, ==, 3107);
    g_assert_cmpuint(QIO_CHANNEL_BUFFER(in)->offset, ==, 3107);
    g_assert_cmpint(qio_channel_read_all(QIO_CHANNEL(in), (char *)&tag,
                                         sizeof(tag), &error_abort), ==, 0);
    g_assert_cmpuint(be64_to_cpu(tag), ==, NEXT_TAG);
    assert_consumed(&r, in, 3107, NULL, 0);
    vfio_migration_shmem_get_stats(r.shmem, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 3107);
    g_assert_cmpuint(stats.compat_bytes, ==, 0);
    g_assert_cmpuint(stats.copied_bytes, ==, 0);
    g_assert_cmpuint(stats.completed_leases, ==, r.commits);
    g_assert_cmpuint(stats.peak_leases, ==, 1);
    input_free(in);
    ring_destroy(&r);
}

static void test_large_wrap(void)
{
    TestRing r;
    RingInput *in;
    size_t len;

    ring_init(&r, 0);
    r.cursor = r.capacity - 19;
    len = r.capacity * 3 + 67;
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, len, 32);
    g_assert_true(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), len,
                                         &error_abort));
    g_assert_cmpuint(in->direct_bytes, ==, len);
    g_assert_cmpuint(r.commits, >=, 5);
    assert_consumed(&r, in, len, NULL, 0);
    input_free(in);
    ring_destroy(&r);
}

static void test_reordered_parallel(void)
{
    TestRing r;
    RingInput *first, *second;
    ReceiveJob a, b;
    VFIOMigrationShmemStats stats;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    first = input_new(&r, 128, 1);
    second = input_new(&r, 128, 2);
    first->block_once = true;
    job_start(&b, &r, second, 1, 128);
    job_start(&a, &r, first, 0, 128);
    g_assert_cmpint(qemu_sem_timedwait(&first->read_entered, 2000), ==, 0);
    job_join(&b, true);
    /* The next packet finishes before the first one's final span is filled. */
    g_assert_cmpuint(r.commits, ==, 1);
    g_assert_cmpuint(g_array_index(r.commit_order, uint64_t, 0), ==, 2);
    g_assert_cmpuint(r.consumed->len, ==, 0);
    vfio_migration_shmem_get_stats(r.shmem, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 128);
    g_assert_cmpuint(stats.active_leases, ==, 1);
    g_assert_cmpuint(stats.peak_leases, ==, 2);
    qemu_sem_post(&first->allow_read);
    job_join(&a, true);
    assert_consumed(&r, first, 128, second, 128);
    input_free(first);
    input_free(second);
    ring_destroy(&r);
}

static void test_multispan_admission(void)
{
    TestRing r;
    RingInput *first, *second;
    ReceiveJob a, b;

    ring_init(&r, 64);
    vfio_multifd_recv_ready(r.recv);
    first = input_new(&r, 192, 13);
    second = input_new(&r, 64, 73);
    first->block_once = second->block_once = true;
    job_start(&a, &r, first, 0, 192);
    g_assert_cmpint(qemu_sem_timedwait(&first->read_entered, 2000), ==, 0);
    job_start(&b, &r, second, 1, 64);
    wait_for_wait_stats(&r, VFIO_MIG_SHMEM_WAIT_RECV_ORDER);
    /* Index 1 must not reserve between index 0's first and final spans. */
    g_assert_cmpint(qemu_sem_timedwait(&second->read_entered, 30), ==, -1);
    qemu_sem_post(&first->allow_read);
    g_assert_cmpint(qemu_sem_timedwait(&second->read_entered, 2000), ==, 0);
    qemu_sem_post(&second->allow_read);
    job_join(&a, true);
    job_join(&b, true);
    assert_consumed(&r, first, 192, second, 64);
    input_free(first);
    input_free(second);
    ring_destroy(&r);
}

static void test_cancel_gate(void)
{
    TestRing r;
    RingInput *in;
    ReceiveJob job;

    ring_init(&r, 0);
    in = input_new(&r, 128, 19);
    job_start(&job, &r, in, 0, 128);
    wait_for_wait_stats(&r, VFIO_MIG_SHMEM_WAIT_RECV_READY);
    vfio_multifd_recv_abort(r.recv);
    job_join(&job, false);
    g_assert_cmpuint(r.reserves, ==, 0);
    input_free(in);
    ring_destroy(&r);
}

static void test_cancel_space(void)
{
    TestRing r;
    RingInput *in;
    ReceiveJob job;
    VFIOMigrationShmemStats stats;

    ring_init(&r, 0);
    r.hold_consumer = true;
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, r.capacity * 2, 49);
    job_start(&job, &r, in, 0, r.capacity * 2);
    g_assert_cmpint(qemu_sem_timedwait(&r.waiting, 2000), ==, 0);
    vfio_multifd_recv_abort(r.recv);
    job_join(&job, false);
    g_assert_cmpuint(r.commits, ==, 1);
    g_assert_cmpuint(r.reserves, ==, 1);
    vfio_migration_shmem_get_stats(r.shmem, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, r.capacity);
    g_assert_cmpuint(stats.driver_eagain, >, 0);
    g_assert_cmpuint(stats.poll_calls, >, 0);
    g_assert_cmpuint(stats.poll_wait_ns, >, 0);
    input_free(in);
    ring_destroy(&r);
}

static void test_truncated(void)
{
    TestRing r;
    RingInput *in;
    Error *err = NULL;
    VFIOMigrationShmemStats stats;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, 43, 77);
    g_assert_false(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 128,
                                          &err));
    g_assert_nonnull(err);
    error_free(err);
    g_assert_cmpuint(r.commits, ==, 0);
    g_assert_cmpuint(r.consumed->len, ==, 0);
    vfio_migration_shmem_get_stats(r.shmem, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 0);
    g_assert_cmpuint(stats.abandoned_leases, ==, 1);
    g_assert_cmpuint(stats.failed_leases, ==, 0);
    input_free(in);
    ring_destroy(&r);
}

static void test_legacy_replay(void)
{
    TestRing r;
    RingInput *in;
    size_t len;
    VFIOMigrationShmemStats stats;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    len = r.capacity * 2 + 27;
    in = input_new(&r, len, 69);
    g_assert_true(vfio_multifd_recv_write(r.recv, QIO_CHANNEL_BUFFER(in)->data,
                                          len, &error_abort));
    assert_consumed(&r, in, len, NULL, 0);
    vfio_migration_shmem_get_stats(r.shmem, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 0);
    g_assert_cmpuint(stats.compat_bytes, ==, len);
    g_assert_cmpuint(stats.copied_bytes, ==, len);
    input_free(in);
    ring_destroy(&r);
}

static void test_commit_error(gconstpointer opaque)
{
    bool copied = GPOINTER_TO_INT(opaque);
    TestRing r;
    RingInput *in;
    Error *err = NULL;
    VFIOMigrationShmemStats stats;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    r.fail_commit = true;
    in = input_new(&r, 128, 77);
    if (copied) {
        g_assert_false(vfio_multifd_recv_write(r.recv,
                         QIO_CHANNEL_BUFFER(in)->data, 128, &err));
    } else {
        g_assert_false(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 128,
                                              &err));
    }
    g_assert_nonnull(err);
    error_free(err);
    g_assert_cmpuint(r.commits, ==, 0);
    vfio_migration_shmem_get_stats(r.shmem, &stats);
    g_assert_cmpuint(stats.shared_bytes, ==, 0);
    g_assert_cmpuint(stats.compat_bytes, ==, 0);
    g_assert_cmpuint(stats.copied_bytes, ==, copied ? 128 : 0);
    g_assert_cmpuint(stats.failed_leases, ==, 1);
    g_assert_cmpuint(stats.finish_errors, ==, 1);
    input_free(in);
    ring_destroy(&r);
}

static void test_independent_vfs(void)
{
    TestRing first, second;
    RingInput *in_a, *in_b;
    ReceiveJob a, b;

    ring_init(&first, 0);
    ring_init(&second, 0);
    vfio_multifd_recv_ready(first.recv);
    vfio_multifd_recv_ready(second.recv);
    in_a = input_new(&first, 128, 7);
    in_b = input_new(&second, 128, 8);
    in_a->block_once = true;
    job_start(&a, &first, in_a, 0, 128);
    g_assert_cmpint(qemu_sem_timedwait(&in_a->read_entered, 2000), ==, 0);
    job_start(&b, &second, in_b, 0, 128);
    job_join(&b, true);
    assert_consumed(&second, in_b, 128, NULL, 0);
    qemu_sem_post(&in_a->allow_read);
    job_join(&a, true);
    assert_consumed(&first, in_a, 128, NULL, 0);
    input_free(in_a);
    input_free(in_b);
    ring_destroy(&first);
    ring_destroy(&second);
}

static void test_close_active(void)
{
    TestRing r;
    RingInput *in;
    ReceiveJob job;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, 128, 83);
    in->block_once = true;
    job_start(&job, &r, in, 0, 128);
    g_assert_cmpint(qemu_sem_timedwait(&in->read_entered, 2000), ==, 0);
    vfio_migration_shmem_close(&r.shmem);
    vfio_multifd_recv_abort(r.recv);
    g_assert_cmpuint(r.unmaps, ==, 0);
    g_assert_cmpuint(r.closes, ==, 0);
    qemu_sem_post(&in->allow_read);
    job_join(&job, false);
    g_assert_cmpuint(r.commits, ==, 0);
    g_assert_cmpuint(r.unmaps, ==, 0);
    input_free(in);
    ring_destroy(&r);
}

static void test_interrupted_reserve(void)
{
    TestRing r;
    RingInput *in;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    r.interrupt_reserve = true;
    in = input_new(&r, 128, 101);
    g_assert_true(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 128,
                                         &error_abort));
    assert_consumed(&r, in, 128, NULL, 0);
    input_free(in);
    ring_destroy(&r);
}

static void test_duplicate_active(void)
{
    TestRing r;
    RingInput *first, *second;
    ReceiveJob job;
    Error *err = NULL;

    ring_init(&r, 64);
    vfio_multifd_recv_ready(r.recv);
    first = input_new(&r, 128, 11);
    second = input_new(&r, 128, 12);
    first->block_once = true;
    job_start(&job, &r, first, 0, 128);
    g_assert_cmpint(qemu_sem_timedwait(&first->read_entered, 2000), ==, 0);
    g_assert_false(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(second), 128,
                                          &err));
    g_assert_nonnull(err);
    error_free(err);
    qemu_sem_post(&first->allow_read);
    job_join(&job, false);
    g_assert_cmpuint(r.reserves, ==, 1);
    g_assert_cmpuint(r.commits, ==, 0);
    input_free(first);
    input_free(second);
    ring_destroy(&r);
}

static void test_zero_and_duplicate(void)
{
    TestRing r;
    RingInput *in;
    Error *err = NULL;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, 128, 111);
    g_assert_true(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 0,
                                         &error_abort));
    g_assert_cmpuint(r.reserves, ==, 0);
    g_assert_true(vfio_multifd_recv_read(r.recv, 1, QIO_CHANNEL(in), 128,
                                         &error_abort));
    assert_consumed(&r, in, 128, NULL, 0);
    g_assert_false(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 0, &err));
    g_assert_nonnull(err);
    error_free(err);
    input_free(in);
    ring_destroy(&r);
}

static void test_metadata_window(gconstpointer opaque)
{
    bool cancel = GPOINTER_TO_INT(opaque);
    TestRing r;
    RingInput *in;
    ReceiveJob job;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    for (unsigned idx = 0; idx < RING_SLOTS; idx++) {
        in = input_new(&r, 64, idx);
        g_assert_true(vfio_multifd_recv_read(r.recv, idx, QIO_CHANNEL(in), 64,
                                             &error_abort));
        input_free(in);
    }
    /*
     * All spans have COMMITted and the device reclaimed the entire ring, but
     * the outer receiver has not retired metadata for index 0. The window
     * must still hold back the next header before it allocates a queue entry.
     */
    g_assert_cmpuint(r.used, ==, 0);
    in = input_new(&r, 64, 99);
    in->block_once = true;
    job_start(&job, &r, in, RING_SLOTS, 64);
    wait_for_wait_stats(&r, VFIO_MIG_SHMEM_WAIT_RECV_WINDOW);
    g_assert_cmpint(qemu_sem_timedwait(&in->read_entered, 30), ==, -1);
    g_assert_cmpuint(r.reserves, ==, RING_SLOTS);
    if (cancel) {
        vfio_multifd_recv_abort(r.recv);
    } else {
        vfio_multifd_recv_complete(r.recv, RING_SLOTS);
        g_assert_cmpint(qemu_sem_timedwait(&in->read_entered, 2000), ==, 0);
        qemu_sem_post(&in->allow_read);
    }
    job_join(&job, !cancel);
    input_free(in);
    ring_destroy(&r);
}

static void test_config_boundary(gconstpointer opaque)
{
    bool config_first = GPOINTER_TO_INT(opaque);

    /* Cover both the pre-switchover gate and the later metadata-window wait. */
    for (unsigned ready = 0; ready < 2; ready++) {
        TestRing r;
        RingInput *in;
        ReceiveJob job;

        ring_init(&r, 0);
        if (ready) {
            vfio_multifd_recv_ready(r.recv);
        }
        in = input_new(&r, 64, 71);
        if (config_first) {
            vfio_multifd_recv_set_final(r.recv, 0);
        }
        job_start(&job, &r, in, RING_SLOTS, 64);
        if (!config_first) {
            g_assert_cmpint(qemu_sem_timedwait(&job.done, 30), ==, -1);
            vfio_multifd_recv_set_final(r.recv, 0);
        }
        job_join(&job, false);
        g_assert_cmpuint(r.reserves, ==, 0);
        g_assert_cmpuint(r.commits, ==, 0);
        input_free(in);
        ring_destroy(&r);
    }
}

static void test_prepare_unshared(void)
{
    VFIOMultifdRecv *recv = vfio_multifd_recv_new();
    bool direct = true;

    vfio_multifd_recv_ready(recv);
    /* No shared backend means no ring window; the caller buffers the packet. */
    g_assert_true(vfio_multifd_recv_prepare(recv, 100, &direct, &error_abort));
    g_assert_false(direct);
    vfio_multifd_recv_free(recv);
}

static void test_prepare_recheck(gconstpointer opaque)
{
    bool cancel = GPOINTER_TO_INT(opaque);
    TestRing r;
    RingInput *in;
    Error *err = NULL;
    bool direct;

    ring_init(&r, 0);
    vfio_multifd_recv_ready(r.recv);
    in = input_new(&r, 64, 97);
    g_assert_true(vfio_multifd_recv_prepare(r.recv, 0, &direct, &error_abort));
    g_assert_true(direct);
    /* The outer adapter allocates metadata between prepare and read. */
    if (cancel) {
        vfio_multifd_recv_abort(r.recv);
    } else {
        vfio_multifd_recv_set_final(r.recv, 0);
    }
    g_assert_false(vfio_multifd_recv_read(r.recv, 0, QIO_CHANNEL(in), 64,
                                          &err));
    g_assert_nonnull(err);
    g_assert_cmpuint(r.reserves, ==, 0);
    g_assert_cmpuint(QIO_CHANNEL_BUFFER(in)->offset, ==, 0);
    error_free(err);
    input_free(in);
    ring_destroy(&r);
}

/*
 * A separate finite model checks only packet/SYNC progress. Actual bounded
 * reserve/read/commit behavior is exercised above. Each channel is FIFO; a
 * receiver may wait for the prior index of the same VF, and SYNC waits for all
 * channels. Payload completion is immediate in this model.
 */
typedef struct ModelPacket {
    bool sync;
    unsigned vf;
    unsigned idx;
} ModelPacket;

typedef struct ModelChannels {
    ModelPacket packets[2][8];
    unsigned lengths[2];
} ModelChannels;

static bool model_progress(const ModelChannels *c, bool ordered,
                            unsigned window)
{
    unsigned pos[2] = { 0 };
    unsigned next[2] = { 0 };
    unsigned completed[2] = { 0 };

    while (pos[0] != c->lengths[0] || pos[1] != c->lengths[1] ||
           completed[0] != next[0] || completed[1] != next[1]) {
        bool progress = false;
        bool both_sync = true;

        for (unsigned ch = 0; ch < 2; ch++) {
            const ModelPacket *p = &c->packets[ch][pos[ch]];

            if (pos[ch] == c->lengths[ch] || !p->sync) {
                both_sync = false;
            }
            if (pos[ch] < c->lengths[ch] && !p->sync &&
                (!ordered || (p->idx == next[p->vf] &&
                              p->idx < completed[p->vf] + window))) {
                next[p->vf]++;
                pos[ch]++;
                progress = true;
            }
        }
        if (both_sync) {
            pos[0]++;
            pos[1]++;
            progress = true;
        }
        if (!progress) {
            /*
             * A COMMITted packet's local metadata completion is runnable
             * without network progress. Delay it until all channel work is
             * blocked, then complete its contiguous prefix.
             */
            if (completed[0] == next[0] && completed[1] == next[1]) {
                return false;
            }
            completed[0] = next[0];
            completed[1] = next[1];
        }
    }
    return true;
}

static void test_sync_counterexample(void)
{
    ModelChannels c = {
        .packets = {
            { { .idx = 1 }, { .sync = true } },
            { { .sync = true }, { .idx = 0 } },
        },
        .lengths = { 2, 2 },
    };

    g_assert_false(model_progress(&c, true, 1));
    /* Unmarked legacy packets finish receiving before any index wait. */
    g_assert_true(model_progress(&c, false, 1));
}

static void test_sync_consistent_cut(void)
{
    unsigned cases = 0;

    /* All 20 interleavings of two VFs sending three ordered packets each. */
    for (unsigned vfs = 0; vfs < 64; vfs++) {
        unsigned count = 0;

        for (unsigned bit = 0; bit < 6; bit++) {
            count += (vfs >> bit) & 1;
        }
        if (count != 3) {
            continue;
        }
        /* Every channel assignment and every global SYNC dispatch cut. */
        for (unsigned assignment = 0; assignment < 64; assignment++) {
            for (unsigned cut = 0; cut <= 6; cut++) {
                ModelChannels c = { 0 };
                unsigned idx[2] = { 0 };

                for (unsigned n = 0; n <= 6; n++) {
                    if (n == cut) {
                        for (unsigned ch = 0; ch < 2; ch++) {
                            c.packets[ch][c.lengths[ch]++].sync = true;
                        }
                    }
                    if (n < 6) {
                        unsigned ch = (assignment >> n) & 1;
                        unsigned vf = (vfs >> n) & 1;

                        c.packets[ch][c.lengths[ch]++] = (ModelPacket) {
                            .vf = vf, .idx = idx[vf]++,
                        };
                    }
                }
                for (unsigned window = 1; window <= 2; window++) {
                    g_assert_true(model_progress(&c, true, window));
                    cases++;
                }
            }
        }
    }
    g_assert_cmpuint(cases, ==, 17920);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    module_call_init(MODULE_INIT_QOM);
    type_register_static(&ring_input_info);

    g_test_add_func("/vfio-multifd/recv/exact", test_exact);
    g_test_add_func("/vfio-multifd/recv/large-wrap", test_large_wrap);
    g_test_add_func("/vfio-multifd/recv/reordered-parallel",
                     test_reordered_parallel);
    g_test_add_func("/vfio-multifd/recv/multispan-admission",
                     test_multispan_admission);
    g_test_add_func("/vfio-multifd/recv/cancel-gate", test_cancel_gate);
    g_test_add_func("/vfio-multifd/recv/cancel-space", test_cancel_space);
    g_test_add_func("/vfio-multifd/recv/truncated", test_truncated);
    g_test_add_func("/vfio-multifd/recv/legacy-replay", test_legacy_replay);
    g_test_add_data_func("/vfio-multifd/recv/commit-error", GINT_TO_POINTER(0),
                          test_commit_error);
    g_test_add_data_func("/vfio-multifd/recv/replay-commit-error",
                          GINT_TO_POINTER(1), test_commit_error);
    g_test_add_func("/vfio-multifd/recv/independent-vfs", test_independent_vfs);
    g_test_add_func("/vfio-multifd/recv/close-active", test_close_active);
    g_test_add_func("/vfio-multifd/recv/interrupted-reserve",
                     test_interrupted_reserve);
    g_test_add_func("/vfio-multifd/recv/duplicate-active",
                     test_duplicate_active);
    g_test_add_func("/vfio-multifd/recv/zero-and-duplicate",
                     test_zero_and_duplicate);
    g_test_add_data_func("/vfio-multifd/recv/metadata-window",
                          GINT_TO_POINTER(0),
                          test_metadata_window);
    g_test_add_data_func("/vfio-multifd/recv/cancel-window", GINT_TO_POINTER(1),
                          test_metadata_window);
    g_test_add_data_func("/vfio-multifd/recv/config-before-invalid-data",
                          GINT_TO_POINTER(1), test_config_boundary);
    g_test_add_data_func("/vfio-multifd/recv/config-wakes-invalid-data",
                          GINT_TO_POINTER(0), test_config_boundary);
    g_test_add_func("/vfio-multifd/recv/prepare-unshared",
                     test_prepare_unshared);
    g_test_add_data_func("/vfio-multifd/recv/prepare-cancel",
                          GINT_TO_POINTER(1), test_prepare_recheck);
    g_test_add_data_func("/vfio-multifd/recv/prepare-config",
                          GINT_TO_POINTER(0), test_prepare_recheck);
    g_test_add_func("/vfio-multifd/progress/old-sync-counterexample",
                     test_sync_counterexample);
    g_test_add_func("/vfio-multifd/progress/consistent-sync-cut",
                     test_sync_consistent_cut);
    return g_test_run();
}
