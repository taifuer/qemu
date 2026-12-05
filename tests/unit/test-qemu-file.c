/*
 * QEMUFile direct input tests.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/sockets.h"
#include "qapi/error.h"
#include "io/channel-buffer.h"
#include "io/channel-socket.h"
#include "migration/qemu-file.h"
#ifndef _WIN32
#include <sys/mman.h>
#endif

#define TEST_IO_BUF_SIZE 32768
#define TEST_TAG UINT64_C(0xabcdeffedcba1234)

/* Exercise the real channel API with deterministic short reads and errors. */
#define TYPE_TEST_INPUT "test-qemu-file-input"
OBJECT_DECLARE_SIMPLE_TYPE(TestInput, TEST_INPUT)

struct TestInput {
    QIOChannelBuffer parent;
    size_t max_chunk;
    bool block_once;
    bool fail;
    uint8_t *target;
    size_t target_size;
    size_t direct_bytes;
    size_t reads;
};

static QIOChannelClass *test_input_parent_class;

static ssize_t test_input_readv(QIOChannel *ioc, const struct iovec *iov,
                                size_t niov, int **fds, size_t *nfds,
                                int flags, Error **errp)
{
    TestInput *s = TEST_INPUT(ioc);
    struct iovec limited;
    ssize_t ret;

    s->reads++;
    if (s->block_once) {
        s->block_once = false;
        return QIO_CHANNEL_ERR_BLOCK;
    }
    if (s->fail) {
        error_setg(errp, "injected input failure");
        return -1;
    }
    g_assert_cmpuint(niov, ==, 1);
    limited = iov[0];
    if (s->max_chunk) {
        limited.iov_len = MIN(limited.iov_len, s->max_chunk);
    }
    ret = test_input_parent_class->io_readv(ioc, &limited, 1, fds, nfds,
                                          flags, errp);
    if (ret > 0 && s->target) {
        uintptr_t base = (uintptr_t)limited.iov_base;
        uintptr_t target = (uintptr_t)s->target;

        if (base >= target && base - target < s->target_size) {
            g_assert_cmpuint(ret, <=, s->target_size - (base - target));
            s->direct_bytes += ret;
        }
    }
    return ret;
}

static void test_input_class_init(ObjectClass *klass, const void *data)
{
    test_input_parent_class = QIO_CHANNEL_CLASS(object_class_get_parent(klass));
    QIO_CHANNEL_CLASS(klass)->io_readv = test_input_readv;
}

static const TypeInfo test_input_info = {
    .name = TYPE_TEST_INPUT,
    .parent = TYPE_QIO_CHANNEL_BUFFER,
    .instance_size = sizeof(TestInput),
    .class_init = test_input_class_init,
};

static TestInput *test_input_new(const uint8_t *data, size_t size)
{
    TestInput *s = TEST_INPUT(object_new(TYPE_TEST_INPUT));
    QIOChannelBuffer *bioc = QIO_CHANNEL_BUFFER(s);

    bioc->data = g_memdup2(data, size);
    bioc->capacity = bioc->usage = size;
    return s;
}

static void fill_pattern(uint8_t *buf, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        buf[i] = (i * 37 + i / 251) & 0xff;
    }
}

static void test_read_into_prefetched(gconstpointer opaque)
{
    size_t size = GPOINTER_TO_SIZE(opaque);
    size_t wire_size = sizeof(uint64_t) + size + sizeof(uint64_t);
    g_autofree uint8_t *wire = g_malloc(wire_size);
    g_autofree uint8_t *out = g_malloc(MAX(size, 1));
    TestInput *s;
    QIOChannelBuffer *bioc;
    QEMUFile *f;
    size_t prefetched;

    stq_be_p(wire, size);
    fill_pattern(wire + sizeof(uint64_t), size);
    stq_be_p(wire + sizeof(uint64_t) + size, TEST_TAG);
    s = test_input_new(wire, wire_size);
    bioc = QIO_CHANNEL_BUFFER(s);
    f = qemu_file_new_input(QIO_CHANNEL(s));

    g_assert_cmpuint(qemu_get_be64(f), ==, size);
    prefetched = bioc->offset;
    s->target = out;
    s->target_size = size;
    g_assert_cmpint(qemu_file_read_into(f, out, size), ==, 0);
    g_assert_cmpmem(out, size, wire + sizeof(uint64_t), size);
    g_assert_cmpuint(s->direct_bytes, ==,
                     size - MIN(size, prefetched - sizeof(uint64_t)));
    g_assert_cmpuint(bioc->offset, ==,
                     MAX(prefetched, sizeof(uint64_t) + size));
    g_assert_cmpuint(qemu_get_be64(f), ==, TEST_TAG);
    g_assert_cmpint(qemu_file_get_error(f), ==, 0);

    g_assert_cmpint(qemu_fclose(f), ==, 0);
    object_unref(s);
}

static void test_read_into_direct(gconstpointer opaque)
{
    size_t max_chunk = GPOINTER_TO_SIZE(opaque);
    size_t size = 1024 * 1024 + 17;
    g_autofree uint8_t *wire = g_malloc(size + sizeof(uint64_t));
    g_autofree uint8_t *out = g_malloc(size);
    TestInput *s;
    QEMUFile *f;

    fill_pattern(wire, size);
    stq_be_p(wire + size, TEST_TAG);
    s = test_input_new(wire, size + sizeof(uint64_t));
    s->max_chunk = max_chunk;
    s->block_once = max_chunk != 0;
    s->target = out;
    s->target_size = size;
    f = qemu_file_new_input(QIO_CHANNEL(s));

    g_assert_cmpint(qemu_file_read_into(f, out, size), ==, 0);
    g_assert_cmpmem(out, size, wire, size);
    g_assert_cmpuint(s->direct_bytes, ==, size);
    g_assert_cmpuint(QIO_CHANNEL_BUFFER(s)->offset, ==, size);
    g_assert_cmpuint(s->reads, ==,
                     max_chunk ? DIV_ROUND_UP(size, max_chunk) + 1 : 1);
    g_assert_cmpuint(qemu_get_be64(f), ==, TEST_TAG);

    g_assert_cmpint(qemu_fclose(f), ==, 0);
    object_unref(s);
}

static void test_read_into_zero(void)
{
    TestInput *s = test_input_new(NULL, 0);
    QEMUFile *f = qemu_file_new_input(QIO_CHANNEL(s));

    g_assert_cmpint(qemu_file_read_into(f, NULL, 0), ==, 0);
    g_assert_cmpuint(s->reads, ==, 0);
    g_assert_cmpint(qemu_fclose(f), ==, 0);
    object_unref(s);
}

static void test_read_into_truncated(gconstpointer opaque)
{
    size_t available = GPOINTER_TO_SIZE(opaque);
    uint8_t wire[97], out[98];
    TestInput *s;
    QEMUFile *f;

    fill_pattern(wire, sizeof(wire));
    memset(out, 0xa5, sizeof(out));
    s = test_input_new(wire, available);
    s->max_chunk = 7;
    f = qemu_file_new_input(QIO_CHANNEL(s));

    g_assert_cmpint(qemu_file_read_into(f, out, sizeof(out)), ==, -EIO);
    g_assert_cmpmem(out, available, wire, available);
    g_assert_cmphex(out[available], ==, 0xa5);
    g_assert_cmpint(qemu_file_get_error(f), ==, -EIO);
    g_assert_cmpint(qemu_fclose(f), ==, -EIO);
    object_unref(s);
}

static void test_read_into_error(void)
{
    uint8_t wire[64] = { 0 }, out[8];
    TestInput *s = test_input_new(wire, sizeof(wire));
    QEMUFile *f = qemu_file_new_input(QIO_CHANNEL(s));
    size_t reads;

    /* Even already-prefetched data must not hide an earlier stream error. */
    g_assert_cmpint(qemu_get_byte(f), ==, 0);
    reads = s->reads;
    qemu_file_set_error(f, -ECANCELED);
    memset(out, 0xa5, sizeof(out));
    g_assert_cmpint(qemu_file_read_into(f, out, sizeof(out)), ==, -ECANCELED);
    for (size_t i = 0; i < sizeof(out); i++) {
        g_assert_cmphex(out[i], ==, 0xa5);
    }
    g_assert_cmpuint(s->reads, ==, reads);
    g_assert_cmpint(qemu_file_read_into(f, NULL, 0), ==, -ECANCELED);
    g_assert_cmpint(qemu_fclose(f), ==, -ECANCELED);
    object_unref(s);
}

static void test_read_into_channel_error(void)
{
    uint8_t out;
    TestInput *s = test_input_new(NULL, 0);
    QEMUFile *f = qemu_file_new_input(QIO_CHANNEL(s));
    Error *err = NULL;

    s->fail = true;
    g_assert_cmpint(qemu_file_read_into(f, &out, 1), ==, -EIO);
    g_assert_cmpint(qemu_file_get_error_obj(f, &err), ==, -EIO);
    g_assert_cmpstr(error_get_pretty(err), ==, "injected input failure");
    error_free(err);
    g_assert_cmpint(qemu_fclose(f), ==, -EIO);
    object_unref(s);
}

static void test_flush_async(void)
{
    uint8_t payload[97];
    g_autoptr(QIOChannelBuffer) bioc = qio_channel_buffer_new(0);
    QEMUFile *f = qemu_file_new_output(QIO_CHANNEL(bioc));
    uint64_t before = qemu_file_transferred(f);

    fill_pattern(payload, sizeof(payload));
    qemu_put_buffer_async(f, payload, sizeof(payload), false);
    g_assert_cmpuint(bioc->usage, ==, 0);
    g_assert_cmpuint(qemu_file_transferred(f), ==, before + sizeof(payload));
    g_assert_cmpint(qemu_fflush(f), ==, 0);
    g_assert_cmpmem(bioc->data, bioc->usage, payload, sizeof(payload));
    g_assert_cmpint(qemu_fclose(f), ==, 0);
}

static void test_flush_prior_error(void)
{
    g_autoptr(QIOChannelBuffer) bioc = qio_channel_buffer_new(0);
    QEMUFile *f = qemu_file_new_output(QIO_CHANNEL(bioc));
    uint64_t before = qemu_file_transferred(f);
    size_t size;
    uint8_t *payload;
    bool may_free;
    g_autofree uint8_t *expected = NULL;

#ifndef _WIN32
    size = qemu_real_host_page_size();
    payload = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_assert_true(payload != MAP_FAILED);
    may_free = true;
#else
    size = 97;
    payload = g_malloc(size);
    may_free = false;
#endif
    fill_pattern(payload, size);
    expected = g_memdup2(payload, size);
    qemu_put_buffer_async(f, payload, size, may_free);
    g_assert_cmpuint(qemu_file_transferred(f), ==, before + size);
    qemu_file_set_error(f, -ECANCELED);
    g_assert_cmpint(qemu_fflush(f), ==, -ECANCELED);
    g_assert_cmpuint(qemu_file_transferred(f), ==, before);
    g_assert_cmpuint(bioc->usage, ==, 0);
    g_assert_cmpmem(payload, size, expected, size);

    /* The caller can release the borrowed memory before closing the stream. */
#ifndef _WIN32
    g_assert_cmpint(munmap(payload, size), ==, 0);
#else
    g_free(payload);
#endif
    g_assert_cmpint(qemu_fclose(f), ==, -ECANCELED);
}

#ifndef _WIN32
static void test_read_into_fd(gconstpointer opaque)
{
    bool claim_fd = GPOINTER_TO_INT(opaque);
    uint8_t wire[] = { 1, 2, 3, ' ' };
    uint8_t out[3], byte;
    int sockets[2], pipe_fds[2], received_fd;
    struct iovec iov = { wire, sizeof(wire) };
    g_autoptr(QIOChannelSocket) sender = NULL;
    g_autoptr(QIOChannelSocket) receiver = NULL;
    QEMUFile *f;

    g_assert_cmpint(qemu_socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    sender = qio_channel_socket_new_fd(sockets[0], &error_abort);
    receiver = qio_channel_socket_new_fd(sockets[1], &error_abort);
    g_assert_cmpint(pipe(pipe_fds), ==, 0);
    g_assert_cmpint(fcntl(pipe_fds[1], F_SETFL, O_NONBLOCK), ==, 0);

    /* Ancillary FDs can accompany any channel read, including a payload. */
    g_assert_cmpint(qio_channel_writev_full(QIO_CHANNEL(sender), &iov, 1,
                                           &pipe_fds[1], 1, 0, &error_abort),
                    ==, sizeof(wire));
    close(pipe_fds[1]);
    f = qemu_file_new_input(QIO_CHANNEL(receiver));
    g_assert_cmpint(qemu_file_read_into(f, out, sizeof(out)), ==, 0);
    g_assert_cmpmem(out, sizeof(out), wire, sizeof(out));

    if (claim_fd) {
        g_assert_cmpint(qemu_file_get_fd(f, &received_fd), ==, 0);
        g_assert_true(fcntl(received_fd, F_GETFL) & O_NONBLOCK);
        g_assert_cmpint(write(received_fd, "x", 1), ==, 1);
        g_assert_cmpint(read(pipe_fds[0], &byte, 1), ==, 1);
        g_assert_cmphex(byte, ==, 'x');
        close(received_fd);
    }
    g_assert_cmpint(qemu_fclose(f), ==, 0);

    /* Closing QEMUFile must also close an unclaimed descriptor in its queue. */
    g_assert_cmpint(fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK), ==, 0);
    g_assert_cmpint(read(pipe_fds[0], &byte, 1), ==, 0);
    close(pipe_fds[0]);
}
#endif

int main(int argc, char **argv)
{
    static const size_t sizes[] = {
        0, 1, 31, TEST_IO_BUF_SIZE - 9, TEST_IO_BUF_SIZE - 8,
        TEST_IO_BUF_SIZE - 7, TEST_IO_BUF_SIZE, TEST_IO_BUF_SIZE + 1,
        2 * TEST_IO_BUF_SIZE + 17,
    };

    module_call_init(MODULE_INIT_QOM);
    type_register_static(&test_input_info);
    g_test_init(&argc, &argv, NULL);

    for (size_t i = 0; i < G_N_ELEMENTS(sizes); i++) {
        g_autofree char *name = g_strdup_printf(
            "/qemu-file/read-into/prefetched/%zu", sizes[i]);

        g_test_add_data_func(name, GSIZE_TO_POINTER(sizes[i]),
                             test_read_into_prefetched);
    }
    g_test_add_data_func("/qemu-file/read-into/direct", NULL,
                         test_read_into_direct);
    g_test_add_data_func("/qemu-file/read-into/short-reads",
                         GSIZE_TO_POINTER(4093),
                         test_read_into_direct);
    g_test_add_func("/qemu-file/read-into/zero", test_read_into_zero);
    g_test_add_data_func("/qemu-file/read-into/eof", NULL,
                         test_read_into_truncated);
    g_test_add_data_func("/qemu-file/read-into/truncated", GSIZE_TO_POINTER(97),
                         test_read_into_truncated);
    g_test_add_func("/qemu-file/read-into/existing-error",
                    test_read_into_error);
    g_test_add_func("/qemu-file/read-into/channel-error",
                    test_read_into_channel_error);
    g_test_add_func("/qemu-file/flush/async", test_flush_async);
    g_test_add_func("/qemu-file/flush/prior-error", test_flush_prior_error);
#ifndef _WIN32
    g_test_add_data_func("/qemu-file/read-into/fd-claim", GINT_TO_POINTER(true),
                         test_read_into_fd);
    g_test_add_data_func("/qemu-file/read-into/fd-close",
                         GINT_TO_POINTER(false),
                         test_read_into_fd);
#endif
    return g_test_run();
}
