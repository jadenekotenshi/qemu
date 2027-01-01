/*
 * Motorola 88000 CPU
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "exec/translation-block.h"
#include "fpu/softfloat-helpers.h"
#include "accel/tcg/cpu-ops.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysemu-cpu-ops.h"
#include "tcg/tcg.h"

static void m88k_cpu_set_pc(CPUState *cs, vaddr value)
{
    CPUM88KState *env = cpu_env(cs);

    env->pc = value;
    env->dflag = 0;
}

static vaddr m88k_cpu_get_pc(CPUState *cs)
{
    return cpu_env(cs)->pc;
}

static TCGTBCPUState m88k_get_tb_cpu_state(CPUState *cs)
{
    CPUM88KState *env = cpu_env(cs);

    return (TCGTBCPUState) {
        .pc = env->pc,
        .flags = (env->cr[CR_PSR] & TB_FLAGS_PSR) |
                 (env->dflag ? TB_FLAGS_DFLAG : 0),
    };
}

static void m88k_cpu_synchronize_from_tb(CPUState *cs,
                                         const TranslationBlock *tb)
{
    tcg_debug_assert(!tcg_cflags_has(cs, CF_PCREL));
    cpu_env(cs)->pc = tb->pc;
}

static void m88k_restore_state_to_opc(CPUState *cs,
                                      const TranslationBlock *tb,
                                      const uint64_t *data)
{
    CPUM88KState *env = cpu_env(cs);

    env->pc = data[0];
    env->dflag = data[1];
    env->insn = data[2];
}

static bool m88k_cpu_has_work(CPUState *cs)
{
    CPUM88KState *env = cpu_env(cs);

    return !env->idle || m88k_irq_pending(env);
}

static int m88k_cpu_mmu_index(CPUState *cs, bool ifetch)
{
    bool super = m88k_is_super(cpu_env(cs));

    if (ifetch) {
        return super ? MMU_CODE_SUPER_IDX : MMU_CODE_USER_IDX;
    }
    return super ? MMU_DATA_SUPER_IDX : MMU_DATA_USER_IDX;
}

static void m88k_disas_set_info(const CPUState *cpu, disassemble_info *info)
{
    info->endian = BFD_ENDIAN_BIG;
    info->print_insn = print_insn_m88k;
}

void m88k_set_psr(CPUM88KState *env, uint32_t val)
{
    env->cf = !!(val & PSR_C);
    env->cr[CR_PSR] = (val & PSR_WMASK & ~PSR_C) | PSR_SFD2_7;
}

void m88k_set_fpsr(CPUM88KState *env, uint32_t val)
{
    env->fpsr = val & FPSR_MASK;
    /* Softfloat is faster as long as it knows that inexact is already set */
    set_float_exception_flags(env->fpsr & FPSR_INX ? float_flag_inexact : 0,
                              &env->fp_status);
}

void m88k_set_fpcr(CPUM88KState *env, uint32_t val)
{
    static const FloatRoundMode mode[] = {
        float_round_nearest_even,
        float_round_to_zero,
        float_round_down,
        float_round_up,
    };

    env->fpcr = val & FPCR_MASK;
    set_float_rounding_mode(mode[env->fpcr >> FPCR_RM_SHIFT],
                            &env->fp_status);
}

static void m88k_cpu_reset_hold(Object *obj, ResetType type)
{
    CPUState *cs = CPU(obj);
    M88KCPU *cpu = M88K_CPU(cs);
    M88KCPUClass *mcc = M88K_CPU_GET_CLASS(obj);
    CPUM88KState *env = &cpu->env;
    bool irq = env->irq;

    if (mcc->parent_phases.hold) {
        mcc->parent_phases.hold(obj, type);
    }

    memset(env, 0, offsetof(CPUM88KState, end_reset_fields));

    /* The level of the line belongs to the device which drives it */
    env->irq = irq;

    /* Version 0xb, master */
    env->cr[CR_PID] = (0xb << 1) | 1;
    m88k_set_psr(env, PSR_MODE | PSR_SFD1 | PSR_IND | PSR_SFRZ);

    /*
     * NaNs, infinities and denormalized numbers never get into softfloat:
     * such an operand, or a result, is an exception for software.
     */
    set_float_detect_tininess(float_tininess_before_rounding, &env->fp_status);
    set_float_2nan_prop_rule(float_2nan_prop_s_ab, &env->fp_status);
    set_float_default_nan_pattern(0b01000000, &env->fp_status);
    m88k_set_fpcr(env, 0);
    m88k_set_fpsr(env, 0);

    timer_del(cpu->idle_timer);
    cs->exception_index = -1;
}

static void m88k_cpu_set_irq(void *opaque, int irq, int level)
{
    CPUState *cs = opaque;

    cpu_env(cs)->irq = level;
    if (level) {
        cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
    }
}

static void m88k_cpu_idle_timeout(void *opaque)
{
    CPUState *cs = opaque;

    cpu_env(cs)->idle = false;
    qemu_cpu_kick(cs);
}

static void m88k_cpu_realizefn(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    M88KCPUClass *mcc = M88K_CPU_GET_CLASS(dev);
    Error *local_err = NULL;

    cpu_common_realize(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    qemu_init_vcpu(cs);
    cpu_reset(cs);

    mcc->parent_realize(dev, errp);
}

static void m88k_cpu_initfn(Object *obj)
{
    M88KCPU *cpu = M88K_CPU(obj);

    qdev_init_gpio_in(DEVICE(obj), m88k_cpu_set_irq, 1);
    cpu->idle_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, m88k_cpu_idle_timeout,
                                   cpu);
}

static void m88k_cpu_finalize(Object *obj)
{
    timer_free(M88K_CPU(obj)->idle_timer);
}

static ObjectClass *m88k_cpu_class_by_name(const char *cpu_model)
{
    g_autofree char *name = g_strdup_printf(M88K_CPU_TYPE_NAME("%s"),
                                            cpu_model);

    return object_class_by_name(name);
}

static const Property m88k_cpu_properties[] = {
    /* Let the host sleep while the guest only waits for something */
    DEFINE_PROP_BOOL("idle-detect", M88KCPU, idle_detect, true),
};

static const struct SysemuCPUOps m88k_sysemu_ops = {
    .has_work = m88k_cpu_has_work,
    .translate_for_debug = m88k_cpu_translate_for_debug,
};

static const TCGCPUOps m88k_tcg_ops = {
    .guest_default_memory_order = 0,
    .mttcg_supported = true,

    .initialize = m88k_translate_init,
    .translate_code = m88k_translate_code,
    .get_tb_cpu_state = m88k_get_tb_cpu_state,
    .synchronize_from_tb = m88k_cpu_synchronize_from_tb,
    .restore_state_to_opc = m88k_restore_state_to_opc,
    .mmu_index = m88k_cpu_mmu_index,

    .tlb_fill = m88k_cpu_tlb_fill,
    .pointer_wrap = cpu_pointer_wrap_uint32,
    .cpu_exec_interrupt = m88k_cpu_exec_interrupt,
    .cpu_exec_reset = cpu_reset,
    .do_interrupt = m88k_cpu_do_interrupt,
    .do_transaction_failed = m88k_cpu_do_transaction_failed,
    .do_unaligned_access = m88k_cpu_do_unaligned_access,
};

static void m88k_cpu_class_init(ObjectClass *oc, const void *data)
{
    M88KCPUClass *mcc = M88K_CPU_CLASS(oc);
    CPUClass *cc = CPU_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    device_class_set_parent_realize(dc, m88k_cpu_realizefn,
                                    &mcc->parent_realize);
    resettable_class_set_parent_phases(rc, NULL, m88k_cpu_reset_hold, NULL,
                                       &mcc->parent_phases);
    device_class_set_props(dc, m88k_cpu_properties);
    dc->vmsd = &vmstate_m88k_cpu;

    cc->class_by_name = m88k_cpu_class_by_name;
    cc->exception_name = m88k_exception_name;
    cc->dump_state = m88k_cpu_dump_state;
    cc->set_pc = m88k_cpu_set_pc;
    cc->get_pc = m88k_cpu_get_pc;
    cc->gdb_core_xml_file = "m88k-core.xml";
    cc->gdb_read_register = m88k_cpu_gdb_read_register;
    cc->gdb_write_register = m88k_cpu_gdb_write_register;
    cc->sysemu_ops = &m88k_sysemu_ops;
    cc->disas_set_info = m88k_disas_set_info;
    cc->tcg_ops = &m88k_tcg_ops;
}

static const TypeInfo m88k_cpu_types[] = {
    {
        .name = TYPE_M88K_CPU,
        .parent = TYPE_CPU,
        .instance_size = sizeof(M88KCPU),
        .instance_align = __alignof(M88KCPU),
        .instance_init = m88k_cpu_initfn,
        .instance_finalize = m88k_cpu_finalize,
        .abstract = true,
        .class_size = sizeof(M88KCPUClass),
        .class_init = m88k_cpu_class_init,
    },
    {
        .name = M88K_CPU_TYPE_NAME("mc88100"),
        .parent = TYPE_M88K_CPU,
    },
};

DEFINE_TYPES(m88k_cpu_types)
