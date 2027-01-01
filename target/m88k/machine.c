/*
 * Motorola 88000 CPU migration
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "migration/cpu.h"
#include "migration/vmstate.h"

static int m88k_cpu_post_load(void *opaque, int version_id)
{
    M88KCPU *cpu = opaque;
    CPUM88KState *env = &cpu->env;

    /* These also set up fp_status */
    m88k_set_fpsr(env, env->fpsr);
    m88k_set_fpcr(env, env->fpcr);
    return 0;
}

const VMStateDescription vmstate_m88k_cpu = {
    .name = "cpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = m88k_cpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(parent_obj, M88KCPU, 0, vmstate_cpu_common, CPUState),
        VMSTATE_UINT32_ARRAY(env.r, M88KCPU, 32),
        VMSTATE_UINT32(env.pc, M88KCPU),
        VMSTATE_UINT32(env.jmp_pc, M88KCPU),
        VMSTATE_UINT32(env.dflag, M88KCPU),
        VMSTATE_UINT32(env.cf, M88KCPU),
        VMSTATE_UINT32_ARRAY(env.cr, M88KCPU, M88K_NR_CR),
        VMSTATE_UINT32_ARRAY(env.fcr, M88KCPU, M88K_NR_FCR),
        VMSTATE_UINT32(env.fpsr, M88KCPU),
        VMSTATE_UINT32(env.fpcr, M88KCPU),
        VMSTATE_BOOL(env.irq, M88KCPU),
        VMSTATE_BOOL(env.idle, M88KCPU),
        VMSTATE_TIMER_PTR(idle_timer, M88KCPU),
        VMSTATE_END_OF_LIST()
    }
};
