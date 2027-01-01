/*
 * Motorola 88000 floating point unit (SFU1)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * The MC88100 only does the usual cases of IEEE 754 on its own. Operands
 * which are NaN, infinite or denormalized, and results which would be
 * infinite or denormalized, are for an exception handler. It finds the
 * operands, or the result before rounding, in control registers.
 *
 * Reference: MC88100 RISC Microprocessor User's Manual, second edition,
 * section 6.8, and the handler of the BSD kernels, which shows how the
 * exponent in FPIT is biased.
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-loop.h"
#include "fpu/softfloat.h"

#define FPRH_SIGN       0x80000000
#define FPRH_RM_SHIFT   29
#define FPRH_GUARD      0x10000000
#define FPRH_ROUND      0x08000000
#define FPRH_STICKY     0x04000000
#define FPRH_ADDONE     0x02000000

/* The sub-opcodes in bits 15 to 11 */
#define FP_OP_FMUL      0x00
#define FP_OP_FLT       0x04
#define FP_OP_FADD      0x05
#define FP_OP_FSUB      0x06
#define FP_OP_FCMP      0x07
#define FP_OP_FDIV      0x0e

static inline bool f32_is_reserved(uint32_t a)
{
    uint32_t exp = a & 0x7f800000;

    return exp == 0x7f800000 || (exp == 0 && (a & 0x7fffffff));
}

static inline bool f64_is_reserved(uint64_t a)
{
    uint64_t exp = a & 0x7ff0000000000000ull;

    return exp == 0x7ff0000000000000ull || (exp == 0 && (a << 1));
}

static inline bool f64_is_zero(uint64_t a)
{
    return (a << 1) == 0;
}

/* -------- precise exceptions: the operands -------- */

static uint64_t get_operand(CPUM88KState *env, int r, int size)
{
    uint32_t hi = env->r[r];

    if (size == 1) {
        return deposit64(env->r[(r + 1) & 31], 32, 32, hi);
    }
    /* Single precision, with the exponent of 8 bits extended to 11 bits */
    return (uint64_t)((hi & 0xc0000000) | (hi & 0x40000000 ? 0x38000000 : 0) |
                      extract32(hi, 3, 27)) << 32 | (uint32_t)(hi << 29);
}

/* Takes an exception before the instruction has changed anything */
static G_NORETURN void fp_precise(CPUM88KState *env, uint32_t cause,
                                  uintptr_t ra)
{
    uint64_t s1, s2;
    uint32_t insn;

    cpu_restore_state(env_cpu(env), ra);
    insn = env->insn;

    /* The latches are not written if the FPU has not started */
    if (cause != FPECR_FPRV) {
        s1 = get_operand(env, extract32(insn, 16, 5), extract32(insn, 9, 2));
        if (extract32(insn, 11, 5) == FP_OP_FLT) {
            s2 = env->r[extract32(insn, 0, 5)];
        } else {
            s2 = get_operand(env, extract32(insn, 0, 5),
                             extract32(insn, 7, 2));
        }
        env->fcr[FCR_FPHS1] = s1 >> 32;
        env->fcr[FCR_FPLS1] = s1;
        env->fcr[FCR_FPHS2] = s2 >> 32;
        env->fcr[FCR_FPLS2] = s2;
        env->fcr[FCR_FPPT] = (insn & 0xffe0) | extract32(insn, 21, 5);
    }
    env->fcr[FCR_FPECR] = cause;
    m88k_raise(env, EXCP_SFU1_PRECISE, 0);
}

void HELPER(raise_fp)(CPUM88KState *env, uint32_t cause)
{
    fp_precise(env, cause, GETPC());
}

/* -------- imprecise exceptions: the result -------- */

/*
 * Do the operation again with enough precision to see which bits rounding
 * has lost: the sum of all that are lower is odd.
 */
static float128 fp_wide_result(CPUM88KState *env, uint32_t insn)
{
    float_status st = env->fp_status;
    int t1 = extract32(insn, 9, 2), t2 = extract32(insn, 7, 2);
    int r1 = extract32(insn, 16, 5), r2 = extract32(insn, 0, 5);
    float128 a, b;

    set_float_exception_flags(0, &st);
    set_float_rounding_mode(float_round_to_odd, &st);

    if (extract32(insn, 11, 5) == FP_OP_FLT) {
        return int32_to_float128(env->r[r2], &st);
    }
    a = t1 ? float64_to_float128(get_operand(env, r1, 1), &st)
           : float32_to_float128(env->r[r1], &st);
    b = t2 ? float64_to_float128(get_operand(env, r2, 1), &st)
           : float32_to_float128(env->r[r2], &st);

    switch (extract32(insn, 11, 5)) {
    case FP_OP_FADD:
        return float128_add(a, b, &st);
    case FP_OP_FSUB:
        return float128_sub(a, b, &st);
    case FP_OP_FDIV:
        return float128_div(a, b, &st);
    default:
        return float128_mul(a, b, &st);
    }
}

/* The destination is not written: that is for the handler */
static G_NORETURN void fp_imprecise(CPUM88KState *env, uint32_t cause,
                                    uintptr_t ra)
{
    uint32_t insn, rm = env->fpcr >> FPCR_RM_SHIFT, fprh;
    uint64_t hi, lo, mant;
    bool sign, dbl, g, r, s, addone;
    int exp, bits;
    float128 res;

    cpu_restore_state(env_cpu(env), ra);
    insn = env->insn;
    dbl = extract32(insn, 5, 1);
    res = fp_wide_result(env, insn);

    sign = res.high >> 63;
    exp = extract64(res.high, 48, 15) - 0x3fff;
    hi = extract64(res.high, 0, 48) | (1ull << 48);
    lo = res.low;

    /* 113 bits; the mantissa is at the top, and then guard and round */
    bits = dbl ? 53 : 24;
    hi = (hi << 15) | (lo >> 49);
    lo <<= 15;
    mant = hi >> (64 - bits);
    g = extract64(hi, 63 - bits, 1);
    r = extract64(hi, 62 - bits, 1);
    s = (hi << (bits + 2)) || lo;

    switch (rm) {
    case 0:
        addone = g && (r || s || (mant & 1));
        break;
    case 1:
        addone = false;
        break;
    default:
        addone = (g || r || s) && sign == (rm == 2);
        break;
    }
    if (addone) {
        mant++;
        if (mant >> bits) {
            mant >>= 1;
            exp++;
        }
    }
    if (g || r || s) {
        cause |= FPECR_FINX;
    }

    mant <<= 53 - bits;
    fprh = mant >> 32;
    fprh |= (sign ? FPRH_SIGN : 0) | (rm << FPRH_RM_SHIFT) |
            (g ? FPRH_GUARD : 0) | (r ? FPRH_ROUND : 0) |
            (s ? FPRH_STICKY : 0) | (addone ? FPRH_ADDONE : 0);

    env->fcr[FCR_FPRH] = fprh;
    env->fcr[FCR_FPRL] = mant;
    /*
     * The FPU takes an exponent out of its IEEE 754 form by inverting the top
     * bit, so it is one less than the real exponent.
     */
    env->fcr[FCR_FPIT] = (uint32_t)(exp - 1) << 20 | (insn & 0xf800) |
                         (dbl ? 0x400 : 0) | (env->fpcr & FPSR_MASK) << 5 |
                         extract32(insn, 21, 5);
    env->fcr[FCR_FPECR] = cause;
    m88k_raise(env, EXCP_SFU1_IMPRECISE, 0);
}

/* After an operation: look at its flags, and at the result */
static inline void fp_check(CPUM88KState *env, bool denormal, uintptr_t ra)
{
    int flags = get_float_exception_flags(&env->fp_status);

    if (unlikely(denormal ||
                 (flags & (float_flag_overflow | float_flag_underflow)))) {
        set_float_exception_flags(env->fpsr & FPSR_INX ?
                                  float_flag_inexact : 0, &env->fp_status);
        fp_imprecise(env, flags & float_flag_overflow ? FPECR_FOVF
                                                      : FPECR_FUNF, ra);
    }
    if (flags & float_flag_inexact) {
        if (unlikely(env->fpcr & FPSR_INX)) {
            /* The flag may be from before; the exception handler sets it */
            set_float_exception_flags(0, &env->fp_status);
            fp_imprecise(env, FPECR_FINX, ra);
        }
        env->fpsr |= FPSR_INX;
    }
}

/* With the inexact exception enabled, each operation has to set the flag */
static inline void fp_start(CPUM88KState *env)
{
    if (unlikely(env->fpcr & FPSR_INX)) {
        set_float_exception_flags(0, &env->fp_status);
    }
}

static inline uint32_t fp_result_s(CPUM88KState *env, float32 r, uintptr_t ra)
{
    uint32_t v = float32_val(r);

    fp_check(env, !(v & 0x7f800000) && (v << 1), ra);
    return v;
}

static inline uint64_t fp_result_d(CPUM88KState *env, float64 r, uintptr_t ra)
{
    uint64_t v = float64_val(r);

    fp_check(env, !(v & 0x7ff0000000000000ull) && (v << 1), ra);
    return v;
}

/* -------- arithmetic -------- */

#define FP_OP(name, divide)                                                 \
uint32_t HELPER(f##name##_s)(CPUM88KState *env, uint32_t a, uint32_t b)     \
{                                                                           \
    if (unlikely(f32_is_reserved(a) || f32_is_reserved(b))) {               \
        fp_precise(env, FPECR_FROP, GETPC());                               \
    }                                                                       \
    if (divide && unlikely((b << 1) == 0)) {                                \
        fp_precise(env, FPECR_FDVZ, GETPC());                               \
    }                                                                       \
    fp_start(env);                                                          \
    return fp_result_s(env, float32_##name(a, b, &env->fp_status),          \
                       GETPC());                                            \
}                                                                           \
                                                                            \
uint64_t HELPER(f##name##_d)(CPUM88KState *env, uint64_t a, uint64_t b)     \
{                                                                           \
    if (unlikely(f64_is_reserved(a) || f64_is_reserved(b))) {               \
        fp_precise(env, FPECR_FROP, GETPC());                               \
    }                                                                       \
    if (divide && unlikely(f64_is_zero(b))) {                               \
        fp_precise(env, FPECR_FDVZ, GETPC());                               \
    }                                                                       \
    fp_start(env);                                                          \
    return fp_result_d(env, float64_##name(a, b, &env->fp_status),          \
                       GETPC());                                            \
}                                                                           \
                                                                            \
uint32_t HELPER(f##name##_ds)(CPUM88KState *env, uint64_t a, uint64_t b)    \
{                                                                           \
    float64 r;                                                              \
                                                                            \
    if (unlikely(f64_is_reserved(a) || f64_is_reserved(b))) {               \
        fp_precise(env, FPECR_FROP, GETPC());                               \
    }                                                                       \
    if (divide && unlikely(f64_is_zero(b))) {                               \
        fp_precise(env, FPECR_FDVZ, GETPC());                               \
    }                                                                       \
    fp_start(env);                                                          \
    /* Rounded once, to the precision and the range of a float32 */         \
    r = float64r32_##name(a, b, &env->fp_status);                           \
    return fp_result_s(env, float64_to_float32(r, &env->fp_status),         \
                       GETPC());                                            \
}

FP_OP(add, false)
FP_OP(sub, false)
FP_OP(mul, false)
FP_OP(div, true)

/*
 * An operand of single precision for an operation in double precision. This
 * comes before anything else, so the exception can be taken here.
 */
uint64_t HELPER(fext)(CPUM88KState *env, uint32_t a)
{
    if (unlikely(f32_is_reserved(a))) {
        fp_precise(env, FPECR_FROP, GETPC());
    }
    return float64_val(float32_to_float64(make_float32(a), &env->fp_status));
}

uint32_t HELPER(fcmp)(CPUM88KState *env, uint64_t a, uint64_t b)
{
    FloatRelation rel;
    bool lt, gt, eq;
    uint32_t r;

    if (unlikely(f64_is_reserved(a) || f64_is_reserved(b))) {
        fp_precise(env, FPECR_FROP, GETPC());
    }

    rel = float64_compare_quiet(a, b, &env->fp_status);
    lt = rel == float_relation_less;
    gt = rel == float_relation_greater;
    eq = rel == float_relation_equal;

    r = 1 << 1;                                 /* cp */
    r |= (eq << 2) | (!eq << 3);                /* eq, ne */
    r |= (gt << 4) | (!gt << 5);                /* gt, le */
    r |= (lt << 6) | (!lt << 7);                /* lt, ge */

    /* Is the first operand in the range from zero to the second one? */
    if (!(b >> 63) || f64_is_zero(b)) {
        bool zero = f64_is_zero(a);
        bool neg = (a >> 63) && !zero;
        bool out = neg || gt;
        bool edge = zero || eq;

        r |= out << 8;                          /* ou */
        r |= !out << 9;                         /* ib */
        r |= (!out && !edge) << 10;             /* in */
        r |= (out || edge) << 11;               /* ob */
    }
    return r;
}

/* -------- conversions -------- */

uint32_t HELPER(flt_s)(CPUM88KState *env, uint32_t a)
{
    fp_start(env);
    return fp_result_s(env, int32_to_float32(a, &env->fp_status), GETPC());
}

uint64_t HELPER(flt_d)(CPUM88KState *env, uint32_t a)
{
    return float64_val(int32_to_float64(a, &env->fp_status));
}

static inline uint32_t fp_to_int(CPUM88KState *env, uint64_t a,
                                 FloatRoundMode mode, uintptr_t ra)
{
    int old = get_float_exception_flags(&env->fp_status);
    int flags;
    int32_t r;

    if (unlikely(f64_is_reserved(a))) {
        fp_precise(env, FPECR_FROP, ra);
    }

    set_float_exception_flags(0, &env->fp_status);
    r = float64_to_int32_scalbn(a, mode, 0, &env->fp_status);
    flags = get_float_exception_flags(&env->fp_status);
    set_float_exception_flags(old, &env->fp_status);

    if (unlikely(flags & float_flag_invalid)) {
        fp_precise(env, FPECR_FIOV, ra);
    }
    if (flags & float_flag_inexact) {
        float_raise(float_flag_inexact, &env->fp_status);
        env->fpsr |= FPSR_INX;
    }
    return r;
}

uint32_t HELPER(fint)(CPUM88KState *env, uint64_t a)
{
    return fp_to_int(env, a, get_float_rounding_mode(&env->fp_status),
                     GETPC());
}

uint32_t HELPER(fnint)(CPUM88KState *env, uint64_t a)
{
    return fp_to_int(env, a, float_round_nearest_even, GETPC());
}

uint32_t HELPER(ftrnc)(CPUM88KState *env, uint64_t a)
{
    return fp_to_int(env, a, float_round_to_zero, GETPC());
}

/* -------- control registers -------- */

uint32_t HELPER(fldcr)(CPUM88KState *env, uint32_t n)
{
    switch (n) {
    case 0 ... M88K_NR_FCR - 1:
        return env->fcr[n];
    case FCR_FPSR:
        return env->fpsr;
    case FCR_FPCR:
        return env->fpcr;
    }
    return 0;
}

void HELPER(fstcr)(CPUM88KState *env, uint32_t n, uint32_t val)
{
    switch (n) {
    case FCR_FPECR:
        env->fcr[n] = val & 0xff;
        break;
    case FCR_FPSR:
        m88k_set_fpsr(env, val);
        break;
    case FCR_FPCR:
        m88k_set_fpcr(env, val);
        break;
    default:
        /* The others are read-only */
        break;
    }
}
