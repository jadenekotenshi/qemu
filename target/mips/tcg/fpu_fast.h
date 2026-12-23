/*
 * MIPS floating point on the host's FPU.
 *
 * MIPS shows what each operation did in the Cause field of FCR31, so
 * softfloat's flags are cleared before each one. softfloat only takes its own
 * path through the host's FPU when the inexact flag is set already, so for
 * MIPS it never does.
 *
 * Here the host's FPU makes the result, and the inexact flag is worked out
 * from the operands and the result. That is possible because the host rounds
 * to nearest as well: the error of a sum is a number of the same format, and
 * a product or a quotient is exact if the integers multiply out. Each
 * function returns false for what it leaves to softfloat: NaNs, infinities,
 * denormals, and results that overflow or come close to being denormal. The
 * only flag that a result from here can have is inexact.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef MIPS_TCG_FPU_FAST_H
#define MIPS_TCG_FPU_FAST_H

#include <math.h>
#include <float.h>
#include "qemu/host-utils.h"

#if defined(__FAST_MATH__) || (defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD != 0)
#define MIPS_FPU_FAST 0
#else
#define MIPS_FPU_FAST 1
#endif

typedef union {
    uint64_t i;
    double f;
} FastF64;

typedef union {
    uint32_t i;
    float f;
} FastF32;

static inline unsigned fast_exp64(uint64_t a)
{
    return extract64(a, 52, 11);
}

static inline unsigned fast_exp32(uint32_t a)
{
    return extract32(a, 23, 8);
}

/* zero, or a normal number */
static inline bool fast_zon64(uint64_t a)
{
    return fast_exp64(a) - 1 < 0x7fe || !(a << 1);
}

static inline bool fast_zon32(uint32_t a)
{
    return fast_exp32(a) - 1 < 0xfe || !(a << 1);
}

/* a normal number, and not next to the denormals: they round differently */
static inline bool fast_safe64(uint64_t a)
{
    return fast_exp64(a) - 2 < 0x7fd;
}

static inline bool fast_safe32(uint32_t a)
{
    return fast_exp32(a) - 2 < 0xfd;
}

static inline uint64_t fast_frac64(uint64_t a)
{
    return deposit64(a, 52, 12, 1);
}

/* ---- Sums: the error comes from Knuth's TwoSum ------------------------- */

static inline bool fast_add64(uint64_t a, uint64_t b, uint64_t *res,
                              bool *inexact)
{
    FastF64 x = { .i = a }, y = { .i = b }, r;
    double t;

    /* near the largest number, the steps of TwoSum can overflow */
    if (!fast_zon64(a) || !fast_zon64(b) || fast_exp64(a) > 0x7fc ||
        fast_exp64(b) > 0x7fc) {
        return false;
    }
    r.f = x.f + y.f;
    if (!fast_zon64(r.i)) {
        return false;
    }
    t = r.f - x.f;
    *inexact = (x.f - (r.f - t)) + (y.f - t) != 0;
    *res = r.i;
    return true;
}

static inline bool fast_add32(uint32_t a, uint32_t b, uint32_t *res,
                              bool *inexact)
{
    FastF32 x = { .i = a }, y = { .i = b }, r;
    float t;

    if (!fast_zon32(a) || !fast_zon32(b) || fast_exp32(a) > 0xfc ||
        fast_exp32(b) > 0xfc) {
        return false;
    }
    r.f = x.f + y.f;
    if (!fast_zon32(r.i)) {
        return false;
    }
    t = r.f - x.f;
    *inexact = (x.f - (r.f - t)) + (y.f - t) != 0;
    *res = r.i;
    return true;
}

static inline bool fast_sub64(uint64_t a, uint64_t b, uint64_t *res,
                              bool *inexact)
{
    return fast_add64(a, b ^ BIT_ULL(63), res, inexact);
}

static inline bool fast_sub32(uint32_t a, uint32_t b, uint32_t *res,
                              bool *inexact)
{
    return fast_add32(a, b ^ BIT(31), res, inexact);
}

/* ---- Products, quotients and roots ------------------------------------- */

/*
 * For doubles, the 53-bit fractions are compared as integers modulo 2^64.
 * A rounded quotient or root is less than one unit of its last place away
 * from the exact one, so the two sides are less than 2^54 apart, and equal if
 * their low 64 bits are.
 */
static inline bool fast_mul64(uint64_t a, uint64_t b, uint64_t *res,
                              bool *inexact)
{
    FastF64 x = { .i = a }, y = { .i = b }, r;

    if (!fast_zon64(a) || !fast_zon64(b)) {
        return false;
    }
    r.f = x.f * y.f;
    if (fast_safe64(r.i)) {
        /* 105 bits, or 106: all but the first 53 must be 0 */
        unsigned more = fast_exp64(r.i) + 1023 - fast_exp64(a) - fast_exp64(b);

        *inexact = ctz64(fast_frac64(a)) + ctz64(fast_frac64(b)) < 52 + more;
    } else if (!(a << 1) || !(b << 1)) {
        *inexact = false;
    } else {
        return false;
    }
    *res = r.i;
    return true;
}

static inline bool fast_mul32(uint32_t a, uint32_t b, uint32_t *res,
                              bool *inexact)
{
    FastF32 x = { .i = a }, y = { .i = b }, r;
    double exact;

    if (!fast_zon32(a) || !fast_zon32(b)) {
        return false;
    }
    exact = (double)x.f * y.f;
    r.f = exact;
    if (!fast_safe32(r.i) && (a << 1) && (b << 1)) {
        return false;
    }
    *inexact = r.f != exact;
    *res = r.i;
    return true;
}

static inline bool fast_div64(uint64_t a, uint64_t b, uint64_t *res,
                              bool *inexact)
{
    FastF64 x = { .i = a }, y = { .i = b }, r;

    if (!fast_zon64(a) || fast_exp64(b) - 1 >= 0x7fe) {
        return false;
    }
    r.f = x.f / y.f;
    if (fast_safe64(r.i)) {
        unsigned shift = fast_exp64(a) - fast_exp64(b) - fast_exp64(r.i) + 1075;

        *inexact = fast_frac64(r.i) * fast_frac64(b) !=
                   fast_frac64(a) << (shift & 63);
    } else if (!(a << 1)) {
        *inexact = false;
    } else {
        return false;
    }
    *res = r.i;
    return true;
}

static inline bool fast_div32(uint32_t a, uint32_t b, uint32_t *res,
                              bool *inexact)
{
    FastF32 x = { .i = a }, y = { .i = b }, r;

    if (!fast_zon32(a) || fast_exp32(b) - 1 >= 0xfe) {
        return false;
    }
    r.f = x.f / y.f;
    if (!fast_safe32(r.i) && (a << 1)) {
        return false;
    }
    *inexact = (double)r.f * y.f != x.f;
    *res = r.i;
    return true;
}

static inline bool fast_sqrt64(uint64_t a, uint64_t *res, bool *inexact)
{
    FastF64 x = { .i = a }, r;

    if (fast_exp64(a) - 1 >= 0x7fe || (a >> 63)) {
        return false;
    }
    r.f = sqrt(x.f);
    *inexact = fast_frac64(r.i) * fast_frac64(r.i) !=
               fast_frac64(a) << ((fast_exp64(a) - 2 * fast_exp64(r.i) + 1075) &
                                  63);
    *res = r.i;
    return true;
}

static inline bool fast_sqrt32(uint32_t a, uint32_t *res, bool *inexact)
{
    FastF32 x = { .i = a }, r;

    if (fast_exp32(a) - 1 >= 0xfe || (a >> 31)) {
        return false;
    }
    r.f = sqrtf(x.f);
    *inexact = (double)r.f * r.f != x.f;
    *res = r.i;
    return true;
}

/* ---- Conversions ------------------------------------------------------- */

static inline bool fast_f32_to_f64(uint32_t a, uint64_t *res, bool *inexact)
{
    FastF32 x = { .i = a };
    FastF64 r;

    if (!fast_zon32(a)) {
        return false;
    }
    r.f = x.f;
    *inexact = false;
    *res = r.i;
    return true;
}

static inline bool fast_f64_to_f32(uint64_t a, uint32_t *res, bool *inexact)
{
    FastF64 x = { .i = a };
    FastF32 r;

    if (!fast_zon64(a)) {
        return false;
    }
    r.f = x.f;
    if (!fast_safe32(r.i) && (a << 1)) {
        return false;
    }
    *inexact = r.f != x.f;
    *res = r.i;
    return true;
}

static inline bool fast_i32_to_f64(uint32_t a, uint64_t *res, bool *inexact)
{
    FastF64 r = { .f = (int32_t)a };

    *inexact = false;
    *res = r.i;
    return true;
}

static inline bool fast_i32_to_f32(uint32_t a, uint32_t *res, bool *inexact)
{
    double exact = (int32_t)a;
    FastF32 r = { .f = exact };

    *inexact = r.f != exact;
    *res = r.i;
    return true;
}

/* to an integer, towards zero */
static inline bool fast_f64_trunc_i32(uint64_t a, uint32_t *res, bool *inexact)
{
    FastF64 x = { .i = a };
    int32_t r;

    if (!fast_zon64(a) || !(fabs(x.f) < 0x1p31)) {
        return false;
    }
    r = x.f;
    *inexact = r != x.f;
    *res = r;
    return true;
}

static inline bool fast_f32_trunc_i32(uint32_t a, uint32_t *res, bool *inexact)
{
    FastF32 x = { .i = a };
    int32_t r;

    if (!fast_zon32(a) || !(fabsf(x.f) < 0x1p31f)) {
        return false;
    }
    r = x.f;
    *inexact = r != (double)x.f;
    *res = r;
    return true;
}

#endif
