/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Experimental vendor migration shared-buffer transport. */
#ifndef HW_VFIO_MIGRATION_SHMEM_H
#define HW_VFIO_MIGRATION_SHMEM_H

#include "qapi/error.h"

typedef struct VFIOMigrationShmem VFIOMigrationShmem;

/* Injectable host operations; control/wait return negative errno on failure. */
typedef struct VFIOMigrationShmemOps {
    int (*control)(void *opaque, int fd, unsigned long cmd, void *arg);
    void *(*map)(void *opaque, int fd, size_t size, int prot, Error **errp);
    void (*unmap)(void *opaque, void *addr, size_t size);
    void (*close)(void *opaque, int fd);
    int (*wait)(void *opaque, int fd, bool source, int timeout_ms);
} VFIOMigrationShmemOps;

/*
 * Return 1 if shared mode was activated, 0 if the ABI is unsupported, or a
 * negative errno. data_fd remains caller-owned. No stream bytes are consumed.
 * NULL ops selects the real host operations. Only an unsupported QUERY permits
 * fallback; legacy_amd also accepts EINVAL from QUERY for older AMD GIM. The
 * caller derives that flag from the host PCI vendor ID, before guest overrides.
 * Failures after discovering this ABI are fatal to the session.
 */
int vfio_migration_shmem_open(VFIOMigrationShmem **out, int data_fd,
                             bool source, bool legacy_amd,
                             const VFIOMigrationShmemOps *ops,
                             void *opaque, Error **errp);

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
 * The caller must stop all users before closing. An unfinished lease is never
 * committed or released here; the caller closes data_fd to abort its session.
 */
void vfio_migration_shmem_close(VFIOMigrationShmem **s);

#endif
