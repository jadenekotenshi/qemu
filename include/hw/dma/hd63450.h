/*
 * Hitachi HD63450 DMA controller
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_HD63450_H
#define HW_DMA_HD63450_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_HD63450 "hd63450"
OBJECT_DECLARE_SIMPLE_TYPE(HD63450State, HD63450)

#define HD63450_CHANNELS    4

typedef struct HD63450Channel {
    uint8_t csr, cer, dcr, ocr, scr, ccr, niv, eiv, mfc, cpr, dfc, bfc;
    uint16_t mtc, btc;
    uint32_t mar, dar, bar;
} HD63450Channel;

/* The board's turn: the channel runs, and has operands to move */
typedef void (*HD63450KickFn)(void *opaque, int channel);

/*
 * The chip counts and makes the addresses; the board moves the data, as many
 * operands at a time as it can.  Sysbus IRQ 0 is the interrupt request.
 */
struct HD63450State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    HD63450Channel ch[HD63450_CHANNELS];
    uint8_t gcr;

    HD63450KickFn kick;
    void *kick_opaque;
};

void hd63450_set_kick(HD63450State *s, HD63450KickFn fn, void *opaque);

/*
 * The next operands of a channel: how many there are at addresses that count
 * up from *mar (0: the channel does not run).  *to_memory is the direction.
 */
uint32_t hd63450_next(HD63450State *s, int channel, uint32_t *mar,
                      bool *to_memory);

/* The board moved this many of them */
void hd63450_done(HD63450State *s, int channel, uint32_t count);

/* The vector for the interrupt acknowledge cycle, or -1 */
int hd63450_iack(HD63450State *s);

#endif
