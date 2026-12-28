/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Alpha emulation helpers for QEMU.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "system/address-spaces.h"

#include "accel/tcg/cpu-loop.h"
#include "exec/helper-proto.h"
#include "hw/core/irq.h"
#include "system/replay.h"
#include "system/runstate.h"
#include "system/tcg.h"
#include "fpu/softfloat.h"
#include "cpu.h"
#include "ipregs.h"
#include "internals.h"
#include "syndrome.h"

void do_raise_exception(CPUAlphaState *env, int excp, uint32_t syndrome)
{
    CPUState *cs = env_cpu(env);

    assert(!excp_is_internal(excp));
    cs->exception_index = excp;
    env->exception.syndrome = syndrome;
    cpu_loop_exit(cs);
}

void do_raise_exception_ra(CPUAlphaState *env, int excp, uint32_t syndrome,
                           uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    cpu_restore_state(cs, ra);
    do_raise_exception(env, excp, syndrome);
}

uint64_t HELPER(get_ip_reg)(CPUAlphaState *env, const void *rip)
{
    const AlphaIPRegInfo *ri = rip;
    uint64_t res;

    if ((ri->type & (ALPHA_IP_IO | ALPHA_IP_NO_BQL)) == ALPHA_IP_IO) {
        BQL_LOCK_GUARD();
        res = (*ri->readfn)(env, ri);
    } else {
        res = (*ri->readfn)(env, ri);
    }
    return res;
}

void HELPER(set_ip_reg)(CPUAlphaState *env, const void *rip, uint64_t value)
{
    const AlphaIPRegInfo *ri = rip;

    if ((ri->type & (ALPHA_IP_IO | ALPHA_IP_NO_BQL)) == ALPHA_IP_IO) {
        BQL_LOCK_GUARD();
        (*ri->writefn)(env, ri, value);
    } else {
        (*ri->writefn)(env, ri, value);
    }
}

void HELPER(unaligned_access)(CPUAlphaState *env, uint64_t addr,
                              uint32_t access_type, uint32_t mmu_idx)
{
    alpha_cpu_do_unaligned_access(env_cpu(env), addr, access_type,
                                  mmu_idx, GETPC());
}

G_NORETURN void HELPER(raise_exception)(CPUAlphaState *env,
                                        uint32_t excp, uint32_t syndrome)
{
    do_raise_exception_ra(env, excp, syndrome, GETPC());
}

void HELPER(rebuild_hflags)(CPUAlphaState *env)
{
    alpha_rebuild_hflags(env);
}

uint64_t HELPER(rpcc)(CPUAlphaState *env)
{
    return alpha_read_cyclecounter(env);
}

/*
 * CALL_PAL and HW_REI go straight on to the next translation block. Every
 * system call has both, and the way through cpu_exec_loop() costs several
 * times what the PALcode between them does. The debugger and record/replay
 * look at exceptions there: they still get them.
 */
static bool pal_needs_exception(CPUState *cs)
{
    return unlikely(cs->excp_watch || cpu_single_stepping(cs) ||
                    replay_mode != REPLAY_MODE_NONE);
}

void HELPER(call_pal)(CPUAlphaState *env, uint32_t syndrome)
{
    CPUState *cs = env_cpu(env);

    cs->exception_index = EXCP_CALL_PAL;
    env->exception.syndrome = syndrome;
    if (pal_needs_exception(cs)) {
        cpu_loop_exit(cs);
    }
    alpha_cpu_do_pal_switch(cs);
}

void HELPER(hw_rei)(CPUAlphaState *env, uint64_t new_pc)
{
    CPUState *cs = env_cpu(env);

    cs->exception_index = EXCP_HW_REI;
    env->exception.syndrome = syn_uncategorized();
    env->exception.vaddress = new_pc;
    if (pal_needs_exception(cs)) {
        cpu_loop_exit(cs);
    }
    alpha_cpu_do_pal_switch(cs);

    /*
     * Interrupts wait while the CPU is in PALmode. They come before the
     * fetch of the next instruction, which may fault: Windows NT 4.0 hangs
     * at its start if it gets the page fault first. The lookup of the next
     * TB does that fetch, so look for interrupts in cpu_exec_loop() now.
     */
    if (qatomic_read(&cs->interrupt_request)) {
        cpu_loop_exit_noexc(cs);
    }
}

/*
 * Raise an internal-to-QEMU exception. This is limited to only
 * those EXCP values which are special cases for QEMU to interrupt
 * execution and not to be used for exceptions which are passed to
 * the guest.
 */
G_NORETURN void HELPER(raise_exception_internal)(CPUAlphaState *env,
                                                 uint32_t excp,
                                                 uint32_t syndrome)
{
    CPUState *cs = env_cpu(env);

    assert(excp_is_internal(excp));
    cs->exception_index = excp;
    env->exception.syndrome = syndrome;
    cpu_loop_exit(cs);
}
