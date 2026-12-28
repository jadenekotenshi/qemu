/*
 * NCR Tower fix/flex disk controller (Western Digital, Multibus)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_TOWER_WD_H
#define HW_BLOCK_TOWER_WD_H

#include "hw/core/sysbus.h"
#include "system/block-backend.h"
#include "qom/object.h"

#define TYPE_TOWER_WD "tower-wd"
OBJECT_DECLARE_SIMPLE_TYPE(TowerWDState, TOWER_WD)

/* units 0 and 1 are the hard disks, 4 and 5 the floppy drives */
#define TOWER_WD_UNITS      8
#define TOWER_WD_FLOPPY     4
#define TOWER_WD_PARAMS     16

#define TOWER_WD_SECTOR     512

/*
 * Multibus memory: copies LEN bytes from or to the address and returns
 * false if no memory answers there.
 */
typedef bool (*TowerWDDMA)(void *opaque, uint32_t addr, void *buf,
                           uint32_t len, bool to_memory);

typedef struct TowerWDDrive {
    TowerWDState *ctl;
    BlockBackend *blk;
    bool present;           /* there is a disk */
    bool read_only;

    /* what the disk is */
    uint32_t blocks;
    uint32_t cylinders;
    uint32_t heads;
    uint32_t sectors;

    /* what the driver says that it is */
    uint16_t param[TOWER_WD_PARAMS];

    uint32_t last_block;
    uint8_t error_bits;
    uint32_t *ecc;          /* how the ECC of raw writes differs */
} TowerWDDrive;

struct TowerWDState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    TowerWDDMA dma;
    void *dma_opaque;

    TowerWDDrive drive[TOWER_WD_UNITS];

    uint16_t latch;         /* the low half of the command block address */
    uint32_t iopb;

    /* the 8259A; the controller is on its input 4 */
    uint8_t pic_icw1;
    uint8_t pic_step;       /* the ICW that comes next, or 0 */
    uint8_t pic_vector;
    uint8_t pic_irr, pic_isr, pic_imr;
    bool pic_poll;
    bool pic_read_isr;
};

void tower_wd_set_dma(TowerWDState *s, TowerWDDMA fn, void *opaque);

/* The interrupt acknowledge cycle: returns the vector of the 8259A */
int tower_wd_iack(TowerWDState *s);

/* For the firmware: read blocks of a disk; returns a completion code */
int tower_wd_read(TowerWDState *s, int unit, uint32_t block, uint32_t count,
                  void *buf);

#endif
