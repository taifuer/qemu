/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Experimental vendor migration shared-buffer transport. */
#ifndef HW_VFIO_MIGRATION_SHMEM_H
#define HW_VFIO_MIGRATION_SHMEM_H

#include "qapi/error.h"

typedef struct VFIOMigrationShmem VFIOMigrationShmem;
typedef struct VFIOMigrationShmemLease VFIOMigrationShmemLease;

typedef enum VFIOMigrationShmemWait {
    VFIO_MIG_SHMEM_WAIT_SEND_WINDOW,
    VFIO_MIG_SHMEM_WAIT_SEND_DRAIN,
    VFIO_MIG_SHMEM_WAIT_RECV_READY,
    VFIO_MIG_SHMEM_WAIT_RECV_WINDOW,
    VFIO_MIG_SHMEM_WAIT_RECV_ORDER,
    VFIO_MIG_SHMEM_WAIT_COUNT,
} VFIOMigrationShmemWait;

typedef struct VFIOMigrationShmemWaitStats {
    uint64_t calls;
    uint64_t wait_ns;
} VFIOMigrationShmemWaitStats;

/*
 * Session-local payload counters exclude packet headers and device config.
 * shared_bytes and compat_bytes count successful RELEASE/COMMIT only, with
 * compat_bytes identifying buffered legacy replay on a shared destination.
 * copied_bytes counts replay memcpy bytes, accounted when finishing a lease
 * even if COMMIT fails. The shared path can still copy a QEMUFile prefetched
 * prefix or use TLS buffers; shared_bytes is a transport-path counter, not a
 * count of socket zero-copy.
 * Abandoned leases returned ECANCELED; this is not a migration cancel count.
 * Wait times include reacquisition of the associated condition-variable lock.
 */
typedef struct VFIOMigrationShmemStats {
    uint64_t shared_bytes;
    uint64_t compat_bytes;
    uint64_t copied_bytes;
    uint64_t acquired_leases;
    uint64_t completed_leases;
    uint64_t abandoned_leases;
    uint64_t failed_leases;
    unsigned active_leases;
    unsigned peak_leases;
    uint64_t acquire_errors;
    uint64_t finish_errors;
    uint64_t driver_eagain;
    uint64_t lease_limit_hits;
    uint64_t precopy_empty;
    uint64_t poll_calls;
    uint64_t poll_timeouts;
    uint64_t poll_errors;
    uint64_t poll_interrupts;
    /* A wait may be cancelled before its underlying poll is entered. */
    uint64_t poll_cancelled;
    uint64_t poll_wait_ns;
    VFIOMigrationShmemWaitStats waits[VFIO_MIG_SHMEM_WAIT_COUNT];
} VFIOMigrationShmemStats;

/* Injectable host operations; control/wait return negative errno on failure. */
typedef struct VFIOMigrationShmemOps {
    int (*control)(void *opaque, int fd, unsigned long cmd, void *arg);
    void *(*map)(void *opaque, int fd, size_t size, int prot, Error **errp);
    void (*unmap)(void *opaque, void *addr, size_t size);
    void (*close)(void *opaque, int fd);
    int (*wait)(void *opaque, int fd, bool source, int timeout_ms);
    int (*duplicate)(void *opaque, int fd);
} VFIOMigrationShmemOps;

/*
 * Return 1 if shared mode was activated, 0 if the ABI is unsupported, or a
 * negative errno. data_fd remains caller-owned; the backend owns a duplicate.
 * No stream bytes are consumed.
 * NULL ops selects the real host operations. Only an unsupported QUERY permits
 * fallback; legacy_amd also accepts EINVAL from QUERY for older AMD GIM. The
 * caller derives that flag from the host PCI vendor ID, before guest overrides.
 * Failures after discovering this ABI are fatal to the session.
 */
int vfio_migration_shmem_open(VFIOMigrationShmem **out, int data_fd,
                             bool source, bool legacy_amd,
                             const VFIOMigrationShmemOps *ops,
                             void *opaque, Error **errp);

/* As above, requiring the multi-lease capability and activating multi mode. */
int vfio_migration_shmem_open_multi(VFIOMigrationShmem **out, int data_fd,
                                   bool source, bool legacy_amd,
                                   const VFIOMigrationShmemOps *ops,
                                   void *opaque, Error **errp);
bool vfio_migration_shmem_is_multi(VFIOMigrationShmem *s);
unsigned vfio_migration_shmem_max_leases(VFIOMigrationShmem *s);

/* Set once after open, before publishing the session to other threads. */
void vfio_migration_shmem_set_name(VFIOMigrationShmem *s, const char *name);
/* Take a consistent snapshot while retaining an existing session reference. */
void vfio_migration_shmem_get_stats(VFIOMigrationShmem *s,
                                   VFIOMigrationShmemStats *stats);
/* Record an actual condition wait; a not-yet-attached session may be NULL. */
void vfio_migration_shmem_account_wait(VFIOMigrationShmem *s,
                                      VFIOMigrationShmemWait kind,
                                      uint64_t wait_ns);

/*
 * Acquire in byte-stream order; complete independent leases in any order.
 * Each lease keeps the mapping and duplicated data fd alive. Completion always
 * consumes *lease, even on error. success=false aborts without RELEASE/COMMIT.
 * Independent lease operations are thread-safe.
 */
int vfio_migration_shmem_acquire_lease(VFIOMigrationShmem *s, size_t max_size,
                                     VFIOMigrationShmemLease **lease,
                                     uint8_t **buf, size_t *size);
int vfio_migration_shmem_finish_lease(VFIOMigrationShmemLease **lease,
                                    bool success);
/* Mark a whole target lease immediately after the compatibility memcpy. */
void vfio_migration_shmem_lease_mark_copied(VFIOMigrationShmemLease *lease);
void vfio_migration_shmem_abort(VFIOMigrationShmem *s);
/* Acquire a reference while the caller's existing reference is still valid. */
VFIOMigrationShmem *vfio_migration_shmem_ref(VFIOMigrationShmem *s);
void vfio_migration_shmem_unref(VFIOMigrationShmem *s);

/*
 * Acquire at most max_size bytes. Return 1 for a lease, 0 for source EOF, or a
 * negative errno. -ENOMSG denotes temporary pre-copy exhaustion and -EAGAIN
 * means wait and retry. The returned pointer is valid until finish or close.
 */
int vfio_migration_shmem_acquire(VFIOMigrationShmem *s, size_t max_size,
                                uint8_t **buf, size_t *size);
int vfio_migration_shmem_finish(VFIOMigrationShmem *s);
int vfio_migration_shmem_wait(VFIOMigrationShmem *s, int timeout_ms);

/*
 * Abort and drop the owner reference. Outstanding independent leases retain
 * the mapping until their callbacks finish; they cannot issue late ioctls.
 * Stop other callers before closing. The serialized single-lease API above
 * discards its unfinished lease here without committing or releasing it.
 */
void vfio_migration_shmem_close(VFIOMigrationShmem **s);

#endif
