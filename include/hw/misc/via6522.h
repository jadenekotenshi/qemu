/*
 * 6522 Versatile Interface Adapter, after the datasheet
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Unlike the older mos6522 model this one has input pins, the input
 * latches, the CA2/CB2 handshakes, the shift register and the PB7 output
 * of timer 1.  The board connects the pins with via6522_set_ports() and
 * drives the control lines with via6522_set_ca1() and friends.
 */

#ifndef HW_MISC_VIA6522_H
#define HW_MISC_VIA6522_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_VIA6522 "via6522"
OBJECT_DECLARE_SIMPLE_TYPE(VIA6522State, VIA6522)

/* Register numbers */
enum {
    VIA6522_ORB = 0,
    VIA6522_ORA = 1,
    VIA6522_DDRB = 2,
    VIA6522_DDRA = 3,
    VIA6522_T1CL = 4,
    VIA6522_T1CH = 5,
    VIA6522_T1LL = 6,
    VIA6522_T1LH = 7,
    VIA6522_T2CL = 8,
    VIA6522_T2CH = 9,
    VIA6522_SR = 10,
    VIA6522_ACR = 11,
    VIA6522_PCR = 12,
    VIA6522_IFR = 13,
    VIA6522_IER = 14,
    VIA6522_ORA_NH = 15,
};

/* Interrupt flags */
#define VIA6522_IRQ_CA2 0x01
#define VIA6522_IRQ_CA1 0x02
#define VIA6522_IRQ_SR  0x04
#define VIA6522_IRQ_CB2 0x08
#define VIA6522_IRQ_CB1 0x10
#define VIA6522_IRQ_T2  0x20
#define VIA6522_IRQ_T1  0x40

/*
 * What the VIA's ports are connected to.  Every callback may be NULL: a
 * pin nobody drives reads as 1.
 *
 * read_pa/read_pb return the level of the pins; for port B the VIA puts
 * its own output register on the output pins.  write_pa/write_pb tell
 * the board that an output changed: the value has 1s on input pins
 * (pulled up), and the direction register says which pins are outputs.
 * ca2/cb2 are the levels of CA2 and CB2 when they are outputs.  sr_out
 * is called for every byte shifted out of the shift register, with the
 * number of input clock cycles each bit lasts; when it runs free, also
 * when its rate changes, and with 0 cycles when it stops running free.
 */
typedef struct VIA6522Ports {
    uint8_t (*read_pa)(void *opaque);
    uint8_t (*read_pb)(void *opaque);
    void (*write_pa)(void *opaque, uint8_t val, uint8_t ddr);
    void (*write_pb)(void *opaque, uint8_t val, uint8_t ddr);
    void (*ca2)(void *opaque, int level);
    void (*cb2)(void *opaque, int level);
    void (*sr_out)(void *opaque, uint8_t byte, uint32_t bit_cycles,
                   bool free_running);
} VIA6522Ports;

struct VIA6522State {
    SysBusDevice parent_obj;

    MemoryRegion mem;
    qemu_irq irq;

    /* properties */
    uint32_t frequency;     /* phase 2 clock, Hz */
    uint8_t reg_shift;      /* register n is at n << reg_shift */
    bool odd_only;          /* only odd byte addresses decode */
    bool e_sync;            /* the CPU waits for the clock's edge */

    const VIA6522Ports *ports;
    void *opaque;

    uint8_t orb, ora, ddrb, ddra;
    uint8_t ira_latch, irb_latch;
    uint8_t acr, pcr, ifr, ier;
    uint8_t sr;
    int sr_count;           /* bits left to shift, 0 = idle */

    uint16_t t1_latch;
    uint16_t t1_start;      /* the counter at t1_load */
    int64_t t1_load;        /* tick the counter was loaded */
    bool t1_armed;          /* one-shot interrupt still to come */
    bool t1_pb7;            /* level of PB7 when timer 1 drives it */
    uint16_t t2_latch_low;
    int64_t t2_load;
    uint16_t t2_start;
    bool t2_armed;

    bool ca1, ca2_in, cb1, cb2_in;  /* input levels */
    bool ca2_out, cb2_out;          /* output levels */

    QEMUTimer *t1_timer;
    QEMUTimer *t2_timer;
    QEMUTimer *sr_timer;
};

void via6522_set_ports(VIA6522State *s, const VIA6522Ports *ports,
                       void *opaque);
void via6522_set_ca1(VIA6522State *s, int level);
void via6522_set_ca2(VIA6522State *s, int level);
void via6522_set_cb1(VIA6522State *s, int level);
void via6522_set_cb2(VIA6522State *s, int level);
/* The port pins changed: update the output-dependent lines */
void via6522_update_pb7(VIA6522State *s);

#endif
