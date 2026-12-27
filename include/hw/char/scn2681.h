/*
 * Signetics SCN2681 / Motorola MC68681 dual serial controller (DUART)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_SCN2681_H
#define HW_CHAR_SCN2681_H

#include "hw/core/sysbus.h"
#include "chardev/char-fe.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_SCN2681 "scn2681"
OBJECT_DECLARE_SIMPLE_TYPE(SCN2681State, SCN2681)

#define SCN2681_CHANNELS    2
#define SCN2681_FIFO        3
#define SCN2681_OUTPUTS     8
#define SCN2681_INPUTS      7

typedef struct SCN2681Channel {
    SCN2681State *chip;
    CharFrontend chr;
    QEMUTimer *tx_timer;

    uint8_t mr[2];
    uint8_t mr_ptr;
    uint8_t csr;
    bool rx_on, tx_on;

    uint8_t rx_fifo[SCN2681_FIFO];
    uint8_t rx_stat[SCN2681_FIFO];  /* SR bits 5-7 of each character */
    uint8_t rx_count;
    bool overrun;

    uint8_t shift;                  /* the character on the line */
    uint8_t hold;                   /* the one that waits for it */
    bool shift_full, hold_full;
} SCN2681Channel;

/*
 * Outputs: sysbus IRQ 0 is INTRN.  The GPIO outputs "op" are the pins OP0
 * to OP7, 1 for a pin that is low: with the OPCR bits 4-7 set, OP4 to OP7
 * are the interrupt requests RxRDYA, RxRDYB, TxRDYA and TxRDYB.
 * Inputs: the GPIO inputs "ip" are the pins IP0 to IP6.
 */
struct SCN2681State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    qemu_irq op[SCN2681_OUTPUTS];
    uint8_t reg_shift;
    uint32_t frequency;             /* of the crystal, 3.6864 MHz */
    SCN2681Channel ch[SCN2681_CHANNELS];

    uint8_t acr, imr, isr, ivr, opcr, opr;
    uint8_t ip, ip_delta;
    uint16_t ct_preset;
    bool ct_run;
    int64_t ct_start;               /* when the counter was loaded */
    QEMUTimer *ct_timer;
};

/* The vector for the interrupt acknowledge cycle (68681) */
uint8_t scn2681_vector(SCN2681State *s);

#endif
