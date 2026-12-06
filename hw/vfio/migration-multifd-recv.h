/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ordered admission of multifd payloads to a bounded migration ring. */
#ifndef HW_VFIO_MIGRATION_MULTIFD_RECV_H
#define HW_VFIO_MIGRATION_MULTIFD_RECV_H

#include "io/channel.h"
#include "migration-shmem.h"

typedef struct VFIOMultifdRecv VFIOMultifdRecv;

VFIOMultifdRecv *vfio_multifd_recv_new(void);
/* Attach once, before any payloads are received; keeps a session reference. */
void vfio_multifd_recv_set_shared(VFIOMultifdRecv *r,
                                 VFIOMigrationShmem *shmem);
bool vfio_multifd_recv_has_shared(VFIOMultifdRecv *r);
void vfio_multifd_recv_ready(VFIOMultifdRecv *r);
bool vfio_multifd_recv_wait_ready(VFIOMultifdRecv *r, uint32_t idx,
                                Error **errp);
/* CONFIG supplies the exclusive upper bound for all data packet indices. */
void vfio_multifd_recv_set_final(VFIOMultifdRecv *r, uint32_t idx);
/* Bound packet metadata before allocating the outer per-index queue entry. */
bool vfio_multifd_recv_wait_window(VFIOMultifdRecv *r, uint32_t idx,
                                 Error **errp);
/* Retire the contiguous packet prefix after its outer metadata was removed. */
void vfio_multifd_recv_complete(VFIOMultifdRecv *r, uint32_t next_idx);
/* Wake admission waiters; the caller also shuts down the network channels. */
void vfio_multifd_recv_abort(VFIOMultifdRecv *r);
/* Call after all receive threads and the device load thread have stopped. */
void vfio_multifd_recv_free(VFIOMultifdRecv *r);

/*
 * Consume exactly len bytes. The caller must reject duplicate indices and use
 * this only for a sender advertising ordered dispatch across SYNC cuts.
 * Admission is in index order, but final spans may fill/commit concurrently.
 */
bool vfio_multifd_recv_read(VFIOMultifdRecv *r, uint32_t idx,
                          QIOChannel *ioc, size_t len, Error **errp);

/* Replay a legacy buffered packet, serially from the device load thread. */
bool vfio_multifd_recv_write(VFIOMultifdRecv *r, const void *buf, size_t len,
                           Error **errp);

#endif
