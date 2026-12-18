/*
 * Intel UPI-41 / 8042 microcontroller core (MCS-48 instruction set)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M68K_UPI41_H
#define HW_M68K_UPI41_H

#include "migration/vmstate.h"

#define UPI41_ROM_SIZE  2048
#define UPI41_RAM_SIZE  256

typedef struct UPI41 UPI41;

struct UPI41 {
    uint8_t rom[UPI41_ROM_SIZE];
    uint8_t ram[UPI41_RAM_SIZE];

    uint16_t pc;
    uint8_t a;
    uint8_t psw;
    uint8_t timer;
    uint8_t prescaler;
    uint8_t dbbi;
    uint8_t dbbo;
    uint8_t sts;            /* user bits 7-4, OBF bit 0, IBF bit 1 */
    uint8_t p1;
    uint8_t p2;
    bool f1;
    bool timer_run;
    bool counter_run;
    bool timer_flag;        /* JTF */
    bool timer_overflow;    /* interrupt request */
    bool tirq_en;
    bool xirq_en;
    bool in_irq;
    bool flags_en;
    bool dma_en;
    bool t1_last;

    /* hooks to the board */
    void *opaque;
    uint8_t (*port_in)(void *opaque, int port);
    void (*port_out)(void *opaque, int port, uint8_t val);
    int (*test_in)(void *opaque, int t);
};

void upi41_reset(UPI41 *u);
int upi41_run(UPI41 *u, int cycles);
uint8_t upi41_host_read(UPI41 *u, int a0);
void upi41_host_write(UPI41 *u, int a0, uint8_t val);

extern const VMStateDescription vmstate_upi41;

#define VMSTATE_UPI41(_field, _state) \
    VMSTATE_STRUCT(_field, _state, 1, vmstate_upi41, UPI41)

#endif
