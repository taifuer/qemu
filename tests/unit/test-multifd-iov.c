/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Test the production RAM iovec builder against the original page order. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/iov.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "io/channel-buffer.h"
#include "migration/multifd-iov.h"

#define PAGE_SIZE 4096
#define BATCH_PAGES 128

typedef struct Layout {
    const char *name;
    uint8_t pages[8];
    uint32_t num;
    uint32_t niov;
} Layout;

static void fill_memory(uint8_t *buf, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        buf[i] = i * 29 + (i >> 8) + (i >> 12) * 37;
    }
}

static void check_layout(const ram_addr_t *offset, uint32_t num,
                         uint32_t expected_niov, uint32_t page_size)
{
    size_t memory_size = 1;
    size_t payload_size = num * page_size;
    g_autofree struct iovec *iov = g_new0(struct iovec, num + 1);
    g_autofree ram_addr_t *original = g_memdup2(offset, num * sizeof(*offset));
    g_autofree uint8_t *expected = g_malloc(MAX(payload_size, 1));
    g_autofree uint8_t *actual = g_malloc(MAX(payload_size, 1));
    g_autofree uint8_t *memory = NULL;
    uint32_t niov;

    for (uint32_t i = 0; i < num; i++) {
        memory_size = MAX(memory_size, offset[i] + page_size);
    }
    memory = g_malloc(memory_size);
    fill_memory(memory, memory_size);
    for (uint32_t i = 0; i < num; i++) {
        memcpy(expected + i * page_size, memory + offset[i], page_size);
    }

    /* The builder must not overwrite the next descriptor. */
    iov[num] = (struct iovec) { .iov_base = memory, .iov_len = 123 };
    niov = multifd_ram_iov(iov, memory, offset, num, page_size);
    g_assert_cmpuint(niov, ==, expected_niov);
    g_assert_true(iov[num].iov_base == memory);
    g_assert_cmpuint(iov[num].iov_len, ==, 123);
    g_assert_cmpuint(iov_size(iov, niov), ==, payload_size);
    g_assert_cmpuint(iov_to_buf(iov, niov, 0, actual, payload_size), ==,
                     payload_size);
    if (num) {
        g_assert_cmpmem(original, num * sizeof(*offset),
                        offset, num * sizeof(*offset));
        g_assert_cmpmem(actual, payload_size, expected, payload_size);
    }
}

static void test_layout(gconstpointer opaque)
{
    const Layout *layout = opaque;
    ram_addr_t offset[G_N_ELEMENTS(layout->pages)];

    for (uint32_t i = 0; i < layout->num; i++) {
        offset[i] = layout->pages[i] * PAGE_SIZE;
    }
    check_layout(offset, layout->num, layout->niov, PAGE_SIZE);
}

static void test_full_batch(void)
{
    ram_addr_t offset[BATCH_PAGES];

    for (uint32_t i = 0; i < BATCH_PAGES; i++) {
        offset[i] = i * PAGE_SIZE;
    }
    check_layout(offset, BATCH_PAGES, 1, PAGE_SIZE);
    /* A new batch starts afresh, even when its addresses follow this one. */
    for (uint32_t i = 0; i < BATCH_PAGES; i++) {
        offset[i] += BATCH_PAGES * PAGE_SIZE;
    }
    check_layout(offset, BATCH_PAGES, 1, PAGE_SIZE);
}

static void test_large_pages(void)
{
    ram_addr_t offset[8];

    for (uint32_t i = 0; i < G_N_ELEMENTS(offset); i++) {
        offset[i] = i * 65536;
    }
    check_layout(offset, G_N_ELEMENTS(offset), 1, 65536);
}

static void test_header_boundary(void)
{
    g_autofree uint8_t *memory = g_malloc(32 + BATCH_PAGES * PAGE_SIZE);
    struct iovec iov[BATCH_PAGES + 1];
    ram_addr_t offset[BATCH_PAGES];
    uint32_t niov = 1;

    for (uint32_t i = 0; i < BATCH_PAGES; i++) {
        offset[i] = i * PAGE_SIZE;
    }
    /* Deliberately adjacent addresses: the header still stays separate. */
    iov[0] = (struct iovec) { .iov_base = memory, .iov_len = 32 };
    niov += multifd_ram_iov(iov + niov, memory + 32, offset,
                           BATCH_PAGES, PAGE_SIZE);
    g_assert_cmpuint(niov, ==, 2);
    g_assert_true(iov[0].iov_base == memory);
    g_assert_cmpuint(iov[0].iov_len, ==, 32);
    g_assert_true(iov[1].iov_base == memory + 32);
    g_assert_cmpuint(iov[1].iov_len, ==, BATCH_PAGES * PAGE_SIZE);
}

/* Exercise partial vector consumption using real QIO buffer operations. */
static void transfer_fragments(QIOChannel *ioc, const struct iovec *iov,
                               uint32_t niov, bool write)
{
    struct iovec part[BATCH_PAGES + 1];
    size_t total = iov_size(iov, niov);
    size_t limit = write ? 259 : 193;

    for (size_t done = 0; done < total; ) {
        size_t size = MIN(limit, total - done);
        unsigned n = iov_copy(part, G_N_ELEMENTS(part), iov, niov, done, size);
        int ret;

        g_assert_cmpuint(iov_size(part, n), ==, size);
        ret = write ? qio_channel_writev_all(ioc, part, n, &error_abort)
                    : qio_channel_readv_all(ioc, part, n, &error_abort);
        g_assert_cmpint(ret, ==, 0);
        done += size;
    }
}

static void test_transfer(gconstpointer opaque)
{
    const bool separate_header = GPOINTER_TO_INT(opaque);
    const uint8_t pages[] = { 7, 8, 0, 3, 4, 5, 1, 10, 11 };
    const uint32_t tag = cpu_to_be32(0x12345678);
    uint32_t received_tag;
    uint64_t wire_offset[G_N_ELEMENTS(pages)];
    uint64_t received_offset[G_N_ELEMENTS(pages)];
    ram_addr_t offset[G_N_ELEMENTS(pages)];
    struct iovec iov[G_N_ELEMENTS(pages) + 1];
    g_autofree uint8_t *source = g_malloc(12 * PAGE_SIZE);
    g_autofree uint8_t *dest = g_malloc0(12 * PAGE_SIZE);
    g_autofree uint8_t *expected = g_malloc0(12 * PAGE_SIZE);
    QIOChannelBuffer *buffer = qio_channel_buffer_new(0);
    QIOChannel *ioc = QIO_CHANNEL(buffer);
    uint32_t niov = separate_header ? 0 : 1;

    fill_memory(source, 12 * PAGE_SIZE);
    for (uint32_t i = 0; i < G_N_ELEMENTS(pages); i++) {
        offset[i] = pages[i] * PAGE_SIZE;
        wire_offset[i] = cpu_to_be64(offset[i]);
        memcpy(expected + offset[i], source + offset[i], PAGE_SIZE);
    }
    if (separate_header) {
        /* Match the separate copied header used with zero-copy RAM sends. */
        g_assert_cmpint(qio_channel_write_all(ioc, (void *)wire_offset,
                                             sizeof(wire_offset),
                                             &error_abort), ==, 0);
    } else {
        iov[0] = (struct iovec) {
            .iov_base = wire_offset, .iov_len = sizeof(wire_offset),
        };
    }
    niov += multifd_ram_iov(iov + niov, source, offset,
                           G_N_ELEMENTS(pages), PAGE_SIZE);
    g_assert_cmpuint(niov, ==, separate_header ? 5 : 6);
    transfer_fragments(ioc, iov, niov, true);
    g_assert_cmpint(qio_channel_write_all(ioc, (void *)&tag, sizeof(tag),
                                         &error_abort), ==, 0);
    g_assert_cmpuint(buffer->usage, ==, sizeof(wire_offset) +
                     G_N_ELEMENTS(pages) * PAGE_SIZE + sizeof(tag));
    g_assert_cmpmem(buffer->data, sizeof(wire_offset),
                    wire_offset, sizeof(wire_offset));
    for (uint32_t i = 0; i < G_N_ELEMENTS(pages); i++) {
        /* Independent byte-stream oracle: original offsets, no merging. */
        g_assert_cmpmem(buffer->data + sizeof(wire_offset) + i * PAGE_SIZE,
                        PAGE_SIZE, source + offset[i], PAGE_SIZE);
    }

    buffer->offset = 0;
    g_assert_cmpint(qio_channel_read_all(ioc, (void *)received_offset,
                                        sizeof(received_offset),
                                        &error_abort), ==, 0);
    for (uint32_t i = 0; i < G_N_ELEMENTS(pages); i++) {
        g_assert_cmpuint(be64_to_cpu(received_offset[i]), ==, offset[i]);
        offset[i] = be64_to_cpu(received_offset[i]);
    }
    niov = multifd_ram_iov(iov, dest, offset, G_N_ELEMENTS(pages), PAGE_SIZE);
    g_assert_cmpuint(niov, ==, 5);
    transfer_fragments(ioc, iov, niov, false);
    g_assert_cmpmem(dest, 12 * PAGE_SIZE, expected, 12 * PAGE_SIZE);
    g_assert_cmpint(qio_channel_read_all(ioc, (void *)&received_tag,
                                        sizeof(received_tag), &error_abort),
                    ==, 0);
    g_assert_cmphex(be32_to_cpu(received_tag), ==, 0x12345678);
    object_unref(OBJECT(buffer));
}

static void test_truncated(void)
{
    uint8_t source[PAGE_SIZE + 31];
    uint8_t dest[2 * PAGE_SIZE] = { 0 };
    const ram_addr_t offset[] = { 0, PAGE_SIZE };
    struct iovec iov[2];
    QIOChannelBuffer *buffer = qio_channel_buffer_new(0);
    Error *err = NULL;
    uint32_t niov;

    fill_memory(source, sizeof(source));
    g_assert_cmpint(qio_channel_write_all(QIO_CHANNEL(buffer), source,
                                         sizeof(source), &error_abort), ==, 0);
    buffer->offset = 0;
    niov = multifd_ram_iov(iov, dest, offset, 2, PAGE_SIZE);
    g_assert_cmpuint(niov, ==, 1);
    /* The real buffer channel returns a short read, then EOF within a run. */
    g_assert_cmpint(qio_channel_readv_all(QIO_CHANNEL(buffer), iov, niov,
                                         &err), ==, -1);
    g_assert_nonnull(err);
    g_assert_cmpmem(dest, sizeof(source), source, sizeof(source));
    for (size_t i = sizeof(source); i < sizeof(dest); i++) {
        g_assert_cmpuint(dest[i], ==, 0);
    }
    error_free(err);
    object_unref(OBJECT(buffer));
}

int main(int argc, char **argv)
{
    static const Layout layouts[] = {
        { "empty", { 0 }, 0, 0 },
        { "single", { 4 }, 1, 1 },
        { "contiguous", { 0, 1, 2, 3 }, 4, 1 },
        { "scattered", { 0, 2, 4, 6 }, 4, 4 },
        { "mixed", { 0, 1, 4, 5, 6, 2, 8, 9 }, 8, 4 },
        { "reversed", { 4, 3, 2, 1 }, 4, 4 },
        { "repeated", { 2, 2, 3 }, 3, 2 },
    };

    module_call_init(MODULE_INIT_QOM);
    g_test_init(&argc, &argv, NULL);
    for (size_t i = 0; i < G_N_ELEMENTS(layouts); i++) {
        g_autofree char *name = g_strdup_printf("/multifd/iov/%s",
                                               layouts[i].name);

        g_test_add_data_func(name, &layouts[i], test_layout);
    }
    g_test_add_func("/multifd/iov/full-batch", test_full_batch);
    g_test_add_func("/multifd/iov/large-pages", test_large_pages);
    g_test_add_func("/multifd/iov/header-boundary", test_header_boundary);
    g_test_add_data_func("/multifd/iov/partial-transfer",
                         GINT_TO_POINTER(false), test_transfer);
    g_test_add_data_func("/multifd/iov/separate-header", GINT_TO_POINTER(true),
                         test_transfer);
    g_test_add_func("/multifd/iov/truncated", test_truncated);
    return g_test_run();
}
