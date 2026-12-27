/*
 * NEC uPD765 floppy disk controller, without DMA
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_UPD765_H
#define HW_BLOCK_UPD765_H

#include "hw/core/sysbus.h"
#include "hw/block/block.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_UPD765 "upd765"
OBJECT_DECLARE_SIMPLE_TYPE(UPD765State, UPD765)

#define UPD765_DRIVES       2
#define UPD765_MAX_SECTOR   1024

typedef struct UPD765Drive {
    BlockConf conf;
    uint8_t head_cyl;       /* where the heads are */
    uint8_t next_id;        /* the sector that READ ID finds, from 0 */
    /* the format of the medium, from the size of the image; 0: none */
    uint8_t cylinders, heads, sectors;
    uint8_t size_code;      /* 128 << size_code bytes in a sector */
} UPD765Drive;

/*
 * The chip alone: the board has the drive select, motor and reset latches.
 * All commands go to the drive that upd765_select() chose, as on boards
 * that do not use the unit pins of the chip.  Sysbus IRQ 0 is INT.
 */
struct UPD765State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    uint8_t reg_shift;
    UPD765Drive drive[UPD765_DRIVES];
    int selected;           /* -1: none */
    QEMUTimer *timer;

    uint8_t phase;
    bool in_reset, tc;
    bool irq_level;
    bool ready;             /* the next byte can be moved */
    bool to_cpu;
    uint8_t cmd[9];
    uint8_t cmd_len, cmd_pos;
    uint8_t result[7];
    uint8_t result_len, result_pos;
    uint8_t seek_st0;       /* for SENSE INTERRUPT STATUS */
    bool seek_done;
    uint8_t pcn;

    uint8_t buf[UPD765_MAX_SECTOR];
    uint32_t buf_len, buf_pos;
};

void upd765_select(UPD765State *s, int drive);
void upd765_set_reset(UPD765State *s, bool level);
void upd765_set_tc(UPD765State *s, bool level);
void upd765_set_ready(UPD765State *s, bool level);
bool upd765_has_disk(UPD765State *s);
bool upd765_irq_level(UPD765State *s);
bool upd765_write_protected(UPD765State *s);

#endif
