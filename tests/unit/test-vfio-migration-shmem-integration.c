/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Userspace integration of the production shared backend, external device
 * iovec submission/preparation/completion, QIO socket transport, and ordered
 * receive helper. Only channel scheduling/options, the outer receive adapter,
 * and the driver provider are substituted. This does NOT run multifd.c's
 * dispatch/SYNC state machine, SaveVM/VFIODevice callbacks, a kernel driver,
 * AMD's migration frame parser, GPU DMA or cache-coherency operations.
 *
 * The deterministic stream is opaque test data, not a GPU migration image.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/sockets.h"
#include "io/channel-socket.h"
#include "migration/migration.h"
#include "migration/multifd.h"
#include "migration/options.h"
#include "hw/vfio/migration-multifd-recv.h"
#include "trace/control.h"
#include "vfio-shmem-test-driver.h"

#define MAX_CHANNELS 4
#define TEST_LENGTH (128 * 1024 + 333)
#define ORDERED_FLAG (1U << 1)
#define TEST_INSTANCE 7

typedef struct TestPrefix {
    uint32_t version;
    uint32_t idx;
    uint32_t flags;
} QEMU_PACKED TestPrefix;

typedef struct TestConfig {
    unsigned channels;
    size_t source_chunk;
    size_t target_chunk;
    bool reorder;
    bool legacy;
    bool retries;
    bool cancel;
    bool fail_write;
    unsigned reject_after;
} TestConfig;

typedef struct Integration Integration;
typedef struct ShortChannel ShortChannel;

typedef struct TestChannel {
    Integration *test;
    unsigned id;
    bool busy;
    MultiFDSendData *job;
    ShortChannel *tx;
    ShortChannel *rx;
    QemuThread tx_thread;
    QemuThread rx_thread;
    QemuSemaphore tx_done;
    QemuSemaphore rx_done;
} TestChannel;

typedef struct LegacyPacket {
    uint8_t *data;
    size_t len;
} LegacyPacket;

struct Integration {
    TestConfig config;
    MigrationState migration;
    QemuMutex lock;
    QemuCond cond;
    bool aborted;
    bool producer_finished;
    unsigned next_channel;
    unsigned accepted;
    unsigned tx_completed;
    unsigned callbacks;
    unsigned rejected;
    unsigned packet_count;
    unsigned rx_eof;
    uint32_t completed_idx;
    bool source_reordered;
    bool target_reordered;
    QemuSemaphore blocked;
    QemuSemaphore release;
    QemuSemaphore source_later;
    QemuSemaphore target_later;
    QemuSemaphore producer_done;
    QemuSemaphore loader_done;
    QemuThread producer;
    QemuThread loader;
    TestChannel channels[MAX_CHANNELS];
    GHashTable *received;
    uint8_t *expected;
    SimRing source;
    SimRing target;
    VFIOMultifdRecv *recv;
};

static Integration *active;
static void integration_abort(Integration *t);

/* The dispatcher substitutes channel assignment, not payload preparation. */
MigrationState *migrate_get_current(void)
{
    return &active->migration;
}

bool migration_has_failed(MigrationState *s)
{
    return qatomic_read(&active->aborted);
}

bool migrate_has_error(MigrationState *s)
{
    return qatomic_read(&active->aborted);
}

void migrate_error_propagate(MigrationState *s, Error *err)
{
    error_free(err);
    integration_abort(active);
}

bool migrate_multifd(void)
{
    return true;
}

bool migrate_mapped_ram(void)
{
    return false;
}

MultiFDCompression migrate_multifd_compression(void)
{
    return MULTIFD_COMPRESSION_NONE;
}

bool multifd_send_should_exit(void)
{
    return qatomic_read(&active->aborted);
}

void multifd_send_abort(void)
{
    integration_abort(active);
}

MultiFDSendData *multifd_send_data_alloc(void)
{
    return g_new0(MultiFDSendData, 1);
}

void multifd_send_data_clear(MultiFDSendData *data)
{
    if (multifd_payload_device_state(data)) {
        multifd_send_data_clear_device_state(&data->u.device_state);
    }
    data->type = MULTIFD_PAYLOAD_NONE;
}

void multifd_send_data_free(MultiFDSendData *data)
{
    if (data) {
        multifd_send_data_clear(data);
        g_free(data);
    }
}

bool multifd_send(MultiFDSendData **data)
{
    Integration *t = active;
    QEMU_LOCK_GUARD(&t->lock);

    while (!qatomic_read(&t->aborted)) {
        if (t->config.reject_after && t->accepted == t->config.reject_after) {
            return false;
        }
        for (unsigned n = 0; n < t->config.channels; n++) {
            unsigned id = (t->next_channel + n) % t->config.channels;
            TestChannel *c = &t->channels[id];

            if (!c->busy) {
                c->busy = true;
                c->job = *data;
                *data = multifd_send_data_alloc();
                t->next_channel = (id + 1) % t->config.channels;
                t->accepted++;
                qemu_cond_broadcast(&t->cond);
                return true;
            }
        }
        qemu_cond_wait(&t->cond, &t->lock);
    }
    return false;
}

#define TYPE_SHORT_CHANNEL "test-vfio-shmem-short-channel"
OBJECT_DECLARE_SIMPLE_TYPE(ShortChannel, SHORT_CHANNEL)

struct ShortChannel {
    QIOChannel parent;
    QIOChannel *socket;
    TestChannel *channel;
    bool source;
    bool gated;
    size_t transferred;
    size_t direct_bytes;
    unsigned calls;
};

static bool in_mapping(SimRing *r, const void *ptr, size_t len)
{
    uintptr_t base = (uintptr_t)r->user_map;
    uintptr_t address = (uintptr_t)ptr;

    return address >= base && address - base < r->capacity &&
           len <= r->capacity - (address - base);
}

static ssize_t short_readv(QIOChannel *ioc, const struct iovec *iov,
                           size_t niov, int **fds, size_t *nfds, int flags,
                           Error **errp)
{
    ShortChannel *s = SHORT_CHANNEL(ioc);
    struct iovec part = iov[0];
    ssize_t ret;

    g_assert_cmpuint(niov, >, 0);
    part.iov_len = MIN(part.iov_len, 97);
    s->calls++;
    ret = qio_channel_readv_full(s->socket, &part, 1, fds, nfds, flags, errp);
    if (ret > 0) {
        s->transferred += ret;
        if (in_mapping(&s->channel->test->target, part.iov_base, ret)) {
            s->direct_bytes += ret;
        }
    }
    return ret;
}

static ssize_t short_writev(QIOChannel *ioc, const struct iovec *iov,
                            size_t niov, int *fds, size_t nfds, int flags,
                            Error **errp)
{
    ShortChannel *s = SHORT_CHANNEL(ioc);
    Integration *t = s->channel->test;
    struct iovec part = iov[0];
    size_t fail_after = sizeof(MultiFDPacketDeviceState_t) +
                        sizeof(TestPrefix) + 211;
    bool direct;
    ssize_t ret;

    g_assert_cmpuint(niov, >, 0);
    part.iov_len = MIN(part.iov_len, 113);
    direct = in_mapping(&t->source, part.iov_base, part.iov_len);
    if (t->config.reorder && !t->config.legacy && !s->channel->id &&
        direct && !s->gated) {
        s->gated = true;
        qemu_sem_post(&t->blocked);
        qemu_sem_wait(&t->release);
    }
    if (qatomic_read(&t->aborted) ||
        (t->config.fail_write && !s->channel->id &&
         s->transferred == fail_after)) {
        error_setg(errp, "injected transport cancellation/write error");
        return -1;
    }
    if (t->config.fail_write && !s->channel->id) {
        part.iov_len = MIN(part.iov_len, fail_after - s->transferred);
    }
    s->calls++;
    ret = qio_channel_writev_full(s->socket, &part, 1, fds, nfds, flags, errp);
    if (ret > 0) {
        s->transferred += ret;
        if (direct) {
            s->direct_bytes += ret;
        }
    }
    return ret;
}

static int short_close(QIOChannel *ioc, Error **errp)
{
    return qio_channel_close(SHORT_CHANNEL(ioc)->socket, errp);
}

static int short_shutdown(QIOChannel *ioc, QIOChannelShutdown how, Error **errp)
{
    return qio_channel_shutdown(SHORT_CHANNEL(ioc)->socket, how, errp);
}

static int short_set_blocking(QIOChannel *ioc, bool enabled, Error **errp)
{
    return qio_channel_set_blocking(SHORT_CHANNEL(ioc)->socket, enabled, errp)
           ? 0 : -1;
}

static GSource *short_watch(QIOChannel *ioc, GIOCondition condition)
{
    return qio_channel_create_watch(SHORT_CHANNEL(ioc)->socket, condition);
}

static void short_finalize(Object *obj)
{
    object_unref(SHORT_CHANNEL(obj)->socket);
}

static void short_class_init(ObjectClass *klass, const void *data)
{
    QIOChannelClass *ioc = QIO_CHANNEL_CLASS(klass);

    ioc->io_readv = short_readv;
    ioc->io_writev = short_writev;
    ioc->io_close = short_close;
    ioc->io_shutdown = short_shutdown;
    ioc->io_set_blocking = short_set_blocking;
    ioc->io_create_watch = short_watch;
}

static const TypeInfo short_type = {
    .name = TYPE_SHORT_CHANNEL,
    .parent = TYPE_QIO_CHANNEL,
    .instance_size = sizeof(ShortChannel),
    .instance_finalize = short_finalize,
    .class_init = short_class_init,
};

static ShortChannel *short_new(TestChannel *c, int fd, bool source)
{
    ShortChannel *s = SHORT_CHANNEL(object_new(TYPE_SHORT_CHANNEL));

    s->socket = QIO_CHANNEL(qio_channel_socket_new_fd(fd, &error_abort));
    s->channel = c;
    s->source = source;
    qio_channel_set_feature(QIO_CHANNEL(s), QIO_CHANNEL_FEATURE_SHUTDOWN);
    g_assert_true(qio_channel_set_blocking(QIO_CHANNEL(s), true, &error_abort));
    return s;
}

static void connected_pair(int pair[2])
{
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t len = sizeof(addr);
    int listener;

    if (!qemu_socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        return;
    }
    g_test_message("socketpair unavailable (%s), using loopback TCP",
                    strerror(errno));
    listener = qemu_socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = qemu_socket(AF_INET, SOCK_STREAM, 0);
    g_assert_cmpint(listener, >=, 0);
    g_assert_cmpint(pair[0], >=, 0);
    g_assert_cmpint(bind(listener, (struct sockaddr *)&addr, len), ==, 0);
    g_assert_cmpint(listen(listener, 1), ==, 0);
    g_assert_cmpint(getsockname(listener, (struct sockaddr *)&addr, &len),
                    ==, 0);
    g_assert_cmpint(connect(pair[0], (struct sockaddr *)&addr, len), ==, 0);
    pair[1] = qemu_accept(listener, NULL, NULL);
    g_assert_cmpint(pair[1], >=, 0);
    close(listener);
}

static void integration_abort(Integration *t)
{
    if (qatomic_xchg(&t->aborted, true)) {
        return;
    }
    vfio_migration_shmem_abort(t->source.session);
    vfio_multifd_recv_abort(t->recv);
    qemu_sem_post(&t->release);
    qemu_mutex_lock(&t->lock);
    qemu_cond_broadcast(&t->cond);
    qemu_mutex_unlock(&t->lock);
    multifd_device_state_send_wake();
    qemu_mutex_lock(&t->source.lock);
    t->source.cancelled = true;
    qemu_cond_broadcast(&t->source.cond);
    qemu_mutex_unlock(&t->source.lock);
    qemu_mutex_lock(&t->target.lock);
    t->target.cancelled = true;
    qemu_cond_broadcast(&t->target.cond);
    qemu_mutex_unlock(&t->target.lock);
    for (unsigned i = 0; i < t->config.channels; i++) {
        qio_channel_shutdown(QIO_CHANNEL(t->channels[i].tx),
                              QIO_CHANNEL_SHUTDOWN_BOTH, NULL);
        qio_channel_shutdown(QIO_CHANNEL(t->channels[i].rx),
                              QIO_CHANNEL_SHUTDOWN_BOTH, NULL);
    }
}

typedef struct BorrowedPacket {
    TestPrefix prefix;
    Integration *test;
    VFIOMigrationShmemLease *lease;
    uint32_t idx;
} BorrowedPacket;

static void packet_completed(void *opaque, int status)
{
    BorrowedPacket *packet = opaque;
    Integration *t = packet->test;
    int ret = vfio_migration_shmem_finish_lease(&packet->lease, status == 0);

    qemu_mutex_lock(&t->lock);
    t->callbacks++;
    if (t->config.reorder && packet->idx && !t->source_reordered) {
        t->source_reordered = true;
        qemu_sem_post(&t->source_later);
    }
    qemu_mutex_unlock(&t->lock);
    g_free(packet);
    if (ret) {
        integration_abort(t);
    }
}

static void *produce_thread(void *opaque)
{
    Integration *t = opaque;
    char idstr[] = "vfio-test";
    uint32_t idx = 0;

    while (!qatomic_read(&t->aborted)) {
        VFIOMigrationShmemLease *lease = NULL;
        uint8_t *data;
        size_t size;
        int ret = vfio_migration_shmem_acquire_lease(t->source.session,
                    t->config.source_chunk, &lease, &data, &size);

        if (!ret) {
            break;
        }
        if (ret == -EINTR) {
            continue;
        }
        if (ret == -EAGAIN) {
            ret = vfio_migration_shmem_wait(t->source.session, 100);
            if (ret >= 0 || ret == -EINTR) {
                continue;
            }
        }
        if (ret != 1) {
            integration_abort(t);
            break;
        }
        if (t->config.legacy) {
            size_t len = sizeof(TestPrefix) + size;
            g_autofree uint8_t *buffer = g_malloc(len);
            TestPrefix prefix = { .idx = cpu_to_be32(idx) };
            bool queued;

            memcpy(buffer, &prefix, sizeof(prefix));
            memcpy(buffer + sizeof(prefix), data, size);
            queued = multifd_queue_device_state(idstr, TEST_INSTANCE,
                                                 (char *)buffer, len);
            ret = vfio_migration_shmem_finish_lease(&lease, queued);
            if (!queued || ret) {
                integration_abort(t);
                break;
            }
        } else {
            BorrowedPacket *packet = g_new0(BorrowedPacket, 1);
            struct iovec iov[2];

            packet->prefix.idx = cpu_to_be32(idx);
            packet->prefix.flags = cpu_to_be32(ORDERED_FLAG);
            packet->test = t;
            packet->lease = lease;
            packet->idx = idx;
            iov[0] = (struct iovec) { &packet->prefix, sizeof(packet->prefix) };
            iov[1] = (struct iovec) { data, size };
            if (!multifd_queue_device_state_iov(idstr, TEST_INSTANCE,
                    iov, 2, packet_completed, packet)) {
                vfio_migration_shmem_finish_lease(&packet->lease, false);
                g_free(packet);
                t->rejected++;
                integration_abort(t);
                break;
            }
        }
        idx++;
    }
    qemu_mutex_lock(&t->lock);
    t->packet_count = idx;
    t->producer_finished = true;
    qemu_cond_broadcast(&t->cond);
    qemu_mutex_unlock(&t->lock);
    qemu_sem_post(&t->producer_done);
    return NULL;
}

static void *send_thread(void *opaque)
{
    TestChannel *c = opaque;
    Integration *t = c->test;

    while (true) {
        MultiFDSendData *job;
        MultiFDPacketDeviceState_t header = {
            .hdr.magic = cpu_to_be32(MULTIFD_MAGIC),
            .hdr.version = cpu_to_be32(MULTIFD_VERSION),
        };
        struct iovec iov[3];
        MultiFDSendParams p = { .iov = iov, .packet_device_state = &header };
        Error *err = NULL;
        int ret;

        qemu_mutex_lock(&t->lock);
        while (!c->job && !t->producer_finished &&
               !qatomic_read(&t->aborted)) {
            qemu_cond_wait(&t->cond, &t->lock);
        }
        job = c->job;
        qemu_mutex_unlock(&t->lock);
        if (!job) {
            break;
        }
        if (t->config.legacy && t->config.reorder && !c->id && !c->tx->gated) {
            c->tx->gated = true;
            qemu_sem_post(&t->blocked);
            qemu_sem_wait(&t->release);
        }
        p.data = job;
        multifd_device_state_send_prepare(&p);
        ret = qatomic_read(&t->aborted) ? -1 :
              qio_channel_writev_full_all(QIO_CHANNEL(c->tx), p.iov,
                                           p.iovs_num, NULL, 0, 0, &err);
        if (ret) {
            integration_abort(t);
        }
        error_free(err);
        multifd_device_state_send_complete(&job->u.device_state,
                                            ret ? -EIO : 0);
        multifd_send_data_free(job);
        qemu_mutex_lock(&t->lock);
        c->job = NULL;
        c->busy = false;
        t->tx_completed++;
        qemu_cond_broadcast(&t->cond);
        qemu_mutex_unlock(&t->lock);
    }
    qio_channel_shutdown(QIO_CHANNEL(c->tx), QIO_CHANNEL_SHUTDOWN_WRITE, NULL);
    qemu_sem_post(&c->tx_done);
    return NULL;
}

static void legacy_packet_free(gpointer opaque)
{
    LegacyPacket *packet = opaque;

    g_free(packet->data);
    g_free(packet);
}

static void received_packet(Integration *t, uint32_t idx, LegacyPacket *packet)
{
    QEMU_LOCK_GUARD(&t->lock);

    g_assert_false(g_hash_table_contains(t->received, GUINT_TO_POINTER(idx)));
    if (t->config.reorder && idx && !t->completed_idx && !t->target_reordered) {
        t->target_reordered = true;
        qemu_sem_post(&t->target_later);
    }
    g_hash_table_insert(t->received, GUINT_TO_POINTER(idx), packet);
    if (!t->config.legacy) {
        while (g_hash_table_remove(t->received,
                                   GUINT_TO_POINTER(t->completed_idx))) {
            t->completed_idx++;
        }
        vfio_multifd_recv_complete(t->recv, t->completed_idx);
    }
    qemu_cond_broadcast(&t->cond);
}

static void *receive_thread(void *opaque)
{
    TestChannel *c = opaque;
    Integration *t = c->test;
    Error *err = NULL;

    while (!qatomic_read(&t->aborted)) {
        MultiFDPacketDeviceState_t header;
        TestPrefix prefix;
        uint32_t idx;
        size_t len;
        int ret = qio_channel_read_all_eof(QIO_CHANNEL(c->rx), (char *)&header,
                                           sizeof(header), &err);

        if (ret <= 0) {
            break;
        }
        g_assert_cmphex(be32_to_cpu(header.hdr.magic), ==, MULTIFD_MAGIC);
        g_assert_cmpuint(be32_to_cpu(header.hdr.version), ==, MULTIFD_VERSION);
        g_assert_cmpuint(be32_to_cpu(header.hdr.flags), ==,
                         MULTIFD_FLAG_DEVICE_STATE | MULTIFD_FLAG_NOCOMP);
        g_assert_cmpstr(header.idstr, ==, "vfio-test");
        g_assert_cmpuint(be32_to_cpu(header.instance_id), ==, TEST_INSTANCE);
        len = be32_to_cpu(header.next_packet_size);
        g_assert_cmpuint(len, >, sizeof(prefix));
        if (qio_channel_read_all(QIO_CHANNEL(c->rx), (char *)&prefix,
                                  sizeof(prefix), &err)) {
            break;
        }
        len -= sizeof(prefix);
        idx = be32_to_cpu(prefix.idx);
        g_assert_cmpuint(be32_to_cpu(prefix.version), ==, 0);
        g_assert_cmpuint(be32_to_cpu(prefix.flags), ==,
                         t->config.legacy ? 0 : ORDERED_FLAG);
        if (t->config.legacy) {
            LegacyPacket *packet = g_new0(LegacyPacket, 1);

            packet->data = g_malloc(len);
            packet->len = len;
            if (qio_channel_read_all(QIO_CHANNEL(c->rx), (char *)packet->data,
                                      len, &err)) {
                legacy_packet_free(packet);
                break;
            }
            received_packet(t, idx, packet);
        } else {
            bool direct;

            if (!vfio_multifd_recv_prepare(t->recv, idx, &direct, &err)) {
                break;
            }
            g_assert_true(direct);
            if (!vfio_multifd_recv_read(t->recv, idx, QIO_CHANNEL(c->rx),
                                        len, &err)) {
                break;
            }
            received_packet(t, idx, GINT_TO_POINTER(1));
        }
    }
    if (err) {
        error_free(err);
        integration_abort(t);
    }
    qemu_mutex_lock(&t->lock);
    t->rx_eof++;
    qemu_cond_broadcast(&t->cond);
    qemu_mutex_unlock(&t->lock);
    qemu_sem_post(&c->rx_done);
    return NULL;
}

static void *legacy_load_thread(void *opaque)
{
    Integration *t = opaque;
    Error *err = NULL;

    qemu_mutex_lock(&t->lock);
    while (!qatomic_read(&t->aborted)) {
        LegacyPacket *packet = g_hash_table_lookup(t->received,
                                    GUINT_TO_POINTER(t->completed_idx));

        if (!packet) {
            if (t->producer_finished && t->rx_eof == t->config.channels) {
                break;
            }
            qemu_cond_wait(&t->cond, &t->lock);
            continue;
        }
        g_hash_table_steal(t->received, GUINT_TO_POINTER(t->completed_idx));
        qemu_mutex_unlock(&t->lock);
        if (!vfio_multifd_recv_write(t->recv, packet->data, packet->len,
                                      &err)) {
            legacy_packet_free(packet);
            error_free(err);
            integration_abort(t);
            qemu_mutex_lock(&t->lock);
            break;
        }
        legacy_packet_free(packet);
        qemu_mutex_lock(&t->lock);
        t->completed_idx++;
    }
    qemu_mutex_unlock(&t->lock);
    qemu_sem_post(&t->loader_done);
    return NULL;
}

static void wait_done(Integration *t, QemuSemaphore *sem, const char *what)
{
    if (qemu_sem_timedwait(sem, 10000)) {
        integration_abort(t);
        g_error("Timed out waiting for %s", what);
    }
}

static void integration_init(Integration *t, const TestConfig *config)
{
    static uint64_t generation;

    *t = (Integration) { .config = *config };
    active = t;
    qemu_mutex_init(&t->lock);
    qemu_cond_init(&t->cond);
    qemu_sem_init(&t->blocked, 0);
    qemu_sem_init(&t->release, 0);
    qemu_sem_init(&t->source_later, 0);
    qemu_sem_init(&t->target_later, 0);
    qemu_sem_init(&t->producer_done, 0);
    qemu_sem_init(&t->loader_done, 0);
    t->received = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                         config->legacy ? legacy_packet_free : NULL);
    t->expected = g_malloc(TEST_LENGTH);
    for (size_t i = 0; i < TEST_LENGTH; i++) {
        t->expected[i] = (i * 37 + i / 251 + 29) & 255;
    }
    sim_ring_init(&t->source, true, t->expected, TEST_LENGTH,
                   config->source_chunk, 4, ++generation, config->retries);
    sim_ring_init(&t->target, false, t->expected, TEST_LENGTH,
                   config->target_chunk, 4, generation, config->retries);
    t->recv = vfio_multifd_recv_new();
    vfio_multifd_recv_set_shared(t->recv, t->target.session);
    vfio_multifd_recv_ready(t->recv);
    multifd_device_state_send_setup();
    for (unsigned i = 0; i < config->channels; i++) {
        TestChannel *c = &t->channels[i];
        int pair[2];

        c->test = t;
        c->id = i;
        qemu_sem_init(&c->tx_done, 0);
        qemu_sem_init(&c->rx_done, 0);
        connected_pair(pair);
        c->tx = short_new(c, pair[0], true);
        c->rx = short_new(c, pair[1], false);
    }
}

static void integration_run(Integration *t)
{
    for (unsigned i = 0; i < t->config.channels; i++) {
        TestChannel *c = &t->channels[i];

        qemu_thread_create(&c->tx_thread, "vfio-sim-tx", send_thread, c,
                            QEMU_THREAD_JOINABLE);
        qemu_thread_create(&c->rx_thread, "vfio-sim-rx", receive_thread, c,
                            QEMU_THREAD_JOINABLE);
    }
    if (t->config.legacy) {
        qemu_thread_create(&t->loader, "vfio-sim-loader", legacy_load_thread, t,
                            QEMU_THREAD_JOINABLE);
    }
    qemu_thread_create(&t->producer, "vfio-sim-producer", produce_thread, t,
                        QEMU_THREAD_JOINABLE);
    if (t->config.reorder) {
        wait_done(t, &t->blocked, "the first packet gate");
        if (!t->config.legacy) {
            wait_done(t, &t->source_later, "out-of-order source RELEASE");
        }
        wait_done(t, &t->target_later, "out-of-order target reception");
        if (!t->config.legacy) {
            QEMU_LOCK_GUARD(&t->target.lock);

            g_assert_cmpuint(t->target.retired, ==, 0);
            g_assert_cmpuint(t->target.completes, >, 0);
        }
        if (t->config.cancel) {
            integration_abort(t);
        } else {
            qemu_sem_post(&t->release);
        }
    }
    wait_done(t, &t->producer_done, "producer shutdown");
    qemu_thread_join(&t->producer);
    for (unsigned i = 0; i < t->config.channels; i++) {
        TestChannel *c = &t->channels[i];

        wait_done(t, &c->tx_done, "send worker shutdown");
        qemu_thread_join(&c->tx_thread);
        wait_done(t, &c->rx_done, "receive worker shutdown");
        qemu_thread_join(&c->rx_thread);
    }
    if (t->config.legacy) {
        wait_done(t, &t->loader_done, "legacy loader shutdown");
        qemu_thread_join(&t->loader);
    }
}

static void integration_verify(Integration *t, bool success)
{
    VFIOMigrationShmemStats source, target;
    size_t direct_tx = 0, direct_rx = 0;

    vfio_migration_shmem_get_stats(t->source.session, &source);
    vfio_migration_shmem_get_stats(t->target.session, &target);
    g_assert_cmpint(qatomic_read(&t->aborted), ==, !success);
    g_assert_cmpuint(t->accepted, ==, t->tx_completed);
    g_assert_cmpuint(source.active_leases, ==, 0);
    g_assert_cmpuint(target.active_leases, ==, 0);
    g_assert_cmpuint(source.acquired_leases, ==,
                     source.completed_leases + source.abandoned_leases +
                     source.failed_leases);
    g_assert_cmpuint(target.acquired_leases, ==,
                     target.completed_leases + target.abandoned_leases +
                     target.failed_leases);
    if (!t->config.legacy) {
        g_assert_cmpuint(t->callbacks, ==, t->accepted);
    }
    for (unsigned i = 0; i < t->config.channels; i++) {
        direct_tx += t->channels[i].tx->direct_bytes;
        direct_rx += t->channels[i].rx->direct_bytes;
    }
    if (success) {
        g_autofree char *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                  t->expected, TEST_LENGTH);

        g_assert_cmpuint(t->source.retired, ==, TEST_LENGTH);
        g_assert_cmpuint(t->target.retired, ==, TEST_LENGTH);
        g_assert_cmpuint(t->completed_idx, ==, t->packet_count);
        g_assert_cmpuint(g_hash_table_size(t->received), ==, 0);
        g_assert_cmpstr(g_checksum_get_string(t->target.checksum), ==, digest);
        g_assert_cmpuint(source.shared_bytes, ==, TEST_LENGTH);
        g_assert_cmpuint(source.abandoned_leases, ==, 0);
        g_assert_cmpuint(target.abandoned_leases, ==, 0);
        if (t->config.legacy) {
            g_assert_cmpuint(direct_tx, ==, 0);
            g_assert_cmpuint(direct_rx, ==, 0);
            g_assert_cmpuint(target.shared_bytes, ==, 0);
            g_assert_cmpuint(target.compat_bytes, ==, TEST_LENGTH);
            g_assert_cmpuint(target.copied_bytes, ==, TEST_LENGTH);
        } else {
            g_assert_cmpuint(direct_tx, ==, TEST_LENGTH);
            g_assert_cmpuint(direct_rx, ==, TEST_LENGTH);
            g_assert_cmpuint(target.shared_bytes, ==, TEST_LENGTH);
            g_assert_cmpuint(target.compat_bytes, ==, 0);
            g_assert_cmpuint(target.copied_bytes, ==, 0);
        }
        if (t->config.retries) {
            g_assert_cmpuint(source.driver_eagain, >, 0);
            g_assert_cmpuint(target.driver_eagain, >, 0);
            g_assert_cmpuint(source.poll_interrupts, ==, 1);
            g_assert_cmpuint(target.poll_interrupts, ==, 1);
        }
        g_test_message("%u channels, %u packets, %u/%u peak leases, SHA256 %s",
                        t->config.channels, t->packet_count,
                        source.peak_leases, target.peak_leases, digest);
    } else {
        g_assert_cmpuint(source.abandoned_leases, >, 0);
        g_assert_cmpuint(t->target.retired, <, TEST_LENGTH);
    }
}

static void integration_destroy(Integration *t)
{
    multifd_device_state_send_cleanup();
    vfio_multifd_recv_free(t->recv);
    sim_ring_destroy(&t->source);
    sim_ring_destroy(&t->target);
    for (unsigned i = 0; i < t->config.channels; i++) {
        object_unref(t->channels[i].tx);
        object_unref(t->channels[i].rx);
        qemu_sem_destroy(&t->channels[i].tx_done);
        qemu_sem_destroy(&t->channels[i].rx_done);
    }
    g_hash_table_unref(t->received);
    g_free(t->expected);
    qemu_sem_destroy(&t->blocked);
    qemu_sem_destroy(&t->release);
    qemu_sem_destroy(&t->source_later);
    qemu_sem_destroy(&t->target_later);
    qemu_sem_destroy(&t->producer_done);
    qemu_sem_destroy(&t->loader_done);
    qemu_cond_destroy(&t->cond);
    qemu_mutex_destroy(&t->lock);
    active = NULL;
}

static void run_config(const TestConfig *config, bool success)
{
    Integration test;

    integration_init(&test, config);
    integration_run(&test);
    integration_verify(&test, success);
    integration_destroy(&test);
}

static void test_shared(gconstpointer opaque)
{
    TestConfig config = {
        .channels = GPOINTER_TO_UINT(opaque),
        .source_chunk = 1024, .target_chunk = 1024,
    };

    run_config(&config, true);
}

static void test_reordered(void)
{
    TestConfig config = {
        .channels = 2, .source_chunk = 1024, .target_chunk = 1024,
        .reorder = true,
    };

    run_config(&config, true);
}

static void test_wrap_pressure(void)
{
    TestConfig config = {
        .channels = 4, .source_chunk = qemu_real_host_page_size(),
        .target_chunk = 257, .retries = true,
    };

    run_config(&config, true);
}

static void test_legacy(void)
{
    TestConfig config = {
        .channels = 2, .source_chunk = 1024, .target_chunk = 257,
        .legacy = true, .reorder = true,
    };

    run_config(&config, true);
}

static void test_retry(gconstpointer opaque)
{
    bool write_error = GPOINTER_TO_INT(opaque);
    TestConfig config = {
        .channels = 2, .source_chunk = 1024, .target_chunk = 1024,
        .reorder = !write_error, .cancel = !write_error,
        .fail_write = write_error,
    };

    run_config(&config, false);
    config.reorder = config.cancel = config.fail_write = false;
    /* A fresh session must succeed after the failed session drained. */
    run_config(&config, true);
}

static void test_rejection(void)
{
    TestConfig config = {
        .channels = 2, .source_chunk = 1024, .target_chunk = 1024,
        .reject_after = 3,
    };

    run_config(&config, false);
}

int main(int argc, char **argv)
{
    const char *trace_file = getenv("QEMU_VFIO_TEST_TRACE");

    g_test_init(&argc, &argv, NULL);
    socket_init();
    signal(SIGPIPE, SIG_IGN);
    module_call_init(MODULE_INIT_QOM);
    type_register_static(&short_type);
    /* Opt-in capture uses the real production trace events and log backend. */
    if (trace_file) {
#ifdef CONFIG_TRACE_LOG
        module_call_init(MODULE_INIT_TRACE);
        g_assert_true(trace_init_backends());
        g_assert_nonnull(trace_event_name("vfio_migration_shmem_session"));
        trace_enable_events("vfio_migration_shmem_*");
        g_assert_true(qemu_set_log_filename(trace_file, &error_abort));
#else
        g_error("QEMU_VFIO_TEST_TRACE requires the log trace backend");
#endif
    }
    g_test_add_data_func("/vfio-shmem-integration/shared/two-channels",
                          GUINT_TO_POINTER(2), test_shared);
    g_test_add_data_func("/vfio-shmem-integration/shared/four-channels",
                          GUINT_TO_POINTER(4), test_shared);
    g_test_add_func("/vfio-shmem-integration/shared/forced-reordering",
                     test_reordered);
    g_test_add_func("/vfio-shmem-integration/shared/wrap-pressure-retries",
                     test_wrap_pressure);
    g_test_add_func("/vfio-shmem-integration/compat/legacy-replay",
                     test_legacy);
    g_test_add_data_func("/vfio-shmem-integration/failure/cancel-new-session",
                          GINT_TO_POINTER(0), test_retry);
    g_test_add_data_func("/vfio-shmem-integration/failure/write-new-session",
                          GINT_TO_POINTER(1), test_retry);
    g_test_add_func("/vfio-shmem-integration/failure/submission-rejection",
                     test_rejection);
    return g_test_run();
}
