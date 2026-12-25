/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Helpers for floating point instructions.
 *
 * Fixes applied:
 * 1. Fixed inverted status flag condition in check_float_exceptions
 * 2. Removed incorrect infinity->invalid raise in ieee_input (IEEE mode)
 * 3. Fixed flush_to_zero to only require UNDZ, not UNFD+UNDZ
 */

#include "qemu/osdep.h"
#include <float.h>
#include <math.h>
#include "accel/tcg/cpu-loop.h"
#include "exec/helper-proto.h"
#include "fpu_helper.h"
#include "cpu.h"
#include "internals.h"
#include "instmap.h"
#include "syndrome.h"

static inline int alpha_fpcr_dyn_rounding_mode(uint32_t fpcr)
{
    static const FloatRoundMode rounding_mode_map[] = {
        [FPCR_DYN_RM_CHOPPED] = float_round_to_zero,
        [FPCR_DYN_RM_MINUS]   = float_round_down,
        [FPCR_DYN_RM_NORMAL]  = float_round_nearest_even,
        [FPCR_DYN_RM_PLUS]    = float_round_up,
    };
    return rounding_mode_map[(fpcr >> FPCR_DYN_SHIFT) & 3];
}

void alpha_cpu_set_fpcr(CPUAlphaState *env, uint64_t val)
{
    uint32_t fpcr = (val >> 32) & FPCR_MASK;

    /* Mask off the precise disable bits when not supported. */
    if (!cpu_amask_feature(trap, env_archcpu(env))) {
        fpcr &= ~FPCR_DISABLE_MASK;
    }

    if (fpcr & FPCR_STATUS_MASK) {
        fpcr |= FPCR_SUM;
    }

    /* Break apart the FPCR value. */
    env->fpcr = fpcr;
    env->fpcr_dyn_round = alpha_fpcr_dyn_rounding_mode(fpcr);

    /*
     * UNDZ alone controls whether underflowed results are flushed
     * to zero. UNFD separately controls whether underflow traps
     * are disabled. The original code required both bits, which
     * prevented denormal flushing when UNDZ was set but UNFD
     * was clear - causing incorrect results in programs like
     * Pinball that rely on proper denormal handling.
     */
    env->fpcr_flush_to_zero = !!(fpcr & FPCR_UNDZ);

    set_flush_inputs_to_zero(fpcr & FPCR_DNZ, &env->fp_status);
}

uint64_t alpha_cpu_get_fpcr(CPUAlphaState *env)
{
    return (uint64_t)env->fpcr << 32;
}

static inline int alpha_exceptbits_from_host(int host_bits)
{
    int target_bits = 0;

    if (host_bits & float_flag_invalid) {
        target_bits |= R_ARITH_ISS_INV_MASK;
    }
    if (host_bits & float_flag_overflow) {
        target_bits |= R_ARITH_ISS_FOV_MASK;
    }
    if (host_bits & float_flag_underflow) {
        target_bits |= R_ARITH_ISS_UNF_MASK;
    }
    if (host_bits & float_flag_divbyzero) {
        target_bits |= R_ARITH_ISS_DZE_MASK;
    }
    if (host_bits & float_flag_inexact) {
        target_bits |= R_ARITH_ISS_INE_MASK;
    }
    if (host_bits & float_flag_invalid_cvti) {
        target_bits |= R_ARITH_ISS_IOV_MASK;
    }
    return target_bits;
}

static inline uint32_t alpha_exceptbits_summary_mask(CPUAlphaState *env,
                                                     bool swc)
{
    uint32_t target_bits = 0;

    if (swc) {
        if (env->fpcr & FPCR_INVD) {
            target_bits |= R_ARITH_ISS_INV_MASK;
        }
        if (env->fpcr & FPCR_DZED) {
            target_bits |= R_ARITH_ISS_DZE_MASK;
        }
        if (env->fpcr & FPCR_OVFD) {
            target_bits |= R_ARITH_ISS_FOV_MASK;
        }
        if (env->fpcr & FPCR_UNFD) {
            target_bits |= R_ARITH_ISS_UNF_MASK;
        }
        if (env->fpcr & FPCR_INED) {
            target_bits |= R_ARITH_ISS_INE_MASK;
        }
    }
    return target_bits;
}

static inline uint32_t alpha_fpcr_status(CPUAlphaState *env)
{
    return (env->fpcr & FPCR_STATUS_MASK) >> FPCR_STATUS_SHIFT;
}

static inline int alpha_exceptbits_summary(CPUAlphaState *env, uint32_t qual)
{
    int flags = get_float_exception_flags(&env->fp_status);
    int ret = 0;

    if (unlikely(flags)) {
        ret = alpha_exceptbits_from_host(flags);

        /* A denormal operand reports INV only: see ieee_input().  */
        if (env->fp_denormal_input) {
            ret &= R_ARITH_ISS_INV_MASK;
        }

        /*
         * Deal with flag masks that certain instructions require.
         */
        if ((qual & QUAL_U) == 0) {
            /* Note that QUAL_U == QUAL_V, so ignore either. */
            ret &= ~(R_ARITH_ISS_UNF_MASK |
                     R_ARITH_ISS_IOV_MASK);
        }
        if ((qual & QUAL_I) == 0) {
            ret &= ~(R_ARITH_ISS_INE_MASK);
        }
        if ((qual & QUAL_S) != 0) {
            /*
             * 4.7.7.11 IEEE Denormal Control Bits
             *
             * With DNZ set, an IEEE operation with a denormal operand never
             * generates an overflow, underflow, or inexact result arithmetic
             * trap.
             */
            if (get_flush_inputs_to_zero(&env->fp_status)) {
                ret &= ~(R_ARITH_ISS_UNF_MASK |
                         R_ARITH_ISS_INE_MASK |
                         R_ARITH_ISS_FOV_MASK);
            }
        }
    }
    return ret;
}

/*
 * Check for exceptions after an IEEE operation. QUAL holds the
 * instruction's qualifiers in bits 15:0, and in bits 31:16 its
 * destination F register plus one (0: not known).
 */
static void check_float_exceptions(CPUAlphaState *env, uint32_t qual,
                                  uintptr_t ra)
{
    int rc = (int)(qual >> 16) - 1;
    int flags, shifted;
    uint32_t status, mask;
    uint64_t iss = 0;
    bool swc = qual & QUAL_S;

    qual &= 0xffff;

    status = alpha_fpcr_status(env);
    flags = alpha_exceptbits_summary(env, qual);
    mask = alpha_exceptbits_summary_mask(env, swc);
    shifted = flags >> 1;                           /* shift over SWC bit */

    /*
     * 6.7.1 Status Flags
     *
     * Floating-point exceptions, for which the associated FPCR status bit
     * is clear or for which the associated trap is enabled, result in a
     * hardware trap to the ARITH PALcode routine. The EXC_SUM register
     * contains information to allow this routine to update the FPCR
     * appropriately, and to decide whether to report the exception to the
     * operating system.
     *
     * Fix: The original condition (status & shifted) == shifted fired
     * when status bits were SET, meaning it trapped on already-seen
     * exceptions. Per the spec, we should trap when the status bit is
     * CLEAR (exception is newly occurring). The corrected condition uses
     * ~status to identify bits that are clear in the current FPCR status,
     * meaning this exception has not been previously recorded and therefore
     * requires a trap to let the PALcode update FPCR and notify the OS.
     */
    if ((~status & shifted) != 0) {
        iss |= (uint64_t)(~status & shifted) << R_ARITH_ISS_SET_INV_SHIFT;
    }

    /* Handle masked exception flags. */
    iss |= flags & ~mask;

    /* Take the exception if necessary. */
    if (unlikely(iss)) {
        /* Place the SWC bit into the summary. */
        if (qual & QUAL_S) {
            iss |= R_ARITH_ISS_SWC_MASK;
        }

        alpha_env_reset_float_exceptions(env);

        /*
         * The 21064 takes arithmetic traps late: the instructions after
         * the trigger go on until the trap shadow ends, at a TRAPB or
         * EXCB, and the trap then names the instruction after that.
         * Software completion depends on this: the OS walks back from
         * there to the trigger, and the DEC OSF/1 V3.2B and V3.2C
         * patches for PALcode 1.45 start one instruction further back.
         * An instruction without /S traps at once, as before.
         */
        if (env->implver == IMPLVER_2106x && !alpha_is_pal(env) && rc >= 0) {
            env->arith_pend_iss |= iss;
            env->arith_pend_mask |= BIT_ULL(32 + rc);
            if (qual & QUAL_S) {
                CPUState *cs = env_cpu(env);

                /* As cpu_interrupt() on its own CPU, without the BQL. */
                cpu_set_interrupt(cs, CPU_INTERRUPT_ARITH);
                qatomic_set(&cs->neg.icount_decr.u16.high, -1);
                return;
            }
            env->arith_pend_adj = 4;
            iss = env->arith_pend_iss;
        }
        do_raise_exception_ra(env, EXCP_ARITH, syn_arith(iss), ra);
    }
}

static inline float64 ieee_input(CPUAlphaState *env, float64 val,
                                 uint32_t qual, bool is_cmp)
{
    float_status *fpst = &env->fp_status;

    if (float64_is_denormal(val)) {
        /*
         * The 21064 has no denormal hardware: unless DNZ flushes it, a
         * denormal operand traps with only INV set, and with /S the
         * OS's software completion does the operation.
         */
        if ((qual & QUAL_S) == 0 ||
            !get_flush_inputs_to_zero(fpst)) {
            float_raise(float_flag_invalid, fpst);
            env->fp_denormal_input = true;
        }
        val = float64_squash_input_denormal(val, fpst);
    }
    if (float64_is_any_nan(val)) {
        if (float64_is_signaling_nan(val, fpst)) {
            float_raise(float_flag_invalid, fpst);
            val = float64_silence_nan(val, fpst);
        }
    }
    /*
     * Fix: Removed incorrect infinity -> float_flag_invalid raise.
     *
     * The original code raised float_flag_invalid for any infinity
     * input when is_cmp was false. This is incorrect for IEEE mode:
     * IEEE 754 defines infinity as a valid representable value and
     * arithmetic on infinities (e.g., inf + 1.0, inf * 2.0) is
     * well-defined and should not raise an invalid operation exception.
     *
     * Only specific operations on infinities are invalid per IEEE 754,
     * such as inf - inf or 0 * inf, and softfloat already handles
     * those cases correctly internally. Raising invalid here caused
     * legitimate infinity arithmetic in programs like Internet Explorer's
     * layout engine and Pinball's physics to incorrectly fault.
     *
     * For VAX format operations (which do not support infinity),
     * the invalid raise belongs in a separate vax_input() path,
     * not here in the IEEE path.
     */
    return val;
}

uint64_t HELPER(ieee_lds)(uint32_t f32)
{
    return ieee_single_to_register(f32);
}

uint32_t HELPER(ieee_sts)(uint64_t f64)
{
    return ieee_register_to_single(f64);
}

uint64_t HELPER(ieee_cvtst)(CPUAlphaState *env, uint64_t val, uint32_t qual)
{
    float_status *fpst = &env->fp_status;
    float64 input, ret;

    alpha_env_begin_float_op(env, qual);
    input = ieee_input(env, val, qual, false);
    ret = float32_to_float64(ieee_register_to_single(input), fpst);
    return ret;
}

uint64_t HELPER(ieee_cvtts)(CPUAlphaState *env, uint64_t val, uint32_t qual)
{
    float_status *fpst = &env->fp_status;
    float64 input;
    float32 ret;

    alpha_env_begin_float_op(env, qual);
    input = ieee_input(env, val, qual, false);
    ret = float64_to_float32(input, fpst);
    return ieee_single_to_register(ret);
}

uint64_t HELPER(ieee_cvtqs)(CPUAlphaState *env, uint64_t val, uint32_t qual)
{
    float32 ret;

    alpha_env_begin_float_op(env, qual);
    ret = int64_to_float32(val, &env->fp_status);
    return ieee_single_to_register(ret);
}

uint64_t HELPER(ieee_cvtqt)(CPUAlphaState *env, uint64_t val, uint32_t qual)
{
    float64 ret;

    alpha_env_begin_float_op(env, qual);
    ret = int64_to_float64(val, &env->fp_status);
    return ret;
}

uint64_t HELPER(ieee_cvtql)(CPUAlphaState *env, uint64_t val, uint32_t qual)
{
    float_status *fpst = &env->fp_status;

    alpha_env_begin_float_op(env, qual);
    if (unlikely(val != (int32_t)val)) {
        float_raise(float_flag_invalid_cvti | float_flag_inexact, fpst);
    }

    return ((extract64(val, 30, 2)) << 62) |
            (extract64(val, 0, 30) << 29);
}

uint64_t HELPER(ieee_cvttq)(CPUAlphaState *env, uint64_t val, uint32_t qual)
{
    float_status *fpst = &env->fp_status;
    FloatRoundMode mode = get_float_rounding_mode(fpst);
    float64 input;
    int64_t ret;

    alpha_env_begin_float_op(env, qual);
    input = ieee_input(env, val, qual, false);
    ret = float64_to_int64_modulo(input, mode, fpst);

    /*
     * softfloat reports each overflow as an invalid operation too. Here only
     * an infinity is one: a finite value that does not fit is an integer
     * overflow, which traps only with /V.
     */
    if (get_float_exception_flags(fpst) & float_flag_invalid_cvti) {
        set_float_exception_flags(float64_is_infinity(input) ?
                                  float_flag_invalid :
                                  float_flag_invalid_cvti | float_flag_inexact,
                                  fpst);
    }
    return ret;
}

#define GEN_HELPER_FCMP(NAME, CMPFN)                        \
uint64_t HELPER(NAME)(CPUAlphaState *env, uint64_t a,       \
                      uint64_t b, uint32_t qual)            \
{                                                           \
    float_status *fpst = &env->fp_status;                   \
    float64 lhs, rhs, ret;                                  \
                                                            \
    alpha_env_begin_float_op(env, qual);                    \
    lhs = ieee_input(env, a, qual, true);                  \
    rhs = ieee_input(env, b, qual, true);                  \
    if (CMPFN(lhs, rhs, fpst)) {                            \
        ret = float64_two;                                  \
    } else {                                                \
        ret = 0;                                            \
    }                                                       \
    return ret;                                             \
}

GEN_HELPER_FCMP(ieee_cmptun, float64_unordered_quiet)
GEN_HELPER_FCMP(ieee_cmpteq, float64_eq_quiet)
GEN_HELPER_FCMP(ieee_cmptle, float64_le_quiet)
GEN_HELPER_FCMP(ieee_cmptlt, float64_lt_quiet)

/*
 * The IEEE helpers only compute the result and leave the exception
 * flags in fp_status.  translate.c calls check_float_exceptions after
 * the result is in the destination register, as on the hardware: the
 * 21064 writes the register and traps after it, and the DEC OSF/1
 * trap handler reads the result there.  A trap raised in here would
 * leave the old value in the register, and these helpers are
 * TCG_CALL_NO_RWG, so the CPU state would not be up to date either.
 */
#define GEN_HELPER_BINOP_S(NAME, FN)                        \
uint64_t HELPER(NAME)(CPUAlphaState *env, uint64_t a,       \
                      uint64_t b, uint32_t qual)            \
{                                                           \
    float_status *fpst = &env->fp_status;                   \
    float64 input1, input2;                                 \
    float32 lhs, rhs, ret;                                  \
                                                            \
    alpha_env_begin_float_op(env, qual);                    \
    input1 = ieee_input(env, a, qual, false);              \
    input2 = ieee_input(env, b, qual, false);              \
    lhs = ieee_register_to_single(input1);                  \
    rhs = ieee_register_to_single(input2);                  \
    ret = FN(lhs, rhs, fpst);                               \
    return ieee_single_to_register(ret);                    \
}

#define GEN_HELPER_UNOP_S(NAME, FN)                         \
uint64_t HELPER(NAME)(CPUAlphaState *env, uint64_t a,       \
                      uint32_t qual)                        \
{                                                           \
    float_status *fpst = &env->fp_status;                   \
    float64 input;                                          \
    float32 lhs, ret;                                       \
                                                            \
    alpha_env_begin_float_op(env, qual);                    \
    input = ieee_input(env, a, qual, false);               \
    lhs = ieee_register_to_single(input);                   \
    ret = FN(lhs, fpst);                                    \
    return ieee_single_to_register(ret);                    \
}

GEN_HELPER_BINOP_S(ieee_adds, float32_add)
GEN_HELPER_BINOP_S(ieee_subs, float32_sub)
GEN_HELPER_BINOP_S(ieee_muls, float32_mul)
GEN_HELPER_BINOP_S(ieee_divs, float32_div)
GEN_HELPER_UNOP_S(ieee_sqrts, float32_sqrt)

#define GEN_HELPER_BINOP_T(NAME, FN)                        \
uint64_t HELPER(NAME)(CPUAlphaState *env, uint64_t a,       \
                      uint64_t b, uint32_t qual)            \
{                                                           \
    float_status *fpst = &env->fp_status;                   \
    float64 lhs, rhs, ret;                                  \
                                                            \
    alpha_env_begin_float_op(env, qual);                    \
    lhs = ieee_input(env, a, qual, false);                 \
    rhs = ieee_input(env, b, qual, false);                 \
    ret = FN(lhs, rhs, fpst);                               \
    return ret;                                             \
}

#define GEN_HELPER_UNOP_T(NAME, FN)                         \
uint64_t HELPER(NAME)(CPUAlphaState *env, uint64_t a,       \
                      uint32_t qual)                        \
{                                                           \
    float_status *fpst = &env->fp_status;                   \
    float64 lhs, ret;                                       \
                                                            \
    alpha_env_begin_float_op(env, qual);                    \
    lhs = ieee_input(env, a, qual, false);                 \
    ret = FN(lhs, fpst);                                    \
    return ret;                                             \
}

GEN_HELPER_BINOP_T(ieee_addt, float64_add)
GEN_HELPER_BINOP_T(ieee_subt, float64_sub)
GEN_HELPER_BINOP_T(ieee_mult, float64_mul)
GEN_HELPER_BINOP_T(ieee_divt, float64_div)
GEN_HELPER_UNOP_T(ieee_sqrtt, float64_sqrt)

/*
 * Fast versions of the IEEE operations, for round to nearest without /I.
 * They use the host's arithmetic and return IEEE_FAST_SLOW, for the full
 * helper above to do the work, unless it is sure that only an inexact
 * result could be reported: all operands are zero or normal, and so is
 * the result, and a zero is exact.
 */
#if FLT_EVAL_METHOD == 0 && !defined(__FAST_MATH__)
#define FAST_FP                 true
#else
#define FAST_FP                 false
#endif

typedef union {
    uint64_t i;
    double f;
} FastT;

typedef union {
    uint32_t i;
    float f;
} FastS;

/* Not a denormal. Infinities and NaNs show in the result. */
static inline bool fast_in_t(uint64_t x)
{
    return (x << 1) == 0 || extract64(x, 52, 11) != 0;
}

static inline bool fast_in_s(uint32_t x)
{
    return (x << 1) == 0 || extract32(x, 23, 8) != 0;
}

/*
 * A normal number. The smallest is not good enough: it may be a smaller one,
 * rounded up.
 */
static inline bool fast_out_t(uint64_t x)
{
    return (x << 1) - UINT64_C(0x0020000000000001) <
           UINT64_C(0xffe0000000000000) - UINT64_C(0x0020000000000001);
}

static inline bool fast_out_s(uint32_t x)
{
    return (x << 1) - 0x01000001u < 0xff000000u - 0x01000001u;
}

/* ZERO: whether a result of 0 is exact, for operands that are not NaN */
#define GEN_FAST_BINOP(NAME, OP, ZERO)                              \
uint64_t HELPER(fast_##NAME##t)(uint64_t a, uint64_t b)             \
{                                                                   \
    FastT x = { .i = a }, y = { .i = b }, r;                        \
                                                                    \
    if (FAST_FP && likely(fast_in_t(a) && fast_in_t(b))) {          \
        r.f = x.f OP y.f;                                           \
        if (likely(fast_out_t(r.i)) || (r.f == 0 && (ZERO))) {      \
            return r.i;                                             \
        }                                                           \
    }                                                               \
    return IEEE_FAST_SLOW;                                          \
}                                                                   \
                                                                    \
uint64_t HELPER(fast_##NAME##s)(uint64_t a, uint64_t b)             \
{                                                                   \
    FastS x = { .i = ieee_register_to_single(a) };                  \
    FastS y = { .i = ieee_register_to_single(b) }, r;               \
                                                                    \
    if (FAST_FP && likely(fast_in_t(a) && fast_in_t(b) &&           \
                          fast_in_s(x.i) && fast_in_s(y.i))) {      \
        r.f = x.f OP y.f;                                           \
        if (likely(fast_out_s(r.i)) || (r.f == 0 && (ZERO))) {      \
            return ieee_single_to_register(r.i);                    \
        }                                                           \
    }                                                               \
    return IEEE_FAST_SLOW;                                          \
}

GEN_FAST_BINOP(add, +, true)
GEN_FAST_BINOP(sub, -, true)
GEN_FAST_BINOP(mul, *, x.f == 0 || y.f == 0)
GEN_FAST_BINOP(div, /, x.f == 0)

uint64_t HELPER(fast_sqrtt)(uint64_t a)
{
    FastT x = { .i = a }, r;

    if (FAST_FP && likely(fast_out_t(a) && !(a >> 63))) {
        r.f = sqrt(x.f);
        return r.i;
    }
    return (a << 1) == 0 ? a : IEEE_FAST_SLOW;
}

uint64_t HELPER(fast_sqrts)(uint64_t a)
{
    FastS x = { .i = ieee_register_to_single(a) }, r;

    if (FAST_FP && likely(fast_out_t(a) && fast_out_s(x.i) && !(a >> 63))) {
        r.f = sqrtf(x.f);
        return ieee_single_to_register(r.i);
    }
    return (a << 1) == 0 ? a : IEEE_FAST_SLOW;
}

#define GEN_FAST_FCMP(NAME, CMP)                                    \
uint64_t HELPER(NAME)(uint64_t a, uint64_t b)                       \
{                                                                   \
    FastT x = { .i = a }, y = { .i = b };                           \
                                                                    \
    if (FAST_FP && likely(fast_in_t(a) && fast_in_t(b) &&           \
                          !isunordered(x.f, y.f))) {                \
        return (CMP) ? float64_two : 0;                             \
    }                                                               \
    return IEEE_FAST_SLOW;                                          \
}

GEN_FAST_FCMP(fast_cmptun, false)
GEN_FAST_FCMP(fast_cmpteq, x.f == y.f)
GEN_FAST_FCMP(fast_cmptlt, x.f < y.f)
GEN_FAST_FCMP(fast_cmptle, x.f <= y.f)

uint64_t HELPER(fast_cvtts)(uint64_t a)
{
    FastT x = { .i = a };
    FastS r;

    if (FAST_FP && likely(fast_in_t(a))) {
        r.f = x.f;
        if (likely(fast_out_s(r.i)) || (a << 1) == 0) {
            return ieee_single_to_register(r.i);
        }
    }
    return IEEE_FAST_SLOW;
}

uint64_t HELPER(fast_cvtst)(uint64_t a)
{
    uint32_t s = ieee_register_to_single(a);

    if (likely(fast_out_t(a) && fast_out_s(s))) {
        return ieee_single_to_register(s);
    }
    return (a << 1) == 0 ? a : IEEE_FAST_SLOW;
}

uint64_t HELPER(fast_cvtqt)(uint64_t a)
{
    FastT r = { .f = (int64_t)a };

    return FAST_FP ? r.i : IEEE_FAST_SLOW;
}

uint64_t HELPER(fast_cvtqs)(uint64_t a)
{
    FastS r = { .f = (int64_t)a };

    return FAST_FP ? ieee_single_to_register(r.i) : IEEE_FAST_SLOW;
}

/* CVTTQ/C, what compilers use for a cast. Its rounding is the host's too. */
uint64_t HELPER(fast_cvttqc)(uint64_t a)
{
    FastT x = { .i = a };

    if (likely(fast_in_t(a) && fabs(x.f) < 0x1p62)) {
        return (int64_t)x.f;
    }
    return IEEE_FAST_SLOW;
}

void HELPER(check_float_exceptions)(CPUAlphaState *env, uint32_t qual)
{
    /* An inexact result alone is not reported without /I. */
    if (likely(!(qual & QUAL_I) &&
               !(get_float_exception_flags(&env->fp_status) &
                 ~float_flag_inexact))) {
        return;
    }
    check_float_exceptions(env, qual, GETPC());
}

/*
 * The end of a 21064 trap shadow (TRAPB or EXCB: ADJ 4; CALL_PAL: ADJ 0):
 * take the arithmetic trap that waits for it.
 */
void HELPER(arith_shadow_end)(CPUAlphaState *env, uint32_t adj)
{
    if (unlikely(env->arith_pend_iss)) {
        env->arith_pend_adj = adj;
        do_raise_exception_ra(env, EXCP_ARITH,
                              syn_arith(env->arith_pend_iss), GETPC());
    }
}

void HELPER(set_rounding_mode)(CPUAlphaState *env, uint32_t val)
{
    set_float_rounding_mode(val, &env->fp_status);
}

void HELPER(set_flush_zero)(CPUAlphaState *env, uint32_t val)
{
    set_flush_to_zero(val, &env->fp_status);
}

void HELPER(set_fpcr)(CPUAlphaState *env, uint64_t val)
{
    alpha_cpu_set_fpcr(env, val);
}

uint64_t HELPER(get_fpcr)(CPUAlphaState *env)
{
    return alpha_cpu_get_fpcr(env);
}
