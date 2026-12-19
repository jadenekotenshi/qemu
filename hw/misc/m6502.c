/*
 * A small NMOS 6502 interpreter for the microcontrollers on boards
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The documented instructions with their cycle counts, including the
 * extra cycle when an indexed read or a branch crosses a page, and the
 * NMOS decimal mode.  Undocumented opcodes run as NOPs of the right
 * length, except the KIL opcodes, which stop the processor.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "migration/vmstate.h"
#include "hw/misc/m6502.h"

static inline uint8_t rd(M6502 *c, uint16_t a)
{
    return c->read(c->opaque, a);
}

static inline void wr(M6502 *c, uint16_t a, uint8_t v)
{
    c->write(c->opaque, a, v);
}

static inline uint8_t fetch(M6502 *c)
{
    return rd(c, c->pc++);
}

static inline uint16_t fetch16(M6502 *c)
{
    uint16_t lo = fetch(c);

    return lo | (fetch(c) << 8);
}

static inline void push(M6502 *c, uint8_t v)
{
    wr(c, 0x100 | c->s--, v);
}

static inline uint8_t pull(M6502 *c)
{
    return rd(c, 0x100 | ++c->s);
}

static inline void setnz(M6502 *c, uint8_t v)
{
    c->p = (c->p & ~(M6502_N | M6502_Z)) | (v & M6502_N) | (v ? 0 : M6502_Z);
}

static void interrupt(M6502 *c, uint16_t vector, bool brk)
{
    push(c, c->pc >> 8);
    push(c, c->pc & 0xff);
    push(c, (c->p | M6502_U | (brk ? M6502_B : 0)) &
            (brk ? 0xff : ~M6502_B));
    c->p |= M6502_I;
    c->pc = rd(c, vector) | (rd(c, vector + 1) << 8);
}

void m6502_reset(M6502 *c)
{
    c->a = c->x = c->y = 0;
    c->s = 0xfd;
    c->p = M6502_I | M6502_U;
    c->nmi = false;
    c->jammed = false;
    c->cycles = 0;
    c->pc = rd(c, 0xfffc) | (rd(c, 0xfffd) << 8);
}

static void adc(M6502 *c, uint8_t v)
{
    unsigned carry = c->p & M6502_C;

    if (c->p & M6502_D) {
        unsigned lo = (c->a & 0x0f) + (v & 0x0f) + carry;
        unsigned hi = (c->a & 0xf0) + (v & 0xf0);
        uint8_t bin = c->a + v + carry;

        c->p &= ~(M6502_N | M6502_V | M6502_Z | M6502_C);
        if (!bin) {
            c->p |= M6502_Z;
        }
        if (lo > 9) {
            hi += 0x10;
            lo += 6;
        }
        if (hi & 0x80) {
            c->p |= M6502_N;
        }
        if (~(c->a ^ v) & (c->a ^ hi) & 0x80) {
            c->p |= M6502_V;
        }
        if (hi > 0x90) {
            hi += 0x60;
        }
        if (hi > 0xff) {
            c->p |= M6502_C;
        }
        c->a = (lo & 0x0f) | (hi & 0xf0);
    } else {
        unsigned sum = c->a + v + carry;

        c->p &= ~(M6502_V | M6502_C);
        if (~(c->a ^ v) & (c->a ^ sum) & 0x80) {
            c->p |= M6502_V;
        }
        if (sum > 0xff) {
            c->p |= M6502_C;
        }
        c->a = sum;
        setnz(c, c->a);
    }
}

static void sbc(M6502 *c, uint8_t v)
{
    unsigned borrow = !(c->p & M6502_C);
    unsigned diff = c->a - v - borrow;

    c->p &= ~(M6502_V | M6502_C);
    if ((c->a ^ v) & (c->a ^ diff) & 0x80) {
        c->p |= M6502_V;
    }
    if (diff < 0x100) {
        c->p |= M6502_C;
    }
    setnz(c, diff);
    if (c->p & M6502_D) {
        int lo = (c->a & 0x0f) - (v & 0x0f) - borrow;
        int hi = (c->a & 0xf0) - (v & 0xf0);

        if (lo & 0x10) {
            lo -= 6;
            hi -= 0x10;
        }
        if (hi & 0x100) {
            hi -= 0x60;
        }
        c->a = (lo & 0x0f) | (hi & 0xf0);
    } else {
        c->a = diff;
    }
}

static void compare(M6502 *c, uint8_t r, uint8_t v)
{
    unsigned diff = r - v;

    c->p = (c->p & ~M6502_C) | (r >= v ? M6502_C : 0);
    setnz(c, diff);
}

/* The read-modify-write operations */
static uint8_t rmw(M6502 *c, int op, uint8_t v)
{
    uint8_t carry;

    switch (op) {
    case 0: /* ASL */
        c->p = (c->p & ~M6502_C) | (v >> 7);
        v <<= 1;
        break;
    case 1: /* ROL */
        carry = c->p & M6502_C;
        c->p = (c->p & ~M6502_C) | (v >> 7);
        v = (v << 1) | carry;
        break;
    case 2: /* LSR */
        c->p = (c->p & ~M6502_C) | (v & 1);
        v >>= 1;
        break;
    case 3: /* ROR */
        carry = c->p & M6502_C;
        c->p = (c->p & ~M6502_C) | (v & 1);
        v = (v >> 1) | (carry << 7);
        break;
    case 6: /* DEC */
        v--;
        break;
    case 7: /* INC */
        v++;
        break;
    }
    setnz(c, v);
    return v;
}

/* The ALU operations of the cc=01 group */
static void alu(M6502 *c, int op, uint8_t v)
{
    switch (op) {
    case 0: /* ORA */
        c->a |= v;
        setnz(c, c->a);
        break;
    case 1: /* AND */
        c->a &= v;
        setnz(c, c->a);
        break;
    case 2: /* EOR */
        c->a ^= v;
        setnz(c, c->a);
        break;
    case 3: /* ADC */
        adc(c, v);
        break;
    case 5: /* LDA */
        c->a = v;
        setnz(c, c->a);
        break;
    case 6: /* CMP */
        compare(c, c->a, v);
        break;
    case 7: /* SBC */
        sbc(c, v);
        break;
    }
}

static int branch(M6502 *c, bool taken)
{
    int8_t off = fetch(c);
    uint16_t dest;

    if (!taken) {
        return 2;
    }
    dest = c->pc + off;
    if ((dest ^ c->pc) & 0xff00) {
        c->pc = dest;
        return 4;
    }
    c->pc = dest;
    return 3;
}

/*
 * Effective address for the cc=01 group's mode, adding to *cycles the
 * cycle of an indexed read that crosses a page.
 */
static uint16_t ea01(M6502 *c, int mode, int *cycles, bool store)
{
    uint16_t base, addr;
    uint8_t zp;

    switch (mode) {
    case 0: /* (zp,X) */
        zp = fetch(c) + c->x;
        *cycles = 6;
        return rd(c, zp) | (rd(c, (uint8_t)(zp + 1)) << 8);
    case 1: /* zp */
        *cycles = 3;
        return fetch(c);
    case 3: /* abs */
        *cycles = 4;
        return fetch16(c);
    case 4: /* (zp),Y */
        zp = fetch(c);
        base = rd(c, zp) | (rd(c, (uint8_t)(zp + 1)) << 8);
        addr = base + c->y;
        *cycles = store ? 6 : 5 + (((base ^ addr) & 0xff00) ? 1 : 0);
        return addr;
    case 5: /* zp,X */
        *cycles = 4;
        return (uint8_t)(fetch(c) + c->x);
    case 6: /* abs,Y */
        base = fetch16(c);
        addr = base + c->y;
        *cycles = store ? 5 : 4 + (((base ^ addr) & 0xff00) ? 1 : 0);
        return addr;
    case 7: /* abs,X */
        base = fetch16(c);
        addr = base + c->x;
        *cycles = store ? 5 : 4 + (((base ^ addr) & 0xff00) ? 1 : 0);
        return addr;
    }
    g_assert_not_reached();
}

/* Length of the undocumented opcodes, run as NOPs */
static int illegal(M6502 *c, uint8_t op)
{
    int cc = op & 3, mode = (op >> 2) & 7;

    if (((op & 0x1f) == 0x02 && op < 0x80) || (op & 0x1f) == 0x12) {
        /* KIL */
        c->jammed = true;
        qemu_log_mask(LOG_GUEST_ERROR, "m6502: KIL %02x at %04x\n", op,
                      (uint16_t)(c->pc - 1));
        return 2;
    }
    qemu_log_mask(LOG_UNIMP, "m6502: undocumented opcode %02x at %04x\n",
                  op, (uint16_t)(c->pc - 1));
    switch (mode) {
    case 0:
    case 2:
        if (cc != 0 || mode == 0) {
            c->pc++;
        }
        return 2;
    case 1:
    case 5:
        c->pc++;
        return 3;
    case 4:
        c->pc++;
        return 5;
    case 3:
    case 7:
        c->pc += 2;
        return 4;
    case 6:
        if (cc != 2) {
            c->pc += 2;
        }
        return 4;
    }
    return 2;
}

int m6502_step(M6502 *c)
{
    uint8_t op, v;
    uint16_t addr;
    int cycles, aaa, mode;

    if (c->jammed) {
        /* stopped until a reset: time still passes */
        c->cycles += 2;
        return 2;
    }
    if (c->nmi) {
        c->nmi = false;
        interrupt(c, 0xfffa, false);
        c->cycles += 7;
        return 7;
    }
    if (c->irq && !(c->p & M6502_I)) {
        interrupt(c, 0xfffe, false);
        c->cycles += 7;
        return 7;
    }

    op = fetch(c);
    aaa = op >> 5;
    mode = (op >> 2) & 7;

    switch (op) {
    /* single byte and control instructions */
    case 0x00: /* BRK */
        c->pc++;
        interrupt(c, 0xfffe, true);
        cycles = 7;
        break;
    case 0x20: /* JSR */
        addr = fetch16(c);
        c->pc--;
        push(c, c->pc >> 8);
        push(c, c->pc & 0xff);
        c->pc = addr;
        cycles = 6;
        break;
    case 0x40: /* RTI */
        c->p = (pull(c) & ~M6502_B) | M6502_U;
        c->pc = pull(c);
        c->pc |= pull(c) << 8;
        cycles = 6;
        break;
    case 0x60: /* RTS */
        c->pc = pull(c);
        c->pc |= pull(c) << 8;
        c->pc++;
        cycles = 6;
        break;
    case 0x08: /* PHP */
        push(c, c->p | M6502_B | M6502_U);
        cycles = 3;
        break;
    case 0x28: /* PLP */
        c->p = (pull(c) & ~M6502_B) | M6502_U;
        cycles = 4;
        break;
    case 0x48: /* PHA */
        push(c, c->a);
        cycles = 3;
        break;
    case 0x68: /* PLA */
        c->a = pull(c);
        setnz(c, c->a);
        cycles = 4;
        break;
    case 0x88: /* DEY */
        setnz(c, --c->y);
        cycles = 2;
        break;
    case 0xa8: /* TAY */
        c->y = c->a;
        setnz(c, c->y);
        cycles = 2;
        break;
    case 0xc8: /* INY */
        setnz(c, ++c->y);
        cycles = 2;
        break;
    case 0xe8: /* INX */
        setnz(c, ++c->x);
        cycles = 2;
        break;
    case 0x18: /* CLC */
        c->p &= ~M6502_C;
        cycles = 2;
        break;
    case 0x38: /* SEC */
        c->p |= M6502_C;
        cycles = 2;
        break;
    case 0x58: /* CLI */
        c->p &= ~M6502_I;
        cycles = 2;
        break;
    case 0x78: /* SEI */
        c->p |= M6502_I;
        cycles = 2;
        break;
    case 0x98: /* TYA */
        c->a = c->y;
        setnz(c, c->a);
        cycles = 2;
        break;
    case 0xb8: /* CLV */
        c->p &= ~M6502_V;
        cycles = 2;
        break;
    case 0xd8: /* CLD */
        c->p &= ~M6502_D;
        cycles = 2;
        break;
    case 0xf8: /* SED */
        c->p |= M6502_D;
        cycles = 2;
        break;
    case 0x8a: /* TXA */
        c->a = c->x;
        setnz(c, c->a);
        cycles = 2;
        break;
    case 0x9a: /* TXS */
        c->s = c->x;
        cycles = 2;
        break;
    case 0xaa: /* TAX */
        c->x = c->a;
        setnz(c, c->x);
        cycles = 2;
        break;
    case 0xba: /* TSX */
        c->x = c->s;
        setnz(c, c->x);
        cycles = 2;
        break;
    case 0xca: /* DEX */
        setnz(c, --c->x);
        cycles = 2;
        break;
    case 0xea: /* NOP */
        cycles = 2;
        break;
    case 0x4c: /* JMP abs */
        c->pc = fetch16(c);
        cycles = 3;
        break;
    case 0x6c: /* JMP (abs), with the page wrap bug */
        addr = fetch16(c);
        c->pc = rd(c, addr) |
                (rd(c, (addr & 0xff00) | ((addr + 1) & 0xff)) << 8);
        cycles = 5;
        break;
    case 0x24: /* BIT zp */
    case 0x2c: /* BIT abs */
        addr = op == 0x24 ? fetch(c) : fetch16(c);
        v = rd(c, addr);
        c->p = (c->p & ~(M6502_N | M6502_V | M6502_Z)) |
               (v & (M6502_N | M6502_V)) | ((c->a & v) ? 0 : M6502_Z);
        cycles = op == 0x24 ? 3 : 4;
        break;
    case 0x10: /* BPL */
        cycles = branch(c, !(c->p & M6502_N));
        break;
    case 0x30: /* BMI */
        cycles = branch(c, c->p & M6502_N);
        break;
    case 0x50: /* BVC */
        cycles = branch(c, !(c->p & M6502_V));
        break;
    case 0x70: /* BVS */
        cycles = branch(c, c->p & M6502_V);
        break;
    case 0x90: /* BCC */
        cycles = branch(c, !(c->p & M6502_C));
        break;
    case 0xb0: /* BCS */
        cycles = branch(c, c->p & M6502_C);
        break;
    case 0xd0: /* BNE */
        cycles = branch(c, !(c->p & M6502_Z));
        break;
    case 0xf0: /* BEQ */
        cycles = branch(c, c->p & M6502_Z);
        break;

    /* LDY, LDX, CPY, CPX immediate; STY, LDY, CPY, CPX memory */
    case 0xa0: /* LDY # */
        c->y = fetch(c);
        setnz(c, c->y);
        cycles = 2;
        break;
    case 0xa2: /* LDX # */
        c->x = fetch(c);
        setnz(c, c->x);
        cycles = 2;
        break;
    case 0xc0: /* CPY # */
        compare(c, c->y, fetch(c));
        cycles = 2;
        break;
    case 0xe0: /* CPX # */
        compare(c, c->x, fetch(c));
        cycles = 2;
        break;
    case 0x84: case 0x8c: case 0x94: /* STY */
        addr = mode == 1 ? fetch(c) : mode == 3 ? fetch16(c) :
               (uint8_t)(fetch(c) + c->x);
        wr(c, addr, c->y);
        cycles = mode == 1 ? 3 : 4;
        break;
    case 0x86: case 0x8e: case 0x96: /* STX */
        addr = mode == 1 ? fetch(c) : mode == 3 ? fetch16(c) :
               (uint8_t)(fetch(c) + c->y);
        wr(c, addr, c->x);
        cycles = mode == 1 ? 3 : 4;
        break;
    case 0xa4: case 0xac: case 0xb4: case 0xbc: /* LDY */
    case 0xc4: case 0xcc: /* CPY */
    case 0xe4: case 0xec: /* CPX */
        switch (mode) {
        case 1:
            addr = fetch(c);
            cycles = 3;
            break;
        case 3:
            addr = fetch16(c);
            cycles = 4;
            break;
        case 5:
            addr = (uint8_t)(fetch(c) + c->x);
            cycles = 4;
            break;
        default: { /* abs,X */
            uint16_t base = fetch16(c);

            addr = base + c->x;
            cycles = 4 + (((base ^ addr) & 0xff00) ? 1 : 0);
            break;
        }
        }
        v = rd(c, addr);
        if (aaa == 5) {
            c->y = v;
            setnz(c, v);
        } else if (aaa == 6) {
            compare(c, c->y, v);
        } else {
            compare(c, c->x, v);
        }
        break;
    case 0xa6: case 0xae: case 0xb6: case 0xbe: /* LDX */
        switch (mode) {
        case 1:
            addr = fetch(c);
            cycles = 3;
            break;
        case 3:
            addr = fetch16(c);
            cycles = 4;
            break;
        case 5:
            addr = (uint8_t)(fetch(c) + c->y);
            cycles = 4;
            break;
        default: { /* abs,Y */
            uint16_t base = fetch16(c);

            addr = base + c->y;
            cycles = 4 + (((base ^ addr) & 0xff00) ? 1 : 0);
            break;
        }
        }
        c->x = rd(c, addr);
        setnz(c, c->x);
        break;

    /* the shifts and INC/DEC */
    case 0x0a: case 0x2a: case 0x4a: case 0x6a: /* on A */
        c->a = rmw(c, aaa, c->a);
        cycles = 2;
        break;
    case 0x06: case 0x0e: case 0x16: case 0x1e:
    case 0x26: case 0x2e: case 0x36: case 0x3e:
    case 0x46: case 0x4e: case 0x56: case 0x5e:
    case 0x66: case 0x6e: case 0x76: case 0x7e:
    case 0xc6: case 0xce: case 0xd6: case 0xde:
    case 0xe6: case 0xee: case 0xf6: case 0xfe:
        switch (mode) {
        case 1:
            addr = fetch(c);
            cycles = 5;
            break;
        case 3:
            addr = fetch16(c);
            cycles = 6;
            break;
        case 5:
            addr = (uint8_t)(fetch(c) + c->x);
            cycles = 6;
            break;
        default:
            addr = fetch16(c) + c->x;
            cycles = 7;
            break;
        }
        v = rd(c, addr);
        wr(c, addr, v);         /* the dummy write of the NMOS part */
        wr(c, addr, rmw(c, aaa, v));
        break;

    default:
        if ((op & 3) == 1 && op != 0x89) {
            if (aaa == 4) {
                /* STA */
                addr = ea01(c, mode, &cycles, true);
                wr(c, addr, c->a);
            } else if (mode == 2) {
                alu(c, aaa, fetch(c));
                cycles = 2;
            } else {
                addr = ea01(c, mode, &cycles, false);
                alu(c, aaa, rd(c, addr));
            }
            break;
        }
        cycles = illegal(c, op);
        break;
    }

    c->cycles += cycles;
    return cycles;
}

const VMStateDescription vmstate_m6502 = {
    .name = "m6502",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(pc, M6502),
        VMSTATE_UINT8(a, M6502),
        VMSTATE_UINT8(x, M6502),
        VMSTATE_UINT8(y, M6502),
        VMSTATE_UINT8(s, M6502),
        VMSTATE_UINT8(p, M6502),
        VMSTATE_BOOL(irq, M6502),
        VMSTATE_BOOL(nmi, M6502),
        VMSTATE_BOOL(jammed, M6502),
        VMSTATE_UINT64(cycles, M6502),
        VMSTATE_END_OF_LIST()
    }
};
