#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "cpu.h"
#include "qemu/target-info.h"
#include "qemu/timer.h"

#include "migration/cpu.h"
#include "migration/qemu-file-types.h"

#ifdef TARGET_SPARC64
static const VMStateDescription vmstate_cpu_timer = {
    .name = "cpu_timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(frequency, CPUTimer),
        VMSTATE_UINT32(disabled, CPUTimer),
        VMSTATE_UINT64(disabled_mask, CPUTimer),
        VMSTATE_UINT32(npt, CPUTimer),
        VMSTATE_UINT64(npt_mask, CPUTimer),
        VMSTATE_INT64(clock_offset, CPUTimer),
        VMSTATE_TIMER_PTR(qtimer, CPUTimer),
        VMSTATE_END_OF_LIST()
    }
};

#define VMSTATE_CPU_TIMER(_f, _s)                             \
    VMSTATE_STRUCT_POINTER(_f, _s, vmstate_cpu_timer, CPUTimer)

static const VMStateDescription vmstate_trap_state = {
    .name = "trap_state",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(tpc, trap_state),
        VMSTATE_UINT64(tnpc, trap_state),
        VMSTATE_UINT64(tstate, trap_state),
        VMSTATE_UINT32(tt, trap_state),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tlb_entry = {
    .name = "tlb_entry",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(tag, SparcTLBEntry),
        VMSTATE_UINT64(tte, SparcTLBEntry),
        VMSTATE_END_OF_LIST()
    }
};
#endif

static int get_psr(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    uint32_t val = qemu_get_be32(f);

    /* needed to ensure that the wrapping registers are correctly updated */
    env->cwp = 0;
    cpu_put_psr_raw(env, val);

    return 0;
}

static int put_psr(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field, JSONWriter *vmdesc)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    uint32_t val;

    val = cpu_get_psr(env);

    qemu_put_be32(f, val);
    return 0;
}

static const VMStateInfo vmstate_psr = {
    .name = "psr",
    .get = get_psr,
    .put = put_psr,
};

static int get_fsr(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field)
{
    SPARCCPU *cpu = opaque;

    if (target_long_bits() == 64) {
        cpu_put_fsr(&cpu->env, qemu_get_be64(f));
    } else {
        cpu_put_fsr(&cpu->env, qemu_get_be32(f));
    }

    return 0;
}

static int put_fsr(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field, JSONWriter *vmdesc)
{
    SPARCCPU *cpu = opaque;

    if (target_long_bits() == 64) {
        qemu_put_be64(f, cpu_get_fsr(&cpu->env));
    } else {
        qemu_put_be32(f, cpu_get_fsr(&cpu->env));
    }
    return 0;
}

static const VMStateInfo vmstate_fsr = {
    .name = "fsr",
    .get = get_fsr,
    .put = put_fsr,
};

#ifdef TARGET_SPARC64
static int get_xcc(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    uint32_t val = qemu_get_be32(f);

    /* Do not clobber icc.[NV] */
    env->cc_N = deposit64(env->cc_N, 32, 32, -(val & PSR_NEG));
    env->cc_V = deposit64(env->cc_V, 32, 32, -(val & PSR_OVF));
    env->xcc_Z = ~val & PSR_ZERO;
    env->xcc_C = (val >> PSR_CARRY_SHIFT) & 1;

    return 0;
}

static int put_xcc(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field, JSONWriter *vmdesc)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    uint32_t val = cpu_get_ccr(env);

    /* Extract just xcc out of ccr and shift into legacy position. */
    qemu_put_be32(f, (val & 0xf0) << (20 - 4));
    return 0;
}

static const VMStateInfo vmstate_xcc = {
    .name = "xcc",
    .get = get_xcc,
    .put = put_xcc,
};

static int get_cwp(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    uint32_t val = qemu_get_be32(f);

    /* needed to ensure that the wrapping registers are correctly updated */
    env->cwp = 0;
    cpu_set_cwp(env, val);

    return 0;
}

static int put_cwp(QEMUFile *f, void *opaque, size_t size,
                   const VMStateField *field, JSONWriter *vmdesc)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    uint32_t val = env->cwp;

    qemu_put_be32(f, val);
    return 0;
}

static const VMStateInfo vmstate_cwp = {
    .name = "uint32",
    .get = get_cwp,
    .put = put_cwp,
};
#else
static bool fq_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;
    return cpu->env.fsr_qne;
}

static const VMStateDescription vmstate_fq = {
    .name = "cpu/fq",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = fq_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.fq.s.addr, SPARCCPU),
        VMSTATE_UINT32(env.fq.s.insn, SPARCCPU),
        VMSTATE_END_OF_LIST()
    },
};

static bool fp_pending_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;
    return cpu->env.fp_pending;
}

/* fp_exception_pending: the FQ is filled while qne is still 0. */
static const VMStateDescription vmstate_fp_pending = {
    .name = "cpu/fp_pending",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = fp_pending_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.fp_pending, SPARCCPU),
        VMSTATE_UINT32(env.fq.s.addr, SPARCCPU),
        VMSTATE_UINT32(env.fq.s.insn, SPARCCPU),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * The SuperSPARC store buffer diagnostic registers: sent only when the
 * guest has written them (Sun's boot PROMs do, OpenBIOS and the operating
 * systems don't), so that other streams still load on older QEMU.
 */
static bool sbuf_diag_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    int i;

    for (i = 0; i < 8; i++) {
        if (env->sbuf_tag[i] || env->sbuf_data[i]) {
            return true;
        }
    }
    return env->sbuf_ctrl != 0;
}

static const VMStateDescription vmstate_sbuf_diag = {
    .name = "cpu/sbuf_diag",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sbuf_diag_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.sbuf_tag, SPARCCPU, 8),
        VMSTATE_UINT64_ARRAY(env.sbuf_data, SPARCCPU, 8),
        VMSTATE_UINT32(env.sbuf_ctrl, SPARCCPU),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * The SuperSPARC cache tag and data RAMs: sent only when the guest has
 * written them (Sun's boot PROMs and SunOS 4.1.x's workaround for a
 * Viking erratum do, OpenBIOS doesn't), so that other streams still load
 * on older QEMU.
 */
static bool cache_diag_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    return !buffer_is_zero(env->icache_stag, sizeof(env->icache_stag)) ||
           !buffer_is_zero(env->icache_ptag, sizeof(env->icache_ptag)) ||
           !buffer_is_zero(env->icache_data, sizeof(env->icache_data)) ||
           !buffer_is_zero(env->dcache_stag, sizeof(env->dcache_stag)) ||
           !buffer_is_zero(env->dcache_ptag, sizeof(env->dcache_ptag)) ||
           !buffer_is_zero(env->dcache_data, sizeof(env->dcache_data));
}

static const VMStateDescription vmstate_cache_diag = {
    .name = "cpu/cache_diag",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cache_diag_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.icache_stag, SPARCCPU,
                             SPARC_ICACHE_WAYS * SPARC_ICACHE_SETS),
        VMSTATE_UINT64_ARRAY(env.icache_ptag, SPARCCPU,
                             SPARC_ICACHE_WAYS * SPARC_ICACHE_SETS),
        VMSTATE_UINT64_ARRAY(env.icache_data, SPARCCPU,
                             SPARC_ICACHE_WAYS * SPARC_ICACHE_SETS *
                             SPARC_ICACHE_DWORDS),
        VMSTATE_UINT64_ARRAY(env.dcache_stag, SPARCCPU,
                             SPARC_DCACHE_WAYS * SPARC_DCACHE_SETS),
        VMSTATE_UINT64_ARRAY(env.dcache_ptag, SPARCCPU,
                             SPARC_DCACHE_WAYS * SPARC_DCACHE_SETS),
        VMSTATE_UINT64_ARRAY(env.dcache_data, SPARCCPU,
                             SPARC_DCACHE_WAYS * SPARC_DCACHE_SETS *
                             SPARC_DCACHE_DWORDS),
        VMSTATE_END_OF_LIST()
    },
};
#endif

/*
 * A CPU halted in the multiprocessor idle loop of Solaris waits for a kick
 * or a timer that the destination doesn't have: wake it there, it looks
 * for work and halts again.
 */
static bool solaris_idle_mp_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;
    return cpu->env.solaris_idle_mp_halted;
}

static int solaris_idle_mp_post_load(void *opaque, int version_id)
{
    SPARCCPU *cpu = opaque;

    if (cpu->env.solaris_idle_mp_halted) {
        cpu->env.solaris_idle_kick = true;
    }
    return 0;
}

static const VMStateDescription vmstate_solaris_idle_mp = {
    .name = "cpu/solaris_idle_mp",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = solaris_idle_mp_needed,
    .post_load = solaris_idle_mp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(env.solaris_idle_mp_halted, SPARCCPU),
        VMSTATE_END_OF_LIST()
    },
};

#ifndef TARGET_SPARC64
/*
 * A CPU that the MBus arbiter of the SS-10 and SS-20 keeps off the bus. The
 * reset before a load stops all but the first, so a stream without this
 * lets them go. The waits of a handover in the PROM end here, as their
 * timers stay behind: the PROM then only lacks the help on a busy host.
 */
static bool mbus_stalled_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;

    return cpu->env.mbus_stalled != 0;
}

static int mbus_stalled_post_load(void *opaque, int version_id)
{
    SPARCCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu->env.mbus_stalled &= MBUS_STALL_ARBITER | MBUS_STALL_RESET;
    if (!cpu->env.mbus_stalled) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HALT);
        cs->halted = 0;
    }
    return 0;
}

static const VMStateDescription vmstate_mbus_stalled = {
    .name = "cpu/mbus_stalled",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mbus_stalled_needed,
    .post_load = mbus_stalled_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(env.mbus_stalled, SPARCCPU),
        VMSTATE_END_OF_LIST()
    },
};

static int cpu_pre_load(void *opaque)
{
    SPARCCPU *cpu = opaque;

    cpu->env.mbus_stalled = 0;
    return 0;
}
#endif

static int cpu_pre_save(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    /* if env->cwp == env->nwindows - 1, this will set the ins of the last
     * window as the outs of the first window
     */
    cpu_set_cwp(env, env->cwp);

    return 0;
}

#ifdef TARGET_SPARC64
/*
 * The CPU's interrupt state on sun4u: SOFTINT (the tick and stick compare
 * matches, where Linux takes its timer interrupt, and the software
 * interrupts), the interrupt vector the CPU holds until the guest answers
 * it (ivec_status, ivec_data) and whether the CPU is halted in the idle
 * loop of a guest that polls for work itself (idle_halted, see
 * sparc64_idle.c). Sent only when one of them is set.
 */
static bool sparc64_irq_needed(void *opaque)
{
    SPARCCPU *cpu = opaque;

    return cpu->env.softint || cpu->env.ivec_status || cpu->env.idle_halted;
}

static int sparc64_irq_post_load(void *opaque, int version_id)
{
    SPARCCPU *cpu = opaque;

    cpu_check_irqs(&cpu->env);
    return 0;
}

static const VMStateDescription vmstate_sparc64_irq = {
    .name = "cpu/sparc64_irq",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sparc64_irq_needed,
    .post_load = sparc64_irq_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.softint, SPARCCPU),
        VMSTATE_UINT64(env.ivec_status, SPARCCPU),
        VMSTATE_UINT64_ARRAY(env.ivec_data, SPARCCPU, 3),
        VMSTATE_BOOL(env.idle_halted, SPARCCPU),
        VMSTATE_END_OF_LIST()
    }
};

/* An interrupt vector that the guest is about to send to another CPU */
static bool sparc64_ivec_out_needed(void *opaque)
{
    CPUSPARCState *env = &((SPARCCPU *)opaque)->env;

    return env->ivec_out[0] || env->ivec_out[1] || env->ivec_out[2] ||
           env->ivec_out_status;
}

static const VMStateDescription vmstate_sparc64_ivec_out = {
    .name = "cpu/sparc64_ivec_out",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sparc64_ivec_out_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(env.ivec_out, SPARCCPU, 3),
        VMSTATE_UINT64(env.ivec_out_status, SPARCCPU),
        VMSTATE_END_OF_LIST()
    }
};

/* Interrupt vectors from other CPUs behind the one the CPU holds */
static bool sparc64_ivec_queue_needed(void *opaque)
{
    return ((SPARCCPU *)opaque)->env.ivec_queued;
}

static bool sparc64_ivec_queue_valid(void *opaque, int version_id)
{
    return ((SPARCCPU *)opaque)->env.ivec_queued <= SPARC64_IVEC_QUEUE;
}

static const VMStateDescription vmstate_sparc64_ivec_queue = {
    .name = "cpu/sparc64_ivec_queue",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sparc64_ivec_queue_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(env.ivec_queued, SPARCCPU),
        VMSTATE_VALIDATE("ivec_queued in range", sparc64_ivec_queue_valid),
        VMSTATE_UINT64_ARRAY(env.ivec_queue, SPARCCPU, SPARC64_IVEC_QUEUE * 3),
        VMSTATE_END_OF_LIST()
    }
};
#endif

/* 32-bit SPARC retains migration compatibility with older versions
 * of QEMU; 64-bit SPARC has had a migration break since then, so the
 * versions are different.
 */
#ifndef TARGET_SPARC64
#define SPARC_VMSTATE_VER 8
#else
#define SPARC_VMSTATE_VER 10
#endif

const VMStateDescription vmstate_sparc_cpu = {
    .name = "cpu",
    .version_id = SPARC_VMSTATE_VER,
    .minimum_version_id = SPARC_VMSTATE_VER,
#ifndef TARGET_SPARC64
    .pre_load = cpu_pre_load,
#endif
    .pre_save = cpu_pre_save,
    .fields = (const VMStateField[]) {
        VMSTATE_UINTTL_ARRAY(env.gregs, SPARCCPU, 8),
        VMSTATE_UINT32(env.nwindows, SPARCCPU),
        VMSTATE_UINTTL_ARRAY(env.regbase, SPARCCPU, MAX_NWINDOWS * 16 + 8),
        VMSTATE_CPUDOUBLE_ARRAY(env.fpr, SPARCCPU, TARGET_DPREGS),
        VMSTATE_UINTTL(env.pc, SPARCCPU),
        VMSTATE_UINTTL(env.npc, SPARCCPU),
        VMSTATE_UINTTL(env.y, SPARCCPU),
        {
            .name = "psr",
            .version_id = 0,
            .size = sizeof(uint32_t),
            .info = &vmstate_psr,
            .flags = VMS_SINGLE,
            .offset = 0,
        },
        {
            .name = "fsr",
            .version_id = 0,
            .size = sizeof(target_ulong),
            .info = &vmstate_fsr,
            .flags = VMS_SINGLE,
            .offset = 0,
        },
        VMSTATE_UINTTL(env.tbr, SPARCCPU),
        VMSTATE_INT32(env.interrupt_index, SPARCCPU),
        VMSTATE_UINT32(env.pil_in, SPARCCPU),
#ifndef TARGET_SPARC64
        /* MMU */
        VMSTATE_UINT32(env.wim, SPARCCPU),
        VMSTATE_UINT32_ARRAY(env.mmuregs, SPARCCPU, 32),
        VMSTATE_UINT64_ARRAY(env.mxccdata, SPARCCPU, 4),
        VMSTATE_UINT64_ARRAY(env.mxccregs, SPARCCPU, 8),
        VMSTATE_UINT32(env.mmubpctrv, SPARCCPU),
        VMSTATE_UINT32(env.mmubpctrc, SPARCCPU),
        VMSTATE_UINT32(env.mmubpctrs, SPARCCPU),
        VMSTATE_UINT64(env.mmubpaction, SPARCCPU),
        VMSTATE_UINT64_ARRAY(env.mmubpregs, SPARCCPU, 4),
#else
        VMSTATE_UINT64(env.lsu, SPARCCPU),
        VMSTATE_UINT64_ARRAY(env.immu.mmuregs, SPARCCPU, 16),
        VMSTATE_UINT64_ARRAY(env.dmmu.mmuregs, SPARCCPU, 16),
        VMSTATE_STRUCT_ARRAY(env.itlb, SPARCCPU, 64, 0,
                             vmstate_tlb_entry, SparcTLBEntry),
        VMSTATE_STRUCT_ARRAY(env.dtlb, SPARCCPU, 64, 0,
                             vmstate_tlb_entry, SparcTLBEntry),
        VMSTATE_UINT32(env.mmu_version, SPARCCPU),
        VMSTATE_STRUCT_ARRAY(env.ts, SPARCCPU, MAXTL_MAX, 0,
                             vmstate_trap_state, trap_state),
        {
            .name = "xcc",
            .version_id = 0,
            .size = sizeof(uint32_t),
            .info = &vmstate_xcc,
            .flags = VMS_SINGLE,
            .offset = 0,
        },
        VMSTATE_UINT32(env.asi, SPARCCPU),
        VMSTATE_UINT32(env.pstate, SPARCCPU),
        VMSTATE_UINT32(env.tl, SPARCCPU),
        VMSTATE_UINT32(env.cansave, SPARCCPU),
        VMSTATE_UINT32(env.canrestore, SPARCCPU),
        VMSTATE_UINT32(env.otherwin, SPARCCPU),
        VMSTATE_UINT32(env.wstate, SPARCCPU),
        VMSTATE_UINT32(env.cleanwin, SPARCCPU),
        VMSTATE_UINT64_ARRAY(env.agregs, SPARCCPU, 8),
        VMSTATE_UINT64_ARRAY(env.bgregs, SPARCCPU, 8),
        VMSTATE_UINT64_ARRAY(env.igregs, SPARCCPU, 8),
        VMSTATE_UINT64_ARRAY(env.mgregs, SPARCCPU, 8),
        VMSTATE_UNUSED(4), /* was unused high half of uint64_t fprs */
        VMSTATE_UINT32(env.fprs, SPARCCPU),
        VMSTATE_UINT64(env.tick_cmpr, SPARCCPU),
        VMSTATE_UINT64(env.stick_cmpr, SPARCCPU),
        VMSTATE_CPU_TIMER(env.tick, SPARCCPU),
        VMSTATE_CPU_TIMER(env.stick, SPARCCPU),
        VMSTATE_UINT64(env.gsr, SPARCCPU),
        VMSTATE_UINT32(env.gl, SPARCCPU),
        VMSTATE_UINT64(env.hpstate, SPARCCPU),
        VMSTATE_UINT64_ARRAY(env.htstate, SPARCCPU, MAXTL_MAX),
        VMSTATE_UINT64(env.hintp, SPARCCPU),
        VMSTATE_UINT64(env.htba, SPARCCPU),
        VMSTATE_UINT64(env.hver, SPARCCPU),
        VMSTATE_UINT64(env.hstick_cmpr, SPARCCPU),
        VMSTATE_UINT64(env.ssr, SPARCCPU),
        VMSTATE_CPU_TIMER(env.hstick, SPARCCPU),
        /* On SPARC32 env.psrpil and env.cwp are migrated as part of the PSR */
        VMSTATE_UINT32(env.psrpil, SPARCCPU),
        {
            .name = "env.cwp",
            .version_id = 0,
            .size = sizeof(uint32_t),
            .info = &vmstate_cwp,
            .flags = VMS_SINGLE,
            .offset = 0,
        },
#endif
        VMSTATE_END_OF_LIST()
    },
#ifndef TARGET_SPARC64
    .subsections = (const VMStateDescription * const []) {
        &vmstate_fq,
        &vmstate_fp_pending,
        &vmstate_mbus_stalled,
        &vmstate_solaris_idle_mp,
        &vmstate_sbuf_diag,
        &vmstate_cache_diag,
        NULL
    },
#else
    .subsections = (const VMStateDescription * const []) {
        &vmstate_sparc64_irq,
        &vmstate_solaris_idle_mp,
        &vmstate_sparc64_ivec_out,
        &vmstate_sparc64_ivec_queue,
        NULL
    },
#endif

};
