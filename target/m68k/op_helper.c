/*
 *  M68K helper routines
 *
 *  Copyright (c) 2007 CodeSourcery
 *  Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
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
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/cpu-loop.h"
#include "semihosting/semihost.h"
#include "qemu/plugin.h"

#if !defined(CONFIG_USER_ONLY)

static void cf_rte(CPUM68KState *env)
{
    uint32_t sp;
    uint32_t fmt;

    sp = env->aregs[7];
    fmt = cpu_ldl_be_mmuidx_ra(env, sp, MMU_KERNEL_IDX, 0);
    env->pc = cpu_ldl_be_mmuidx_ra(env, sp + 4, MMU_KERNEL_IDX, 0);
    sp |= (fmt >> 28) & 3;
    env->aregs[7] = sp + 8;

    cpu_m68k_set_sr(env, fmt);
}

/*
 * The 68010's bus and address error frame, format $8: 29 words.  A real
 * 68010 dumps its internal state into the last 16 words (their layout is
 * not documented, only that the first one has the version of the chip in
 * it), and RTE goes on in the middle of the instruction, with the bus cycle
 * that failed.  We start the instruction again.  Its address goes into the
 * internal words, because the PC in the frame is not that address: it is
 * the address of a word that the CPU has prefetched, which is why fault
 * handlers look at the instruction at PC - 2, and some change the PC by 2.
 */
#define M68010_BERR_FRAME       0x3a
#define M68010_FRAME_SSW        0x08
#define M68010_FRAME_ADDR       0x0a
#define M68010_FRAME_IIB        0x18    /* instruction input buffer */
#define M68010_FRAME_VERSION    0x1a
#define M68010_FRAME_RESTART    0x1c

#define M68010_VERSION          0x4c45

/* the special status word */
#define M68010_SSW_RR           0x8000  /* the handler did the bus cycle */
#define M68010_SSW_IF           0x2000  /* instruction fetch */
#define M68010_SSW_DF           0x1000  /* data fetch */
#define M68010_SSW_HB           0x0400  /* high byte */
#define M68010_SSW_BY           0x0200  /* byte transfer */
#define M68010_SSW_RW           0x0100  /* read */

/* Where RTE goes with a format $8 frame; SP points after its format word */
static uint32_t m68010_rte_restart(CPUM68KState *env, uint32_t sp, int idx,
                                   uint32_t pc)
{
    uint32_t frame = sp - 8;

    if (cpu_lduw_be_mmuidx_ra(env, frame + M68010_FRAME_SSW, idx, 0) &
        M68010_SSW_RR) {
        qemu_log_mask(LOG_UNIMP, "m68k: 68010 RTE without a rerun of the bus "
                      "cycle, at %08x\n", pc);
    }
    if (cpu_lduw_be_mmuidx_ra(env, frame + M68010_FRAME_VERSION, idx, 0) !=
        M68010_VERSION) {
        qemu_log_mask(LOG_GUEST_ERROR, "m68k: 68010 RTE with a changed "
                      "format $8 frame, at %08x\n", pc);
        return pc;
    }
    return cpu_ldl_be_mmuidx_ra(env, frame + M68010_FRAME_RESTART, idx, 0);
}

/* The level 7 handler is done, or lets the next level 7 interrupt in */
static void m68k_nmi_end(CPUM68KState *env)
{
    M68kCPU *cpu = env_archcpu(env);

    env->nmi_frame = 0;
    if (cpu->nmi_done) {
        BQL_LOCK_GUARD();
        cpu->nmi_done(cpu->nmi_done_opaque);
    }
}

static void m68k_rte(CPUM68KState *env)
{
    uint32_t sp;
    uint16_t fmt;
    uint16_t sr;
    uint32_t rte_pc = env->pc;
    int idx = MMU_KERNEL_IDX;
    bool nmi_done;

    if (m68k_feature(env, M68K_FEATURE_M68030)) {
        m68k_mmu030_df_flush(env);
    }
    sp = env->aregs[7];
    nmi_done = env->nmi_frame && env->nmi_frame == sp;
throwaway:
    sr = cpu_lduw_be_mmuidx_ra(env, sp, idx, 0);
    sp += 2;
    env->pc = cpu_ldl_be_mmuidx_ra(env, sp, idx, 0);
    sp += 4;
    if (m68k_feature(env, M68K_FEATURE_EXCEPTION_FORMAT_VEC)) {
        /*  all except 68000 */
        fmt = cpu_lduw_be_mmuidx_ra(env, sp, idx, 0);
        sp += 2;
        switch (fmt >> 12) {
        case 0:
            break;
        case 1:
            /*
             * Throwaway frame: the new SR picks the stack the second
             * frame comes from.  With S clear that is the user stack,
             * which ASV's sigreturn uses to return to user mode.
             */
            env->aregs[7] = sp;
            cpu_m68k_set_sr(env, sr);
            sp = env->aregs[7];
            idx = (env->sr & SR_S) ? MMU_KERNEL_IDX : MMU_USER_IDX;
            goto throwaway;
        case 2:
        case 3:
            sp += 4;
            break;
        case 4:
            sp += 8;
            break;
        case 7:
            sp += 52;
            break;
        case 8:     /* 68010 bus and address errors */
            env->pc = m68010_rte_restart(env, sp, idx, env->pc);
            sp += M68010_BERR_FRAME - 8;
            break;
        case 0xa:   /* 68020/68030 short bus cycle fault */
            sp += 24;
            break;
        case 0xb:   /* 68020/68030 long bus cycle fault */
            if (m68k_feature(env, M68K_FEATURE_M68030)) {
                /* SSW, fault address, data input buffer */
                m68k_mmu030_df_rte(env,
                                   cpu_lduw_be_mmuidx_ra(env, sp + 2, idx, 0),
                                   cpu_ldl_be_mmuidx_ra(env, sp + 8, idx, 0),
                                   cpu_ldl_be_mmuidx_ra(env, sp + 0x24, idx,
                                                        0));
            }
            sp += 84;
            break;
        }
    }
    env->aregs[7] = sp;
    cpu_m68k_set_sr(env, sr);
    if (nmi_done) {
        m68k_nmi_end(env);
    }
    if (m68k_group0_frames(env)) {
        /* For a bus error on the fetch at the PC it returns to */
        env->jump_pc = rte_pc + 2;
        env->jump_ir = 0x4e73;
        env->jump_target = env->pc;
        env->jump_push = 0;
    }
}

#endif /* !CONFIG_USER_ONLY */

void HELPER(set_sr)(CPUM68KState *env, uint32_t val)
{
    cpu_m68k_set_sr(env, val);
#ifndef CONFIG_USER_ONLY
    if (env->nmi_frame && ((val & SR_I) >> SR_I_SHIFT) < 7) {
        m68k_nmi_end(env);
    }
#endif
}

const char *m68k_exception_name(int excp)
{
    static const char * const excp_names[] = {
        [EXCP_ACCESS]           = "Access Fault",
        [EXCP_ADDRESS]          = "Address Error",
        [EXCP_ILLEGAL]          = "Illegal Instruction",
        [EXCP_DIV0]             = "Divide by Zero",
        [EXCP_CHK]              = "CHK/CHK2",
        [EXCP_TRAPCC]           = "FTRAPcc, TRAPcc, TRAPV",
        [EXCP_PRIVILEGE]        = "Privilege Violation",
        [EXCP_TRACE]            = "Trace",
        [EXCP_LINEA]            = "A-Line",
        [EXCP_LINEF]            = "F-Line",
        [EXCP_DEBEGBP]          = "Copro Protocol Violation", /* 68020/030 only */
        [EXCP_FORMAT]           = "Format Error",
        [EXCP_UNINITIALIZED]    = "Uninitialized Interrupt",
        [EXCP_SPURIOUS]         = "Spurious Interrupt",
        [EXCP_INT_LEVEL_1]      = "Level 1 Interrupt",
        [EXCP_INT_LEVEL_1 + 1]  = "Level 2 Interrupt",
        [EXCP_INT_LEVEL_1 + 2]  = "Level 3 Interrupt",
        [EXCP_INT_LEVEL_1 + 3]  = "Level 4 Interrupt",
        [EXCP_INT_LEVEL_1 + 4]  = "Level 5 Interrupt",
        [EXCP_INT_LEVEL_1 + 5]  = "Level 6 Interrupt",
        [EXCP_INT_LEVEL_1 + 6]  = "Level 7 Interrupt",
        [EXCP_TRAP0]            = "TRAP #0",
        [EXCP_TRAP0 + 1]        = "TRAP #1",
        [EXCP_TRAP0 + 2]        = "TRAP #2",
        [EXCP_TRAP0 + 3]        = "TRAP #3",
        [EXCP_TRAP0 + 4]        = "TRAP #4",
        [EXCP_TRAP0 + 5]        = "TRAP #5",
        [EXCP_TRAP0 + 6]        = "TRAP #6",
        [EXCP_TRAP0 + 7]        = "TRAP #7",
        [EXCP_TRAP0 + 8]        = "TRAP #8",
        [EXCP_TRAP0 + 9]        = "TRAP #9",
        [EXCP_TRAP0 + 10]       = "TRAP #10",
        [EXCP_TRAP0 + 11]       = "TRAP #11",
        [EXCP_TRAP0 + 12]       = "TRAP #12",
        [EXCP_TRAP0 + 13]       = "TRAP #13",
        [EXCP_TRAP0 + 14]       = "TRAP #14",
        [EXCP_TRAP0 + 15]       = "TRAP #15",
        [EXCP_FP_BSUN]          = "FP Branch/Set on unordered condition",
        [EXCP_FP_INEX]          = "FP Inexact Result",
        [EXCP_FP_DZ]            = "FP Divide by Zero",
        [EXCP_FP_UNFL]          = "FP Underflow",
        [EXCP_FP_OPERR]         = "FP Operand Error",
        [EXCP_FP_OVFL]          = "FP Overflow",
        [EXCP_FP_SNAN]          = "FP Signaling NAN",
        [EXCP_FP_UNIMP]         = "FP Unimplemented Data Type",
        [EXCP_MMU_CONF]         = "MMU Configuration Error", /* 68030/68851 only */
        [EXCP_MMU_ILLEGAL]      = "MMU Illegal Operation", /* 68851 only */
        [EXCP_MMU_ACCESS]       = "MMU Access Level Violation", /* 68851 only */
    };

    if (excp >= 64 && excp <= 255) {
        return "User Defined Vector";
    }
    return STR_ARRAY_ELEM_OR_NULL(excp_names, excp) ?: "Unassigned";
}

#ifndef CONFIG_USER_ONLY

static void do_plugin_vcpu_interrupt_cb(CPUState *cs, uint64_t from)
{
    switch (cs->exception_index) {
    case EXCP_SPURIOUS ... EXCP_INT_LEVEL_7:
        qemu_plugin_vcpu_interrupt_cb(cs, from);
        break;
    case EXCP_SEMIHOSTING:
        qemu_plugin_vcpu_hostcall_cb(cs, from);
        break;
    default:
        qemu_plugin_vcpu_exception_cb(cs, from);
        break;
    }
}

static void cf_interrupt_all(CPUM68KState *env, int is_hw)
{
    CPUState *cs = env_cpu(env);
    uint32_t sp;
    uint32_t sr;
    uint32_t fmt;
    uint32_t retaddr;
    uint32_t vector;

    fmt = 0;
    retaddr = env->pc;

    if (!is_hw) {
        switch (cs->exception_index) {
        case EXCP_RTE:
            /* Return from an exception.  */
            cf_rte(env);
            return;
        case EXCP_SEMIHOSTING:
            do_m68k_semihosting(env, env->dregs[0]);
            qemu_plugin_vcpu_hostcall_cb(cs, retaddr);
            return;
        }
    }

    vector = cs->exception_index << 2;

    sr = env->sr | cpu_m68k_get_ccr(env);
    if (qemu_loglevel_mask(CPU_LOG_INT)) {
        static int count;
        qemu_log("INT %6d: %s(%#x) pc=%08x sp=%08x sr=%04x\n",
                 ++count, m68k_exception_name(cs->exception_index),
                 vector, env->pc, env->aregs[7], sr);
    }

    fmt |= 0x40000000;
    fmt |= vector << 16;
    fmt |= sr;

    env->sr |= SR_S;
    if (is_hw) {
        env->sr = (env->sr & ~SR_I) | (env->pending_level << SR_I_SHIFT);
        env->sr &= ~SR_M;
    }
    m68k_switch_sp(env);
    sp = env->aregs[7];
    fmt |= (sp & 3) << 28;

    /* ??? This could cause MMU faults.  */
    sp &= ~3;
    sp -= 4;
    cpu_stl_be_mmuidx_ra(env, sp, retaddr, MMU_KERNEL_IDX, 0);
    sp -= 4;
    cpu_stl_be_mmuidx_ra(env, sp, fmt, MMU_KERNEL_IDX, 0);
    env->aregs[7] = sp;
    /* Jump to vector.  */
    env->pc = cpu_ldl_be_mmuidx_ra(env, env->vbr + vector, MMU_KERNEL_IDX, 0);

    do_plugin_vcpu_interrupt_cb(cs, retaddr);
}

static inline void do_stack_frame(CPUM68KState *env, uint32_t *sp,
                                  uint16_t format, uint16_t sr,
                                  uint32_t addr, uint32_t retaddr)
{
    if (m68k_feature(env, M68K_FEATURE_EXCEPTION_FORMAT_VEC)) {
        /*  all except 68000 */
        CPUState *cs = env_cpu(env);

        if (format == 2 && m68k_feature(env, M68K_FEATURE_M68010)) {
            /* the 68010 has only the formats 0 and 8 */
            format = 0;
        }
        switch (format) {
        case 4:
            *sp -= 4;
            cpu_stl_be_mmuidx_ra(env, *sp, env->pc, MMU_KERNEL_IDX, 0);
            *sp -= 4;
            cpu_stl_be_mmuidx_ra(env, *sp, addr, MMU_KERNEL_IDX, 0);
            break;
        case 3:
        case 2:
            *sp -= 4;
            cpu_stl_be_mmuidx_ra(env, *sp, addr, MMU_KERNEL_IDX, 0);
            break;
        }
        *sp -= 2;
        cpu_stw_be_mmuidx_ra(env, *sp,
                             (format << 12) + (cs->exception_index << 2),
                             MMU_KERNEL_IDX, 0);
    }
    *sp -= 4;
    cpu_stl_be_mmuidx_ra(env, *sp, retaddr, MMU_KERNEL_IDX, 0);
    *sp -= 2;
    cpu_stw_be_mmuidx_ra(env, *sp, sr, MMU_KERNEL_IDX, 0);
}

/* See M68010_BERR_FRAME; env->pc is the instruction that failed */
static void m68010_push_berr_frame(CPUM68KState *env, uint32_t *sp,
                                   uint16_t sr)
{
    uint32_t frame = *sp - M68010_BERR_FRAME;

    for (int i = M68010_FRAME_SSW; i < M68010_BERR_FRAME; i += 2) {
        cpu_stw_be_mmuidx_ra(env, frame + i, 0, MMU_KERNEL_IDX, 0);
    }
    cpu_stw_be_mmuidx_ra(env, frame + M68010_FRAME_SSW, env->g0.ssw,
                         MMU_KERNEL_IDX, 0);
    cpu_stl_be_mmuidx_ra(env, frame + M68010_FRAME_ADDR, env->g0.addr,
                         MMU_KERNEL_IDX, 0);
    cpu_stw_be_mmuidx_ra(env, frame + M68010_FRAME_IIB, env->g0.ir,
                         MMU_KERNEL_IDX, 0);
    cpu_stw_be_mmuidx_ra(env, frame + M68010_FRAME_VERSION, M68010_VERSION,
                         MMU_KERNEL_IDX, 0);
    cpu_stl_be_mmuidx_ra(env, frame + M68010_FRAME_RESTART, env->pc,
                         MMU_KERNEL_IDX, 0);
    *sp = frame + 8;
    do_stack_frame(env, sp, 8, sr, 0, env->g0.pc);
}

static void m68k_interrupt_all(CPUM68KState *env, int is_hw)
{
    CPUState *cs = env_cpu(env);
    uint32_t sp;
    uint32_t vector;
    uint16_t sr, oldsr;
    uint64_t last_pc = env->pc;

    if (!is_hw) {
        M68kCPU *cpu = env_archcpu(env);

        switch (cs->exception_index) {
        case EXCP_RTE:
            /* Return from an exception.  */
            m68k_rte(env);
            return;
        }
        if (cpu->exc_hook &&
            cpu->exc_hook(cpu->exc_hook_opaque, env, cs->exception_index)) {
            return;
        }
    }

    vector = cs->exception_index << 2;

    sr = env->sr | cpu_m68k_get_ccr(env);
    if (qemu_loglevel_mask(CPU_LOG_INT)) {
        static int count;
        qemu_log("INT %6d: %s(%#x) pc=%08x sp=%08x sr=%04x\n",
                 ++count, m68k_exception_name(cs->exception_index),
                 vector, env->pc, env->aregs[7], sr);
    }

    /*
     * MC68040UM/AD,  chapter 9.3.10
     */

    /* "the processor first make an internal copy" */
    oldsr = sr;
    /* "set the mode to supervisor" */
    sr |= SR_S;
    /* "suppress tracing" */
    sr &= ~SR_T;
    /* "sets the processor interrupt mask" */
    if (is_hw) {
        /* only the mask: env->sr still has the trace bits cleared above */
        sr = (sr & ~SR_I) | (env->pending_level << SR_I_SHIFT);
    }
    cpu_m68k_set_sr(env, sr);
    sp = env->aregs[7];

    if (!m68k_feature(env, M68K_FEATURE_UNALIGNED_DATA)) {
        sp &= ~1;
    }

    if ((cs->exception_index == EXCP_ACCESS ||
         cs->exception_index == EXCP_ADDRESS) && m68k_group0_frames(env)) {
        /*
         * The 68000's group 0 frame, from the top of the stack: the
         * access type word, the access address, the instruction
         * register, SR and PC.  A bus error while pushing it halts the
         * CPU (see m68000_raise_group0).
         */
        env->g0.busy = true;
        if (m68k_feature(env, M68K_FEATURE_M68010)) {
            m68010_push_berr_frame(env, &sp, oldsr);
        } else {
            sp -= 4;
            cpu_stl_be_mmuidx_ra(env, sp, env->g0.pc, MMU_KERNEL_IDX, 0);
            sp -= 2;
            cpu_stw_be_mmuidx_ra(env, sp, oldsr, MMU_KERNEL_IDX, 0);
            sp -= 2;
            cpu_stw_be_mmuidx_ra(env, sp, env->g0.ir, MMU_KERNEL_IDX, 0);
            sp -= 4;
            cpu_stl_be_mmuidx_ra(env, sp, env->g0.addr, MMU_KERNEL_IDX, 0);
            sp -= 2;
            cpu_stw_be_mmuidx_ra(env, sp, env->g0.ssw, MMU_KERNEL_IDX, 0);
        }
        env->aregs[7] = sp;
        env->pc = cpu_ldl_be_mmuidx_ra(env, env->vbr + vector,
                                       MMU_KERNEL_IDX, 0);
        env->g0.busy = false;
        if (env->pc & 1) {
            /*
             * The fetch of the handler is still part of the exception: at
             * an odd address it is a double fault.  The Lisa OS reboots
             * this way, with -1 in the address error vector.
             */
            m68000_halt(cs, env->pc);
            return;
        }
        if (qemu_loglevel_mask(CPU_LOG_INT)) {
            qemu_log("            "
                     "ssw:  %04x addr: %08x ir:   %04x pc: %08x\n",
                     env->g0.ssw, env->g0.addr, env->g0.ir, env->g0.pc);
        }
        do_plugin_vcpu_interrupt_cb(cs, last_pc);
        return;
    }

    switch (cs->exception_index) {
    case EXCP_ACCESS:
        if (env->mmu.fault) {
            /*
             * A bus error while pushing the bus error frame: a real
             * 68030/68040 halts until a reset.  Do the same, so that a
             * crashing guest program does not end the whole emulator.
             */
            env->mmu.fault = false;
            warn_report("m68k: double bus fault at 0x%08x, CPU halted "
                        "until a reset", env->mmu.ar);
            m68000_halt(cs, env->mmu.ar);
            /* leave the execution loop now, not at the next fault */
            cpu_interrupt(cs, CPU_INTERRUPT_HALT);
            return;
        }
        if (m68k_feature(env, M68K_FEATURE_M68020) ||
            m68k_feature(env, M68K_FEATURE_M68030)) {
            /*
             * 68020/68030 long bus cycle fault frame (format $B). The
             * instruction is restarted on RTE, so only the special status
             * word, the fault address and the stage B address matter.
             */
            env->mmu.fault = true;
            sp -= 0x5c - 8;
            for (int i = 0; i < 0x5c - 8; i += 2) {
                cpu_stw_be_mmuidx_ra(env, sp + i, 0, MMU_KERNEL_IDX, 0);
            }
            cpu_stw_be_mmuidx_ra(env, sp + 0x0a - 8, env->mmu.ssw,
                                 MMU_KERNEL_IDX, 0);
            cpu_stl_be_mmuidx_ra(env, sp + 0x10 - 8, env->mmu.ar,
                                 MMU_KERNEL_IDX, 0);
            cpu_stl_be_mmuidx_ra(env, sp + 0x24 - 8, env->mmu.ar,
                                 MMU_KERNEL_IDX, 0);
            do_stack_frame(env, &sp, 0xb, oldsr, 0, env->pc);
            env->mmu.fault = false;
            break;
        }
        env->mmu.fault = true;
        /* push data 3 */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* push data 2 */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* push data 1 */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 1 / push data 0 */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 1 address */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 2 data */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 2 address */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 3 data */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 3 address */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, env->mmu.ar, MMU_KERNEL_IDX, 0);
        /* fault address */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, env->mmu.ar, MMU_KERNEL_IDX, 0);
        /* write back 1 status */
        sp -= 2;
        cpu_stw_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 2 status */
        sp -= 2;
        cpu_stw_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* write back 3 status */
        sp -= 2;
        cpu_stw_be_mmuidx_ra(env, sp, 0, MMU_KERNEL_IDX, 0);
        /* special status word */
        sp -= 2;
        cpu_stw_be_mmuidx_ra(env, sp, env->mmu.ssw, MMU_KERNEL_IDX, 0);
        /* effective address */
        sp -= 4;
        cpu_stl_be_mmuidx_ra(env, sp, env->mmu.ar, MMU_KERNEL_IDX, 0);

        do_stack_frame(env, &sp, 7, oldsr, 0, env->pc);
        env->mmu.fault = false;
        if (qemu_loglevel_mask(CPU_LOG_INT)) {
            qemu_log("            "
                     "ssw:  %08x ea:   %08x sfc:  %d    dfc: %d\n",
                     env->mmu.ssw, env->mmu.ar, env->sfc, env->dfc);
        }
        break;

    case EXCP_ILLEGAL:
        do_stack_frame(env, &sp, 0, oldsr, 0, env->pc);
        break;

    case EXCP_ADDRESS:
        do_stack_frame(env, &sp, 2, oldsr, 0, env->pc);
        break;

    case EXCP_CHK:
    case EXCP_DIV0:
    case EXCP_TRACE:
    case EXCP_TRAPCC:
    case EXCP_MMU_CONF:     /* the 68030's, after a PMOVE to TC */
        do_stack_frame(env, &sp, 2, oldsr, env->mmu.ar, env->pc);
        break;

    case EXCP_SPURIOUS ... EXCP_INT_LEVEL_7:
        if (is_hw && (oldsr & SR_M)) {
            do_stack_frame(env, &sp, 0, oldsr, 0, env->pc);
            oldsr = sr;
            env->aregs[7] = sp;
            cpu_m68k_set_sr(env, sr & ~SR_M);
            sp = env->aregs[7];
            if (!m68k_feature(env, M68K_FEATURE_UNALIGNED_DATA)) {
                sp &= ~1;
            }
            do_stack_frame(env, &sp, 1, oldsr, 0, env->pc);
            break;
        }
        /* fall through */

    default:
        do_stack_frame(env, &sp, 0, oldsr, 0, env->pc);
        break;
    }

    env->aregs[7] = sp;
    /* Jump to vector.  */
    env->pc = cpu_ldl_be_mmuidx_ra(env, env->vbr + vector, MMU_KERNEL_IDX, 0);

    do_plugin_vcpu_interrupt_cb(cs, last_pc);
}

static void do_interrupt_all(CPUM68KState *env, int is_hw)
{
    if (m68k_feature(env, M68K_FEATURE_M68030)) {
        m68k_mmu030_df_flush(env);
    }
    if (m68k_feature(env, M68K_FEATURE_M68K)) {
        m68k_interrupt_all(env, is_hw);
        return;
    }
    cf_interrupt_all(env, is_hw);
}

void m68k_cpu_do_interrupt(CPUState *cs)
{
    do_interrupt_all(cpu_env(cs), 0);
}

static inline void do_interrupt_m68k_hardirq(CPUM68KState *env)
{
    do_interrupt_all(env, 1);
}

/*
 * Raise a bus error (EXCP_ACCESS) or an address error (EXCP_ADDRESS) on a
 * 68000, with its 7-word group 0 frame, or on a 68010, with its format $8
 * frame (see M68010_BERR_FRAME).
 *
 * The PC in the frame is what the operating systems' fault handlers
 * expect when they restart an instruction: the Lisa OS (EXCEPASM) and
 * UniPlus (backup() in machdep.c) back it up by 2 to restart a TST stack
 * probe, so a data fault pushes the address of the instruction plus 2.
 * A fault on the fetch at the target of a jump pushes what the jump
 * recorded (see gen_record_jump): the return address for JSR and BSR,
 * which have not pushed it yet on a 68000, and the jump plus 2 for the
 * others.
 */
/* A double fault: the 68000 stops until it is reset */
void m68000_halt(CPUState *cs, vaddr addr)
{
    M68kCPU *cpu = M68K_CPU(cs);

    qemu_log_mask(LOG_GUEST_ERROR,
                  "m68k: double bus fault at %08" VADDR_PRIx
                  ", CPU halted\n", addr);
    cpu->env.g0.halted = true;
    cs->halted = 1;
    if (cpu->board_halt) {
        cpu->board_halt(cpu->board_halt_opaque);
    }
}

G_NORETURN void m68000_raise_group0(CPUM68KState *env, int excp, vaddr addr,
                                    unsigned size, MMUAccessType access_type,
                                    int mmu_idx, uintptr_t retaddr)
{
    CPUState *cs = env_cpu(env);
    bool super = mmu_idx == MMU_KERNEL_IDX;
    uint16_t ssw;

    if (env->g0.busy) {
        /* A bus or address error while pushing one: the 68000 halts. */
        m68000_halt(cs, addr);
        cs->exception_index = EXCP_HLT;
        cpu_loop_exit(cs);
    }

    if (retaddr) {
        cpu_restore_state(cs, retaddr);
    }

    if (m68k_feature(env, M68K_FEATURE_M68010)) {
        /* Jumps are complete when the fetch at their target fails. */
        if (access_type == MMU_INST_FETCH) {
            ssw = M68010_SSW_IF | M68010_SSW_RW | (super ? 6 : 2);
            env->g0.pc = env->pc;
            env->g0.ir = 0;
        } else {
            ssw = super ? 5 : 1;
            if (access_type == MMU_DATA_LOAD) {
                ssw |= M68010_SSW_DF | M68010_SSW_RW;
            }
            if (size == 1) {
                ssw |= M68010_SSW_BY | (addr & 1 ? 0 : M68010_SSW_HB);
            }
            env->g0.pc = env->pc + 2;
            env->g0.ir = env->insn_ir;
        }
        env->g0.ssw = ssw;
        env->g0.addr = addr;
        cs->exception_index = excp;
        cpu_loop_exit(cs);
    }

    if (access_type == MMU_INST_FETCH) {
        ssw = super ? 6 : 2;
        if (env->pc == env->jump_target) {
            env->g0.pc = env->jump_pc;
            env->g0.ir = env->jump_ir;
            /* JSR and BSR fetch at their target before they push. */
            env->aregs[7] += env->jump_push;
        } else {
            env->g0.pc = env->pc + 2;
            env->g0.ir = 0;
        }
        env->jump_target = -1;
    } else {
        ssw = super ? 5 : 1;
        env->g0.pc = env->pc + 2;
        env->g0.ir = env->insn_ir;
    }
    if (access_type != MMU_DATA_STORE) {
        ssw |= 0x10;
    }
    env->g0.ssw = ssw;
    env->g0.addr = addr;

    cs->exception_index = excp;
    cpu_loop_exit(cs);
}

/* An odd instruction fetch on a 68000, at env->pc */
void HELPER(addr_error_fetch)(CPUM68KState *env)
{
    m68000_raise_group0(env, EXCP_ADDRESS, env->pc, 2, MMU_INST_FETCH,
                        (env->sr & SR_S) ? MMU_KERNEL_IDX : MMU_USER_IDX, 0);
}

G_NORETURN void m68k_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                             MMUAccessType access_type,
                                             int mmu_idx, uintptr_t retaddr)
{
    m68000_raise_group0(cpu_env(cs), EXCP_ADDRESS, addr, 2, access_type,
                        mmu_idx, retaddr);
}

void m68k_cpu_transaction_failed(CPUState *cs, hwaddr physaddr, vaddr addr,
                                 unsigned size, MMUAccessType access_type,
                                 int mmu_idx, MemTxAttrs attrs,
                                 MemTxResult response, uintptr_t retaddr)
{
    CPUM68KState *env = cpu_env(cs);

    if (m68k_group0_frames(env)) {
        m68000_raise_group0(env, EXCP_ACCESS, addr, size, access_type,
                            mmu_idx, retaddr);
    }

    cpu_restore_state(cs, retaddr);

    if (m68k_feature(env, M68K_FEATURE_M68020) ||
        m68k_feature(env, M68K_FEATURE_M68030)) {
        m68k_mmu030_fault_ssw(env, addr, size, access_type, mmu_idx);
        cs->exception_index = EXCP_ACCESS;
        cpu_loop_exit(cs);
    }

    if (m68k_feature(env, M68K_FEATURE_M68040)) {
        env->mmu.mmusr = 0;

        /*
         * According to the MC68040 users manual the ATC bit of the SSW is
         * used to distinguish between ATC faults and physical bus errors.
         * In the case of a bus error e.g. during nubus read from an empty
         * slot this bit should not be set
         */
        if (response != MEMTX_DECODE_ERROR) {
            env->mmu.ssw |= M68K_ATC_040;
        }

        /* FIXME: manage MMU table access error */
        env->mmu.ssw &= ~M68K_TM_040;
        if (env->sr & SR_S) { /* SUPERVISOR */
            env->mmu.ssw |= M68K_TM_040_SUPER;
        }
        if (access_type == MMU_INST_FETCH) { /* instruction or data */
            env->mmu.ssw |= M68K_TM_040_CODE;
        } else {
            env->mmu.ssw |= M68K_TM_040_DATA;
        }
        env->mmu.ssw &= ~M68K_BA_SIZE_MASK;
        switch (size) {
        case 1:
            env->mmu.ssw |= M68K_BA_SIZE_BYTE;
            break;
        case 2:
            env->mmu.ssw |= M68K_BA_SIZE_WORD;
            break;
        case 4:
            env->mmu.ssw |= M68K_BA_SIZE_LONG;
            break;
        }

        if (access_type != MMU_DATA_STORE) {
            env->mmu.ssw |= M68K_RW_040;
        }

        env->mmu.ar = addr;

        cs->exception_index = EXCP_ACCESS;
        cpu_loop_exit(cs);
    }
}

bool m68k_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    CPUM68KState *env = cpu_env(cs);

    if (interrupt_request & CPU_INTERRUPT_HARD
        && (((env->sr & SR_I) >> SR_I_SHIFT) < env->pending_level ||
            (env->pending_level == 7 && env->nmi_pending))) {
        if (env->pending_level == 7) {
            env->nmi_pending = false;
        }
        /*
         * Real hardware gets the interrupt vector via an IACK cycle
         * at this point.  Current emulated hardware doesn't rely on
         * this, so we provide/save the vector when the interrupt is
         * first signalled.
         */
        M68kCPU *cpu = M68K_CPU(cs);

        if (cpu->iack) {
            int level = env->pending_level;
            int vector = cpu->iack(cpu->iack_opaque, level);
            int new_level = env->pending_level;
            int new_vector = env->pending_vector;

            /* the mask is the level taken, whatever the IACK changed */
            env->pending_level = level;
            cs->exception_index = vector;
            do_interrupt_m68k_hardirq(env);
            if (level == 7 && cpu->nmi_edge) {
                env->nmi_frame = env->aregs[7];
            }
            env->pending_level = new_level;
            env->pending_vector = new_vector;
            return true;
        }
        cs->exception_index = env->pending_vector;
        do_interrupt_m68k_hardirq(env);
        if (env->pending_level == 7 && cpu->nmi_edge) {
            env->nmi_frame = env->aregs[7];
        }
        return true;
    }
    return false;
}

#endif /* !CONFIG_USER_ONLY */

G_NORETURN static void
raise_exception_ra(CPUM68KState *env, int tt, uintptr_t raddr)
{
    CPUState *cs = env_cpu(env);

    cs->exception_index = tt;
    cpu_loop_exit_restore(cs, raddr);
}

G_NORETURN static void raise_exception(CPUM68KState *env, int tt)
{
    raise_exception_ra(env, tt, 0);
}

void HELPER(raise_exception)(CPUM68KState *env, uint32_t tt)
{
    raise_exception(env, tt);
}

G_NORETURN static void
raise_exception_format2(CPUM68KState *env, int tt, int ilen, uintptr_t raddr)
{
    CPUState *cs = env_cpu(env);

    cs->exception_index = tt;

    /* Recover PC and CC_OP for the beginning of the insn.  */
    cpu_restore_state(cs, raddr);

    /* Flags are current in env->cc_*, or are undefined. */
    env->cc_op = CC_OP_FLAGS;

    /*
     * Remember original pc in mmu.ar, for the Format 2 stack frame.
     * Adjust PC to end of the insn.
     */
    env->mmu.ar = env->pc;
    env->pc += ilen;

    cpu_loop_exit(cs);
}

void HELPER(divuw)(CPUM68KState *env, int destr, uint32_t den, int ilen)
{
    uint32_t num = env->dregs[destr];
    uint32_t quot, rem;

    env->cc_c = 0; /* always cleared, even if div0 */

    if (den == 0) {
        raise_exception_format2(env, EXCP_DIV0, ilen, GETPC());
    }
    quot = num / den;
    rem = num % den;

    if (quot > 0xffff) {
        env->cc_v = -1;
        /*
         * real 68040 keeps N and unset Z on overflow,
         * whereas documentation says "undefined"
         */
        env->cc_z = 1;
        return;
    }
    env->dregs[destr] = deposit32(quot, 16, 16, rem);
    env->cc_z = (int16_t)quot;
    env->cc_n = (int16_t)quot;
    env->cc_v = 0;
}

void HELPER(divsw)(CPUM68KState *env, int destr, int32_t den, int ilen)
{
    int32_t num = env->dregs[destr];
    uint32_t quot, rem;

    env->cc_c = 0; /* always cleared, even if overflow/div0 */

    if (den == 0) {
        raise_exception_format2(env, EXCP_DIV0, ilen, GETPC());
    }
    quot = num / den;
    rem = num % den;

    if (quot != (int16_t)quot) {
        env->cc_v = -1;
        /* nothing else is modified */
        /*
         * real 68040 keeps N and unset Z on overflow,
         * whereas documentation says "undefined"
         */
        env->cc_z = 1;
        return;
    }
    env->dregs[destr] = deposit32(quot, 16, 16, rem);
    env->cc_z = (int16_t)quot;
    env->cc_n = (int16_t)quot;
    env->cc_v = 0;
}

void HELPER(divul)(CPUM68KState *env, int numr, int regr,
                   uint32_t den, int ilen)
{
    uint32_t num = env->dregs[numr];
    uint32_t quot, rem;

    env->cc_c = 0; /* always cleared, even if div0 */

    if (den == 0) {
        raise_exception_format2(env, EXCP_DIV0, ilen, GETPC());
    }
    quot = num / den;
    rem = num % den;

    env->cc_z = quot;
    env->cc_n = quot;
    env->cc_v = 0;

    if (m68k_feature(env, M68K_FEATURE_CF_ISA_A)) {
        if (numr == regr) {
            env->dregs[numr] = quot;
        } else {
            env->dregs[regr] = rem;
        }
    } else {
        env->dregs[regr] = rem;
        env->dregs[numr] = quot;
    }
}

void HELPER(divsl)(CPUM68KState *env, int numr, int regr,
                   int32_t den, int ilen)
{
    int32_t num = env->dregs[numr];
    int32_t quot, rem;

    env->cc_c = 0; /* always cleared, even if overflow/div0 */

    if (den == 0) {
        raise_exception_format2(env, EXCP_DIV0, ilen, GETPC());
    }
    quot = num / den;
    rem = num % den;

    env->cc_z = quot;
    env->cc_n = quot;
    env->cc_v = 0;

    if (m68k_feature(env, M68K_FEATURE_CF_ISA_A)) {
        if (numr == regr) {
            env->dregs[numr] = quot;
        } else {
            env->dregs[regr] = rem;
        }
    } else {
        env->dregs[regr] = rem;
        env->dregs[numr] = quot;
    }
}

void HELPER(divull)(CPUM68KState *env, int numr, int regr,
                    uint32_t den, int ilen)
{
    uint64_t num = deposit64(env->dregs[numr], 32, 32, env->dregs[regr]);
    uint64_t quot;
    uint32_t rem;

    env->cc_c = 0; /* always cleared, even if overflow/div0 */

    if (den == 0) {
        raise_exception_format2(env, EXCP_DIV0, ilen, GETPC());
    }
    quot = num / den;
    rem = num % den;

    if (quot > 0xffffffffULL) {
        env->cc_v = -1;
        /*
         * real 68040 keeps N and unset Z on overflow,
         * whereas documentation says "undefined"
         */
        env->cc_z = 1;
        return;
    }
    env->cc_z = quot;
    env->cc_n = quot;
    env->cc_v = 0;

    /*
     * If Dq and Dr are the same, the quotient is returned.
     * therefore we set Dq last.
     */

    env->dregs[regr] = rem;
    env->dregs[numr] = quot;
}

void HELPER(divsll)(CPUM68KState *env, int numr, int regr,
                    int32_t den, int ilen)
{
    int64_t num = deposit64(env->dregs[numr], 32, 32, env->dregs[regr]);
    int64_t quot;
    int32_t rem;

    env->cc_c = 0; /* always cleared, even if overflow/div0 */

    if (den == 0) {
        raise_exception_format2(env, EXCP_DIV0, ilen, GETPC());
    }
    quot = num / den;
    rem = num % den;

    if (quot != (int32_t)quot) {
        env->cc_v = -1;
        /*
         * real 68040 keeps N and unset Z on overflow,
         * whereas documentation says "undefined"
         */
        env->cc_z = 1;
        return;
    }
    env->cc_z = quot;
    env->cc_n = quot;
    env->cc_v = 0;

    /*
     * If Dq and Dr are the same, the quotient is returned.
     * therefore we set Dq last.
     */

    env->dregs[regr] = rem;
    env->dregs[numr] = quot;
}

/* We're executing in a serial context -- no need to be atomic.  */
void HELPER(cas2w)(CPUM68KState *env, uint32_t regs, uint32_t a1, uint32_t a2)
{
    uint32_t Dc1 = extract32(regs, 9, 3);
    uint32_t Dc2 = extract32(regs, 6, 3);
    uint32_t Du1 = extract32(regs, 3, 3);
    uint32_t Du2 = extract32(regs, 0, 3);
    int16_t c1 = env->dregs[Dc1];
    int16_t c2 = env->dregs[Dc2];
    int16_t u1 = env->dregs[Du1];
    int16_t u2 = env->dregs[Du2];
    int16_t l1, l2;
    uintptr_t ra = GETPC();

    l1 = cpu_lduw_be_data_ra(env, a1, ra);
    l2 = cpu_lduw_be_data_ra(env, a2, ra);
    if (l1 == c1 && l2 == c2) {
        cpu_stw_be_data_ra(env, a1, u1, ra);
        cpu_stw_be_data_ra(env, a2, u2, ra);
    }

    if (c1 != l1) {
        env->cc_n = l1;
        env->cc_v = c1;
    } else {
        env->cc_n = l2;
        env->cc_v = c2;
    }
    env->cc_op = CC_OP_CMPW;
    env->dregs[Dc2] = deposit32(env->dregs[Dc2], 0, 16, l2);
    env->dregs[Dc1] = deposit32(env->dregs[Dc1], 0, 16, l1);
}

static void do_cas2l(CPUM68KState *env, uint32_t regs, uint32_t a1, uint32_t a2,
                     bool parallel)
{
    uint32_t Dc1 = extract32(regs, 9, 3);
    uint32_t Dc2 = extract32(regs, 6, 3);
    uint32_t Du1 = extract32(regs, 3, 3);
    uint32_t Du2 = extract32(regs, 0, 3);
    uint32_t c1 = env->dregs[Dc1];
    uint32_t c2 = env->dregs[Dc2];
    uint32_t u1 = env->dregs[Du1];
    uint32_t u2 = env->dregs[Du2];
    uint32_t l1, l2;
    uintptr_t ra = GETPC();
    int mmu_idx = cpu_mmu_index(env_cpu(env), 0);
    MemOpIdx oi = make_memop_idx(MO_BEUQ, mmu_idx);

    if (parallel) {
        /* We're executing in a parallel context -- must be atomic.  */
        uint64_t c, u, l;
        if ((a1 & 7) == 0 && a2 == a1 + 4) {
            c = deposit64(c2, 32, 32, c1);
            u = deposit64(u2, 32, 32, u1);
            l = cpu_atomic_cmpxchgq_be_mmu(env, a1, c, u, oi, ra);
            l1 = l >> 32;
            l2 = l;
        } else if ((a2 & 7) == 0 && a1 == a2 + 4) {
            c = deposit64(c1, 32, 32, c2);
            u = deposit64(u1, 32, 32, u2);
            l = cpu_atomic_cmpxchgq_be_mmu(env, a2, c, u, oi, ra);
            l2 = l >> 32;
            l1 = l;
        } else {
            /* Tell the main loop we need to serialize this insn.  */
            cpu_loop_exit_atomic(env_cpu(env), ra);
        }
    } else {
        /* We're executing in a serial context -- no need to be atomic.  */
        l1 = cpu_ldl_be_data_ra(env, a1, ra);
        l2 = cpu_ldl_be_data_ra(env, a2, ra);
        if (l1 == c1 && l2 == c2) {
            cpu_stl_be_data_ra(env, a1, u1, ra);
            cpu_stl_be_data_ra(env, a2, u2, ra);
        }
    }

    if (c1 != l1) {
        env->cc_n = l1;
        env->cc_v = c1;
    } else {
        env->cc_n = l2;
        env->cc_v = c2;
    }
    env->cc_op = CC_OP_CMPL;
    env->dregs[Dc2] = l2;
    env->dregs[Dc1] = l1;
}

void HELPER(cas2l)(CPUM68KState *env, uint32_t regs, uint32_t a1, uint32_t a2)
{
    do_cas2l(env, regs, a1, a2, false);
}

void HELPER(cas2l_parallel)(CPUM68KState *env, uint32_t regs, uint32_t a1,
                            uint32_t a2)
{
    do_cas2l(env, regs, a1, a2, true);
}

struct bf_data {
    uint32_t addr;
    uint32_t bofs;
    uint32_t blen;
    uint32_t len;
};

static struct bf_data bf_prep(uint32_t addr, int32_t ofs, uint32_t len)
{
    int bofs, blen;

    /* Bound length; map 0 to 32.  */
    len = ((len - 1) & 31) + 1;

    /* Note that ofs is signed.  */
    addr += ofs / 8;
    bofs = ofs % 8;
    if (bofs < 0) {
        bofs += 8;
        addr -= 1;
    }

    /*
     * Compute the number of bytes required (minus one) to
     * satisfy the bitfield.
     */
    blen = (bofs + len - 1) / 8;

    /*
     * Canonicalize the bit offset for data loaded into a 64-bit big-endian
     * word.  For the cases where BLEN is not a power of 2, adjust ADDR so
     * that we can use the next power of two sized load without crossing a
     * page boundary, unless the field itself crosses the boundary.
     */
    switch (blen) {
    case 0:
        bofs += 56;
        break;
    case 1:
        bofs += 48;
        break;
    case 2:
        if (addr & 1) {
            bofs += 8;
            addr -= 1;
        }
        /* fallthru */
    case 3:
        bofs += 32;
        break;
    case 4:
        if (addr & 3) {
            bofs += 8 * (addr & 3);
            addr &= -4;
        }
        break;
    default:
        g_assert_not_reached();
    }

    return (struct bf_data){
        .addr = addr,
        .bofs = bofs,
        .blen = blen,
        .len = len,
    };
}

static uint64_t bf_load(CPUM68KState *env, uint32_t addr, int blen,
                        uintptr_t ra)
{
    switch (blen) {
    case 0:
        return cpu_ldub_data_ra(env, addr, ra);
    case 1:
        return cpu_lduw_be_data_ra(env, addr, ra);
    case 2:
    case 3:
        return cpu_ldl_be_data_ra(env, addr, ra);
    case 4:
        return cpu_ldq_be_data_ra(env, addr, ra);
    default:
        g_assert_not_reached();
    }
}

static void bf_store(CPUM68KState *env, uint32_t addr, int blen,
                     uint64_t data, uintptr_t ra)
{
    switch (blen) {
    case 0:
        cpu_stb_data_ra(env, addr, data, ra);
        break;
    case 1:
        cpu_stw_be_data_ra(env, addr, data, ra);
        break;
    case 2:
    case 3:
        cpu_stl_be_data_ra(env, addr, data, ra);
        break;
    case 4:
        cpu_stq_be_data_ra(env, addr, data, ra);
        break;
    default:
        g_assert_not_reached();
    }
}

uint32_t HELPER(bfexts_mem)(CPUM68KState *env, uint32_t addr,
                            int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);

    return (int64_t)(data << d.bofs) >> (64 - d.len);
}

uint64_t HELPER(bfextu_mem)(CPUM68KState *env, uint32_t addr,
                            int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);

    /*
     * Put CC_N at the top of the high word; put the zero-extended value
     * at the bottom of the low word.
     */
    data <<= d.bofs;
    data >>= 64 - d.len;
    data |= data << (64 - d.len);

    return data;
}

uint32_t HELPER(bfins_mem)(CPUM68KState *env, uint32_t addr, uint32_t val,
                           int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);
    uint64_t mask = -1ull << (64 - d.len) >> d.bofs;

    data = (data & ~mask) | (((uint64_t)val << (64 - d.len)) >> d.bofs);

    bf_store(env, d.addr, d.blen, data, ra);

    /* The field at the top of the word is also CC_N for CC_OP_LOGIC.  */
    return val << (32 - d.len);
}

uint32_t HELPER(bfchg_mem)(CPUM68KState *env, uint32_t addr,
                           int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);
    uint64_t mask = -1ull << (64 - d.len) >> d.bofs;

    bf_store(env, d.addr, d.blen, data ^ mask, ra);

    return ((data & mask) << d.bofs) >> 32;
}

uint32_t HELPER(bfclr_mem)(CPUM68KState *env, uint32_t addr,
                           int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);
    uint64_t mask = -1ull << (64 - d.len) >> d.bofs;

    bf_store(env, d.addr, d.blen, data & ~mask, ra);

    return ((data & mask) << d.bofs) >> 32;
}

uint32_t HELPER(bfset_mem)(CPUM68KState *env, uint32_t addr,
                           int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);
    uint64_t mask = -1ull << (64 - d.len) >> d.bofs;

    bf_store(env, d.addr, d.blen, data | mask, ra);

    return ((data & mask) << d.bofs) >> 32;
}

uint32_t HELPER(bfffo_reg)(uint32_t n, uint32_t ofs, uint32_t len)
{
    return (n ? clz32(n) : len) + ofs;
}

uint64_t HELPER(bfffo_mem)(CPUM68KState *env, uint32_t addr,
                           int32_t ofs, uint32_t len)
{
    uintptr_t ra = GETPC();
    struct bf_data d = bf_prep(addr, ofs, len);
    uint64_t data = bf_load(env, d.addr, d.blen, ra);
    uint64_t mask = -1ull << (64 - d.len) >> d.bofs;
    uint64_t n = (data & mask) << d.bofs;
    uint32_t ffo = HELPER(bfffo_reg)(n >> 32, ofs, d.len);

    /*
     * Return FFO in the low word and N in the high word.
     * Note that because of MASK and the shift, the low word
     * is already zero.
     */
    return n | ffo;
}

void HELPER(chk)(CPUM68KState *env, int32_t val, int32_t ub, int ilen)
{
    /*
     * From the specs:
     *   X: Not affected, C,V,Z: Undefined,
     *   N: Set if val < 0; cleared if val > ub, undefined otherwise
     * We implement here values found from a real MC68040:
     *   X,V,Z: Not affected
     *   N: Set if val < 0; cleared if val >= 0
     *   C: if 0 <= ub: set if val < 0 or val > ub, cleared otherwise
     *      if 0 > ub: set if val > ub and val < 0, cleared otherwise
     */
    env->cc_n = val;
    env->cc_c = 0 <= ub ? val < 0 || val > ub : val > ub && val < 0;

    if (val < 0 || val > ub) {
        raise_exception_format2(env, EXCP_CHK, ilen, GETPC());
    }
}

void HELPER(chk2)(CPUM68KState *env, int32_t val, int32_t lb, int32_t ub,
                  int ilen)
{
    /*
     * From the specs:
     *   X: Not affected, N,V: Undefined,
     *   Z: Set if val is equal to lb or ub
     *   C: Set if val < lb or val > ub, cleared otherwise
     * We implement here values found from a real MC68040:
     *   X,N,V: Not affected
     *   Z: Set if val is equal to lb or ub
     *   C: if lb <= ub: set if val < lb or val > ub, cleared otherwise
     *      if lb > ub: set if val > ub and val < lb, cleared otherwise
     */
    env->cc_z = val != lb && val != ub;
    env->cc_c = lb <= ub ? val < lb || val > ub : val > ub && val < lb;

    if (env->cc_c) {
        raise_exception_format2(env, EXCP_CHK, ilen, GETPC());
    }
}

void HELPER(cmp2)(CPUM68KState *env, int32_t val, int32_t lb, int32_t ub)
{
    /* Identical to CHK2 (above) but doesn't raise an exception */
    env->cc_z = val != lb && val != ub;
    env->cc_c = lb <= ub ? val < lb || val > ub : val > ub && val < lb;
}

#if !defined(CONFIG_USER_ONLY)
/* 68882 FSAVE: an idle frame, version 0x1f, 0x38 bytes of state */
void HELPER(fsave882)(CPUM68KState *env, uint32_t addr)
{
    uintptr_t ra = GETPC();

    cpu_stl_be_data_ra(env, addr, 0x1f380000, ra);
    for (int i = 4; i < 4 + 0x38; i += 4) {
        cpu_stl_be_data_ra(env, addr + i, 0, ra);
    }
}

/*
 * 68881/68882 FRESTORE: a null frame resets the FPU. Returns the size of
 * the frame, for (An)+.
 */
uint32_t HELPER(frestore882)(CPUM68KState *env, uint32_t addr)
{
    uint32_t head = cpu_ldl_be_data_ra(env, addr, GETPC());

    if ((head >> 24) == 0) {
        cpu_m68k_set_fpcr(env, 0);
        env->fpsr = 0;
        for (int i = 0; i < 8; i++) {
            env->fregs[i].l.upper = 0x7fff;
            env->fregs[i].l.lower = 0xffffffffffffffffULL;
        }
        return 4;
    }
    return 4 + ((head >> 16) & 0xff);
}
#endif
