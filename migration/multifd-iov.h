/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_MIGRATION_MULTIFD_IOV_H
#define QEMU_MIGRATION_MULTIFD_IOV_H

#include "system/ram_addr.h"

/*
 * Build a RAM payload iovec in wire-offset order, merging adjacent pages.
 * The caller supplies validated offsets in one RAMBlock and space for num
 * entries. Headers and other batches must remain outside this array.
 */
static inline uint32_t multifd_ram_iov(struct iovec *iov, uint8_t *host,
                                      const ram_addr_t *offset, uint32_t num,
                                      uint32_t page_size)
{
    uint32_t niov = 0;

    for (uint32_t i = 0; i < num; i++) {
        uint8_t *page = host + offset[i];

        if (niov && (uint8_t *)iov[niov - 1].iov_base +
                    iov[niov - 1].iov_len == page) {
            iov[niov - 1].iov_len += page_size;
        } else {
            iov[niov].iov_base = page;
            iov[niov].iov_len = page_size;
            niov++;
        }
    }

    return niov;
}

#endif
