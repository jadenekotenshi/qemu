/*
 * Western Digital WD1772 floppy disc controller.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_WD1772_H
#define HW_BLOCK_WD1772_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_WD1772 "wd1772"
OBJECT_DECLARE_SIMPLE_TYPE(WD1772State, WD1772)

#define WD1772_DRIVES 4
#define WD1772_BUF    8192
#define WD1772_SECMAX 1024    /* the largest sector: N = 3 */

typedef struct WD1772Drive {
    WD1772State *ctrl;
    BlockBackend *blk;
    int32_t track;            /* where the head is */
    uint8_t tracks, heads, sectors, first;
    uint16_t secsize;
    bool changed;
} WD1772Drive;

struct WD1772State {
    SysBusDevice parent_obj;

    WD1772Drive drives[WD1772_DRIVES];
    int32_t ndrives;

    uint8_t cmd, status, track, sector, data;
    uint8_t pending;          /* status for a delayed completion */
    int32_t op;
    int32_t stepdir;
    int32_t old_track;
    int32_t drive, side;
    bool motor;
    bool intrq;
    uint8_t buf[WD1772_BUF];
    uint32_t buf_pos, buf_len;
    int64_t offset;
    QEMUTimer *timer;

    qemu_irq drq_out, intrq_out, ready_out, dskchg_out;
};

uint8_t wd1772_read(WD1772State *s, unsigned reg);
void wd1772_write(WD1772State *s, unsigned reg, uint8_t val);
/* From the board's latch: drive 0-3, side 0-1, motor on */
void wd1772_select(WD1772State *s, int drive, int side, bool motor);
void wd1772_update_ready(WD1772State *s);
/*
 * Reset the selected drive's disc changed line, as the early Archimedes
 * boards do with latch A bit 7; it stays set while the drive is empty.
 */
void wd1772_reset_changed(WD1772State *s);

#endif
