/*
 * Intel 82586 IEEE 802.3 Ethernet LAN coprocessor.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_I82586_H
#define HW_NET_I82586_H

#include "hw/core/qdev.h"
#include "net/net.h"
#include "system/memory.h"
#include "qom/object.h"

#define TYPE_I82586 "i82586"
OBJECT_DECLARE_SIMPLE_TYPE(I82586State, I82586)

struct I82586State {
    DeviceState parent_obj;

    NICState *nic;
    NICConf conf;
    qemu_irq irq;
    AddressSpace *as;       /* the chip's bus, set by the board */
    uint32_t addr_mask;     /* address lines the board decodes */
    QEMUTimer *cu_timer;

    bool initialised;
    uint32_t scb_base;      /* 24-bit base of the offsets in structures */
    uint16_t scb;           /* offset of the SCB */
    uint16_t status;        /* SCB status: CX FR CNA RNR, CUS, RUS */
    uint16_t cbl;           /* the command block being run */
    uint16_t rfd;           /* the next free frame descriptor */
    uint16_t rbd;           /* the next free buffer descriptor */
    uint8_t config[12];
    uint8_t ia[6];
    bool irq_level;
};

/* channel attention: the CPU wants the chip to look at the SCB */
void i82586_ca(I82586State *s);
/* the RESET pin */
void i82586_set_reset(I82586State *s, bool active);

#endif
