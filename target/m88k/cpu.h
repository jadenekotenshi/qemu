/*
 * Motorola 88000 virtual CPU header
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Reference: MC88100 RISC Microprocessor User's Manual, second edition.
 */

#ifndef M88K_CPU_H
#define M88K_CPU_H

#include "cpu-qom.h"
#include "exec/cpu-common.h"
#include "exec/cpu-interrupt.h"
#include "fpu/softfloat-types.h"
#include "hw/m88k/mc88200.h"

#ifdef CONFIG_USER_ONLY
#error "The Motorola 88000 has no user mode emulation"
#endif

/* Control registers */
enum {
    CR_PID, CR_PSR, CR_EPSR, CR_SSBR, CR_SXIP, CR_SNIP, CR_SFIP, CR_VBR,
    CR_DMT0, CR_DMD0, CR_DMA0,
    CR_DMT1, CR_DMD1, CR_DMA1,
    CR_DMT2, CR_DMD2, CR_DMA2,
    CR_SR0, CR_SR1, CR_SR2, CR_SR3,
    M88K_NR_CR
};

/* Processor status register */
#define PSR_SFRZ        0x00000001      /* shadow registers are frozen */
#define PSR_IND         0x00000002      /* interrupts are disabled */
#define PSR_MXM         0x00000004      /* no misaligned access exceptions */
#define PSR_SFD1        0x00000008      /* SFU1 (the FPU) is disabled */
#define PSR_SFD2_7      0x000003f0      /* read as 1: the MC88100 has none */
#define PSR_C           0x10000000      /* carry */
#define PSR_SER         0x20000000      /* serial instruction execution */
#define PSR_BO          0x40000000      /* little endian byte order */
#define PSR_MODE        0x80000000      /* supervisor mode */
#define PSR_WMASK       0xf000000f

/* SXIP, SNIP and SFIP */
#define XIP_E           0x00000001      /* the fetch failed */
#define XIP_V           0x00000002      /* valid */

/* Data memory transaction registers, DMTn */
#define DMT_VALID       0x00000001
#define DMT_WRITE       0x00000002
#define DMT_EN          0x0000003c      /* byte enables, EN3 is the msb */
#define DMT_SIGNED      0x00000040
#define DMT_DREG_SHIFT  7
#define DMT_LOCK        0x00001000
#define DMT_DOUB1       0x00002000
#define DMT_DAS         0x00004000      /* supervisor address space */
#define DMT_BO          0x00008000

/* Floating point control registers fcr0 to fcr8, fcr62, and fcr63 */
enum {
    FCR_FPECR, FCR_FPHS1, FCR_FPLS1, FCR_FPHS2, FCR_FPLS2, FCR_FPPT,
    FCR_FPRH, FCR_FPRL, FCR_FPIT,
    M88K_NR_FCR,
    FCR_FPSR = 62,
    FCR_FPCR = 63,
};

#define FPECR_FINX      0x01    /* inexact */
#define FPECR_FOVF      0x02    /* overflow */
#define FPECR_FUNF      0x04    /* underflow */
#define FPECR_FDVZ      0x08    /* divide by zero */
#define FPECR_FROP      0x10    /* reserved operand */
#define FPECR_FPRV      0x20    /* privilege violation */
#define FPECR_FUNIMP    0x40    /* unimplemented */
#define FPECR_FIOV      0x80    /* integer conversion overflow */

/* The flags of FPSR, and their enables in FPCR */
#define FPSR_INX        0x01
#define FPSR_OVF        0x02
#define FPSR_UNF        0x04
#define FPSR_DVZ        0x08
#define FPSR_INV        0x10
#define FPSR_MASK       0x1f
#define FPCR_MASK       0xc01f
#define FPCR_RM_SHIFT   14

/* Exception vectors */
enum {
    EXCP_RESET          = 0,
    EXCP_IRQ      = 1,
    EXCP_INSN_ACCESS    = 2,
    EXCP_DATA_ACCESS    = 3,
    EXCP_MISALIGNED     = 4,
    EXCP_UNIMPLEMENTED  = 5,
    EXCP_PRIVILEGE      = 6,
    EXCP_BOUNDS         = 7,
    EXCP_DIVIDE         = 8,
    EXCP_OVERFLOW       = 9,
    EXCP_ERROR          = 10,
    EXCP_SFU1_PRECISE   = 114,
    EXCP_SFU1_IMPRECISE = 115,
    EXCP_SFU2_PRECISE   = 116,
    M88K_NR_VECTORS     = 512,
};

/* In exception_index: a trap instruction, which may run with PSR_SFRZ set */
#define EXCP_TRAP       0x1000

/* The code CMMU and the data CMMU each translate for both modes */
enum {
    MMU_DATA_USER_IDX,
    MMU_DATA_SUPER_IDX,
    MMU_CODE_USER_IDX,
    MMU_CODE_SUPER_IDX,
};

typedef struct CPUArchState {
    uint32_t r[32];

    uint32_t pc;
    uint32_t jmp_pc;            /* what follows pc, if dflag */
    uint32_t dflag;             /* pc is in the delay slot of a branch */

    uint32_t cf;                /* PSR_C, 0 or 1 */
    uint32_t cr[M88K_NR_CR];    /* CR_PSR: without PSR_C */

    uint32_t fcr[M88K_NR_FCR];
    uint32_t fpsr;
    uint32_t fpcr;
    float_status fp_status;

    /*
     * The instruction at pc, and the address it failed at.  Only valid while
     * the CPU takes an exception: the DMT registers are made from them.
     */
    uint32_t insn;
    uint32_t fault_addr;

    bool irq;                   /* the interrupt line */
    bool idle;                  /* halted by an idle loop, see idle_timer */
    uint32_t idle_pc;           /* the last loop that may be one */
    uint32_t idle_count;

    /* Fields up to this point are cleared by a CPU reset */
    struct {} end_reset_fields;
} CPUM88KState;

struct ArchCPU {
    CPUState parent_obj;

    CPUM88KState env;

    /* The MC88200 CMMUs on the code and on the data bus */
    MC88200State *cmmu_code;
    MC88200State *cmmu_data;

    QEMUTimer *idle_timer;
    bool idle_detect;
};

struct M88KCPUClass {
    CPUClass parent_class;

    DeviceRealize parent_realize;
    ResettablePhases parent_phases;
};

static inline uint32_t m88k_get_psr(const CPUM88KState *env)
{
    return env->cr[CR_PSR] | (env->cf ? PSR_C : 0);
}

static inline bool m88k_is_super(const CPUM88KState *env)
{
    return env->cr[CR_PSR] & PSR_MODE;
}

static inline bool m88k_irq_pending(const CPUM88KState *env)
{
    return env->irq && !(env->cr[CR_PSR] & PSR_IND);
}

void m88k_set_psr(CPUM88KState *env, uint32_t val);
void m88k_set_fpsr(CPUM88KState *env, uint32_t val);
void m88k_set_fpcr(CPUM88KState *env, uint32_t val);

const char *m88k_exception_name(int index);

void m88k_cpu_dump_state(CPUState *cs, FILE *f, int flags);
int m88k_cpu_gdb_read_register(CPUState *cs, GByteArray *buf, int reg);
int m88k_cpu_gdb_write_register(CPUState *cs, uint8_t *buf, int reg);
int print_insn_m88k(bfd_vma addr, disassemble_info *info);

void m88k_translate_init(void);
void m88k_translate_code(CPUState *cs, TranslationBlock *tb,
                         int *max_insns, vaddr pc, void *host_pc);

extern const VMStateDescription vmstate_m88k_cpu;

void m88k_cpu_do_interrupt(CPUState *cs);
bool m88k_cpu_exec_interrupt(CPUState *cs, int int_req);
bool m88k_cpu_tlb_fill(CPUState *cs, vaddr addr, int size,
                       MMUAccessType access_type, int mmu_idx,
                       bool probe, uintptr_t retaddr);
void m88k_cpu_do_transaction_failed(CPUState *cs, hwaddr physaddr,
                                    vaddr addr, unsigned size,
                                    MMUAccessType access_type, int mmu_idx,
                                    MemTxAttrs attrs, MemTxResult response,
                                    uintptr_t retaddr);
G_NORETURN void m88k_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                             MMUAccessType access_type,
                                             int mmu_idx, uintptr_t retaddr);
bool m88k_cpu_translate_for_debug(CPUState *cs, vaddr addr,
                                  TranslateForDebugResult *result);

/* Raise an exception for the instruction that runs at ra */
G_NORETURN void m88k_raise(CPUM88KState *env, int excp, uintptr_t ra);

#define CPU_RESOLVING_TYPE TYPE_M88K_CPU

/* TB flags: bits of the PSR, and */
#define TB_FLAGS_PSR    (PSR_MODE | PSR_SFD1 | PSR_MXM)
#define TB_FLAGS_DFLAG  1

#endif /* M88K_CPU_H */
