/*
 * NEC uPD72065 floppy disc controller (a uPD765A with the PC/AT DOR and
 * DIR registers), as in the Chips and Technologies 82C710/82C711.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_UPD72065_H
#define HW_BLOCK_UPD72065_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_UPD72065 "upd72065"
OBJECT_DECLARE_SIMPLE_TYPE(UPD72065State, UPD72065)

#define UPD72065_DRIVES 2
#define UPD72065_SECMAX 1024

typedef struct UPD72065Drive {
    BlockBackend *blk;
    int32_t track;            /* where the head is */
    uint8_t tracks, heads, sectors, first;
    uint16_t secsize;
    bool changed;
} UPD72065Drive;

struct UPD72065State {
    SysBusDevice parent_obj;

    UPD72065Drive drives[UPD72065_DRIVES];

    uint8_t dor, rate;
    int32_t phase;
    uint8_t cmd[9];
    uint32_t cmd_pos, cmd_len;
    uint8_t res[10];
    uint32_t res_pos, res_len;
    bool nd;                  /* SPECIFY: no DMA */

    /* the transfer under way */
    int32_t op;
    uint8_t drive, head, c, h, r, n, eot, fill;
    bool mt;
    uint32_t count;           /* FORMAT: ID bytes taken */
    uint8_t buf[UPD72065_SECMAX];
    uint32_t pos, len;
    bool tc;

    uint8_t seek_st0[UPD72065_DRIVES];
    uint8_t seek_pending;     /* drives with a seek end to sense */
    uint8_t seek_busy;
    uint32_t reset_poll;
    uint32_t idrot;

    bool irq, drq;
    bool index;               /* in the index pulse */
    qemu_irq irq_out, drq_out, index_out;
    QEMUTimer *timer, *index_timer;
};

/* registers 0-7 at their PC offsets from 0x3f0 */
uint8_t upd72065_read(UPD72065State *s, unsigned reg);
void upd72065_write(UPD72065State *s, unsigned reg, uint8_t val);
/* a DMA acknowledge, with terminal count on the last byte */
uint8_t upd72065_dack_read(UPD72065State *s, bool tc);
void upd72065_dack_write(UPD72065State *s, uint8_t val, bool tc);

#endif
