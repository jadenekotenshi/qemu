/*
 * Intel i860XR interpreter
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (C) 1995-present Jason Eckhardt (jle@rice.edu)
 *
 * Derived from the i860 emulator in MAME (src/devices/cpu/i860), which is
 * under the BSD-3-Clause license: the instruction decoding and what the
 * instructions do come from there. For the NeXTdimension it was reworked
 * in C, with what MAME leaves out or has wrong:
 *
 * - dual-instruction mode, big-endian data, and CS8 mode, in which the
 *   processor boots from an 8-bit ROM;
 * - delay slots as a state of the processor and not as a recursive call,
 *   so that a dual pair can be in one, and DIM and DS across traps;
 * - a TLB that ITI and DTB changes flush;
 * - the INT pin as a level that EPSR shows with interrupts masked as well;
 * - loads and stores that can be restarted: a fault leaves everything as it
 *   was but a base register with autoincrement, which the trap handler
 *   takes back, as NeXT's does;
 * - intovr, lock, unlock, [p]fix, pftrunc, the overflow flag of adds, the
 *   adder's operands in dual operations of mixed precision;
 * - QEMU's softfloat instead of the host's floating point.
 *
 * The caches are not modelled: memory is always coherent, and flush does
 * nothing. Floating-point operations never trap (FSR.FTE): they give the
 * IEEE result instead. Every instruction, or dual pair, takes one clock.
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "fpu/softfloat.h"
#include "i860.h"

#define PIN_INT     1
#define PIN_KICK    2

/* TLB tags: a page address and these; bits 0 to 3 catch misalignment */
#define TAG_VALID   0x10u
#define TAG_USER    0x20u
#define TAG_DEBUG   0x40u   /* PSR.BR or BW: no access takes the short way */

#define ISRC1(insn)     (((insn) >> 11) & 0x1f)
#define ISRC2(insn)     (((insn) >> 21) & 0x1f)
#define IDEST(insn)     (((insn) >> 16) & 0x1f)
#define IMM16(insn)     ((uint32_t)(int32_t)(int16_t)(insn))

/* Floating-point instruction bits */
#define FP_R            0x080u  /* double result */
#define FP_S            0x100u  /* double source */
#define FP_D            0x200u  /* dual-instruction mode */
#define FP_P            0x400u  /* pipelined */

#define OP_FP           0x12
#define OP_SHRD         0x2c

/* What an instruction does to the program counter */
enum {
    JUMP_NONE,
    JUMP_NOW,       /* to jump_target */
    JUMP_DELAYED,   /* to jump_target after the next instruction */
    JUMP_SKIP,      /* over the next instruction */
};

/* ---- state ---- */

static void i860_flush_tlb(I860State *s)
{
    for (int i = 0; i < I860_TLB_SIZE; i++) {
        s->tlb[i].rtag = 0;
        s->tlb[i].wtag = 0;
    }
    s->code_tag = 0;
}

static void i860_update_mode(I860State *s)
{
    uint32_t psr = s->cr[I860_CR_PSR];

    s->tag_mode = TAG_VALID | (psr & I860_PSR_U ? TAG_USER : 0) |
                  (psr & (I860_PSR_BR | I860_PSR_BW) ? TAG_DEBUG : 0);
}

static void i860_update_fp(I860State *s)
{
    static const FloatRoundMode rm[4] = {
        float_round_nearest_even, float_round_down,
        float_round_up, float_round_to_zero,
    };
    uint32_t fsr = s->cr[I860_CR_FSR];

    set_float_rounding_mode(rm[(fsr & I860_FSR_RM) >> 2], &s->fp);
    set_flush_to_zero(fsr & I860_FSR_FZ, &s->fp);
    set_flush_inputs_to_zero(fsr & I860_FSR_FZ, &s->fp);
}

void i860_post_load(I860State *s)
{
    i860_flush_tlb(s);
    i860_update_mode(s);
    i860_update_fp(s);
    s->loop_count = 0;
}

void i860_init(I860State *s, const I860BusOps *ops, void *opaque)
{
    memset(s, 0, sizeof(*s));
    s->ops = ops;
    s->opaque = opaque;
    set_float_detect_tininess(float_tininess_after_rounding, &s->fp);
    set_float_2nan_prop_rule(float_2nan_prop_s_ab, &s->fp);
    set_float_default_nan_pattern(0b01000000, &s->fp);
    /* nobody looks at the flags, and with inexact set softfloat is faster */
    set_float_exception_flags(float_flag_inexact, &s->fp);
    i860_reset(s, false);
}

void i860_reset(I860State *s, bool cs8)
{
    memset(s->r, 0, sizeof(s->r));
    memset(s->f, 0, sizeof(s->f));
    memset(s->a, 0, sizeof(s->a));
    memset(s->m, 0, sizeof(s->m));
    memset(s->l, 0, sizeof(s->l));
    memset(&s->g, 0, sizeof(s->g));
    s->kr = s->ki = s->t = s->merge = 0;
    s->cr[I860_CR_FIR] = 0;
    s->cr[I860_CR_PSR] = 0;
    s->cr[I860_CR_DIRBASE] = cs8 ? I860_DIRBASE_CS8 : 0;
    s->cr[I860_CR_DB] = 0;
    s->cr[I860_CR_FSR] = 0;
    /* an i860XR (type 1) of stepping D0 (7) with 8 kB of data cache */
    s->cr[I860_CR_EPSR] = 0x00040701;
    s->pc = I860_TRAP_VECTOR;
    s->cs8_line = 0;
    s->dim = false;
    s->ds = false;
    s->delay = false;
    s->delay_bla = false;
    s->delay_lcc = false;
    s->delay_rte = false;
    s->fir_trap = false;
    s->locked = false;
    s->trap = 0;
    s->spinning = false;
    i860_post_load(s);
}

void i860_set_irq(I860State *s, bool level)
{
    if (level) {
        qatomic_or(&s->pins, PIN_INT);
    } else {
        qatomic_and(&s->pins, ~PIN_INT);
    }
}

void i860_kick(I860State *s)
{
    qatomic_or(&s->pins, PIN_KICK);
}

void i860_unkick(I860State *s)
{
    qatomic_and(&s->pins, ~PIN_KICK);
}

static inline void i860_set_cc(I860State *s, bool cc)
{
    s->cr[I860_CR_PSR] = (s->cr[I860_CR_PSR] & ~I860_PSR_CC) |
                         (cc ? I860_PSR_CC : 0);
}

static inline void i860_set_of(I860State *s, bool of)
{
    s->cr[I860_CR_EPSR] = (s->cr[I860_CR_EPSR] & ~I860_EPSR_OF) |
                          (of ? I860_EPSR_OF : 0);
}

static inline void i860_set_r(I860State *s, unsigned n, uint32_t val)
{
    s->r[n] = val;
    s->r[0] = 0;
}

static inline uint64_t i860_get_f(I860State *s, unsigned n, bool dbl)
{
    if (dbl) {
        return ((uint64_t)s->f[n | 1] << 32) | s->f[n & ~1];
    }
    return s->f[n];
}

static inline void i860_set_f(I860State *s, unsigned n, uint64_t val, bool dbl)
{
    if (dbl) {
        s->f[n & ~1] = val;
        s->f[n | 1] = val >> 32;
    } else {
        s->f[n] = val;
    }
    s->f[0] = 0;
    s->f[1] = 0;
}

static inline void i860_set_fsr(I860State *s, uint32_t bit, bool val)
{
    s->cr[I860_CR_FSR] = (s->cr[I860_CR_FSR] & ~bit) | (val ? bit : 0);
}

static inline bool i860_be(I860State *s)
{
    return s->cr[I860_CR_EPSR] & I860_EPSR_BE;
}

/* ---- memory ---- */

/* The page tables are little-endian whatever EPSR.BE says */
static uint32_t i860_pte_read(I860State *s, uint32_t addr)
{
    uint8_t *dirty;
    uint8_t *host = s->ops->map(s->opaque, addr & I860_PAGE_MASK, &dirty);

    addr ^= 4;
    if (host) {
        return ldl_be_p(host + (addr & ~I860_PAGE_MASK));
    }
    return s->ops->read(s->opaque, addr, 4);
}

static void i860_pte_write(I860State *s, uint32_t addr, uint32_t val)
{
    uint8_t *dirty;
    uint8_t *host = s->ops->map(s->opaque, addr & I860_PAGE_MASK, &dirty);

    addr ^= 4;
    if (host) {
        stl_be_p(host + (addr & ~I860_PAGE_MASK), val);
        if (dirty) {
            qatomic_set(dirty, 1);
        }
    } else {
        s->ops->write(s->opaque, addr, val, 4);
    }
}

enum { PTE_P = 1, PTE_W = 2, PTE_U = 4, PTE_A = 0x20, PTE_D = 0x40 };

/* The physical address, or a trap in s->trap */
static uint32_t i860_translate(I860State *s, uint32_t va, bool write,
                               uint32_t trap)
{
    bool user = s->cr[I860_CR_PSR] & I860_PSR_U;
    bool wp = user || (s->cr[I860_CR_EPSR] & I860_EPSR_WP);
    uint32_t pde_addr, pte_addr, pde, pte;

    if (!(s->cr[I860_CR_DIRBASE] & I860_DIRBASE_ATE)) {
        return va;
    }

    pde_addr = (s->cr[I860_CR_DIRBASE] & I860_PAGE_MASK) |
               ((va >> 20) & 0xffc);
    pde = i860_pte_read(s, pde_addr);
    if (!(pde & PTE_P) || (user && !(pde & PTE_U)) ||
        (write && wp && !(pde & PTE_W))) {
        s->trap |= trap;
        return 0;
    }

    pte_addr = (pde & I860_PAGE_MASK) | ((va >> 10) & 0xffc);
    pte = i860_pte_read(s, pte_addr);
    if (!(pte & PTE_P) || (user && !(pte & PTE_U)) ||
        (write && wp && !(pte & PTE_W))) {
        s->trap |= trap;
        return 0;
    }

    if (!(pde & PTE_A)) {
        i860_pte_write(s, pde_addr, pde | PTE_A);
    }
    if (!(pte & PTE_A)) {
        i860_pte_write(s, pte_addr, pte | PTE_A);
    }
    /* software keeps the dirty bit */
    if (write && !(pte & PTE_D)) {
        s->trap |= trap;
        return 0;
    }
    return (pte & I860_PAGE_MASK) | (va & ~I860_PAGE_MASK);
}

/*
 * The long way to a data access: the host address, or NULL with *pa set
 * for a device, or NULL and s->trap set.
 */
static uint8_t *i860_data_slow(I860State *s, uint32_t va, unsigned size,
                               bool write, uint32_t *pa)
{
    uint32_t psr = s->cr[I860_CR_PSR];
    I860TLBEntry *e = &s->tlb[(va >> I860_PAGE_BITS) % I860_TLB_SIZE];
    uint32_t tag = (va & I860_PAGE_MASK) | s->tag_mode;
    uint8_t *host, *dirty = NULL;

    if (va & (size - 1)) {
        s->trap |= I860_PSR_DAT;
        return NULL;
    }
    if ((psr & (write ? I860_PSR_BW : I860_PSR_BR)) &&
        (va & ~(size - 1)) == s->cr[I860_CR_DB]) {
        s->trap |= I860_PSR_DAT;
        return NULL;
    }

    *pa = i860_translate(s, va, write, I860_PSR_DAT);
    if (s->trap) {
        return NULL;
    }
    host = s->ops->map(s->opaque, *pa & I860_PAGE_MASK, &dirty);
    if (!host) {
        return NULL;
    }
    if (e->host != host || (e->rtag != tag && e->wtag != tag)) {
        e->rtag = 0;
        e->wtag = 0;
        e->host = host;
        e->dirty = dirty;
    }
    /* what can be written can be read */
    if (!(s->tag_mode & TAG_DEBUG)) {
        e->rtag = tag;
        if (write) {
            e->wtag = tag;
        }
    }
    if (write && dirty) {
        qatomic_set(dirty, 1);
    }
    return host + (va & ~I860_PAGE_MASK);
}

static inline uint8_t *i860_data_read(I860State *s, uint32_t va,
                                      unsigned size, uint32_t *pa)
{
    I860TLBEntry *e = &s->tlb[(va >> I860_PAGE_BITS) % I860_TLB_SIZE];

    if (likely(e->rtag ==
               ((va & (I860_PAGE_MASK | (size - 1))) | s->tag_mode))) {
        return e->host + (va & ~I860_PAGE_MASK);
    }
    return i860_data_slow(s, va, size, false, pa);
}

static inline uint8_t *i860_data_write(I860State *s, uint32_t va,
                                       unsigned size, uint32_t *pa)
{
    I860TLBEntry *e = &s->tlb[(va >> I860_PAGE_BITS) % I860_TLB_SIZE];

    s->touched = true;
    if (likely(e->wtag ==
               ((va & (I860_PAGE_MASK | (size - 1))) | s->tag_mode))) {
        if (e->dirty) {
            qatomic_set(e->dirty, 1);
        }
        return e->host + (va & ~I860_PAGE_MASK);
    }
    return i860_data_slow(s, va, size, true, pa);
}

/* In little-endian mode, small data is at the other end of the 64 bits */
static inline uintptr_t i860_lane(I860State *s, uintptr_t addr, unsigned size)
{
    return i860_be(s) ? addr : addr ^ (8 - size);
}

/*
 * Integer loads and stores also pass messages to and from the host
 * computer's processor: they are acquires and releases.
 */
static uint32_t i860_load(I860State *s, uint32_t va, unsigned size)
{
    uint32_t pa;
    uint8_t *p = i860_data_read(s, va, size, &pa);

    if (likely(p)) {
        p = (uint8_t *)i860_lane(s, (uintptr_t)p, size);
        switch (size) {
        case 1:
            return qatomic_load_acquire(p);
        case 2:
            return be16_to_cpu(qatomic_load_acquire((uint16_t *)p));
        default:
            return be32_to_cpu(qatomic_load_acquire((uint32_t *)p));
        }
    }
    if (s->trap) {
        return 0;
    }
    return s->ops->read(s->opaque, i860_lane(s, pa, size), size);
}

static void i860_store(I860State *s, uint32_t va, uint32_t val, unsigned size)
{
    uint32_t pa;
    uint8_t *p = i860_data_write(s, va, size, &pa);

    if (likely(p)) {
        p = (uint8_t *)i860_lane(s, (uintptr_t)p, size);
        switch (size) {
        case 1:
            qatomic_store_release(p, (uint8_t)val);
            break;
        case 2:
            qatomic_store_release((uint16_t *)p, cpu_to_be16(val));
            break;
        default:
            qatomic_store_release((uint32_t *)p, cpu_to_be32(val));
            break;
        }
        return;
    }
    if (!s->trap) {
        s->ops->write(s->opaque, i860_lane(s, pa, size), val, size);
    }
}

/* 64 bits are the same in both byte orders: the lanes do not move */
static uint64_t i860_load64(I860State *s, uint32_t va, unsigned align)
{
    uint32_t pa;
    uint8_t *p = i860_data_read(s, va, align, &pa);

    if (likely(p)) {
        return ldq_be_p(p);
    }
    if (s->trap) {
        return 0;
    }
    return ((uint64_t)s->ops->read(s->opaque, pa, 4) << 32) |
           s->ops->read(s->opaque, pa + 4, 4);
}

/* Store the bytes of val that are set in mask */
static void i860_store64(I860State *s, uint32_t va, uint64_t val,
                         uint64_t mask, unsigned align)
{
    uint32_t pa;
    uint8_t *p = i860_data_write(s, va, align, &pa);

    if (likely(p)) {
        if (mask == UINT64_MAX) {
            stq_be_p(p, val);
        } else {
            for (int i = 0; i < 8; i++) {
                if ((mask >> (56 - 8 * i)) & 0xff) {
                    p[i] = val >> (56 - 8 * i);
                }
            }
        }
        return;
    }
    if (s->trap) {
        return;
    }
    if (mask == UINT64_MAX) {
        s->ops->write(s->opaque, pa, val >> 32, 4);
        s->ops->write(s->opaque, pa + 4, val, 4);
        return;
    }
    for (int i = 0; i < 8; i++) {
        if ((mask >> (56 - 8 * i)) & 0xff) {
            s->ops->write(s->opaque, pa + i, (val >> (56 - 8 * i)) & 0xff, 1);
        }
    }
}

/* Instructions are little-endian whatever EPSR.BE says */
static uint32_t i860_fetch_slow(I860State *s, uint32_t va)
{
    uint32_t pa;
    uint8_t *dirty;

    pa = i860_translate(s, va, false, I860_PSR_IAT);
    if (s->trap) {
        return 0;
    }
    if ((va & ~31) + 1 != s->cs8_line) {
        s->cs8_line = 0;
    }
    if ((s->cr[I860_CR_DIRBASE] & I860_DIRBASE_CS8) || s->cs8_line) {
        uint32_t insn = 0;

        for (int i = 0; i < 4; i++) {
            insn |= (uint32_t)s->ops->fetch8(s->opaque, pa + i) << (8 * i);
        }
        return insn;
    }
    s->code_host = s->ops->map(s->opaque, pa & I860_PAGE_MASK, &dirty);
    if (!s->code_host) {
        s->code_tag = 0;
        return s->ops->read(s->opaque, pa ^ 4, 4);
    }
    s->code_tag = (va & I860_PAGE_MASK) | (s->tag_mode & ~TAG_DEBUG);
    return ldl_be_p(s->code_host + ((va & ~I860_PAGE_MASK) ^ 4));
}

static inline uint32_t i860_fetch(I860State *s, uint32_t va)
{
    if (likely(s->code_tag ==
               ((va & I860_PAGE_MASK) | (s->tag_mode & ~TAG_DEBUG)))) {
        return ldl_be_p(s->code_host + ((va & ~I860_PAGE_MASK) ^ 4));
    }
    return i860_fetch_slow(s, va);
}

/* ---- floating-point unit ---- */

static uint64_t i860_convert(I860State *s, uint64_t val, bool from, bool to)
{
    if (from == to) {
        return val;
    }
    return to ? float64_val(float32_to_float64(make_float32(val), &s->fp)) :
                float32_val(float64_to_float32(make_float64(val), &s->fp));
}

enum { FPU_ADD, FPU_SUB, FPU_MUL };

/* Operands of precision sp, a result of precision rp */
static uint64_t i860_arith(I860State *s, int op, uint64_t a, uint64_t b,
                           bool sp, bool rp)
{
    float64 r;

    if (!sp && !rp) {
        float32 x = make_float32(a), y = make_float32(b);

        switch (op) {
        case FPU_ADD:
            return float32_val(float32_add(x, y, &s->fp));
        case FPU_SUB:
            return float32_val(float32_sub(x, y, &s->fp));
        default:
            return float32_val(float32_mul(x, y, &s->fp));
        }
    }
    a = i860_convert(s, a, sp, true);
    b = i860_convert(s, b, sp, true);
    switch (op) {
    case FPU_ADD:
        r = float64_add(make_float64(a), make_float64(b), &s->fp);
        break;
    case FPU_SUB:
        r = float64_sub(make_float64(a), make_float64(b), &s->fp);
        break;
    default:
        r = float64_mul(make_float64(a), make_float64(b), &s->fp);
        break;
    }
    return i860_convert(s, float64_val(r), true, rp);
}

/* Push a result into a pipeline: FSR shows the precision of what is last */
static void i860_push_a(I860State *s, uint64_t val, bool prec)
{
    s->a[2] = s->a[1];
    s->a[1] = s->a[0];
    s->a[0] = (I860Stage) { val, prec };
    i860_set_fsr(s, I860_FSR_ARP, s->a[2].prec);
}

/* The multiplier has three stages, but two for double sources */
static void i860_push_m(I860State *s, uint64_t val, bool prec, int stages)
{
    s->m[2] = s->m[1];
    s->m[1] = s->m[0];
    s->m[0] = (I860Stage) { val, prec };
    i860_set_fsr(s, I860_FSR_MRP, s->m[stages - 1].prec);
}

static void i860_push_g(I860State *s, uint64_t val, bool prec)
{
    s->g = (I860Stage) { val, prec };
    i860_set_fsr(s, I860_FSR_IRP, prec);
}

/*
 * In a pipelined operation the destination gets the last stage's result
 * before the sources are read: an operand that is also the destination is
 * that result, as the processor's bypass has it.
 */
static void i860_retire(I860State *s, unsigned fdest, const I860Stage *st)
{
    i860_set_f(s, fdest, st->val, st->prec);
}

static void i860_unknown(I860State *s, uint32_t insn)
{
    qemu_log_mask(LOG_GUEST_ERROR,
                  "i860: unknown instruction %08x at %08x\n", insn, s->pc);
}

/* [p]fadd, [p]fsub */
static void i860_fadd(I860State *s, uint32_t insn)
{
    unsigned src1 = ISRC1(insn), src2 = ISRC2(insn), dest = IDEST(insn);
    bool sp = insn & FP_S, rp = insn & FP_R;
    int op = insn & 1 ? FPU_SUB : FPU_ADD;
    uint64_t r;

    if (insn & FP_P) {
        i860_retire(s, dest, &s->a[2]);
    }
    r = i860_arith(s, op, i860_get_f(s, src1, sp), i860_get_f(s, src2, sp),
                   sp, rp);
    if (insn & FP_P) {
        i860_push_a(s, r, rp);
    } else {
        i860_set_f(s, dest, r, rp);
    }
}

/* [p]fmul, and pfmul3.dd, which has three stages */
static void i860_fmul(I860State *s, uint32_t insn)
{
    unsigned src1 = ISRC1(insn), src2 = ISRC2(insn), dest = IDEST(insn);
    bool sp = insn & FP_S, rp = insn & FP_R;
    int stages = sp && !(insn & 4) ? 2 : 3;
    uint64_t r;

    if (insn & FP_P) {
        i860_retire(s, dest, &s->m[stages - 1]);
    }
    r = i860_arith(s, FPU_MUL, i860_get_f(s, src1, sp),
                   i860_get_f(s, src2, sp), sp, rp);
    if (insn & FP_P) {
        i860_push_m(s, r, rp, stages);
    } else {
        i860_set_f(s, dest, r, rp);
    }
}

/* fmlow.dd: the low 53 bits of the product of the mantissas */
static void i860_fmlow(I860State *s, uint32_t insn)
{
    uint64_t a = i860_get_f(s, ISRC1(insn), true);
    uint64_t b = i860_get_f(s, ISRC2(insn), true);
    uint64_t r = (a * b) & 0x001fffffffffffffull;

    r |= (a ^ b) & 0x8000000000000000ull;
    i860_set_f(s, IDEST(insn), r, true);
}

/*
 * frcp and frsqr: approximations for a Newton-Raphson iteration, good to
 * 7 bits, made here from operands and results of 8 bits
 */
static void i860_frcp(I860State *s, uint32_t insn, bool sqr)
{
    bool sp = insn & FP_S, rp = insn & FP_R;
    uint64_t v = i860_convert(s, i860_get_f(s, ISRC2(insn), sp), sp, true);
    float64 r;

    i860_set_fsr(s, I860_FSR_SE,
                 (v << 1) == 0 || (sqr && (v >> 63)));
    v &= 0xfffff00000000000ull;
    r = make_float64(v);
    if (sqr) {
        r = float64_sqrt(r, &s->fp);
    }
    r = float64_div(float64_one, r, &s->fp);
    v = float64_val(r) & 0xfffff00000000000ull;
    i860_set_f(s, IDEST(insn), i860_convert(s, v, true, rp), rp);
}

/* [p]ftrunc and [p]fix: an integer in the low half of a double */
static void i860_ftrunc(I860State *s, uint32_t insn, bool trunc)
{
    bool sp = insn & FP_S;
    uint64_t r;

    if (insn & FP_P) {
        i860_retire(s, IDEST(insn), &s->a[2]);
    }
    r = i860_convert(s, i860_get_f(s, ISRC1(insn), sp), sp, true);
    r = trunc ? float64_to_int64_round_to_zero(make_float64(r), &s->fp) :
                float64_to_int64(make_float64(r), &s->fp);
    if (insn & FP_P) {
        i860_push_a(s, r, true);
    } else {
        i860_set_f(s, IDEST(insn), r, true);
    }
}

/* [p]famov */
static void i860_famov(I860State *s, uint32_t insn)
{
    bool sp = insn & FP_S, rp = insn & FP_R;
    uint64_t r;

    if (insn & FP_P) {
        i860_retire(s, IDEST(insn), &s->a[2]);
    }
    r = i860_convert(s, i860_get_f(s, ISRC1(insn), sp), sp, rp);
    if (insn & FP_P) {
        i860_push_a(s, r, rp);
    } else {
        i860_set_f(s, IDEST(insn), r, rp);
    }
}

/* pfgt and pfeq set CC if it is true, pfle (pfgt with R) if it is not */
static void i860_fcmp(I860State *s, uint32_t insn)
{
    bool sp = insn & FP_S;
    uint64_t a, b;
    FloatRelation rel;

    i860_retire(s, IDEST(insn), &s->a[2]);
    a = i860_get_f(s, ISRC1(insn), sp);
    b = i860_get_f(s, ISRC2(insn), sp);
    rel = sp ? float64_compare(make_float64(a), make_float64(b), &s->fp) :
               float32_compare(make_float32(a), make_float32(b), &s->fp);
    if (insn & 1) {
        i860_set_cc(s, rel == float_relation_equal);
    } else if (insn & FP_R) {
        i860_set_cc(s, rel != float_relation_equal &&
                       rel != float_relation_less);
    } else {
        i860_set_cc(s, rel == float_relation_greater);
    }
    /* the adder's result is undefined, but not exceptional */
    i860_push_a(s, 0, sp);
}

/*
 * Dual operations: an add and a multiply at once, whose operands and the
 * registers KR, KI and T the low four bits, DPC, connect. The table is
 * that of pfam and pfsm; pfmam and pfmsm have the multiplier's result
 * where these have the adder's.
 */
enum { D_SRC1, D_SRC2, D_KI, D_KR, D_T, D_MUL, D_ADD };

static const struct {
    uint8_t m1, m2, a1, a2;
    bool load_t, load_k;
} i860_dpc[16] = {
    { D_KR,   D_SRC2, D_SRC1, D_MUL,  false, false },
    { D_KR,   D_SRC2, D_T,    D_MUL,  false, true  },
    { D_KR,   D_SRC2, D_SRC1, D_ADD,  true,  false },
    { D_KR,   D_SRC2, D_T,    D_ADD,  true,  true  },
    { D_KI,   D_SRC2, D_SRC1, D_MUL,  false, false },
    { D_KI,   D_SRC2, D_T,    D_MUL,  false, true  },
    { D_KI,   D_SRC2, D_SRC1, D_ADD,  true,  false },
    { D_KI,   D_SRC2, D_T,    D_ADD,  true,  true  },
    { D_KR,   D_ADD,  D_SRC1, D_SRC2, true,  false },
    { D_SRC1, D_SRC2, D_ADD,  D_MUL,  false, false },
    { D_KR,   D_ADD,  D_SRC1, D_SRC2, false, false },
    { D_SRC1, D_SRC2, D_T,    D_ADD,  true,  false },
    { D_KI,   D_ADD,  D_SRC1, D_SRC2, true,  false },
    { D_SRC1, D_SRC2, D_T,    D_MUL,  false, false },
    { D_KI,   D_ADD,  D_SRC1, D_SRC2, false, false },
    { D_SRC1, D_SRC2, D_T,    D_ADD,  false, false },
};

static uint64_t i860_dual_operand(I860State *s, uint32_t insn, int which,
                                  bool prec, uint64_t mul, uint64_t add)
{
    switch (which) {
    case D_SRC1:
        return i860_get_f(s, ISRC1(insn), prec);
    case D_SRC2:
        return i860_get_f(s, ISRC2(insn), prec);
    case D_KI:
        return s->ki;
    case D_KR:
        return s->kr;
    case D_T:
        return s->t;
    case D_MUL:
        return mul;
    default:
        return insn & FP_P ? add : mul;
    }
}

static void i860_fdual(I860State *s, uint32_t insn)
{
    /* S is the multiplier's source, R the adder's source and the results */
    bool sp = insn & FP_S, rp = insn & FP_R;
    int stages = sp ? 2 : 3;
    int dpc = insn & 0xf;
    I860Stage mul = s->m[stages - 1];
    I860Stage add = s->a[2];
    uint64_t m1, m2, a1, a2;

    i860_retire(s, IDEST(insn), insn & FP_P ? &add : &mul);

    m1 = i860_dual_operand(s, insn, i860_dpc[dpc].m1, sp, mul.val, add.val);
    m2 = i860_dual_operand(s, insn, i860_dpc[dpc].m2, sp, mul.val, add.val);
    a1 = i860_dual_operand(s, insn, i860_dpc[dpc].a1, rp, mul.val, add.val);
    a2 = i860_dual_operand(s, insn, i860_dpc[dpc].a2, rp, mul.val, add.val);

    if (i860_dpc[dpc].load_t) {
        s->t = mul.val;
    }
    if (i860_dpc[dpc].load_k) {
        uint64_t k = i860_get_f(s, ISRC1(insn), sp);

        if (i860_dpc[dpc].m1 == D_KI) {
            s->ki = k;
        } else {
            s->kr = k;
        }
    }
    i860_push_m(s, i860_arith(s, FPU_MUL, m1, m2, sp, rp), rp, stages);
    i860_push_a(s, i860_arith(s, insn & 0x10 ? FPU_SUB : FPU_ADD, a1, a2,
                              rp, rp), rp);
}

/* ---- graphics unit ---- */

static uint32_t i860_get_pm(I860State *s)
{
    return s->cr[I860_CR_PSR] >> 24;
}

static void i860_set_pm(I860State *s, uint32_t pm)
{
    s->cr[I860_CR_PSR] = (s->cr[I860_CR_PSR] & 0x00ffffff) | (pm << 24);
}

/* log2 of the pixel size in bytes; 3 is undefined */
static int i860_get_ps(I860State *s)
{
    return (s->cr[I860_CR_PSR] >> 22) & 3;
}

static void i860_graphics(I860State *s, uint32_t insn)
{
    bool dbl = insn & FP_R;
    uint64_t a, b, r = 0;
    uint32_t pm;

    if (insn & FP_P) {
        i860_retire(s, IDEST(insn), &s->g);
    }
    a = i860_get_f(s, ISRC1(insn), dbl);
    b = i860_get_f(s, ISRC2(insn), dbl);

    switch (insn & 0x7f) {
    case 0x49: /* [p]fiadd */
        r = a + b;
        break;
    case 0x4d: /* [p]fisub */
        r = a - b;
        break;
    case 0x50: /* [p]faddp: add, and keep the top bits of the pixels */
        r = a + b;
        switch (i860_get_ps(s)) {
        case 0:
            s->merge = ((s->merge >> 8) & 0x00ff00ff00ff00ffull) |
                       (r & 0xff00ff00ff00ff00ull);
            break;
        case 1:
            s->merge = ((s->merge >> 6) & 0x03ff03ff03ff03ffull) |
                       (r & 0xfc00fc00fc00fc00ull);
            break;
        case 2:
            s->merge = ((s->merge >> 8) & 0x00ffffff00ffffffull) |
                       (r & 0xff000000ff000000ull);
            break;
        }
        break;
    case 0x51: /* [p]faddz: add, and keep the top bits of the distances */
        r = a + b;
        s->merge = ((s->merge >> 16) & 0x0000ffff0000ffffull) |
                   (r & 0xffff0000ffff0000ull);
        break;
    case 0x57: /* [p]fzchkl: the nearer of two 32-bit distances */
        pm = i860_get_pm(s) >> 2;
        for (int i = 0; i < 64; i += 32) {
            uint64_t z1 = (a >> i) & 0xffffffff;
            uint64_t z2 = (b >> i) & 0xffffffff;

            r |= MIN(z1, z2) << i;
            pm |= z2 <= z1 ? 0x40u << (i / 32) : 0;
        }
        i860_set_pm(s, pm);
        s->merge = 0;
        break;
    case 0x5f: /* [p]fzchks: the nearer of four 16-bit distances */
        pm = i860_get_pm(s) >> 4;
        for (int i = 0; i < 64; i += 16) {
            uint64_t z1 = (a >> i) & 0xffff;
            uint64_t z2 = (b >> i) & 0xffff;

            r |= MIN(z1, z2) << i;
            pm |= z2 <= z1 ? 0x10u << (i / 16) : 0;
        }
        i860_set_pm(s, pm);
        s->merge = 0;
        break;
    case 0x5a: /* [p]form */
        r = a | s->merge;
        s->merge = 0;
        break;
    }
    if (!dbl) {
        r = (uint32_t)r;
    }
    if (insn & FP_P) {
        i860_push_g(s, r, dbl);
    } else {
        i860_set_f(s, IDEST(insn), r, dbl);
    }
}

static void i860_exec_fp(I860State *s, uint32_t insn)
{
    switch (insn & 0x7f) {
    case 0x00 ... 0x1f:
        i860_fdual(s, insn);
        break;
    case 0x20:
    case 0x24:
        i860_fmul(s, insn);
        break;
    case 0x21:
        i860_fmlow(s, insn);
        break;
    case 0x22:
        i860_frcp(s, insn, false);
        break;
    case 0x23:
        i860_frcp(s, insn, true);
        break;
    case 0x30:
    case 0x31:
        i860_fadd(s, insn);
        break;
    case 0x32:
        i860_ftrunc(s, insn, false);
        break;
    case 0x33:
        i860_famov(s, insn);
        break;
    case 0x34:
    case 0x35:
        i860_fcmp(s, insn);
        break;
    case 0x3a:
        i860_ftrunc(s, insn, true);
        break;
    case 0x40: /* fxfr */
        i860_set_r(s, IDEST(insn), s->f[ISRC1(insn)]);
        break;
    case 0x49:
    case 0x4d:
    case 0x50:
    case 0x51:
    case 0x57:
    case 0x5a:
    case 0x5f:
        i860_graphics(s, insn);
        break;
    default:
        i860_unknown(s, insn);
        break;
    }
}

/* ---- core unit ---- */

static uint32_t i860_get_cr(I860State *s, unsigned n)
{
    switch (n) {
    case I860_CR_FIR:
        /* once after a trap its address, then that of the ld.c itself */
        if (!s->fir_trap) {
            s->cr[I860_CR_FIR] = s->pc;
        }
        s->fir_trap = false;
        return s->cr[I860_CR_FIR];
    case I860_CR_EPSR:
        return (s->cr[I860_CR_EPSR] & ~I860_EPSR_INT) |
               (qatomic_read(&s->pins) & PIN_INT ? I860_EPSR_INT : 0);
    case I860_CR_PSR ... I860_CR_FSR:
        return s->cr[n];
    default:
        return 0;
    }
}

static void i860_set_cr(I860State *s, unsigned n, uint32_t val)
{
    bool user = s->cr[I860_CR_PSR] & I860_PSR_U;
    uint32_t old, keep;

    s->touched = true;
    switch (n) {
    case I860_CR_PSR:
        /* BR, BW, the modes, the traps, DS and DIM are the supervisor's */
        keep = user ? 0x0000fff3 : 0;
        s->cr[n] = (val & ~keep) | (s->cr[n] & keep);
        i860_update_mode(s);
        break;
    case I860_CR_DIRBASE:
        if (user) {
            break;
        }
        old = s->cr[n];
        /* software can only leave CS8 mode, and ITI reads as 0 */
        s->cr[n] = (val & ~(I860_DIRBASE_ITI | I860_DIRBASE_CS8)) |
                   (val & old & I860_DIRBASE_CS8);
        /*
         * The code that leaves CS8 mode jumps out of the ROM after that,
         * from the instruction cache: keep the 32 bytes of its line.
         */
        if (old & ~s->cr[n] & I860_DIRBASE_CS8) {
            s->cs8_line = (s->pc & ~31) + 1;
        }
        if ((val & I860_DIRBASE_ITI) ||
            ((s->cr[n] ^ old) & (I860_PAGE_MASK | I860_DIRBASE_ATE |
                                 I860_DIRBASE_CS8))) {
            i860_flush_tlb(s);
        }
        break;
    case I860_CR_DB:
        if (!user) {
            s->cr[n] = val;
        }
        break;
    case I860_CR_FSR:
        s->cr[n] = (val & 0x003e01ef) | (s->cr[n] & ~0x003e01ef);
        i860_update_fp(s);
        break;
    case I860_CR_EPSR:
        /* type, stepping, INT and cache size are read-only */
        keep = 0x003e1fff | (user ? 0x00c06000 : 0);
        old = s->cr[n];
        s->cr[n] = (val & ~keep) | (old & keep);
        if ((s->cr[n] ^ old) & I860_EPSR_WP) {
            i860_flush_tlb(s);
        }
        break;
    }
}

static inline void i860_logic(I860State *s, uint32_t insn, uint32_t val)
{
    i860_set_cc(s, val == 0);
    i860_set_r(s, IDEST(insn), val);
}

static void i860_adds(I860State *s, uint32_t insn, uint32_t a)
{
    uint32_t b = s->r[ISRC2(insn)];
    uint32_t r = a + b;

    i860_set_of(s, (~(a ^ b) & (a ^ r)) >> 31);
    i860_set_cc(s, (int32_t)b < (int32_t)(0 - a));
    i860_set_r(s, IDEST(insn), r);
}

static void i860_subs(I860State *s, uint32_t insn, uint32_t a)
{
    uint32_t b = s->r[ISRC2(insn)];
    uint32_t r = a - b;

    i860_set_of(s, ((a ^ b) & (a ^ r)) >> 31);
    i860_set_cc(s, (int32_t)b > (int32_t)a);
    i860_set_r(s, IDEST(insn), r);
}

static void i860_addu(I860State *s, uint32_t insn, uint32_t a)
{
    uint32_t b = s->r[ISRC2(insn)];
    bool carry = ((uint64_t)a + b) >> 32;

    i860_set_of(s, carry);
    i860_set_cc(s, carry);
    i860_set_r(s, IDEST(insn), a + b);
}

static void i860_subu(I860State *s, uint32_t insn, uint32_t a)
{
    uint32_t b = s->r[ISRC2(insn)];

    i860_set_of(s, b > a);
    i860_set_cc(s, b <= a);
    i860_set_r(s, IDEST(insn), a - b);
}

static void i860_shr(I860State *s, uint32_t insn, uint32_t count)
{
    count &= 0x1f;
    i860_set_r(s, IDEST(insn), s->r[ISRC2(insn)] >> count);
    /* the count is also that of the next shrd */
    s->cr[I860_CR_PSR] = (s->cr[I860_CR_PSR] & ~0x003e0000) | (count << 17);
}

static void i860_shrd(I860State *s, uint32_t insn)
{
    uint32_t count = (s->cr[I860_CR_PSR] >> 17) & 0x1f;
    uint64_t v = ((uint64_t)s->r[ISRC1(insn)] << 32) | s->r[ISRC2(insn)];

    i860_set_r(s, IDEST(insn), v >> count);
}

/* ld.b, ld.s, ld.l: bits 28 and 0 are the size */
static void i860_ld(I860State *s, uint32_t insn, bool imm)
{
    unsigned size = insn & 0x10000000 ? (insn & 1 ? 4 : 2) : 1;
    uint32_t addr = s->r[ISRC2(insn)];
    uint32_t val;

    addr += imm ? IMM16(insn) & ~(size - 1) : s->r[ISRC1(insn)];
    val = i860_load(s, addr, size);
    if (unlikely(s->trap)) {
        return;
    }
    if (size == 1) {
        val = (int8_t)val;
    } else if (size == 2) {
        val = (int16_t)val;
    }
    i860_set_r(s, IDEST(insn), val);
}

/* The offset that st, bte, btne and bla have in two pieces */
static inline uint32_t i860_split16(uint32_t insn)
{
    return IMM16(((insn >> 5) & 0xf800) | (insn & 0x7ff));
}

static void i860_st(I860State *s, uint32_t insn)
{
    unsigned size = insn & 0x10000000 ? (insn & 1 ? 4 : 2) : 1;

    i860_store(s, s->r[ISRC2(insn)] + (i860_split16(insn) & ~(size - 1)),
               s->r[ISRC1(insn)], size);
}

/* The address of fld, pfld and fst; bits 2 and 1 are the size */
static uint32_t i860_fp_addr(I860State *s, uint32_t insn, unsigned *size)
{
    uint32_t addr = s->r[ISRC2(insn)];

    *size = insn & 2 ? 4 : insn & 4 ? 16 : 8;
    if (insn & 0x04000000) {
        return addr + (IMM16(insn) & ~(*size - 1));
    }
    return addr + s->r[ISRC1(insn)];
}

static void i860_fld(I860State *s, uint32_t insn, bool pipelined)
{
    unsigned size, dest = IDEST(insn);
    uint32_t addr = i860_fp_addr(s, insn, &size);
    uint64_t lo, hi = 0;

    if (pipelined && size == 16) {
        i860_unknown(s, insn);
        return;
    }
    if (size == 4) {
        lo = i860_load(s, addr, 4);
    } else {
        lo = i860_load64(s, addr, size);
        if (size == 16 && !s->trap) {
            hi = i860_load64(s, addr + 8, 8);
        }
    }
    if (insn & 1) {
        i860_set_r(s, ISRC2(insn), addr);
    }
    if (unlikely(s->trap)) {
        return;
    }
    if (pipelined) {
        i860_set_f(s, dest, s->l[2].val, s->l[2].prec);
        s->l[2] = s->l[1];
        s->l[1] = s->l[0];
        s->l[0] = (I860Stage) { lo, size == 8 };
        i860_set_fsr(s, I860_FSR_LRP, s->l[2].prec);
        s->touched = true;
    } else if (size == 16) {
        i860_set_f(s, (dest & ~3) + 2, hi, true);
        i860_set_f(s, dest & ~3, lo, true);
    } else {
        i860_set_f(s, dest, lo, size == 8);
    }
}

static void i860_fst(I860State *s, uint32_t insn)
{
    unsigned size, src = IDEST(insn);
    uint32_t addr = i860_fp_addr(s, insn, &size);

    if (size == 4) {
        i860_store(s, addr, s->f[src], 4);
    } else if (size == 8) {
        i860_store64(s, addr, i860_get_f(s, src, true), UINT64_MAX, 8);
    } else {
        i860_store64(s, addr, i860_get_f(s, src & ~3, true), UINT64_MAX, 16);
        if (!s->trap) {
            i860_store64(s, addr + 8, i860_get_f(s, (src & ~3) + 2, true),
                         UINT64_MAX, 8);
        }
    }
    if (insn & 1) {
        i860_set_r(s, ISRC2(insn), addr);
    }
}

/* pst.d: store the pixels whose bits are set in PM, and shift PM on */
static void i860_pst(I860State *s, uint32_t insn)
{
    uint32_t addr = s->r[ISRC2(insn)] + (IMM16(insn) & ~7u);
    int bits = 8 << i860_get_ps(s);
    uint32_t pm = i860_get_pm(s);
    uint64_t mask = 0;

    if (bits == 64) {
        i860_unknown(s, insn);
        return;
    }
    for (int i = 0; i < 64 / bits; i++) {
        if (pm & (1 << i)) {
            mask |= ((1ull << bits) - 1) << (i * bits);
        }
    }
    i860_store64(s, addr, i860_get_f(s, IDEST(insn), true), mask, 8);
    if (insn & 1) {
        i860_set_r(s, ISRC2(insn), addr);
    }
    if (likely(!s->trap)) {
        i860_set_pm(s, pm >> (64 / bits));
    }
}

static inline void i860_jump(I860State *s, int how, uint32_t target)
{
    s->jump = how;
    s->jump_target = target;
}

/* The address after a branch's delay slot, which may be the first dual pair */
static uint32_t i860_after_slot(I860State *s)
{
    return s->pc + (s->dim ? 8 : 4) + (s->dim != s->ds ? 8 : 4);
}

/* pc is the address of this instruction, also in a dual pair */
static void i860_exec(I860State *s, uint32_t insn, uint32_t pc)
{
    uint32_t src1 = s->r[ISRC1(insn)];
    uint32_t src2 = s->r[ISRC2(insn)];
    uint32_t target16 = pc + 4 + (i860_split16(insn) << 2);
    uint32_t target26 = pc + 4 + (((insn & 0x03ffffff) ^ 0x02000000) -
                                  0x02000000) * 4;
    bool cc = s->cr[I860_CR_PSR] & I860_PSR_CC;

    switch (insn >> 26) {
    case 0x00: /* ld.b */
    case 0x04: /* ld.s, ld.l */
        i860_ld(s, insn, false);
        break;
    case 0x01:
    case 0x05:
        i860_ld(s, insn, true);
        break;
    case 0x02: /* ixfr */
        i860_set_f(s, IDEST(insn), src1, false);
        break;
    case 0x03: /* st.b */
    case 0x07: /* st.s, st.l */
        i860_st(s, insn);
        break;
    case 0x08: /* fld */
    case 0x09:
        i860_fld(s, insn, false);
        break;
    case 0x0a: /* fst */
    case 0x0b:
        i860_fst(s, insn);
        break;
    case 0x0c: /* ld.c */
        i860_set_r(s, IDEST(insn), i860_get_cr(s, ISRC2(insn) & 7));
        break;
    case 0x0d: /* flush */
        if (insn & 1) {
            i860_set_r(s, ISRC2(insn), src2 + (IMM16(insn) & ~15u));
        }
        break;
    case 0x0e: /* st.c */
        i860_set_cr(s, ISRC2(insn) & 7, src1);
        break;
    case 0x0f: /* pst.d */
        i860_pst(s, insn);
        break;
    case 0x10: /* bri: with a trap bit set, the return from the trap */
        i860_jump(s, JUMP_DELAYED, src1);
        if (s->cr[I860_CR_PSR] & I860_PSR_TRAPS) {
            s->cr[I860_CR_PSR] &= ~I860_PSR_TRAPS;
            s->delay_rte = true;
        }
        break;
    case 0x11: /* trap */
        s->trap |= I860_PSR_IT;
        break;
    case OP_FP:
        i860_exec_fp(s, insn);
        break;
    case 0x13:
        switch (insn & 0x1f) {
        case 0x01: /* lock */
            s->locked = true;
            break;
        case 0x02: /* calli */
            i860_set_r(s, 1, i860_after_slot(s));
            i860_jump(s, JUMP_DELAYED, src1);
            break;
        case 0x04: /* intovr */
            if (s->cr[I860_CR_EPSR] & I860_EPSR_OF) {
                s->trap |= I860_PSR_IT;
            }
            break;
        case 0x07: /* unlock */
            s->locked = false;
            break;
        default:
            i860_unknown(s, insn);
            break;
        }
        break;
    case 0x14: /* btne */
        if (src1 != src2) {
            i860_jump(s, JUMP_NOW, target16);
        }
        break;
    case 0x15:
        if (ISRC1(insn) != src2) {
            i860_jump(s, JUMP_NOW, target16);
        }
        break;
    case 0x16: /* bte */
        if (src1 == src2) {
            i860_jump(s, JUMP_NOW, target16);
        }
        break;
    case 0x17:
        if (ISRC1(insn) == src2) {
            i860_jump(s, JUMP_NOW, target16);
        }
        break;
    case 0x18: /* pfld */
    case 0x19:
        i860_fld(s, insn, true);
        break;
    case 0x1a: /* br */
        i860_jump(s, JUMP_DELAYED, target26);
        break;
    case 0x1b: /* call */
        i860_set_r(s, 1, i860_after_slot(s));
        i860_jump(s, JUMP_DELAYED, target26);
        break;
    case 0x1c: /* bc */
        if (cc) {
            i860_jump(s, JUMP_NOW, target26);
        }
        break;
    case 0x1d: /* bc.t: the delay slot is only for the branch taken */
        i860_jump(s, cc ? JUMP_DELAYED : JUMP_SKIP, target26);
        break;
    case 0x1e: /* bnc */
        if (!cc) {
            i860_jump(s, JUMP_NOW, target26);
        }
        break;
    case 0x1f: /* bnc.t */
        i860_jump(s, cc ? JUMP_SKIP : JUMP_DELAYED, target26);
        break;
    case 0x20:
        i860_addu(s, insn, src1);
        break;
    case 0x21:
        i860_addu(s, insn, IMM16(insn));
        break;
    case 0x22:
        i860_subu(s, insn, src1);
        break;
    case 0x23:
        i860_subu(s, insn, IMM16(insn));
        break;
    case 0x24:
        i860_adds(s, insn, src1);
        break;
    case 0x25:
        i860_adds(s, insn, IMM16(insn));
        break;
    case 0x26:
        i860_subs(s, insn, src1);
        break;
    case 0x27:
        i860_subs(s, insn, IMM16(insn));
        break;
    case 0x28: /* shl */
        i860_set_r(s, IDEST(insn), src2 << (src1 & 0x1f));
        break;
    case 0x29:
        i860_set_r(s, IDEST(insn), src2 << (insn & 0x1f));
        break;
    case 0x2a:
        i860_shr(s, insn, src1);
        break;
    case 0x2b:
        i860_shr(s, insn, insn);
        break;
    case OP_SHRD: /* with r0 everywhere, fnop */
        i860_shrd(s, insn);
        break;
    case 0x2d: /* bla: branch on LCC, add, and compare for the next LCC */
        s->delay_bla = true;
        s->delay_lcc = (int32_t)src2 >= (int32_t)(0 - src1);
        i860_set_r(s, ISRC2(insn), src1 + src2);
        i860_jump(s, JUMP_DELAYED,
                  s->cr[I860_CR_PSR] & I860_PSR_LCC ?
                  target16 : i860_after_slot(s));
        break;
    case 0x2e: /* shra */
        i860_set_r(s, IDEST(insn), (int32_t)src2 >> (src1 & 0x1f));
        break;
    case 0x2f:
        i860_set_r(s, IDEST(insn), (int32_t)src2 >> (insn & 0x1f));
        break;
    case 0x30:
        i860_logic(s, insn, src1 & src2);
        break;
    case 0x31:
        i860_logic(s, insn, (insn & 0xffff) & src2);
        break;
    case 0x33: /* andh */
        i860_logic(s, insn, (insn << 16) & src2);
        break;
    case 0x34:
        i860_logic(s, insn, ~src1 & src2);
        break;
    case 0x35:
        i860_logic(s, insn, ~(insn & 0xffff) & src2);
        break;
    case 0x37: /* andnoth */
        i860_logic(s, insn, ~(insn << 16) & src2);
        break;
    case 0x38:
        i860_logic(s, insn, src1 | src2);
        break;
    case 0x39:
        i860_logic(s, insn, (insn & 0xffff) | src2);
        break;
    case 0x3b: /* orh */
        i860_logic(s, insn, (insn << 16) | src2);
        break;
    case 0x3c:
        i860_logic(s, insn, src1 ^ src2);
        break;
    case 0x3d:
        i860_logic(s, insn, (insn & 0xffff) ^ src2);
        break;
    case 0x3f: /* xorh */
        i860_logic(s, insn, (insn << 16) ^ src2);
        break;
    default:
        i860_unknown(s, insn);
        break;
    }
}

/*
 * A dual pair: the floating-point instruction, or fnop, at the lower
 * address, and the core instruction. They run at the same time, so each
 * has the registers and CC as they were before the other. The core
 * instruction goes first here, because it is the one that can trap, and
 * then nothing may have changed; if it loads floating-point registers,
 * they only change after the other has read them.
 */
static void i860_exec_dual(I860State *s, uint32_t fp, uint32_t core)
{
    unsigned op = core >> 26;
    bool loads = op == 0x02 || (op & 0x3e) == 0x08 || (op & 0x3e) == 0x18;

    if (loads && fp >> 26 == OP_FP) {
        uint32_t *quad = &s->f[IDEST(core) & ~3];
        uint32_t before[4], after[4];

        memcpy(before, quad, sizeof(before));
        i860_exec(s, core, s->pc + 4);
        if (unlikely(s->trap)) {
            return;
        }
        memcpy(after, quad, sizeof(after));
        memcpy(quad, before, sizeof(before));
        i860_exec_fp(s, fp);
        for (int i = 0; i < 4; i++) {
            if (after[i] != before[i]) {
                quad[i] = after[i];
            }
        }
        return;
    }

    i860_exec(s, core, s->pc + 4);
    if (likely(!s->trap)) {
        i860_exec(s, fp, s->pc);
    }
}

/* ---- the processor ---- */

static void i860_take_trap(I860State *s)
{
    uint32_t psr = s->cr[I860_CR_PSR];

    /*
     * In a delay slot, fir is the address of the slot: the handler looks
     * for the branch before it, and goes back there.
     */
    s->cr[I860_CR_FIR] = s->pc;
    s->fir_trap = true;

    psr |= s->trap;
    psr &= ~(I860_PSR_PU | I860_PSR_PIM | I860_PSR_DIM | I860_PSR_DS);
    psr |= psr & I860_PSR_U ? I860_PSR_PU : 0;
    psr |= psr & I860_PSR_IM ? I860_PSR_PIM : 0;
    psr |= s->dim ? I860_PSR_DIM : 0;
    psr |= s->ds ? I860_PSR_DS : 0;
    psr &= ~(I860_PSR_U | I860_PSR_IM);
    s->cr[I860_CR_PSR] = psr;
    i860_update_mode(s);

    if (s->locked) {
        s->cr[I860_CR_EPSR] |= I860_EPSR_IL;
        s->locked = false;
    }
    s->trap = 0;
    s->dim = false;
    s->ds = false;
    s->delay = false;
    s->delay_bla = false;
    s->delay_rte = false;
    s->touched = true;
    s->pc = I860_TRAP_VECTOR;
}

/* After the delay slot */
static void i860_finish_branch(I860State *s)
{
    s->delay = false;
    if (s->delay_bla) {
        s->delay_bla = false;
        s->cr[I860_CR_PSR] = (s->cr[I860_CR_PSR] & ~I860_PSR_LCC) |
                             (s->delay_lcc ? I860_PSR_LCC : 0);
    }
    if (s->delay_rte) {
        uint32_t psr = s->cr[I860_CR_PSR];

        s->delay_rte = false;
        psr &= ~(I860_PSR_U | I860_PSR_IM);
        psr |= psr & I860_PSR_PU ? I860_PSR_U : 0;
        psr |= psr & I860_PSR_PIM ? I860_PSR_IM : 0;
        s->cr[I860_CR_PSR] = psr;
        s->dim = psr & I860_PSR_DIM;
        s->ds = psr & I860_PSR_DS;
        s->fir_trap = false;
        s->touched = true;
        i860_update_mode(s);
    }
}

/*
 * A loop that comes round with the same integer registers and has written
 * nothing in between waits for something outside. Only now and then does
 * a loop get this look, to keep it cheap for all the others.
 */
static bool i860_check_loop(I860State *s, uint32_t target)
{
    if (target != s->loop_pc) {
        s->loop_pc = target;
        s->loop_count = 0;
        return false;
    }
    s->loop_count++;
    if ((s->loop_count & 31) == 30) {
        memcpy(s->loop_r, s->r, sizeof(s->r));
        s->touched = false;
    } else if ((s->loop_count & 31) == 31) {
        return !s->touched && !memcmp(s->loop_r, s->r, sizeof(s->r));
    }
    return false;
}

/* Is this a floating-point instruction, or fnop, with the D bit? */
static inline bool i860_is_fp(uint32_t insn)
{
    return insn >> 26 == OP_FP || (insn & ~FP_D) == 0xb0000000;
}

int i860_run(I860State *s, int clocks)
{
    int left = clocks;

    s->spinning = false;
    while (left > 0) {
        uint32_t next, insn;
        bool ds = s->ds;
        bool delay = s->delay;

        int pins = qatomic_read(&s->pins);

        left--;
        if (unlikely(pins)) {
            if (pins & PIN_KICK) {
                break;
            }
            if ((s->cr[I860_CR_PSR] & I860_PSR_IM) && !delay && !s->locked) {
                s->trap = I860_PSR_IN;
                i860_take_trap(s);
                continue;
            }
        }

        s->jump = JUMP_NONE;
        insn = i860_fetch(s, s->pc);
        if (unlikely(s->trap)) {
            /* no way to the trap handler: only a reset helps */
            s->spinning = s->pc == I860_TRAP_VECTOR;
            i860_take_trap(s);
            if (s->spinning) {
                break;
            }
            continue;
        }
        if (s->dim) {
            uint32_t core = i860_fetch(s, s->pc + 4);

            i860_exec_dual(s, insn, core);
            next = s->pc + 8;
        } else {
            i860_exec(s, insn, s->pc);
            next = s->pc + 4;
        }
        if (unlikely(s->trap)) {
            i860_take_trap(s);
            continue;
        }

        /* the D bit counts for the instruction after the next one */
        if (unlikely(ds)) {
            s->ds = false;
            s->dim = !s->dim;
        } else if (i860_is_fp(insn) && !(insn & FP_D) == s->dim) {
            s->ds = true;
        }

        if (unlikely(delay)) {
            next = s->delay_target;
            i860_finish_branch(s);
        } else if (s->jump != JUMP_NONE) {
            switch (s->jump) {
            case JUMP_NOW:
                next = s->jump_target;
                break;
            case JUMP_DELAYED:
                s->delay = true;
                s->delay_target = s->jump_target;
                break;
            case JUMP_SKIP:
                next += s->dim ? 8 : 4;
                break;
            }
        } else {
            s->pc = next;
            continue;
        }

        if (next <= s->pc && s->pc - next < 256 && !s->delay &&
            i860_check_loop(s, next)) {
            s->pc = next;
            s->spinning = true;
            break;
        }
        s->pc = next;
    }
    return clocks - left;
}
