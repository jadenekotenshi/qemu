/*
 * NEC uPD7201 multiprotocol serial controller, asynchronous mode
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_UPD7201_H
#define HW_CHAR_UPD7201_H

#include "hw/core/sysbus.h"
#include "chardev/char-fe.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_UPD7201 "upd7201"
OBJECT_DECLARE_SIMPLE_TYPE(UPD7201State, UPD7201)

#define UPD7201_CHANNELS    2
#define UPD7201_FIFO        3

typedef struct UPD7201Channel {
    UPD7201State *chip;
    CharFrontend chr;
    QEMUTimer *tx_timer;
    QEMUTimer *rx_timer;

    uint8_t wr[8];
    uint8_t reg;            /* the register the next access is for */

    uint8_t rx_fifo[UPD7201_FIFO];
    uint8_t rx_count;
    uint8_t rx_error;       /* RR1 bits 4-6 */
    bool rx_wait_first;     /* interrupt on the next character only */
    bool break_seen;

    uint8_t tx_data;
    bool tx_empty;

    /* interrupts pending */
    bool rx_ip, tx_ip, ext_ip;
} UPD7201Channel;

struct UPD7201State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    uint8_t reg_shift;
    UPD7201Channel ch[UPD7201_CHANNELS];
    bool int_pending;       /* RR0 bit 1 of channel A */
};

/*
 * For firmware calls: write a character to a channel's line, and take a
 * received one from it (-1 if there is none).
 */
void upd7201_putc(UPD7201State *s, int channel, uint8_t c);
int upd7201_getc(UPD7201State *s, int channel);

#endif
