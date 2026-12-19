/*
 * HPPA emulation cpu translation for qemu.
 *
 * Copyright (c) 2016 Richard Henderson <rth@twiddle.net>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "qemu/host-utils.h"
#include "exec/page-protection.h"
#include "tcg/tcg-op.h"
#include "tcg/tcg-op-gvec.h"
#include "exec/helper-proto.h"
#include "exec/helper-gen.h"
#include "exec/translator.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"
#include "exec/log.h"
#include "trace.h"

#define HELPER_H "helper.h"
#include "exec/helper-info.c.inc"
#undef  HELPER_H

/* Choose to use explicit sizes within this file. */
#undef tcg_temp_new

typedef struct DisasCond {
    TCGCond c;
    TCGv_i64 a0, a1;
} DisasCond;

typedef struct DisasIAQE {
    /* IASQ; may be null for no change from TB. */
    TCGv_i64 space;
    /* IAOQ base; may be null for relative address. */
    TCGv_i64 base;
    /* IAOQ addend; if base is null, relative to cpu_iaoq_f. */
    int64_t disp;
} DisasIAQE;

typedef struct DisasDelayException {
    struct DisasDelayException *next;
    TCGLabel *lab;
    uint32_t insn;
    bool set_iir;
    int8_t set_n;
    uint8_t excp;
    /* Saved state at parent insn. */
    DisasIAQE iaq_f, iaq_b;
} DisasDelayException;

typedef struct DisasContext {
    DisasContextBase base;
    CPUState *cs;

    /* IAQ_Front, IAQ_Back. */
    DisasIAQE iaq_f, iaq_b;
    /* IAQ_Next, for jumps, otherwise null for simple advance. */
    DisasIAQE iaq_j, *iaq_n;

    /* IAOQ_Front at entry to TB. */
    uint64_t iaoq_first;
    uint64_t gva_offset_mask;

    DisasCond null_cond;
    TCGLabel *null_lab;

    DisasDelayException *delay_excp_list;
    TCGv_i64 zero;

    uint32_t insn;
    uint32_t tb_flags;
    int mmu_idx;
    int privilege;
    unsigned goto_tb_idx;
    uint32_t psw_xb;
    bool psw_n_nonzero;
    bool psw_b_next;
    bool is_pa20;
    bool insn_start_updated;
    bool hpux_idle;
    bool hpux_x11_pace;

    MemOp mo_align;
} DisasContext;

#ifdef CONFIG_USER_ONLY
#define MMU_DISABLED(C)  false
#else
#define MMU_DISABLED(C)  MMU_IDX_MMU_DISABLED((C)->mmu_idx)
#endif

static inline MemOp mo_endian(DisasContext *ctx)
{
   /* The PSW_E bit sets the (little) endianness, but we don't implement it. */
   return MO_BE;
}

/* Note that ssm/rsm instructions number PSW_W and PSW_E differently.  */
static int expand_sm_imm(DisasContext *ctx, int val)
{
    /* Keep unimplemented bits disabled -- see cpu_hppa_put_psw. */
    if (ctx->is_pa20) {
        if (val & PSW_SM_W) {
            val |= PSW_W;
        }
        val &= ~(PSW_SM_W | PSW_SM_E | PSW_G);
    } else {
        val &= ~(PSW_SM_W | PSW_SM_E | PSW_O);
    }
    return val;
}

/* Inverted space register indicates 0 means sr0 not inferred from base.  */
static int expand_sr3x(DisasContext *ctx, int val)
{
    return ~val;
}

/* Convert the M:A bits within a memory insn to the tri-state value
   we use for the final M.  */
static int ma_to_m(DisasContext *ctx, int val)
{
    return val & 2 ? (val & 1 ? -1 : 1) : 0;
}

/* Convert the sign of the displacement to a pre or post-modify.  */
static int pos_to_m(DisasContext *ctx, int val)
{
    return val ? 1 : -1;
}

static int neg_to_m(DisasContext *ctx, int val)
{
    return val ? -1 : 1;
}

/* Used for branch targets and fp memory ops.  */
static int expand_shl2(DisasContext *ctx, int val)
{
    return val << 2;
}

/* Used for assemble_21.  */
static int expand_shl11(DisasContext *ctx, int val)
{
    return val << 11;
}

static int assemble_6(DisasContext *ctx, int val)
{
    /*
     * Officially, 32 * x + 32 - y.
     * Here, x is already in bit 5, and y is [4:0].
     * Since -y = ~y + 1, in 5 bits 32 - y => y ^ 31 + 1,
     * with the overflow from bit 4 summing with x.
     */
    return (val ^ 31) + 1;
}

/* Expander for assemble_16a(s,cat(im10a,0),i). */
static int expand_11a(DisasContext *ctx, int val)
{
    /*
     * @val is bit 0 and bits [4:15].
     * Swizzle thing around depending on PSW.W.
     */
    int im10a = extract32(val, 1, 10);
    int s = extract32(val, 11, 2);
    int i = (-(val & 1) << 13) | (im10a << 3);

    if (ctx->tb_flags & PSW_W) {
        i ^= s << 13;
    }
    return i;
}

/* Expander for assemble_16a(s,im11a,i). */
static int expand_12a(DisasContext *ctx, int val)
{
    /*
     * @val is bit 0 and bits [3:15].
     * Swizzle thing around depending on PSW.W.
     */
    int im11a = extract32(val, 1, 11);
    int s = extract32(val, 12, 2);
    int i = (-(val & 1) << 13) | (im11a << 2);

    if (ctx->tb_flags & PSW_W) {
        i ^= s << 13;
    }
    return i;
}

/* Expander for assemble_16(s,im14). */
static int expand_16(DisasContext *ctx, int val)
{
    /*
     * @val is bits [0:15], containing both im14 and s.
     * Swizzle thing around depending on PSW.W.
     */
    int s = extract32(val, 14, 2);
    int i = (-(val & 1) << 13) | extract32(val, 1, 13);

    if (ctx->tb_flags & PSW_W) {
        i ^= s << 13;
    }
    return i;
}

/* The sp field is only present with !PSW_W. */
static int sp0_if_wide(DisasContext *ctx, int sp)
{
    return ctx->tb_flags & PSW_W ? 0 : sp;
}

/* Translate CMPI doubleword conditions to standard. */
static int cmpbid_c(DisasContext *ctx, int val)
{
    return val ? val : 4; /* 0 == "*<<" */
}

/*
 * In many places pa1.x did not decode the bit that later became
 * the pa2.0 D bit.  Suppress D unless the cpu is pa2.0.
 */
static int pa20_d(DisasContext *ctx, int val)
{
    return ctx->is_pa20 & val;
}

/* Include the auto-generated decoder.  */
#include "decode-insns.c.inc"

/* We are not using a goto_tb (for whatever reason), but have updated
   the iaq (for whatever reason), so don't do it again on exit.  */
#define DISAS_IAQ_N_UPDATED  DISAS_TARGET_0

/* We are exiting the TB, but have neither emitted a goto_tb, nor
   updated the iaq for the next instruction to be executed.  */
#define DISAS_IAQ_N_STALE    DISAS_TARGET_1

/* Similarly, but we want to return to the main loop immediately
   to recognize unmasked interrupts.  */
#define DISAS_IAQ_N_STALE_EXIT      DISAS_TARGET_2
#define DISAS_EXIT                  DISAS_TARGET_3

/* global register indexes */
static TCGv_i64 cpu_gr[32];
static TCGv_i64 cpu_sr[4];
static TCGv_i64 cpu_srH;
static TCGv_i64 cpu_iaoq_f;
static TCGv_i64 cpu_iaoq_b;
static TCGv_i64 cpu_iasq_f;
static TCGv_i64 cpu_iasq_b;
static TCGv_i64 cpu_sar;
static TCGv_i64 cpu_psw_n;
static TCGv_i64 cpu_psw_v;
static TCGv_i64 cpu_psw_cb;
static TCGv_i64 cpu_psw_cb_msb;
static TCGv_i32 cpu_psw_xb;

void hppa_translate_init(void)
{
#define DEF_VAR(V)  { &cpu_##V, #V, offsetof(CPUHPPAState, V) }

    typedef struct { TCGv_i64 *var; const char *name; int ofs; } GlobalVar;
    static const GlobalVar vars[] = {
        { &cpu_sar, "sar", offsetof(CPUHPPAState, cr[CR_SAR]) },
        DEF_VAR(psw_n),
        DEF_VAR(psw_v),
        DEF_VAR(psw_cb),
        DEF_VAR(psw_cb_msb),
        DEF_VAR(iaoq_f),
        DEF_VAR(iaoq_b),
    };

#undef DEF_VAR

    /* Use the symbolic register names that match the disassembler.  */
    static const char gr_names[32][4] = {
        "r0",  "r1",  "r2",  "r3",  "r4",  "r5",  "r6",  "r7",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
        "r16", "r17", "r18", "r19", "r20", "r21", "r22", "r23",
        "r24", "r25", "r26", "r27", "r28", "r29", "r30", "r31"
    };
    /* SR[4-7] are not global registers so that we can index them.  */
    static const char sr_names[5][4] = {
        "sr0", "sr1", "sr2", "sr3", "srH"
    };

    int i;

    cpu_gr[0] = NULL;
    for (i = 1; i < 32; i++) {
        cpu_gr[i] = tcg_global_mem_new_i64(tcg_env,
                                           offsetof(CPUHPPAState, gr[i]),
                                           gr_names[i]);
    }
    for (i = 0; i < 4; i++) {
        cpu_sr[i] = tcg_global_mem_new_i64(tcg_env,
                                           offsetof(CPUHPPAState, sr[i]),
                                           sr_names[i]);
    }
    cpu_srH = tcg_global_mem_new_i64(tcg_env,
                                     offsetof(CPUHPPAState, sr[4]),
                                     sr_names[4]);

    for (i = 0; i < ARRAY_SIZE(vars); ++i) {
        const GlobalVar *v = &vars[i];
        *v->var = tcg_global_mem_new_i64(tcg_env, v->ofs, v->name);
    }

    cpu_psw_xb = tcg_global_mem_new_i32(tcg_env,
                                        offsetof(CPUHPPAState, psw_xb),
                                        "psw_xb");
    cpu_iasq_f = tcg_global_mem_new_i64(tcg_env,
                                        offsetof(CPUHPPAState, iasq_f),
                                        "iasq_f");
    cpu_iasq_b = tcg_global_mem_new_i64(tcg_env,
                                        offsetof(CPUHPPAState, iasq_b),
                                        "iasq_b");
}

static void set_insn_breg(DisasContext *ctx, int breg)
{
    assert(!ctx->insn_start_updated);
    ctx->insn_start_updated = true;
    tcg_set_insn_start_param(ctx->base.insn_start, 2, breg);
}

static DisasCond cond_make_f(DisasContext *ctx)
{
    return (DisasCond){
        .c = TCG_COND_NEVER,
        .a0 = ctx->zero,
        .a1 = ctx->zero,
    };
}

static DisasCond cond_make_t(DisasContext *ctx)
{
    return (DisasCond){
        .c = TCG_COND_ALWAYS,
        .a0 = ctx->zero,
        .a1 = ctx->zero,
    };
}

static DisasCond cond_make_n(DisasContext *ctx)
{
    return (DisasCond){
        .c = TCG_COND_NE,
        .a0 = cpu_psw_n,
        .a1 = ctx->zero,
    };
}

static DisasCond cond_make_tt(TCGCond c, TCGv_i64 a0, TCGv_i64 a1)
{
    assert (c != TCG_COND_NEVER && c != TCG_COND_ALWAYS);
    return (DisasCond){ .c = c, .a0 = a0, .a1 = a1 };
}

static DisasCond cond_make_ti(TCGCond c, TCGv_i64 a0, uint64_t imm)
{
    return cond_make_tt(c, a0, tcg_constant_i64(imm));
}

static DisasCond cond_make_vi(TCGCond c, TCGv_i64 a0, uint64_t imm)
{
    TCGv_i64 tmp = tcg_temp_new_i64();
    tcg_gen_mov_i64(tmp, a0);
    return cond_make_ti(c, tmp, imm);
}

static DisasCond cond_make_vv(TCGCond c, TCGv_i64 a0, TCGv_i64 a1)
{
    TCGv_i64 t0 = tcg_temp_new_i64();
    TCGv_i64 t1 = tcg_temp_new_i64();

    tcg_gen_mov_i64(t0, a0);
    tcg_gen_mov_i64(t1, a1);
    return cond_make_tt(c, t0, t1);
}

static TCGv_i64 load_gpr(DisasContext *ctx, unsigned reg)
{
    if (reg == 0) {
        return ctx->zero;
    } else {
        return cpu_gr[reg];
    }
}

static TCGv_i64 dest_gpr(DisasContext *ctx, unsigned reg)
{
    if (reg == 0 || ctx->null_cond.c != TCG_COND_NEVER) {
        return tcg_temp_new_i64();
    } else {
        return cpu_gr[reg];
    }
}

static void save_or_nullify(DisasContext *ctx, TCGv_i64 dest, TCGv_i64 t)
{
    if (ctx->null_cond.c != TCG_COND_NEVER) {
        tcg_gen_movcond_i64(ctx->null_cond.c, dest, ctx->null_cond.a0,
                            ctx->null_cond.a1, dest, t);
    } else {
        tcg_gen_mov_i64(dest, t);
    }
}

static void save_gpr(DisasContext *ctx, unsigned reg, TCGv_i64 t)
{
    if (reg != 0) {
        save_or_nullify(ctx, cpu_gr[reg], t);
    }
}

#if HOST_BIG_ENDIAN
# define HI_OFS  0
# define LO_OFS  4
#else
# define HI_OFS  4
# define LO_OFS  0
#endif

static TCGv_i32 load_frw_i32(unsigned rt)
{
    TCGv_i32 ret = tcg_temp_new_i32();
    tcg_gen_ld_i32(ret, tcg_env,
                   offsetof(CPUHPPAState, fr[rt & 31])
                   + (rt & 32 ? LO_OFS : HI_OFS));
    return ret;
}

static TCGv_i32 load_frw0_i32(unsigned rt)
{
    if (rt == 0) {
        TCGv_i32 ret = tcg_temp_new_i32();
        tcg_gen_movi_i32(ret, 0);
        return ret;
    } else {
        return load_frw_i32(rt);
    }
}

static TCGv_i64 load_frw0_i64(unsigned rt)
{
    TCGv_i64 ret = tcg_temp_new_i64();
    if (rt == 0) {
        tcg_gen_movi_i64(ret, 0);
    } else {
        tcg_gen_ld32u_i64(ret, tcg_env,
                          offsetof(CPUHPPAState, fr[rt & 31])
                          + (rt & 32 ? LO_OFS : HI_OFS));
    }
    return ret;
}

static void save_frw_i32(unsigned rt, TCGv_i32 val)
{
    tcg_gen_st_i32(val, tcg_env,
                   offsetof(CPUHPPAState, fr[rt & 31])
                   + (rt & 32 ? LO_OFS : HI_OFS));
}

#undef HI_OFS
#undef LO_OFS

static TCGv_i64 load_frd(unsigned rt)
{
    TCGv_i64 ret = tcg_temp_new_i64();
    tcg_gen_ld_i64(ret, tcg_env, offsetof(CPUHPPAState, fr[rt]));
    return ret;
}

static TCGv_i64 load_frd0(unsigned rt)
{
    if (rt == 0) {
        TCGv_i64 ret = tcg_temp_new_i64();
        tcg_gen_movi_i64(ret, 0);
        return ret;
    } else {
        return load_frd(rt);
    }
}

static void save_frd(unsigned rt, TCGv_i64 val)
{
    tcg_gen_st_i64(val, tcg_env, offsetof(CPUHPPAState, fr[rt]));
}

static void load_spr(DisasContext *ctx, TCGv_i64 dest, unsigned reg)
{
#ifdef CONFIG_USER_ONLY
    tcg_gen_movi_i64(dest, 0);
#else
    if (reg < 4) {
        tcg_gen_mov_i64(dest, cpu_sr[reg]);
    } else if (ctx->tb_flags & TB_FLAG_SR_SAME) {
        tcg_gen_mov_i64(dest, cpu_srH);
    } else {
        tcg_gen_ld_i64(dest, tcg_env, offsetof(CPUHPPAState, sr[reg]));
    }
#endif
}

/*
 * Write a value to psw_xb, bearing in mind the known value.
 * To be used just before exiting the TB, so do not update the known value.
 */
static void store_psw_xb(DisasContext *ctx, uint32_t xb)
{
    tcg_debug_assert(xb == 0 || xb == PSW_B);
    if (ctx->psw_xb != xb) {
        tcg_gen_movi_i32(cpu_psw_xb, xb);
    }
}

/* Write a value to psw_xb, and update the known value. */
static void set_psw_xb(DisasContext *ctx, uint32_t xb)
{
    store_psw_xb(ctx, xb);
    ctx->psw_xb = xb;
}

/* Skip over the implementation of an insn that has been nullified.
   Use this when the insn is too complex for a conditional move.  */
static void nullify_over(DisasContext *ctx)
{
    if (ctx->null_cond.c != TCG_COND_NEVER) {
        /* The always condition should have been handled in the main loop.  */
        assert(ctx->null_cond.c != TCG_COND_ALWAYS);

        ctx->null_lab = gen_new_label();

        /* If we're using PSW[N], copy it to a temp because... */
        if (ctx->null_cond.a0 == cpu_psw_n) {
            ctx->null_cond.a0 = tcg_temp_new_i64();
            tcg_gen_mov_i64(ctx->null_cond.a0, cpu_psw_n);
        }
        /* ... we clear it before branching over the implementation,
           so that (1) it's clear after nullifying this insn and
           (2) if this insn nullifies the next, PSW[N] is valid.  */
        if (ctx->psw_n_nonzero) {
            ctx->psw_n_nonzero = false;
            tcg_gen_movi_i64(cpu_psw_n, 0);
        }

        tcg_gen_brcond_i64(ctx->null_cond.c, ctx->null_cond.a0,
                           ctx->null_cond.a1, ctx->null_lab);
        ctx->null_cond = cond_make_f(ctx);
    }
}

/* Save the current nullification state to PSW[N].  */
static void nullify_save(DisasContext *ctx)
{
    if (ctx->null_cond.c == TCG_COND_NEVER) {
        if (ctx->psw_n_nonzero) {
            tcg_gen_movi_i64(cpu_psw_n, 0);
        }
        return;
    }
    if (ctx->null_cond.a0 != cpu_psw_n) {
        tcg_gen_setcond_i64(ctx->null_cond.c, cpu_psw_n,
                            ctx->null_cond.a0, ctx->null_cond.a1);
        ctx->psw_n_nonzero = true;
    }
    ctx->null_cond = cond_make_f(ctx);
}

/* Set a PSW[N] to X.  The intention is that this is used immediately
   before a goto_tb/exit_tb, so that there is no fallthru path to other
   code within the TB.  Therefore we do not update psw_n_nonzero.  */
static void nullify_set(DisasContext *ctx, bool x)
{
    if (ctx->psw_n_nonzero || x) {
        tcg_gen_movi_i64(cpu_psw_n, x);
    }
}

/* Mark the end of an instruction that may have been nullified.
   This is the pair to nullify_over.  Always returns true so that
   it may be tail-called from a translate function.  */
static bool nullify_end(DisasContext *ctx)
{
    TCGLabel *null_lab = ctx->null_lab;
    DisasJumpType status = ctx->base.is_jmp;

    /* For NEXT, NORETURN, STALE, we can easily continue (or exit).
       For UPDATED, we cannot update on the nullified path.  */
    assert(status != DISAS_IAQ_N_UPDATED);
    /* Taken branches are handled manually. */
    assert(!ctx->psw_b_next);

    if (likely(null_lab == NULL)) {
        /* The current insn wasn't conditional or handled the condition
           applied to it without a branch, so the (new) setting of
           NULL_COND can be applied directly to the next insn.  */
        return true;
    }
    ctx->null_lab = NULL;

    if (likely(ctx->null_cond.c == TCG_COND_NEVER)) {
        /* The next instruction will be unconditional,
           and NULL_COND already reflects that.  */
        gen_set_label(null_lab);
    } else {
        /* The insn that we just executed is itself nullifying the next
           instruction.  Store the condition in the PSW[N] global.
           We asserted PSW[N] = 0 in nullify_over, so that after the
           label we have the proper value in place.  */
        nullify_save(ctx);
        gen_set_label(null_lab);
        ctx->null_cond = cond_make_n(ctx);
    }
    if (status == DISAS_NORETURN) {
        ctx->base.is_jmp = DISAS_NEXT;
    }
    return true;
}

static bool iaqe_variable(const DisasIAQE *e)
{
    return e->base || e->space;
}

static DisasIAQE iaqe_incr(const DisasIAQE *e, int64_t disp)
{
    return (DisasIAQE){
        .space = e->space,
        .base = e->base,
        .disp = e->disp + disp,
    };
}

static DisasIAQE iaqe_branchi(DisasContext *ctx, int64_t disp)
{
    return (DisasIAQE){
        .space = ctx->iaq_b.space,
        .disp = ctx->iaq_f.disp + 8 + disp,
    };
}

static DisasIAQE iaqe_next_absv(DisasContext *ctx, TCGv_i64 var)
{
    return (DisasIAQE){
        .space = ctx->iaq_b.space,
        .base = var,
    };
}

static void copy_iaoq_entry(DisasContext *ctx, TCGv_i64 dest,
                            const DisasIAQE *src)
{
    tcg_gen_addi_i64(dest, src->base ? : cpu_iaoq_f, src->disp);
}

static void install_iaq_entries(DisasContext *ctx, const DisasIAQE *f,
                                const DisasIAQE *b)
{
    DisasIAQE b_next;

    if (b == NULL) {
        b_next = iaqe_incr(f, 4);
        b = &b_next;
    }

    /*
     * There is an edge case
     *    bv   r0(rN)
     *    b,l  disp,r0
     * for which F will use cpu_iaoq_b (from the indirect branch),
     * and B will use cpu_iaoq_f (from the direct branch).
     * In this case we need an extra temporary.
     */
    if (f->base != cpu_iaoq_b) {
        copy_iaoq_entry(ctx, cpu_iaoq_b, b);
        copy_iaoq_entry(ctx, cpu_iaoq_f, f);
    } else if (f->base == b->base) {
        copy_iaoq_entry(ctx, cpu_iaoq_f, f);
        tcg_gen_addi_i64(cpu_iaoq_b, cpu_iaoq_f, b->disp - f->disp);
    } else {
        TCGv_i64 tmp = tcg_temp_new_i64();
        copy_iaoq_entry(ctx, tmp, b);
        copy_iaoq_entry(ctx, cpu_iaoq_f, f);
        tcg_gen_mov_i64(cpu_iaoq_b, tmp);
    }

    if (f->space) {
        tcg_gen_mov_i64(cpu_iasq_f, f->space);
    }
    if (b->space || f->space) {
        tcg_gen_mov_i64(cpu_iasq_b, b->space ? : f->space);
    }
}

static void install_link(DisasContext *ctx, unsigned link, bool with_sr0)
{
    tcg_debug_assert(ctx->null_cond.c == TCG_COND_NEVER);
    if (!link) {
        return;
    }
    DisasIAQE next = iaqe_incr(&ctx->iaq_b, 4);
    copy_iaoq_entry(ctx, cpu_gr[link], &next);
#ifndef CONFIG_USER_ONLY
    if (with_sr0) {
        tcg_gen_mov_i64(cpu_sr[0], cpu_iasq_b);
    }
#endif
}

static void gen_excp_1(int exception)
{
    gen_helper_excp(tcg_env, tcg_constant_i32(exception));
}

static void gen_excp(DisasContext *ctx, int exception)
{
    install_iaq_entries(ctx, &ctx->iaq_f, &ctx->iaq_b);
    nullify_save(ctx);
    gen_excp_1(exception);
    ctx->base.is_jmp = DISAS_NORETURN;
}

static DisasDelayException *delay_excp(DisasContext *ctx, uint8_t excp)
{
    DisasDelayException *e = tcg_malloc(sizeof(DisasDelayException));

    memset(e, 0, sizeof(*e));
    e->next = ctx->delay_excp_list;
    ctx->delay_excp_list = e;

    e->lab = gen_new_label();
    e->insn = ctx->insn;
    e->set_iir = true;
    e->set_n = ctx->psw_n_nonzero ? 0 : -1;
    e->excp = excp;
    e->iaq_f = ctx->iaq_f;
    e->iaq_b = ctx->iaq_b;

    return e;
}

static bool gen_excp_iir(DisasContext *ctx, int exc)
{
    if (ctx->null_cond.c == TCG_COND_NEVER) {
        tcg_gen_st_i64(tcg_constant_i64(ctx->insn),
                       tcg_env, offsetof(CPUHPPAState, cr[CR_IIR]));
        gen_excp(ctx, exc);
    } else {
        DisasDelayException *e = delay_excp(ctx, exc);
        tcg_gen_brcond_i64(tcg_invert_cond(ctx->null_cond.c),
                           ctx->null_cond.a0, ctx->null_cond.a1, e->lab);
        ctx->null_cond = cond_make_f(ctx);
    }
    return true;
}

static bool gen_illegal(DisasContext *ctx)
{
    return gen_excp_iir(ctx, EXCP_ILL);
}

#ifdef CONFIG_USER_ONLY
#define CHECK_MOST_PRIVILEGED(EXCP) \
    return gen_excp_iir(ctx, EXCP)
#else
#define CHECK_MOST_PRIVILEGED(EXCP) \
    do {                                     \
        if (ctx->privilege != 0) {           \
            return gen_excp_iir(ctx, EXCP);  \
        }                                    \
    } while (0)
#endif

static bool use_goto_tb(DisasContext *ctx, const DisasIAQE *f,
                        const DisasIAQE *b)
{
    return (ctx->goto_tb_idx <= TB_EXIT_IDXMAX &&
            !iaqe_variable(f) &&
            (b == NULL || !iaqe_variable(b)) &&
            translator_use_goto_tb(&ctx->base, ctx->iaoq_first + f->disp));
}

/* If the next insn is to be nullified, and it's on the same page,
   and we're not attempting to set a breakpoint on it, then we can
   totally skip the nullified insn.  This avoids creating and
   executing a TB that merely branches to the next TB.  */
static bool use_nullify_skip(DisasContext *ctx)
{
    return (!(tb_cflags(ctx->base.tb) & CF_BP_PAGE)
            && !iaqe_variable(&ctx->iaq_b)
            && (((ctx->iaoq_first + ctx->iaq_b.disp) ^ ctx->iaoq_first)
                & TARGET_PAGE_MASK) == 0);
}

static void gen_goto_tb(DisasContext *ctx,
                        const DisasIAQE *f, const DisasIAQE *b)
{
    install_iaq_entries(ctx, f, b);
    if (use_goto_tb(ctx, f, b)) {
        unsigned which = ctx->goto_tb_idx++;

        tcg_gen_goto_tb(which);
        tcg_gen_exit_tb(ctx->base.tb, which);
    } else {
        tcg_gen_lookup_and_goto_ptr();
    }
}

static bool cond_need_sv(int c)
{
    return c == 2 || c == 3 || c == 6;
}

static bool cond_need_cb(int c)
{
    return c == 4 || c == 5;
}

/*
 * Compute conditional for arithmetic.  See Page 5-3, Table 5-1, of
 * the Parisc 1.1 Architecture Reference Manual for details.
 */

static DisasCond do_cond(DisasContext *ctx, unsigned cf, bool d,
                         TCGv_i64 res, TCGv_i64 uv, TCGv_i64 sv)
{
    TCGCond sign_cond, zero_cond;
    uint64_t sign_imm, zero_imm;
    DisasCond cond;
    TCGv_i64 tmp;

    if (d) {
        /* 64-bit condition. */
        sign_imm = 0;
        sign_cond = TCG_COND_LT;
        zero_imm = 0;
        zero_cond = TCG_COND_EQ;
    } else {
        /* 32-bit condition. */
        sign_imm = 1ull << 31;
        sign_cond = TCG_COND_TSTNE;
        zero_imm = UINT32_MAX;
        zero_cond = TCG_COND_TSTEQ;
    }

    switch (cf >> 1) {
    case 0: /* Never / TR    (0 / 1) */
        cond = cond_make_f(ctx);
        break;
    case 1: /* = / <>        (Z / !Z) */
        cond = cond_make_vi(zero_cond, res, zero_imm);
        break;
    case 2: /* < / >=        (N ^ V / !(N ^ V) */
        tmp = tcg_temp_new_i64();
        tcg_gen_xor_i64(tmp, res, sv);
        cond = cond_make_ti(sign_cond, tmp, sign_imm);
        break;
    case 3: /* <= / >        (N ^ V) | Z / !((N ^ V) | Z) */
        /*
         * Simplify:
         *   (N ^ V) | Z
         *   ((res < 0) ^ (sv < 0)) | !res
         *   ((res ^ sv) < 0) | !res
         *   ((res ^ sv) < 0 ? 1 : !res)
         *   !((res ^ sv) < 0 ? 0 : res)
         */
        tmp = tcg_temp_new_i64();
        tcg_gen_xor_i64(tmp, res, sv);
        tcg_gen_movcond_i64(sign_cond, tmp,
                            tmp, tcg_constant_i64(sign_imm),
                            ctx->zero, res);
        cond = cond_make_ti(zero_cond, tmp, zero_imm);
        break;
    case 4: /* NUV / UV      (!UV / UV) */
        cond = cond_make_vi(TCG_COND_EQ, uv, 0);
        break;
    case 5: /* ZNV / VNZ     (!UV | Z / UV & !Z) */
        tmp = tcg_temp_new_i64();
        tcg_gen_movcond_i64(TCG_COND_EQ, tmp, uv, ctx->zero, ctx->zero, res);
        cond = cond_make_ti(zero_cond, tmp, zero_imm);
        break;
    case 6: /* SV / NSV      (V / !V) */
        cond = cond_make_vi(sign_cond, sv, sign_imm);
        break;
    case 7: /* OD / EV */
        cond = cond_make_vi(TCG_COND_TSTNE, res, 1);
        break;
    default:
        g_assert_not_reached();
    }
    if (cf & 1) {
        cond.c = tcg_invert_cond(cond.c);
    }

    return cond;
}

/* Similar, but for the special case of subtraction without borrow, we
   can use the inputs directly.  This can allow other computation to be
   deleted as unused.  */

static DisasCond do_sub_cond(DisasContext *ctx, unsigned cf, bool d,
                             TCGv_i64 res, TCGv_i64 in1,
                             TCGv_i64 in2, TCGv_i64 sv)
{
    TCGCond tc;
    bool ext_uns;

    switch (cf >> 1) {
    case 1: /* = / <> */
        tc = TCG_COND_EQ;
        ext_uns = true;
        break;
    case 2: /* < / >= */
        tc = TCG_COND_LT;
        ext_uns = false;
        break;
    case 3: /* <= / > */
        tc = TCG_COND_LE;
        ext_uns = false;
        break;
    case 4: /* << / >>= */
        tc = TCG_COND_LTU;
        ext_uns = true;
        break;
    case 5: /* <<= / >> */
        tc = TCG_COND_LEU;
        ext_uns = true;
        break;
    default:
        return do_cond(ctx, cf, d, res, NULL, sv);
    }

    if (cf & 1) {
        tc = tcg_invert_cond(tc);
    }
    if (!d) {
        TCGv_i64 t1 = tcg_temp_new_i64();
        TCGv_i64 t2 = tcg_temp_new_i64();

        if (ext_uns) {
            tcg_gen_ext32u_i64(t1, in1);
            tcg_gen_ext32u_i64(t2, in2);
        } else {
            tcg_gen_ext32s_i64(t1, in1);
            tcg_gen_ext32s_i64(t2, in2);
        }
        return cond_make_tt(tc, t1, t2);
    }
    return cond_make_vv(tc, in1, in2);
}

/*
 * Similar, but for logicals, where the carry and overflow bits are not
 * computed, and use of them is undefined.
 *
 * Undefined or not, hardware does not trap.  It seems reasonable to
 * assume hardware treats cases c={4,5,6} as if C=0 & V=0, since that's
 * how cases c={2,3} are treated.
 */

static DisasCond do_log_cond(DisasContext *ctx, unsigned cf, bool d,
                             TCGv_i64 res)
{
    TCGCond tc;
    uint64_t imm;

    switch (cf >> 1) {
    case 0:  /* never / always */
    case 4:  /* undef, C */
    case 5:  /* undef, C & !Z */
    case 6:  /* undef, V */
        return cf & 1 ? cond_make_t(ctx) : cond_make_f(ctx);
    case 1:  /* == / <> */
        tc = d ? TCG_COND_EQ : TCG_COND_TSTEQ;
        imm = d ? 0 : UINT32_MAX;
        break;
    case 2:  /* < / >= */
        tc = d ? TCG_COND_LT : TCG_COND_TSTNE;
        imm = d ? 0 : 1ull << 31;
        break;
    case 3:  /* <= / > */
        tc = cf & 1 ? TCG_COND_GT : TCG_COND_LE;
        if (!d) {
            TCGv_i64 tmp = tcg_temp_new_i64();
            tcg_gen_ext32s_i64(tmp, res);
            return cond_make_ti(tc, tmp, 0);
        }
        return cond_make_vi(tc, res, 0);
    case 7: /* OD / EV */
        tc = TCG_COND_TSTNE;
        imm = 1;
        break;
    default:
        g_assert_not_reached();
    }
    if (cf & 1) {
        tc = tcg_invert_cond(tc);
    }
    return cond_make_vi(tc, res, imm);
}

/* Similar, but for shift/extract/deposit conditions.  */

static DisasCond do_sed_cond(DisasContext *ctx, unsigned orig, bool d,
                             TCGv_i64 res)
{
    unsigned c, f;

    /* Convert the compressed condition codes to standard.
       0-2 are the same as logicals (nv,<,<=), while 3 is OD.
       4-7 are the reverse of 0-3.  */
    c = orig & 3;
    if (c == 3) {
        c = 7;
    }
    f = (orig & 4) / 4;

    return do_log_cond(ctx, c * 2 + f, d, res);
}

/* Similar, but for unit zero conditions.  */
static DisasCond do_unit_zero_cond(DisasContext *ctx, unsigned cf, bool d, TCGv_i64 res)
{
    TCGv_i64 tmp;
    uint64_t d_repl = d ? 0x0000000100000001ull : 1;
    uint64_t ones = 0, sgns = 0;

    switch (cf >> 1) {
    case 1: /* SBW / NBW */
        if (d) {
            ones = d_repl;
            sgns = d_repl << 31;
        }
        break;
    case 2: /* SBZ / NBZ */
        ones = d_repl * 0x01010101u;
        sgns = ones << 7;
        break;
    case 3: /* SHZ / NHZ */
        ones = d_repl * 0x00010001u;
        sgns = ones << 15;
        break;
    }
    if (ones == 0) {
        /* Undefined, or 0/1 (never/always). */
        return cf & 1 ? cond_make_t(ctx) : cond_make_f(ctx);
    }

    /*
     * See hasless(v,1) from
     * https://graphics.stanford.edu/~seander/bithacks.html#ZeroInWord
     */
    tmp = tcg_temp_new_i64();
    tcg_gen_subi_i64(tmp, res, ones);
    tcg_gen_andc_i64(tmp, tmp, res);

    return cond_make_ti(cf & 1 ? TCG_COND_TSTEQ : TCG_COND_TSTNE, tmp, sgns);
}

static TCGv_i64 get_carry(DisasContext *ctx, bool d,
                          TCGv_i64 cb, TCGv_i64 cb_msb)
{
    if (!d) {
        TCGv_i64 t = tcg_temp_new_i64();
        tcg_gen_extract_i64(t, cb, 32, 1);
        return t;
    }
    return cb_msb;
}

static TCGv_i64 get_psw_carry(DisasContext *ctx, bool d)
{
    return get_carry(ctx, d, cpu_psw_cb, cpu_psw_cb_msb);
}

/* Compute signed overflow for addition.  */
static TCGv_i64 do_add_sv(DisasContext *ctx, TCGv_i64 res,
                          TCGv_i64 in1, TCGv_i64 in2,
                          TCGv_i64 orig_in1, int shift, bool d)
{
    TCGv_i64 sv = tcg_temp_new_i64();
    TCGv_i64 tmp = tcg_temp_new_i64();

    tcg_gen_xor_i64(sv, res, in1);
    tcg_gen_xor_i64(tmp, in1, in2);
    tcg_gen_andc_i64(sv, sv, tmp);

    switch (shift) {
    case 0:
        break;
    case 1:
        /* Shift left by one and compare the sign. */
        tcg_gen_add_i64(tmp, orig_in1, orig_in1);
        tcg_gen_xor_i64(tmp, tmp, orig_in1);
        /* Incorporate into the overflow. */
        tcg_gen_or_i64(sv, sv, tmp);
        break;
    default:
        {
            int sign_bit = d ? 63 : 31;

            /* Compare the sign against all lower bits. */
            tcg_gen_sextract_i64(tmp, orig_in1, sign_bit, 1);
            tcg_gen_xor_i64(tmp, tmp, orig_in1);
            /*
             * If one of the bits shifting into or through the sign
             * differs, then we have overflow.
             */
            tcg_gen_extract_i64(tmp, tmp, sign_bit - shift, shift);
            tcg_gen_movcond_i64(TCG_COND_NE, sv, tmp, ctx->zero,
                                tcg_constant_i64(-1), sv);
        }
    }
    return sv;
}

/* Compute unsigned overflow for addition.  */
static TCGv_i64 do_add_uv(DisasContext *ctx, TCGv_i64 cb, TCGv_i64 cb_msb,
                          TCGv_i64 in1, int shift, bool d)
{
    if (shift == 0) {
        return get_carry(ctx, d, cb, cb_msb);
    } else {
        TCGv_i64 tmp = tcg_temp_new_i64();
        tcg_gen_extract_i64(tmp, in1, (d ? 63 : 31) - shift, shift);
        tcg_gen_or_i64(tmp, tmp, get_carry(ctx, d, cb, cb_msb));
        return tmp;
    }
}

/* Compute signed overflow for subtraction.  */
static TCGv_i64 do_sub_sv(DisasContext *ctx, TCGv_i64 res,
                          TCGv_i64 in1, TCGv_i64 in2)
{
    TCGv_i64 sv = tcg_temp_new_i64();
    TCGv_i64 tmp = tcg_temp_new_i64();

    tcg_gen_xor_i64(sv, res, in1);
    tcg_gen_xor_i64(tmp, in1, in2);
    tcg_gen_and_i64(sv, sv, tmp);

    return sv;
}

static void gen_tc(DisasContext *ctx, DisasCond *cond)
{
    DisasDelayException *e;

    switch (cond->c) {
    case TCG_COND_NEVER:
        break;
    case TCG_COND_ALWAYS:
        gen_excp_iir(ctx, EXCP_COND);
        break;
    default:
        e = delay_excp(ctx, EXCP_COND);
        tcg_gen_brcond_i64(cond->c, cond->a0, cond->a1, e->lab);
        /* In the non-trap path, the condition is known false. */
        *cond = cond_make_f(ctx);
        break;
    }
}

static void gen_tsv(DisasContext *ctx, TCGv_i64 *sv, bool d)
{
    DisasCond cond = do_cond(ctx, /* SV */ 12, d, NULL, NULL, *sv);
    DisasDelayException *e = delay_excp(ctx, EXCP_OVERFLOW);

    tcg_gen_brcond_i64(cond.c, cond.a0, cond.a1, e->lab);

    /* In the non-trap path, V is known zero. */
    *sv = tcg_constant_i64(0);
}

static void do_add(DisasContext *ctx, unsigned rt, TCGv_i64 orig_in1,
                   TCGv_i64 in2, unsigned shift, bool is_l,
                   bool is_tsv, bool is_tc, bool is_c, unsigned cf, bool d)
{
    TCGv_i64 dest, cb, cb_msb, in1, uv, sv, tmp;
    unsigned c = cf >> 1;
    DisasCond cond;

    dest = tcg_temp_new_i64();
    cb = NULL;
    cb_msb = NULL;

    in1 = orig_in1;
    if (shift) {
        tmp = tcg_temp_new_i64();
        tcg_gen_shli_i64(tmp, in1, shift);
        in1 = tmp;
    }

    if (!is_l || cond_need_cb(c)) {
        cb_msb = tcg_temp_new_i64();
        cb = tcg_temp_new_i64();

        if (is_c) {
            tcg_gen_addcio_i64(dest, cb_msb, in1, in2, get_psw_carry(ctx, d));
        } else {
            tcg_gen_add2_i64(dest, cb_msb, in1, ctx->zero, in2, ctx->zero);
        }
        tcg_gen_xor_i64(cb, in1, in2);
        tcg_gen_xor_i64(cb, cb, dest);
    } else {
        tcg_gen_add_i64(dest, in1, in2);
        if (is_c) {
            tcg_gen_add_i64(dest, dest, get_psw_carry(ctx, d));
        }
    }

    /* Compute signed overflow if required.  */
    sv = NULL;
    if (is_tsv || cond_need_sv(c)) {
        sv = do_add_sv(ctx, dest, in1, in2, orig_in1, shift, d);
        if (is_tsv) {
            gen_tsv(ctx, &sv, d);
        }
    }

    /* Compute unsigned overflow if required.  */
    uv = NULL;
    if (cond_need_cb(c)) {
        uv = do_add_uv(ctx, cb, cb_msb, orig_in1, shift, d);
    }

    /* Emit any conditional trap before any writeback.  */
    cond = do_cond(ctx, cf, d, dest, uv, sv);
    if (is_tc) {
        gen_tc(ctx, &cond);
    }

    /* Write back the result.  */
    if (!is_l) {
        save_or_nullify(ctx, cpu_psw_cb, cb);
        save_or_nullify(ctx, cpu_psw_cb_msb, cb_msb);
    }
    save_gpr(ctx, rt, dest);

    /* Install the new nullification.  */
    ctx->null_cond = cond;
}

static bool do_add_reg(DisasContext *ctx, arg_rrr_cf_d_sh *a,
                       bool is_l, bool is_tsv, bool is_tc, bool is_c)
{
    TCGv_i64 tcg_r1, tcg_r2;

    if (unlikely(is_tc && a->cf == 1)) {
        /* Unconditional trap on condition. */
        return gen_excp_iir(ctx, EXCP_COND);
    }
    if (a->cf) {
        nullify_over(ctx);
    }
    tcg_r1 = load_gpr(ctx, a->r1);
    tcg_r2 = load_gpr(ctx, a->r2);
    do_add(ctx, a->t, tcg_r1, tcg_r2, a->sh, is_l,
           is_tsv, is_tc, is_c, a->cf, a->d);
    return nullify_end(ctx);
}

static bool do_add_imm(DisasContext *ctx, arg_rri_cf *a,
                       bool is_tsv, bool is_tc)
{
    TCGv_i64 tcg_im, tcg_r2;

    if (unlikely(is_tc && a->cf == 1)) {
        /* Unconditional trap on condition. */
        return gen_excp_iir(ctx, EXCP_COND);
    }
    if (a->cf) {
        nullify_over(ctx);
    }
    tcg_im = tcg_constant_i64(a->i);
    tcg_r2 = load_gpr(ctx, a->r);
    /* All ADDI conditions are 32-bit. */
    do_add(ctx, a->t, tcg_im, tcg_r2, 0, 0, is_tsv, is_tc, 0, a->cf, false);
    return nullify_end(ctx);
}

static void do_sub(DisasContext *ctx, unsigned rt, TCGv_i64 in1,
                   TCGv_i64 in2, bool is_tsv, bool is_b,
                   bool is_tc, unsigned cf, bool d)
{
    TCGv_i64 dest, sv, cb, cb_msb;
    unsigned c = cf >> 1;
    DisasCond cond;

    dest = tcg_temp_new_i64();
    cb = tcg_temp_new_i64();
    cb_msb = tcg_temp_new_i64();

    if (is_b) {
        /* DEST,C = IN1 + ~IN2 + C.  */
        tcg_gen_not_i64(cb, in2);
        tcg_gen_addcio_i64(dest, cb_msb, in1, cb, get_psw_carry(ctx, d));
        tcg_gen_xor_i64(cb, cb, in1);
        tcg_gen_xor_i64(cb, cb, dest);
    } else {
        /*
         * DEST,C = IN1 + ~IN2 + 1.  We can produce the same result in fewer
         * operations by seeding the high word with 1 and subtracting.
         */
        TCGv_i64 one = tcg_constant_i64(1);
        tcg_gen_sub2_i64(dest, cb_msb, in1, one, in2, ctx->zero);
        tcg_gen_eqv_i64(cb, in1, in2);
        tcg_gen_xor_i64(cb, cb, dest);
    }

    /* Compute signed overflow if required.  */
    sv = NULL;
    if (is_tsv || cond_need_sv(c)) {
        sv = do_sub_sv(ctx, dest, in1, in2);
        if (is_tsv) {
            gen_tsv(ctx, &sv, d);
        }
    }

    /* Compute the condition.  We cannot use the special case for borrow.  */
    if (!is_b) {
        cond = do_sub_cond(ctx, cf, d, dest, in1, in2, sv);
    } else {
        cond = do_cond(ctx, cf, d, dest, get_carry(ctx, d, cb, cb_msb), sv);
    }

    /* Emit any conditional trap before any writeback.  */
    if (is_tc) {
        gen_tc(ctx, &cond);
    }

    /* Write back the result.  */
    save_or_nullify(ctx, cpu_psw_cb, cb);
    save_or_nullify(ctx, cpu_psw_cb_msb, cb_msb);
    save_gpr(ctx, rt, dest);

    /* Install the new nullification.  */
    ctx->null_cond = cond;
}

static bool do_sub_reg(DisasContext *ctx, arg_rrr_cf_d *a,
                       bool is_tsv, bool is_b, bool is_tc)
{
    TCGv_i64 tcg_r1, tcg_r2;

    if (a->cf) {
        nullify_over(ctx);
    }
    tcg_r1 = load_gpr(ctx, a->r1);
    tcg_r2 = load_gpr(ctx, a->r2);
    do_sub(ctx, a->t, tcg_r1, tcg_r2, is_tsv, is_b, is_tc, a->cf, a->d);
    return nullify_end(ctx);
}

static bool do_sub_imm(DisasContext *ctx, arg_rri_cf *a, bool is_tsv)
{
    TCGv_i64 tcg_im, tcg_r2;

    if (a->cf) {
        nullify_over(ctx);
    }
    tcg_im = tcg_constant_i64(a->i);
    tcg_r2 = load_gpr(ctx, a->r);
    /* All SUBI conditions are 32-bit. */
    do_sub(ctx, a->t, tcg_im, tcg_r2, is_tsv, 0, 0, a->cf, false);
    return nullify_end(ctx);
}

static void do_cmpclr(DisasContext *ctx, unsigned rt, TCGv_i64 in1,
                      TCGv_i64 in2, unsigned cf, bool d)
{
    TCGv_i64 dest, sv;
    DisasCond cond;

    dest = tcg_temp_new_i64();
    tcg_gen_sub_i64(dest, in1, in2);

    /* Compute signed overflow if required.  */
    sv = NULL;
    if (cond_need_sv(cf >> 1)) {
        sv = do_sub_sv(ctx, dest, in1, in2);
    }

    /* Form the condition for the compare.  */
    cond = do_sub_cond(ctx, cf, d, dest, in1, in2, sv);

    /* Clear.  */
    tcg_gen_movi_i64(dest, 0);
    save_gpr(ctx, rt, dest);

    /* Install the new nullification.  */
    ctx->null_cond = cond;
}

static void do_log(DisasContext *ctx, unsigned rt, TCGv_i64 in1,
                   TCGv_i64 in2, unsigned cf, bool d,
                   void (*fn)(TCGv_i64, TCGv_i64, TCGv_i64))
{
    TCGv_i64 dest = dest_gpr(ctx, rt);

    /* Perform the operation, and writeback.  */
    fn(dest, in1, in2);
    save_gpr(ctx, rt, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_log_cond(ctx, cf, d, dest);
}

static bool do_log_reg(DisasContext *ctx, arg_rrr_cf_d *a,
                       void (*fn)(TCGv_i64, TCGv_i64, TCGv_i64))
{
    TCGv_i64 tcg_r1, tcg_r2;

    if (a->cf) {
        nullify_over(ctx);
    }
    tcg_r1 = load_gpr(ctx, a->r1);
    tcg_r2 = load_gpr(ctx, a->r2);
    do_log(ctx, a->t, tcg_r1, tcg_r2, a->cf, a->d, fn);
    return nullify_end(ctx);
}

static void do_unit_addsub(DisasContext *ctx, unsigned rt, TCGv_i64 in1,
                           TCGv_i64 in2, unsigned cf, bool d,
                           bool is_tc, bool is_add)
{
    TCGv_i64 dest = tcg_temp_new_i64();
    uint64_t test_cb = 0;
    DisasCond cond;

    /* Select which carry-out bits to test. */
    switch (cf >> 1) {
    case 4: /* NDC / SDC -- 4-bit carries */
        test_cb = dup_const(MO_8, 0x88);
        break;
    case 5: /* NWC / SWC -- 32-bit carries */
        if (d) {
            test_cb = dup_const(MO_32, INT32_MIN);
        } else {
            cf &= 1; /* undefined -- map to never/always */
        }
        break;
    case 6: /* NBC / SBC -- 8-bit carries */
        test_cb = dup_const(MO_8, INT8_MIN);
        break;
    case 7: /* NHC / SHC -- 16-bit carries */
        test_cb = dup_const(MO_16, INT16_MIN);
        break;
    }
    if (!d) {
        test_cb = (uint32_t)test_cb;
    }

    if (!test_cb) {
        /* No need to compute carries if we don't need to test them. */
        if (is_add) {
            tcg_gen_add_i64(dest, in1, in2);
        } else {
            tcg_gen_sub_i64(dest, in1, in2);
        }
        cond = do_unit_zero_cond(ctx, cf, d, dest);
    } else {
        TCGv_i64 cb = tcg_temp_new_i64();

        if (d) {
            TCGv_i64 cb_msb = tcg_temp_new_i64();
            if (is_add) {
                tcg_gen_add2_i64(dest, cb_msb, in1, ctx->zero, in2, ctx->zero);
                tcg_gen_xor_i64(cb, in1, in2);
            } else {
                /* See do_sub, !is_b. */
                TCGv_i64 one = tcg_constant_i64(1);
                tcg_gen_sub2_i64(dest, cb_msb, in1, one, in2, ctx->zero);
                tcg_gen_eqv_i64(cb, in1, in2);
            }
            tcg_gen_xor_i64(cb, cb, dest);
            tcg_gen_extract2_i64(cb, cb, cb_msb, 1);
        } else {
            if (is_add) {
                tcg_gen_add_i64(dest, in1, in2);
                tcg_gen_xor_i64(cb, in1, in2);
            } else {
                tcg_gen_sub_i64(dest, in1, in2);
                tcg_gen_eqv_i64(cb, in1, in2);
            }
            tcg_gen_xor_i64(cb, cb, dest);
            tcg_gen_shri_i64(cb, cb, 1);
        }

        cond = cond_make_ti(cf & 1 ? TCG_COND_TSTEQ : TCG_COND_TSTNE,
                            cb, test_cb);
    }

    if (is_tc) {
        gen_tc(ctx, &cond);
    }
    save_gpr(ctx, rt, dest);

    ctx->null_cond = cond;
}

#ifndef CONFIG_USER_ONLY
/* The "normal" usage is SP >= 0, wherein SP == 0 selects the space
   from the top 2 bits of the base register.  There are a few system
   instructions that have a 3-bit space specifier, for which SR0 is
   not special.  To handle this, pass ~SP.  */
static TCGv_i64 space_select(DisasContext *ctx, int sp, TCGv_i64 base)
{
    TCGv_ptr ptr;
    TCGv_i64 tmp;
    TCGv_i64 spc;

    if (sp != 0) {
        if (sp < 0) {
            sp = ~sp;
        }
        spc = tcg_temp_new_i64();
        load_spr(ctx, spc, sp);
        return spc;
    }
    if (ctx->tb_flags & TB_FLAG_SR_SAME) {
        return cpu_srH;
    }

    ptr = tcg_temp_new_ptr();
    tmp = tcg_temp_new_i64();
    spc = tcg_temp_new_i64();

    /* Extract top 2 bits of the address, shift left 3 for uint64_t index. */
    tcg_gen_shri_i64(tmp, base, (ctx->tb_flags & PSW_W ? 64 : 32) - 5);
    tcg_gen_andi_i64(tmp, tmp, 030);
    tcg_gen_trunc_i64_ptr(ptr, tmp);

    tcg_gen_add_ptr(ptr, ptr, tcg_env);
    tcg_gen_ld_i64(spc, ptr, offsetof(CPUHPPAState, sr[4]));

    return spc;
}
#endif

static void form_gva(DisasContext *ctx, TCGv_i64 *pgva, TCGv_i64 *pofs,
                     unsigned rb, unsigned rx, int scale, int64_t disp,
                     unsigned sp, int modify, bool is_phys)
{
    TCGv_i64 base = load_gpr(ctx, rb);
    TCGv_i64 ofs;
    TCGv_i64 addr;

    set_insn_breg(ctx, rb);

    /* Note that RX is mutually exclusive with DISP.  */
    if (rx) {
        ofs = tcg_temp_new_i64();
        tcg_gen_shli_i64(ofs, cpu_gr[rx], scale);
        tcg_gen_add_i64(ofs, ofs, base);
    } else if (disp || modify) {
        ofs = tcg_temp_new_i64();
        tcg_gen_addi_i64(ofs, base, disp);
    } else {
        ofs = base;
    }

    *pofs = ofs;
    *pgva = addr = tcg_temp_new_i64();
    tcg_gen_andi_i64(addr, modify <= 0 ? ofs : base,
                     ctx->gva_offset_mask);
#ifndef CONFIG_USER_ONLY
    if (!is_phys) {
        tcg_gen_or_i64(addr, addr, space_select(ctx, sp, base));
    }
#endif
}

/* Emit a memory load.  The modify parameter should be
 * < 0 for pre-modify,
 * > 0 for post-modify,
 * = 0 for no base register update.
 */
static void do_load_32(DisasContext *ctx, TCGv_i32 dest, unsigned rb,
                       unsigned rx, int scale, int64_t disp,
                       unsigned sp, int modify, MemOp mop)
{
    TCGv_i64 ofs;
    TCGv_i64 addr;

    /* Caller uses nullify_over/nullify_end.  */
    assert(ctx->null_cond.c == TCG_COND_NEVER);

    mop |= ctx->mo_align;
    mop |= mo_endian(ctx);
    form_gva(ctx, &addr, &ofs, rb, rx, scale, disp, sp, modify,
             MMU_DISABLED(ctx));
    tcg_gen_qemu_ld_i32(dest, addr, ctx->mmu_idx, mop);
    if (modify) {
        save_gpr(ctx, rb, ofs);
    }
}

static void do_load_64(DisasContext *ctx, TCGv_i64 dest, unsigned rb,
                       unsigned rx, int scale, int64_t disp,
                       unsigned sp, int modify, MemOp mop)
{
    TCGv_i64 ofs;
    TCGv_i64 addr;

    /* Caller uses nullify_over/nullify_end.  */
    assert(ctx->null_cond.c == TCG_COND_NEVER);

    mop |= ctx->mo_align;
    mop |= mo_endian(ctx);
     form_gva(ctx, &addr, &ofs, rb, rx, scale, disp, sp, modify,
             MMU_DISABLED(ctx));
    tcg_gen_qemu_ld_i64(dest, addr, ctx->mmu_idx, mop);
    if (modify) {
        save_gpr(ctx, rb, ofs);
    }
}

static void do_store_32(DisasContext *ctx, TCGv_i32 src, unsigned rb,
                        unsigned rx, int scale, int64_t disp,
                        unsigned sp, int modify, MemOp mop)
{
    TCGv_i64 ofs;
    TCGv_i64 addr;

    /* Caller uses nullify_over/nullify_end.  */
    assert(ctx->null_cond.c == TCG_COND_NEVER);

    mop |= ctx->mo_align;
    mop |= mo_endian(ctx);
    form_gva(ctx, &addr, &ofs, rb, rx, scale, disp, sp, modify,
             MMU_DISABLED(ctx));
    tcg_gen_qemu_st_i32(src, addr, ctx->mmu_idx, mop);
    if (modify) {
        save_gpr(ctx, rb, ofs);
    }
}

static void do_store_64(DisasContext *ctx, TCGv_i64 src, unsigned rb,
                        unsigned rx, int scale, int64_t disp,
                        unsigned sp, int modify, MemOp mop)
{
    TCGv_i64 ofs;
    TCGv_i64 addr;

    /* Caller uses nullify_over/nullify_end.  */
    assert(ctx->null_cond.c == TCG_COND_NEVER);

    mop |= ctx->mo_align;
    mop |= mo_endian(ctx);
    form_gva(ctx, &addr, &ofs, rb, rx, scale, disp, sp, modify,
             MMU_DISABLED(ctx));
    tcg_gen_qemu_st_i64(src, addr, ctx->mmu_idx, mop);
    if (modify) {
        save_gpr(ctx, rb, ofs);
    }
}

static bool do_load(DisasContext *ctx, unsigned rt, unsigned rb,
                    unsigned rx, int scale, int64_t disp,
                    unsigned sp, int modify, MemOp mop)
{
    TCGv_i64 dest;

    nullify_over(ctx);

    if (modify == 0) {
        /* No base register update.  */
        dest = dest_gpr(ctx, rt);
    } else {
        /* Make sure if RT == RB, we see the result of the load.  */
        dest = tcg_temp_new_i64();
    }
    do_load_64(ctx, dest, rb, rx, scale, disp, sp, modify, mop);
    save_gpr(ctx, rt, dest);

    return nullify_end(ctx);
}

static void gen_fp_assist_check(DisasContext *ctx)
{
#ifndef CONFIG_USER_ONLY
    if (!ctx->is_pa20) {
        TCGv_i32 fpsr = tcg_temp_new_i32();
        DisasDelayException *e = delay_excp(ctx, EXCP_ASSIST_DELAYED);

        tcg_gen_ld_i32(fpsr, tcg_env, offsetof(CPUHPPAState, fr0_shadow));
        tcg_gen_brcondi_i32(TCG_COND_TSTNE, fpsr, R_FPSR_T_MASK, e->lab);
    }
#endif
}

static void fp_nullify_over(DisasContext *ctx)
{
    nullify_over(ctx);
    gen_fp_assist_check(ctx);
}

static bool do_floadw(DisasContext *ctx, unsigned rt, unsigned rb,
                      unsigned rx, int scale, int64_t disp,
                      unsigned sp, int modify)
{
    TCGv_i32 tmp;

    fp_nullify_over(ctx);

    tmp = tcg_temp_new_i32();
    do_load_32(ctx, tmp, rb, rx, scale, disp, sp, modify, MO_UL);
    save_frw_i32(rt, tmp);

    if (rt == 0) {
        gen_helper_loaded_fr0(tcg_env);
#ifndef CONFIG_USER_ONLY
        /* FPSR.T may have changed: TB_FLAG_FP_TRAP. */
        ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
#endif
    }

    return nullify_end(ctx);
}

static bool gen_fmem_excp(DisasContext *ctx, arg_ldst *a, MemOp mop, int type)
{
#ifndef CONFIG_USER_ONLY
    TCGv_i64 addr, ofs;

    nullify_over(ctx);
    form_gva(ctx, &addr, &ofs, a->b, a->x,
             a->scale ? mop & MO_SIZE : 0, a->disp, a->sp, a->m,
             MMU_DISABLED(ctx));
    gen_helper_fpu_mem(tcg_env, addr, tcg_constant_i32(ctx->mmu_idx),
                       tcg_constant_i32(mop | ctx->mo_align | mo_endian(ctx)),
                       tcg_constant_i32(type));
    ctx->base.is_jmp = DISAS_NORETURN;
    return nullify_end(ctx);
#else
    g_assert_not_reached();
#endif
}

static bool trans_fldw(DisasContext *ctx, arg_ldst *a)
{
    if (ctx->tb_flags & TB_FLAG_FPU_DISABLED) {
        return gen_fmem_excp(ctx, a, MO_UL, PAGE_READ);
    }
    if (ctx->tb_flags & TB_FLAG_FP_TRAP) {
        return gen_excp_iir(ctx, EXCP_ASSIST);
    }
    return do_floadw(ctx, a->t, a->b, a->x, a->scale ? 2 : 0,
                     a->disp, a->sp, a->m);
}

static bool do_floadd(DisasContext *ctx, unsigned rt, unsigned rb,
                      unsigned rx, int scale, int64_t disp,
                      unsigned sp, int modify)
{
    TCGv_i64 tmp;

    fp_nullify_over(ctx);

    tmp = tcg_temp_new_i64();
    do_load_64(ctx, tmp, rb, rx, scale, disp, sp, modify, MO_UQ);
    save_frd(rt, tmp);

    if (rt == 0) {
        gen_helper_loaded_fr0(tcg_env);
#ifndef CONFIG_USER_ONLY
        /* FPSR.T may have changed: TB_FLAG_FP_TRAP. */
        ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
#endif
    }

    return nullify_end(ctx);
}

static bool trans_fldd(DisasContext *ctx, arg_ldst *a)
{
    if (ctx->tb_flags & TB_FLAG_FPU_DISABLED) {
        return gen_fmem_excp(ctx, a, MO_UQ, PAGE_READ);
    }
    if (ctx->tb_flags & TB_FLAG_FP_TRAP) {
        return gen_excp_iir(ctx, EXCP_ASSIST);
    }
    return do_floadd(ctx, a->t, a->b, a->x, a->scale ? 3 : 0,
                     a->disp, a->sp, a->m);
}

static bool do_store(DisasContext *ctx, unsigned rt, unsigned rb,
                     int64_t disp, unsigned sp,
                     int modify, MemOp mop)
{
    nullify_over(ctx);
    do_store_64(ctx, load_gpr(ctx, rt), rb, 0, 0, disp, sp, modify, mop);
    return nullify_end(ctx);
}

static bool do_fstorew(DisasContext *ctx, unsigned rt, unsigned rb,
                       unsigned rx, int scale, int64_t disp,
                       unsigned sp, int modify)
{
    TCGv_i32 tmp;

    fp_nullify_over(ctx);

    tmp = load_frw_i32(rt);
    do_store_32(ctx, tmp, rb, rx, scale, disp, sp, modify, MO_UL);

    return nullify_end(ctx);
}

static bool trans_fstw(DisasContext *ctx, arg_ldst *a)
{
    if (ctx->tb_flags & TB_FLAG_FPU_DISABLED) {
        return gen_fmem_excp(ctx, a, MO_UL, PAGE_WRITE);
    }
    if (ctx->tb_flags & TB_FLAG_FP_TRAP) {
        return gen_excp_iir(ctx, EXCP_ASSIST);
    }
    return do_fstorew(ctx, a->t, a->b, a->x, a->scale ? 2 : 0,
                      a->disp, a->sp, a->m);
}

static bool do_fstored(DisasContext *ctx, unsigned rt, unsigned rb,
                       unsigned rx, int scale, int64_t disp,
                       unsigned sp, int modify)
{
    TCGv_i64 tmp;

    nullify_over(ctx);

    if (rt != 0) {
        gen_fp_assist_check(ctx);
    }
    tmp = load_frd(rt);
    do_store_64(ctx, tmp, rb, rx, scale, disp, sp, modify, MO_UQ);
#ifndef CONFIG_USER_ONLY
    if (rt == 0 && !ctx->is_pa20) {
        TCGv_i32 fpsr = tcg_temp_new_i32();

        /* FSTD FR0 saves T in memory and clears it only after the store. */
        tcg_gen_andi_i64(tmp, tmp, ~((uint64_t)R_FPSR_T_MASK << 32));
        save_frd(0, tmp);
        tcg_gen_extrh_i64_i32(fpsr, tmp);
        tcg_gen_st_i32(fpsr, tcg_env, offsetof(CPUHPPAState, fr0_shadow));
    }
#endif

#ifndef CONFIG_USER_ONLY
    if (rt == 0) {
        /* Storing the status register clears FPSR.T. */
        gen_helper_stored_fr0(tcg_env);
        if (ctx->tb_flags & TB_FLAG_FP_TRAP) {
            ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
        }
    }
#endif

    return nullify_end(ctx);
}

static bool trans_fstd(DisasContext *ctx, arg_ldst *a)
{
    if (ctx->tb_flags & TB_FLAG_FPU_DISABLED) {
        return gen_fmem_excp(ctx, a, MO_UQ, PAGE_WRITE);
    }
    /* With a delayed trap pending, only a store of fr0 runs. */
    if ((ctx->tb_flags & TB_FLAG_FP_TRAP) && a->t != 0) {
        return gen_excp_iir(ctx, EXCP_ASSIST);
    }
    return do_fstored(ctx, a->t, a->b, a->x, a->scale ? 3 : 0,
                      a->disp, a->sp, a->m);
}

static bool do_fop_wew(DisasContext *ctx, unsigned rt, unsigned ra,
                       void (*func)(TCGv_i32, TCGv_env, TCGv_i32))
{
    TCGv_i32 tmp;

    fp_nullify_over(ctx);
    tmp = load_frw0_i32(ra);

    func(tmp, tcg_env, tmp);

    save_frw_i32(rt, tmp);
    return nullify_end(ctx);
}

static bool do_fop_wed(DisasContext *ctx, unsigned rt, unsigned ra,
                       void (*func)(TCGv_i32, TCGv_env, TCGv_i64))
{
    TCGv_i32 dst;
    TCGv_i64 src;

    fp_nullify_over(ctx);
    src = load_frd0(ra);
    dst = tcg_temp_new_i32();

    func(dst, tcg_env, src);

    save_frw_i32(rt, dst);
    return nullify_end(ctx);
}

static bool do_fop_ded(DisasContext *ctx, unsigned rt, unsigned ra,
                       void (*func)(TCGv_i64, TCGv_env, TCGv_i64))
{
    TCGv_i64 tmp;

    fp_nullify_over(ctx);
    tmp = load_frd0(ra);

    func(tmp, tcg_env, tmp);

    save_frd(rt, tmp);
    return nullify_end(ctx);
}

static bool do_fop_dew(DisasContext *ctx, unsigned rt, unsigned ra,
                       void (*func)(TCGv_i64, TCGv_env, TCGv_i32))
{
    TCGv_i32 src;
    TCGv_i64 dst;

    fp_nullify_over(ctx);
    src = load_frw0_i32(ra);
    dst = tcg_temp_new_i64();

    func(dst, tcg_env, src);

    save_frd(rt, dst);
    return nullify_end(ctx);
}

static bool do_fop_weww(DisasContext *ctx, unsigned rt,
                        unsigned ra, unsigned rb,
                        void (*func)(TCGv_i32, TCGv_env, TCGv_i32, TCGv_i32))
{
    TCGv_i32 a, b;

    fp_nullify_over(ctx);
    a = load_frw0_i32(ra);
    b = load_frw0_i32(rb);

    func(a, tcg_env, a, b);

    save_frw_i32(rt, a);
    return nullify_end(ctx);
}

static bool do_fop_dedd(DisasContext *ctx, unsigned rt,
                        unsigned ra, unsigned rb,
                        void (*func)(TCGv_i64, TCGv_env, TCGv_i64, TCGv_i64))
{
    TCGv_i64 a, b;

    fp_nullify_over(ctx);
    a = load_frd0(ra);
    b = load_frd0(rb);

    func(a, tcg_env, a, b);

    save_frd(rt, a);
    return nullify_end(ctx);
}

/* Emit an unconditional branch to a direct target, which may or may not
   have already had nullification handled.  */
static bool do_dbranch(DisasContext *ctx, int64_t disp,
                       unsigned link, bool is_n)
{
    ctx->iaq_j = iaqe_branchi(ctx, disp);

    if (ctx->null_cond.c == TCG_COND_NEVER && ctx->null_lab == NULL) {
        install_link(ctx, link, false);
        if (is_n) {
            if (use_nullify_skip(ctx)) {
                nullify_set(ctx, 0);
                store_psw_xb(ctx, 0);
                gen_goto_tb(ctx, &ctx->iaq_j, NULL);
                ctx->base.is_jmp = DISAS_NORETURN;
                return true;
            }
            ctx->null_cond.c = TCG_COND_ALWAYS;
        }
        ctx->iaq_n = &ctx->iaq_j;
        ctx->psw_b_next = true;
    } else {
        nullify_over(ctx);

        install_link(ctx, link, false);
        if (is_n && use_nullify_skip(ctx)) {
            nullify_set(ctx, 0);
            store_psw_xb(ctx, 0);
            gen_goto_tb(ctx, &ctx->iaq_j, NULL);
        } else {
            nullify_set(ctx, is_n);
            store_psw_xb(ctx, PSW_B);
            gen_goto_tb(ctx, &ctx->iaq_b, &ctx->iaq_j);
        }
        nullify_end(ctx);

        nullify_set(ctx, 0);
        store_psw_xb(ctx, 0);
        gen_goto_tb(ctx, &ctx->iaq_b, NULL);
        ctx->base.is_jmp = DISAS_NORETURN;
    }
    return true;
}

/* Emit a conditional branch to a direct target.  If the branch itself
   is nullified, we should have already used nullify_over.  */
static bool do_cbranch(DisasContext *ctx, int64_t disp, bool is_n,
                       DisasCond *cond)
{
    DisasIAQE next;
    TCGLabel *taken = NULL;
    TCGCond c = cond->c;
    bool n;

    assert(ctx->null_cond.c == TCG_COND_NEVER);

    /* Handle TRUE and NEVER as direct branches.  */
    if (c == TCG_COND_ALWAYS) {
        return do_dbranch(ctx, disp, 0, is_n && disp >= 0);
    }

    taken = gen_new_label();
    tcg_gen_brcond_i64(c, cond->a0, cond->a1, taken);

    /* Not taken: Condition not satisfied; nullify on backward branches. */
    n = is_n && disp < 0;
    if (n && use_nullify_skip(ctx)) {
        nullify_set(ctx, 0);
        store_psw_xb(ctx, 0);
        next = iaqe_incr(&ctx->iaq_b, 4);
        gen_goto_tb(ctx, &next, NULL);
    } else {
        if (!n && ctx->null_lab) {
            gen_set_label(ctx->null_lab);
            ctx->null_lab = NULL;
        }
        nullify_set(ctx, n);
        store_psw_xb(ctx, 0);
        gen_goto_tb(ctx, &ctx->iaq_b, NULL);
    }

    gen_set_label(taken);

    /* Taken: Condition satisfied; nullify on forward branches.  */
    n = is_n && disp >= 0;

    next = iaqe_branchi(ctx, disp);
    if (n && use_nullify_skip(ctx)) {
        nullify_set(ctx, 0);
        store_psw_xb(ctx, 0);
        gen_goto_tb(ctx, &next, NULL);
    } else {
        nullify_set(ctx, n);
        store_psw_xb(ctx, PSW_B);
        gen_goto_tb(ctx, &ctx->iaq_b, &next);
    }

    /* Not taken: the branch itself was nullified.  */
    if (ctx->null_lab) {
        gen_set_label(ctx->null_lab);
        ctx->null_lab = NULL;
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    } else {
        ctx->base.is_jmp = DISAS_NORETURN;
    }
    return true;
}

/*
 * Emit an unconditional branch to an indirect target, in ctx->iaq_j.
 * This handles nullification of the branch itself.
 */
static bool do_ibranch(DisasContext *ctx, unsigned link,
                       bool with_sr0, bool is_n)
{
    if (ctx->null_cond.c == TCG_COND_NEVER && ctx->null_lab == NULL) {
        install_link(ctx, link, with_sr0);
        if (is_n) {
            if (use_nullify_skip(ctx)) {
                install_iaq_entries(ctx, &ctx->iaq_j, NULL);
                nullify_set(ctx, 0);
                ctx->base.is_jmp = DISAS_IAQ_N_UPDATED;
                return true;
            }
            ctx->null_cond.c = TCG_COND_ALWAYS;
        }
        ctx->iaq_n = &ctx->iaq_j;
        ctx->psw_b_next = true;
        return true;
    }

    nullify_over(ctx);

    install_link(ctx, link, with_sr0);
    if (is_n && use_nullify_skip(ctx)) {
        install_iaq_entries(ctx, &ctx->iaq_j, NULL);
        nullify_set(ctx, 0);
        store_psw_xb(ctx, 0);
    } else {
        install_iaq_entries(ctx, &ctx->iaq_b, &ctx->iaq_j);
        nullify_set(ctx, is_n);
        store_psw_xb(ctx, PSW_B);
    }

    tcg_gen_lookup_and_goto_ptr();
    ctx->base.is_jmp = DISAS_NORETURN;
    return nullify_end(ctx);
}

/* Implement
 *    if (IAOQ_Front{30..31} < GR[b]{30..31})
 *      IAOQ_Next{30..31} ← GR[b]{30..31};
 *    else
 *      IAOQ_Next{30..31} ← IAOQ_Front{30..31};
 * which keeps the privilege level from being increased.
 */
static TCGv_i64 do_ibranch_priv(DisasContext *ctx, TCGv_i64 offset)
{
    TCGv_i64 dest = tcg_temp_new_i64();
    switch (ctx->privilege) {
    case 0:
        /* Privilege 0 is maximum and is allowed to decrease.  */
        tcg_gen_mov_i64(dest, offset);
        break;
    case 3:
        /* Privilege 3 is minimum and is never allowed to increase.  */
        tcg_gen_ori_i64(dest, offset, 3);
        break;
    default:
        tcg_gen_andi_i64(dest, offset, -4);
        tcg_gen_ori_i64(dest, dest, ctx->privilege);
        tcg_gen_umax_i64(dest, dest, offset);
        break;
    }
    return dest;
}

#ifdef CONFIG_USER_ONLY
/* On Linux, page zero is normally marked execute only + gateway.
   Therefore normal read or write is supposed to fail, but specific
   offsets have kernel code mapped to raise permissions to implement
   system calls.  Handling this via an explicit check here, rather
   in than the "be disp(sr2,r0)" instruction that probably sent us
   here, is the easiest way to handle the branch delay slot on the
   aforementioned BE.  */
static void do_page_zero(DisasContext *ctx)
{
    assert(ctx->iaq_f.disp == 0);

    /* If by some means we get here with PSW[N]=1, that implies that
       the B,GATE instruction would be skipped, and we'd fault on the
       next insn within the privileged page.  */
    switch (ctx->null_cond.c) {
    case TCG_COND_NEVER:
        break;
    case TCG_COND_ALWAYS:
        tcg_gen_movi_i64(cpu_psw_n, 0);
        goto do_sigill;
    default:
        /* Since this is always the first (and only) insn within the
           TB, we should know the state of PSW[N] from TB->FLAGS.  */
        g_assert_not_reached();
    }

    /* If PSW[B] is set, the B,GATE insn would trap. */
    if (ctx->psw_xb & PSW_B) {
        goto do_sigill;
    }

    switch (ctx->base.pc_first) {
    case 0x00: /* Null pointer call */
        gen_excp_1(EXCP_IMP);
        ctx->base.is_jmp = DISAS_NORETURN;
        break;

    case 0xb0: /* LWS */
        gen_excp_1(EXCP_SYSCALL_LWS);
        ctx->base.is_jmp = DISAS_NORETURN;
        break;

    case 0xe0: /* SET_THREAD_POINTER */
        {
            DisasIAQE next = { .base = tcg_temp_new_i64() };

            tcg_gen_st_i64(cpu_gr[26], tcg_env,
                           offsetof(CPUHPPAState, cr[27]));
            tcg_gen_ori_i64(next.base, cpu_gr[31], PRIV_USER);
            install_iaq_entries(ctx, &next, NULL);
            ctx->base.is_jmp = DISAS_IAQ_N_UPDATED;
        }
        break;

    case 0x100: /* SYSCALL */
        gen_excp_1(EXCP_SYSCALL);
        ctx->base.is_jmp = DISAS_NORETURN;
        break;

    default:
    do_sigill:
        gen_excp_1(EXCP_ILL);
        ctx->base.is_jmp = DISAS_NORETURN;
        break;
    }
}
#endif

static bool trans_nop(DisasContext *ctx, arg_nop *a)
{
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_break(DisasContext *ctx, arg_break *a)
{
    return gen_excp_iir(ctx, EXCP_BREAK);
}

static bool trans_sync(DisasContext *ctx, arg_sync *a)
{
    /* No point in nullifying the memory barrier.  */
    tcg_gen_mb(TCG_BAR_SC | TCG_MO_ALL);

    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_mfia(DisasContext *ctx, arg_mfia *a)
{
    TCGv_i64 dest = dest_gpr(ctx, a->t);

    copy_iaoq_entry(ctx, dest, &ctx->iaq_f);
    tcg_gen_andi_i64(dest, dest, -4);

    save_gpr(ctx, a->t, dest);
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_mfsp(DisasContext *ctx, arg_mfsp *a)
{
    unsigned rt = a->t;
    unsigned rs = a->sp;
    TCGv_i64 t0 = tcg_temp_new_i64();

    load_spr(ctx, t0, rs);
    tcg_gen_shri_i64(t0, t0, 32);

    save_gpr(ctx, rt, t0);

    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_mfctl(DisasContext *ctx, arg_mfctl *a)
{
    unsigned rt = a->t;
    unsigned ctl = a->r;
    TCGv_i64 tmp;

    switch (ctl) {
    case CR_SAR:
        if (a->e == 0) {
            /* MFSAR without ,W masks low 5 bits.  */
            tmp = dest_gpr(ctx, rt);
            tcg_gen_andi_i64(tmp, cpu_sar, 31);
            save_gpr(ctx, rt, tmp);
            goto done;
        }
        save_gpr(ctx, rt, cpu_sar);
        goto done;
    case CR_IT: /* Interval Timer */
        /* FIXME: Respect PSW_S bit.  */
        nullify_over(ctx);
        tmp = dest_gpr(ctx, rt);
        if (translator_io_start(&ctx->base)) {
            ctx->base.is_jmp = DISAS_IAQ_N_STALE;
        }
        gen_helper_read_interval_timer(tmp);
        save_gpr(ctx, rt, tmp);
        return nullify_end(ctx);
    case 26:
    case 27:
        break;
    default:
        /* All other control registers are privileged.  */
        CHECK_MOST_PRIVILEGED(EXCP_PRIV_REG);
        break;
    }

    tmp = tcg_temp_new_i64();
    tcg_gen_ld_i64(tmp, tcg_env, offsetof(CPUHPPAState, cr[ctl]));
    save_gpr(ctx, rt, tmp);

 done:
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_mtsp(DisasContext *ctx, arg_mtsp *a)
{
    unsigned rr = a->r;
    unsigned rs = a->sp;
    TCGv_i64 tmp;

    if (rs >= 5) {
        CHECK_MOST_PRIVILEGED(EXCP_PRIV_REG);
    }
    nullify_over(ctx);

    tmp = tcg_temp_new_i64();
    tcg_gen_shli_i64(tmp, load_gpr(ctx, rr), 32);

    if (rs >= 4) {
        tcg_gen_st_i64(tmp, tcg_env, offsetof(CPUHPPAState, sr[rs]));
        ctx->tb_flags &= ~TB_FLAG_SR_SAME;
    } else {
        tcg_gen_mov_i64(cpu_sr[rs], tmp);
    }

    return nullify_end(ctx);
}

static bool trans_mtctl(DisasContext *ctx, arg_mtctl *a)
{
    unsigned ctl = a->t;
    TCGv_i64 reg;
    TCGv_i64 tmp;

    if (ctl == CR_SAR) {
        reg = load_gpr(ctx, a->r);
        tmp = tcg_temp_new_i64();
        tcg_gen_andi_i64(tmp, reg, ctx->is_pa20 ? 63 : 31);
        save_or_nullify(ctx, cpu_sar, tmp);

        ctx->null_cond = cond_make_f(ctx);
        return true;
    }

    /* All other control registers are privileged or read-only.  */
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_REG);

#ifndef CONFIG_USER_ONLY
    nullify_over(ctx);

    if (ctx->is_pa20) {
        reg = load_gpr(ctx, a->r);
    } else {
        reg = tcg_temp_new_i64();
        tcg_gen_ext32u_i64(reg, load_gpr(ctx, a->r));
    }

    switch (ctl) {
    case CR_IT:
        if (translator_io_start(&ctx->base)) {
            ctx->base.is_jmp = DISAS_IAQ_N_STALE;
        }
        gen_helper_write_interval_timer(tcg_env, reg);
        break;
    case CR_EIRR:
        /* Helper modifies interrupt lines and is therefore IO. */
        translator_io_start(&ctx->base);
        gen_helper_write_eirr(tcg_env, reg);
        /* Exit to re-evaluate interrupts in the main loop. */
        ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
        break;

    case CR_IIASQ:
    case CR_IIAOQ:
        /* FIXME: Respect PSW_Q bit */
        /* The write advances the queue and stores to the back element.  */
        tmp = tcg_temp_new_i64();
        tcg_gen_ld_i64(tmp, tcg_env,
                       offsetof(CPUHPPAState, cr_back[ctl - CR_IIASQ]));
        tcg_gen_st_i64(tmp, tcg_env, offsetof(CPUHPPAState, cr[ctl]));
        tcg_gen_st_i64(reg, tcg_env,
                       offsetof(CPUHPPAState, cr_back[ctl - CR_IIASQ]));
        break;

    case CR_PID1:
    case CR_PID2:
    case CR_PID3:
    case CR_PID4:
        tcg_gen_st_i64(reg, tcg_env, offsetof(CPUHPPAState, cr[ctl]));
#ifndef CONFIG_USER_ONLY
        gen_helper_change_prot_id(tcg_env);
#endif
        break;

    case CR_SCRCCR:
    case CR_EIEM:
        /* Exit to re-evaluate translation flags and interrupts. */
        ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
        /* FALLTHRU */
    default:
        tcg_gen_st_i64(reg, tcg_env, offsetof(CPUHPPAState, cr[ctl]));
        break;
    }
    return nullify_end(ctx);
#endif
}

static bool trans_mtsarcm(DisasContext *ctx, arg_mtsarcm *a)
{
    TCGv_i64 tmp = tcg_temp_new_i64();

    tcg_gen_not_i64(tmp, load_gpr(ctx, a->r));
    tcg_gen_andi_i64(tmp, tmp, ctx->is_pa20 ? 63 : 31);
    save_or_nullify(ctx, cpu_sar, tmp);

    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_ldsid(DisasContext *ctx, arg_ldsid *a)
{
    TCGv_i64 dest = dest_gpr(ctx, a->t);

#ifdef CONFIG_USER_ONLY
    /* We don't implement space registers in user mode. */
    tcg_gen_movi_i64(dest, 0);
#else
    tcg_gen_mov_i64(dest, space_select(ctx, a->sp, load_gpr(ctx, a->b)));
    tcg_gen_shri_i64(dest, dest, 32);
#endif
    save_gpr(ctx, a->t, dest);

    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_rsm(DisasContext *ctx, arg_rsm *a)
{
#ifdef CONFIG_USER_ONLY
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#else
    TCGv_i64 tmp;

    /* HP-UX 11i and HP ODE use rsm for read-access to PSW */
    if (a->i) {
        CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    }

    nullify_over(ctx);

    tmp = tcg_temp_new_i64();
    tcg_gen_ld32u_i64(tmp, tcg_env, offsetof(CPUHPPAState, psw));
    tcg_gen_andi_i64(tmp, tmp, ~a->i);
    gen_helper_swap_system_mask(tmp, tcg_env, tmp);
    save_gpr(ctx, a->t, tmp);

    /* Exit the TB to recognize new interrupts, e.g. PSW_M.  */
    ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
    return nullify_end(ctx);
#endif
}

static bool trans_ssm(DisasContext *ctx, arg_ssm *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    TCGv_i64 tmp;

    nullify_over(ctx);

    tmp = tcg_temp_new_i64();
    tcg_gen_ld32u_i64(tmp, tcg_env, offsetof(CPUHPPAState, psw));
    tcg_gen_ori_i64(tmp, tmp, a->i);
    gen_helper_swap_system_mask(tmp, tcg_env, tmp);
    save_gpr(ctx, a->t, tmp);

    /* Exit the TB to recognize new interrupts, e.g. PSW_I.  */
    ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
    return nullify_end(ctx);
#endif
}

static bool trans_mtsm(DisasContext *ctx, arg_mtsm *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    TCGv_i64 tmp, reg;
    nullify_over(ctx);

    reg = load_gpr(ctx, a->r);
    tmp = tcg_temp_new_i64();
    gen_helper_swap_system_mask(tmp, tcg_env, reg);

    /* Exit the TB to recognize new interrupts.  */
    ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
    return nullify_end(ctx);
#endif
}

static bool do_rfi(DisasContext *ctx, bool rfi_r)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    nullify_over(ctx);

    if (rfi_r) {
        gen_helper_rfi_r(tcg_env);
    } else {
        gen_helper_rfi(tcg_env);
    }
    /* Exit the TB to recognize new interrupts.  */
    tcg_gen_exit_tb(NULL, 0);
    ctx->base.is_jmp = DISAS_NORETURN;

    return nullify_end(ctx);
#endif
}

static bool trans_rfi(DisasContext *ctx, arg_rfi *a)
{
    return do_rfi(ctx, false);
}

static bool trans_rfi_r(DisasContext *ctx, arg_rfi_r *a)
{
    return do_rfi(ctx, true);
}

static bool trans_halt(DisasContext *ctx, arg_halt *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    set_psw_xb(ctx, 0);
    nullify_over(ctx);
    gen_helper_halt(tcg_env);
    ctx->base.is_jmp = DISAS_NORETURN;
    return nullify_end(ctx);
#endif
}

static bool trans_reset(DisasContext *ctx, arg_reset *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    set_psw_xb(ctx, 0);
    nullify_over(ctx);
    gen_helper_reset(tcg_env);
    ctx->base.is_jmp = DISAS_NORETURN;
    return nullify_end(ctx);
#endif
}

static bool do_getshadowregs(DisasContext *ctx)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    nullify_over(ctx);
    tcg_gen_ld_i64(cpu_gr[1], tcg_env, offsetof(CPUHPPAState, shadow[0]));
    tcg_gen_ld_i64(cpu_gr[8], tcg_env, offsetof(CPUHPPAState, shadow[1]));
    tcg_gen_ld_i64(cpu_gr[9], tcg_env, offsetof(CPUHPPAState, shadow[2]));
    tcg_gen_ld_i64(cpu_gr[16], tcg_env, offsetof(CPUHPPAState, shadow[3]));
    tcg_gen_ld_i64(cpu_gr[17], tcg_env, offsetof(CPUHPPAState, shadow[4]));
    tcg_gen_ld_i64(cpu_gr[24], tcg_env, offsetof(CPUHPPAState, shadow[5]));
    tcg_gen_ld_i64(cpu_gr[25], tcg_env, offsetof(CPUHPPAState, shadow[6]));
    return nullify_end(ctx);
}

static bool do_putshadowregs(DisasContext *ctx)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    nullify_over(ctx);
    tcg_gen_st_i64(cpu_gr[1], tcg_env, offsetof(CPUHPPAState, shadow[0]));
    tcg_gen_st_i64(cpu_gr[8], tcg_env, offsetof(CPUHPPAState, shadow[1]));
    tcg_gen_st_i64(cpu_gr[9], tcg_env, offsetof(CPUHPPAState, shadow[2]));
    tcg_gen_st_i64(cpu_gr[16], tcg_env, offsetof(CPUHPPAState, shadow[3]));
    tcg_gen_st_i64(cpu_gr[17], tcg_env, offsetof(CPUHPPAState, shadow[4]));
    tcg_gen_st_i64(cpu_gr[24], tcg_env, offsetof(CPUHPPAState, shadow[5]));
    tcg_gen_st_i64(cpu_gr[25], tcg_env, offsetof(CPUHPPAState, shadow[6]));
    return nullify_end(ctx);
}

static bool trans_getshadowregs(DisasContext *ctx, arg_getshadowregs *a)
{
    return do_getshadowregs(ctx);
}

static bool trans_nop_addrx(DisasContext *ctx, arg_ldst *a)
{
    if (a->m) {
        TCGv_i64 dest = dest_gpr(ctx, a->b);
        TCGv_i64 src1 = load_gpr(ctx, a->b);
        TCGv_i64 src2 = load_gpr(ctx, a->x);

        /* The only thing we need to do is the base register modification.  */
        tcg_gen_add_i64(dest, src1, src2);
        save_gpr(ctx, a->b, dest);
    }
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_fic(DisasContext *ctx, arg_ldst *a)
{
    /* End TB for flush instruction cache, so we pick up new insns. */
    ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    return trans_nop_addrx(ctx, a);
}

static bool trans_probe(DisasContext *ctx, arg_probe *a)
{
    TCGv_i64 dest, ofs;
    TCGv_i32 level, want;
    TCGv_i64 addr;

    nullify_over(ctx);

    dest = dest_gpr(ctx, a->t);
    form_gva(ctx, &addr, &ofs, a->b, 0, 0, 0, a->sp, 0, false);

    if (a->imm) {
        level = tcg_constant_i32(a->ri & 3);
    } else {
        level = tcg_temp_new_i32();
        tcg_gen_extrl_i64_i32(level, load_gpr(ctx, a->ri));
        tcg_gen_andi_i32(level, level, 3);
    }
    want = tcg_constant_i32(a->write ? PAGE_WRITE : PAGE_READ);

    gen_helper_probe(dest, tcg_env, addr, level, want);

    save_gpr(ctx, a->t, dest);
    return nullify_end(ctx);
}

static bool trans_ixtlbx(DisasContext *ctx, arg_ixtlbx *a)
{
    if (ctx->is_pa20) {
        return false;
    }
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    TCGv_i64 addr;
    TCGv_i64 ofs, reg;

    nullify_over(ctx);

    form_gva(ctx, &addr, &ofs, a->b, 0, 0, 0, a->sp, 0, false);
    reg = load_gpr(ctx, a->r);
    if (a->addr) {
        gen_helper_itlba_pa11(tcg_env, addr, reg);
    } else {
        gen_helper_itlbp_pa11(tcg_env, addr, reg);
    }

    /* Exit TB for TLB change if mmu is enabled.  */
    if (ctx->tb_flags & PSW_C && !a->addr) {
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    }
    return nullify_end(ctx);
#endif
}

static bool do_pxtlb(DisasContext *ctx, arg_ldst *a, bool local)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    TCGv_i64 addr;
    TCGv_i64 ofs;

    nullify_over(ctx);

    form_gva(ctx, &addr, &ofs, a->b, a->x, 0, 0, a->sp, a->m, false);

    /*
     * Page align now, rather than later, so that we can add in the
     * page_size field from pa2.0 from the low 4 bits of GR[b].
     */
    tcg_gen_andi_i64(addr, addr, TARGET_PAGE_MASK);
    if (ctx->is_pa20) {
        tcg_gen_deposit_i64(addr, addr, load_gpr(ctx, a->b), 0, 4);
    }

    if (local) {
        gen_helper_ptlb_l(tcg_env, addr);
    } else {
        gen_helper_ptlb(tcg_env, addr);
    }

    if (a->m) {
        save_gpr(ctx, a->b, ofs);
    }

    /* Exit TB for TLB change if mmu is enabled.  */
    if (ctx->tb_flags & PSW_C) {
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    }
    return nullify_end(ctx);
#endif
}

static bool trans_pxtlb(DisasContext *ctx, arg_ldst *a)
{
    return do_pxtlb(ctx, a, false);
}

static bool trans_pxtlb_l(DisasContext *ctx, arg_ldst *a)
{
    return ctx->is_pa20 && do_pxtlb(ctx, a, true);
}

static bool trans_pxtlbe(DisasContext *ctx, arg_ldst *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    nullify_over(ctx);

    trans_nop_addrx(ctx, a);
    gen_helper_ptlbe(tcg_env);

    /* Exit TB for TLB change if mmu is enabled.  */
    if (ctx->tb_flags & PSW_C) {
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    }
    return nullify_end(ctx);
#endif
}

/*
 * Implement the pcxl and pcxl2 Fast TLB Insert instructions.
 * See
 *     https://parisc.wiki.kernel.org/images-parisc/a/a9/Pcxl2_ers.pdf
 *     page 13-9 (195/206)
 */
static bool trans_ixtlbxf(DisasContext *ctx, arg_ixtlbxf *a)
{
    if (ctx->is_pa20) {
        return false;
    }
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    TCGv_i64 addr, atl, stl;
    TCGv_i64 reg;

    nullify_over(ctx);

    /*
     * FIXME:
     *  if (not (pcxl or pcxl2))
     *    return gen_illegal(ctx);
     */

    atl = tcg_temp_new_i64();
    stl = tcg_temp_new_i64();
    addr = tcg_temp_new_i64();

    tcg_gen_ld32u_i64(stl, tcg_env,
                      a->data ? offsetof(CPUHPPAState, cr[CR_ISR])
                      : offsetof(CPUHPPAState, cr[CR_IIASQ]));
    tcg_gen_ld32u_i64(atl, tcg_env,
                      a->data ? offsetof(CPUHPPAState, cr[CR_IOR])
                      : offsetof(CPUHPPAState, cr[CR_IIAOQ]));
    tcg_gen_shli_i64(stl, stl, 32);
    tcg_gen_or_i64(addr, atl, stl);

    reg = load_gpr(ctx, a->r);
    if (a->addr) {
        gen_helper_itlba_pa11(tcg_env, addr, reg);
    } else {
        gen_helper_itlbp_pa11(tcg_env, addr, reg);
    }

    /* Exit TB for TLB change if mmu is enabled.  */
    if (ctx->tb_flags & PSW_C && !a->addr) {
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    }
    return nullify_end(ctx);
#endif
}

static bool trans_ixtlbt(DisasContext *ctx, arg_ixtlbt *a)
{
    if (!ctx->is_pa20) {
        return false;
    }
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    nullify_over(ctx);
    {
        TCGv_i64 src1 = load_gpr(ctx, a->r1);
        TCGv_i64 src2 = load_gpr(ctx, a->r2);

        if (a->data) {
            gen_helper_idtlbt_pa20(tcg_env, src1, src2);
        } else {
            gen_helper_iitlbt_pa20(tcg_env, src1, src2);
        }
    }
    /* Exit TB for TLB change if mmu is enabled.  */
    if (ctx->tb_flags & PSW_C) {
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
    }
    return nullify_end(ctx);
#endif
}

static bool trans_lpa(DisasContext *ctx, arg_ldst *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    TCGv_i64 vaddr;
    TCGv_i64 ofs, paddr;

    nullify_over(ctx);

    form_gva(ctx, &vaddr, &ofs, a->b, a->x, 0, 0, a->sp, a->m, false);

    paddr = tcg_temp_new_i64();
    gen_helper_lpa(paddr, tcg_env, vaddr);

    /* Note that physical address result overrides base modification.  */
    if (a->m) {
        save_gpr(ctx, a->b, ofs);
    }
    save_gpr(ctx, a->t, paddr);

    return nullify_end(ctx);
#endif
}

static bool trans_lci(DisasContext *ctx, arg_lci *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);

    /* The Coherence Index is an implementation-defined function of the
       physical address.  Two addresses with the same CI have a coherent
       view of the cache.  Our implementation is to return 0 for all,
       since the entire address space is coherent.  */
    save_gpr(ctx, a->t, ctx->zero);

    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_add(DisasContext *ctx, arg_rrr_cf_d_sh *a)
{
    return do_add_reg(ctx, a, false, false, false, false);
}

static bool trans_add_l(DisasContext *ctx, arg_rrr_cf_d_sh *a)
{
    return do_add_reg(ctx, a, true, false, false, false);
}

static bool trans_add_tsv(DisasContext *ctx, arg_rrr_cf_d_sh *a)
{
    return do_add_reg(ctx, a, false, true, false, false);
}

static bool trans_add_c(DisasContext *ctx, arg_rrr_cf_d_sh *a)
{
    return do_add_reg(ctx, a, false, false, false, true);
}

static bool trans_add_c_tsv(DisasContext *ctx, arg_rrr_cf_d_sh *a)
{
    return do_add_reg(ctx, a, false, true, false, true);
}

static bool trans_sub(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_sub_reg(ctx, a, false, false, false);
}

static bool trans_sub_tsv(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_sub_reg(ctx, a, true, false, false);
}

static bool trans_sub_tc(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_sub_reg(ctx, a, false, false, true);
}

static bool trans_sub_tsv_tc(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_sub_reg(ctx, a, true, false, true);
}

static bool trans_sub_b(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_sub_reg(ctx, a, false, true, false);
}

static bool trans_sub_b_tsv(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_sub_reg(ctx, a, true, true, false);
}

static bool trans_andcm(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_log_reg(ctx, a, tcg_gen_andc_i64);
}

static bool trans_and(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_log_reg(ctx, a, tcg_gen_and_i64);
}

static bool trans_or(DisasContext *ctx, arg_rrr_cf_d *a)
{
    if (a->cf == 0) {
        unsigned r2 = a->r2;
        unsigned r1 = a->r1;
        unsigned rt = a->t;

        if (rt == 0) { /* NOP */
            ctx->null_cond = cond_make_f(ctx);
            return true;
        }
        if (r2 == 0) { /* COPY */
            if (r1 == 0) {
                TCGv_i64 dest = dest_gpr(ctx, rt);
                tcg_gen_movi_i64(dest, 0);
                save_gpr(ctx, rt, dest);
            } else {
                save_gpr(ctx, rt, cpu_gr[r1]);
            }
            ctx->null_cond = cond_make_f(ctx);
            return true;
        }
#ifndef CONFIG_USER_ONLY
        /* These are QEMU extensions and are nops in the real architecture:
         *
         * or %r10,%r10,%r10 -- idle loop; wait for interrupt
         * or %r31,%r31,%r31 -- death loop; offline cpu
         *                      currently implemented as idle.
         */
        if ((rt == 10 || rt == 31) && r1 == rt && r2 == rt) { /* PAUSE */
            /* No need to check for supervisor, as userland can only pause
               until the next timer interrupt.  */

            set_psw_xb(ctx, 0);

            nullify_over(ctx);

            /* Advance the instruction queue.  */
            install_iaq_entries(ctx, &ctx->iaq_b, NULL);
            nullify_set(ctx, 0);

            /* Tell the qemu main loop to halt until this cpu has work.  */
            tcg_gen_st_i32(tcg_constant_i32(1), tcg_env,
                           offsetof(CPUState, halted) - offsetof(HPPACPU, env));
            gen_excp_1(EXCP_HALTED);
            ctx->base.is_jmp = DISAS_NORETURN;

            return nullify_end(ctx);
        }
#endif
    }
    return do_log_reg(ctx, a, tcg_gen_or_i64);
}

static bool trans_xor(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_log_reg(ctx, a, tcg_gen_xor_i64);
}

static bool trans_cmpclr(DisasContext *ctx, arg_rrr_cf_d *a)
{
    TCGv_i64 tcg_r1, tcg_r2;

    if (a->cf) {
        nullify_over(ctx);
    }
    tcg_r1 = load_gpr(ctx, a->r1);
    tcg_r2 = load_gpr(ctx, a->r2);
    do_cmpclr(ctx, a->t, tcg_r1, tcg_r2, a->cf, a->d);
    return nullify_end(ctx);
}

static bool trans_uxor(DisasContext *ctx, arg_rrr_cf_d *a)
{
    TCGv_i64 tcg_r1, tcg_r2, dest;

    if (a->cf) {
        nullify_over(ctx);
    }

    tcg_r1 = load_gpr(ctx, a->r1);
    tcg_r2 = load_gpr(ctx, a->r2);
    dest = dest_gpr(ctx, a->t);

    tcg_gen_xor_i64(dest, tcg_r1, tcg_r2);
    save_gpr(ctx, a->t, dest);

    ctx->null_cond = do_unit_zero_cond(ctx, a->cf, a->d, dest);
    return nullify_end(ctx);
}

static bool do_uaddcm(DisasContext *ctx, arg_rrr_cf_d *a, bool is_tc)
{
    TCGv_i64 tcg_r1, tcg_r2, tmp;

    if (a->cf == 0) {
        tcg_r2 = load_gpr(ctx, a->r2);
        tmp = dest_gpr(ctx, a->t);

        if (a->r1 == 0) {
            /* UADDCM r0,src,dst is the common idiom for dst = ~src. */
            tcg_gen_not_i64(tmp, tcg_r2);
        } else {
            /*
             * Recall that r1 - r2 == r1 + ~r2 + 1.
             * Thus r1 + ~r2 == r1 - r2 - 1,
             * which does not require an extra temporary.
             */
            tcg_r1 = load_gpr(ctx, a->r1);
            tcg_gen_sub_i64(tmp, tcg_r1, tcg_r2);
            tcg_gen_subi_i64(tmp, tmp, 1);
        }
        save_gpr(ctx, a->t, tmp);
        ctx->null_cond = cond_make_f(ctx);
        return true;
    }

    nullify_over(ctx);
    tcg_r1 = load_gpr(ctx, a->r1);
    tcg_r2 = load_gpr(ctx, a->r2);
    tmp = tcg_temp_new_i64();
    tcg_gen_not_i64(tmp, tcg_r2);
    do_unit_addsub(ctx, a->t, tcg_r1, tmp, a->cf, a->d, is_tc, true);
    return nullify_end(ctx);
}

static bool trans_uaddcm(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_uaddcm(ctx, a, false);
}

static bool trans_uaddcm_tc(DisasContext *ctx, arg_rrr_cf_d *a)
{
    return do_uaddcm(ctx, a, true);
}

static bool do_dcor(DisasContext *ctx, arg_rr_cf_d *a, bool is_i)
{
    TCGv_i64 tmp;

    nullify_over(ctx);

    tmp = tcg_temp_new_i64();
    tcg_gen_extract2_i64(tmp, cpu_psw_cb, cpu_psw_cb_msb, 4);
    if (!is_i) {
        tcg_gen_not_i64(tmp, tmp);
    }
    tcg_gen_andi_i64(tmp, tmp, (uint64_t)0x1111111111111111ull);
    tcg_gen_muli_i64(tmp, tmp, 6);
    do_unit_addsub(ctx, a->t, load_gpr(ctx, a->r), tmp,
                   a->cf, a->d, false, is_i);
    return nullify_end(ctx);
}

static bool trans_dcor(DisasContext *ctx, arg_rr_cf_d *a)
{
    return do_dcor(ctx, a, false);
}

static bool trans_dcor_i(DisasContext *ctx, arg_rr_cf_d *a)
{
    return do_dcor(ctx, a, true);
}

static bool trans_ds(DisasContext *ctx, arg_rrr_cf *a)
{
    TCGv_i64 dest, add1, add2, addc, in1, in2;

    nullify_over(ctx);

    in1 = load_gpr(ctx, a->r1);
    in2 = load_gpr(ctx, a->r2);

    add1 = tcg_temp_new_i64();
    add2 = tcg_temp_new_i64();
    addc = tcg_temp_new_i64();
    dest = tcg_temp_new_i64();

    /* Form R1 << 1 | PSW[CB]{8}.  */
    tcg_gen_add_i64(add1, in1, in1);
    tcg_gen_add_i64(add1, add1, get_psw_carry(ctx, false));

    /*
     * Add or subtract R2, depending on PSW[V].  Proper computation of
     * carry requires that we subtract via + ~R2 + 1, as described in
     * the manual.  By extracting and masking V, we can produce the
     * proper inputs to the addition without movcond.
     */
    tcg_gen_sextract_i64(addc, cpu_psw_v, 31, 1);
    tcg_gen_xor_i64(add2, in2, addc);
    tcg_gen_andi_i64(addc, addc, 1);

    tcg_gen_addcio_i64(dest, cpu_psw_cb_msb, add1, add2, addc);

    /* Write back the result register.  */
    save_gpr(ctx, a->t, dest);

    /* Write back PSW[CB].  */
    tcg_gen_xor_i64(cpu_psw_cb, add1, add2);
    tcg_gen_xor_i64(cpu_psw_cb, cpu_psw_cb, dest);

    /*
     * Write back PSW[V] for the division step.
     * Shift cb{8} from where it lives in bit 32 to bit 31,
     * so that it overlaps r2{32} in bit 31.
     */
    tcg_gen_shri_i64(cpu_psw_v, cpu_psw_cb, 1);
    tcg_gen_xor_i64(cpu_psw_v, cpu_psw_v, in2);

    /* Install the new nullification.  */
    if (a->cf) {
        TCGv_i64 sv = NULL, uv = NULL;
        if (cond_need_sv(a->cf >> 1)) {
            sv = do_add_sv(ctx, dest, add1, add2, in1, 1, false);
        } else if (cond_need_cb(a->cf >> 1)) {
            uv = do_add_uv(ctx, cpu_psw_cb, NULL, in1, 1, false);
        }
        ctx->null_cond = do_cond(ctx, a->cf, false, dest, uv, sv);
    }

    return nullify_end(ctx);
}

static bool trans_addi(DisasContext *ctx, arg_rri_cf *a)
{
    return do_add_imm(ctx, a, false, false);
}

static bool trans_addi_tsv(DisasContext *ctx, arg_rri_cf *a)
{
    return do_add_imm(ctx, a, true, false);
}

static bool trans_addi_tc(DisasContext *ctx, arg_rri_cf *a)
{
    return do_add_imm(ctx, a, false, true);
}

static bool trans_addi_tc_tsv(DisasContext *ctx, arg_rri_cf *a)
{
    return do_add_imm(ctx, a, true, true);
}

static bool trans_subi(DisasContext *ctx, arg_rri_cf *a)
{
    return do_sub_imm(ctx, a, false);
}

static bool trans_subi_tsv(DisasContext *ctx, arg_rri_cf *a)
{
    return do_sub_imm(ctx, a, true);
}

static bool trans_cmpiclr(DisasContext *ctx, arg_rri_cf_d *a)
{
    TCGv_i64 tcg_im, tcg_r2;

    if (a->cf) {
        nullify_over(ctx);
    }

    tcg_im = tcg_constant_i64(a->i);
    tcg_r2 = load_gpr(ctx, a->r);
    do_cmpclr(ctx, a->t, tcg_im, tcg_r2, a->cf, a->d);

    return nullify_end(ctx);
}

static bool do_multimedia(DisasContext *ctx, arg_rrr *a,
                          void (*fn)(TCGv_i64, TCGv_i64, TCGv_i64))
{
    TCGv_i64 r1, r2, dest;

    if (!ctx->is_pa20) {
        return false;
    }

    nullify_over(ctx);

    r1 = load_gpr(ctx, a->r1);
    r2 = load_gpr(ctx, a->r2);
    dest = dest_gpr(ctx, a->t);

    fn(dest, r1, r2);
    save_gpr(ctx, a->t, dest);

    return nullify_end(ctx);
}

static bool do_multimedia_sh(DisasContext *ctx, arg_rri *a,
                             void (*fn)(TCGv_i64, TCGv_i64, int64_t))
{
    TCGv_i64 r, dest;

    if (!ctx->is_pa20) {
        return false;
    }

    nullify_over(ctx);

    r = load_gpr(ctx, a->r);
    dest = dest_gpr(ctx, a->t);

    fn(dest, r, a->i);
    save_gpr(ctx, a->t, dest);

    return nullify_end(ctx);
}

static bool do_multimedia_shadd(DisasContext *ctx, arg_rrr_sh *a,
                                void (*fn)(TCGv_i64, TCGv_i64,
                                           TCGv_i64, TCGv_i32))
{
    TCGv_i64 r1, r2, dest;

    if (!ctx->is_pa20) {
        return false;
    }

    nullify_over(ctx);

    r1 = load_gpr(ctx, a->r1);
    r2 = load_gpr(ctx, a->r2);
    dest = dest_gpr(ctx, a->t);

    fn(dest, r1, r2, tcg_constant_i32(a->sh));
    save_gpr(ctx, a->t, dest);

    return nullify_end(ctx);
}

static bool trans_hadd(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, tcg_gen_vec_add16_i64);
}

static bool trans_hadd_ss(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_helper_hadd_ss);
}

static bool trans_hadd_us(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_helper_hadd_us);
}

static bool trans_havg(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_helper_havg);
}

static bool trans_hshl(DisasContext *ctx, arg_rri *a)
{
    return do_multimedia_sh(ctx, a, tcg_gen_vec_shl16i_i64);
}

static bool trans_hshr_s(DisasContext *ctx, arg_rri *a)
{
    return do_multimedia_sh(ctx, a, tcg_gen_vec_sar16i_i64);
}

static bool trans_hshr_u(DisasContext *ctx, arg_rri *a)
{
    return do_multimedia_sh(ctx, a, tcg_gen_vec_shr16i_i64);
}

static bool trans_hshladd(DisasContext *ctx, arg_rrr_sh *a)
{
    return do_multimedia_shadd(ctx, a, gen_helper_hshladd);
}

static bool trans_hshradd(DisasContext *ctx, arg_rrr_sh *a)
{
    return do_multimedia_shadd(ctx, a, gen_helper_hshradd);
}

static bool trans_hsub(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, tcg_gen_vec_sub16_i64);
}

static bool trans_hsub_ss(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_helper_hsub_ss);
}

static bool trans_hsub_us(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_helper_hsub_us);
}

static void gen_mixh_l(TCGv_i64 dst, TCGv_i64 r1, TCGv_i64 r2)
{
    uint64_t mask = 0xffff0000ffff0000ull;
    TCGv_i64 tmp = tcg_temp_new_i64();

    tcg_gen_andi_i64(tmp, r2, mask);
    tcg_gen_andi_i64(dst, r1, mask);
    tcg_gen_shri_i64(tmp, tmp, 16);
    tcg_gen_or_i64(dst, dst, tmp);
}

static bool trans_mixh_l(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_mixh_l);
}

static void gen_mixh_r(TCGv_i64 dst, TCGv_i64 r1, TCGv_i64 r2)
{
    uint64_t mask = 0x0000ffff0000ffffull;
    TCGv_i64 tmp = tcg_temp_new_i64();

    tcg_gen_andi_i64(tmp, r1, mask);
    tcg_gen_andi_i64(dst, r2, mask);
    tcg_gen_shli_i64(tmp, tmp, 16);
    tcg_gen_or_i64(dst, dst, tmp);
}

static bool trans_mixh_r(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_mixh_r);
}

static void gen_mixw_l(TCGv_i64 dst, TCGv_i64 r1, TCGv_i64 r2)
{
    TCGv_i64 tmp = tcg_temp_new_i64();

    tcg_gen_shri_i64(tmp, r2, 32);
    tcg_gen_deposit_i64(dst, r1, tmp, 0, 32);
}

static bool trans_mixw_l(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_mixw_l);
}

static void gen_mixw_r(TCGv_i64 dst, TCGv_i64 r1, TCGv_i64 r2)
{
    tcg_gen_deposit_i64(dst, r2, r1, 32, 32);
}

static bool trans_mixw_r(DisasContext *ctx, arg_rrr *a)
{
    return do_multimedia(ctx, a, gen_mixw_r);
}

static bool trans_permh(DisasContext *ctx, arg_permh *a)
{
    TCGv_i64 r, t0, t1, t2, t3;

    if (!ctx->is_pa20) {
        return false;
    }

    nullify_over(ctx);

    r = load_gpr(ctx, a->r1);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    t3 = tcg_temp_new_i64();

    tcg_gen_extract_i64(t0, r, (3 - a->c0) * 16, 16);
    tcg_gen_extract_i64(t1, r, (3 - a->c1) * 16, 16);
    tcg_gen_extract_i64(t2, r, (3 - a->c2) * 16, 16);
    tcg_gen_extract_i64(t3, r, (3 - a->c3) * 16, 16);

    tcg_gen_deposit_i64(t0, t1, t0, 16, 48);
    tcg_gen_deposit_i64(t2, t3, t2, 16, 48);
    tcg_gen_deposit_i64(t0, t2, t0, 32, 32);

    save_gpr(ctx, a->t, t0);
    return nullify_end(ctx);
}

static bool trans_ld(DisasContext *ctx, arg_ldst *a)
{
    if (ctx->is_pa20) {
       /*
        * With pa20, LDB, LDH, LDW, LDD to %g0 are prefetches.
        * Any base modification still occurs.
        */
        if (a->t == 0) {
            return trans_nop_addrx(ctx, a);
        }
    } else if (a->size > MO_32) {
        return gen_illegal(ctx);
    }
    return do_load(ctx, a->t, a->b, a->x, a->scale ? a->size : 0,
                   a->disp, a->sp, a->m, a->size);
}

static bool trans_st(DisasContext *ctx, arg_ldst *a)
{
    assert(a->x == 0 && a->scale == 0);
    if (!ctx->is_pa20 && a->size > MO_32) {
        return gen_illegal(ctx);
    }
    return do_store(ctx, a->t, a->b, a->disp, a->sp, a->m, a->size);
}

static bool trans_ldc(DisasContext *ctx, arg_ldst *a)
{
    MemOp mop = mo_endian(ctx) | MO_ALIGN | a->size;
    TCGv_i64 dest, ofs;
    TCGv_i64 addr;

    if (!ctx->is_pa20 && a->size > MO_32) {
        return gen_illegal(ctx);
    }

    nullify_over(ctx);

    if (a->m) {
        /* Base register modification.  Make sure if RT == RB,
           we see the result of the load.  */
        dest = tcg_temp_new_i64();
    } else {
        dest = dest_gpr(ctx, a->t);
    }

    form_gva(ctx, &addr, &ofs, a->b, a->x, a->scale ? 3 : 0,
             a->disp, a->sp, a->m, MMU_DISABLED(ctx));

    /*
     * For hppa1.1, LDCW is undefined unless aligned mod 16.
     * However actual hardware succeeds with aligned mod 4.
     * Detect this case and log a GUEST_ERROR.
     *
     * TODO: HPPA64 relaxes the over-alignment requirement
     * with the ,co completer.
     */
    gen_helper_ldc_check(addr);

    tcg_gen_atomic_xchg_i64(dest, addr, ctx->zero, ctx->mmu_idx, mop);

    if (a->m) {
        save_gpr(ctx, a->b, ofs);
    }
    save_gpr(ctx, a->t, dest);

    return nullify_end(ctx);
}

static bool trans_stby(DisasContext *ctx, arg_stby *a)
{
    TCGv_i64 ofs, val;
    TCGv_i64 addr;

    nullify_over(ctx);

    form_gva(ctx, &addr, &ofs, a->b, 0, 0, a->disp, a->sp, a->m,
             MMU_DISABLED(ctx));
    val = load_gpr(ctx, a->r);
    if (a->a) {
        if (tb_cflags(ctx->base.tb) & CF_PARALLEL) {
            gen_helper_stby_e_parallel(tcg_env, addr, val);
        } else {
            gen_helper_stby_e(tcg_env, addr, val);
        }
    } else {
        if (tb_cflags(ctx->base.tb) & CF_PARALLEL) {
            gen_helper_stby_b_parallel(tcg_env, addr, val);
        } else {
            gen_helper_stby_b(tcg_env, addr, val);
        }
    }
    if (a->m) {
        tcg_gen_andi_i64(ofs, ofs, ~3);
        save_gpr(ctx, a->b, ofs);
    }

    return nullify_end(ctx);
}

static bool trans_stdby(DisasContext *ctx, arg_stby *a)
{
    TCGv_i64 ofs, val;
    TCGv_i64 addr;

    if (!ctx->is_pa20) {
        return false;
    }
    nullify_over(ctx);

    form_gva(ctx, &addr, &ofs, a->b, 0, 0, a->disp, a->sp, a->m,
             MMU_DISABLED(ctx));
    val = load_gpr(ctx, a->r);
    if (a->a) {
        if (tb_cflags(ctx->base.tb) & CF_PARALLEL) {
            gen_helper_stdby_e_parallel(tcg_env, addr, val);
        } else {
            gen_helper_stdby_e(tcg_env, addr, val);
        }
    } else {
        if (tb_cflags(ctx->base.tb) & CF_PARALLEL) {
            gen_helper_stdby_b_parallel(tcg_env, addr, val);
        } else {
            gen_helper_stdby_b(tcg_env, addr, val);
        }
    }
    if (a->m) {
        tcg_gen_andi_i64(ofs, ofs, ~7);
        save_gpr(ctx, a->b, ofs);
    }

    return nullify_end(ctx);
}

static bool trans_lda(DisasContext *ctx, arg_ldst *a)
{
    int hold_mmu_idx = ctx->mmu_idx;

    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    ctx->mmu_idx = ctx->tb_flags & PSW_W ? MMU_ABS_W_IDX : MMU_ABS_IDX;
    trans_ld(ctx, a);
    ctx->mmu_idx = hold_mmu_idx;
    return true;
}

static bool trans_sta(DisasContext *ctx, arg_ldst *a)
{
    int hold_mmu_idx = ctx->mmu_idx;

    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    ctx->mmu_idx = ctx->tb_flags & PSW_W ? MMU_ABS_W_IDX : MMU_ABS_IDX;
    trans_st(ctx, a);
    ctx->mmu_idx = hold_mmu_idx;
    return true;
}

static bool trans_ldil(DisasContext *ctx, arg_ldil *a)
{
    TCGv_i64 tcg_rt = dest_gpr(ctx, a->t);

    tcg_gen_movi_i64(tcg_rt, a->i);
    save_gpr(ctx, a->t, tcg_rt);
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_addil(DisasContext *ctx, arg_addil *a)
{
    TCGv_i64 tcg_rt = load_gpr(ctx, a->r);
    TCGv_i64 tcg_r1 = dest_gpr(ctx, 1);

    tcg_gen_addi_i64(tcg_r1, tcg_rt, a->i);
    save_gpr(ctx, 1, tcg_r1);
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool trans_ldo(DisasContext *ctx, arg_ldo *a)
{
    TCGv_i64 tcg_rt = dest_gpr(ctx, a->t);

    /* Special case rb == 0, for the LDI pseudo-op.
       The COPY pseudo-op is handled for free within tcg_gen_addi_i64.  */
    if (a->b == 0) {
        tcg_gen_movi_i64(tcg_rt, a->i);
    } else {
        tcg_gen_addi_i64(tcg_rt, cpu_gr[a->b], a->i);
    }
    save_gpr(ctx, a->t, tcg_rt);
    ctx->null_cond = cond_make_f(ctx);
    return true;
}

static bool do_cmpb(DisasContext *ctx, unsigned r, TCGv_i64 in1,
                    unsigned c, unsigned f, bool d, unsigned n, int disp)
{
    TCGv_i64 dest, in2, sv;
    DisasCond cond;

    in2 = load_gpr(ctx, r);
    dest = tcg_temp_new_i64();

    tcg_gen_sub_i64(dest, in1, in2);

    sv = NULL;
    if (cond_need_sv(c)) {
        sv = do_sub_sv(ctx, dest, in1, in2);
    }

    cond = do_sub_cond(ctx, c * 2 + f, d, dest, in1, in2, sv);
    return do_cbranch(ctx, disp, n, &cond);
}

static bool trans_cmpb(DisasContext *ctx, arg_cmpb *a)
{
    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    nullify_over(ctx);
    return do_cmpb(ctx, a->r2, load_gpr(ctx, a->r1),
                   a->c, a->f, a->d, a->n, a->disp);
}

static bool trans_cmpbi(DisasContext *ctx, arg_cmpbi *a)
{
    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    nullify_over(ctx);
    return do_cmpb(ctx, a->r, tcg_constant_i64(a->i),
                   a->c, a->f, a->d, a->n, a->disp);
}

static bool do_addb(DisasContext *ctx, unsigned r, TCGv_i64 in1,
                    unsigned c, unsigned f, unsigned n, int disp)
{
    TCGv_i64 dest, in2, sv, cb_cond;
    DisasCond cond;
    bool d = false;

    /*
     * For hppa64, the ADDB conditions change with PSW.W,
     * dropping ZNV, SV, OD in favor of double-word EQ, LT, LE.
     */
    if (ctx->tb_flags & PSW_W) {
        d = c >= 5;
        if (d) {
            c &= 3;
        }
    }

    in2 = load_gpr(ctx, r);
    dest = tcg_temp_new_i64();
    sv = NULL;
    cb_cond = NULL;

    if (cond_need_cb(c)) {
        TCGv_i64 cb = tcg_temp_new_i64();
        TCGv_i64 cb_msb = tcg_temp_new_i64();

        tcg_gen_add2_i64(dest, cb_msb, in1, ctx->zero, in2, ctx->zero);
        tcg_gen_xor_i64(cb, in1, in2);
        tcg_gen_xor_i64(cb, cb, dest);
        cb_cond = get_carry(ctx, d, cb, cb_msb);
    } else {
        tcg_gen_add_i64(dest, in1, in2);
    }
    if (cond_need_sv(c)) {
        sv = do_add_sv(ctx, dest, in1, in2, in1, 0, d);
    }

    cond = do_cond(ctx, c * 2 + f, d, dest, cb_cond, sv);
    save_gpr(ctx, r, dest);
    return do_cbranch(ctx, disp, n, &cond);
}

static bool trans_addb(DisasContext *ctx, arg_addb *a)
{
    nullify_over(ctx);
    return do_addb(ctx, a->r2, load_gpr(ctx, a->r1), a->c, a->f, a->n, a->disp);
}

static bool trans_addbi(DisasContext *ctx, arg_addbi *a)
{
    nullify_over(ctx);
    return do_addb(ctx, a->r, tcg_constant_i64(a->i), a->c, a->f, a->n, a->disp);
}

static bool trans_bb_sar(DisasContext *ctx, arg_bb_sar *a)
{
    TCGv_i64 tmp, tcg_r;
    DisasCond cond;

    nullify_over(ctx);

    tmp = tcg_temp_new_i64();
    tcg_r = load_gpr(ctx, a->r);
    if (a->d) {
        tcg_gen_shl_i64(tmp, tcg_r, cpu_sar);
    } else {
        /* Force shift into [32,63] */
        tcg_gen_ori_i64(tmp, cpu_sar, 32);
        tcg_gen_shl_i64(tmp, tcg_r, tmp);
    }

    cond = cond_make_ti(a->c ? TCG_COND_GE : TCG_COND_LT, tmp, 0);
    return do_cbranch(ctx, a->disp, a->n, &cond);
}

static bool trans_bb_imm(DisasContext *ctx, arg_bb_imm *a)
{
    DisasCond cond;
    int p = a->p | (a->d ? 0 : 32);

    nullify_over(ctx);
    cond = cond_make_vi(a->c ? TCG_COND_TSTEQ : TCG_COND_TSTNE,
                        load_gpr(ctx, a->r), 1ull << (63 - p));
    return do_cbranch(ctx, a->disp, a->n, &cond);
}

static bool trans_movb(DisasContext *ctx, arg_movb *a)
{
    TCGv_i64 dest;
    DisasCond cond;

    nullify_over(ctx);

    dest = dest_gpr(ctx, a->r2);
    if (a->r1 == 0) {
        tcg_gen_movi_i64(dest, 0);
    } else {
        tcg_gen_mov_i64(dest, cpu_gr[a->r1]);
    }

    /* All MOVB conditions are 32-bit. */
    cond = do_sed_cond(ctx, a->c, false, dest);
    return do_cbranch(ctx, a->disp, a->n, &cond);
}

static bool trans_movbi(DisasContext *ctx, arg_movbi *a)
{
    TCGv_i64 dest;
    DisasCond cond;

    nullify_over(ctx);

    dest = dest_gpr(ctx, a->r);
    tcg_gen_movi_i64(dest, a->i);

    /* All MOVBI conditions are 32-bit. */
    cond = do_sed_cond(ctx, a->c, false, dest);
    return do_cbranch(ctx, a->disp, a->n, &cond);
}

static bool trans_shrp_sar(DisasContext *ctx, arg_shrp_sar *a)
{
    TCGv_i64 dest, src2;

    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }

    dest = dest_gpr(ctx, a->t);
    src2 = load_gpr(ctx, a->r2);
    if (a->r1 == 0) {
        if (a->d) {
            tcg_gen_shr_i64(dest, src2, cpu_sar);
        } else {
            TCGv_i64 tmp = tcg_temp_new_i64();

            tcg_gen_ext32u_i64(dest, src2);
            tcg_gen_andi_i64(tmp, cpu_sar, 31);
            tcg_gen_shr_i64(dest, dest, tmp);
        }
    } else if (a->r1 == a->r2) {
        if (a->d) {
            tcg_gen_rotr_i64(dest, src2, cpu_sar);
        } else {
            TCGv_i32 t32 = tcg_temp_new_i32();
            TCGv_i32 s32 = tcg_temp_new_i32();

            tcg_gen_extrl_i64_i32(t32, src2);
            tcg_gen_extrl_i64_i32(s32, cpu_sar);
            tcg_gen_andi_i32(s32, s32, 31);
            tcg_gen_rotr_i32(t32, t32, s32);
            tcg_gen_extu_i32_i64(dest, t32);
        }
    } else {
        TCGv_i64 src1 = load_gpr(ctx, a->r1);

        if (a->d) {
            TCGv_i64 t = tcg_temp_new_i64();
            TCGv_i64 n = tcg_temp_new_i64();

            tcg_gen_xori_i64(n, cpu_sar, 63);
            tcg_gen_shl_i64(t, src1, n);
            tcg_gen_shli_i64(t, t, 1);
            tcg_gen_shr_i64(dest, src2, cpu_sar);
            tcg_gen_or_i64(dest, dest, t);
        } else {
            TCGv_i64 t = tcg_temp_new_i64();
            TCGv_i64 s = tcg_temp_new_i64();

            tcg_gen_concat32_i64(t, src2, src1);
            tcg_gen_andi_i64(s, cpu_sar, 31);
            tcg_gen_shr_i64(dest, t, s);
        }
    }
    save_gpr(ctx, a->t, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, a->c, a->d, dest);
    return nullify_end(ctx);
}

/*
 * PA 1.1 forms of the variable shift, extract and deposit: the CPU
 * ignores bits 22-26.  See the comment in insns.decode.
 */
static bool trans_shrp_sar_pa11(DisasContext *ctx, arg_shrp_sar_pa11 *a)
{
    arg_shrp_sar b = { .r1 = a->r1, .r2 = a->r2, .c = a->c, .t = a->t };

    return !ctx->is_pa20 && trans_shrp_sar(ctx, &b);
}

static bool trans_shrp_imm(DisasContext *ctx, arg_shrp_imm *a)
{
    unsigned width, sa;
    TCGv_i64 dest, t2;

    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }

    width = a->d ? 64 : 32;
    sa = width - 1 - a->cpos;

    dest = dest_gpr(ctx, a->t);
    t2 = load_gpr(ctx, a->r2);
    if (a->r1 == 0) {
        tcg_gen_extract_i64(dest, t2, sa, width - sa);
    } else if (width == TARGET_LONG_BITS) {
        tcg_gen_extract2_i64(dest, t2, cpu_gr[a->r1], sa);
    } else {
        assert(!a->d);
        if (a->r1 == a->r2) {
            TCGv_i32 t32 = tcg_temp_new_i32();
            tcg_gen_extrl_i64_i32(t32, t2);
            tcg_gen_rotri_i32(t32, t32, sa);
            tcg_gen_extu_i32_i64(dest, t32);
        } else {
            tcg_gen_concat32_i64(dest, t2, cpu_gr[a->r1]);
            tcg_gen_extract_i64(dest, dest, sa, 32);
        }
    }
    save_gpr(ctx, a->t, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, a->c, a->d, dest);
    return nullify_end(ctx);
}

static bool trans_extr_sar(DisasContext *ctx, arg_extr_sar *a)
{
    unsigned widthm1 = a->d ? 63 : 31;
    TCGv_i64 dest, src, tmp;

    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }

    dest = dest_gpr(ctx, a->t);
    src = load_gpr(ctx, a->r);
    tmp = tcg_temp_new_i64();

    /* Recall that SAR is using big-endian bit numbering.  */
    tcg_gen_andi_i64(tmp, cpu_sar, widthm1);
    tcg_gen_xori_i64(tmp, tmp, widthm1);

    if (a->se) {
        if (!a->d) {
            tcg_gen_ext32s_i64(dest, src);
            src = dest;
        }
        tcg_gen_sar_i64(dest, src, tmp);
        tcg_gen_sextract_i64(dest, dest, 0, a->len);
    } else {
        if (!a->d) {
            tcg_gen_ext32u_i64(dest, src);
            src = dest;
        }
        tcg_gen_shr_i64(dest, src, tmp);
        tcg_gen_extract_i64(dest, dest, 0, a->len);
    }
    save_gpr(ctx, a->t, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, a->c, a->d, dest);
    return nullify_end(ctx);
}

static bool trans_extr_sar_pa11(DisasContext *ctx, arg_extr_sar_pa11 *a)
{
    arg_extr_sar b = {
        .r = a->r, .t = a->t, .c = a->c, .se = a->se, .len = a->len
    };

    return !ctx->is_pa20 && trans_extr_sar(ctx, &b);
}

static bool trans_extr_imm(DisasContext *ctx, arg_extr_imm *a)
{
    unsigned len, cpos, width;
    TCGv_i64 dest, src;

    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }

    len = a->len;
    width = a->d ? 64 : 32;
    cpos = width - 1 - a->pos;
    if (cpos + len > width) {
        len = width - cpos;
    }

    dest = dest_gpr(ctx, a->t);
    src = load_gpr(ctx, a->r);
    if (a->se) {
        tcg_gen_sextract_i64(dest, src, cpos, len);
    } else {
        tcg_gen_extract_i64(dest, src, cpos, len);
    }
    save_gpr(ctx, a->t, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, a->c, a->d, dest);
    return nullify_end(ctx);
}

static bool trans_depi_imm(DisasContext *ctx, arg_depi_imm *a)
{
    unsigned len, width;
    uint64_t mask0, mask1;
    TCGv_i64 dest;

    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }

    len = a->len;
    width = a->d ? 64 : 32;
    if (a->cpos + len > width) {
        len = width - a->cpos;
    }

    dest = dest_gpr(ctx, a->t);
    mask0 = deposit64(0, a->cpos, len, a->i);
    mask1 = deposit64(-1, a->cpos, len, a->i);

    if (a->nz) {
        TCGv_i64 src = load_gpr(ctx, a->t);
        tcg_gen_andi_i64(dest, src, mask1);
        tcg_gen_ori_i64(dest, dest, mask0);
    } else {
        tcg_gen_movi_i64(dest, mask0);
    }
    save_gpr(ctx, a->t, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, a->c, a->d, dest);
    return nullify_end(ctx);
}

static bool trans_dep_imm(DisasContext *ctx, arg_dep_imm *a)
{
    unsigned rs = a->nz ? a->t : 0;
    unsigned len, width;
    TCGv_i64 dest, val;

    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }

    len = a->len;
    width = a->d ? 64 : 32;
    if (a->cpos + len > width) {
        len = width - a->cpos;
    }

    dest = dest_gpr(ctx, a->t);
    val = load_gpr(ctx, a->r);
    if (rs == 0) {
        tcg_gen_deposit_z_i64(dest, val, a->cpos, len);
    } else {
        tcg_gen_deposit_i64(dest, cpu_gr[rs], val, a->cpos, len);
    }
    save_gpr(ctx, a->t, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, a->c, a->d, dest);
    return nullify_end(ctx);
}

static bool do_dep_sar(DisasContext *ctx, unsigned rt, unsigned c,
                       bool d, bool nz, unsigned len, TCGv_i64 val)
{
    unsigned rs = nz ? rt : 0;
    unsigned widthm1 = d ? 63 : 31;
    TCGv_i64 mask, tmp, shift, dest;
    uint64_t msb = 1ULL << (len - 1);

    dest = dest_gpr(ctx, rt);
    shift = tcg_temp_new_i64();
    tmp = tcg_temp_new_i64();

    /* Convert big-endian bit numbering in SAR to left-shift.  */
    tcg_gen_andi_i64(shift, cpu_sar, widthm1);
    tcg_gen_xori_i64(shift, shift, widthm1);

    mask = tcg_temp_new_i64();
    tcg_gen_movi_i64(mask, msb + (msb - 1));
    tcg_gen_and_i64(tmp, val, mask);
    if (rs) {
        tcg_gen_shl_i64(mask, mask, shift);
        tcg_gen_shl_i64(tmp, tmp, shift);
        tcg_gen_andc_i64(dest, cpu_gr[rs], mask);
        tcg_gen_or_i64(dest, dest, tmp);
    } else {
        tcg_gen_shl_i64(dest, tmp, shift);
    }
    save_gpr(ctx, rt, dest);

    /* Install the new nullification.  */
    ctx->null_cond = do_sed_cond(ctx, c, d, dest);
    return nullify_end(ctx);
}

static bool trans_dep_sar(DisasContext *ctx, arg_dep_sar *a)
{
    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }
    return do_dep_sar(ctx, a->t, a->c, a->d, a->nz, a->len,
                      load_gpr(ctx, a->r));
}

static bool trans_depi_sar(DisasContext *ctx, arg_depi_sar *a)
{
    if (!ctx->is_pa20 && a->d) {
        return false;
    }
    if (a->c) {
        nullify_over(ctx);
    }
    return do_dep_sar(ctx, a->t, a->c, a->d, a->nz, a->len,
                      tcg_constant_i64(a->i));
}

static bool trans_dep_sar_pa11(DisasContext *ctx, arg_dep_sar_pa11 *a)
{
    arg_dep_sar b = {
        .t = a->t, .r = a->r, .c = a->c, .nz = a->nz, .len = a->len
    };

    return !ctx->is_pa20 && trans_dep_sar(ctx, &b);
}

static bool trans_depi_sar_pa11(DisasContext *ctx, arg_depi_sar_pa11 *a)
{
    arg_depi_sar b = {
        .t = a->t, .i = a->i, .c = a->c, .nz = a->nz, .len = a->len
    };

    return !ctx->is_pa20 && trans_depi_sar(ctx, &b);
}

static bool trans_be(DisasContext *ctx, arg_be *a)
{
#ifndef CONFIG_USER_ONLY
    ctx->iaq_j.space = tcg_temp_new_i64();
    load_spr(ctx, ctx->iaq_j.space, a->sp);
#endif

    ctx->iaq_j.base = tcg_temp_new_i64();
    ctx->iaq_j.disp = 0;

    tcg_gen_addi_i64(ctx->iaq_j.base, load_gpr(ctx, a->b), a->disp);
    ctx->iaq_j.base = do_ibranch_priv(ctx, ctx->iaq_j.base);

    return do_ibranch(ctx, a->l, true, a->n);
}

static bool trans_bl(DisasContext *ctx, arg_bl *a)
{
    return do_dbranch(ctx, a->disp, a->l, a->n);
}

static bool trans_b_gate(DisasContext *ctx, arg_b_gate *a)
{
    int64_t disp = a->disp;
    bool indirect = false;

    /* Trap if PSW[B] is set. */
    if (ctx->psw_xb & PSW_B) {
        return gen_illegal(ctx);
    }

    nullify_over(ctx);

#ifndef CONFIG_USER_ONLY
    if (ctx->privilege == 0) {
        /* Privilege cannot decrease. */
    } else if (!(ctx->tb_flags & PSW_C)) {
        /* With paging disabled, priv becomes 0. */
        disp -= ctx->privilege;
    } else {
        /* Adjust the dest offset for the privilege change from the PTE. */
        TCGv_i64 off = tcg_temp_new_i64();

        copy_iaoq_entry(ctx, off, &ctx->iaq_f);
        gen_helper_b_gate_priv(off, tcg_env, off);

        ctx->iaq_j.base = off;
        ctx->iaq_j.disp = disp + 8;
        indirect = true;
    }
#endif

    if (a->l) {
        TCGv_i64 tmp = dest_gpr(ctx, a->l);
        if (ctx->privilege < 3) {
            tcg_gen_andi_i64(tmp, tmp, -4);
        }
        tcg_gen_ori_i64(tmp, tmp, ctx->privilege);
        save_gpr(ctx, a->l, tmp);
    }

    if (indirect) {
        return do_ibranch(ctx, 0, false, a->n);
    }
    return do_dbranch(ctx, disp, 0, a->n);
}

static bool trans_blr(DisasContext *ctx, arg_blr *a)
{
    if (a->x) {
        DisasIAQE next = iaqe_incr(&ctx->iaq_f, 8);
        TCGv_i64 t0 = tcg_temp_new_i64();
        TCGv_i64 t1 = tcg_temp_new_i64();

        /* The computation here never changes privilege level.  */
        copy_iaoq_entry(ctx, t0, &next);
        tcg_gen_shli_i64(t1, load_gpr(ctx, a->x), 3);
        tcg_gen_add_i64(t0, t0, t1);

        ctx->iaq_j = iaqe_next_absv(ctx, t0);
        return do_ibranch(ctx, a->l, false, a->n);
    } else {
        /* BLR R0,RX is a good way to load PC+8 into RX.  */
        return do_dbranch(ctx, 0, a->l, a->n);
    }
}

static bool trans_bv(DisasContext *ctx, arg_bv *a)
{
    TCGv_i64 dest;

    if (a->x == 0) {
        dest = load_gpr(ctx, a->b);
    } else {
        dest = tcg_temp_new_i64();
        tcg_gen_shli_i64(dest, load_gpr(ctx, a->x), 3);
        tcg_gen_add_i64(dest, dest, load_gpr(ctx, a->b));
    }
    dest = do_ibranch_priv(ctx, dest);
    ctx->iaq_j = iaqe_next_absv(ctx, dest);

    return do_ibranch(ctx, 0, false, a->n);
}

static bool trans_bve(DisasContext *ctx, arg_bve *a)
{
    TCGv_i64 b = load_gpr(ctx, a->b);

#ifndef CONFIG_USER_ONLY
    ctx->iaq_j.space = space_select(ctx, 0, b);
#endif
    ctx->iaq_j.base = do_ibranch_priv(ctx, b);
    ctx->iaq_j.disp = 0;

    return do_ibranch(ctx, a->l, false, a->n);
}

static bool trans_nopbts(DisasContext *ctx, arg_nopbts *a)
{
    /* All branch target stack instructions implement as nop. */
    return ctx->is_pa20;
}

/*
 * Float class 0
 */

static void gen_fcpy_f(TCGv_i32 dst, TCGv_env unused, TCGv_i32 src)
{
    tcg_gen_mov_i32(dst, src);
}

static bool trans_fid_f(DisasContext *ctx, arg_fid_f *a)
{
    uint64_t ret;

    if (ctx->is_pa20) {
        ret = 0x13080000000000ULL; /* PA8700 (PCX-W2) */
    } else {
        ret = 0x0f080000000000ULL; /* PA7300LC (PCX-L2) */
    }

    fp_nullify_over(ctx);
    save_frd(0, tcg_constant_i64(ret));
    return nullify_end(ctx);
}

static bool trans_fcpy_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_fcpy_f);
}

static void gen_fcpy_d(TCGv_i64 dst, TCGv_env unused, TCGv_i64 src)
{
    tcg_gen_mov_i64(dst, src);
}

static bool trans_fcpy_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_fcpy_d);
}

static void gen_fabs_f(TCGv_i32 dst, TCGv_env unused, TCGv_i32 src)
{
    tcg_gen_andi_i32(dst, src, INT32_MAX);
}

static bool trans_fabs_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_fabs_f);
}

static void gen_fabs_d(TCGv_i64 dst, TCGv_env unused, TCGv_i64 src)
{
    tcg_gen_andi_i64(dst, src, INT64_MAX);
}

static bool trans_fabs_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_fabs_d);
}

static bool trans_fsqrt_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fsqrt_s);
}

static bool trans_fsqrt_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fsqrt_d);
}

static bool trans_frnd_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_frnd_s);
}

static bool trans_frnd_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_frnd_d);
}

static void gen_fneg_f(TCGv_i32 dst, TCGv_env unused, TCGv_i32 src)
{
    tcg_gen_xori_i32(dst, src, INT32_MIN);
}

static bool trans_fneg_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_fneg_f);
}

static void gen_fneg_d(TCGv_i64 dst, TCGv_env unused, TCGv_i64 src)
{
    tcg_gen_xori_i64(dst, src, INT64_MIN);
}

static bool trans_fneg_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_fneg_d);
}

static void gen_fnegabs_f(TCGv_i32 dst, TCGv_env unused, TCGv_i32 src)
{
    tcg_gen_ori_i32(dst, src, INT32_MIN);
}

static bool trans_fnegabs_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_fnegabs_f);
}

static void gen_fnegabs_d(TCGv_i64 dst, TCGv_env unused, TCGv_i64 src)
{
    tcg_gen_ori_i64(dst, src, INT64_MIN);
}

static bool trans_fnegabs_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_fnegabs_d);
}

/*
 * Float class 1
 */

static bool trans_fcnv_d_f(DisasContext *ctx, arg_fclass01 *a)
{
    fp_nullify_over(ctx);
    gen_helper_fcnv_d_s(tcg_env, load_frd0(a->r), tcg_constant_i32(a->t),
                       tcg_constant_i32(ctx->insn));
    return nullify_end(ctx);
}

static bool trans_fcnv_f_d(DisasContext *ctx, arg_fclass01 *a)
{
    fp_nullify_over(ctx);
    gen_helper_fcnv_s_d(tcg_env, load_frw0_i32(a->r), tcg_constant_i32(a->t),
                       tcg_constant_i32(ctx->insn));
    return nullify_end(ctx);
}

static bool trans_fcnv_w_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fcnv_w_s);
}

static bool trans_fcnv_q_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wed(ctx, a->t, a->r, gen_helper_fcnv_dw_s);
}

static bool trans_fcnv_w_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_dew(ctx, a->t, a->r, gen_helper_fcnv_w_d);
}

static bool trans_fcnv_q_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fcnv_dw_d);
}

static bool trans_fcnv_f_w(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fcnv_s_w);
}

static bool trans_fcnv_d_w(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wed(ctx, a->t, a->r, gen_helper_fcnv_d_w);
}

static bool trans_fcnv_f_q(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_dew(ctx, a->t, a->r, gen_helper_fcnv_s_dw);
}

static bool trans_fcnv_d_q(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fcnv_d_dw);
}

static bool trans_fcnv_t_f_w(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fcnv_t_s_w);
}

static bool trans_fcnv_t_d_w(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wed(ctx, a->t, a->r, gen_helper_fcnv_t_d_w);
}

static bool trans_fcnv_t_f_q(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_dew(ctx, a->t, a->r, gen_helper_fcnv_t_s_dw);
}

static bool trans_fcnv_t_d_q(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fcnv_t_d_dw);
}

static bool trans_fcnv_uw_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fcnv_uw_s);
}

static bool trans_fcnv_uq_f(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wed(ctx, a->t, a->r, gen_helper_fcnv_udw_s);
}

static bool trans_fcnv_uw_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_dew(ctx, a->t, a->r, gen_helper_fcnv_uw_d);
}

static bool trans_fcnv_uq_d(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fcnv_udw_d);
}

static bool trans_fcnv_f_uw(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fcnv_s_uw);
}

static bool trans_fcnv_d_uw(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wed(ctx, a->t, a->r, gen_helper_fcnv_d_uw);
}

static bool trans_fcnv_f_uq(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_dew(ctx, a->t, a->r, gen_helper_fcnv_s_udw);
}

static bool trans_fcnv_d_uq(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fcnv_d_udw);
}

static bool trans_fcnv_t_f_uw(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wew(ctx, a->t, a->r, gen_helper_fcnv_t_s_uw);
}

static bool trans_fcnv_t_d_uw(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_wed(ctx, a->t, a->r, gen_helper_fcnv_t_d_uw);
}

static bool trans_fcnv_t_f_uq(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_dew(ctx, a->t, a->r, gen_helper_fcnv_t_s_udw);
}

static bool trans_fcnv_t_d_uq(DisasContext *ctx, arg_fclass01 *a)
{
    return do_fop_ded(ctx, a->t, a->r, gen_helper_fcnv_t_d_udw);
}

/*
 * Float class 2
 */

static bool trans_fcmp_f(DisasContext *ctx, arg_fclass2 *a)
{
    TCGv_i32 ta, tb, tc, ty;

    fp_nullify_over(ctx);

    ta = load_frw0_i32(a->r1);
    tb = load_frw0_i32(a->r2);
    ty = tcg_constant_i32(a->y);
    tc = tcg_constant_i32(a->c);

    gen_helper_fcmp_s(tcg_env, ta, tb, ty, tc);

    return nullify_end(ctx);
}

static bool trans_fcmp_d(DisasContext *ctx, arg_fclass2 *a)
{
    TCGv_i64 ta, tb;
    TCGv_i32 tc, ty;

    fp_nullify_over(ctx);

    ta = load_frd0(a->r1);
    tb = load_frd0(a->r2);
    ty = tcg_constant_i32(a->y);
    tc = tcg_constant_i32(a->c);

    gen_helper_fcmp_d(tcg_env, ta, tb, ty, tc);

    return nullify_end(ctx);
}

static bool trans_ftest(DisasContext *ctx, arg_ftest *a)
{
    TCGCond tc = TCG_COND_TSTNE;
    uint32_t mask;
    TCGv_i64 t;

    nullify_over(ctx);

    if (a->y == 1) {
        switch (a->c) {
        case 0: /* simple */
            mask = R_FPSR_C_MASK;
            break;
        case 2: /* rej */
            tc = TCG_COND_TSTEQ;
            /* fallthru */
        case 1: /* acc */
            mask = R_FPSR_C_MASK | R_FPSR_CQ_MASK;
            break;
        case 6: /* rej8 */
            tc = TCG_COND_TSTEQ;
            /* fallthru */
        case 5: /* acc8 */
            mask = R_FPSR_C_MASK | R_FPSR_CQ0_6_MASK;
            break;
        case 9: /* acc6 */
            mask = R_FPSR_C_MASK | R_FPSR_CQ0_4_MASK;
            break;
        case 13: /* acc4 */
            mask = R_FPSR_C_MASK | R_FPSR_CQ0_2_MASK;
            break;
        case 17: /* acc2 */
            mask = R_FPSR_C_MASK | R_FPSR_CQ0_MASK;
            break;
        default:
            gen_illegal(ctx);
            return true;
        }
    } else {
        unsigned cbit = (a->y ^ 1) - 1;
        mask = R_FPSR_CA0_MASK >> cbit;
    }

    gen_fp_assist_check(ctx);
    t = tcg_temp_new_i64();
    tcg_gen_ld32u_i64(t, tcg_env, offsetof(CPUHPPAState, fr0_shadow));
    ctx->null_cond = cond_make_ti(tc, t, mask);
    return nullify_end(ctx);
}

/*
 * Float class 2
 */

static bool trans_fadd_f(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_weww(ctx, a->t, a->r1, a->r2, gen_helper_fadd_s);
}

static bool trans_fadd_d(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_dedd(ctx, a->t, a->r1, a->r2, gen_helper_fadd_d);
}

static bool trans_fsub_f(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_weww(ctx, a->t, a->r1, a->r2, gen_helper_fsub_s);
}

static bool trans_fsub_d(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_dedd(ctx, a->t, a->r1, a->r2, gen_helper_fsub_d);
}

static bool trans_fmpy_f(DisasContext *ctx, arg_fclass3 *a)
{
#ifndef CONFIG_USER_ONLY
    if (!ctx->is_pa20) {
        fp_nullify_over(ctx);
        gen_helper_fmpy_pa1(tcg_env, load_frw0_i64(a->r1), load_frw0_i64(a->r2),
                            tcg_constant_i32(a->t), tcg_constant_i32(ctx->insn));
        return nullify_end(ctx);
    }
#endif
    return do_fop_weww(ctx, a->t, a->r1, a->r2, gen_helper_fmpy_s);
}

static bool trans_fmpy_d(DisasContext *ctx, arg_fclass3 *a)
{
#ifndef CONFIG_USER_ONLY
    if (!ctx->is_pa20) {
        fp_nullify_over(ctx);
        gen_helper_fmpy_pa1(tcg_env, load_frd0(a->r1), load_frd0(a->r2),
                            tcg_constant_i32(a->t), tcg_constant_i32(ctx->insn));
        return nullify_end(ctx);
    }
#endif
    return do_fop_dedd(ctx, a->t, a->r1, a->r2, gen_helper_fmpy_d);
}

static bool trans_fdiv_f(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_weww(ctx, a->t, a->r1, a->r2, gen_helper_fdiv_s);
}

static bool trans_fdiv_d(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_dedd(ctx, a->t, a->r1, a->r2, gen_helper_fdiv_d);
}

static bool trans_frem_f(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_weww(ctx, a->t, a->r1, a->r2, gen_helper_frem_s);
}

static bool trans_frem_d(DisasContext *ctx, arg_fclass3 *a)
{
    return do_fop_dedd(ctx, a->t, a->r1, a->r2, gen_helper_frem_d);
}

static bool trans_xmpyu(DisasContext *ctx, arg_xmpyu *a)
{
    TCGv_i64 x, y;

    fp_nullify_over(ctx);

    x = load_frw0_i64(a->r1);
    y = load_frw0_i64(a->r2);
    tcg_gen_mul_i64(x, x, y);
    save_frd(a->t, x);

    return nullify_end(ctx);
}

/* Convert the fmpyadd single-precision register encodings to standard.  */
static inline int fmpyadd_s_reg(unsigned r)
{
    return (r & 16) * 2 + 16 + (r & 15);
}

static bool do_fmpyadd_s(DisasContext *ctx, arg_mpyadd *a, bool is_sub)
{
    int tm = fmpyadd_s_reg(a->tm);
    int ra = fmpyadd_s_reg(a->ra);
    int ta = fmpyadd_s_reg(a->ta);
    int rm2 = fmpyadd_s_reg(a->rm2);
    int rm1 = fmpyadd_s_reg(a->rm1);
    TCGv_i32 x, y, u, v;

#ifndef CONFIG_USER_ONLY
    /* A zero addend field in FMPYADD encodes FMPYCFXT on PA7300LC. */
    if (!ctx->is_pa20 && (is_sub || a->ra != 0)) {
        fp_nullify_over(ctx);
        gen_helper_fmpyadd_pa1(tcg_env,
                              load_frw0_i64(rm1), load_frw0_i64(rm2),
                              load_frw0_i64(ta), load_frw0_i64(ra),
                              tcg_constant_i32((ta << 6) | tm),
                              tcg_constant_i32(ctx->insn));
        return nullify_end(ctx);
    }
#endif
    nullify_over(ctx);

    /*
     * The multiply and the add or subtract run in parallel: both read their
     * operands before either one writes its result. The target of the
     * multiply can be the operand RA of the add, which then sees the old
     * value (a software pipelined loop does that).
     */
    x = load_frw0_i32(rm1);
    y = load_frw0_i32(rm2);
    u = load_frw0_i32(ta);
    v = load_frw0_i32(ra);

    gen_helper_fmpy_s(x, tcg_env, x, y);
    if (is_sub) {
        gen_helper_fsub_s(u, tcg_env, u, v);
    } else {
        gen_helper_fadd_s(u, tcg_env, u, v);
    }

    save_frw_i32(tm, x);
    save_frw_i32(ta, u);

    return nullify_end(ctx);
}

static bool trans_fmpyadd_f(DisasContext *ctx, arg_mpyadd *a)
{
    return do_fmpyadd_s(ctx, a, false);
}

static bool trans_fmpysub_f(DisasContext *ctx, arg_mpyadd *a)
{
    return do_fmpyadd_s(ctx, a, true);
}

static bool do_fmpyadd_d(DisasContext *ctx, arg_mpyadd *a, bool is_sub)
{
    TCGv_i64 x, y, u, v;

#ifndef CONFIG_USER_ONLY
    if (!ctx->is_pa20 && (is_sub || a->ra != 0)) {
        fp_nullify_over(ctx);
        gen_helper_fmpyadd_pa1(tcg_env,
                              load_frd0(a->rm1), load_frd0(a->rm2),
                              load_frd0(a->ta), load_frd0(a->ra),
                              tcg_constant_i32((a->ta << 6) | a->tm),
                              tcg_constant_i32(ctx->insn));
        return nullify_end(ctx);
    }
#endif
    nullify_over(ctx);

    /* Both operations read their operands before either one writes. */
    x = load_frd0(a->rm1);
    y = load_frd0(a->rm2);
    u = load_frd0(a->ta);
    v = load_frd0(a->ra);

    gen_helper_fmpy_d(x, tcg_env, x, y);
    if (is_sub) {
        gen_helper_fsub_d(u, tcg_env, u, v);
    } else {
        gen_helper_fadd_d(u, tcg_env, u, v);
    }

    save_frd(a->tm, x);
    save_frd(a->ta, u);

    return nullify_end(ctx);
}

static bool trans_fmpyadd_d(DisasContext *ctx, arg_mpyadd *a)
{
    return do_fmpyadd_d(ctx, a, false);
}

static bool trans_fmpysub_d(DisasContext *ctx, arg_mpyadd *a)
{
    return do_fmpyadd_d(ctx, a, true);
}

static bool trans_fmpyfadd_f(DisasContext *ctx, arg_fmpyfadd_f *a)
{
    TCGv_i32 x, y, z;

    fp_nullify_over(ctx);
    x = load_frw0_i32(a->rm1);
    y = load_frw0_i32(a->rm2);
    z = load_frw0_i32(a->ra3);

    if (a->neg) {
        gen_helper_fmpynfadd_s(x, tcg_env, x, y, z);
    } else {
        gen_helper_fmpyfadd_s(x, tcg_env, x, y, z);
    }

    save_frw_i32(a->t, x);
    return nullify_end(ctx);
}

static bool trans_fmpyfadd_d(DisasContext *ctx, arg_fmpyfadd_d *a)
{
    TCGv_i64 x, y, z;

    fp_nullify_over(ctx);
    x = load_frd0(a->rm1);
    y = load_frd0(a->rm2);
    z = load_frd0(a->ra3);

    if (a->neg) {
        gen_helper_fmpynfadd_d(x, tcg_env, x, y, z);
    } else {
        gen_helper_fmpyfadd_d(x, tcg_env, x, y, z);
    }

    save_frd(a->t, x);
    return nullify_end(ctx);
}

/* Emulate PDC BTLB, called by SeaBIOS-hppa */
static bool trans_diag_btlb(DisasContext *ctx, arg_diag_btlb *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    nullify_over(ctx);
    gen_helper_diag_btlb(tcg_env);
    return nullify_end(ctx);
#endif
}

/* Print char in %r26 to first serial console, used by SeaBIOS-hppa */
static bool trans_diag_cout(DisasContext *ctx, arg_diag_cout *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
#ifndef CONFIG_USER_ONLY
    nullify_over(ctx);
    gen_helper_diag_console_output(tcg_env);
    return nullify_end(ctx);
#endif
}

static bool trans_diag_getshadowregs_pa1(DisasContext *ctx, arg_empty *a)
{
    return !ctx->is_pa20 && do_getshadowregs(ctx);
}

static bool trans_diag_putshadowregs_pa1(DisasContext *ctx, arg_empty *a)
{
    return !ctx->is_pa20 && do_putshadowregs(ctx);
}

static bool trans_diag_mfdiag(DisasContext *ctx, arg_diag_mfdiag *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    nullify_over(ctx);
    TCGv_i64 dest = dest_gpr(ctx, a->rt);
    tcg_gen_ld_i64(dest, tcg_env,
                       offsetof(CPUHPPAState, dr[a->dr]));
    save_gpr(ctx, a->rt, dest);
    return nullify_end(ctx);
}

static bool trans_diag_mtdiag(DisasContext *ctx, arg_diag_mtdiag *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    nullify_over(ctx);
    tcg_gen_st_i64(load_gpr(ctx, a->r1), tcg_env,
                        offsetof(CPUHPPAState, dr[a->dr]));
#ifndef CONFIG_USER_ONLY
    if (ctx->is_pa20 && (a->dr == 2)) {
        /* Update gva_offset_mask from the new value of %dr2 */
        gen_helper_update_gva_offset_mask(tcg_env);
        /* Exit to capture the new value for the next TB. */
        ctx->base.is_jmp = DISAS_IAQ_N_STALE_EXIT;
    }
#endif
    return nullify_end(ctx);
}

static bool trans_diag_unimp(DisasContext *ctx, arg_diag_unimp *a)
{
    CHECK_MOST_PRIVILEGED(EXCP_PRIV_OPR);
    qemu_log_mask(LOG_UNIMP, "DIAG opcode 0x%04x ignored\n", a->i);
    return true;
}

static void hppa_tr_init_disas_context(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);
    uint64_t cs_base;
    int bound;

    ctx->cs = cs;
    ctx->tb_flags = ctx->base.tb->flags;
    ctx->is_pa20 = hppa_is_pa20(cpu_env(cs));
    ctx->psw_xb = ctx->tb_flags & (PSW_X | PSW_B);
    ctx->gva_offset_mask = cpu_env(cs)->gva_offset_mask;

#ifdef CONFIG_USER_ONLY
    ctx->privilege = PRIV_USER;
    ctx->mmu_idx = MMU_USER_IDX;
    ctx->mo_align = (ctx->tb_flags & TB_FLAG_UNALIGN) ? MO_UNALN : MO_ALIGN;
#else
    ctx->privilege = (ctx->tb_flags >> TB_FLAG_PRIV_SHIFT) & 3;
    ctx->mmu_idx = (ctx->tb_flags & PSW_D
                    ? PRIV_P_TO_MMU_IDX(ctx->privilege, ctx->tb_flags & PSW_P)
                    : ctx->tb_flags & PSW_W ? MMU_ABS_W_IDX : MMU_ABS_IDX);
    ctx->mo_align = MO_ALIGN;
#endif

    cs_base = ctx->base.tb->cs_base;
    ctx->iaoq_first = ctx->base.pc_first + ctx->privilege;

    if (unlikely(cs_base & CS_BASE_DIFFSPACE)) {
        ctx->iaq_b.space = cpu_iasq_b;
        ctx->iaq_b.base = cpu_iaoq_b;
    } else if (unlikely(cs_base & CS_BASE_DIFFPAGE)) {
        ctx->iaq_b.base = cpu_iaoq_b;
    } else {
        uint64_t iaoq_f_pgofs = ctx->iaoq_first & ~TARGET_PAGE_MASK;
        uint64_t iaoq_b_pgofs = cs_base & ~TARGET_PAGE_MASK;
        ctx->iaq_b.disp = iaoq_b_pgofs - iaoq_f_pgofs;
    }

    ctx->zero = tcg_constant_i64(0);

#ifndef CONFIG_USER_ONLY
    ctx->hpux_idle = env_archcpu(cpu_env(cs))->hpux_idle
                     && ctx->privilege == PRIV_KERNEL
                     && !(tb_cflags(ctx->base.tb) & CF_SINGLE_STEP);
    ctx->hpux_x11_pace = env_archcpu(cpu_env(cs))->hpux_x11_pace
                         && ctx->privilege == PRIV_USER
                         && !(tb_cflags(ctx->base.tb) & CF_SINGLE_STEP);
#endif

    /* Bound the number of instructions by those left on the page.  */
    bound = -(ctx->base.pc_first | TARGET_PAGE_MASK) / 4;
    ctx->base.max_insns = MIN(ctx->base.max_insns, bound);
}

static void hppa_tr_tb_start(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);

    /* Seed the nullification status from PSW[N], as saved in TB->FLAGS.  */
    ctx->null_cond = cond_make_f(ctx);
    ctx->psw_n_nonzero = false;
    if (ctx->tb_flags & PSW_N) {
        ctx->null_cond.c = TCG_COND_ALWAYS;
        ctx->psw_n_nonzero = true;
    }
    ctx->null_lab = NULL;
}

static void hppa_tr_insn_start(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);
    uint64_t iaoq_f, iaoq_b;
    int64_t diff;

    tcg_debug_assert(!iaqe_variable(&ctx->iaq_f));

    iaoq_f = ctx->iaoq_first + ctx->iaq_f.disp;
    if (iaqe_variable(&ctx->iaq_b)) {
        diff = INT32_MIN;
    } else {
        iaoq_b = ctx->iaoq_first + ctx->iaq_b.disp;
        diff = iaoq_b - iaoq_f;
        /* Direct branches can only produce a 24-bit displacement. */
        tcg_debug_assert(diff == (int32_t)diff);
        tcg_debug_assert(diff != INT32_MIN);
    }

    tcg_gen_insn_start(iaoq_f & ~TARGET_PAGE_MASK, diff, 0);
    ctx->insn_start_updated = false;
}

#ifndef CONFIG_USER_ONLY
/*
 * The idle loop of the HP-UX 10.20 kernel (B2352B, built 9 June 1996) spins
 * on a handful of flags and queue lengths, see hpux_idle.c. These are its
 * words, as offsets from the first one, which is where the loop checks the
 * run queue of this processor: that check, the exits to the code that looks
 * for work, and the tail of the loop with its checks of the flags. Nothing is
 * masked: a kernel built differently keeps spinning.
 */
typedef struct {
    int16_t off;
    uint32_t insn;
} HpuxInsnWord;

static const HpuxInsnWord hpux_idle_loop[] = {
    /* the run queue counts */
    { 0x000, 0x49750010 },      /* ldw   8(r11),r21           queue length */
    { 0x004, 0x49700018 },      /* ldw   c(r11),r16 */
    { 0x008, 0x0a150618 },      /* add   r21,r16,r24 */
    { 0x00c, 0x6bd83f39 },      /* stw   r24,-64(sp) */
    { 0x010, 0x49770a30 },      /* ldw   518(r11),r23         other count */
    { 0x014, 0x49790a38 },      /* ldw   51c(r11),r25 */
    { 0x018, 0x0b370614 },      /* add   r23,r25,r20 */
    { 0x01c, 0x6bd43e99 },      /* stw   r20,-b4(sp) */
    { 0x020, 0x8b148120 },      /* cmpb,>>= r20,r24,done */
    { 0x024, 0x6bd43f41 },      /* stw   r20,-60(sp) */
    { 0x0b8, 0x4bd33e99 },      /* ldw   -b4(sp),r19 */
    { 0x0bc, 0x8e60815a },      /* cmpib,>>=,n 0,r19,tail */
    /* the tail: tick count, stop flag, work flag, back to the top */
    { 0x170, 0x2b6cbfff },      /* addil L%-66800,dp,r1 */
    { 0x174, 0x48330f60 },      /* ldw   7b0(r1),r19          lbolt */
    { 0x178, 0x68730270 },      /* stw   r19,138(r3) */
    { 0x17c, 0x2b7fdfff },      /* addil L%-1800,dp,r1 */
    { 0x180, 0x483600d0 },      /* ldw   68(r1),r22           stop flag */
    { 0x184, 0x86c021c2 },      /* cmpib,=,n 0,r22,... */
    { 0x26c, 0x48610138 },      /* ldw   9c(r3),r1            work flag */
    { 0x270, 0x84202012 },      /* cmpib,=,n 0,r1,... */
    { 0x274, 0x487a0138 },      /* ldw   9c(r3),r26 */
    { 0x278, 0xe84009a0 },      /* b,l   ...,rp */
    { 0x27c, 0x37d93ef9 },      /* ldo   -84(sp),r25 */
    { 0x280, 0x2b7fdfff },      /* addil L%-1800,dp,r1 */
    { 0x284, 0x483c0b30 },      /* ldw   598(r1),ret0         owner */
    { 0x288, 0x938037ff },      /* cmpiclr,<> -1,ret0,r0 */
    { 0x28c, 0x68240b30 },      /* stw   r4,598(r1) */
    { 0x290, 0x2b7fdfff },      /* addil L%-1800,dp,r1 */
    { 0x294, 0x483c0b28 },      /* ldw   594(r1),ret0         run again */
    { 0x298, 0x8f8038e7 },      /* cmpib,<>,n 0,ret0,top */
    { 0x29c, 0x6bc93ee1 },      /* stw   r9,-90(sp) */
    { 0x2a0, 0x2b7fdfff },      /* addil L%-1800,dp,r1 */
    { 0x2a4, 0x48350b30 },      /* ldw   598(r1),r21 */
    { 0x2a8, 0x8aa438c7 },      /* cmpb,<>,n r4,r21,top */
    { 0x2ac, 0x6bc93ee1 },      /* stw   r9,-90(sp) */
};

/*
 * The idle loop of the HP-UX 9.05 kernel (A.09.05, B2352A) is the second half
 * of loop_till_process_found_to_run(): with interrupts on it adds up the
 * four run queue counts of the one struct in r4 to r7 (mpproc_info), calls
 * check_watchdog() (which looks at EIRR bit 28) and starts again. These are
 * its words from the sum to the branch back, with the call and its delay
 * slot before them. Nothing is masked: a kernel built differently keeps
 * spinning.
 */
static const HpuxInsnWord hpux9_idle_loop[] = {
    { -0x08, 0xe8400108 },      /* b,l   check_watchdog,rp */
    { -0x04, 0x08000240 },      /* nop */
    { 0x00, 0x489f0218 },       /* ldw   10c(r4),r31          im_numproc */
    { 0x04, 0x48b80220 },       /* ldw   110(r5),r24          tr_numproc */
    { 0x08, 0x0b1f061a },       /* add   r31,r24,r26 */
    { 0x0c, 0x48d30228 },       /* ldw   114(r6),r19          pe_numproc */
    { 0x10, 0x0a7a0615 },       /* add   r26,r19,r21 */
    { 0x14, 0x48fc0230 },       /* ldw   118(r7),ret0         id_numproc */
    { 0x18, 0x0b950602 },       /* add   r21,ret0,rp */
    { 0x1c, 0x84403fad },       /* cmpib,= 0,rp,again */
    { 0x20, 0x08000240 },       /* nop */
};
#define HPUX9_RUNQ_COUNTS           0x10c

/*
 * The same loop in the 9.05 kernel that is built with the patches of the
 * July 1997 bundle (XSW700GR0905): mpproc_info has grown, so the run queue
 * counts are at 0x194 to 0x1a0. The rest of the loop and check_watchdog()
 * are the same.
 */
static const HpuxInsnWord hpux9_idle_loop_patched[] = {
    { -0x08, 0xe8400108 },      /* b,l   check_watchdog,rp */
    { -0x04, 0x08000240 },      /* nop */
    { 0x00, 0x489f0328 },       /* ldw   194(r4),r31          im_numproc */
    { 0x04, 0x48b80330 },       /* ldw   198(r5),r24          tr_numproc */
    { 0x08, 0x0b1f061a },       /* add   r31,r24,r26 */
    { 0x0c, 0x48d30338 },       /* ldw   19c(r6),r19          pe_numproc */
    { 0x10, 0x0a7a0615 },       /* add   r26,r19,r21 */
    { 0x14, 0x48fc0340 },       /* ldw   1a0(r7),ret0         id_numproc */
    { 0x18, 0x0b950602 },       /* add   r21,ret0,rp */
    { 0x1c, 0x84403fad },       /* cmpib,= 0,rp,again */
    { 0x20, 0x08000240 },       /* nop */
};
#define HPUX9_RUNQ_COUNTS_PATCHED   0x194

/*
 * The idle loop of the HP-UX 11.11 kernel (pset_idle_loop() in the kernel of
 * LEMU's 11i v1 kit: B.11.11 with the scheduler patches PHKL_30033 and
 * PHKL_30037 of December 2003): where r4 and r5 are set at its start, its
 * top, which is where helper_hpux11_idle() looks (each round starts there),
 * and its loads of the globals that the helper reads too. Nothing is masked:
 * a kernel built or linked differently keeps spinning.
 */
static const HpuxInsnWord hpux11_idle_loop[] = {
    { -0x38, 0x030008a4 },      /* mfctl tr0,r4               per-processor */
    { -0x30, 0x34850ce8 },      /* ldo   674(r4),r5           run queue */
    { 0x000, 0x48f914d8 },      /* ldw   a6c(r7),r25          processor set */
    { 0x004, 0x4b350048 },      /* ldw   24(r25),r21          its RT queue */
    { 0x008, 0x4ab60040 },      /* ldw   20(r21),r22 */
    { 0x00c, 0x8816207a },      /* cmpb,<>,n r22,r0,found */
    { 0x010, 0x48fc1550 },      /* ldw   aa8(r7),ret0         request */
    { 0x014, 0x881c206a },      /* cmpb,<>,n ret0,r0,found */
    { 0x018, 0x48e114e0 },      /* ldw   a70(r7),r1           in the set */
    { 0x01c, 0x800136e0 },      /* cmpb,= r1,r0,... */
    { 0x020, 0x08000240 },      /* nop */
    { 0x024, 0x2b7a1000 },      /* addil L%34800,dp,r1 */
    { 0x028, 0x483106d8 },      /* ldw   36c(r1),r17          kernel daemons */
    { 0x02c, 0x4a380040 },      /* ldw   20(r17),r24 */
    { 0x030, 0x931f2000 },      /* cmpiclr,= 0,r24,r31 */
    { 0x034, 0x341f0002 },      /* ldi   1,r31 */
    { 0x038, 0x88182012 },      /* cmpb,<>,n r24,r0,... */
    { 0x03c, 0x48e21558 },      /* ldw   aac(r7),rp           request */
    { 0x040, 0x905f2000 },      /* cmpiclr,= 0,rp,r31 */
    { 0x044, 0x341f0002 },      /* ldi   1,r31 */
    { 0x048, 0x83e02050 },      /* cmpb,= r0,r31,... */
    { 0x04c, 0x08000240 },      /* nop */
    { 0x0bc, 0x2b7edfff },      /* addil L%-3800,dp,r1 */
    { 0x0c0, 0x48370250 },      /* ldw   128(r1),r23          mpproc_info */
    { 0x128, 0x48b10010 },      /* ldw   8(r5),r17            run queue counts */
    { 0x12c, 0x48b00020 },      /* ldw   10(r5),r16 */
    { 0x130, 0x0a110a15 },      /* add,l r17,r16,r21 */
    { 0x134, 0x48b60018 },      /* ldw   c(r5),r22 */
    { 0x138, 0x48bc0028 },      /* ldw   14(r5),ret0 */
    { 0x13c, 0x0b960a0d },      /* add,l r22,ret0,r13 */
    { 0x140, 0x81b5a0ca },      /* cmpb,<<=,n r21,r13,... */
    { 0x350, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x354, 0x483a0300 },      /* ldw   180(r1),r26          no_other_runqs */
    { 0x390, 0x2b7edfff },      /* addil L%-3800,dp,r1 */
    { 0x394, 0x483a0258 },      /* ldw   12c(r1),r26          nmpinfo */
    { 0x44c, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x450, 0x483c0318 },      /* ldw   18c(r1),ret0         run_as_up */
};

/*
 * The idle loop of the HP-UX 11.00 kernel (idle() in the kernel of LEMU's
 * 11.00 kit: B.11.00 with the Quality Pack of March 2004): the top of a
 * round, which is where helper_hpux1100_idle() looks (each round starts
 * there), where r4 and r7 are set at the start of idle(), the stop request
 * that -d8(sp) points to, and the loads of the words that the helper reads
 * too. Nothing is masked: a kernel built or linked differently keeps
 * spinning.
 */
static const HpuxInsnWord hpux1100_idle_loop[] = {
    { 0x000, 0x4bd13ef1 },      /* ldw   -88(sp),r17          per-processor */
    { -0x158, 0x030008a6 },     /* mfctl tr0,r6 */
    { -0x150, 0x48c40058 },     /* ldw   2c(r6),r4            its number */
    { -0x14c, 0x48c80218 },     /* ldw   10c(r6),r8           its thread */
    { -0x090, 0x34c70cb8 },     /* ldo   65c(r6),r7           run queue */
    { 0x01c, 0x88043178 },      /* cmpb,<> r4,r0,...          not the first */
    { 0x024, 0x4bd93e51 },      /* ldw   -d8(sp),r25 */
    { 0x028, 0x0b310a1d },      /* add,l r17,r25,ret1 */
    { 0x030, 0x4bb30000 },      /* ldw   0(ret1),r19          stop request */
    { 0x034, 0x92603004 },      /* cmpiclr,<> 2,r19,r0 */
    { 0x040, 0x2b750000 },      /* addil L%2a000,dp,r1 */
    { 0x044, 0x483f0580 },      /* ldw   2c0(r1),r31          rtsched_info */
    { 0x050, 0x48fa0018 },      /* ldw   c(r7),r26            queue counts */
    { 0x058, 0x48fd0028 },      /* ldw   14(r7),ret1 */
    { 0x068, 0x48f60010 },      /* ldw   8(r7),r22 */
    { 0x070, 0x48fc0020 },      /* ldw   10(r7),ret0 */
    { 0x098, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x09c, 0x483209f0 },      /* ldw   4f8(r1),r18          in reboot */
    { 0x0a8, 0x4a3201b0 },      /* ldw   d8(r17),r18          a call */
    { 0x0b4, 0x4b7724f1 },      /* ldw   -d88(dp),r23 */
    { 0x0c0, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x0c4, 0x483101e8 },      /* ldw   f4(r1),r17           owner */
    { 0x0c8, 0x863f33c0 },      /* cmpib,= -1,r17,... */
    { 0x0d0, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x0d4, 0x483801b0 },      /* ldw   d8(r1),r24           no_other_runqs */
    { 0x0dc, 0x88183e3f },      /* cmpb,<>,n r24,r0,top */
    { 0x0e4, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x0e8, 0x482101e8 },      /* ldw   f4(r1),r1 */
    { 0x0f0, 0x88813e17 },      /* cmpb,<>,n r1,r4,top */
    { 0x0fc, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x100, 0x483f0728 },      /* ldw   394(r1),r31          runningprocs */
    { 0x114, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x118, 0x48210718 },      /* ldw   38c(r1),r1           mpproc_info */
    { 0x124, 0x22e10000 },      /* ldil  L%2000,r23 */
    { 0x128, 0x36f71480 },      /* ldo   a40(r23),r23         its stride */
    { 0x148, 0x81403d67 },      /* cmpb,=,n r0,r10,top */
    { 0x1fc, 0x4bdc3e29 },      /* ldw   -ec(sp),ret0         another one */
    { 0x200, 0x0b1c0a0c },      /* add,l ret0,r24,r12 */
    { 0x204, 0x358b0cb8 },      /* ldo   65c(r12),r11 */
    { 0x208, 0x49610010 },      /* ldw   8(r11),r1 */
    { 0x8d0, 0x20c10000 },      /* ldil  L%2000,r6 */
    { 0x8d4, 0x34c213f0 },      /* ldo   9f8(r6),rp */
    { 0x8dc, 0x6bc23e51 },      /* stw   rp,-d8(sp) */
    { 0x8e0, 0x2b7fcfff },      /* addil L%-2000,dp,r1 */
    { 0x8e4, 0x483501d8 },      /* ldw   ec(r1),r21           run_as_up */
};

/*
 * The idle loops of the 64-bit HP-UX kernels on PA-RISC 2.0, at the top of a
 * round: idle() of 11.11 (December 2006 MCOE with the Support Plus patches of
 * December 2009), 11.23 (June 2008 MCOE with Support Pack 1012) and 11.31
 * (May 2020 DC-OE). Each round of these passes here once, see
 * helper_hpux64_idle(). The words are the round's first ones and some of its
 * tests, as offsets from the first one. Nothing is masked.
 */
static const HpuxInsnWord hpux64_idle_1111[] = {
    { 0x000, 0x8005200a },      /* cmpb,=,n r5,r0,...         top */
    { -0x014, 0x2b7edfff },     /* addil L%-3800,dp,r1 */
    { -0x010, 0x73d03ce1 },     /* std   r16,-190(sp) */
    { -0x00c, 0x342c0000 },     /* ldo   0(r1),r12 */
    { -0x008, 0x34cd64d0 },     /* ldo   3268(r6),r13         idle state */
    { 0x004, 0x498f09e0 },      /* ldw   4f0(r12),r15 */
    { 0x008, 0x89e02c02 },      /* cmpb,<>,n r0,r15,... */
    { 0x00c, 0x49b70000 },      /* ldw   0(r13),r23 */
    { 0x010, 0x92e03002 },      /* cmpiclr,<> 1,r23,r0 */
    { 0x014, 0xe8000cea },      /* b,l,n ...,r0               a full round */
    { 0x018, 0xe8000c32 },      /* b,l,n ...,r0               a short one */
};

/*
 * A round of 11.23 starts at -0x10, but it gets there in the middle of a TB
 * (after the delay slot of a branch that is not taken): the hook is at the
 * first insn after the test of r9, where every round starts a TB.
 */
static const HpuxInsnWord hpux64_idle_1123[] = {
    { 0x000, 0x34153fff },      /* ldi   -1,r21               hook */
    { -0x010, 0x48741a20 },     /* ldw   d10(r3),r20          top */
    { -0x00c, 0x487a1a30 },     /* ldw   d18(r3),r26 */
    { -0x008, 0x0b540a17 },     /* add,l r20,r26,r23 */
    { -0x004, 0x81205a0a },     /* cmpb,<,n r0,r9,... */
    { 0x004, 0x6bd53b19 },      /* stw   r21,-274(sp) */
    { 0x008, 0x50773090 },      /* ldd   1848(r3),r23 */
    { 0x014, 0x486131c0 },      /* ldw   18e0(r3),r1 */
    { 0x020, 0x48f80a48 },      /* ldw   524(r7),r24 */
    { 0x120, 0x34c60002 },      /* ldo   1(r6),r6             rounds */
    { 0x178, 0x80187ce5 },      /* cmpb,<= r24,r0,top */
    { 0x17c, 0x340d3fff },      /* ldi   -1,r13 */
};

static const HpuxInsnWord hpux64_idle_1131[] = {
    { 0x000, 0x50740050 },      /* ldd   28(r3),r20           top */
    { 0x004, 0x9e802286 },      /* cmpb,*=,n r0,r20,... */
    { 0x008, 0x48751270 },      /* ldw   938(r3),r21 */
    { 0x00c, 0xc7d542de },      /* bb,<,n r21,1e,... */
    { 0x010, 0x48760068 },      /* ldw   34(r3),r22 */
    { 0x014, 0x8ec22316 },      /* cmpib,<>,n 1,r22,... */
    { 0x0c8, 0x35ef0002 },      /* ldo   1(r15),r15           rounds */
    { 0x0e0, 0x020008b7 },      /* mfctl itmr,r23 */
    { 0x0e4, 0x80802578 },      /* cmpb,= r0,r4,... */
    { 0x100, 0x9ee29df7 },      /* cmpb,*<<,n rp,r23,top */
    { 0x104, 0x37dd3fa1 },      /* ldo   -30(sp),ret1 */
    { 0x108, 0x34070002 },      /* ldi   1,r7 */
};

/*
 * At the first insn of a TB: if it starts the idle loop's check of the run
 * queue, let the helper for HP-UX @version (9: 9.05, 10: 10.20, 1100: 11.00,
 * 11: 11.11, 64: the 64-bit 11.11, 11.23 and 11.31) halt the vCPU before the
 * loop runs it. When the vCPU wakes up,
 * the insn queue says to run it again. For 9.05, @runq is where the four run
 * queue counts start in mpproc_info.
 */
static void gen_hpux_idle(DisasContext *ctx, CPUHPPAState *env,
                          const HpuxInsnWord *words, int n, int version,
                          uint32_t runq)
{
    vaddr pc = ctx->base.pc_next;

    if (tb_page_addr0(ctx->base.tb) == -1) {
        return;
    }
    for (int i = 0; i < n; i++) {
        vaddr addr = pc + words[i].off;

        if (!translator_is_same_page(&ctx->base, addr) ||
            translator_ldl_end(env, &ctx->base, addr, mo_endian(ctx))
            != words[i].insn) {
            return;
        }
    }

    trace_hppa_hpux_match("idle loop", pc);
    install_iaq_entries(ctx, &ctx->iaq_f, &ctx->iaq_b);
    nullify_save(ctx);
    switch (version) {
    case 9:
        gen_helper_hpux9_idle(tcg_env, tcg_constant_i32(runq));
        break;
    case 10:
        gen_helper_hpux_idle(tcg_env);
        break;
    case 11:
        gen_helper_hpux11_idle(tcg_env);
        break;
    case 1100:
        gen_helper_hpux1100_idle(tcg_env);
        break;
    case 64:
        gen_helper_hpux64_idle(tcg_env);
        break;
    default:
        g_assert_not_reached();
    }
}

/*
 * The X server of HP-UX 10.20 (X11R6, built 12 September 1999) calibrates
 * the interval timer in calibrate_cr16(). Six times it reads the time of day,
 * counts a variable in memory up to 200000, reads the time of day again and
 * adds up the elapsed time in whole milliseconds. In the end it divides the
 * timer ticks by that sum. A 160 MHz PA-7300LC needs about 6 ms for the
 * count. Emulated at full speed it needs less than 1 ms, so every round
 * counts as 0 ms, the division traps, and the server dies with SIGFPE each
 * time VUE starts it. These are the words from the store that clears the
 * counter to the end of the counting loop, as offsets from the first one.
 * Nothing is masked: another build of the server is left alone.
 */
static const HpuxInsnWord hpux_x11_calibrate[] = {
    { 0x00, 0x6bc03f99 },       /* stw   r0,-34(sp)           count = 0 */
    { 0x04, 0x4bd73f99 },       /* ldw   -34(sp),r23 */
    { 0x08, 0x88f74030 },       /* cmpb,>>= r23,r7,done */
    { 0x0c, 0x08000240 },       /* nop */
    { 0x10, 0x4bdf3f99 },       /* ldw   -34(sp),r31 */
    { 0x14, 0x37f80002 },       /* ldo   1(r31),r24 */
    { 0x18, 0x6bd83f99 },       /* stw   r24,-34(sp)          count++ */
    { 0x1c, 0x4bca3f99 },       /* ldw   -34(sp),r10 */
    { 0x20, 0x80ea5fdf },       /* cmpb,<,n r10,r7,loop */
};

/*
 * The X server of HP-UX 9.05 (X11R5, built in 1995) does the same count in
 * a loop of two insns that keeps the counter in r31, with the bound 200000
 * in r7.
 */
static const HpuxInsnWord hpux9_x11_calibrate[] = {
    { 0x00, 0x0800025f },       /* copy  r0,r31               count = 0 */
    { 0x04, 0x37ff0002 },       /* ldo   1(r31),r31           count++ */
    { 0x08, 0x8be77ff7 },       /* cmpb,>,n r7,r31,loop */
    { 0x0c, 0x37ff0002 },       /* ldo   1(r31),r31 */
};

/*
 * The X server that patch PHSS_8883 (DLD X server, November 1996) puts on
 * HP-UX 9.05 counts like the one of 10.20, in memory at -34(sp), but the
 * compiler gave it other registers: the bound 200000 is in r6 and the loop
 * has a different shape. The first word is the same as in the 10.20 server.
 * The X server of 9.07 (X11-SERV A.B9.07.1P, October 1996, which the C
 * SoftBench CD installs) has the same loop.
 */
static const HpuxInsnWord hpux9_x11_calibrate_dld[] = {
    { 0x00, 0x6bc03f99 },       /* stw   r0,-34(sp)           count = 0 */
    { 0x04, 0x4bc93f99 },       /* ldw   -34(sp),r9 */
    { 0x08, 0x88c9402a },       /* cmpb,>=,n r9,r6,done */
    { 0x0c, 0x4bdc3f99 },       /* ldw   -34(sp),ret0 */
    { 0x10, 0x37810002 },       /* ldo   1(ret0),r1 */
    { 0x14, 0x6bc13f99 },       /* stw   r1,-34(sp)           count++ */
    { 0x18, 0x4bd63f99 },       /* ldw   -34(sp),r22 */
    { 0x1c, 0x80d65fdf },       /* cmpb,<,n r22,r6,loop */
};

/*
 * The X servers of HP-UX 11.00 count up to 200000 in r7 the same way, but
 * the compiler puts the address of the counter in a register before each
 * access. The counter is at -34(sp) in the server of patches PHSS_26608 and
 * PHSS_26620 (built 18 October 2002) and at -54(sp) in the one of PHSS_20141
 * (built 13 September 1999). The words start where gettimeofday() returns,
 * one insn before the store that clears the counter.
 */
static const HpuxInsnWord hpux11_x11_calibrate[] = {
    { 0x00, 0x37dc3f99 },       /* ldo   -34(sp),ret0 */
    { 0x04, 0x0f8012a0 },       /* stw   r0,0(ret0)           count = 0 */
    { 0x08, 0x37d63f99 },       /* ldo   -34(sp),r22 */
    { 0x0c, 0x0ec010b4 },       /* ldw   0(r22),r20 */
    { 0x10, 0x88f44042 },       /* cmpb,>=,n r20,r7,done */
    { 0x14, 0x37d33f99 },       /* ldo   -34(sp),r19 */
    { 0x18, 0x0e6010ba },       /* ldw   0(r19),r26 */
    { 0x1c, 0x374a0002 },       /* ldo   1(r26),r10 */
    { 0x20, 0x37df3f99 },       /* ldo   -34(sp),r31 */
    { 0x24, 0x0fea12a0 },       /* stw   r10,0(r31)           count++ */
    { 0x28, 0x37dd3f99 },       /* ldo   -34(sp),ret1 */
    { 0x2c, 0x0fa010b9 },       /* ldw   0(ret1),r25 */
    { 0x30, 0x80f95fc7 },       /* cmpb,<,n r25,r7,loop */
};

static const HpuxInsnWord hpux11_x11_calibrate_1999[] = {
    { 0x00, 0x37dc3f59 },       /* ldo   -54(sp),ret0 */
    { 0x04, 0x0f8012a0 },       /* stw   r0,0(ret0)           count = 0 */
    { 0x08, 0x37d63f59 },       /* ldo   -54(sp),r22 */
    { 0x0c, 0x0ec010b4 },       /* ldw   0(r22),r20 */
    { 0x10, 0x88f44042 },       /* cmpb,>=,n r20,r7,done */
    { 0x14, 0x37d33f59 },       /* ldo   -54(sp),r19 */
    { 0x18, 0x0e6010ba },       /* ldw   0(r19),r26 */
    { 0x1c, 0x374a0002 },       /* ldo   1(r26),r10 */
    { 0x20, 0x37df3f59 },       /* ldo   -54(sp),r31 */
    { 0x24, 0x0fea12a0 },       /* stw   r10,0(r31)           count++ */
    { 0x28, 0x37dd3f59 },       /* ldo   -54(sp),ret1 */
    { 0x2c, 0x0fa010b9 },       /* ldw   0(ret1),r25 */
    { 0x30, 0x80f95fc7 },       /* cmpb,<,n r25,r7,loop */
};

/*
 * At the first insn of a TB: if it starts that counting, let
 * helper_hpux_x11_pace() make the round last long enough to count.
 * Returns true if the words matched.
 */
static bool gen_hpux_x11_pace(DisasContext *ctx, CPUHPPAState *env,
                              const HpuxInsnWord *words, int n)
{
    vaddr pc = ctx->base.pc_next;

    for (int i = 0; i < n; i++) {
        vaddr addr = pc + words[i].off;

        if (!translator_is_same_page(&ctx->base, addr) ||
            translator_ldl_end(env, &ctx->base, addr, mo_endian(ctx))
            != words[i].insn) {
            return false;
        }
    }

    trace_hppa_hpux_match("x11 calibration", pc);
    gen_helper_hpux_x11_pace(tcg_env);
    return true;
}

/*
 * The only two places where the HP-UX 10.20 scheduler hands a thread to a
 * processor: it adds one to the length of one of the two run queues of the
 * processor structure at r24 - 0x518. An idle processor gets no interrupt,
 * so helper_hpux_bell() wakes its vCPU after each of these stores. Each word
 * is given as the offset from the store, which is the third one.
 */
static const HpuxInsnWord hpux_bell_stores[2][9] = {
    {
        { -8, 0x4b1a0010 },     /* ldw   8(r24),r26 */
        { -4, 0x375d0002 },     /* ldo   1(r26),ret1 */
        { 0, 0x0f1d1290 },      /* stw   ret1,8(r24) */
        { 4, 0x489301d0 },      /* ldw   e8(r4),r19 */
        { 8, 0x86603caf },      /* cmpib,=,n 0,r19,... */
        { 12, 0x2b61cfff },     /* addil L%-3e000,dp,r1 */
        { 16, 0x4b140a30 },     /* ldw   518(r24),r20 */
        { 20, 0x36950002 },     /* ldo   1(r20),r21 */
        { 24, 0x6b150a30 },     /* stw   r21,518(r24) */
    }, {
        { -8, 0x4b150018 },     /* ldw   c(r24),r21 */
        { -4, 0x36b60002 },     /* ldo   1(r21),r22 */
        { 0, 0x0f161298 },      /* stw   r22,c(r24) */
        { 4, 0x489401d0 },      /* ldw   e8(r4),r20 */
        { 8, 0x86803c57 },      /* cmpib,=,n 0,r20,... */
        { 12, 0x2b61cfff },     /* addil L%-3e000,dp,r1 */
        { 16, 0x4b1c0a38 },     /* ldw   51c(r24),ret0 */
        { 20, 0x37810002 },     /* ldo   1(ret0),r1 */
        { 24, 0x6b010a38 },     /* stw   r1,51c(r24) */
    },
};

/*
 * The places where the HP-UX 11.11 scheduler (_setrq()) hands a thread to a
 * processor: it adds one to a count of the run queue at r7, which is the
 * processor structure + 0x674, or to the count of the real-time queue at r10
 * of a processor set (in the delay slot of a branch). helper_hpux11_bell()
 * wakes the vCPU that waits for it after each of these stores. Each word is
 * given as the offset from the store, which is the third one.
 */
typedef struct {
    bool rt;
    HpuxInsnWord words[6];
} HpuxBellStore;

static const HpuxBellStore hpux11_bell_stores[] = {
    { false, {
        { -8, 0x48e20010 },     /* ldw   8(r7),rp */
        { -4, 0x34490002 },     /* ldo   1(rp),r9 */
        { 0, 0x0ce91290 },      /* stw   r9,8(r7) */
        { -24, 0x37070ce8 },    /* ldo   674(r24),r7 */
        { 4, 0x487701f0 },      /* ldw   f8(r3),r23 */
        { 12, 0x48f80018 },     /* ldw   c(r7),r24 */
    } }, { false, {
        { -8, 0x48e90020 },     /* ldw   10(r7),r9 */
        { -4, 0x353f0002 },     /* ldo   1(r9),r31 */
        { 0, 0x68ff0020 },      /* stw   r31,10(r7) */
        { 4, 0x487f01f0 },      /* ldw   f8(r3),r31 */
        { 12, 0x48f70028 },     /* ldw   14(r7),r23 */
        { 20, 0x68f80028 },     /* stw   r24,14(r7) */
    } }, { true, {
        { -8, 0x34220002 },     /* ldo   1(r1),rp */
        { -4, 0xe81f1e05 },     /* b,l   ...,r0 */
        { 0, 0x69420040 },      /* stw   rp,20(r10) */
        { -12, 0x49410040 },    /* ldw   20(r10),r1 */
        { 4, 0x48e90020 },      /* ldw   10(r7),r9 */
        { 12, 0x68ff0020 },     /* stw   r31,10(r7) */
    } },
};

/*
 * The places where the HP-UX 11.00 scheduler (_setrq()) hands a thread to a
 * processor: it adds one to a count of the run queue at r8, which is the
 * processor structure + 0x65c (for a thread that is bound to the processor
 * or not), or to the count of the real-time queue (rtsched_info).
 * helper_hpux1100_bell() wakes the vCPU that waits for it after each of
 * these stores. Each word is given as the offset from the store, which is
 * the third one.
 */
static const HpuxBellStore hpux1100_bell_stores[] = {
    { false, {
        { -8, 0x49170010 },     /* ldw   8(r8),r23 */
        { -4, 0x36f80002 },     /* ldo   1(r23),r24 */
        { 0, 0x0d181290 },      /* stw   r24,8(r8) */
        { -24, 0x35280cb8 },    /* ldo   65c(r9),r8 */
        { 4, 0x489901b8 },      /* ldw   dc(r4),r25 */
        { 16, 0x491c0018 },     /* ldw   c(r8),ret0 */
    } }, { false, {
        { -8, 0x49020020 },     /* ldw   10(r8),rp */
        { -4, 0x344a0002 },     /* ldo   1(rp),r10 */
        { 0, 0x690a0020 },      /* stw   r10,10(r8) */
        { 4, 0x489601b8 },      /* ldw   dc(r4),r22 */
        { 16, 0x49140028 },     /* ldw   14(r8),r20 */
        { 24, 0x69150028 },     /* stw   r21,14(r8) */
    } }, { true, {
        { -8, 0x4ab60000 },     /* ldw   0(r21),r22 */
        { -4, 0x36dc0002 },     /* ldo   1(r22),ret0 */
        { 0, 0x6bfc0580 },      /* stw   ret0,2c0(r31) */
        { -20, 0x37e80588 },    /* ldo   2c4(r31),r8 */
        { -16, 0x37f50580 },    /* ldo   2c0(r31),r21 */
        { 4, 0xe81f1c3d },      /* b,l   ...,r0 */
    } }, { true, {
        { -8, 0x49580000 },     /* ldw   0(r10),r24 */
        { -4, 0x37190002 },     /* ldo   1(r24),r25 */
        { 0, 0x6bf90580 },      /* stw   r25,2c0(r31) */
        { -20, 0x37e80588 },    /* ldo   2c4(r31),r8 */
        { -16, 0x37ea0580 },    /* ldo   2c0(r31),r10 */
        { 4, 0xe81f199d },      /* b,l   ...,r0 */
    } },
};

/* Do the words around the insn just translated (at offset 0) match @w? */
static bool hpux_words_match(DisasContext *ctx, CPUHPPAState *env,
                             const HpuxInsnWord *w, int n)
{
    vaddr pc = ctx->base.pc_next;

    if (tb_page_addr0(ctx->base.tb) == -1) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        vaddr addr = pc + w[i].off;

        if (w[i].off
            && (!translator_is_same_page(&ctx->base, addr)
                || translator_ldl_end(env, &ctx->base, addr, mo_endian(ctx))
                   != w[i].insn)) {
            return false;
        }
    }
    return true;
}

/* Which of the @n stores @s is the insn just translated, or -1 */
static int hpux_bell_store(DisasContext *ctx, CPUHPPAState *env,
                           uint32_t insn, const HpuxBellStore *s, int n)
{
    for (int k = 0; k < n; k++) {
        if (insn == s[k].words[2].insn
            && hpux_words_match(ctx, env, s[k].words,
                                ARRAY_SIZE(s[k].words))) {
            trace_hppa_hpux_match("queue store", ctx->base.pc_next);
            return k;
        }
    }
    return -1;
}

/*
 * If the insn just translated is one of the stores above, ring the bell
 * after it.
 */
static void gen_hpux_bell(DisasContext *ctx, CPUHPPAState *env, uint32_t insn)
{
    int k;

    for (k = 0; k < ARRAY_SIZE(hpux_bell_stores); k++) {
        if (insn == hpux_bell_stores[k][2].insn
            && hpux_words_match(ctx, env, hpux_bell_stores[k],
                                ARRAY_SIZE(hpux_bell_stores[k]))) {
            trace_hppa_hpux_match("queue store", ctx->base.pc_next);
            gen_helper_hpux_bell(tcg_env, cpu_gr[24]);
            return;
        }
    }
    k = hpux_bell_store(ctx, env, insn, hpux11_bell_stores,
                        ARRAY_SIZE(hpux11_bell_stores));
    if (k >= 0) {
        bool rt = hpux11_bell_stores[k].rt;

        gen_helper_hpux11_bell(tcg_env, cpu_gr[rt ? 10 : 7],
                               tcg_constant_i32(rt));
        return;
    }
    k = hpux_bell_store(ctx, env, insn, hpux1100_bell_stores,
                        ARRAY_SIZE(hpux1100_bell_stores));
    if (k >= 0) {
        gen_helper_hpux1100_bell(tcg_env, cpu_gr[8],
                                 tcg_constant_i32(hpux1100_bell_stores[k].rt));
    }
}
#endif

static bool decode_insn(DisasContext *ctx, uint32_t insn)
{
#ifndef CONFIG_USER_ONLY
    if (ctx->tb_flags & TB_FLAG_FPU_DISABLED) {
        switch (insn >> 26) {
        case 0x0b:
            /* Both floating-point uids trap when the coprocessor is disabled. */
            insn &= ~0x40;
            break;
        case 0x0c:
            if (extract32(insn, 7, 2)) {
                break;
            }
            /* fall through */
        case 0x06:
        case 0x0e:
        case 0x26:
        case 0x2e:
            return gen_excp_iir(ctx, EXCP_ASSIST_EMU);
        }
    }
    if (ctx->tb_flags & (TB_FLAG_FP_TRAP | TB_FLAG_FP_ENA)) {
        switch (insn >> 26) {
        case 0x0c:
            if (extract32(insn, 7, 2)) {
                break;
            }
            /* fall through */
        case 0x06:
        case 0x0e:
        case 0x26:
        case 0x2e:
            if (ctx->tb_flags & TB_FLAG_FP_TRAP) {
                /*
                 * A delayed FP trap is pending: the next FP insn takes it.
                 * The FP loads and stores check this in their trans
                 * functions.
                 */
                return gen_excp_iir(ctx, EXCP_ASSIST);
            }
            /* This FP op may cause a delayed trap. */
            gen_helper_fp_sync();
            break;
        }
    }
#endif
    return decode(ctx, insn);
}

static void hppa_tr_translate_insn(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);
    CPUHPPAState *env = cpu_env(cs);
    DisasJumpType ret;

    /* Execute one insn.  */
#ifdef CONFIG_USER_ONLY
    if (ctx->base.pc_next < TARGET_PAGE_SIZE) {
        do_page_zero(ctx);
        ret = ctx->base.is_jmp;
        assert(ret != DISAS_NEXT);
    } else
#endif
    {
        /* Always fetch the insn, even if nullified, so that we check
           the page permissions for execute.  */
        uint32_t insn = translator_ldl_end(env, &ctx->base, ctx->base.pc_next,
                                           mo_endian(ctx));

#ifndef CONFIG_USER_ONLY
        if (ctx->hpux_idle && ctx->base.num_insns == 1
            && ctx->null_cond.c == TCG_COND_NEVER
            && !iaqe_variable(&ctx->iaq_b)
            && ctx->iaq_b.disp == ctx->iaq_f.disp + 4) {
            if (insn == hpux_idle_loop[0].insn) {
                gen_hpux_idle(ctx, env, hpux_idle_loop,
                              ARRAY_SIZE(hpux_idle_loop), 10, 0);
            } else if (insn == hpux9_idle_loop[2].insn) {
                gen_hpux_idle(ctx, env, hpux9_idle_loop,
                              ARRAY_SIZE(hpux9_idle_loop), 9,
                              HPUX9_RUNQ_COUNTS);
            } else if (insn == hpux9_idle_loop_patched[2].insn) {
                gen_hpux_idle(ctx, env, hpux9_idle_loop_patched,
                              ARRAY_SIZE(hpux9_idle_loop_patched), 9,
                              HPUX9_RUNQ_COUNTS_PATCHED);
            } else if (insn == hpux11_idle_loop[2].insn) {
                gen_hpux_idle(ctx, env, hpux11_idle_loop,
                              ARRAY_SIZE(hpux11_idle_loop), 11, 0);
            } else if (insn == hpux1100_idle_loop[0].insn) {
                gen_hpux_idle(ctx, env, hpux1100_idle_loop,
                              ARRAY_SIZE(hpux1100_idle_loop), 1100, 0);
            } else if (insn == hpux64_idle_1111[0].insn) {
                gen_hpux_idle(ctx, env, hpux64_idle_1111,
                              ARRAY_SIZE(hpux64_idle_1111), 64, 0);
            } else if (insn == hpux64_idle_1123[0].insn) {
                gen_hpux_idle(ctx, env, hpux64_idle_1123,
                              ARRAY_SIZE(hpux64_idle_1123), 64, 0);
            } else if (insn == hpux64_idle_1131[0].insn) {
                gen_hpux_idle(ctx, env, hpux64_idle_1131,
                              ARRAY_SIZE(hpux64_idle_1131), 64, 0);
            }
        }
        if (ctx->hpux_x11_pace && ctx->base.num_insns == 1) {
            if (insn == hpux_x11_calibrate[0].insn) {
                /* the servers of 10.20 and of 9.05 with PHSS_8883 start alike */
                if (!gen_hpux_x11_pace(ctx, env, hpux_x11_calibrate,
                                       ARRAY_SIZE(hpux_x11_calibrate))) {
                    gen_hpux_x11_pace(ctx, env, hpux9_x11_calibrate_dld,
                                      ARRAY_SIZE(hpux9_x11_calibrate_dld));
                }
            } else if (insn == hpux9_x11_calibrate[0].insn) {
                gen_hpux_x11_pace(ctx, env, hpux9_x11_calibrate,
                                  ARRAY_SIZE(hpux9_x11_calibrate));
            } else if (insn == hpux11_x11_calibrate[0].insn) {
                gen_hpux_x11_pace(ctx, env, hpux11_x11_calibrate,
                                  ARRAY_SIZE(hpux11_x11_calibrate));
            } else if (insn == hpux11_x11_calibrate_1999[0].insn) {
                gen_hpux_x11_pace(ctx, env, hpux11_x11_calibrate_1999,
                                  ARRAY_SIZE(hpux11_x11_calibrate_1999));
            }
        }
#endif

        /*
         * Set up the IA queue for the next insn.
         * This will be overwritten by a branch.
         */
        ctx->iaq_n = NULL;
        memset(&ctx->iaq_j, 0, sizeof(ctx->iaq_j));
        ctx->psw_b_next = false;

        if (unlikely(ctx->null_cond.c == TCG_COND_ALWAYS)) {
            ctx->null_cond.c = TCG_COND_NEVER;
            ret = DISAS_NEXT;
        } else {
            ctx->insn = insn;
            if (!decode_insn(ctx, insn)) {
                gen_illegal(ctx);
            }
            ret = ctx->base.is_jmp;
            assert(ctx->null_lab == NULL);
#ifndef CONFIG_USER_ONLY
            if (ctx->hpux_idle && ret == DISAS_NEXT) {
                gen_hpux_bell(ctx, env, insn);
            }
#endif
        }

        if (ret != DISAS_NORETURN) {
            set_psw_xb(ctx, ctx->psw_b_next ? PSW_B : 0);
        }
    }

    /* If the TranslationBlock must end, do so. */
    ctx->base.pc_next += 4;
    if (ret != DISAS_NEXT) {
        return;
    }
    /* Note this also detects a priority change. */
    if (iaqe_variable(&ctx->iaq_b)
        || ctx->iaq_b.disp != ctx->iaq_f.disp + 4) {
        ctx->base.is_jmp = DISAS_IAQ_N_STALE;
        return;
    }

    /*
     * Advance the insn queue.
     * The only exit now is DISAS_TOO_MANY from the translator loop.
     */
    ctx->iaq_f.disp = ctx->iaq_b.disp;
    if (!ctx->iaq_n) {
        ctx->iaq_b.disp += 4;
        return;
    }
    /*
     * If IAQ_Next is variable in any way, we need to copy into the
     * IAQ_Back globals, in case the next insn raises an exception.
     */
    if (ctx->iaq_n->base) {
        copy_iaoq_entry(ctx, cpu_iaoq_b, ctx->iaq_n);
        ctx->iaq_b.base = cpu_iaoq_b;
        ctx->iaq_b.disp = 0;
    } else {
        ctx->iaq_b.disp = ctx->iaq_n->disp;
    }
    if (ctx->iaq_n->space) {
        tcg_gen_mov_i64(cpu_iasq_b, ctx->iaq_n->space);
        ctx->iaq_b.space = cpu_iasq_b;
    }
}

static void hppa_tr_tb_stop(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *ctx = container_of(dcbase, DisasContext, base);
    DisasJumpType is_jmp = ctx->base.is_jmp;
    /* Assume the insn queue has not been advanced. */
    DisasIAQE *f = &ctx->iaq_b;
    DisasIAQE *b = ctx->iaq_n;

    switch (is_jmp) {
    case DISAS_NORETURN:
        break;
    case DISAS_TOO_MANY:
        /* The insn queue has not been advanced. */
        f = &ctx->iaq_f;
        b = &ctx->iaq_b;
        /* FALLTHRU */
    case DISAS_IAQ_N_STALE:
        if (use_goto_tb(ctx, f, b)
            && (ctx->null_cond.c == TCG_COND_NEVER
                || ctx->null_cond.c == TCG_COND_ALWAYS)) {
            nullify_set(ctx, ctx->null_cond.c == TCG_COND_ALWAYS);
            gen_goto_tb(ctx, f, b);
            break;
        }
        /* FALLTHRU */
    case DISAS_IAQ_N_STALE_EXIT:
        install_iaq_entries(ctx, f, b);
        nullify_save(ctx);
        if (is_jmp == DISAS_IAQ_N_STALE_EXIT) {
            tcg_gen_exit_tb(NULL, 0);
            break;
        }
        /* FALLTHRU */
    case DISAS_IAQ_N_UPDATED:
        tcg_gen_lookup_and_goto_ptr();
        break;
    case DISAS_EXIT:
        tcg_gen_exit_tb(NULL, 0);
        break;
    default:
        g_assert_not_reached();
    }

    for (DisasDelayException *e = ctx->delay_excp_list; e ; e = e->next) {
        gen_set_label(e->lab);
        if (e->set_n >= 0) {
            tcg_gen_movi_i64(cpu_psw_n, e->set_n);
        }
        if (e->set_iir) {
            tcg_gen_st_i64(tcg_constant_i64(e->insn), tcg_env,
                           offsetof(CPUHPPAState, cr[CR_IIR]));
        }
        install_iaq_entries(ctx, &e->iaq_f, &e->iaq_b);
        gen_excp_1(e->excp);
    }
}

#ifdef CONFIG_USER_ONLY
static bool hppa_tr_disas_log(const DisasContextBase *dcbase,
                              CPUState *cs, FILE *logfile)
{
    vaddr pc = dcbase->pc_first;

    switch (pc) {
    case 0x00:
        fprintf(logfile, "IN:\n0x00000000:  (null)\n");
        return true;
    case 0xb0:
        fprintf(logfile, "IN:\n0x000000b0:  light-weight-syscall\n");
        return true;
    case 0xe0:
        fprintf(logfile, "IN:\n0x000000e0:  set-thread-pointer-syscall\n");
        return true;
    case 0x100:
        fprintf(logfile, "IN:\n0x00000100:  syscall\n");
        return true;
    }
    return false;
}
#endif

static const TranslatorOps hppa_tr_ops = {
    .init_disas_context = hppa_tr_init_disas_context,
    .tb_start           = hppa_tr_tb_start,
    .insn_start         = hppa_tr_insn_start,
    .translate_insn     = hppa_tr_translate_insn,
    .tb_stop            = hppa_tr_tb_stop,
#ifdef CONFIG_USER_ONLY
    .disas_log          = hppa_tr_disas_log,
#endif
};

void hppa_translate_code(CPUState *cs, TranslationBlock *tb,
                         int *max_insns, vaddr pc, void *host_pc)
{
    DisasContext ctx = { };
    translator_loop(cs, tb, max_insns, pc, host_pc, &hppa_tr_ops, &ctx.base,
                    TCG_TYPE_VA);
}
