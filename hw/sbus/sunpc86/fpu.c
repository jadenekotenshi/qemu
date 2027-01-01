/*
 * 86Box's 80-bit floating point for the SunPC card's 5x86
 *
 * The core calculates with the host's doubles. It turns to these functions for
 * divisions with an exception, infinity or NaN, and for all that has an operand
 * too small for a double (an extended denormal). A program can bring that about
 * at any time, so there has to be something behind each of their names.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <86box/86box.h>
#include "../cpu.h"
#include "extF80_addsub.cc"
#include "extF80_class.cc"
#include "extF80_compare.cc"
#include "extF80_div.cc"
#include "extF80_extract.cc"
#include "extF80_mul.cc"
#include "extF80_roundToInt.cc"
#include "extF80_scale.cc"
#include "extF80_sqrt.cc"
#include "extF80_to_f32.cc"
#include "extF80_to_f64.cc"
#include "extF80_to_i32.cc"
#include "extF80_to_i64.cc"
#include "f32_to_extF80.cc"
#include "f64_to_extF80.cc"
#include "i32_to_extF80.cc"
#include "i64_to_extF80.cc"
#include "isNaN.cc"
#include "isSignalingNaN.cc"
#include "s_addMagsExtF80.cc"
#include "s_approxRecipSqrt32_1.c"
#include "s_approxRecipSqrt_1Ks.c"
#include "s_commonNaNToExtF80UI.cc"
#include "s_commonNaNToF32UI.c"
#include "s_commonNaNToF64UI.c"
#include "s_normRoundPackToExtF80.cc"
#include "s_normSubnormalExtF80Sig.cc"
#include "s_normSubnormalF32Sig.c"
#include "s_normSubnormalF64Sig.c"
#include "s_packToExtF80.cc"
#include "s_propagateNaNExtF80UI.cc"
#include "s_roundPackToExtF80.cc"
#include "s_roundPackToF32.c"
#include "s_roundPackToF64.c"
#include "s_roundToI32.c"
#include "s_roundToI64.c"
#include "s_subMagsExtF80.cc"
#include "softfloat-specialize.c"
#include "softfloat-specialize.h"
#include "fpu_trans.h"

/* consts.cc, which is C++ */
#define CONST80(name, exp, sig) \
    const floatx80 name = { .signExp = exp, .signif = UINT64_C(sig) }
CONST80(Const_Z, 0, 0);
CONST80(Const_1, 0x3fff, 0x8000000000000000);
CONST80(Const_L2T, 0x4000, 0xd49a784bcd1b8afe);
CONST80(Const_L2E, 0x3fff, 0xb8aa3b295c17f0bc);
CONST80(Const_PI, 0x4000, 0xc90fdaa22168c235);
CONST80(Const_LG2, 0x3ffd, 0x9a209a84fbcff799);
CONST80(Const_LN2, 0x3ffe, 0xb17217f7d1cf79ac);
static CONST80(default_nan, 0xffff, 0xc000000000000000);

/*
 * The rest is C++ in 86Box too. The core comes here only with an extended
 * denormal, so what is needed is what the functions are next to zero.
 */

static bool is_denormal(floatx80 a)
{
    return !(a.signExp & 0x7fff) && a.signif;
}

static double to_double(floatx80 a)
{
    struct softfloat_status_t quiet = { .extF80_roundingPrecision = 80,
                                        .softfloat_exceptionMasks = 0x3f };
    union { uint64_t u; double d; } v = { .u = extF80_to_f64(a, &quiet) };

    return v.d;
}

static floatx80 from_double(double d, struct softfloat_status_t *status)
{
    struct softfloat_status_t quiet = { .extF80_roundingPrecision = 80,
                                        .softfloat_exceptionMasks = 0x3f };
    union { double d; uint64_t u; } v = { .d = d };

    softfloat_raiseFlags(status, isnan(d) ? softfloat_flag_invalid :
                                 softfloat_flag_denormal |
                                 softfloat_flag_inexact);
    return isnan(d) ? default_nan : f64_to_extF80(v.u, &quiet);
}

/* b * log; a denormal is 0 as a double, but times infinity it is infinity */
static double times_log(floatx80 b, double log, bool log_denormal)
{
    double y = to_double(b);

    if (isinf(log) && is_denormal(b)) {
        y = copysign(1, y);
    }
    if (isinf(y) && log_denormal) {
        log = copysign(1, log);
    }
    return y * log;
}

/* If one of the two is a NaN the result is, too */
static bool nan_operand(floatx80 a, floatx80 b, floatx80 *r,
                        struct softfloat_status_t *status)
{
    if (!extF80_isNaN(a) && !extF80_isNaN(b)) {
        return false;
    }
    *r = softfloat_propagateNaNExtF80UI(a.signExp, a.signif, b.signExp,
                                        b.signif, status);
    return true;
}

int fsincos(floatx80 a, floatx80 *sin_a, floatx80 *cos_a,
            struct softfloat_status_t *status)
{
    softfloat_raiseFlags(status, softfloat_flag_denormal |
                                 softfloat_flag_inexact);
    if (sin_a) {
        *sin_a = a;
    }
    if (cos_a) {
        *cos_a = Const_1;
    }
    return 0;
}

int fsin(floatx80 *a, struct softfloat_status_t *status)
{
    return fsincos(*a, a, NULL, status);
}

int fcos(floatx80 *a, struct softfloat_status_t *status)
{
    return fsincos(*a, NULL, a, status);
}

int ftan(floatx80 *a, struct softfloat_status_t *status)
{
    return fsincos(*a, a, NULL, status);
}

/* The arc tangent of b / a */
floatx80 fpatan(floatx80 a, floatx80 b, struct softfloat_status_t *status)
{
    double x = to_double(a), y = to_double(b);
    floatx80 r;

    if (nan_operand(a, b, &r, status)) {
        return r;
    }
    if (!((a.signExp | b.signExp) & 0x7fff)) {
        x = copysign(a.signif, x);
        y = copysign(b.signif, y);
    }
    return from_double(atan2(y, x), status);
}

/* 2^a - 1 */
floatx80 f2xm1(floatx80 a, struct softfloat_status_t *status)
{
    return from_double(to_double(a) * M_LN2, status);
}

floatx80 f2xm1_387(floatx80 a, struct softfloat_status_t *status)
{
    return f2xm1(a, status);
}

/* b * log2(a) */
floatx80 fyl2x(floatx80 a, floatx80 b, struct softfloat_status_t *status)
{
    double x = to_double(a);
    floatx80 r;

    if (nan_operand(a, b, &r, status)) {
        return r;
    }
    if (is_denormal(a)) {
        x = a.signExp ? NAN : log2(a.signif) - (0x3ffe + 63);
    } else {
        x = log2(x);
    }
    return from_double(times_log(b, x, false), status);
}

/* b * log2(a + 1) */
floatx80 fyl2xp1(floatx80 a, floatx80 b, struct softfloat_status_t *status)
{
    floatx80 r;

    if (nan_operand(a, b, &r, status)) {
        return r;
    }
    return from_double(times_log(b, log1p(to_double(a)) / M_LN2,
                                 is_denormal(a)), status);
}

/* A remainder, always the final one, with the low bits of the quotient */
static int denormal_remainder(floatx80 a, floatx80 b, floatx80 *r, uint64_t *q,
                              bool nearest, struct softfloat_status_t *status)
{
    int exp_a = a.signExp & 0x7fff, exp_b = b.signExp & 0x7fff;
    uint64_t rem;

    *q = 0;
    if (nan_operand(a, b, r, status)) {
        return -1;
    }
    if (exp_a == 0x7fff || !b.signif) {
        softfloat_raiseFlags(status, softfloat_flag_invalid);
        *r = default_nan;
        return -1;
    }
    softfloat_raiseFlags(status, softfloat_flag_denormal);
    if (exp_b) {
        /* a is the denormal, and less than half of b */
        *r = a;
        return 0;
    }
    /* long division; a denormal has the exponent of 1 */
    rem = a.signif % b.signif;
    *q = a.signif / b.signif;
    for (int i = 1; i < exp_a; i++) {
        bool carry = rem >> 63;

        rem <<= 1;
        *q <<= 1;
        if (carry || rem >= b.signif) {
            rem -= b.signif;
            *q |= 1;
        }
    }
    *r = a;
    if (nearest && (rem > b.signif - rem ||
                    (rem == b.signif - rem && (*q & 1)))) {
        rem = b.signif - rem;
        r->signExp ^= 0x8000;
        ++*q;
    }
    r->signExp = (r->signExp & 0x8000) | rem >> 63;
    r->signif = rem;
    return 0;
}

int floatx80_remainder(floatx80 a, floatx80 b, floatx80 *r, uint64_t *q,
                       struct softfloat_status_t *status)
{
    return denormal_remainder(a, b, r, q, false, status);
}

int floatx80_ieee754_remainder(floatx80 a, floatx80 b, floatx80 *r,
                               uint64_t *q, struct softfloat_status_t *status)
{
    return denormal_remainder(a, b, r, q, true, status);
}
