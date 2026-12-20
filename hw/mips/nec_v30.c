/*
 * nec_v30.c - NEC V30 CPU core: 8086/80186 instructions plus NEC extensions
 *
 * Written for the I/O processor of the MIPS RS2030 (an NEC V50, which is a
 * V30 core plus on-chip peripherals). NEC-specific behaviour follows MAME's
 * nec core (BSD-3-Clause, Bryan McPhail, Oliver Bergmann, Fabrice Frances,
 * David Hedley and others):
 *
 *   - AAM and AAD always use base 10 and ignore their immediate byte
 *   - shift and rotate counts are not masked
 *   - 0x0F starts the NEC extended set (TEST1/CLR1/SET1/NOT1, ROL4/ROR4,
 *     ADD4S/SUB4S/CMP4S, INS/EXT, BRKEM)
 *   - 0x64 and 0x65 are the REPNC and REPC prefixes
 *   - 0x63, 0x66, 0x67, 0xF1 do nothing; 0xD6 is SETALC; 0xD8-0xDF decode
 *     a ModRM byte and do nothing (there is no FPU)
 *   - a divide error returns to the instruction after the DIV/IDIV
 *
 * Cycle counts are rough: they keep timers moving at about the right rate,
 * nothing more.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include "qemu/osdep.h"

#include "nec_v30.h"

enum { AX, CX, DX, BX, SP, BP, SI, DI };
enum { ES, CS, SS, DS };

#define CF V30_CF
#define PF V30_PF
#define AF V30_AF
#define ZF V30_ZF
#define SF V30_SF
#define TF V30_TF
#define IF V30_IF
#define DF V30_DF
#define OF V30_OF

#define FLAGS_MASK  0x0fd5      /* bits a program can change */
#define FLAGS_FIXED 0xf002      /* bit 1, bits 12-14 and MD (native mode) */

#define REGF    ((c->modrm >> 3) & 7)

static void say(v30 *c, const char *fmt, ...) G_GNUC_PRINTF(2, 3);

static void say(v30 *c, const char *fmt, ...)
{
    char buf[256];
    int n;
    va_list ap;

    n = snprintf(buf, sizeof(buf), "v30 %04x:%04x: ", c->op_cs, c->op_ip);
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    if (c->bus.log) {
        c->bus.log(c->bus.opaque, buf);
    } else {
        fprintf(stderr, "%s\n", buf);
    }
}

/* ---- memory and I/O ---------------------------------------------------- */

static inline uint32_t linear(v30 *c, int seg, uint16_t off)
{
    return (((uint32_t)c->s[seg] << 4) + off) & 0xfffff;
}

static inline uint8_t rd8(v30 *c, int seg, uint16_t off)
{
    c->cyc += 2;
    return c->bus.mem_read8(c->bus.opaque, linear(c, seg, off));
}

static inline void wr8(v30 *c, int seg, uint16_t off, uint8_t v)
{
    c->cyc += 2;
    c->bus.mem_write8(c->bus.opaque, linear(c, seg, off), v);
}

static inline uint16_t rd16(v30 *c, int seg, uint16_t off)
{
    return rd8(c, seg, off) | (rd8(c, seg, (uint16_t)(off + 1)) << 8);
}

static inline void wr16(v30 *c, int seg, uint16_t off, uint16_t v)
{
    wr8(c, seg, off, v & 0xff);
    wr8(c, seg, (uint16_t)(off + 1), v >> 8);
}

static inline uint16_t rd16_linear(v30 *c, uint32_t a)
{
    c->cyc += 4;
    return c->bus.mem_read8(c->bus.opaque, a & 0xfffff) |
           (c->bus.mem_read8(c->bus.opaque, (a + 1) & 0xfffff) << 8);
}

static inline uint8_t fetch8(v30 *c)
{
    uint8_t v = rd8(c, CS, c->ip);
    c->ip++;
    return v;
}

static inline uint16_t fetch16(v30 *c)
{
    uint16_t v = fetch8(c);
    return v | (fetch8(c) << 8);
}

static inline uint8_t in8(v30 *c, uint16_t p)
{
    c->cyc += 4;
    return c->bus.io_read8(c->bus.opaque, p);
}

static inline uint16_t in16(v30 *c, uint16_t p)
{
    if (!(p & 1)) {
        c->cyc += 4;
        return c->bus.io_read16(c->bus.opaque, p);
    }
    return in8(c, p) | (in8(c, (uint16_t)(p + 1)) << 8);
}

static inline void out8(v30 *c, uint16_t p, uint8_t v)
{
    c->cyc += 4;
    c->bus.io_write8(c->bus.opaque, p, v);
}

static inline void out16(v30 *c, uint16_t p, uint16_t v)
{
    if (!(p & 1)) {
        c->cyc += 4;
        c->bus.io_write16(c->bus.opaque, p, v);
        return;
    }
    out8(c, p, v & 0xff);
    out8(c, (uint16_t)(p + 1), v >> 8);
}

static inline void push(v30 *c, uint16_t v)
{
    c->r[SP] -= 2;
    wr16(c, SS, c->r[SP], v);
}

static inline uint16_t pop(v30 *c)
{
    uint16_t v = rd16(c, SS, c->r[SP]);
    c->r[SP] += 2;
    return v;
}

/* ---- registers and ModRM ----------------------------------------------- */

static inline uint8_t getr8(v30 *c, int r)
{
    return r < 4 ? (c->r[r] & 0xff) : (c->r[r - 4] >> 8);
}

static inline void setr8(v30 *c, int r, uint8_t v)
{
    if (r < 4) {
        c->r[r] = (c->r[r] & 0xff00) | v;
    } else {
        c->r[r - 4] = (c->r[r - 4] & 0x00ff) | (v << 8);
    }
}

static void modrm(v30 *c)
{
    uint8_t m = fetch8(c);
    int mod = m >> 6;
    int seg = DS;
    uint16_t off = 0;

    c->modrm = m;
    if (mod == 3) {
        c->ea_reg = 1;
        return;
    }
    c->ea_reg = 0;
    switch (m & 7) {
    case 0:
        off = c->r[BX] + c->r[SI];
        break;
    case 1:
        off = c->r[BX] + c->r[DI];
        break;
    case 2:
        off = c->r[BP] + c->r[SI];
        seg = SS;
        break;
    case 3:
        off = c->r[BP] + c->r[DI];
        seg = SS;
        break;
    case 4:
        off = c->r[SI];
        break;
    case 5:
        off = c->r[DI];
        break;
    case 6:
        if (mod == 0) {
            off = fetch16(c);
        } else {
            off = c->r[BP];
            seg = SS;
        }
        break;
    case 7:
        off = c->r[BX];
        break;
    }
    if (mod == 1) {
        off += (int8_t)fetch8(c);
    } else if (mod == 2) {
        off += fetch16(c);
    }
    c->ea_off = off;
    c->ea_seg = c->seg_ovr >= 0 ? c->seg_ovr : seg;
    c->cyc += 2;
}

static inline uint8_t get_rm8(v30 *c)
{
    return c->ea_reg ? getr8(c, c->modrm & 7) : rd8(c, c->ea_seg, c->ea_off);
}

static inline uint16_t get_rm16(v30 *c)
{
    return c->ea_reg ? c->r[c->modrm & 7] : rd16(c, c->ea_seg, c->ea_off);
}

static inline void set_rm8(v30 *c, uint8_t v)
{
    if (c->ea_reg) {
        setr8(c, c->modrm & 7, v);
    } else {
        wr8(c, c->ea_seg, c->ea_off, v);
    }
}

static inline void set_rm16(v30 *c, uint16_t v)
{
    if (c->ea_reg) {
        c->r[c->modrm & 7] = v;
    } else {
        wr16(c, c->ea_seg, c->ea_off, v);
    }
}

static inline uint16_t get_rm(v30 *c, int w)
{
    return w ? get_rm16(c) : get_rm8(c);
}

static inline void set_rm(v30 *c, int w, uint16_t v)
{
    if (w) {
        set_rm16(c, v);
    } else {
        set_rm8(c, v);
    }
}

/* ---- flags and ALU ----------------------------------------------------- */

static inline void setf(v30 *c, uint16_t f, int on)
{
    if (on) {
        c->flags |= f;
    } else {
        c->flags &= ~f;
    }
}

static inline int even_parity(uint8_t v)
{
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return !(v & 1);
}

static void szp(v30 *c, uint32_t v, int w)
{
    v &= w ? 0xffff : 0xff;
    setf(c, ZF, v == 0);
    setf(c, SF, v & (w ? 0x8000 : 0x80));
    setf(c, PF, even_parity(v & 0xff));
}

/* op: 0 ADD, 1 OR, 2 ADC, 3 SBB, 4 AND, 5 SUB, 6 XOR, 7 CMP */
static uint16_t alu(v30 *c, int op, uint16_t a, uint16_t b, int w)
{
    uint32_t mask = w ? 0xffff : 0xff;
    uint32_t sign = w ? 0x8000 : 0x80;
    uint32_t r = 0, cin;

    a &= mask;
    b &= mask;
    switch (op & 7) {
    case 0:
    case 2:
        cin = (op == 2 && (c->flags & CF)) ? 1 : 0;
        r = (uint32_t)a + b + cin;
        setf(c, CF, r > mask);
        setf(c, OF, (~(a ^ b) & (a ^ r)) & sign);
        setf(c, AF, (a ^ b ^ r) & 0x10);
        break;
    case 3:
    case 5:
    case 7:
        cin = (op == 3 && (c->flags & CF)) ? 1 : 0;
        r = (uint32_t)a - b - cin;
        setf(c, CF, (r & (mask + 1)) != 0);
        setf(c, OF, ((a ^ b) & (a ^ r)) & sign);
        setf(c, AF, (a ^ b ^ r) & 0x10);
        break;
    case 1:
        r = a | b;
        c->flags &= ~(CF | OF | AF);
        break;
    case 4:
        r = a & b;
        c->flags &= ~(CF | OF | AF);
        break;
    case 6:
        r = a ^ b;
        c->flags &= ~(CF | OF | AF);
        break;
    }
    r &= mask;
    szp(c, r, w);
    return r;
}

static uint16_t incdec(v30 *c, uint16_t a, int dec, int w)
{
    uint16_t cf = c->flags & CF;
    uint16_t r = alu(c, dec ? 5 : 0, a, 1, w);

    c->flags = (c->flags & ~CF) | cf;
    return r;
}

/* op: 0 ROL, 1 ROR, 2 RCL, 3 RCR, 4 SHL, 5 SHR, 6 (nothing on NEC), 7 SAR */
static uint16_t shift(v30 *c, int op, uint16_t v, unsigned cnt, int w)
{
    uint32_t mask = w ? 0xffff : 0xff;
    uint32_t sign = w ? 0x8000 : 0x80;
    uint32_t x = v & mask;
    unsigned i;
    int b;

    if (cnt == 0) {
        return v;
    }
    c->cyc += cnt;
    switch (op & 7) {
    case 0:
        for (i = 0; i < cnt; i++) {
            b = (x & sign) != 0;
            x = ((x << 1) | b) & mask;
        }
        setf(c, CF, x & 1);
        setf(c, OF, ((x & sign) != 0) != ((x & 1) != 0));
        return x;
    case 1:
        for (i = 0; i < cnt; i++) {
            b = x & 1;
            x = (x >> 1) | (b ? sign : 0);
        }
        setf(c, CF, (x & sign) != 0);
        setf(c, OF, ((x ^ (x << 1)) & sign) != 0);
        return x;
    case 2:
        for (i = 0; i < cnt; i++) {
            b = (x & sign) != 0;
            x = ((x << 1) | ((c->flags & CF) ? 1 : 0)) & mask;
            setf(c, CF, b);
        }
        setf(c, OF, ((x & sign) != 0) != ((c->flags & CF) != 0));
        return x;
    case 3:
        for (i = 0; i < cnt; i++) {
            b = x & 1;
            x = (x >> 1) | ((c->flags & CF) ? sign : 0);
            setf(c, CF, b);
        }
        setf(c, OF, ((x ^ (x << 1)) & sign) != 0);
        return x;
    case 4:
        for (i = 0; i < cnt; i++) {
            setf(c, CF, (x & sign) != 0);
            x = (x << 1) & mask;
        }
        setf(c, OF, ((x & sign) != 0) != ((c->flags & CF) != 0));
        szp(c, x, w);
        return x;
    case 5:
        setf(c, OF, (x & sign) != 0);
        for (i = 0; i < cnt; i++) {
            setf(c, CF, x & 1);
            x >>= 1;
        }
        szp(c, x, w);
        return x;
    case 7:
        for (i = 0; i < cnt; i++) {
            setf(c, CF, x & 1);
            x = (x >> 1) | (x & sign);
        }
        c->flags &= ~OF;
        szp(c, x, w);
        return x;
    }
    return v;   /* op 6: undefined on NEC, no operation */
}

static int cond(v30 *c, int cc)
{
    uint16_t f = c->flags;
    int r;

    switch (cc >> 1) {
    case 0:
        r = (f & OF) != 0;
        break;
    case 1:
        r = (f & CF) != 0;
        break;
    case 2:
        r = (f & ZF) != 0;
        break;
    case 3:
        r = (f & (CF | ZF)) != 0;
        break;
    case 4:
        r = (f & SF) != 0;
        break;
    case 5:
        r = (f & PF) != 0;
        break;
    case 6:
        r = ((f & SF) != 0) != ((f & OF) != 0);
        break;
    default:
        r = (f & ZF) || (((f & SF) != 0) != ((f & OF) != 0));
        break;
    }
    return (cc & 1) ? !r : r;
}

/* ---- interrupts -------------------------------------------------------- */

static void do_int(v30 *c, int vec)
{
    push(c, c->flags | FLAGS_FIXED);
    c->flags &= ~(IF | TF);
    push(c, c->s[CS]);
    push(c, c->ip);
    c->ip = rd16_linear(c, (uint32_t)vec * 4);
    c->s[CS] = rd16_linear(c, (uint32_t)vec * 4 + 2);
    c->halted = 0;
    c->cyc += 40;
}

/* ---- string instructions ----------------------------------------------- */

static void str_once(v30 *c, uint8_t op, int seg)
{
    int w = op & 1;
    uint16_t d = (c->flags & DF) ? (uint16_t)-(1 + w) : (uint16_t)(1 + w);
    uint16_t a, b;

    switch (op) {
    case 0x6c:
        wr8(c, ES, c->r[DI], in8(c, c->r[DX]));
        c->r[DI] += d;
        break;
    case 0x6d:
        wr16(c, ES, c->r[DI], in16(c, c->r[DX]));
        c->r[DI] += d;
        break;
    case 0x6e:
        out8(c, c->r[DX], rd8(c, seg, c->r[SI]));
        c->r[SI] += d;
        break;
    case 0x6f:
        out16(c, c->r[DX], rd16(c, seg, c->r[SI]));
        c->r[SI] += d;
        break;
    case 0xa4:
        wr8(c, ES, c->r[DI], rd8(c, seg, c->r[SI]));
        c->r[SI] += d;
        c->r[DI] += d;
        break;
    case 0xa5:
        wr16(c, ES, c->r[DI], rd16(c, seg, c->r[SI]));
        c->r[SI] += d;
        c->r[DI] += d;
        break;
    case 0xa6:
        a = rd8(c, seg, c->r[SI]);
        b = rd8(c, ES, c->r[DI]);
        alu(c, 7, a, b, 0);
        c->r[SI] += d;
        c->r[DI] += d;
        break;
    case 0xa7:
        a = rd16(c, seg, c->r[SI]);
        b = rd16(c, ES, c->r[DI]);
        alu(c, 7, a, b, 1);
        c->r[SI] += d;
        c->r[DI] += d;
        break;
    case 0xaa:
        wr8(c, ES, c->r[DI], c->r[AX] & 0xff);
        c->r[DI] += d;
        break;
    case 0xab:
        wr16(c, ES, c->r[DI], c->r[AX]);
        c->r[DI] += d;
        break;
    case 0xac:
        setr8(c, 0, rd8(c, seg, c->r[SI]));
        c->r[SI] += d;
        break;
    case 0xad:
        c->r[AX] = rd16(c, seg, c->r[SI]);
        c->r[SI] += d;
        break;
    case 0xae:
        alu(c, 7, c->r[AX] & 0xff, rd8(c, ES, c->r[DI]), 0);
        c->r[DI] += d;
        break;
    case 0xaf:
        alu(c, 7, c->r[AX], rd16(c, ES, c->r[DI]), 1);
        c->r[DI] += d;
        break;
    }
}

static void str_op(v30 *c, uint8_t op)
{
    int seg = c->seg_ovr >= 0 ? c->seg_ovr : DS;
    int is_cmp = op == 0xa6 || op == 0xa7 || op == 0xae || op == 0xaf;
    int n = 0;

    if (!c->rep) {
        str_once(c, op, seg);
        return;
    }
    while (c->r[CX]) {
        str_once(c, op, seg);
        c->r[CX]--;
        c->cyc += 2;
        if (is_cmp) {
            if (c->rep == 0xf3 && !(c->flags & ZF)) {
                break;
            }
            if (c->rep == 0xf2 && (c->flags & ZF)) {
                break;
            }
            if (c->rep == 0x65 && !(c->flags & CF)) {
                break;
            }
            if (c->rep == 0x64 && (c->flags & CF)) {
                break;
            }
        }
        /* let timers and interrupts in: restart the instruction later */
        if (++n >= 64 && c->r[CX]) {
            c->ip = c->op_ip;
            break;
        }
    }
}

/* ---- NEC extended instructions (0x0F prefix) --------------------------- */

static void bcd_string(v30 *c, int op)
{
    int count = ((c->r[CX] & 0xff) + 1) / 2;
    uint16_t si = c->r[SI], di = c->r[DI];
    int carry = 0, nonzero = 0, i;

    for (i = 0; i < count; i++) {
        uint8_t s = rd8(c, DS, si), d = rd8(c, ES, di);
        int v1 = (s >> 4) * 10 + (s & 0xf);
        int v2 = (d >> 4) * 10 + (d & 0xf);
        int r;

        if (op == 0x20) {
            r = v1 + v2 + carry;
            carry = r > 99;
            r %= 100;
        } else {
            r = v2 - v1 - carry;
            carry = r < 0;
            if (r < 0) {
                r += 100;
            }
        }
        r = ((r / 10) << 4) | (r % 10);
        if (op != 0x26) {
            wr8(c, ES, di, r);
        }
        if (r) {
            nonzero = 1;
        }
        si++;
        di++;
    }
    setf(c, CF, carry);
    setf(c, ZF, !nonzero);
}

static void nec_ext(v30 *c)
{
    uint8_t op = fetch8(c);
    uint16_t v, bit, len, ofs;
    uint32_t mask;
    int w;

    if (op >= 0x10 && op <= 0x1f) {
        w = op & 1;
        modrm(c);
        v = get_rm(c, w);
        bit = (op & 8) ? fetch8(c) : (c->r[CX] & 0xff);
        bit &= w ? 15 : 7;
        switch ((op >> 1) & 3) {
        case 0:                 /* TEST1 */
            setf(c, ZF, !(v & (1u << bit)));
            c->flags &= ~(CF | OF);
            break;
        case 1:                 /* CLR1 */
            set_rm(c, w, v & ~(1u << bit));
            break;
        case 2:                 /* SET1 */
            set_rm(c, w, v | (1u << bit));
            break;
        case 3:                 /* NOT1 */
            set_rm(c, w, v ^ (1u << bit));
            break;
        }
        return;
    }
    switch (op) {
    case 0x20:                  /* ADD4S */
    case 0x22:                  /* SUB4S */
    case 0x26:                  /* CMP4S */
        bcd_string(c, op);
        return;
    case 0x28:                  /* ROL4 */
        modrm(c);
        v = (get_rm8(c) << 4) | (c->r[AX] & 0xf);
        setr8(c, 0, (c->r[AX] & 0xf0) | ((v >> 8) & 0xf));
        set_rm8(c, v & 0xff);
        return;
    case 0x2a:                  /* ROR4 */
        modrm(c);
        v = get_rm8(c);
        bit = (c->r[AX] & 0xf) << 4;
        setr8(c, 0, (c->r[AX] & 0xf0) | (v & 0xf));
        set_rm8(c, bit | (v >> 4));
        return;
    case 0x31:                  /* INS reg8,reg8 */
    case 0x39:                  /* INS reg8,imm4 */
        modrm(c);
        ofs = getr8(c, c->modrm & 7) & 0x0f;
        len = ((op == 0x39 ? fetch8(c) : getr8(c, REGF)) & 0x0f) + 1;
        mask = (1u << len) - 1;
        v = rd16(c, ES, c->r[DI]);
        v = (v & ~(mask << ofs)) | ((c->r[AX] & mask) << ofs);
        wr16(c, ES, c->r[DI], v);
        if (ofs + len > 15) {
            uint16_t rest = len - (16 - ofs);

            mask = (1u << rest) - 1;
            c->r[DI] += 2;
            v = rd16(c, ES, c->r[DI]);
            v = (v & ~mask) | ((c->r[AX] >> (16 - ofs)) & mask);
            wr16(c, ES, c->r[DI], v);
        }
        setr8(c, c->modrm & 7, (ofs + len) & 0x0f);
        return;
    case 0x33:                  /* EXT reg8,reg8 */
    case 0x3b:                  /* EXT reg8,imm4 */
        modrm(c);
        ofs = getr8(c, c->modrm & 7) & 0x0f;
        len = ((op == 0x3b ? fetch8(c) : getr8(c, REGF)) & 0x0f) + 1;
        v = rd16(c, DS, c->r[SI]) >> ofs;
        if (ofs + len > 15) {
            c->r[SI] += 2;
            v |= rd16(c, DS, c->r[SI]) << (16 - ofs);
        }
        c->r[AX] = v & ((1u << len) - 1);
        setr8(c, c->modrm & 7, (ofs + len) & 0x0f);
        return;
    case 0xff:                  /* BRKEM: 8080 emulation mode */
        say(c, "BRKEM (8080 emulation mode) is not supported");
        c->stop = 1;
        return;
    default:
        say(c, "unknown NEC extended opcode 0f %02x", op);
        return;
    }
}

/* ---- multiply and divide ----------------------------------------------- */

static void group3(v30 *c, int w)
{
    uint16_t v, imm;
    uint32_t u;
    int32_t s;

    modrm(c);
    v = get_rm(c, w);
    switch (REGF) {
    case 0:
    case 1:                                     /* TEST */
        imm = w ? fetch16(c) : fetch8(c);
        alu(c, 4, v, imm, w);
        break;
    case 2:                                     /* NOT */
        set_rm(c, w, ~v);
        break;
    case 3:                                     /* NEG */
        set_rm(c, w, alu(c, 5, 0, v, w));
        setf(c, CF, (v & (w ? 0xffff : 0xff)) != 0);
        break;
    case 4:                                     /* MUL */
        c->cyc += 20;
        if (w) {
            u = (uint32_t)c->r[AX] * v;
            c->r[AX] = u & 0xffff;
            c->r[DX] = u >> 16;
            setf(c, CF | OF, c->r[DX] != 0);
        } else {
            u = (c->r[AX] & 0xff) * (v & 0xff);
            c->r[AX] = u;
            setf(c, CF | OF, (u & 0xff00) != 0);
        }
        break;
    case 5:                                     /* IMUL */
        c->cyc += 24;
        if (w) {
            s = (int32_t)(int16_t)c->r[AX] * (int16_t)v;
            c->r[AX] = s & 0xffff;
            c->r[DX] = (uint32_t)s >> 16;
            setf(c, CF | OF, s != (int16_t)s);
        } else {
            s = (int8_t)(c->r[AX] & 0xff) * (int8_t)(v & 0xff);
            c->r[AX] = s & 0xffff;
            setf(c, CF | OF, s != (int8_t)s);
        }
        break;
    case 6:                                     /* DIV */
        c->cyc += 25;
        if (w) {
            uint32_t n = ((uint32_t)c->r[DX] << 16) | c->r[AX];
            if (v == 0 || n / v > 0xffff) {
                do_int(c, 0);
                return;
            }
            c->r[AX] = n / v;
            c->r[DX] = n % v;
        } else {
            uint16_t n = c->r[AX];
            v &= 0xff;
            if (v == 0 || n / v > 0xff) {
                do_int(c, 0);
                return;
            }
            c->r[AX] = ((n % v) << 8) | (n / v);
        }
        break;
    case 7:                                     /* IDIV */
        c->cyc += 30;
        if (w) {
            int32_t n = (int32_t)(((uint32_t)c->r[DX] << 16) | c->r[AX]);
            int32_t d = (int16_t)v;
            int32_t q;
            if (d == 0 || (n == INT32_MIN && d == -1)) {
                do_int(c, 0);
                return;
            }
            q = n / d;
            if (q > 32767 || q < -32768) {
                do_int(c, 0);
                return;
            }
            c->r[AX] = q & 0xffff;
            c->r[DX] = (n % d) & 0xffff;
        } else {
            int16_t n = (int16_t)c->r[AX];
            int16_t d = (int8_t)(v & 0xff);
            int16_t q;
            if (d == 0) {
                do_int(c, 0);
                return;
            }
            q = n / d;
            if (q > 127 || q < -128) {
                do_int(c, 0);
                return;
            }
            c->r[AX] = (((n % d) & 0xff) << 8) | (q & 0xff);
        }
        break;
    }
}

/* ---- the decoder ------------------------------------------------------- */

static void exec(v30 *c)
{
    uint8_t op, b8;
    uint16_t a, b, off, seg;
    int w, i;

    for (;;) {
        op = fetch8(c);
        switch (op) {
        case 0x26:
            c->seg_ovr = ES;
            continue;
        case 0x2e:
            c->seg_ovr = CS;
            continue;
        case 0x36:
            c->seg_ovr = SS;
            continue;
        case 0x3e:
            c->seg_ovr = DS;
            continue;
        case 0xf0: /* LOCK (BUSLOCK) */
            continue;
        case 0xf2:
        case 0xf3:
        case 0x64:
        case 0x65:
            c->rep = op;
            continue;
        }
        break;
    }

    /* the eight ALU groups: ADD OR ADC SBB AND SUB XOR CMP */
    if (op < 0x40 && (op & 7) < 6) {
        int aop = op >> 3;
        switch (op & 7) {
        case 0:
            modrm(c);
            a = alu(c, aop, get_rm8(c), getr8(c, REGF), 0);
            if (aop != 7) {
                set_rm8(c, a);
            }
            break;
        case 1:
            modrm(c);
            a = alu(c, aop, get_rm16(c), c->r[REGF], 1);
            if (aop != 7) {
                set_rm16(c, a);
            }
            break;
        case 2:
            modrm(c);
            a = alu(c, aop, getr8(c, REGF), get_rm8(c), 0);
            if (aop != 7) {
                setr8(c, REGF, a);
            }
            break;
        case 3:
            modrm(c);
            a = alu(c, aop, c->r[REGF], get_rm16(c), 1);
            if (aop != 7) {
                c->r[REGF] = a;
            }
            break;
        case 4:
            a = alu(c, aop, c->r[AX] & 0xff, fetch8(c), 0);
            if (aop != 7) {
                setr8(c, 0, a);
            }
            break;
        case 5:
            a = alu(c, aop, c->r[AX], fetch16(c), 1);
            if (aop != 7) {
                c->r[AX] = a;
            }
            break;
        }
        return;
    }

    switch (op) {
    case 0x06:
        push(c, c->s[ES]);
        break;
    case 0x07:
        c->s[ES] = pop(c);
        break;
    case 0x0e:
        push(c, c->s[CS]);
        break;
    case 0x0f:
        nec_ext(c);
        break;
    case 0x16:
        push(c, c->s[SS]);
        break;
    case 0x17:
        c->s[SS] = pop(c);
        c->inhibit = 1;
        break;
    case 0x1e:
        push(c, c->s[DS]);
        break;
    case 0x1f:
        c->s[DS] = pop(c);
        break;

    case 0x27: {                                /* DAA */
        uint8_t al = c->r[AX] & 0xff, old = al;
        int cf = c->flags & CF;
        if ((al & 0x0f) > 9 || (c->flags & AF)) {
            al += 6;
            c->flags |= AF;
        } else {
            c->flags &= ~AF;
        }
        if (old > 0x99 || cf) {
            al += 0x60;
            c->flags |= CF;
        } else {
            c->flags &= ~CF;
        }
        setr8(c, 0, al);
        szp(c, al, 0);
        break;
    }
    case 0x2f: {                                /* DAS */
        uint8_t al = c->r[AX] & 0xff, old = al;
        int cf = c->flags & CF;
        if ((al & 0x0f) > 9 || (c->flags & AF)) {
            al -= 6;
            c->flags |= AF;
        } else {
            c->flags &= ~AF;
        }
        if (old > 0x99 || cf) {
            al -= 0x60;
            c->flags |= CF;
        } else {
            c->flags &= ~CF;
        }
        setr8(c, 0, al);
        szp(c, al, 0);
        break;
    }
    case 0x37:                                  /* AAA */
        if ((c->r[AX] & 0x0f) > 9 || (c->flags & AF)) {
            c->r[AX] += 0x106;
            c->flags |= AF | CF;
        } else {
            c->flags &= ~(AF | CF);
        }
        c->r[AX] &= 0xff0f;
        break;
    case 0x3f:                                  /* AAS */
        if ((c->r[AX] & 0x0f) > 9 || (c->flags & AF)) {
            c->r[AX] -= 0x106;
            c->flags |= AF | CF;
        } else {
            c->flags &= ~(AF | CF);
        }
        c->r[AX] &= 0xff0f;
        break;

    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
        c->r[op & 7] = incdec(c, c->r[op & 7], 0, 1);
        break;
    case 0x48: case 0x49: case 0x4a: case 0x4b:
    case 0x4c: case 0x4d: case 0x4e: case 0x4f:
        c->r[op & 7] = incdec(c, c->r[op & 7], 1, 1);
        break;
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x55: case 0x56: case 0x57:
        push(c, c->r[op & 7]);
        break;
    case 0x54:                                  /* PUSH SP stores the new SP */
        c->r[SP] -= 2;
        wr16(c, SS, c->r[SP], c->r[SP]);
        break;
    case 0x58: case 0x59: case 0x5a: case 0x5b:
    case 0x5c: case 0x5d: case 0x5e: case 0x5f:
        a = pop(c);
        c->r[op & 7] = a;
        break;

    case 0x60:                                  /* PUSHA (PUSH R) */
        a = c->r[SP];
        for (i = 0; i < 8; i++) {
            push(c, i == SP ? a : c->r[i]);
        }
        break;
    case 0x61:                                  /* POPA (POP R) */
        for (i = 7; i >= 0; i--) {
            a = pop(c);
            if (i != SP) {
                c->r[i] = a;
            }
        }
        break;
    case 0x62:                                  /* BOUND (CHKIND) */
        modrm(c);
        if (c->ea_reg) {
            say(c, "CHKIND with a register operand");
            break;
        }
        a = rd16(c, c->ea_seg, c->ea_off);
        b = rd16(c, c->ea_seg, (uint16_t)(c->ea_off + 2));
        if ((int16_t)c->r[REGF] < (int16_t)a ||
            (int16_t)c->r[REGF] > (int16_t)b) {
            do_int(c, 5);
        }
        break;
    case 0x68:
        push(c, fetch16(c));
        break;
    case 0x6a:
        push(c, (int8_t)fetch8(c));
        break;
    case 0x69:
    case 0x6b: {                                /* IMUL r16,rm16,imm */
        int32_t r;
        modrm(c);
        a = get_rm16(c);
        b = (op == 0x69) ? fetch16(c) : (uint16_t)(int8_t)fetch8(c);
        r = (int32_t)(int16_t)a * (int16_t)b;
        c->r[REGF] = r & 0xffff;
        setf(c, CF | OF, r != (int16_t)r);
        c->cyc += 24;
        break;
    }
    case 0x6c: case 0x6d: case 0x6e: case 0x6f:
        str_op(c, op);
        break;

    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7a: case 0x7b:
    case 0x7c: case 0x7d: case 0x7e: case 0x7f:
        b8 = fetch8(c);
        if (cond(c, op & 0x0f)) {
            c->ip += (int8_t)b8;
            c->cyc += 6;
        }
        break;

    case 0x80:
    case 0x82:
        modrm(c);
        a = get_rm8(c);
        b = fetch8(c);
        a = alu(c, REGF, a, b, 0);
        if (REGF != 7) {
            set_rm8(c, a);
        }
        break;
    case 0x81:
    case 0x83:
        modrm(c);
        a = get_rm16(c);
        b = (op == 0x81) ? fetch16(c) : (uint16_t)(int8_t)fetch8(c);
        a = alu(c, REGF, a, b, 1);
        if (REGF != 7) {
            set_rm16(c, a);
        }
        break;
    case 0x84:
        modrm(c);
        alu(c, 4, get_rm8(c), getr8(c, REGF), 0);
        break;
    case 0x85:
        modrm(c);
        alu(c, 4, get_rm16(c), c->r[REGF], 1);
        break;
    case 0x86:
        modrm(c);
        a = get_rm8(c);
        set_rm8(c, getr8(c, REGF));
        setr8(c, REGF, a);
        break;
    case 0x87:
        modrm(c);
        a = get_rm16(c);
        set_rm16(c, c->r[REGF]);
        c->r[REGF] = a;
        break;
    case 0x88:
        modrm(c);
        set_rm8(c, getr8(c, REGF));
        break;
    case 0x89:
        modrm(c);
        set_rm16(c, c->r[REGF]);
        break;
    case 0x8a:
        modrm(c);
        setr8(c, REGF, get_rm8(c));
        break;
    case 0x8b:
        modrm(c);
        c->r[REGF] = get_rm16(c);
        break;
    case 0x8c:
        modrm(c);
        set_rm16(c, c->s[REGF & 3]);
        break;
    case 0x8d:                                  /* LEA */
        modrm(c);
        if (c->ea_reg) {
            say(c, "LEA with a register operand");
        } else {
            c->r[REGF] = c->ea_off;
        }
        break;
    case 0x8e:
        modrm(c);
        c->s[REGF & 3] = get_rm16(c);
        if ((REGF & 3) == SS) {
            c->inhibit = 1;
        }
        break;
    case 0x8f:                                  /* POP rm16 */
        modrm(c);
        a = pop(c);
        set_rm16(c, a);
        break;

    case 0x90:
        break;
    case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97:
        a = c->r[AX];
        c->r[AX] = c->r[op & 7];
        c->r[op & 7] = a;
        break;
    case 0x98:
        c->r[AX] = (uint16_t)(int8_t)(c->r[AX] & 0xff);
        break;
    case 0x99:
        c->r[DX] = (c->r[AX] & 0x8000) ? 0xffff : 0;
        break;
    case 0x9a:                                  /* CALL far */
        off = fetch16(c);
        seg = fetch16(c);
        push(c, c->s[CS]);
        push(c, c->ip);
        c->s[CS] = seg;
        c->ip = off;
        break;
    case 0x9b: /* POLL (WAIT): POLL pin not used */
        break;
    case 0x9c:
        push(c, c->flags | FLAGS_FIXED);
        break;
    case 0x9d:
        c->flags = pop(c) & FLAGS_MASK;
        break;
    case 0x9e:
        c->flags = (c->flags & 0xff00) | ((c->r[AX] >> 8) & 0xd5);
        break;
    case 0x9f:
        setr8(c, 4, (c->flags & 0xd5) | 0x02);
        break;

    case 0xa0:
        setr8(c, 0, rd8(c, c->seg_ovr >= 0 ? c->seg_ovr : DS, fetch16(c)));
        break;
    case 0xa1:
        c->r[AX] = rd16(c, c->seg_ovr >= 0 ? c->seg_ovr : DS, fetch16(c));
        break;
    case 0xa2:
        wr8(c, c->seg_ovr >= 0 ? c->seg_ovr : DS, fetch16(c), c->r[AX] & 0xff);
        break;
    case 0xa3:
        wr16(c, c->seg_ovr >= 0 ? c->seg_ovr : DS, fetch16(c), c->r[AX]);
        break;
    case 0xa4: case 0xa5: case 0xa6: case 0xa7:
    case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
        str_op(c, op);
        break;
    case 0xa8:
        alu(c, 4, c->r[AX] & 0xff, fetch8(c), 0);
        break;
    case 0xa9:
        alu(c, 4, c->r[AX], fetch16(c), 1);
        break;

    case 0xb0: case 0xb1: case 0xb2: case 0xb3:
    case 0xb4: case 0xb5: case 0xb6: case 0xb7:
        setr8(c, op & 7, fetch8(c));
        break;
    case 0xb8: case 0xb9: case 0xba: case 0xbb:
    case 0xbc: case 0xbd: case 0xbe: case 0xbf:
        c->r[op & 7] = fetch16(c);
        break;

    case 0xc0:
    case 0xc1:
        w = op & 1;
        modrm(c);
        a = get_rm(c, w);
        b8 = fetch8(c);
        set_rm(c, w, shift(c, REGF, a, b8, w));
        break;
    case 0xc2:
        a = fetch16(c);
        c->ip = pop(c);
        c->r[SP] += a;
        break;
    case 0xc3:
        c->ip = pop(c);
        break;
    case 0xc4:
    case 0xc5:                                  /* LES, LDS */
        modrm(c);
        if (c->ea_reg) {
            say(c, "LES/LDS with a register operand");
            break;
        }
        c->r[REGF] = rd16(c, c->ea_seg, c->ea_off);
        c->s[op == 0xc4 ? ES : DS] = rd16(c, c->ea_seg,
                                          (uint16_t)(c->ea_off + 2));
        break;
    case 0xc6:
        modrm(c);
        set_rm8(c, fetch8(c));
        break;
    case 0xc7:
        modrm(c);
        set_rm16(c, fetch16(c));
        break;
    case 0xc8: {                                /* ENTER (PREPARE) */
        uint16_t size = fetch16(c);
        uint8_t level = fetch8(c) & 0x1f;
        uint16_t frame;
        push(c, c->r[BP]);
        frame = c->r[SP];
        if (level > 0) {
            for (i = 1; i < level; i++) {
                c->r[BP] -= 2;
                push(c, rd16(c, SS, c->r[BP]));
            }
            push(c, frame);
        }
        c->r[BP] = frame;
        c->r[SP] -= size;
        break;
    }
    case 0xc9:                                  /* LEAVE (DISPOSE) */
        c->r[SP] = c->r[BP];
        c->r[BP] = pop(c);
        break;
    case 0xca:
        a = fetch16(c);
        c->ip = pop(c);
        c->s[CS] = pop(c);
        c->r[SP] += a;
        break;
    case 0xcb:
        c->ip = pop(c);
        c->s[CS] = pop(c);
        break;
    case 0xcc:
        do_int(c, 3);
        break;
    case 0xcd:
        b8 = fetch8(c);
        do_int(c, b8);
        break;
    case 0xce:
        if (c->flags & OF) {
            do_int(c, 4);
        }
        break;
    case 0xcf:                                  /* IRET (RETI) */
        c->ip = pop(c);
        c->s[CS] = pop(c);
        c->flags = pop(c) & FLAGS_MASK;
        break;

    case 0xd0: case 0xd1: case 0xd2: case 0xd3:
        w = op & 1;
        modrm(c);
        a = get_rm(c, w);
        set_rm(c, w, shift(c, REGF, a, (op & 2) ? (c->r[CX] & 0xff) : 1, w));
        break;
    case 0xd4:                                  /* AAM: always base 10 on NEC */
        fetch8(c);
        a = c->r[AX] & 0xff;
        c->r[AX] = ((a / 10) << 8) | (a % 10);
        szp(c, c->r[AX], 1);
        c->cyc += 15;
        break;
    case 0xd5:                                  /* AAD: always base 10 on NEC */
        fetch8(c);
        a = ((c->r[AX] >> 8) * 10 + (c->r[AX] & 0xff)) & 0xff;
        c->r[AX] = a;
        szp(c, a, 0);
        c->cyc += 7;
        break;
    case 0xd6: /* SETALC */
        setr8(c, 0, (c->flags & CF) ? 0xff : 0x00);
        break;
    case 0xd7:                                  /* XLAT (TRANS) */
        setr8(c, 0, rd8(c, c->seg_ovr >= 0 ? c->seg_ovr : DS,
                        (uint16_t)(c->r[BX] + (c->r[AX] & 0xff))));
        break;
    case 0xd8: case 0xd9: case 0xda: case 0xdb:
    case 0xdc: case 0xdd: case 0xde: case 0xdf:
        modrm(c);                               /* FPO1: no FPU */
        break;

    case 0xe0:                                  /* LOOPNZ */
    case 0xe1:                                  /* LOOPZ */
    case 0xe2:                                  /* LOOP */
        b8 = fetch8(c);
        c->r[CX]--;
        if (c->r[CX] &&
            (op == 0xe2 || (op == 0xe1 && (c->flags & ZF)) ||
             (op == 0xe0 && !(c->flags & ZF)))) {
            c->ip += (int8_t)b8;
            c->cyc += 4;
        }
        break;
    case 0xe3:                                  /* JCXZ */
        b8 = fetch8(c);
        if (!c->r[CX]) {
            c->ip += (int8_t)b8;
        }
        break;
    case 0xe4:
        b8 = fetch8(c);
        setr8(c, 0, in8(c, b8));
        break;
    case 0xe5:
        b8 = fetch8(c);
        c->r[AX] = in16(c, b8);
        break;
    case 0xe6:
        b8 = fetch8(c);
        out8(c, b8, c->r[AX] & 0xff);
        break;
    case 0xe7:
        b8 = fetch8(c);
        out16(c, b8, c->r[AX]);
        break;
    case 0xe8:
        a = fetch16(c);
        push(c, c->ip);
        c->ip += a;
        break;
    case 0xe9:
        a = fetch16(c);
        c->ip += a;
        break;
    case 0xea:
        off = fetch16(c);
        seg = fetch16(c);
        c->s[CS] = seg;
        c->ip = off;
        break;
    case 0xeb:
        b8 = fetch8(c);
        c->ip += (int8_t)b8;
        break;
    case 0xec:
        setr8(c, 0, in8(c, c->r[DX]));
        break;
    case 0xed:
        c->r[AX] = in16(c, c->r[DX]);
        break;
    case 0xee:
        out8(c, c->r[DX], c->r[AX] & 0xff);
        break;
    case 0xef:
        out16(c, c->r[DX], c->r[AX]);
        break;

    case 0xf4:
        c->halted = 1;
        break;
    case 0xf5:
        c->flags ^= CF;
        break;
    case 0xf6:
        group3(c, 0);
        break;
    case 0xf7:
        group3(c, 1);
        break;
    case 0xf8:
        c->flags &= ~CF;
        break;
    case 0xf9:
        c->flags |= CF;
        break;
    case 0xfa:
        c->flags &= ~IF;
        break;
    case 0xfb:
        if (!(c->flags & IF)) {
            c->inhibit = 1;
        }
        c->flags |= IF;
        break;
    case 0xfc:
        c->flags &= ~DF;
        break;
    case 0xfd:
        c->flags |= DF;
        break;

    case 0xfe:
        modrm(c);
        a = get_rm8(c);
        if (REGF == 0 || REGF == 1) {
            set_rm8(c, incdec(c, a, REGF, 0));
        } else {
            say(c, "undefined opcode fe /%d", REGF);
        }
        break;
    case 0xff:
        modrm(c);
        switch (REGF) {
        case 0:
        case 1:
            set_rm16(c, incdec(c, get_rm16(c), REGF, 1));
            break;
        case 2:                                 /* CALL near indirect */
            a = get_rm16(c);
            push(c, c->ip);
            c->ip = a;
            break;
        case 3:                                 /* CALL far indirect */
            off = rd16(c, c->ea_seg, c->ea_off);
            seg = rd16(c, c->ea_seg, (uint16_t)(c->ea_off + 2));
            push(c, c->s[CS]);
            push(c, c->ip);
            c->s[CS] = seg;
            c->ip = off;
            break;
        case 4:                                 /* JMP near indirect */
            c->ip = get_rm16(c);
            break;
        case 5:                                 /* JMP far indirect */
            off = rd16(c, c->ea_seg, c->ea_off);
            seg = rd16(c, c->ea_seg, (uint16_t)(c->ea_off + 2));
            c->s[CS] = seg;
            c->ip = off;
            break;
        case 6:
            push(c, get_rm16(c));
            break;
        default:
            say(c, "undefined opcode ff /7");
            break;
        }
        break;

    default:
        /* 0x63, 0x66, 0x67, 0xf1 and anything missed above */
        say(c, "invalid opcode %02x", op);
        break;
    }
}

/* ---- public interface -------------------------------------------------- */

void v30_init(v30 *c, const v30_bus *bus)
{
    memset(c, 0, sizeof(*c));
    c->bus = *bus;
    v30_reset(c);
}

void v30_reset(v30 *c)
{
    memset(c->r, 0, sizeof(c->r));
    memset(c->s, 0, sizeof(c->s));
    c->s[CS] = 0xffff;
    c->ip = 0;
    c->flags = 0;
    c->halted = 0;
    c->inhibit = 0;
    c->nmi_pending = 0;
    c->stop = 0;
}

void v30_set_irq(v30 *c, int level)
{
    c->irq = level;
}

void v30_nmi(v30 *c)
{
    c->nmi_pending = 1;
}

uint16_t v30_flags(const v30 *c)
{
    return c->flags | FLAGS_FIXED;
}

int v30_step(v30 *c)
{
    int tf;

    c->cyc = 0;
    if (c->inhibit) {
        c->inhibit = 0;
    } else if (c->nmi_pending) {
        c->nmi_pending = 0;
        c->op_cs = c->s[CS];
        c->op_ip = c->ip;
        do_int(c, 2);
        c->cycles += c->cyc;
        return c->cyc;
    } else if (c->irq && (c->flags & IF)) {
        int vec;
        c->op_cs = c->s[CS];
        c->op_ip = c->ip;
        vec = c->bus.irq_ack(c->bus.opaque);
        c->halted = 0;
        if (vec >= 0) {
            do_int(c, vec & 0xff);
            c->cycles += c->cyc;
            return c->cyc;
        }
    }
    if (c->halted) {
        c->cycles += 4;
        return 4;
    }

    c->op_cs = c->s[CS];
    c->op_ip = c->ip;
    c->seg_ovr = -1;
    c->rep = 0;
    tf = c->flags & TF;
    exec(c);
    if (tf && (c->flags & TF)) {
        do_int(c, 1);
    }
    c->insns++;
    c->cyc += 2;
    c->cycles += c->cyc;
    return c->cyc;
}
