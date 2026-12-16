/*
 * HP 9000/300 (68k) workstations: shared definitions
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M68K_HP300_H
#define HW_M68K_HP300_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

/*
 * DIO interrupts: every device has eight outputs, one per 68k level
 * (only 1-7 are used); the board ORs the same level of all devices.
 */
#define HP300_IRQ_LEVELS    8

/* DIO select code n of the internal (n < 32: 0x400000) or the external
 * (0x600000) I/O space, and the DIO-II space for n >= 132 */
static inline hwaddr hp300_sc_addr(int sc)
{
    if (sc >= 132) {
        return 0x1000000 + (hwaddr)(sc - 132) * 0x400000;
    }
    return 0x600000 + (hwaddr)sc * 0x10000;
}

/* DMA requests and acknowledges between the 98620 and the cards */
typedef struct HP300DMAClient HP300DMAClient;
struct HP300DMAClient {
    void *opaque;
    uint8_t (*read)(void *opaque, int channel);
    void (*write)(void *opaque, int channel, uint8_t val);
    bool dreq[2];
};

#define TYPE_HP300_HI "hp300-hi"
#define TYPE_HP300_DMA "hp98620"
#define TYPE_HP300_SERIAL "hp98644"
#define TYPE_HP300_SCSI "hp98265a"
#define TYPE_HP300_TOPCAT "hp-topcat"
#define TYPE_HP300_CATSEYE "hp98550"
#define TYPE_HP300_LAN "hp98643"

/* hp98620: cards call this when their DMA request lines change */
void hp300_dma_register(DeviceState *dma, HP300DMAClient *c);
void hp300_dma_kick(DeviceState *dma);

#endif
