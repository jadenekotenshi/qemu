/*
 * Compare target/mips/tcg/fpu_fast.h with softfloat: the results and the
 * inexact flag must be the same, and no other flag may be missing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_POISON_H
#error Must define HW_POISON_H to work around TARGET_* poisoning
#endif

#include "qemu/osdep.h"
#include "fpu/softfloat.h"
#include "../../target/mips/tcg/fpu_fast.h"

static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint64_t taken, left;

static uint64_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed * 0x2545f4914f6cdd1dull;
}

/* few bits set, or runs of bits: those give exact results and near misses */
static uint64_t rnd_frac(int bits)
{
    uint64_t f = rnd();

    switch (rnd() >> 61) {
    case 0:
        return 0;
    case 1:
        return f << (rnd() >> 58);
    case 2:
        return BIT_ULL((rnd() >> 32) % bits);
    case 3:
        return -1ull << ((rnd() >> 32) % bits);
    case 4:
        return -1ull >> (64 - (rnd() >> 32) % bits - 1);
    default:
        return f;
    }
}

static uint64_t rnd64(void)
{
    static const uint16_t edge[] = {
        0, 1, 2, 3, 53, 54, 55, 896, 897, 898, 1022, 1023, 1024, 1053, 1054,
        1055, 1149, 1150, 1151, 2043, 2044, 2045, 2046, 2047
    };
    uint64_t r = rnd() >> 32;
    unsigned e;

    switch (r & 3) {
    case 0:
        e = edge[(r >> 2) % ARRAY_SIZE(edge)];
        break;
    case 1:
        e = (r >> 2) & 0x7ff;
        break;
    default:
        e = 1023 - 32 + ((r >> 2) & 63);
        break;
    }
    return deposit64(rnd_frac(52), 52, 12, e | (r >> 31) << 11);
}

static uint32_t rnd32(void)
{
    static const uint8_t edge[] = {
        0, 1, 2, 3, 23, 24, 25, 126, 127, 128, 157, 158, 159, 251, 252, 253,
        254, 255
    };
    uint64_t r = rnd() >> 32;
    unsigned e;

    switch (r & 3) {
    case 0:
        e = edge[(r >> 2) % ARRAY_SIZE(edge)];
        break;
    case 1:
        e = (r >> 2) & 0xff;
        break;
    default:
        e = 127 - 16 + ((r >> 2) & 31);
        break;
    }
    return deposit32(rnd_frac(23), 23, 9, e | (r >> 31) << 8);
}

static void check(const char *name, uint64_t a, uint64_t b, bool fast,
                  uint64_t res, bool inexact, uint64_t want, float_status *st)
{
    int flags = get_float_exception_flags(st);

    set_float_exception_flags(0, st);
    if (!fast) {
        left++;
        return;
    }
    taken++;
    if (res != want || flags != (inexact ? float_flag_inexact : 0)) {
        fprintf(stderr, "%s %016" PRIx64 " %016" PRIx64 ": %016" PRIx64
                " inexact %d, softfloat says %016" PRIx64 " flags %x\n",
                name, a, b, res, inexact, want, flags);
        exit(1);
    }
}

#define OP2(type, fast_fn, soft_fn, a, b)                                   \
    do {                                                                    \
        type res = 0;                                                       \
        bool inexact = false;                                               \
        bool ok = fast_fn(a, b, &res, &inexact);                            \
        check(#fast_fn, a, b, ok, res, inexact, (type)soft_fn(a, b, &st),   \
              &st);                                                         \
    } while (0)

#define OP1(type, fast_fn, soft_fn, a)                                      \
    do {                                                                    \
        type res = 0;                                                       \
        bool inexact = false;                                               \
        bool ok = fast_fn(a, &res, &inexact);                               \
        check(#fast_fn, a, 0, ok, res, inexact, (type)soft_fn(a, &st),      \
              &st);                                                         \
    } while (0)

int main(int argc, char **argv)
{
    uint64_t count = argc > 1 ? strtoull(argv[1], NULL, 0) : 20000000;
    float_status st = { 0 };
    uint64_t i;

    if (!MIPS_FPU_FAST) {
        return 77;
    }
    set_float_rounding_mode(float_round_nearest_even, &st);
    set_float_2nan_prop_rule(float_2nan_prop_s_ab, &st);
    set_float_default_nan_pattern(0b01000000, &st);
    set_float_detect_tininess(float_tininess_before_rounding, &st);
    set_float_ftz_detection(float_ftz_before_rounding, &st);
    if (argc > 2) {
        seed ^= strtoull(argv[2], NULL, 0);
    }

    for (i = 0; i < count; i++) {
        uint64_t a = rnd64(), b = rnd64();
        uint32_t c = rnd32(), d = rnd32();

        /* sums that cancel, products and quotients that come out exact */
        switch (i & 7) {
        case 1:
            b = a + (int64_t)(rnd() >> 60) - 8;
            d = c + (int32_t)(rnd() >> 60) - 8;
            break;
        case 2:
            b ^= (a ^ b) & (0xfffull << 52);
            d ^= (c ^ d) & (0x1ffu << 23);
            break;
        case 3:
            a = float64_mul(a & ~0x3ffffffull, b & ~0x3ffffffull, &st);
            b &= ~0x3ffffffull;
            c = float32_mul(c & ~0xfff, d & ~0xfff, &st);
            d &= ~0xfff;
            set_float_exception_flags(0, &st);
            break;
        }
        OP2(uint64_t, fast_add64, float64_add, a, b);
        OP2(uint64_t, fast_sub64, float64_sub, a, b);
        OP2(uint64_t, fast_mul64, float64_mul, a, b);
        OP2(uint64_t, fast_div64, float64_div, a, b);
        OP2(uint32_t, fast_add32, float32_add, c, d);
        OP2(uint32_t, fast_sub32, float32_sub, c, d);
        OP2(uint32_t, fast_mul32, float32_mul, c, d);
        OP2(uint32_t, fast_div32, float32_div, c, d);
        if ((i & 7) == 3) {
            a = float64_mul(b, b, &st);
            c = float32_mul(d, d, &st);
            set_float_exception_flags(0, &st);
        }
        OP1(uint64_t, fast_sqrt64, float64_sqrt, a);
        OP1(uint32_t, fast_sqrt32, float32_sqrt, c);
        OP1(uint64_t, fast_f32_to_f64, float32_to_float64, c);
        OP1(uint32_t, fast_f64_to_f32, float64_to_float32, a);
        OP1(uint64_t, fast_i32_to_f64, int32_to_float64, (uint32_t)b);
        OP1(uint32_t, fast_i32_to_f32, int32_to_float32, (uint32_t)b);
        OP1(uint32_t, fast_f64_trunc_i32, float64_to_int32_round_to_zero, b);
        OP1(uint32_t, fast_f32_trunc_i32, float32_to_int32_round_to_zero, d);
    }
    printf("%" PRIu64 " results compared, %" PRIu64 " left to softfloat\n",
           taken, left);
    return taken > left ? 0 : 1;
}
