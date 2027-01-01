/*
 * Motorola 88000 translation
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Reference: MC88100 RISC Microprocessor User's Manual, second edition.
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "tcg/tcg-op.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/qemu-print.h"
#include "exec/log.h"
#include "exec/translator.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"
#include "exec/helper-proto.h"
#include "exec/helper-gen.h"

#define HELPER_H "helper.h"
#include "exec/helper-info.c.inc"
#undef  HELPER_H

/* is_jmp field values */
#define DISAS_EXIT      DISAS_TARGET_0  /* pc is set: back to the main loop */
#define DISAS_LOOKUP    DISAS_TARGET_1  /* pc is set: look for the next TB */
#define DISAS_UPDATE    DISAS_TARGET_2  /* to the main loop, at the next insn */
#define DISAS_SLOT      DISAS_TARGET_3  /* the end of a delay slot */

typedef enum {
    SLOT_NONE,          /* pc + 4 is next */
    SLOT_DYNAMIC,       /* jmp_pc is next */
    SLOT_DIRECT,        /* slot_dest is next, and in jmp_pc */
    SLOT_COND,          /* slot_dest if slot_cond, or else pc + 4 */
} SlotKind;

typedef struct DisasContext {
    DisasContextBase base;

    uint32_t flags;
    int mem_idx;
    bool idle_detect;

    /* The branch before the current instruction, and the one that it is */
    SlotKind slot, new_slot;
    uint32_t slot_dest;
    TCGCond slot_cond;
    TCGv_i32 slot_val;

    /*
     * The operands of the last cmp, as long as its result is in cmp_rd: most
     * branches only test one bit of it.
     */
    int cmp_rd;
    TCGv_i32 cmp_a, cmp_b;

    /* To find a loop which only waits; see is_idle_loop() */
    bool idle_ok;
    uint32_t regs_read, regs_written;
    int loads;
    TCGv_i32 load_addr;
} DisasContext;

static TCGv_i32 cpu_r[32];
static TCGv_i32 cpu_pc;
static TCGv_i32 cpu_jmp_pc;
static TCGv_i32 cpu_dflag;
static TCGv_i32 cpu_cf;

static int times_4(DisasContext *dc, int x)
{
    return x * 4;
}

/* Include the auto-generated decoder.  */
#include "decode-insns.c.inc"

void m88k_translate_init(void)
{
    static const char * const regnames[] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
        "r16", "r17", "r18", "r19", "r20", "r21", "r22", "r23",
        "r24", "r25", "r26", "r27", "r28", "r29", "r30", "r31",
    };

    /* r0 is always zero, and never written */
    for (int i = 1; i < 32; i++) {
        cpu_r[i] = tcg_global_mem_new_i32(tcg_env, offsetof(CPUM88KState, r[i]),
                                          regnames[i]);
    }
    cpu_pc = tcg_global_mem_new_i32(tcg_env, offsetof(CPUM88KState, pc), "pc");
    cpu_jmp_pc = tcg_global_mem_new_i32(tcg_env,
                                        offsetof(CPUM88KState, jmp_pc),
                                        "jmp_pc");
    cpu_dflag = tcg_global_mem_new_i32(tcg_env, offsetof(CPUM88KState, dflag),
                                       "dflag");
    cpu_cf = tcg_global_mem_new_i32(tcg_env, offsetof(CPUM88KState, cf), "cf");
}

/* -------- registers -------- */

static TCGv_i32 get_gpr(DisasContext *dc, int n)
{
    if (n == 0) {
        return tcg_constant_i32(0);
    }
    if (!(dc->regs_written & (1u << n))) {
        dc->regs_read |= 1u << n;
    }
    return cpu_r[n];
}

/* Where to put a result for rN; gen_set_gpr() has to follow */
static TCGv_i32 dest_gpr(DisasContext *dc, int n)
{
    return n == 0 ? tcg_temp_new_i32() : cpu_r[n];
}

static void note_write(DisasContext *dc, int n)
{
    dc->regs_written |= 1u << n;
    if (n == dc->cmp_rd) {
        dc->cmp_rd = 0;
    }
}

static void gen_set_gpr(DisasContext *dc, int n, TCGv_i32 val)
{
    note_write(dc, n);
    if (n != 0 && val != cpu_r[n]) {
        tcg_gen_mov_i32(cpu_r[n], val);
    }
}

/* -------- exceptions -------- */

static bool is_super(DisasContext *dc)
{
    return dc->flags & PSR_MODE;
}

static void gen_raise(DisasContext *dc, int excp)
{
    gen_helper_raise(tcg_env, tcg_constant_i32(excp));
}

/* The instruction always fails */
static bool raise_always(DisasContext *dc, int excp)
{
    gen_raise(dc, excp);
    dc->base.is_jmp = DISAS_NORETURN;
    return true;
}

static bool raise_fp_always(DisasContext *dc, int cause)
{
    gen_helper_raise_fp(tcg_env, tcg_constant_i32(cause));
    dc->base.is_jmp = DISAS_NORETURN;
    return true;
}

static void gen_raise_if(DisasContext *dc, TCGCond cond, TCGv_i32 a,
                         TCGv_i32 b, int excp)
{
    TCGLabel *skip = gen_new_label();

    tcg_gen_brcond_i32(tcg_invert_cond(cond), a, b, skip);
    gen_raise(dc, excp);
    gen_set_label(skip);
}

#define CHECK_SUPER(dc)                                 \
    do {                                                \
        if (!is_super(dc)) {                            \
            return raise_always(dc, EXCP_PRIVILEGE);    \
        }                                               \
    } while (0)

#define CHECK_SFU1(dc)                                  \
    do {                                                \
        if ((dc)->flags & PSR_SFD1) {                   \
            return raise_fp_always(dc, FPECR_FUNIMP);   \
        }                                               \
    } while (0)

/* -------- integer unit -------- */

typedef void GenRRR(TCGv_i32, TCGv_i32, TCGv_i32);

static bool do_rrr(DisasContext *dc, arg_rrr *a, GenRRR *fn)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    fn(d, get_gpr(dc, a->a), get_gpr(dc, a->b));
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool do_rrc(DisasContext *dc, int rd, int ra, uint32_t c, GenRRR *fn)
{
    TCGv_i32 d = dest_gpr(dc, rd);

    fn(d, get_gpr(dc, ra), tcg_constant_i32(c));
    gen_set_gpr(dc, rd, d);
    return true;
}

static bool trans_and(DisasContext *dc, arg_rrr *a)
{
    return do_rrr(dc, a, tcg_gen_and_i32);
}

static bool trans_and_c(DisasContext *dc, arg_rrr *a)
{
    return do_rrr(dc, a, tcg_gen_andc_i32);
}

static bool trans_or(DisasContext *dc, arg_rrr *a)
{
    return do_rrr(dc, a, tcg_gen_or_i32);
}

static bool trans_or_c(DisasContext *dc, arg_rrr *a)
{
    return do_rrr(dc, a, tcg_gen_orc_i32);
}

static bool trans_xor(DisasContext *dc, arg_rrr *a)
{
    return do_rrr(dc, a, tcg_gen_xor_i32);
}

static bool trans_xor_c(DisasContext *dc, arg_rrr *a)
{
    return do_rrr(dc, a, tcg_gen_eqv_i32);
}

static bool trans_and_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, 0xffff0000 | a->i, tcg_gen_and_i32);
}

static bool trans_and_u_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i << 16 | 0xffff, tcg_gen_and_i32);
}

static bool trans_mask_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i, tcg_gen_and_i32);
}

static bool trans_mask_u_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i << 16, tcg_gen_and_i32);
}

static bool trans_or_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i, tcg_gen_or_i32);
}

static bool trans_or_u_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i << 16, tcg_gen_or_i32);
}

static bool trans_xor_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i, tcg_gen_xor_i32);
}

static bool trans_xor_u_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i << 16, tcg_gen_xor_i32);
}

static bool trans_addu_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i, tcg_gen_add_i32);
}

static bool trans_subu_i(DisasContext *dc, arg_rri *a)
{
    return do_rrc(dc, a->d, a->a, a->i, tcg_gen_sub_i32);
}

/*
 * Addition and subtraction. The carry of a subtraction is that of adding the
 * complement: it is set if there is no borrow.
 */
static bool do_arith(DisasContext *dc, int rd, TCGv_i32 a, TCGv_i32 b,
                     bool sub, bool ci, bool co, bool trap)
{
    TCGv_i32 zero = tcg_constant_i32(0);
    TCGv_i32 d = tcg_temp_new_i32();
    TCGv_i32 cf = co && trap ? tcg_temp_new_i32() : cpu_cf;
    TCGv_i32 nb = b;

    if (sub && (ci || co)) {
        nb = tcg_temp_new_i32();
        tcg_gen_not_i32(nb, b);
    }

    if (ci && co) {
        tcg_gen_addcio_i32(d, cf, a, nb, cpu_cf);
    } else if (ci) {
        tcg_gen_add_i32(d, a, nb);
        tcg_gen_add_i32(d, d, cpu_cf);
    } else if (co && sub) {
        tcg_gen_sub_i32(d, a, b);
        tcg_gen_setcond_i32(TCG_COND_GEU, cf, a, b);
    } else if (co) {
        tcg_gen_add2_i32(d, cf, a, zero, b, zero);
    } else if (sub) {
        tcg_gen_sub_i32(d, a, b);
    } else {
        tcg_gen_add_i32(d, a, b);
    }

    if (trap) {
        /* Nothing is written if it overflows */
        TCGv_i32 v = tcg_temp_new_i32();
        TCGv_i32 t = tcg_temp_new_i32();

        tcg_gen_xor_i32(v, d, a);
        tcg_gen_xor_i32(t, a, b);
        if (sub) {
            tcg_gen_and_i32(v, v, t);
        } else {
            tcg_gen_andc_i32(v, v, t);
        }
        gen_raise_if(dc, TCG_COND_LT, v, zero, EXCP_OVERFLOW);
        if (co) {
            tcg_gen_mov_i32(cpu_cf, cf);
        }
    }
    if (co) {
        dc->idle_ok = false;
    }
    gen_set_gpr(dc, rd, d);
    return true;
}

static bool trans_addu(DisasContext *dc, arg_arith *a)
{
    return do_arith(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b),
                    false, a->ci, a->co, false);
}

static bool trans_subu(DisasContext *dc, arg_arith *a)
{
    return do_arith(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b),
                    true, a->ci, a->co, false);
}

static bool trans_add(DisasContext *dc, arg_arith *a)
{
    return do_arith(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b),
                    false, a->ci, a->co, true);
}

static bool trans_sub(DisasContext *dc, arg_arith *a)
{
    return do_arith(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b),
                    true, a->ci, a->co, true);
}

static bool trans_add_i(DisasContext *dc, arg_rri *a)
{
    return do_arith(dc, a->d, get_gpr(dc, a->a), tcg_constant_i32(a->i),
                    false, false, false, true);
}

static bool trans_sub_i(DisasContext *dc, arg_rri *a)
{
    return do_arith(dc, a->d, get_gpr(dc, a->a), tcg_constant_i32(a->i),
                    true, false, false, true);
}

/* Multiplication and division use the multiplier of the FPU */
static bool trans_mul(DisasContext *dc, arg_rrr *a)
{
    CHECK_SFU1(dc);
    return do_rrr(dc, a, tcg_gen_mul_i32);
}

static bool trans_mul_i(DisasContext *dc, arg_rri *a)
{
    CHECK_SFU1(dc);
    return do_rrc(dc, a->d, a->a, a->i, tcg_gen_mul_i32);
}

typedef void GenDiv(TCGv_i32, TCGv_env, TCGv_i32, TCGv_i32);

static bool do_div(DisasContext *dc, int rd, TCGv_i32 a, TCGv_i32 b,
                   GenDiv *fn)
{
    TCGv_i32 d = dest_gpr(dc, rd);

    CHECK_SFU1(dc);
    fn(d, tcg_env, a, b);
    gen_set_gpr(dc, rd, d);
    return true;
}

static bool trans_divu(DisasContext *dc, arg_rrr *a)
{
    return do_div(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b),
                  gen_helper_divu);
}

static bool trans_div(DisasContext *dc, arg_rrr *a)
{
    return do_div(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b),
                  gen_helper_div);
}

static bool trans_divu_i(DisasContext *dc, arg_rri *a)
{
    return do_div(dc, a->d, get_gpr(dc, a->a), tcg_constant_i32(a->i),
                  gen_helper_divu);
}

static bool trans_div_i(DisasContext *dc, arg_rri *a)
{
    return do_div(dc, a->d, get_gpr(dc, a->a), tcg_constant_i32(a->i),
                  gen_helper_div);
}

/* The bits of the result of cmp, from bit 2 */
#define CMP_EQ  (1 << 2)
#define CMP_NE  (1 << 3)
#define CMP_GT  (1 << 4)
#define CMP_LE  (1 << 5)
#define CMP_LT  (1 << 6)
#define CMP_GE  (1 << 7)
#define CMP_HI  (1 << 8)
#define CMP_LS  (1 << 9)
#define CMP_LO  (1 << 10)
#define CMP_HS  (1 << 11)

static const TCGCond cmp_bit_cond[12] = {
    [2] = TCG_COND_EQ, [3] = TCG_COND_NE,
    [4] = TCG_COND_GT, [5] = TCG_COND_LE,
    [6] = TCG_COND_LT, [7] = TCG_COND_GE,
    [8] = TCG_COND_GTU, [9] = TCG_COND_LEU,
    [10] = TCG_COND_LTU, [11] = TCG_COND_GEU,
};

static bool do_cmp(DisasContext *dc, int rd, TCGv_i32 a, TCGv_i32 b)
{
    TCGv_i32 s = tcg_temp_new_i32();
    TCGv_i32 u = tcg_temp_new_i32();
    TCGv_i32 ca = tcg_temp_new_i32();
    TCGv_i32 cb = tcg_temp_new_i32();

    tcg_gen_mov_i32(ca, a);
    tcg_gen_mov_i32(cb, b);

    tcg_gen_movcond_i32(TCG_COND_LT, s, ca, cb,
                        tcg_constant_i32(CMP_NE | CMP_LE | CMP_LT),
                        tcg_constant_i32(CMP_NE | CMP_GT | CMP_GE));
    tcg_gen_movcond_i32(TCG_COND_LTU, u, ca, cb,
                        tcg_constant_i32(CMP_LS | CMP_LO),
                        tcg_constant_i32(CMP_HI | CMP_HS));
    tcg_gen_or_i32(s, s, u);
    tcg_gen_movcond_i32(TCG_COND_EQ, s, ca, cb,
                        tcg_constant_i32(CMP_EQ | CMP_LE | CMP_GE |
                                         CMP_LS | CMP_HS), s);
    gen_set_gpr(dc, rd, s);

    dc->cmp_rd = rd;
    dc->cmp_a = ca;
    dc->cmp_b = cb;
    return true;
}

static bool trans_cmp(DisasContext *dc, arg_rrr *a)
{
    return do_cmp(dc, a->d, get_gpr(dc, a->a), get_gpr(dc, a->b));
}

static bool trans_cmp_i(DisasContext *dc, arg_rri *a)
{
    return do_cmp(dc, a->d, get_gpr(dc, a->a), tcg_constant_i32(a->i));
}

/* -------- bit fields -------- */

/* A width of zero means 32 bits */
static uint32_t bf_mask(int w, int o)
{
    return (w ? MAKE_64BIT_MASK(0, w) : 0xffffffff) << o;
}

static bool trans_clr_i(DisasContext *dc, arg_bf *a)
{
    return do_rrc(dc, a->d, a->a, ~bf_mask(a->w, a->o), tcg_gen_and_i32);
}

static bool trans_set_i(DisasContext *dc, arg_bf *a)
{
    return do_rrc(dc, a->d, a->a, bf_mask(a->w, a->o), tcg_gen_or_i32);
}

static bool trans_ext_i(DisasContext *dc, arg_bf *a)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    if (a->w == 0 || a->w + a->o > 32) {
        tcg_gen_sari_i32(d, get_gpr(dc, a->a), a->o);
    } else {
        tcg_gen_sextract_i32(d, get_gpr(dc, a->a), a->o, a->w);
    }
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_extu_i(DisasContext *dc, arg_bf *a)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    if (a->w == 0 || a->w + a->o > 32) {
        tcg_gen_shri_i32(d, get_gpr(dc, a->a), a->o);
    } else {
        tcg_gen_extract_i32(d, get_gpr(dc, a->a), a->o, a->w);
    }
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_mak_i(DisasContext *dc, arg_bf *a)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    if (a->w == 0 || a->w + a->o >= 32) {
        tcg_gen_shli_i32(d, get_gpr(dc, a->a), a->o);
    } else {
        tcg_gen_deposit_z_i32(d, get_gpr(dc, a->a), a->o, a->w);
    }
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_rot_i(DisasContext *dc, arg_bf *a)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    tcg_gen_rotri_i32(d, get_gpr(dc, a->a), a->o);
    gen_set_gpr(dc, a->d, d);
    return true;
}

/* With the width and the offset in a register: o, and sh = (32 - w) & 31 */
static void gen_bf_args(DisasContext *dc, int rb, TCGv_i32 o, TCGv_i32 sh)
{
    TCGv_i32 b = get_gpr(dc, rb);

    if (sh) {
        tcg_gen_extract_i32(sh, b, 5, 5);
        tcg_gen_neg_i32(sh, sh);
        tcg_gen_andi_i32(sh, sh, 31);
    }
    tcg_gen_andi_i32(o, b, 31);
}

static bool do_clr_set(DisasContext *dc, arg_rrr *a, GenRRR *fn)
{
    TCGv_i32 o = tcg_temp_new_i32();
    TCGv_i32 sh = tcg_temp_new_i32();
    TCGv_i32 d = dest_gpr(dc, a->d);

    gen_bf_args(dc, a->b, o, sh);
    tcg_gen_shr_i32(sh, tcg_constant_i32(-1), sh);
    tcg_gen_shl_i32(sh, sh, o);
    fn(d, get_gpr(dc, a->a), sh);
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_clr(DisasContext *dc, arg_rrr *a)
{
    return do_clr_set(dc, a, tcg_gen_andc_i32);
}

static bool trans_set(DisasContext *dc, arg_rrr *a)
{
    return do_clr_set(dc, a, tcg_gen_or_i32);
}

static bool do_ext(DisasContext *dc, arg_rrr *a, GenRRR *shr)
{
    TCGv_i32 o = tcg_temp_new_i32();
    TCGv_i32 sh = tcg_temp_new_i32();
    TCGv_i32 t = tcg_temp_new_i32();

    gen_bf_args(dc, a->b, o, sh);
    shr(t, get_gpr(dc, a->a), o);
    tcg_gen_shl_i32(t, t, sh);
    shr(t, t, sh);
    gen_set_gpr(dc, a->d, t);
    return true;
}

static bool trans_ext(DisasContext *dc, arg_rrr *a)
{
    return do_ext(dc, a, tcg_gen_sar_i32);
}

static bool trans_extu(DisasContext *dc, arg_rrr *a)
{
    return do_ext(dc, a, tcg_gen_shr_i32);
}

static bool trans_mak(DisasContext *dc, arg_rrr *a)
{
    TCGv_i32 o = tcg_temp_new_i32();
    TCGv_i32 sh = tcg_temp_new_i32();
    TCGv_i32 t = tcg_temp_new_i32();

    gen_bf_args(dc, a->b, o, sh);
    tcg_gen_shl_i32(t, get_gpr(dc, a->a), sh);
    tcg_gen_shr_i32(t, t, sh);
    tcg_gen_shl_i32(t, t, o);
    gen_set_gpr(dc, a->d, t);
    return true;
}

static bool trans_rot(DisasContext *dc, arg_rrr *a)
{
    TCGv_i32 o = tcg_temp_new_i32();
    TCGv_i32 d = dest_gpr(dc, a->d);

    gen_bf_args(dc, a->b, o, NULL);
    tcg_gen_rotr_i32(d, get_gpr(dc, a->a), o);
    gen_set_gpr(dc, a->d, d);
    return true;
}

/* The number of the highest bit that is set, or 32 if there is none */
static bool do_ff(DisasContext *dc, arg_rrr *a, bool invert)
{
    TCGv_i32 t = tcg_temp_new_i32();

    if (invert) {
        tcg_gen_not_i32(t, get_gpr(dc, a->b));
    } else {
        tcg_gen_mov_i32(t, get_gpr(dc, a->b));
    }
    /* 31 - n is n ^ 31, and 63 ^ 31 is 32 */
    tcg_gen_clzi_i32(t, t, 63);
    tcg_gen_xori_i32(t, t, 31);
    gen_set_gpr(dc, a->d, t);
    return true;
}

static bool trans_ff1(DisasContext *dc, arg_rrr *a)
{
    return do_ff(dc, a, false);
}

static bool trans_ff0(DisasContext *dc, arg_rrr *a)
{
    return do_ff(dc, a, true);
}

/* -------- data unit -------- */

static void gen_check_mxm(DisasContext *dc, TCGv_i32 addr, MemOp mop)
{
    /* With PSR_MXM, the low bits of an address are ignored */
    if (dc->flags & PSR_MXM) {
        tcg_gen_andi_i32(addr, addr, -memop_size(mop));
    }
}

static TCGv_i32 gen_ea_i(DisasContext *dc, arg_mem_i *a, MemOp mop)
{
    TCGv_i32 addr = tcg_temp_new_i32();

    tcg_gen_addi_i32(addr, get_gpr(dc, a->a), a->i);
    gen_check_mxm(dc, addr, mop);
    return addr;
}

static TCGv_i32 gen_ea_r(DisasContext *dc, arg_mem_r *a, MemOp mop)
{
    TCGv_i32 addr = tcg_temp_new_i32();

    tcg_gen_shli_i32(addr, get_gpr(dc, a->b), a->s ? mop & MO_SIZE : 0);
    tcg_gen_add_i32(addr, addr, get_gpr(dc, a->a));
    gen_check_mxm(dc, addr, mop);
    return addr;
}

static bool gen_ld(DisasContext *dc, int rd, TCGv_i32 addr, int idx, MemOp mop)
{
    dc->loads++;
    dc->load_addr = addr;

    if (memop_size(mop) == 8) {
        TCGv_i64 t = tcg_temp_new_i64();
        int rd2 = (rd + 1) & 31;
        TCGv_i32 hi = dest_gpr(dc, rd);
        TCGv_i32 lo = dest_gpr(dc, rd2);

        tcg_gen_qemu_ld_i64(t, addr, idx, mop | MO_BE | MO_ALIGN);
        tcg_gen_extr_i64_i32(lo, hi, t);
        gen_set_gpr(dc, rd, hi);
        gen_set_gpr(dc, rd2, lo);
    } else {
        TCGv_i32 d = dest_gpr(dc, rd);

        tcg_gen_qemu_ld_i32(d, addr, idx, mop | MO_BE | MO_ALIGN);
        gen_set_gpr(dc, rd, d);
    }
    return true;
}

static bool gen_st(DisasContext *dc, int rd, TCGv_i32 addr, int idx, MemOp mop)
{
    dc->idle_ok = false;
    if (memop_size(mop) == 8) {
        TCGv_i64 t = tcg_temp_new_i64();

        tcg_gen_concat_i32_i64(t, get_gpr(dc, (rd + 1) & 31),
                               get_gpr(dc, rd));
        tcg_gen_qemu_st_i64(t, addr, idx, mop | MO_BE | MO_ALIGN);
    } else {
        tcg_gen_qemu_st_i32(get_gpr(dc, rd), addr, idx,
                            mop | MO_BE | MO_ALIGN);
    }
    return true;
}

static bool gen_xmem(DisasContext *dc, int rd, TCGv_i32 addr, int idx,
                     MemOp mop)
{
    TCGv_i32 t = tcg_temp_new_i32();

    dc->idle_ok = false;
    tcg_gen_atomic_xchg_i32(t, addr, get_gpr(dc, rd), idx,
                            mop | MO_BE | MO_ALIGN);
    gen_set_gpr(dc, rd, t);
    return true;
}

typedef bool GenMem(DisasContext *, int, TCGv_i32, int, MemOp);

static bool do_mem_i(DisasContext *dc, arg_mem_i *a, GenMem *fn, MemOp mop)
{
    return fn(dc, a->d, gen_ea_i(dc, a, mop), dc->mem_idx, mop);
}

static bool do_mem_r(DisasContext *dc, arg_mem_r *a, GenMem *fn, MemOp mop)
{
    int idx = dc->mem_idx;

    if (a->u) {
        CHECK_SUPER(dc);
        idx = MMU_DATA_USER_IDX;
    }
    return fn(dc, a->d, gen_ea_r(dc, a, mop), idx, mop);
}

#define TRANS_MEM(name, fn, mop)                                    \
    static bool trans_##name##_i(DisasContext *dc, arg_mem_i *a)    \
    {                                                               \
        return do_mem_i(dc, a, fn, mop);                            \
    }                                                               \
    static bool trans_##name(DisasContext *dc, arg_mem_r *a)        \
    {                                                               \
        return do_mem_r(dc, a, fn, mop);                            \
    }

TRANS_MEM(xmem_bu, gen_xmem, MO_UB)
TRANS_MEM(xmem, gen_xmem, MO_UL)
TRANS_MEM(ld_hu, gen_ld, MO_UW)
TRANS_MEM(ld_bu, gen_ld, MO_UB)
TRANS_MEM(ld_d, gen_ld, MO_UQ)
TRANS_MEM(ld, gen_ld, MO_UL)
TRANS_MEM(ld_h, gen_ld, MO_SW)
TRANS_MEM(ld_b, gen_ld, MO_SB)
TRANS_MEM(st_d, gen_st, MO_UQ)
TRANS_MEM(st, gen_st, MO_UL)
TRANS_MEM(st_h, gen_st, MO_UW)
TRANS_MEM(st_b, gen_st, MO_UB)

/* lda: only the address; unscaled, it is the same as addu */
static bool do_lda_r(DisasContext *dc, arg_mem_r *a, int shift)
{
    TCGv_i32 t = tcg_temp_new_i32();

    if (a->u) {
        CHECK_SUPER(dc);
    }
    tcg_gen_shli_i32(t, get_gpr(dc, a->b), a->s ? shift : 0);
    tcg_gen_add_i32(t, t, get_gpr(dc, a->a));
    gen_set_gpr(dc, a->d, t);
    return true;
}

#define TRANS_LDA(name, shift)                                          \
    static bool trans_##name##_i(DisasContext *dc, arg_mem_i *a)        \
    {                                                                   \
        return do_rrc(dc, a->d, a->a, a->i, tcg_gen_add_i32);           \
    }                                                                   \
    static bool trans_##name(DisasContext *dc, arg_mem_r *a)            \
    {                                                                   \
        return do_lda_r(dc, a, shift);                                  \
    }

TRANS_LDA(lda_d, 3)
TRANS_LDA(lda, 2)
TRANS_LDA(lda_h, 1)
TRANS_LDA(lda_b, 0)

/* -------- control registers -------- */

static bool is_cr(int n)
{
    return n < M88K_NR_CR;
}

static void gen_ldcr(TCGv_i32 d, int n)
{
    if (n == CR_PSR) {
        gen_helper_ldcr(d, tcg_env, tcg_constant_i32(n));
    } else {
        tcg_gen_ld_i32(d, tcg_env, offsetof(CPUM88KState, cr[n]));
    }
}

static void gen_stcr(DisasContext *dc, int n, TCGv_i32 val)
{
    dc->idle_ok = false;
    gen_helper_stcr(tcg_env, tcg_constant_i32(n), val);
    if (n == CR_PSR && dc->base.is_jmp == DISAS_NEXT) {
        /* The mode, or whether interrupts are taken, may have changed */
        dc->base.is_jmp = DISAS_UPDATE;
    }
}

static bool trans_ldcr(DisasContext *dc, arg_ldcr *a)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    CHECK_SUPER(dc);
    if (!is_cr(a->n)) {
        return raise_always(dc, EXCP_UNIMPLEMENTED);
    }
    gen_ldcr(d, a->n);
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_stcr(DisasContext *dc, arg_stcr *a)
{
    CHECK_SUPER(dc);
    if (!is_cr(a->n)) {
        return raise_always(dc, EXCP_UNIMPLEMENTED);
    }
    gen_stcr(dc, a->n, get_gpr(dc, a->a));
    return true;
}

static bool trans_xcr(DisasContext *dc, arg_xcr *a)
{
    TCGv_i32 old = tcg_temp_new_i32();

    CHECK_SUPER(dc);
    if (!is_cr(a->n)) {
        return raise_always(dc, EXCP_UNIMPLEMENTED);
    }
    gen_ldcr(old, a->n);
    gen_stcr(dc, a->n, get_gpr(dc, a->a));
    gen_set_gpr(dc, a->d, old);
    return true;
}

/* A program in user mode has fcr62 and fcr63 only */
#define CHECK_FCR(dc, n)                                \
    do {                                                \
        if ((n) < FCR_FPSR && !is_super(dc)) {          \
            return raise_fp_always(dc, FPECR_FPRV);     \
        }                                               \
    } while (0)

static bool trans_fldcr(DisasContext *dc, arg_fldcr *a)
{
    TCGv_i32 d = dest_gpr(dc, a->d);

    CHECK_FCR(dc, a->n);
    gen_helper_fldcr(d, tcg_env, tcg_constant_i32(a->n));
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_fstcr(DisasContext *dc, arg_fstcr *a)
{
    CHECK_FCR(dc, a->n);
    dc->idle_ok = false;
    gen_helper_fstcr(tcg_env, tcg_constant_i32(a->n), get_gpr(dc, a->a));
    return true;
}

static bool trans_fxcr(DisasContext *dc, arg_fxcr *a)
{
    TCGv_i32 old = tcg_temp_new_i32();

    CHECK_FCR(dc, a->n);
    dc->idle_ok = false;
    gen_helper_fldcr(old, tcg_env, tcg_constant_i32(a->n));
    gen_helper_fstcr(tcg_env, tcg_constant_i32(a->n), get_gpr(dc, a->a));
    gen_set_gpr(dc, a->d, old);
    return true;
}

static bool trans_rte(DisasContext *dc, arg_rte *a)
{
    CHECK_SUPER(dc);
    gen_helper_rte(tcg_env);
    dc->base.is_jmp = DISAS_EXIT;
    return true;
}

/* -------- floating point unit -------- */

/* Sizes: 0 is single precision, and 1 is double precision */
static bool fp_bad_size(arg_fp *a)
{
    return a->t1 > 1 || a->t2 > 1 || a->td > 1;
}

static TCGv_i64 gen_get_f64(DisasContext *dc, int r, int size)
{
    TCGv_i64 t = tcg_temp_new_i64();

    if (size) {
        tcg_gen_concat_i32_i64(t, get_gpr(dc, (r + 1) & 31), get_gpr(dc, r));
    } else {
        gen_helper_fext(t, tcg_env, get_gpr(dc, r));
    }
    return t;
}

static void gen_set_f64(DisasContext *dc, int rd, TCGv_i64 val)
{
    TCGv_i32 hi = tcg_temp_new_i32();
    TCGv_i32 lo = tcg_temp_new_i32();

    tcg_gen_extr_i64_i32(lo, hi, val);
    gen_set_gpr(dc, rd, hi);
    gen_set_gpr(dc, (rd + 1) & 31, lo);
}

typedef void GenFPsss(TCGv_i32, TCGv_env, TCGv_i32, TCGv_i32);
typedef void GenFPddd(TCGv_i64, TCGv_env, TCGv_i64, TCGv_i64);
typedef void GenFPsdd(TCGv_i32, TCGv_env, TCGv_i64, TCGv_i64);

/* Also, r0 is no valid destination */
#define CHECK_FP(dc, a)                                 \
    do {                                                \
        CHECK_SFU1(dc);                                 \
        if (fp_bad_size(a) || (a)->d == 0) {            \
            return raise_fp_always(dc, FPECR_FUNIMP);   \
        }                                               \
    } while (0)

static bool do_fp(DisasContext *dc, arg_fp *a, GenFPsss *sss, GenFPddd *ddd,
                  GenFPsdd *sdd)
{
    CHECK_FP(dc, a);
    dc->idle_ok = false;
    if (!a->td && !a->t1 && !a->t2) {
        TCGv_i32 d = tcg_temp_new_i32();

        sss(d, tcg_env, get_gpr(dc, a->a), get_gpr(dc, a->b));
        gen_set_gpr(dc, a->d, d);
    } else {
        TCGv_i64 s1 = gen_get_f64(dc, a->a, a->t1);
        TCGv_i64 s2 = gen_get_f64(dc, a->b, a->t2);

        if (a->td) {
            TCGv_i64 d = tcg_temp_new_i64();

            ddd(d, tcg_env, s1, s2);
            gen_set_f64(dc, a->d, d);
        } else {
            TCGv_i32 d = tcg_temp_new_i32();

            sdd(d, tcg_env, s1, s2);
            gen_set_gpr(dc, a->d, d);
        }
    }
    return true;
}

static bool trans_fadd(DisasContext *dc, arg_fp *a)
{
    return do_fp(dc, a, gen_helper_fadd_s, gen_helper_fadd_d,
                 gen_helper_fadd_ds);
}

static bool trans_fsub(DisasContext *dc, arg_fp *a)
{
    return do_fp(dc, a, gen_helper_fsub_s, gen_helper_fsub_d,
                 gen_helper_fsub_ds);
}

static bool trans_fmul(DisasContext *dc, arg_fp *a)
{
    return do_fp(dc, a, gen_helper_fmul_s, gen_helper_fmul_d,
                 gen_helper_fmul_ds);
}

static bool trans_fdiv(DisasContext *dc, arg_fp *a)
{
    return do_fp(dc, a, gen_helper_fdiv_s, gen_helper_fdiv_d,
                 gen_helper_fdiv_ds);
}

static bool trans_fcmp(DisasContext *dc, arg_fp *a)
{
    TCGv_i32 d = tcg_temp_new_i32();

    CHECK_FP(dc, a);
    dc->idle_ok = false;
    gen_helper_fcmp(d, tcg_env, gen_get_f64(dc, a->a, a->t1),
                    gen_get_f64(dc, a->b, a->t2));
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_flt(DisasContext *dc, arg_fp *a)
{
    CHECK_FP(dc, a);
    dc->idle_ok = false;
    if (a->td) {
        TCGv_i64 d = tcg_temp_new_i64();

        gen_helper_flt_d(d, tcg_env, get_gpr(dc, a->b));
        gen_set_f64(dc, a->d, d);
    } else {
        TCGv_i32 d = tcg_temp_new_i32();

        gen_helper_flt_s(d, tcg_env, get_gpr(dc, a->b));
        gen_set_gpr(dc, a->d, d);
    }
    return true;
}

typedef void GenFPint(TCGv_i32, TCGv_env, TCGv_i64);

static bool do_fp_int(DisasContext *dc, arg_fp *a, GenFPint *fn)
{
    TCGv_i32 d = tcg_temp_new_i32();

    CHECK_FP(dc, a);
    dc->idle_ok = false;
    fn(d, tcg_env, gen_get_f64(dc, a->b, a->t2));
    gen_set_gpr(dc, a->d, d);
    return true;
}

static bool trans_int(DisasContext *dc, arg_fp *a)
{
    return do_fp_int(dc, a, gen_helper_fint);
}

static bool trans_nint(DisasContext *dc, arg_fp *a)
{
    return do_fp_int(dc, a, gen_helper_fnint);
}

static bool trans_trnc(DisasContext *dc, arg_fp *a)
{
    return do_fp_int(dc, a, gen_helper_ftrnc);
}

/* -------- flow control -------- */

/* The address of the instruction after this one, like NIP */
static void gen_next_pc(DisasContext *dc, TCGv_i32 d, int offset)
{
    if (dc->slot == SLOT_NONE) {
        tcg_gen_movi_i32(d, dc->base.pc_next + 4 + offset);
    } else {
        tcg_gen_addi_i32(d, cpu_jmp_pc, offset);
    }
}

/*
 * A loop does nothing but wait if it has no side effects, and if no register
 * that it writes matters for its next round: then only memory can end it.
 * Checked at the branch back to the start of the TB. With a delay slot, the
 * instruction there has been translated by now.
 */
static bool is_idle_loop(DisasContext *dc, uint32_t dest)
{
    return dc->idle_detect && dc->idle_ok && is_super(dc) &&
           dest == dc->base.pc_first &&
           !(dc->flags & TB_FLAGS_DFLAG) &&
           !(dc->regs_read & dc->regs_written);
}

static void gen_goto(DisasContext *dc, int n, uint32_t dest)
{
    if (is_idle_loop(dc, dest)) {
        tcg_gen_movi_i32(cpu_pc, dest);
        gen_helper_idle(tcg_env, dc->loads ? dc->load_addr : cpu_pc,
                        tcg_constant_i32(dc->loads));
    }
    if (translator_use_goto_tb(&dc->base, dest)) {
        tcg_gen_goto_tb(n);
        tcg_gen_movi_i32(cpu_pc, dest);
        tcg_gen_exit_tb(dc->base.tb, n);
    } else {
        tcg_gen_movi_i32(cpu_pc, dest);
        tcg_gen_lookup_and_goto_ptr();
    }
}

/*
 * A branch in the delay slot of another one. The manual forbids it, but the
 * pipeline still does something: the branch replaces what is fetched after
 * the target of the first one, or also that target if it has no delay slot.
 */
static bool gen_branch_in_slot(DisasContext *dc, TCGCond cond, TCGv_i32 val,
                               TCGv_i32 dest, bool n)
{
    TCGv_i32 zero = tcg_constant_i32(0);
    TCGv_i32 next = tcg_temp_new_i32();

    if (n) {
        tcg_gen_addi_i32(next, cpu_jmp_pc, 4);
        tcg_gen_movcond_i32(cond, next, val, zero, dest, next);
        tcg_gen_mov_i32(cpu_pc, cpu_jmp_pc);
        tcg_gen_mov_i32(cpu_jmp_pc, next);
        tcg_gen_movi_i32(cpu_dflag, 1);
    } else {
        tcg_gen_movcond_i32(cond, cpu_pc, val, zero, dest, cpu_jmp_pc);
        tcg_gen_movi_i32(cpu_dflag, 0);
    }
    dc->base.is_jmp = DISAS_EXIT;
    return true;
}

/* Branch to dest if "val cond 0" */
static bool gen_branch_cond(DisasContext *dc, TCGCond cond, TCGv_i32 val,
                            uint32_t dest, bool n)
{
    uint32_t next = dc->base.pc_next + (n ? 8 : 4);
    TCGv_i32 zero = tcg_constant_i32(0);

    if (dc->slot != SLOT_NONE) {
        return gen_branch_in_slot(dc, cond, val, tcg_constant_i32(dest), n);
    }

    if (n) {
        if (cond == TCG_COND_NEVER) {
            return true;
        }
        if (cond == TCG_COND_ALWAYS) {
            tcg_gen_movi_i32(cpu_jmp_pc, dest);
            dc->new_slot = SLOT_DIRECT;
        } else {
            /* The instruction in the slot may change the register */
            dc->slot_val = tcg_temp_new_i32();
            tcg_gen_mov_i32(dc->slot_val, val);
            dc->slot_cond = cond;
            tcg_gen_movcond_i32(cond, cpu_jmp_pc, val, zero,
                                tcg_constant_i32(dest),
                                tcg_constant_i32(next));
            dc->new_slot = SLOT_COND;
        }
        dc->slot_dest = dest;
        return true;
    }

    if (cond != TCG_COND_ALWAYS) {
        TCGLabel *skip = gen_new_label();

        tcg_gen_brcond_i32(tcg_invert_cond(cond), val, zero, skip);
        gen_goto(dc, 0, dest);
        gen_set_label(skip);
        gen_goto(dc, 1, next);
    } else {
        gen_goto(dc, 0, dest);
    }
    dc->base.is_jmp = DISAS_NORETURN;
    return true;
}

static bool trans_br(DisasContext *dc, arg_br *a)
{
    return gen_branch_cond(dc, TCG_COND_ALWAYS, tcg_constant_i32(0),
                           dc->base.pc_next + a->i, a->n);
}

static bool trans_bsr(DisasContext *dc, arg_br *a)
{
    TCGv_i32 ret = tcg_temp_new_i32();

    gen_next_pc(dc, ret, a->n ? 4 : 0);
    gen_set_gpr(dc, 1, ret);
    return trans_br(dc, a);
}

static bool do_bb(DisasContext *dc, arg_bb *a, TCGCond cond)
{
    TCGv_i32 t = tcg_temp_new_i32();

    /* Most often, this is a test of the result of cmp */
    if (a->a && a->a == dc->cmp_rd && a->bit < ARRAY_SIZE(cmp_bit_cond) &&
        a->bit >= 2) {
        tcg_gen_setcond_i32(cmp_bit_cond[a->bit], t, dc->cmp_a, dc->cmp_b);
    } else {
        tcg_gen_andi_i32(t, get_gpr(dc, a->a), 1u << a->bit);
    }
    return gen_branch_cond(dc, cond, t, dc->base.pc_next + a->i, a->n);
}

static bool trans_bb0(DisasContext *dc, arg_bb *a)
{
    return do_bb(dc, a, TCG_COND_EQ);
}

static bool trans_bb1(DisasContext *dc, arg_bb *a)
{
    return do_bb(dc, a, TCG_COND_NE);
}

/*
 * The condition field of bcnd and tcnd has a bit for each kind of number:
 * greater than zero, zero, negative, and 0x80000000.
 */
static TCGCond gen_cnd(DisasContext *dc, int m, int ra, TCGv_i32 *val)
{
    TCGv_i32 a = get_gpr(dc, ra);
    TCGv_i32 t, u;

    *val = a;
    switch (m & 15) {
    case 0x0:
        return TCG_COND_NEVER;
    case 0x1:
        return TCG_COND_GT;
    case 0x2:
        return TCG_COND_EQ;
    case 0x3:
        return TCG_COND_GE;
    case 0xc:
        return TCG_COND_LT;
    case 0xd:
        return TCG_COND_NE;
    case 0xe:
        return TCG_COND_LE;
    case 0xf:
        return TCG_COND_ALWAYS;
    }

    t = tcg_temp_new_i32();
    u = tcg_temp_new_i32();
    tcg_gen_shli_i32(t, a, 1);
    tcg_gen_setcondi_i32(TCG_COND_EQ, t, t, 0);
    tcg_gen_shri_i32(u, a, 31);
    tcg_gen_shli_i32(u, u, 1);
    tcg_gen_or_i32(t, t, u);
    tcg_gen_shr_i32(t, tcg_constant_i32(m & 15), t);
    tcg_gen_andi_i32(t, t, 1);
    *val = t;
    return TCG_COND_NE;
}

static bool trans_bcnd(DisasContext *dc, arg_bcnd *a)
{
    TCGv_i32 val;
    TCGCond cond = gen_cnd(dc, a->m, a->a, &val);

    return gen_branch_cond(dc, cond, val, dc->base.pc_next + a->i, a->n);
}

static bool trans_jmp(DisasContext *dc, arg_jmp *a)
{
    TCGv_i32 dest = tcg_temp_new_i32();

    tcg_gen_andi_i32(dest, get_gpr(dc, a->b), ~3);
    if (dc->slot != SLOT_NONE) {
        return gen_branch_in_slot(dc, TCG_COND_ALWAYS, dest, dest, a->n);
    }
    if (a->n) {
        tcg_gen_mov_i32(cpu_jmp_pc, dest);
        dc->new_slot = SLOT_DYNAMIC;
    } else {
        tcg_gen_mov_i32(cpu_pc, dest);
        dc->base.is_jmp = DISAS_LOOKUP;
    }
    return true;
}

static bool trans_jsr(DisasContext *dc, arg_jmp *a)
{
    TCGv_i32 dest = tcg_temp_new_i32();
    TCGv_i32 ret = tcg_temp_new_i32();

    tcg_gen_andi_i32(dest, get_gpr(dc, a->b), ~3);
    gen_next_pc(dc, ret, a->n ? 4 : 0);
    gen_set_gpr(dc, 1, ret);
    if (dc->slot != SLOT_NONE) {
        return gen_branch_in_slot(dc, TCG_COND_ALWAYS, dest, dest, a->n);
    }
    if (a->n) {
        tcg_gen_mov_i32(cpu_jmp_pc, dest);
        dc->new_slot = SLOT_DYNAMIC;
    } else {
        tcg_gen_mov_i32(cpu_pc, dest);
        dc->base.is_jmp = DISAS_LOOKUP;
    }
    return true;
}

/* -------- traps -------- */

static bool gen_trap(DisasContext *dc, TCGCond cond, TCGv_i32 val, int vec)
{
    /* The lower vectors are for the supervisor, even if it does not trap */
    if (vec < 128 && !is_super(dc)) {
        return raise_always(dc, EXCP_PRIVILEGE);
    }
    if (cond == TCG_COND_ALWAYS) {
        return raise_always(dc, vec | EXCP_TRAP);
    }
    if (cond != TCG_COND_NEVER) {
        gen_raise_if(dc, cond, val, tcg_constant_i32(0), vec | EXCP_TRAP);
    }
    return true;
}

static bool trans_tb0(DisasContext *dc, arg_trapb *a)
{
    TCGv_i32 t = tcg_temp_new_i32();

    if (a->a == 0) {
        return gen_trap(dc, TCG_COND_ALWAYS, t, a->vec);
    }
    tcg_gen_andi_i32(t, get_gpr(dc, a->a), 1u << a->bit);
    return gen_trap(dc, TCG_COND_EQ, t, a->vec);
}

static bool trans_tb1(DisasContext *dc, arg_trapb *a)
{
    TCGv_i32 t = tcg_temp_new_i32();

    /* "tb1 0, r0, n" never traps: it is used to wait for the pipeline */
    if (a->a == 0) {
        return gen_trap(dc, TCG_COND_NEVER, t, a->vec);
    }
    tcg_gen_andi_i32(t, get_gpr(dc, a->a), 1u << a->bit);
    return gen_trap(dc, TCG_COND_NE, t, a->vec);
}

static bool trans_tcnd(DisasContext *dc, arg_tcnd *a)
{
    TCGv_i32 val;
    TCGCond cond = gen_cnd(dc, a->m, a->a, &val);

    return gen_trap(dc, cond, val, a->vec);
}

static bool trans_tbnd(DisasContext *dc, arg_rrr *a)
{
    gen_raise_if(dc, TCG_COND_GTU, get_gpr(dc, a->a), get_gpr(dc, a->b),
                 EXCP_BOUNDS | EXCP_TRAP);
    return true;
}

static bool trans_tbnd_i(DisasContext *dc, arg_rri *a)
{
    gen_raise_if(dc, TCG_COND_GTU, get_gpr(dc, a->a), tcg_constant_i32(a->i),
                 EXCP_BOUNDS | EXCP_TRAP);
    return true;
}

/* -------- translator -------- */

static void m88k_tr_init_disas_context(DisasContextBase *dcb, CPUState *cs)
{
    DisasContext *dc = container_of(dcb, DisasContext, base);
    int bound;

    dc->flags = dc->base.tb->flags;
    dc->mem_idx = is_super(dc) ? MMU_DATA_SUPER_IDX : MMU_DATA_USER_IDX;
    dc->slot = dc->flags & TB_FLAGS_DFLAG ? SLOT_DYNAMIC : SLOT_NONE;
    dc->new_slot = SLOT_NONE;
    dc->cmp_rd = 0;
    dc->idle_detect = M88K_CPU(cs)->idle_detect;
    dc->idle_ok = true;
    dc->loads = 0;
    dc->regs_read = 0;
    dc->regs_written = 0;

    bound = -(dc->base.pc_first | TARGET_PAGE_MASK) / 4;
    dc->base.max_insns = MIN(dc->base.max_insns, bound);
}

static void m88k_tr_tb_start(DisasContextBase *dcb, CPUState *cs)
{
}

static void m88k_tr_insn_start(DisasContextBase *dcb, CPUState *cs)
{
    DisasContext *dc = container_of(dcb, DisasContext, base);

    /* The instruction itself is filled in below */
    tcg_gen_insn_start(dc->base.pc_next, dc->slot != SLOT_NONE, 0);
}

static void m88k_tr_translate_insn(DisasContextBase *dcb, CPUState *cs)
{
    DisasContext *dc = container_of(dcb, DisasContext, base);
    uint32_t insn = translator_ldl_end(cpu_env(cs), &dc->base,
                                       dc->base.pc_next, MO_BE);

    /* What is known about the result of cmp is for the next branches only */
    tcg_set_insn_start_param(dc->base.insn_start, 2, insn);

    if (!decode(dc, insn)) {
        unsigned major = insn >> 26;

        if (major >= 0x22 && major <= 0x27) {
            /* The special function units 2 to 7 */
            raise_always(dc, EXCP_SFU2_PRECISE + 2 * (major - 0x22));
        } else {
            raise_always(dc, EXCP_UNIMPLEMENTED);
        }
    }

    if (dc->slot != SLOT_NONE && dc->base.is_jmp == DISAS_NEXT) {
        dc->base.is_jmp = DISAS_SLOT;
        return;
    }
    dc->base.pc_next += 4;
    if (dc->base.is_jmp == DISAS_NEXT) {
        dc->slot = dc->new_slot;
        dc->new_slot = SLOT_NONE;
    }
}

static void m88k_tr_tb_stop(DisasContextBase *dcb, CPUState *cs)
{
    DisasContext *dc = container_of(dcb, DisasContext, base);
    bool was_slot = dc->flags & TB_FLAGS_DFLAG;

    switch (dc->base.is_jmp) {
    case DISAS_NORETURN:
        return;

    case DISAS_EXIT:
        tcg_gen_exit_tb(NULL, 0);
        return;

    case DISAS_LOOKUP:
        tcg_gen_lookup_and_goto_ptr();
        return;

    case DISAS_UPDATE:
        /* This instruction may have been in a delay slot */
        if (dc->slot != SLOT_NONE) {
            tcg_gen_mov_i32(cpu_pc, cpu_jmp_pc);
            tcg_gen_movi_i32(cpu_dflag, 0);
        } else {
            tcg_gen_movi_i32(cpu_pc, dc->base.pc_next);
        }
        tcg_gen_exit_tb(NULL, 0);
        return;

    case DISAS_TOO_MANY:
        /* The delay slot of the last instruction is in the next TB */
        if (dc->slot != SLOT_NONE) {
            tcg_gen_movi_i32(cpu_dflag, 1);
        }
        dc->idle_ok = false;
        gen_goto(dc, 0, dc->base.pc_next);
        return;

    case DISAS_SLOT:
        if (was_slot) {
            tcg_gen_movi_i32(cpu_dflag, 0);
        }
        dc->base.pc_next += 4;
        switch (dc->slot) {
        case SLOT_DYNAMIC:
            tcg_gen_mov_i32(cpu_pc, cpu_jmp_pc);
            tcg_gen_discard_i32(cpu_jmp_pc);
            tcg_gen_lookup_and_goto_ptr();
            break;
        case SLOT_DIRECT:
            tcg_gen_discard_i32(cpu_jmp_pc);
            gen_goto(dc, 0, dc->slot_dest);
            break;
        case SLOT_COND:
            {
                TCGLabel *skip = gen_new_label();

                tcg_gen_discard_i32(cpu_jmp_pc);
                tcg_gen_brcondi_i32(tcg_invert_cond(dc->slot_cond),
                                    dc->slot_val, 0, skip);
                gen_goto(dc, 0, dc->slot_dest);
                gen_set_label(skip);
                gen_goto(dc, 1, dc->base.pc_next);
            }
            break;
        default:
            g_assert_not_reached();
        }
        return;

    default:
        g_assert_not_reached();
    }
}

static const TranslatorOps m88k_tr_ops = {
    .init_disas_context = m88k_tr_init_disas_context,
    .tb_start           = m88k_tr_tb_start,
    .insn_start         = m88k_tr_insn_start,
    .translate_insn     = m88k_tr_translate_insn,
    .tb_stop            = m88k_tr_tb_stop,
};

void m88k_translate_code(CPUState *cs, TranslationBlock *tb,
                         int *max_insns, vaddr pc, void *host_pc)
{
    DisasContext ctx = { };

    translator_loop(cs, tb, max_insns, pc, host_pc, &m88k_tr_ops, &ctx.base,
                    TCG_TYPE_VA);
}

void m88k_cpu_dump_state(CPUState *cs, FILE *f, int flags)
{
    CPUM88KState *env = cpu_env(cs);
    uint32_t psr = m88k_get_psr(env);
    static const char * const crname[] = {
        "pid", "psr", "epsr", "ssbr", "sxip", "snip", "sfip", "vbr",
        "dmt0", "dmd0", "dma0", "dmt1", "dmd1", "dma1", "dmt2", "dmd2",
        "dma2", "sr0", "sr1", "sr2", "sr3",
    };

    qemu_fprintf(f, "pc   %08x  next %08x  psr  %08x %s%s%s%s%s%s\n",
                 env->pc, env->dflag ? env->jmp_pc : env->pc + 4, psr,
                 psr & PSR_MODE ? "super" : "user",
                 psr & PSR_C ? " C" : "", psr & PSR_SFD1 ? " SFD1" : "",
                 psr & PSR_MXM ? " MXM" : "", psr & PSR_IND ? " IND" : "",
                 psr & PSR_SFRZ ? " SFRZ" : "");
    for (int i = 0; i < 32; i++) {
        qemu_fprintf(f, "r%-3d %08x%s", i, env->r[i],
                     (i & 3) == 3 ? "\n" : "  ");
    }
    for (int i = 0; i < M88K_NR_CR; i++) {
        qemu_fprintf(f, "%-4s %08x%s", crname[i],
                     i == CR_PSR ? psr : env->cr[i],
                     (i & 3) == 3 || i == M88K_NR_CR - 1 ? "\n" : "  ");
    }
    if (flags & CPU_DUMP_FPU) {
        for (int i = 0; i < M88K_NR_FCR; i++) {
            qemu_fprintf(f, "fcr%-2d %08x%s", i, env->fcr[i],
                         (i & 3) == 3 ? "\n" : "  ");
        }
        qemu_fprintf(f, "fpsr  %08x  fpcr  %08x\n", env->fpsr, env->fpcr);
    }
}
