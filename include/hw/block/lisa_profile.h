/*
 * Apple ProFile and Widget hard disks, on a Lisa parallel port
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_LISA_PROFILE_H
#define HW_BLOCK_LISA_PROFILE_H

#include "hw/core/qdev.h"
#include "system/block-backend.h"
#include "qom/object.h"

#define TYPE_LISA_PROFILE "lisa-profile"
OBJECT_DECLARE_SIMPLE_TYPE(LisaProfileState, LISA_PROFILE)

#define PROFILE_BLOCK   532     /* 20 tag bytes, then 512 data bytes */
#define PROFILE_TAG     20

struct LisaProfileState {
    DeviceState parent_obj;

    BlockBackend *blk;
    qemu_irq bsy;           /* the BSY line, high when not busy */

    bool dc42;              /* a DiskCopy 4.2 image: data, then tags */
    bool tagged;            /* an image keeping each sector's tag (.aif) */
    uint32_t blocks;

    int state;
    bool busy;
    uint8_t reply;          /* the byte on the bus while busy */
    bool cmd;               /* CMD asserted */
    bool lisa_reads;        /* the R/W line: the Lisa reads the bus */

    bool widget;            /* the Lisa 2/10's Widget */
    bool tags_first;        /* a Widget whose system takes tags first */
    uint8_t command[16];
    int ncommand;
    uint32_t multi_block;   /* a Widget's next block to read or write */
    int multi_left;
    uint8_t buf[4 + PROFILE_BLOCK];
    int pos, len;
    QEMUTimer *timer;
    int next_state;
};

/* The byte the drive puts on the bus, or -1 if it is not driving it */
int lisa_profile_data(LisaProfileState *s);
/* The Lisa's control lines: CMD (active low) and R/W (high: Lisa reads) */
void lisa_profile_control(LisaProfileState *s, bool cmd_low, bool lisa_reads,
                          uint8_t bus);
/* A pulse on PSTRB, with what the Lisa puts on the bus */
void lisa_profile_strobe(LisaProfileState *s, uint8_t bus);
/* CRES from the keyboard VIA's PB7 */
void lisa_profile_reset(LisaProfileState *s);
bool lisa_profile_busy(LisaProfileState *s);

#endif
