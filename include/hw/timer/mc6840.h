/*
 * Motorola MC6840 programmable timer module
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TIMER_MC6840_H
#define HW_TIMER_MC6840_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MC6840 "mc6840"
OBJECT_DECLARE_SIMPLE_TYPE(MC6840State, MC6840)

typedef struct MC6840Timer {
    uint8_t cr;
    uint16_t latch;
    uint16_t counter;       /* while stopped or clocked from outside */
    bool running;           /* counting on the clock, timer below */
    bool output;
    bool fired;             /* single-shot done */
    int64_t start_ns;       /* when the counter last held latch */
    int64_t period;         /* clocks from start to the time-out */
    uint32_t missed;        /* time-outs while the flag was still up */
    QEMUTimer *timer;
} MC6840Timer;

struct MC6840State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;

    uint32_t clock_hz;
    bool chain_o3_c2;       /* timer 2's external clock is timer 3's output */

    MC6840Timer t[3];
    uint8_t status;
    uint8_t status_read;
    uint8_t msb_buf;
    uint8_t lsb_buf;
    bool irq_state;
};

#endif
