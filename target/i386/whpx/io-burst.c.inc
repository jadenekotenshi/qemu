/*
 * An interpreter for loops around I/O
 *
 * Copyright (c) 2026 Jade Nekotenshi
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Leaving and entering the guest takes far longer than emulating a port or
 * a register does. Old systems copy sectors and draw one word at a time, so
 * after an exit this carries on with the guest's next instructions, as long
 * as they keep using devices.
 *
 * It knows the common integer instructions with 8, 16 and 32 bit operands,
 * outside long and virtual 8086 mode. burst_step() either does one whole
 * instruction or returns false with nothing changed: for one it doesn't know
 * and for each one that would or might fault, set an accessed or dirty bit, or
 * cross a page. The processor then does it.
 *
 * The includer has burst_translate(), burst_load(), burst_store(),
 * burst_port_ok(), burst_in() and burst_out(). In the unit tests,
 * test-whpx-io-burst.c compares burst_step() with the host's processor.
 */

#define BF_C 0x001u
#define BF_P 0x004u
#define BF_A 0x010u
#define BF_Z 0x040u
#define BF_S 0x080u
#define BF_O 0x800u
#define BF_ARITH (BF_C | BF_P | BF_A | BF_Z | BF_S | BF_O)

typedef struct BurstSeg {
    uint32_t base, limit;
    bool readable, writable, big;
} BurstSeg;

typedef struct Burst {
    uint32_t r[8];                      /* in the order of the encoding */
    uint32_t eip, flags;
    BurstSeg seg[6];                    /* ES CS SS DS FS GS */
    bool io_allowed;
    void *opaque;

    uint32_t code_page;                 /* linear; code[] has a copy of it */
    bool code_valid;
    uint64_t code_gpa;
    uint8_t code[4096];

    /* the instruction being done */
    const uint8_t *p, *end;
    bool short_code;                    /* ran into the end of the page */
    int opsize, adsize, override;
    uint8_t modrm;
    int ea_seg;
    uint32_t ea;
} Burst;

static bool burst_translate(Burst *b, uint32_t linear, bool write,
                            uint64_t *gpa);
static bool burst_fetch_page(Burst *b, uint32_t linear);
static uint32_t burst_load(Burst *b, uint64_t gpa, int size);
static void burst_store(Burst *b, uint64_t gpa, uint32_t val, int size);
static bool burst_port_ok(Burst *b, uint16_t port, int size);
static uint32_t burst_in(Burst *b, uint16_t port, int size);
static void burst_out(Burst *b, uint16_t port, uint32_t val, int size);

static inline uint32_t burst_mask(int size)
{
    return size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
}

static inline uint32_t burst_msb(int size)
{
    return 1u << (size * 8 - 1);
}

static inline uint32_t burst_sext(uint32_t v, int size)
{
    return size == 1 ? (uint32_t)(int8_t)v
         : size == 2 ? (uint32_t)(int16_t)v : v;
}

static inline uint32_t burst_reg(Burst *b, int n, int size)
{
    if (size == 1) {
        return (n < 4 ? b->r[n] : b->r[n - 4] >> 8) & 0xff;
    }
    return b->r[n] & burst_mask(size);
}

static inline void burst_set_reg(Burst *b, int n, uint32_t v, int size)
{
    switch (size) {
    case 1:
        if (n < 4) {
            b->r[n] = (b->r[n] & ~0xffu) | (v & 0xff);
        } else {
            b->r[n - 4] = (b->r[n - 4] & ~0xff00u) | ((v & 0xff) << 8);
        }
        break;
    case 2:
        b->r[n] = (b->r[n] & ~0xffffu) | (v & 0xffff);
        break;
    default:
        b->r[n] = v;
        break;
    }
}

static inline uint32_t burst_fetch(Burst *b, int size)
{
    uint32_t v = 0;

    if (b->end - b->p < size) {
        b->short_code = true;
        return 0;
    }
    for (int i = 0; i < size; i++) {
        v |= (uint32_t)b->p[i] << (i * 8);
    }
    b->p += size;
    return v;
}

static inline uint32_t burst_szp(uint32_t r, int size)
{
    return ((r & burst_mask(size)) ? 0 : BF_Z) |
           ((r & burst_msb(size)) ? BF_S : 0) |
           (__builtin_parity(r & 0xff) ? 0 : BF_P);
}

/* ADD OR ADC SBB AND SUB XOR CMP, as numbered in the opcodes */
static uint32_t burst_alu(Burst *b, int op, uint32_t a, uint32_t c, int size)
{
    uint32_t mask = burst_mask(size), msb = burst_msb(size), r, f = 0;
    uint32_t carry = (op == 2 || op == 3) && (b->flags & BF_C);

    a &= mask;
    c &= mask;
    switch (op) {
    case 0:
    case 2:
        r = (a + c + carry) & mask;
        f = ((uint64_t)a + c + carry > mask ? BF_C : 0) |
            ((a ^ r) & (c ^ r) & msb ? BF_O : 0) | ((a ^ c ^ r) & BF_A);
        break;
    case 1:
        r = a | c;
        break;
    case 4:
        r = a & c;
        break;
    case 6:
        r = a ^ c;
        break;
    default:
        r = (a - c - carry) & mask;
        f = (a < (uint64_t)c + carry ? BF_C : 0) |
            ((a ^ c) & (a ^ r) & msb ? BF_O : 0) | ((a ^ c ^ r) & BF_A);
        break;
    }
    b->flags = (b->flags & ~BF_ARITH) | f | burst_szp(r, size);
    return r;
}

static uint32_t burst_incdec(Burst *b, bool dec, uint32_t a, int size)
{
    uint32_t cf = b->flags & BF_C;
    uint32_t r = burst_alu(b, dec ? 5 : 0, a, 1, size);

    b->flags = (b->flags & ~BF_C) | cf;
    return r;
}

/* ROL ROR - - SHL SHR SHL SAR; the count is not 0 */
static uint32_t burst_shift(Burst *b, int op, uint32_t a, int n, int size)
{
    int bits = size * 8, k = n % bits;
    uint32_t mask = burst_mask(size), msb = burst_msb(size), r, f;

    a &= mask;
    switch (op) {
    case 0:
        r = (k ? (a << k) | (a >> (bits - k)) : a) & mask;
        f = (r & 1 ? BF_C : 0) | (!!(r & msb) ^ (r & 1) ? BF_O : 0);
        b->flags = (b->flags & ~(BF_C | BF_O)) | f;
        return r;
    case 1:
        r = (k ? (a >> k) | (a << (bits - k)) : a) & mask;
        f = (r & msb ? BF_C : 0) | ((r ^ (r << 1)) & msb ? BF_O : 0);
        b->flags = (b->flags & ~(BF_C | BF_O)) | f;
        return r;
    case 5:
        r = (uint64_t)a >> n;
        f = (((uint64_t)a >> (n - 1)) & 1 ? BF_C : 0) | (a & msb ? BF_O : 0);
        break;
    case 7:
        r = ((int64_t)(int32_t)burst_sext(a, size) >> n) & mask;
        f = ((int64_t)(int32_t)burst_sext(a, size) >> (n - 1)) & 1 ? BF_C : 0;
        break;
    default:
        r = ((uint64_t)a << n) & mask;
        f = ((uint64_t)a << n) >> bits & 1 ? BF_C : 0;
        f |= !!(r & msb) ^ !!f ? BF_O : 0;
        break;
    }
    b->flags = (b->flags & ~BF_ARITH) | f | burst_szp(r, size);
    return r;
}

static bool burst_cond(Burst *b, int cc)
{
    static const uint32_t any[8] = {
        BF_O, BF_C, BF_Z, BF_C | BF_Z, BF_S, BF_P, 0, BF_Z,
    };
    bool v = b->flags & any[cc >> 1];

    if (cc >= 12) {                     /* less, less or equal */
        v |= !!(b->flags & BF_S) != !!(b->flags & BF_O);
    }
    return v != (cc & 1);
}

static bool burst_mem(Burst *b, int seg, uint32_t off, int size, bool write,
                      uint64_t *gpa)
{
    const BurstSeg *s = &b->seg[seg];
    uint32_t linear = s->base + off;

    if (!(write ? s->writable : s->readable) ||
        off > s->limit || s->limit - off < size - 1 ||
        (linear & 0xfff) + size > 0x1000) {
        return false;
    }
    return burst_translate(b, linear, write, gpa);
}

/* Reads the ModRM byte and what belongs to it. */
static void burst_modrm(Burst *b)
{
    int mod, rm, seg = 3;
    uint32_t ea = 0;

    b->modrm = burst_fetch(b, 1);
    mod = b->modrm >> 6;
    rm = b->modrm & 7;
    if (mod == 3) {
        return;
    }
    if (b->adsize == 2) {
        static const int8_t base[8] = { 3, 3, 5, 5, 6, 7, 5, 3 };
        static const int8_t index[8] = { 6, 7, 6, 7, -1, -1, -1, -1 };

        if (mod == 0 && rm == 6) {
            ea = burst_fetch(b, 2);
        } else {
            ea = b->r[base[rm]] + (index[rm] >= 0 ? b->r[index[rm]] : 0);
            seg = base[rm] == 5 ? 2 : 3;
        }
        ea += mod == 1 ? burst_sext(burst_fetch(b, 1), 1)
            : mod == 2 ? burst_fetch(b, 2) : 0;
        ea &= 0xffff;
    } else {
        if (rm == 4) {
            uint8_t sib = burst_fetch(b, 1);
            int base = sib & 7, index = (sib >> 3) & 7;

            if (base == 5 && mod == 0) {
                ea = burst_fetch(b, 4);
            } else {
                ea = b->r[base];
                seg = base == 4 || base == 5 ? 2 : 3;
            }
            if (index != 4) {
                ea += b->r[index] << (sib >> 6);
            }
        } else if (mod == 0 && rm == 5) {
            ea = burst_fetch(b, 4);
        } else {
            ea = b->r[rm];
            seg = rm == 5 ? 2 : 3;
        }
        ea += mod == 1 ? burst_sext(burst_fetch(b, 1), 1)
            : mod == 2 ? burst_fetch(b, 4) : 0;
    }
    b->ea = ea;
    b->ea_seg = b->override >= 0 ? b->override : seg;
}

/* A register or memory operand; memory is translated before all changes. */
typedef struct BurstRm {
    bool mem;
    uint64_t gpa;
} BurstRm;

static bool burst_rm(Burst *b, int size, bool write, BurstRm *o)
{
    o->mem = b->modrm < 0xc0;
    return !b->short_code &&
           (!o->mem || burst_mem(b, b->ea_seg, b->ea, size, write, &o->gpa));
}

static uint32_t burst_get(Burst *b, const BurstRm *o, int size)
{
    return o->mem ? burst_load(b, o->gpa, size)
                  : burst_reg(b, b->modrm & 7, size);
}

static void burst_put(Burst *b, const BurstRm *o, uint32_t v, int size)
{
    if (o->mem) {
        burst_store(b, o->gpa, v, size);
    } else {
        burst_set_reg(b, b->modrm & 7, v, size);
    }
}

/* The address of the stack's top after moving it by delta. */
static bool burst_stack(Burst *b, int delta, int size, bool write,
                        uint32_t *sp, uint64_t *gpa)
{
    uint32_t mask = b->seg[2].big ? 0xffffffffu : 0xffff;
    uint32_t now = b->r[4] & mask, to = (b->r[4] + delta) & mask;

    *sp = (b->r[4] & ~mask) | to;
    return burst_mem(b, 2, write ? to : now, size, write, gpa);
}

static bool burst_push(Burst *b, uint32_t v)
{
    uint32_t sp;
    uint64_t gpa;

    if (b->short_code ||
        !burst_stack(b, -b->opsize, b->opsize, true, &sp, &gpa)) {
        return false;
    }
    burst_store(b, gpa, v, b->opsize);
    b->r[4] = sp;
    return true;
}

static bool burst_target(Burst *b, uint32_t target)
{
    return (b->opsize == 2 ? target & 0xffff : target) <= b->seg[1].limit;
}

static bool burst_step(Burst *b)
{
    uint32_t linear = b->seg[1].base + b->eip, next, v, w, sp;
    int op, size, reg, n;
    bool code32 = b->seg[1].big;
    bool lock = false, jump = false;
    uint32_t target = 0;
    uint64_t gpa;
    BurstRm o;

    if (b->eip > b->seg[1].limit || b->seg[1].limit - b->eip < 15) {
        return false;
    }
    if (!b->code_valid || b->code_page != (linear & ~0xfffu)) {
        if (!burst_fetch_page(b, linear & ~0xfffu)) {
            return false;
        }
    }
    b->p = b->code + (linear & 0xfff);
    b->end = b->code + MIN((linear & 0xfff) + 15, 4096);
    b->short_code = false;
    b->opsize = b->adsize = code32 ? 4 : 2;
    b->override = -1;

    for (;;) {
        op = burst_fetch(b, 1);
        if (op == 0x66) {
            b->opsize = code32 ? 2 : 4;
        } else if (op == 0x67) {
            b->adsize = code32 ? 2 : 4;
        } else if (op == 0x26 || op == 0x2e || op == 0x36 || op == 0x3e) {
            b->override = (op >> 3) & 3;
        } else if (op == 0x64 || op == 0x65) {
            b->override = op - 0x60;
        } else if (op == 0xf0) {
            lock = true;
        } else {
            break;
        }
    }
    if (op == 0x0f) {
        op = 0x100 | burst_fetch(b, 1);
    }
    if (b->short_code) {
        return false;
    }
    size = op & 1 ? b->opsize : 1;
#define NEXT (b->eip + (uint32_t)(b->p - (b->code + (linear & 0xfff))))

    /* LOCK is right only with a memory destination of some instructions. */
    if (lock && !(op < 0x40 && (op & 7) < 2 && op < 0x38) &&
        !(op >= 0x80 && op <= 0x83) && op != 0x86 && op != 0x87 &&
        op != 0xf6 && op != 0xf7 && op != 0xfe && op != 0xff) {
        return false;
    }

    switch (op) {
    case 0x00 ... 0x3f:
        n = op >> 3;
        switch (op & 7) {
        case 0:
        case 1:
            burst_modrm(b);
            if ((lock && b->modrm >= 0xc0) || !burst_rm(b, size, n != 7, &o)) {
                return false;
            }
            w = burst_reg(b, (b->modrm >> 3) & 7, size);
            v = burst_alu(b, n, burst_get(b, &o, size), w, size);
            if (n != 7) {
                burst_put(b, &o, v, size);
            }
            break;
        case 2:
        case 3:
            burst_modrm(b);
            if (!burst_rm(b, size, false, &o)) {
                return false;
            }
            reg = (b->modrm >> 3) & 7;
            v = burst_get(b, &o, size);
            v = burst_alu(b, n, burst_reg(b, reg, size), v, size);
            if (n != 7) {
                burst_set_reg(b, reg, v, size);
            }
            break;
        case 4:
        case 5:
            v = burst_fetch(b, size);
            if (b->short_code) {
                return false;
            }
            v = burst_alu(b, n, burst_reg(b, 0, size), v, size);
            if (n != 7) {
                burst_set_reg(b, 0, v, size);
            }
            break;
        default:
            return false;
        }
        break;

    case 0x40 ... 0x4f:
        v = burst_incdec(b, op & 8, burst_reg(b, op & 7, b->opsize), b->opsize);
        burst_set_reg(b, op & 7, v, b->opsize);
        break;

    case 0x50 ... 0x57:
        if (!burst_push(b, burst_reg(b, op & 7, b->opsize))) {
            return false;
        }
        break;
    case 0x58 ... 0x5f:
        if (!burst_stack(b, b->opsize, b->opsize, false, &sp, &gpa)) {
            return false;
        }
        v = burst_load(b, gpa, b->opsize);
        b->r[4] = sp;
        burst_set_reg(b, op & 7, v, b->opsize);
        break;
    case 0x68:
        if (!burst_push(b, burst_fetch(b, b->opsize))) {
            return false;
        }
        break;
    case 0x6a:
        if (!burst_push(b, burst_sext(burst_fetch(b, 1), 1))) {
            return false;
        }
        break;

    case 0x70 ... 0x7f:
        v = burst_sext(burst_fetch(b, 1), 1);
        jump = burst_cond(b, op & 15);
        target = NEXT + v;
        break;
    case 0x180 ... 0x18f:
        v = burst_sext(burst_fetch(b, b->opsize), b->opsize);
        jump = burst_cond(b, op & 15);
        target = NEXT + v;
        break;
    case 0xe0 ... 0xe3:
        v = burst_sext(burst_fetch(b, 1), 1);
        if (b->short_code) {
            return false;
        }
        w = burst_reg(b, 1, b->adsize) - (op != 0xe3);
        w &= burst_mask(b->adsize);
        jump = op == 0xe3 ? !w : w && (op == 0xe2 ||
                                       !!(b->flags & BF_Z) == (op & 1));
        target = NEXT + v;
        if (jump && !burst_target(b, target)) {
            return false;
        }
        if (op != 0xe3) {
            burst_set_reg(b, 1, w, b->adsize);
        }
        break;
    case 0xeb:
        v = burst_sext(burst_fetch(b, 1), 1);
        jump = true;
        target = NEXT + v;
        break;
    case 0xe9:
        v = burst_sext(burst_fetch(b, b->opsize), b->opsize);
        jump = true;
        target = NEXT + v;
        break;
    case 0xe8:
        v = burst_sext(burst_fetch(b, b->opsize), b->opsize);
        jump = true;
        target = NEXT + v;
        if (!burst_target(b, target) ||
            !burst_push(b, NEXT)) {
            return false;
        }
        break;
    case 0xc2:
    case 0xc3:
        n = op == 0xc2 ? burst_fetch(b, 2) : 0;
        if (b->short_code ||
            !burst_stack(b, b->opsize, b->opsize, false, &sp, &gpa)) {
            return false;
        }
        target = burst_load(b, gpa, b->opsize);
        if (!burst_target(b, target)) {
            return false;               /* only the stack was read */
        }
        jump = true;
        v = b->seg[2].big ? 0xffffffffu : 0xffff;
        b->r[4] = (sp & ~v) | ((sp + n) & v);
        break;

    case 0x80:
    case 0x81:
    case 0x83:
        burst_modrm(b);
        v = op == 0x83 ? burst_sext(burst_fetch(b, 1), 1)
                       : burst_fetch(b, size);
        n = (b->modrm >> 3) & 7;
        if ((lock && (b->modrm >= 0xc0 || n == 7)) ||
            !burst_rm(b, size, n != 7, &o)) {
            return false;
        }
        v = burst_alu(b, n, burst_get(b, &o, size), v, size);
        if (n != 7) {
            burst_put(b, &o, v, size);
        }
        break;
    case 0x84:
    case 0x85:
        burst_modrm(b);
        if (!burst_rm(b, size, false, &o)) {
            return false;
        }
        v = burst_get(b, &o, size);
        burst_alu(b, 4, v, burst_reg(b, (b->modrm >> 3) & 7, size), size);
        break;
    case 0x86:
    case 0x87:
        burst_modrm(b);
        if ((lock && b->modrm >= 0xc0) || !burst_rm(b, size, true, &o)) {
            return false;
        }
        reg = (b->modrm >> 3) & 7;
        v = burst_get(b, &o, size);
        burst_put(b, &o, burst_reg(b, reg, size), size);
        burst_set_reg(b, reg, v, size);
        break;
    case 0x88:
    case 0x89:
        burst_modrm(b);
        if (!burst_rm(b, size, true, &o)) {
            return false;
        }
        burst_put(b, &o, burst_reg(b, (b->modrm >> 3) & 7, size), size);
        break;
    case 0x8a:
    case 0x8b:
        burst_modrm(b);
        if (!burst_rm(b, size, false, &o)) {
            return false;
        }
        v = burst_get(b, &o, size);
        burst_set_reg(b, (b->modrm >> 3) & 7, v, size);
        break;
    case 0x8d:
        burst_modrm(b);
        if (b->short_code || b->modrm >= 0xc0) {
            return false;
        }
        burst_set_reg(b, (b->modrm >> 3) & 7, b->ea, b->opsize);
        break;
    case 0x90:
        break;
    case 0x98:
        burst_set_reg(b, 0, burst_sext(b->r[0], b->opsize / 2), b->opsize);
        break;
    case 0xa0 ... 0xa3:
        v = burst_fetch(b, b->adsize);
        if (b->short_code ||
            !burst_mem(b, b->override >= 0 ? b->override : 3, v, size, op & 2,
                       &gpa)) {
            return false;
        }
        if (op & 2) {
            burst_store(b, gpa, burst_reg(b, 0, size), size);
        } else {
            v = burst_load(b, gpa, size);
            burst_set_reg(b, 0, v, size);
        }
        break;
    case 0xa8:
    case 0xa9:
        v = burst_fetch(b, size);
        if (b->short_code) {
            return false;
        }
        burst_alu(b, 4, burst_reg(b, 0, size), v, size);
        break;
    case 0xb0 ... 0xbf:
        size = op & 8 ? b->opsize : 1;
        v = burst_fetch(b, size);
        if (b->short_code) {
            return false;
        }
        burst_set_reg(b, op & 7, v, size);
        break;
    case 0xc6:
    case 0xc7:
        burst_modrm(b);
        v = burst_fetch(b, size);
        if ((b->modrm & 0x38) || !burst_rm(b, size, true, &o)) {
            return false;
        }
        burst_put(b, &o, v, size);
        break;
    case 0xc0:
    case 0xc1:
    case 0xd0 ... 0xd3:
        burst_modrm(b);
        n = (op < 0xd0 ? burst_fetch(b, 1) : op < 0xd2 ? 1 : b->r[1]) & 31;
        reg = (b->modrm >> 3) & 7;
        if (reg == 2 || reg == 3 || !burst_rm(b, size, true, &o)) {
            return false;
        }
        v = burst_get(b, &o, size);
        if (n) {
            v = burst_shift(b, reg, v, n, size);
        }
        burst_put(b, &o, v, size);
        break;
    case 0xf6:
    case 0xf7:
        burst_modrm(b);
        reg = (b->modrm >> 3) & 7;
        w = reg == 0 ? burst_fetch(b, size) : 0;
        if ((reg != 0 && reg != 2 && reg != 3) ||
            (lock && (b->modrm >= 0xc0 || reg == 0)) ||
            !burst_rm(b, size, reg != 0, &o)) {
            return false;
        }
        v = burst_get(b, &o, size);
        if (reg == 0) {
            burst_alu(b, 4, v, w, size);
        } else if (reg == 2) {
            burst_put(b, &o, ~v, size);
        } else {
            burst_put(b, &o, burst_alu(b, 5, 0, v, size), size);
        }
        break;
    case 0xfe:
    case 0xff:
        burst_modrm(b);
        reg = (b->modrm >> 3) & 7;
        if (reg > 1 || (lock && b->modrm >= 0xc0) ||
            !burst_rm(b, size, true, &o)) {
            return false;
        }
        v = burst_incdec(b, reg, burst_get(b, &o, size), size);
        burst_put(b, &o, v, size);
        break;
    case 0x1b6:
    case 0x1b7:
    case 0x1be:
    case 0x1bf:
        n = op & 1 ? 2 : 1;
        burst_modrm(b);
        if (!burst_rm(b, n, false, &o)) {
            return false;
        }
        v = burst_get(b, &o, n);
        burst_set_reg(b, (b->modrm >> 3) & 7, op & 8 ? burst_sext(v, n) : v,
                      b->opsize);
        break;

    case 0xe4 ... 0xe7:
        v = burst_fetch(b, 1);
        goto port;
    case 0xec ... 0xef:
        v = b->r[2] & 0xffff;
    port:
        if (b->short_code || !b->io_allowed || !burst_port_ok(b, v, size)) {
            return false;
        }
        if (op & 2) {
            burst_out(b, v, burst_reg(b, 0, size), size);
        } else {
            v = burst_in(b, v, size);
            burst_set_reg(b, 0, v, size);
        }
        break;
    default:
        return false;
    }

    if (jump && b->opsize == 2) {
        target &= 0xffff;
    }
    if (b->short_code || (jump && !burst_target(b, target))) {
        return false;
    }
    next = NEXT;
#undef NEXT
    b->eip = jump ? target : next;
    return true;
}
