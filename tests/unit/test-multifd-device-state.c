/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise production device-state ownership with a small dispatch provider. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "io/channel-buffer.h"
#include "migration/migration.h"
#include "migration/multifd.h"
#include "migration/options.h"

static struct {
    QemuMutex mutex;
    QemuCond cond;
    bool exiting;
    bool reject;
    bool hold;
    bool inline_complete;
    unsigned entered;
    GPtrArray *jobs;
    MigrationState migration;
} dispatch;

/* Scheduling/options are substituted; payload preparation is production. */
MigrationState *migrate_get_current(void)
{
    return &dispatch.migration;
}

bool migration_has_failed(MigrationState *s)
{
    return qatomic_read(&dispatch.exiting);
}

bool migrate_has_error(MigrationState *s)
{
    return qatomic_read(&dispatch.exiting);
}

void migrate_error_propagate(MigrationState *s, Error *err)
{
    error_free(err);
    multifd_send_abort();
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
    return qatomic_read(&dispatch.exiting);
}

void multifd_send_abort(void)
{
    qatomic_set(&dispatch.exiting, true);
    qemu_mutex_lock(&dispatch.mutex);
    qemu_cond_broadcast(&dispatch.cond);
    qemu_mutex_unlock(&dispatch.mutex);
    multifd_device_state_send_wake();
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
    MultiFDSendData *job;
    bool inline_complete;

    qemu_mutex_lock(&dispatch.mutex);
    dispatch.entered++;
    qemu_cond_broadcast(&dispatch.cond);
    while (dispatch.hold && !multifd_send_should_exit()) {
        qemu_cond_wait(&dispatch.cond, &dispatch.mutex);
    }
    if (dispatch.reject || multifd_send_should_exit()) {
        qemu_mutex_unlock(&dispatch.mutex);
        return false;
    }
    job = *data;
    *data = multifd_send_data_alloc();
    inline_complete = dispatch.inline_complete;
    if (!inline_complete) {
        g_ptr_array_add(dispatch.jobs, job);
    }
    qemu_mutex_unlock(&dispatch.mutex);
    if (inline_complete) {
        multifd_device_state_send_complete(&job->u.device_state, 0);
        multifd_send_data_free(job);
    }
    return true;
}

typedef struct Completion {
    unsigned calls;
    int status;
    bool abort;
} Completion;

static void completed(void *opaque, int status)
{
    Completion *c = opaque;

    c->calls++;
    c->status = status;
    if (c->abort) {
        /* Would deadlock if a submission held its queue mutex at callback. */
        multifd_send_abort();
    }
}

static void setup(void)
{
    memset(&dispatch, 0, sizeof(dispatch));
    qemu_mutex_init(&dispatch.mutex);
    qemu_cond_init(&dispatch.cond);
    dispatch.jobs = g_ptr_array_new_with_free_func(
        (GDestroyNotify)multifd_send_data_free);
    multifd_device_state_send_setup();
}

static void cleanup(void)
{
    g_ptr_array_unref(dispatch.jobs);
    multifd_device_state_send_cleanup();
    qemu_cond_destroy(&dispatch.cond);
    qemu_mutex_destroy(&dispatch.mutex);
}

#define TYPE_TEST_OUTPUT "test-multifd-output"
OBJECT_DECLARE_SIMPLE_TYPE(TestOutput, TEST_OUTPUT)

struct TestOutput {
    QIOChannelBuffer parent;
    size_t max_chunk;
    size_t fail_after;
    const uint8_t *payload;
    size_t payload_size;
    size_t direct_bytes;
};

static QIOChannelClass *test_output_parent;

static ssize_t test_output_writev(QIOChannel *ioc, const struct iovec *iov,
                                  size_t niov, int *fds, size_t nfds,
                                  int flags, Error **errp)
{
    TestOutput *s = TEST_OUTPUT(ioc);
    QIOChannelBuffer *bioc = QIO_CHANNEL_BUFFER(s);
    struct iovec limited = iov[0];
    ssize_t ret;

    if (s->fail_after && bioc->usage >= s->fail_after) {
        error_setg(errp, "injected partial write failure");
        return -1;
    }
    limited.iov_len = MIN(limited.iov_len, s->max_chunk);
    ret = test_output_parent->io_writev(ioc, &limited, 1, fds, nfds,
                                        flags, errp);
    if (ret > 0 && (uintptr_t)limited.iov_base >= (uintptr_t)s->payload &&
        (uintptr_t)limited.iov_base - (uintptr_t)s->payload < s->payload_size) {
        s->direct_bytes += ret;
    }
    return ret;
}

static void test_output_class_init(ObjectClass *klass, const void *data)
{
    test_output_parent = QIO_CHANNEL_CLASS(object_class_get_parent(klass));
    QIO_CHANNEL_CLASS(klass)->io_writev = test_output_writev;
}

static const TypeInfo test_output_type = {
    .name = TYPE_TEST_OUTPUT,
    .parent = TYPE_QIO_CHANNEL_BUFFER,
    .instance_size = sizeof(TestOutput),
    .class_init = test_output_class_init,
};

static void test_external_write(gconstpointer opaque)
{
    bool fail = GPOINTER_TO_INT(opaque);
    uint32_t prefix[] = { 0, cpu_to_be32(7), cpu_to_be32(2) };
    uint8_t payload[4096];
    struct iovec input[] = {
        { .iov_base = prefix, .iov_len = sizeof(prefix) },
        { .iov_base = payload, .iov_len = sizeof(payload) },
    };
    struct iovec output[3];
    MultiFDPacketDeviceState_t header = { 0 };
    MultiFDSendParams p = { .iov = output, .packet_device_state = &header };
    Completion completion = { 0 };
    TestOutput *ioc;
    Error *err = NULL;
    int ret;

    setup();
    memset(payload, 0xa7, sizeof(payload));
    g_assert_true(multifd_queue_device_state_iov("vfio0", 1, input, 2,
                                                completed, &completion));
    g_assert_cmpuint(completion.calls, ==, 0);
    p.data = g_ptr_array_index(dispatch.jobs, 0);
    memset(input, 0, sizeof(input)); /* Descriptors belong to the job now. */
    multifd_device_state_send_prepare(&p);
    g_assert_cmpuint(p.iovs_num, ==, 3);
    g_assert_true(p.iov[1].iov_base == prefix);
    g_assert_true(p.iov[2].iov_base == payload);
    g_assert_cmpuint(be32_to_cpu(header.next_packet_size), ==,
                     sizeof(prefix) + sizeof(payload));
    g_assert_cmpstr(header.idstr, ==, "vfio0");
    g_assert_cmpuint(be32_to_cpu(header.instance_id), ==, 1);

    ioc = TEST_OUTPUT(object_new(TYPE_TEST_OUTPUT));
    ioc->max_chunk = 37;
    ioc->payload = payload;
    ioc->payload_size = sizeof(payload);
    ioc->fail_after = fail ? sizeof(header) + sizeof(prefix) + 100 : 0;
    ret = qio_channel_writev_full_all(QIO_CHANNEL(ioc), p.iov, p.iovs_num,
                                      NULL, 0, 0, &err);
    g_assert_cmpint(ret, ==, fail ? -1 : 0);
    g_assert_cmpuint(completion.calls, ==, 0);
    multifd_device_state_send_complete(&p.data->u.device_state,
                                       ret ? -EIO : 0);
    g_assert_cmpuint(completion.calls, ==, 1);
    g_assert_cmpint(completion.status, ==, fail ? -EIO : 0);
    if (fail) {
        g_assert_nonnull(err);
        g_assert_cmpuint(ioc->direct_bytes, >, 0);
        g_assert_cmpuint(ioc->direct_bytes, <, sizeof(payload));
        error_free(err);
    } else {
        QIOChannelBuffer *bioc = QIO_CHANNEL_BUFFER(ioc);

        g_assert_null(err);
        g_assert_cmpuint(ioc->direct_bytes, ==, sizeof(payload));
        g_assert_cmpmem(bioc->data + sizeof(header), sizeof(prefix),
                        prefix, sizeof(prefix));
        g_assert_cmpmem(bioc->data + sizeof(header) + sizeof(prefix),
                        sizeof(payload), payload, sizeof(payload));
    }
    object_unref(OBJECT(ioc));
    cleanup();
    g_assert_cmpuint(completion.calls, ==, 1);
}

static void test_rejection(void)
{
    uint8_t payload[16];
    struct iovec iov[3] = {
        { .iov_base = payload, .iov_len = sizeof(payload) },
        { .iov_base = payload, .iov_len = 1 },
    };
    Completion completion = { 0 };

    setup();
    g_assert_false(multifd_queue_device_state_iov("vfio", 0, iov, 0,
                                                 completed, &completion));
    g_assert_false(multifd_queue_device_state_iov("vfio", 0, iov, 3,
                                                 completed, &completion));
    iov[0].iov_len = UINT32_MAX;
    g_assert_false(multifd_queue_device_state_iov("vfio", 0, iov, 2,
                                                 completed, &completion));
    iov[0].iov_len = sizeof(payload);
    dispatch.reject = true;
    g_assert_false(multifd_queue_device_state_iov("vfio", 0, iov, 1,
                                                 completed, &completion));
    g_assert_cmpuint(completion.calls, ==, 0);
    g_assert_cmpuint(dispatch.jobs->len, ==, 0);
    cleanup();
    g_assert_cmpuint(completion.calls, ==, 0);
}

static void test_teardown(void)
{
    uint8_t payload[16];
    struct iovec iov = { .iov_base = payload, .iov_len = sizeof(payload) };
    Completion completion = { 0 };

    setup();
    g_assert_true(multifd_queue_device_state_iov("vfio", 0, &iov, 1,
                                                completed, &completion));
    cleanup();
    g_assert_cmpuint(completion.calls, ==, 1);
    g_assert_cmpint(completion.status, ==, -ECANCELED);
}

static void test_early_completion(void)
{
    uint8_t payload[16];
    struct iovec iov = { .iov_base = payload, .iov_len = sizeof(payload) };
    Completion completion = { .abort = true };

    setup();
    dispatch.inline_complete = true;
    g_assert_true(multifd_queue_device_state_iov("vfio", 0, &iov, 1,
                                                completed, &completion));
    g_assert_cmpuint(completion.calls, ==, 1);
    g_assert_cmpint(completion.status, ==, 0);
    cleanup();
}

static void test_legacy_copy(void)
{
    char idstr[] = "vfio";
    char payload[] = "copy-owned payload";
    MultiFDSendData *job;

    setup();
    g_assert_true(multifd_queue_device_state(idstr, 0, payload,
                                            sizeof(payload)));
    job = g_ptr_array_index(dispatch.jobs, 0);
    g_assert_true(job->u.device_state.iov[0].iov_base != payload);
    memset(payload, 0, sizeof(payload));
    g_assert_cmpstr(job->u.device_state.iov[0].iov_base, ==,
                    "copy-owned payload");
    multifd_device_state_send_complete(&job->u.device_state, 0);
    cleanup();
}

static void test_device_id(void)
{
    const size_t lengths[] = { 0, 3, 255, 300 };

    for (size_t n = 0; n < G_N_ELEMENTS(lengths); n++) {
        char idstr[301], expected[MULTIFD_DEVICE_STATE_IDSTR_LEN] = { 0 };
        uint8_t payload[16] = { 0 };
        struct iovec input = { payload, sizeof(payload) }, output[3];
        MultiFDPacketDeviceState_t header;
        MultiFDSendParams p = { .iov = output, .packet_device_state = &header };
        Completion completion = { 0 };

        for (size_t i = 0; i < lengths[n]; i++) {
            idstr[i] = 'a' + i % 26;
        }
        idstr[lengths[n]] = 0;
        memcpy(expected, idstr, MIN(lengths[n], sizeof(expected) - 1));
        setup();
        g_assert_true(multifd_queue_device_state_iov(idstr, 9, &input, 1,
                                                     completed, &completion));
        /* A queued job owns the bounded ID even if its caller changes it. */
        memset(idstr, 'z', lengths[n]);
        memset(&header, 0xa5, sizeof(header));
        p.data = g_ptr_array_index(dispatch.jobs, 0);
        multifd_device_state_send_prepare(&p);
        g_assert_cmpmem(header.idstr, sizeof(header.idstr),
                        expected, sizeof(expected));
        g_assert_cmpuint(be32_to_cpu(header.instance_id), ==, 9);
        g_assert_cmpuint(p.iov[0].iov_len, ==, sizeof(header));
        multifd_device_state_send_complete(&p.data->u.device_state, 0);
        cleanup();
        g_assert_cmpuint(completion.calls, ==, 1);
    }
}

static void *submit_thread(void *opaque)
{
    Completion *completion = opaque;
    uint8_t payload[16];
    struct iovec iov = { .iov_base = payload, .iov_len = sizeof(payload) };

    g_assert_false(multifd_queue_device_state_iov("vfio", 0, &iov, 1,
                                                 completed, completion));
    return NULL;
}

static void test_abort_waiters(void)
{
    QemuThread threads[3];
    Completion completions[3] = { 0 };

    setup();
    dispatch.hold = true;
    for (unsigned i = 0; i < G_N_ELEMENTS(threads); i++) {
        qemu_thread_create(&threads[i], "multifd-submitter", submit_thread,
                           &completions[i], QEMU_THREAD_JOINABLE);
    }
    qemu_mutex_lock(&dispatch.mutex);
    while (!dispatch.entered) {
        qemu_cond_wait(&dispatch.cond, &dispatch.mutex);
    }
    qemu_mutex_unlock(&dispatch.mutex);
    multifd_abort_device_state_save_threads();
    for (unsigned i = 0; i < G_N_ELEMENTS(threads); i++) {
        qemu_thread_join(&threads[i]);
        g_assert_cmpuint(completions[i].calls, ==, 0);
    }
    g_assert_cmpuint(dispatch.jobs->len, ==, 0);
    cleanup();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    module_call_init(MODULE_INIT_QOM);
    type_register_static(&test_output_type);
    g_test_add_data_func("/multifd-device-state/external-short-writes",
                         GINT_TO_POINTER(false), test_external_write);
    g_test_add_data_func("/multifd-device-state/partial-failure",
                         GINT_TO_POINTER(true), test_external_write);
    g_test_add_func("/multifd-device-state/rejection", test_rejection);
    g_test_add_func("/multifd-device-state/teardown", test_teardown);
    g_test_add_func("/multifd-device-state/early-completion",
                    test_early_completion);
    g_test_add_func("/multifd-device-state/legacy-copy", test_legacy_copy);
    g_test_add_func("/multifd-device-state/device-id", test_device_id);
    g_test_add_func("/multifd-device-state/abort-waiters", test_abort_waiters);
    return g_test_run();
}
