/*
 * Apple Lisa COPS: keyboard, mouse, clock and soft power
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INPUT_LISA_COPS_H
#define HW_INPUT_LISA_COPS_H

#include "hw/core/qdev.h"
#include "hw/misc/via6522.h"
#include "ui/input.h"
#include "qom/object.h"

#define TYPE_LISA_COPS "lisa-cops"
OBJECT_DECLARE_SIMPLE_TYPE(LisaCopsState, LISA_COPS)

#define LISA_COPS_QUEUE 256

struct LisaCopsState {
    DeviceState parent_obj;

    VIA6522State *via;      /* the keyboard VIA: port A, CA1, CA2 */
    qemu_irq nmi;

    /* properties */
    uint8_t kbd_id;

    /* bytes for the CPU, and the one on port A */
    uint8_t queue[LISA_COPS_QUEUE];
    int qhead, qcount;
    uint8_t out;
    bool presenting;        /* out is on port A, waiting for the CPU */
    QEMUTimer *timer;

    bool crdy;              /* the handshake line on PB6 */
    uint8_t last_ddra;
    bool kbd_reset;         /* PB0 low: keyboard held in reset */

    bool port_on;
    bool mouse_on;
    uint8_t mouse_interval; /* in 4 ms */
    int mouse_dx, mouse_dy;
    bool mouse_button;
    QEMUTimer *mouse_timer;
    uint8_t nmi_key;
    bool nmi_key_set;

    /*
     * The clock: its digits (y ddd hh mm ss t) as they were at clk_base
     * on the virtual clock, counting while it runs; and the timer, whole
     * seconds that count down while the timer is on.
     */
    uint8_t clk[11];
    int64_t clk_base;
    bool clk_running;
    uint8_t clk_mode;       /* mm of the last 0010 spmm command */
    uint32_t timer_secs;    /* the timer as set */
    int64_t timer_due;      /* when it runs out, or -1 */
    QEMUTimer *alarm_timer;
    bool clock_set_mode;
    uint8_t clock_nibbles[16];
    int clock_count;

    QemuInputHandlerState *input;
    Notifier powerdown;
};

/* The pins the COPS drives on port A */
uint8_t lisa_cops_pa(LisaCopsState *s);
/* CRDY on PB6 */
bool lisa_cops_crdy(LisaCopsState *s);
/* The CPU changed port A (its data direction register sends a command) */
void lisa_cops_pa_written(LisaCopsState *s, uint8_t val, uint8_t ddr);
/* CA2 from the VIA: low when the CPU reads the byte */
void lisa_cops_ca2(LisaCopsState *s, int level);
/* PB0: keyboard reset, active low */
void lisa_cops_kbd_reset(LisaCopsState *s, bool reset);

#endif
