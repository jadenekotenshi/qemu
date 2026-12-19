/*
 * A small NMOS 6502 interpreter for the microcontrollers on boards
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Not a QEMU CPU: a device that runs firmware on a 6502 (such as the 6504
 * of the Apple Lisa's floppy controller) owns one of these and calls
 * m6502_step() to run it, counting the cycles itself.
 */

#ifndef HW_MISC_M6502_H
#define HW_MISC_M6502_H

typedef struct M6502 {
    uint16_t pc;
    uint8_t a, x, y, s, p;
    bool irq;           /* level of the IRQ line */
    bool nmi;           /* an NMI edge to take */
    bool jammed;        /* ran into a KIL opcode */
    uint64_t cycles;    /* cycles run since reset */

    uint8_t (*read)(void *opaque, uint16_t addr);
    void (*write)(void *opaque, uint16_t addr, uint8_t val);
    void *opaque;
} M6502;

/* Status flags */
#define M6502_C 0x01
#define M6502_Z 0x02
#define M6502_I 0x04
#define M6502_D 0x08
#define M6502_B 0x10
#define M6502_U 0x20
#define M6502_V 0x40
#define M6502_N 0x80

void m6502_reset(M6502 *cpu);
/* Run one instruction (or take an interrupt); returns its cycles. */
int m6502_step(M6502 *cpu);

extern const VMStateDescription vmstate_m6502;

#endif
