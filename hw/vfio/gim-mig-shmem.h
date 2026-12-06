/* SPDX-License-Identifier: MIT */
/*
 * Experimental AMD VFIO migration shared-memory ABI, version 1.
 * Keep this file identical to QEMU's hw/vfio/gim-mig-shmem.h.
 * These ioctls apply only to the vendor migration data fd, not a VFIO
 * device fd. They are not part of the upstream VFIO UAPI.
 */
#ifndef GIM_MIG_SHMEM_UAPI_H
#define GIM_MIG_SHMEM_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define GIM_MIG_SHMEM_VERSION 1
#define GIM_MIG_SHMEM_SIGNATURE 0x414d444dU
#define GIM_MIG_SHMEM_IOCTL_TYPE 0xb7

#define GIM_MIG_SHMEM_SOURCE (1U << 0)
#define GIM_MIG_SHMEM_TARGET (1U << 1)
#define GIM_MIG_SHMEM_CAP_SHARED (1ULL << 0)
#define GIM_MIG_SHMEM_CAP_MULTI (1ULL << 1)
#define GIM_MIG_SHMEM_SPAN_EOF (1U << 0)
#define GIM_MIG_SHMEM_MODE_STREAM 0
#define GIM_MIG_SHMEM_MODE_SHARED 1
#define GIM_MIG_SHMEM_MODE_SHARED_MULTI 2

struct gim_mig_shmem_info {
    __u32 argsz;
    __u32 flags;
    __u32 version;
    __u32 signature;
    __aligned_u64 features;
    __aligned_u64 size;
    __aligned_u64 max_transfer;
    __aligned_u64 generation;
};

struct gim_mig_shmem_buffer {
    __u32 argsz;
    __u32 flags;
    __aligned_u64 generation;
    __s32 fd;
    __u32 reserved;
};

/* QUERY_MULTI is available when QUERY advertises CAP_MULTI. */
struct gim_mig_shmem_multi_info {
    __u32 argsz;
    __u32 flags;
    __aligned_u64 generation;
    __u32 max_leases;
    __u32 reserved;
};

struct gim_mig_shmem_mode {
    __u32 argsz;
    __u32 flags;
    __aligned_u64 generation;
    __u32 mode;
    __u32 reserved;
};

/*
 * PEEK/RESERVE: length is the requested maximum; token/offset/flags are 0.
 * Success returns one contiguous span. EAGAIN means poll and retry;
 * ENOMSG means temporary pre-copy exhaustion. Final source EOF returns
 * SPAN_EOF and zero token/offset/length.
 * RELEASE/COMMIT: echo the whole span with flags=0. Partial completion is
 * not supported. On I/O failure terminate the transfer session instead.
 * In SHARED_MULTI mode, acquire in stream order and complete in any order.
 * Only a contiguous completed prefix is reclaimed/published. A full lease
 * queue returns EAGAIN. Final source EOF waits for every lease to finish.
 */
struct gim_mig_shmem_span {
    __u32 argsz;
    __u32 flags;
    __aligned_u64 generation;
    __aligned_u64 token;
    __aligned_u64 offset;
    __aligned_u64 length;
};

#define GIM_MIG_SHMEM_QUERY \
    _IOWR(GIM_MIG_SHMEM_IOCTL_TYPE, 0, struct gim_mig_shmem_info)
#define GIM_MIG_SHMEM_GET_BUFFER \
    _IOWR(GIM_MIG_SHMEM_IOCTL_TYPE, 1, struct gim_mig_shmem_buffer)
#define GIM_MIG_SHMEM_SET_MODE \
    _IOW(GIM_MIG_SHMEM_IOCTL_TYPE, 2, struct gim_mig_shmem_mode)
#define GIM_MIG_SHMEM_PEEK \
    _IOWR(GIM_MIG_SHMEM_IOCTL_TYPE, 3, struct gim_mig_shmem_span)
#define GIM_MIG_SHMEM_RELEASE \
    _IOW(GIM_MIG_SHMEM_IOCTL_TYPE, 4, struct gim_mig_shmem_span)
#define GIM_MIG_SHMEM_RESERVE \
    _IOWR(GIM_MIG_SHMEM_IOCTL_TYPE, 5, struct gim_mig_shmem_span)
#define GIM_MIG_SHMEM_COMMIT \
    _IOW(GIM_MIG_SHMEM_IOCTL_TYPE, 6, struct gim_mig_shmem_span)
#define GIM_MIG_SHMEM_QUERY_MULTI \
    _IOWR(GIM_MIG_SHMEM_IOCTL_TYPE, 7, struct gim_mig_shmem_multi_info)

#endif
