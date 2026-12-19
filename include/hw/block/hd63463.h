/*
 * Hitachi HD63463 ST506 hard disc controller.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_HD63463_H
#define HW_BLOCK_HD63463_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_HD63463 "hd63463"
OBJECT_DECLARE_SIMPLE_TYPE(HD63463State, HD63463)

#define HD63463_DRIVES  2

struct HD63463State {
    SysBusDevice parent_obj;

    qemu_irq irq;
    QEMUTimer *timer;
    BlockBackend *blk[HD63463_DRIVES];
    uint32_t cyls[HD63463_DRIVES], heads[HD63463_DRIVES], secs[HD63463_DRIVES];

    uint8_t status, ssb, command, om1, cul;
    uint8_t param[16];
    uint8_t buffer[256];
    int rp, wp;         /* 0-15 parameters, 16-271 the sector buffer */
    bool drq, first;
    int drive;
    uint32_t lcyl, lhead, lsect, oplen;
    uint32_t track[HD63463_DRIVES];
    uint32_t nc[HD63463_DRIVES], nh[HD63463_DRIVES], ns[HD63463_DRIVES];
};

/* registers at the offsets the A4x0 decodes them (one 16-bit word each) */
uint32_t hd63463_read(HD63463State *s, unsigned off);
void hd63463_write(HD63463State *s, unsigned off, uint32_t val);

#endif
