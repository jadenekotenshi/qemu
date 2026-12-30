/*
 * QEMU Motorola 68k CPU
 *
 * Copyright (c) 2012 SUSE LINUX Products GmbH
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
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
 * License along with this library; if not, see
 * <http://www.gnu.org/licenses/lgpl-2.1.html>
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "accel/tcg/cpu-ops.h"
#include "fpu/softfloat.h"
#include "qapi/error.h"
#include "disas/capstone.h"
#ifndef CONFIG_USER_ONLY
#include "migration/vmstate.h"
#include "monitor/hmp.h"
#endif

#include "cpu.h"

static void m68k_cpu_set_pc(CPUState *cs, vaddr value)
{
    M68kCPU *cpu = M68K_CPU(cs);

    cpu->env.pc = value;
}

static vaddr m68k_cpu_get_pc(CPUState *cs)
{
    M68kCPU *cpu = M68K_CPU(cs);

    return cpu->env.pc;
}

static TCGTBCPUState m68k_get_tb_cpu_state(CPUState *cs)
{
    CPUM68KState *env = cpu_env(cs);
    uint32_t flags;

    flags = (env->macsr >> 4) & TB_FLAGS_MACSR;
    if (env->sr & SR_S) {
        flags |= TB_FLAGS_MSR_S;
        flags |= (env->sfc << (TB_FLAGS_SFC_S_BIT - 2)) & TB_FLAGS_SFC_S;
        flags |= (env->dfc << (TB_FLAGS_DFC_S_BIT - 2)) & TB_FLAGS_DFC_S;
    }
    if (M68K_SR_TRACE(env->sr) == M68K_SR_TRACE_ANY_INS) {
        flags |= TB_FLAGS_TRACE;
    }

    return (TCGTBCPUState){ .pc = env->pc, .flags = flags };
}

static void m68k_restore_state_to_opc(CPUState *cs,
                                      const TranslationBlock *tb,
                                      const uint64_t *data)
{
    M68kCPU *cpu = M68K_CPU(cs);
    int cc_op = data[1];

    cpu->env.pc = data[0];
    cpu->env.insn_ir = data[2];
    if (cc_op != CC_OP_DYNAMIC) {
        cpu->env.cc_op = cc_op;
    }
}

#ifndef CONFIG_USER_ONLY
static bool m68k_cpu_has_work(CPUState *cs)
{
    CPUM68KState *env = cpu_env(cs);

    /* after a double fault, only a reset starts the CPU again */
    if (env->g0.halted) {
        return false;
    }
    /* STOP goes on waiting while an interrupt is masked */
    return cpu_test_interrupt(cs, CPU_INTERRUPT_HARD) &&
           (env->pending_level == 7 ||
            env->pending_level > (env->sr & SR_I) >> SR_I_SHIFT);
}
#endif /* !CONFIG_USER_ONLY */

static int m68k_cpu_mmu_index(CPUState *cs, bool ifetch)
{
    return cpu_env(cs)->sr & SR_S ? MMU_KERNEL_IDX : MMU_USER_IDX;
}

static void m68k_set_feature(CPUM68KState *env, int feature)
{
    env->features |= BIT_ULL(feature);
}

static void m68k_unset_feature(CPUM68KState *env, int feature)
{
    env->features &= ~BIT_ULL(feature);
}

static void m68k_cpu_reset_hold(Object *obj, ResetType type)
{
    CPUState *cs = CPU(obj);
    M68kCPUClass *mcc = M68K_CPU_GET_CLASS(obj);
    CPUM68KState *env = cpu_env(cs);
    floatx80 nan;
    int i;

    if (mcc->parent_phases.hold) {
        mcc->parent_phases.hold(obj, type);
    }

    memset(env, 0, offsetof(CPUM68KState, end_reset_fields));
#ifdef CONFIG_USER_ONLY
    cpu_m68k_set_sr(env, 0);
#else
    cpu_m68k_set_sr(env, SR_S | SR_I);
#endif
    /*
     * M68000 FAMILY PROGRAMMER'S REFERENCE MANUAL
     * 3.4 FLOATING-POINT INSTRUCTION DETAILS
     * If either operand, but not both operands, of an operation is a
     * nonsignaling NaN, then that NaN is returned as the result. If both
     * operands are nonsignaling NaNs, then the destination operand
     * nonsignaling NaN is returned as the result.
     * If either operand to an operation is a signaling NaN (SNaN), then the
     * SNaN bit is set in the FPSR EXC byte. If the SNaN exception enable bit
     * is set in the FPCR ENABLE byte, then the exception is taken and the
     * destination is not modified. If the SNaN exception enable bit is not
     * set, setting the SNaN bit in the operand to a one converts the SNaN to
     * a nonsignaling NaN. The operation then continues as described in the
     * preceding paragraph for nonsignaling NaNs.
     */
    set_float_2nan_prop_rule(float_2nan_prop_ab, &env->fp_status);
    /* Default NaN: sign bit clear, all frac bits set */
    set_float_default_nan_pattern(0b01111111, &env->fp_status);
    /*
     * m68k-specific floatx80 behaviour:
     *  * default Infinity values have a zero Integer bit
     *  * input Infinities may have the Integer bit either 0 or 1
     *  * pseudo-denormals supported for input and output
     *  * don't raise Invalid for pseudo-NaN/pseudo-Inf/Unnormal
     *
     * With m68k, the explicit integer bit can be zero in the case of:
     * - zeros                (exp == 0, mantissa == 0)
     * - denormalized numbers (exp == 0, mantissa != 0)
     * - unnormalized numbers (exp != 0, exp < 0x7FFF)
     * - infinities           (exp == 0x7FFF, mantissa == 0)
     * - not-a-numbers        (exp == 0x7FFF, mantissa != 0)
     *
     * For infinities and NaNs, the explicit integer bit can be either one or
     * zero.
     *
     * The IEEE 754 standard does not define a zero integer bit. Such a number
     * is an unnormalized number. Hardware does not directly support
     * denormalized and unnormalized numbers, but implicitly supports them by
     * trapping them as unimplemented data types, allowing efficient conversion
     * in software.
     *
     * See "M68000 FAMILY PROGRAMMER’S REFERENCE MANUAL",
     *     "1.6 FLOATING-POINT DATA TYPES"
     *
     * Note though that QEMU's fp emulation does directly handle both
     * denormal and unnormal values, and does not trap to guest software.
     */
    set_floatx80_behaviour(floatx80_default_inf_int_bit_is_zero |
                           floatx80_pseudo_inf_valid |
                           floatx80_pseudo_nan_valid |
                           floatx80_unnormal_valid |
                           floatx80_pseudo_denormal_valid,
                           &env->fp_status);

    nan = floatx80_default_nan(&env->fp_status);
    for (i = 0; i < 8; i++) {
        env->fregs[i].d = nan;
    }
    cpu_m68k_set_fpcr(env, 0);
    env->fpsr = 0;

    /* TODO: We should set PC from the interrupt vector.  */
    env->pc = 0;
}

static void m68k_cpu_disas_set_info(const CPUState *cs, disassemble_info *info)
{
    CPUM68KState *env = cpu_env((CPUState *)cs);
    int cap_mode = 0;

    info->print_insn = print_insn_m68k;
    info->endian = BFD_ENDIAN_BIG;

    /*
     * Decode only the opcodes of this CPU's family. With all of them,
     * a 680x0's A-line traps (0xAxxx, Mac OS calls) show as ColdFire
     * MAC instructions.
     */
    if (m68k_feature(env, M68K_FEATURE_M68K)) {
        if (m68k_feature(env, M68K_FEATURE_M68060)) {
            info->mach = bfd_mach_m68060;
        } else if (m68k_feature(env, M68K_FEATURE_M68040)) {
            info->mach = bfd_mach_m68040;
        } else if (m68k_feature(env, M68K_FEATURE_M68030)) {
            info->mach = bfd_mach_m68030;
        } else if (m68k_feature(env, M68K_FEATURE_M68020)) {
            info->mach = bfd_mach_m68020;
        } else if (m68k_feature(env, M68K_FEATURE_M68010)) {
            info->mach = bfd_mach_m68010;
        } else {
            info->mach = bfd_mach_m68000;
        }
    } else if (m68k_feature(env, M68K_FEATURE_CF_EMAC_B)) {
        info->mach = 0;                 /* "any": every opcode */
    } else if (m68k_feature(env, M68K_FEATURE_CF_FPU)) {
        info->mach = bfd_mach_mcfv4e;
    } else if (m68k_feature(env, M68K_FEATURE_CF_EMAC)) {
        info->mach = bfd_mach_mcf528x;
    } else if (m68k_feature(env, M68K_FEATURE_CF_MAC)) {
        info->mach = bfd_mach_mcf5307;
    } else {
        info->mach = bfd_mach_mcf5200;
    }

    /* m68k support in capstone prior to v6 is unusably bad */
    if (CS_API_MAJOR < 6) {
        return;
    }

    info->cap_arch = CS_ARCH_M68K;
    info->cap_insn_unit = 2;

    if (m68k_feature(env, M68K_FEATURE_M68K)) {
        /*
         * m68k insns may have up to 11 words, and 5 words are common.
         * Choosing 12 bytes splits after 6 words and disassembly
         * uses no more than 2 lines.
         */
        info->cap_insn_split = 12;
        if (m68k_feature(env, M68K_FEATURE_M68060)) {
            cap_mode = CS_MODE_M68K_060;
        } else if (m68k_feature(env, M68K_FEATURE_M68040)) {
            cap_mode = CS_MODE_M68K_040;
        } else if (m68k_feature(env, M68K_FEATURE_M68030)) {
            cap_mode = CS_MODE_M68K_030;
        } else if (m68k_feature(env, M68K_FEATURE_M68020)) {
            cap_mode = CS_MODE_M68K_020;
        } else if (m68k_feature(env, M68K_FEATURE_M68010)) {
            cap_mode = CS_MODE_M68K_010;
        } else {
            cap_mode = CS_MODE_M68K_000;
        }
    } else {
        /* ColdFire insns may have up to 3 words. */
        info->cap_insn_split = 6;
        if (m68k_feature(env, M68K_FEATURE_CF_ISA_A)) {
            cap_mode |= CS_MODE_M68K_CF_ISA_A;
            cap_mode |= CS_MODE_M68K_CF_DIV;
        }
        if (m68k_feature(env, M68K_FEATURE_CF_ISA_B)) {
            cap_mode |= CS_MODE_M68K_CF_ISA_B;
        }
        if (m68k_feature(env, M68K_FEATURE_CF_ISA_APLUSC)) {
            cap_mode |= CS_MODE_M68K_CF_ISA_A_PLUS;
            cap_mode |= CS_MODE_M68K_CF_ISA_C;
        }
        if (m68k_feature(env, M68K_FEATURE_USP)) {
            cap_mode |= CS_MODE_M68K_CF_USP;
        }
        if (m68k_feature(env, M68K_FEATURE_CF_FPU)) {
            cap_mode |= CS_MODE_M68K_CF_FPU;
        }
        if (m68k_feature(env, M68K_FEATURE_CF_MAC)) {
            cap_mode |= CS_MODE_M68K_CF_MAC;
        }
        if (m68k_feature(env, M68K_FEATURE_CF_EMAC)) {
            cap_mode |= CS_MODE_M68K_CF_EMAC;
        }
        if (m68k_feature(env, M68K_FEATURE_CF_EMAC_B)) {
            cap_mode |= CS_MODE_M68K_CF_EMAC_B;
        }
    }
    info->cap_mode = cap_mode;
}

/* CPU models */

static ObjectClass *m68k_cpu_class_by_name(const char *cpu_model)
{
    ObjectClass *oc;
    char *typename;

    typename = g_strdup_printf(M68K_CPU_TYPE_NAME("%s"), cpu_model);
    oc = object_class_by_name(typename);
    g_free(typename);

    return oc;
}

static void m68k_cpu_instance_init(Object *obj)
{
#ifndef CONFIG_USER_ONLY
    M68kCPU *cpu = M68K_CPU(obj);

    qdev_init_gpio_out_named(DEVICE(obj), &cpu->reset_out, "reset-out", 1);
#endif
}

static void m5206_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68k_set_feature(env, M68K_FEATURE_CF_ISA_A);
    m68k_set_feature(env, M68K_FEATURE_MOVEFROMSR_PRIV);
}

/* Base feature set, including isns. for m68k family */
static void m68000_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68k_set_feature(env, M68K_FEATURE_M68K);
    m68k_set_feature(env, M68K_FEATURE_USP);
    m68k_set_feature(env, M68K_FEATURE_WORD_INDEX);
    m68k_set_feature(env, M68K_FEATURE_MOVEP);
}

/*
 * Adds BKPT, MOVE-from-SR *now priv instr, and MOVEC, MOVES, RTD,
 *      format+vector in exception frame.
 */
static void m68010_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68000_cpu_initfn(obj);
    m68k_set_feature(env, M68K_FEATURE_M68010);
    m68k_set_feature(env, M68K_FEATURE_RTD);
    m68k_set_feature(env, M68K_FEATURE_BKPT);
    m68k_set_feature(env, M68K_FEATURE_MOVEC);
    m68k_set_feature(env, M68K_FEATURE_MOVEFROMSR_PRIV);
    m68k_set_feature(env, M68K_FEATURE_EXCEPTION_FORMAT_VEC);
}

/*
 * Adds BFCHG, BFCLR, BFEXTS, BFEXTU, BFFFO, BFINS, BFSET, BFTST, CAS, CAS2,
 *      CHK2, CMP2, DIVSL, DIVUL, EXTB, LINKL, PACK, TRAPcc, UNPK.
 *
 * 68020/30 only:
 *      CALLM, cpBcc, cpDBcc, cpGEN, cpRESTORE, cpSAVE, cpScc, cpTRAPcc
 */
static void m68020_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68010_cpu_initfn(obj);
    m68k_unset_feature(env, M68K_FEATURE_M68010);
    m68k_set_feature(env, M68K_FEATURE_M68020);
    m68k_set_feature(env, M68K_FEATURE_QUAD_MULDIV);
    m68k_set_feature(env, M68K_FEATURE_BRAL);
    m68k_set_feature(env, M68K_FEATURE_BCCL);
    m68k_set_feature(env, M68K_FEATURE_BITFIELD);
    m68k_set_feature(env, M68K_FEATURE_EXT_FULL);
    m68k_set_feature(env, M68K_FEATURE_SCALED_INDEX);
    m68k_set_feature(env, M68K_FEATURE_LONG_MULDIV);
    m68k_set_feature(env, M68K_FEATURE_FPU);
    m68k_set_feature(env, M68K_FEATURE_CAS);
    m68k_set_feature(env, M68K_FEATURE_CHK2);
    m68k_set_feature(env, M68K_FEATURE_MSP);
    m68k_set_feature(env, M68K_FEATURE_UNALIGNED_DATA);
    m68k_set_feature(env, M68K_FEATURE_TRAPCC);
    m68k_set_feature(env, M68K_FEATURE_LINKL);
    /* with a 68881 or 68882 */
    m68k_set_feature(env, M68K_FEATURE_FPU_PACKED);
}

/*
 * Adds: PFLUSH (*5)
 * 68030 Only: PFLUSHA (*5), PLOAD (*5), PMOVE
 * 68030/40 Only: PTEST
 *
 * NOTES:
 *  5. Not valid on MC68EC030
 */
static void m68030_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68020_cpu_initfn(obj);
    m68k_unset_feature(env, M68K_FEATURE_M68020);
    m68k_set_feature(env, M68K_FEATURE_M68030);
}

/*
 * Adds: CINV, CPUSH
 * Adds all with Note *2: FABS, FSABS, FDABS, FADD, FSADD, FDADD, FBcc, FCMP,
 *                        FDBcc, FDIV, FSDIV, FDDIV, FMOVE, FSMOVE, FDMOVE,
 *                        FMOVEM, FMUL, FSMUL, FDMUL, FNEG, FSNEG, FDNEG, FNOP,
 *                        FRESTORE, FSAVE, FScc, FSQRT, FSSQRT, FDSQRT, FSUB,
 *                        FSSUB, FDSUB, FTRAPcc, FTST
 *
 * Adds with Notes *2, and *3: FACOS, FASIN, FATAN, FATANH, FCOS, FCOSH, FETOX,
 *                             FETOXM, FGETEXP, FGETMAN, FINT, FINTRZ, FLOG10,
 *                             FLOG2, FLOGN, FLOGNP1, FMOD, FMOVECR, FREM,
 *                             FSCALE, FSGLDIV, FSGLMUL, FSIN, FSINCOS, FSINH,
 *                             FTAN, FTANH, FTENTOX, FTWOTOX
 * NOTES:
 * 2. Not applicable to the MC68EC040, MC68LC040, MC68EC060, and MC68LC060.
 * 3. These are software-supported instructions on the MC68040 and MC68060.
 */
static void m68040_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68030_cpu_initfn(obj);
    m68k_unset_feature(env, M68K_FEATURE_M68030);
    m68k_set_feature(env, M68K_FEATURE_M68040);
    /* packed decimal traps to the FPSP, unless packed-decimal=on */
    m68k_unset_feature(env, M68K_FEATURE_FPU_PACKED);
}

/*
 * Adds: PLPA
 * Adds all with Note *2: CAS, CAS2, MULS, MULU, CHK2, CMP2, DIVS, DIVU
 * All Fxxxx instructions are as per m68040 with exception to; FMOVEM NOTE3
 *
 * Does NOT implement MOVEP
 *
 * NOTES:
 * 2. Not applicable to the MC68EC040, MC68LC040, MC68EC060, and MC68LC060.
 * 3. These are software-supported instructions on the MC68040 and MC68060.
 */
static void m68060_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68040_cpu_initfn(obj);
    m68k_unset_feature(env, M68K_FEATURE_M68040);
    m68k_set_feature(env, M68K_FEATURE_M68060);
    m68k_unset_feature(env, M68K_FEATURE_MOVEP);

    /* Implemented as a software feature */
    m68k_unset_feature(env, M68K_FEATURE_QUAD_MULDIV);
}

static void m5208_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68k_set_feature(env, M68K_FEATURE_CF_ISA_A);
    m68k_set_feature(env, M68K_FEATURE_CF_ISA_APLUSC);
    m68k_set_feature(env, M68K_FEATURE_BRAL);
    m68k_set_feature(env, M68K_FEATURE_CF_EMAC);
    m68k_set_feature(env, M68K_FEATURE_USP);
    m68k_set_feature(env, M68K_FEATURE_MOVEFROMSR_PRIV);
}

static void cfv4e_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68k_set_feature(env, M68K_FEATURE_CF_ISA_A);
    m68k_set_feature(env, M68K_FEATURE_CF_ISA_B);
    m68k_set_feature(env, M68K_FEATURE_BRAL);
    m68k_set_feature(env, M68K_FEATURE_CF_FPU);
    m68k_set_feature(env, M68K_FEATURE_CF_EMAC);
    m68k_set_feature(env, M68K_FEATURE_USP);
    m68k_set_feature(env, M68K_FEATURE_MOVEFROMSR_PRIV);
}

static void any_cpu_initfn(Object *obj)
{
    CPUM68KState *env = cpu_env(CPU(obj));

    m68k_set_feature(env, M68K_FEATURE_CF_ISA_A);
    m68k_set_feature(env, M68K_FEATURE_CF_ISA_B);
    m68k_set_feature(env, M68K_FEATURE_CF_ISA_APLUSC);
    m68k_set_feature(env, M68K_FEATURE_BRAL);
    m68k_set_feature(env, M68K_FEATURE_CF_FPU);
    /*
     * MAC and EMAC are mututally exclusive, so pick EMAC.
     * It's mostly backwards compatible.
     */
    m68k_set_feature(env, M68K_FEATURE_CF_EMAC);
    m68k_set_feature(env, M68K_FEATURE_CF_EMAC_B);
    m68k_set_feature(env, M68K_FEATURE_USP);
    m68k_set_feature(env, M68K_FEATURE_EXT_FULL);
    m68k_set_feature(env, M68K_FEATURE_WORD_INDEX);
    m68k_set_feature(env, M68K_FEATURE_MOVEFROMSR_PRIV);
}

static void m68k_cpu_realizefn(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    M68kCPU *cpu = M68K_CPU(dev);
    M68kCPUClass *mcc = M68K_CPU_GET_CLASS(dev);
    Error *local_err = NULL;

    if (cpu->packed_decimal == ON_OFF_AUTO_ON) {
        m68k_set_feature(&cpu->env, M68K_FEATURE_FPU_PACKED);
    } else if (cpu->packed_decimal == ON_OFF_AUTO_OFF) {
        m68k_unset_feature(&cpu->env, M68K_FEATURE_FPU_PACKED);
    }

    register_m68k_insns(&cpu->env);

    cpu_common_realize(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    m68k_cpu_init_gdb(cpu);

#ifndef CONFIG_USER_ONLY
    if (m68k_feature(&cpu->env, M68K_FEATURE_M68030)) {
        /* address space 1: the page of a cleared-DF cycle, see mmu030.c */
        m68k_mmu030_df_init(cpu);
        cpu_address_space_init(cs, 0, "cpu-memory", cs->memory);
        cpu_address_space_init(cs, 1, "cpu-df", cpu->df_mr);
    }
#endif

    cpu_reset(cs);
    qemu_init_vcpu(cs);

    mcc->parent_realize(dev, errp);
}

#if !defined(CONFIG_USER_ONLY)
static bool fpu_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_feature(&s->env, M68K_FEATURE_CF_FPU) ||
           m68k_feature(&s->env, M68K_FEATURE_FPU);
}

typedef struct m68k_FPReg_tmp {
    FPReg *parent;
    uint64_t tmp_mant;
    uint16_t tmp_exp;
} m68k_FPReg_tmp;

static void cpu_get_fp80(uint64_t *pmant, uint16_t *pexp, floatx80 f)
{
    CPU_LDoubleU temp;

    temp.d = f;
    *pmant = temp.l.lower;
    *pexp = temp.l.upper;
}

static floatx80 cpu_set_fp80(uint64_t mant, uint16_t upper)
{
    CPU_LDoubleU temp;

    temp.l.upper = upper;
    temp.l.lower = mant;
    return temp.d;
}

static int freg_pre_save(void *opaque)
{
    m68k_FPReg_tmp *tmp = opaque;

    cpu_get_fp80(&tmp->tmp_mant, &tmp->tmp_exp, tmp->parent->d);

    return 0;
}

static int freg_post_load(void *opaque, int version)
{
    m68k_FPReg_tmp *tmp = opaque;

    tmp->parent->d = cpu_set_fp80(tmp->tmp_mant, tmp->tmp_exp);

    return 0;
}

static const VMStateDescription vmstate_freg_tmp = {
    .name = "freg_tmp",
    .post_load = freg_post_load,
    .pre_save  = freg_pre_save,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(tmp_mant, m68k_FPReg_tmp),
        VMSTATE_UINT16(tmp_exp, m68k_FPReg_tmp),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_freg = {
    .name = "freg",
    .fields = (const VMStateField[]) {
        VMSTATE_WITH_TMP(FPReg, m68k_FPReg_tmp, vmstate_freg_tmp),
        VMSTATE_END_OF_LIST()
    }
};

static int fpu_pre_save(void *opaque)
{
    M68kCPU *s = opaque;

    s->env.fpsr = cpu_m68k_get_fpsr(&s->env);
    return 0;
}

static int fpu_post_load(void *opaque, int version)
{
    M68kCPU *s = opaque;

    cpu_m68k_set_fpsr(&s->env, s->env.fpsr);
    return 0;
}

const VMStateDescription vmmstate_fpu = {
    .name = "cpu/fpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = fpu_needed,
    .pre_save = fpu_pre_save,
    .post_load = fpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.fpcr, M68kCPU),
        VMSTATE_UINT32(env.fpsr, M68kCPU),
        VMSTATE_STRUCT_ARRAY(env.fregs, M68kCPU, 8, 0, vmstate_freg, FPReg),
        VMSTATE_STRUCT(env.fp_result, M68kCPU, 0, vmstate_freg, FPReg),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * The 68000's group 0 state: the frame being built, a halt after a double
 * fault, a level 7 edge not taken yet, and the opcode and last jump that
 * fault frames use. Only sent for the CPUs with group 0 frames, so the
 * other m68k machines' streams stay as they were.
 */
static bool m68000_g0_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_group0_frames(&s->env);
}

static const VMStateDescription vmstate_m68000_g0 = {
    .name = "cpu/68000_g0",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = m68000_g0_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(env.g0.ssw, M68kCPU),
        VMSTATE_UINT32(env.g0.addr, M68kCPU),
        VMSTATE_UINT16(env.g0.ir, M68kCPU),
        VMSTATE_UINT32(env.g0.pc, M68kCPU),
        VMSTATE_BOOL(env.g0.busy, M68kCPU),
        VMSTATE_BOOL(env.g0.halted, M68kCPU),
        VMSTATE_BOOL(env.nmi_pending, M68kCPU),
        VMSTATE_UINT16(env.insn_ir, M68kCPU),
        VMSTATE_UINT32(env.jump_pc, M68kCPU),
        VMSTATE_UINT32(env.jump_ir, M68kCPU),
        VMSTATE_UINT32(env.jump_target, M68kCPU),
        VMSTATE_UINT32(env.jump_push, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool m68k_nmi_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return s->nmi_edge && (s->env.nmi_pending || s->env.nmi_frame);
}

static const VMStateDescription vmstate_m68k_nmi = {
    .name = "cpu/nmi",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = m68k_nmi_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(env.nmi_pending, M68kCPU),
        VMSTATE_UINT32(env.nmi_frame, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool cf_spregs_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_feature(&s->env, M68K_FEATURE_CF_ISA_A);
}

const VMStateDescription vmstate_cf_spregs = {
    .name = "cpu/cf_spregs",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cf_spregs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.macc, M68kCPU, 4),
        VMSTATE_UINT32(env.macsr, M68kCPU),
        VMSTATE_UINT32(env.mac_mask, M68kCPU),
        VMSTATE_UINT32(env.rambar0, M68kCPU),
        VMSTATE_UINT32(env.mbar, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool cpu_68040_mmu_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_feature(&s->env, M68K_FEATURE_M68040);
}

const VMStateDescription vmstate_68040_mmu = {
    .name = "cpu/68040_mmu",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cpu_68040_mmu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.mmu.ar, M68kCPU),
        VMSTATE_UINT32(env.mmu.ssw, M68kCPU),
        VMSTATE_UINT16(env.mmu.tcr, M68kCPU),
        VMSTATE_UINT32(env.mmu.urp, M68kCPU),
        VMSTATE_UINT32(env.mmu.srp, M68kCPU),
        VMSTATE_BOOL(env.mmu.fault, M68kCPU),
        VMSTATE_UINT32_ARRAY(env.mmu.ttr, M68kCPU, 4),
        VMSTATE_UINT32(env.mmu.mmusr, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool cpu_68030_mmu_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_feature(&s->env, M68K_FEATURE_M68030);
}

static const VMStateDescription vmstate_68030_mmu = {
    .name = "cpu/68030_mmu",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cpu_68030_mmu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.mmu030.tc, M68kCPU),
        VMSTATE_UINT64(env.mmu030.crp, M68kCPU),
        VMSTATE_UINT64(env.mmu030.srp, M68kCPU),
        VMSTATE_UINT32_ARRAY(env.mmu030.tt, M68kCPU, 2),
        VMSTATE_UINT16(env.mmu030.mmusr, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

static bool cpu_68040_spregs_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_feature(&s->env, M68K_FEATURE_M68040);
}

const VMStateDescription vmstate_68040_spregs = {
    .name = "cpu/68040_spregs",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cpu_68040_spregs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.vbr, M68kCPU),
        VMSTATE_UINT32(env.cacr, M68kCPU),
        VMSTATE_UINT32(env.sfc, M68kCPU),
        VMSTATE_UINT32(env.dfc, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

/* The same registers of the 68010, 68020 and 68030, and the 68020's CAAR */
static bool cpu_68010_spregs_needed(void *opaque)
{
    M68kCPU *s = opaque;

    return m68k_feature(&s->env, M68K_FEATURE_MOVEC) &&
           !m68k_feature(&s->env, M68K_FEATURE_M68040);
}

static const VMStateDescription vmstate_68010_spregs = {
    .name = "cpu/68010_spregs",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cpu_68010_spregs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.vbr, M68kCPU),
        VMSTATE_UINT32(env.cacr, M68kCPU),
        VMSTATE_UINT32(env.sfc, M68kCPU),
        VMSTATE_UINT32(env.dfc, M68kCPU),
        VMSTATE_UINT32(env.mmu.ar, M68kCPU),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_m68k_cpu = {
    .name = "cpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(env.dregs, M68kCPU, 8),
        VMSTATE_UINT32_ARRAY(env.aregs, M68kCPU, 8),
        VMSTATE_UINT32(env.pc, M68kCPU),
        VMSTATE_UINT32(env.sr, M68kCPU),
        VMSTATE_INT32(env.current_sp, M68kCPU),
        VMSTATE_UINT32_ARRAY(env.sp, M68kCPU, 3),
        VMSTATE_UINT32(env.cc_op, M68kCPU),
        VMSTATE_UINT32(env.cc_x, M68kCPU),
        VMSTATE_UINT32(env.cc_n, M68kCPU),
        VMSTATE_UINT32(env.cc_v, M68kCPU),
        VMSTATE_UINT32(env.cc_c, M68kCPU),
        VMSTATE_UINT32(env.cc_z, M68kCPU),
        VMSTATE_INT32(env.pending_vector, M68kCPU),
        VMSTATE_INT32(env.pending_level, M68kCPU),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmmstate_fpu,
        &vmstate_cf_spregs,
        &vmstate_68040_mmu,
        &vmstate_68030_mmu,
        &vmstate_68040_spregs,
        &vmstate_68010_spregs,
        &vmstate_m68000_g0,
        &vmstate_m68k_nmi,
        NULL
    },
};

#ifdef CONFIG_HMP
static const MonitorDef m68k_monitor_defs[] = {
    { "ssp", offsetof(CPUM68KState, sp[0]) },
    { "usp", offsetof(CPUM68KState, sp[1]) },
    { "isp", offsetof(CPUM68KState, sp[2]) },
    { "sfc", offsetof(CPUM68KState, sfc) },
    { "dfc", offsetof(CPUM68KState, dfc) },
    { "urp", offsetof(CPUM68KState, mmu.urp) },
    { "srp", offsetof(CPUM68KState, mmu.srp) },
    { "dttr0", offsetof(CPUM68KState, mmu.ttr[M68K_DTTR0]) },
    { "dttr1", offsetof(CPUM68KState, mmu.ttr[M68K_DTTR1]) },
    { "ittr0", offsetof(CPUM68KState, mmu.ttr[M68K_ITTR0]) },
    { "ittr1", offsetof(CPUM68KState, mmu.ttr[M68K_ITTR1]) },
    { "mmusr", offsetof(CPUM68KState, mmu.mmusr) },
    { NULL },
};
#endif

#include "hw/core/sysemu-cpu-ops.h"

static int m68k_asidx_from_attrs(CPUState *cs, MemTxAttrs attrs)
{
    /* only the 68030's cleared-DF page has the attribute */
    return attrs.secure;
}

static const struct SysemuCPUOps m68k_sysemu_ops = {
    .asidx_from_attrs = m68k_asidx_from_attrs,
    .has_work = m68k_cpu_has_work,
    .translate_for_debug = m68k_cpu_translate_for_debug,
#ifdef CONFIG_HMP
    .monitor_defs = m68k_monitor_defs,
#endif
};
#endif /* !CONFIG_USER_ONLY */

static const TCGCPUOps m68k_tcg_ops = {
    /* MTTCG not yet supported: require strict ordering */
    .guest_default_memory_order = TCG_MO_ALL,
    .mttcg_supported = false,

    .initialize = m68k_tcg_init,
    .translate_code = m68k_translate_code,
    .get_tb_cpu_state = m68k_get_tb_cpu_state,
    .restore_state_to_opc = m68k_restore_state_to_opc,
    .mmu_index = m68k_cpu_mmu_index,

#ifndef CONFIG_USER_ONLY
    .tlb_fill = m68k_cpu_tlb_fill,
    .pointer_wrap = cpu_pointer_wrap_uint32,
    .cpu_exec_interrupt = m68k_cpu_exec_interrupt,
    .cpu_exec_reset = cpu_reset,
    .do_interrupt = m68k_cpu_do_interrupt,
    .do_transaction_failed = m68k_cpu_transaction_failed,
    .do_unaligned_access = m68k_cpu_do_unaligned_access,
#endif /* !CONFIG_USER_ONLY */
};

static const Property m68k_cpu_properties[] = {
    /*
     * on: FMOVE.P and F<op>.P are done by QEMU, as by a 68881 or 68882;
     * off: they trap as an unimplemented data type, for the guest's FPSP,
     * as on a 68040 or 68060; auto: as the CPU model does
     */
    DEFINE_PROP_ON_OFF_AUTO("packed-decimal", M68kCPU, packed_decimal,
                            ON_OFF_AUTO_AUTO),
};

static void m68k_cpu_class_init(ObjectClass *c, const void *data)
{
    M68kCPUClass *mcc = M68K_CPU_CLASS(c);
    CPUClass *cc = CPU_CLASS(c);
    DeviceClass *dc = DEVICE_CLASS(c);
    ResettableClass *rc = RESETTABLE_CLASS(c);

    device_class_set_parent_realize(dc, m68k_cpu_realizefn,
                                    &mcc->parent_realize);
    device_class_set_props(dc, m68k_cpu_properties);
    cc->max_as = 1;     /* 1: the 68030's page of a cleared-DF cycle */
    resettable_class_set_parent_phases(rc, NULL, m68k_cpu_reset_hold, NULL,
                                       &mcc->parent_phases);

    cc->class_by_name = m68k_cpu_class_by_name;
    cc->exception_name = m68k_exception_name;
    cc->dump_state = m68k_cpu_dump_state;
    cc->set_pc = m68k_cpu_set_pc;
    cc->get_pc = m68k_cpu_get_pc;
    cc->gdb_read_register = m68k_cpu_gdb_read_register;
    cc->gdb_write_register = m68k_cpu_gdb_write_register;
#if !defined(CONFIG_USER_ONLY)
    dc->vmsd = &vmstate_m68k_cpu;
    cc->sysemu_ops = &m68k_sysemu_ops;
#endif
    cc->disas_set_info = m68k_cpu_disas_set_info;

    cc->tcg_ops = &m68k_tcg_ops;
}

static void m68k_cpu_class_init_cf_core(ObjectClass *c, const void *data)
{
    CPUClass *cc = CPU_CLASS(c);

    cc->gdb_core_xml_file = "cf-core.xml";
}

#define DEFINE_M68K_CPU_TYPE_CF(model)               \
    {                                                \
        .name = M68K_CPU_TYPE_NAME(#model),          \
        .instance_init = model##_cpu_initfn,         \
        .parent = TYPE_M68K_CPU,                     \
        .class_init = m68k_cpu_class_init_cf_core    \
    }

static void m68k_cpu_class_init_m68k_core(ObjectClass *c, const void *data)
{
    CPUClass *cc = CPU_CLASS(c);

    cc->gdb_core_xml_file = "m68k-core.xml";
}

#define DEFINE_M68K_CPU_TYPE_M68K(model)             \
    {                                                \
        .name = M68K_CPU_TYPE_NAME(#model),          \
        .instance_init = model##_cpu_initfn,         \
        .parent = TYPE_M68K_CPU,                     \
        .class_init = m68k_cpu_class_init_m68k_core  \
    }

static const TypeInfo m68k_cpus_type_infos[] = {
    { /* base class should be registered first */
        .name = TYPE_M68K_CPU,
        .parent = TYPE_CPU,
        .instance_init = m68k_cpu_instance_init,
        .instance_size = sizeof(M68kCPU),
        .instance_align = __alignof(M68kCPU),
        .abstract = true,
        .class_size = sizeof(M68kCPUClass),
        .class_init = m68k_cpu_class_init,
    },
    DEFINE_M68K_CPU_TYPE_M68K(m68000),
    DEFINE_M68K_CPU_TYPE_M68K(m68010),
    DEFINE_M68K_CPU_TYPE_M68K(m68020),
    DEFINE_M68K_CPU_TYPE_M68K(m68030),
    DEFINE_M68K_CPU_TYPE_M68K(m68040),
    DEFINE_M68K_CPU_TYPE_M68K(m68060),
    DEFINE_M68K_CPU_TYPE_CF(m5206),
    DEFINE_M68K_CPU_TYPE_CF(m5208),
    DEFINE_M68K_CPU_TYPE_CF(cfv4e),
    DEFINE_M68K_CPU_TYPE_CF(any),
};

DEFINE_TYPES(m68k_cpus_type_infos)
