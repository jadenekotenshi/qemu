/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * What the firmware and /boot of a Sequent do: find the kernel in the root
 * file system of a DYNIX/ptx disk and load it
 */

#ifndef HW_I386_SEQUENT_BOOT_H
#define HW_I386_SEQUENT_BOOT_H

#include "system/block-backend.h"

/* Where the kernel looks for its struct config_desc (sys/cfg.h) */
#define SEQUENT_CD_LOC          0x2000
#define SEQUENT_CD_BOTTOM       0x4000  /* the first byte /boot does not use */
#define SEQUENT_BNAMESIZE       80      /* the most the kernel copies */

#define VTOC_NPARTS     16

typedef struct SequentFS {
    BlockBackend *blk;
    uint64_t base;
    uint32_t bsize, fsize, iblkno, cgoffset, cgmask, ipg, fpg;
} SequentFS;

/* The slice of the root file system, or -1. ROOT_SLICE: -1 to look for it */
int sequent_find_root(BlockBackend *blk, int root_slice, SequentFS *fs);

/* A file in the root directory; the caller frees it */
uint8_t *sequent_fs_load(SequentFS *fs, const char *name, uint32_t *size);

bool sequent_load_elf(const uint8_t *img, uint32_t size, uint32_t ram_size,
                      uint32_t *entry);

void sequent_put32(uint32_t addr, uint32_t val);
void sequent_put8(uint32_t addr, uint8_t val);
void sequent_put_bytes(uint32_t addr, const void *buf, uint32_t len);

#endif
