/*
 * Intel UPI-41 / 8042 microcontroller core (MCS-48 instruction set)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * An interpreter for the 8042 slave microcontroller: 2 KB of ROM, 256
 * bytes of RAM, the data bus buffer the host reads and writes, ports 1
 * and 2, T0 and T1, and the 8-bit timer/counter. Written from Intel's
 * MCS-48 and UPI-41 manuals; the UPI flags on P24/P25 work as in MAME's
 * mcs48.cpp (BSD-3-Clause, Aaron Giles). The 8243 expander and the
 * DMA handshake are not wired.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/m68k/upi41.h"

#define C_FLAG  0x80
#define A_FLAG  0x40
#define F_FLAG  0x20
#define B_FLAG  0x10

#define STS_OBF 0x01
#define STS_IBF 0x02

#define P2_OBF  0x10
#define P2_NIBF 0x20

static inline uint8_t *reg(UPI41 *u, int n)
{
    return &u->ram[((u->psw & B_FLAG) ? 24 : 0) + n];
}

static inline uint8_t fetch(UPI41 *u)
{
    uint8_t v = u->rom[u->pc & 0x7ff];

    u->pc = (u->pc + 1) & 0x7ff;
    return v;
}

static void port_w(UPI41 *u, int port, uint8_t val)
{
    if (u->port_out) {
        u->port_out(u->opaque, port, val);
    }
}

static uint8_t port_r(UPI41 *u, int port)
{
    return u->port_in ? u->port_in(u->opaque, port) : 0xff;
}

static void push_pc(UPI41 *u)
{
    int sp = u->psw & 7;

    u->ram[8 + sp * 2] = u->pc & 0xff;
    u->ram[9 + sp * 2] = ((u->pc >> 8) & 0x0f) | (u->psw & 0xf0);
    u->psw = (u->psw & 0xf8) | ((sp + 1) & 7);
}

static void pull_pc(UPI41 *u, bool restore_psw)
{
    int sp = (u->psw - 1) & 7;
    uint8_t hi = u->ram[9 + sp * 2];

    u->psw = (u->psw & 0xf8) | sp;
    u->pc = (u->ram[8 + sp * 2] | ((hi & 0x0f) << 8)) & 0x7ff;
    if (restore_psw) {
        u->psw = (u->psw & 0x0f) | (hi & 0xf0);
    }
}

static void add(UPI41 *u, uint8_t v, bool with_carry)
{
    unsigned c = (with_carry && (u->psw & C_FLAG)) ? 1 : 0;
    unsigned r = u->a + v + c;
    unsigned h = (u->a & 0x0f) + (v & 0x0f) + c;

    u->psw &= ~(C_FLAG | A_FLAG);
    if (r > 0xff) {
        u->psw |= C_FLAG;
    }
    if (h > 0x0f) {
        u->psw |= A_FLAG;
    }
    u->a = r;
}

static void jcc(UPI41 *u, bool cond)
{
    uint8_t off = fetch(u);

    if (cond) {
        u->pc = ((u->pc - 1) & 0x700) | off;
    }
}

static void burn(UPI41 *u, int n)
{
    if (u->timer_run) {
        uint8_t old = u->timer;

        u->prescaler += n;
        u->timer += u->prescaler >> 5;
        u->prescaler &= 0x1f;
        if (u->timer < old) {
            u->timer_flag = true;
            if (u->tirq_en) {
                u->timer_overflow = true;
            }
        }
    } else if (u->counter_run && u->test_in) {
        bool t1 = u->test_in(u->opaque, 1);

        if (u->t1_last && !t1) {
            if (++u->timer == 0) {
                u->timer_flag = true;
                if (u->tirq_en) {
                    u->timer_overflow = true;
                }
            }
        }
        u->t1_last = t1;
    }
}

void upi41_reset(UPI41 *u)
{
    u->pc = 0;
    u->psw = 0x08;
    u->a = 0;
    u->timer = 0;
    u->prescaler = 0;
    u->sts = 0;
    u->f1 = false;
    u->timer_run = false;
    u->counter_run = false;
    u->timer_flag = false;
    u->timer_overflow = false;
    u->tirq_en = false;
    u->xirq_en = false;
    u->in_irq = false;
    u->flags_en = false;
    u->dma_en = false;
    u->p1 = 0xff;
    u->p2 = 0xff;
    port_w(u, 1, u->p1);
    port_w(u, 2, u->p2);
}

uint8_t upi41_host_read(UPI41 *u, int a0)
{
    if (a0) {
        return (u->sts & 0xf3) | (u->f1 ? 8 : 0) | ((u->psw & F_FLAG) ? 4 : 0);
    }
    if (u->sts & STS_OBF) {
        u->sts &= ~STS_OBF;
        if (u->flags_en) {
            port_w(u, 2, u->p2 &= ~P2_OBF);
        }
    }
    return u->dbbo;
}

void upi41_host_write(UPI41 *u, int a0, uint8_t val)
{
    u->dbbi = val;
    if (!(u->sts & STS_IBF)) {
        u->sts |= STS_IBF;
        if (u->flags_en) {
            port_w(u, 2, u->p2 &= ~P2_NIBF);
        }
    }
    u->f1 = a0;
}

static uint8_t p2_mask(UPI41 *u)
{
    uint8_t m = 0xff;

    if (u->flags_en) {
        m &= ~(P2_OBF | P2_NIBF);
    }
    return m;
}

static void p2_write(UPI41 *u, uint8_t val)
{
    uint8_t m = p2_mask(u);

    u->p2 = (u->p2 & ~m) | (val & m);
    port_w(u, 2, u->p2);
}

static int check_irqs(UPI41 *u)
{
    if (u->in_irq) {
        return 0;
    }
    if (u->xirq_en && (u->sts & STS_IBF)) {
        u->in_irq = true;
        push_pc(u);
        u->pc = 3;
        return 2;
    }
    if (u->tirq_en && u->timer_overflow) {
        u->in_irq = true;
        u->timer_overflow = false;
        push_pc(u);
        u->pc = 7;
        return 2;
    }
    return 0;
}

static int step(UPI41 *u)
{
    uint8_t op = fetch(u);
    uint8_t t;
    int n = 1;

    switch (op) {
    case 0x00: /* NOP */
        break;
    case 0x02: /* OUT DBB,A */
        u->dbbo = u->a;
        u->sts |= STS_OBF;
        if (u->flags_en && !(u->p2 & P2_OBF)) {
            port_w(u, 2, u->p2 |= P2_OBF);
        }
        break;
    case 0x03: /* ADD A,#data */
        add(u, fetch(u), false);
        n = 2;
        break;
    case 0x04: case 0x24: case 0x44: case 0x64:
    case 0x84: case 0xa4: case 0xc4: case 0xe4: /* JMP */
        t = fetch(u);
        u->pc = ((op & 0xe0) << 3) | t;
        n = 2;
        break;
    case 0x05: /* EN I */
        u->xirq_en = true;
        break;
    case 0x07: /* DEC A */
        u->a--;
        break;
    case 0x09: /* IN A,P1 */
        u->a = port_r(u, 1) & u->p1;
        n = 2;
        break;
    case 0x0a: /* IN A,P2 */
        u->a = port_r(u, 2) & u->p2;
        n = 2;
        break;
    case 0x0c: case 0x0d: case 0x0e: case 0x0f: /* MOVD A,Pp */
        u->a = 0x0f;
        n = 2;
        break;
    case 0x10: case 0x11: /* INC @Ri */
        u->ram[*reg(u, op & 1)]++;
        break;
    case 0x12: case 0x32: case 0x52: case 0x72:
    case 0x92: case 0xb2: case 0xd2: case 0xf2: /* JBb */
        jcc(u, u->a & (1 << (op >> 5)));
        n = 2;
        break;
    case 0x13: /* ADDC A,#data */
        add(u, fetch(u), true);
        n = 2;
        break;
    case 0x14: case 0x34: case 0x54: case 0x74:
    case 0x94: case 0xb4: case 0xd4: case 0xf4: /* CALL */
        t = fetch(u);
        push_pc(u);
        u->pc = ((op & 0xe0) << 3) | t;
        n = 2;
        break;
    case 0x15: /* DIS I */
        u->xirq_en = false;
        break;
    case 0x16: /* JTF */
        jcc(u, u->timer_flag);
        u->timer_flag = false;
        n = 2;
        break;
    case 0x17: /* INC A */
        u->a++;
        break;
    case 0x18 ... 0x1f: /* INC Rr */
        (*reg(u, op & 7))++;
        break;
    case 0x20: case 0x21: /* XCH A,@Ri */
        t = u->ram[*reg(u, op & 1)];
        u->ram[*reg(u, op & 1)] = u->a;
        u->a = t;
        break;
    case 0x22: /* IN A,DBB */
        u->sts &= ~STS_IBF;
        if (u->flags_en && !(u->p2 & P2_NIBF)) {
            port_w(u, 2, u->p2 |= P2_NIBF);
        }
        u->a = u->dbbi;
        break;
    case 0x23: /* MOV A,#data */
        u->a = fetch(u);
        n = 2;
        break;
    case 0x25: /* EN TCNTI */
        u->tirq_en = true;
        break;
    case 0x26: /* JNT0 */
        jcc(u, !(u->test_in && u->test_in(u->opaque, 0)));
        n = 2;
        break;
    case 0x27: /* CLR A */
        u->a = 0;
        break;
    case 0x28 ... 0x2f: /* XCH A,Rr */
        t = *reg(u, op & 7);
        *reg(u, op & 7) = u->a;
        u->a = t;
        break;
    case 0x30: case 0x31: { /* XCHD A,@Ri */
        uint8_t *p = &u->ram[*reg(u, op & 1)];

        t = *p;
        *p = (t & 0xf0) | (u->a & 0x0f);
        u->a = (u->a & 0xf0) | (t & 0x0f);
        break;
    }
    case 0x35: /* DIS TCNTI */
        u->tirq_en = false;
        u->timer_overflow = false;
        break;
    case 0x36: /* JT0 */
        jcc(u, u->test_in && u->test_in(u->opaque, 0));
        n = 2;
        break;
    case 0x37: /* CPL A */
        u->a = ~u->a;
        break;
    case 0x39: /* OUTL P1,A */
        u->p1 = u->a;
        port_w(u, 1, u->p1);
        n = 2;
        break;
    case 0x3a: /* OUTL P2,A */
        p2_write(u, u->a);
        n = 2;
        break;
    case 0x3c: case 0x3d: case 0x3e: case 0x3f: /* MOVD Pp,A */
    case 0x8c: case 0x8d: case 0x8e: case 0x8f: /* ORLD Pp,A */
    case 0x9c: case 0x9d: case 0x9e: case 0x9f: /* ANLD Pp,A */
        n = 2;
        break;
    case 0x40: case 0x41: /* ORL A,@Ri */
        u->a |= u->ram[*reg(u, op & 1)];
        break;
    case 0x42: /* MOV A,T */
        u->a = u->timer;
        break;
    case 0x43: /* ORL A,#data */
        u->a |= fetch(u);
        n = 2;
        break;
    case 0x45: /* STRT CNT */
        u->counter_run = true;
        u->timer_run = false;
        if (u->test_in) {
            u->t1_last = u->test_in(u->opaque, 1);
        }
        break;
    case 0x46: /* JNT1 */
        jcc(u, !(u->test_in && u->test_in(u->opaque, 1)));
        n = 2;
        break;
    case 0x47: /* SWAP A */
        u->a = (u->a << 4) | (u->a >> 4);
        break;
    case 0x48 ... 0x4f: /* ORL A,Rr */
        u->a |= *reg(u, op & 7);
        break;
    case 0x50: case 0x51: /* ANL A,@Ri */
        u->a &= u->ram[*reg(u, op & 1)];
        break;
    case 0x53: /* ANL A,#data */
        u->a &= fetch(u);
        n = 2;
        break;
    case 0x55: /* STRT T */
        u->timer_run = true;
        u->counter_run = false;
        u->prescaler = 0;
        break;
    case 0x56: /* JT1 */
        jcc(u, u->test_in && u->test_in(u->opaque, 1));
        n = 2;
        break;
    case 0x57: /* DA A */
        if ((u->a & 0x0f) > 0x09 || (u->psw & A_FLAG)) {
            if (u->a > 0xf9) {
                u->psw |= C_FLAG;
            }
            u->a += 0x06;
        }
        if ((u->a & 0xf0) > 0x90 || (u->psw & C_FLAG)) {
            u->a += 0x60;
            u->psw |= C_FLAG;
        }
        break;
    case 0x58 ... 0x5f: /* ANL A,Rr */
        u->a &= *reg(u, op & 7);
        break;
    case 0x60: case 0x61: /* ADD A,@Ri */
        add(u, u->ram[*reg(u, op & 1)], false);
        break;
    case 0x62: /* MOV T,A */
        u->timer = u->a;
        break;
    case 0x65: /* STOP TCNT */
        u->timer_run = false;
        u->counter_run = false;
        break;
    case 0x67: /* RRC A */
        t = u->a & 1;
        u->a = (u->a >> 1) | ((u->psw & C_FLAG) ? 0x80 : 0);
        u->psw = t ? (u->psw | C_FLAG) : (u->psw & ~C_FLAG);
        break;
    case 0x68 ... 0x6f: /* ADD A,Rr */
        add(u, *reg(u, op & 7), false);
        break;
    case 0x70: case 0x71: /* ADDC A,@Ri */
        add(u, u->ram[*reg(u, op & 1)], true);
        break;
    case 0x76: /* JF1 */
        jcc(u, u->f1);
        n = 2;
        break;
    case 0x77: /* RR A */
        u->a = (u->a >> 1) | (u->a << 7);
        break;
    case 0x78 ... 0x7f: /* ADDC A,Rr */
        add(u, *reg(u, op & 7), true);
        break;
    case 0x83: /* RET */
        pull_pc(u, false);
        n = 2;
        break;
    case 0x85: /* CLR F0 */
        u->psw &= ~F_FLAG;
        break;
    case 0x86: /* JOBF */
        jcc(u, u->sts & STS_OBF);
        n = 2;
        break;
    case 0x89: /* ORL P1,#data */
        u->p1 |= fetch(u);
        port_w(u, 1, u->p1);
        n = 2;
        break;
    case 0x8a: /* ORL P2,#data */
        p2_write(u, u->p2 | fetch(u));
        n = 2;
        break;
    case 0x90: /* MOV STS,A */
        u->sts = (u->sts & 0x0f) | (u->a & 0xf0);
        break;
    case 0x93: /* RETR */
        pull_pc(u, true);
        u->in_irq = false;
        n = 2;
        break;
    case 0x95: /* CPL F0 */
        u->psw ^= F_FLAG;
        break;
    case 0x96: /* JNZ */
        jcc(u, u->a != 0);
        n = 2;
        break;
    case 0x97: /* CLR C */
        u->psw &= ~C_FLAG;
        break;
    case 0x99: /* ANL P1,#data */
        u->p1 &= fetch(u);
        port_w(u, 1, u->p1);
        n = 2;
        break;
    case 0x9a: /* ANL P2,#data */
        p2_write(u, u->p2 & fetch(u));
        n = 2;
        break;
    case 0xa0: case 0xa1: /* MOV @Ri,A */
        u->ram[*reg(u, op & 1)] = u->a;
        break;
    case 0xa3: /* MOVP A,@A */
        u->a = u->rom[(u->pc & 0x700) | u->a];
        n = 2;
        break;
    case 0xa5: /* CLR F1 */
        u->f1 = false;
        break;
    case 0xa7: /* CPL C */
        u->psw ^= C_FLAG;
        break;
    case 0xa8 ... 0xaf: /* MOV Rr,A */
        *reg(u, op & 7) = u->a;
        break;
    case 0xb0: case 0xb1: /* MOV @Ri,#data */
        t = fetch(u);
        u->ram[*reg(u, op & 1)] = t;
        n = 2;
        break;
    case 0xb3: /* JMPP @A */
        u->pc = (u->pc & 0x700) | u->rom[(u->pc & 0x700) | u->a];
        n = 2;
        break;
    case 0xb5: /* CPL F1 */
        u->f1 = !u->f1;
        break;
    case 0xb6: /* JF0 */
        jcc(u, u->psw & F_FLAG);
        n = 2;
        break;
    case 0xb8 ... 0xbf: /* MOV Rr,#data */
        *reg(u, op & 7) = fetch(u);
        n = 2;
        break;
    case 0xc5: /* SEL RB0 */
        u->psw &= ~B_FLAG;
        break;
    case 0xc6: /* JZ */
        jcc(u, u->a == 0);
        n = 2;
        break;
    case 0xc7: /* MOV A,PSW */
        u->a = u->psw | 0x08;
        break;
    case 0xc8 ... 0xcf: /* DEC Rr */
        (*reg(u, op & 7))--;
        break;
    case 0xd0: case 0xd1: /* XRL A,@Ri */
        u->a ^= u->ram[*reg(u, op & 1)];
        break;
    case 0xd3: /* XRL A,#data */
        u->a ^= fetch(u);
        n = 2;
        break;
    case 0xd5: /* SEL RB1 */
        u->psw |= B_FLAG;
        break;
    case 0xd6: /* JNIBF */
        jcc(u, !(u->sts & STS_IBF));
        n = 2;
        break;
    case 0xd7: /* MOV PSW,A */
        u->psw = u->a | 0x08;
        break;
    case 0xd8 ... 0xdf: /* XRL A,Rr */
        u->a ^= *reg(u, op & 7);
        break;
    case 0xe3: /* MOVP3 A,@A */
        u->a = u->rom[0x300 | u->a];
        n = 2;
        break;
    case 0xe5: /* EN DMA */
        u->dma_en = true;
        break;
    case 0xe6: /* JNC */
        jcc(u, !(u->psw & C_FLAG));
        n = 2;
        break;
    case 0xe7: /* RL A */
        u->a = (u->a << 1) | (u->a >> 7);
        break;
    case 0xe8 ... 0xef: { /* DJNZ Rr */
        uint8_t *r = reg(u, op & 7);

        jcc(u, --(*r) != 0);
        n = 2;
        break;
    }
    case 0xf0: case 0xf1: /* MOV A,@Ri */
        u->a = u->ram[*reg(u, op & 1)];
        break;
    case 0xf5: /* EN FLAGS: P24 is OBF from now on, P25 is IBF inverted */
        u->flags_en = true;
        u->p2 &= ~(P2_OBF | P2_NIBF);
        if (u->sts & STS_OBF) {
            u->p2 |= P2_OBF;
        }
        if (!(u->sts & STS_IBF)) {
            u->p2 |= P2_NIBF;
        }
        port_w(u, 2, u->p2);
        break;
    case 0xf6: /* JC */
        jcc(u, u->psw & C_FLAG);
        n = 2;
        break;
    case 0xf7: /* RLC A */
        t = u->a & 0x80;
        u->a = (u->a << 1) | ((u->psw & C_FLAG) ? 1 : 0);
        u->psw = t ? (u->psw | C_FLAG) : (u->psw & ~C_FLAG);
        break;
    case 0xf8 ... 0xff: /* MOV A,Rr */
        u->a = *reg(u, op & 7);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "upi41: illegal opcode %02x at %03x\n",
                      op, (u->pc - 1) & 0x7ff);
        break;
    }
    return n;
}

int upi41_run(UPI41 *u, int cycles)
{
    int done = 0;

    while (done < cycles) {
        int n = check_irqs(u);

        if (n) {
            burn(u, n);
            done += n;
        }
        n = step(u);
        burn(u, n);
        done += n;
    }
    return done;
}

const VMStateDescription vmstate_upi41 = {
    .name = "upi41",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(ram, UPI41, UPI41_RAM_SIZE),
        VMSTATE_UINT16(pc, UPI41),
        VMSTATE_UINT8(a, UPI41),
        VMSTATE_UINT8(psw, UPI41),
        VMSTATE_UINT8(timer, UPI41),
        VMSTATE_UINT8(prescaler, UPI41),
        VMSTATE_UINT8(dbbi, UPI41),
        VMSTATE_UINT8(dbbo, UPI41),
        VMSTATE_UINT8(sts, UPI41),
        VMSTATE_UINT8(p1, UPI41),
        VMSTATE_UINT8(p2, UPI41),
        VMSTATE_BOOL(f1, UPI41),
        VMSTATE_BOOL(timer_run, UPI41),
        VMSTATE_BOOL(counter_run, UPI41),
        VMSTATE_BOOL(timer_flag, UPI41),
        VMSTATE_BOOL(timer_overflow, UPI41),
        VMSTATE_BOOL(tirq_en, UPI41),
        VMSTATE_BOOL(xirq_en, UPI41),
        VMSTATE_BOOL(in_irq, UPI41),
        VMSTATE_BOOL(flags_en, UPI41),
        VMSTATE_BOOL(dma_en, UPI41),
        VMSTATE_BOOL(t1_last, UPI41),
        VMSTATE_END_OF_LIST()
    }
};
