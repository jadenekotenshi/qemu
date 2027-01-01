/*
 * Solaris 2.x on sun4m: halt the CPU in the idle loop
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen <hc@wsh.no>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * With one CPU, the idle thread of Solaris 2.5.1 to 9 runs this loop in
 * idle() at interrupt level 0:
 *
 *   while (ncpus == 1) {
 *       if (CPU->cpu_disp.disp_nrunnable != 0)
 *           swtch();
 *       else
 *           (*idle_cpu)();                   <- the translator's hook
 *   }
 *
 * idle_cpu is the CPU module's way to stop the processor. Only the
 * microSPARC-II module sets it, to a function that asks the power
 * management driver (pmc) to write the APC register, which QEMU turns
 * into a halt. On every other CPU, the SuperSPARC of the SPARCstation 10
 * and 20 among them, it is a function that just returns, so the loop
 * spins and keeps a host core busy.
 *
 * The translator finds the call through idle_cpu by the instructions
 * around it (gen_solaris_idle() in translate.c), and takes from them the
 * register and offset by which the loop loads disp_nrunnable. At the call
 * it calls helper_solaris_idle(), which halts the CPU when disp_nrunnable
 * is 0, interrupts are enabled at level 0 and none is pending, which is
 * where idle_cpu exists to stop the processor. On a machine with one CPU
 * only an interrupt handler can then make a thread runnable, and the board
 * turns this on only for one CPU (with more, Solaris runs another loop: see
 * solaris_idle_mp.c). The helper reads disp_nrunnable again, as an interrupt
 * may have come since the loop loaded it.
 *
 * The CPU goes on at the call after the next interrupt (the clock ticks
 * at 100 Hz), so idle_cpu still runs when the loop finds no work, and the
 * guest counts its idle time as before.
 *
 * As in sunos_idle.c, the loop spins on for 100 us before the first halt,
 * as a disk request often completes that soon.
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto.h"
#include "qemu/rcu.h"
#include "system/memory.h"
#include "trace.h"

/*
 * Spin on for this long after the loop first found no work. A round that
 * comes more than SOLARIS_IDLE_GAP_NS after the one before means that the
 * guest left the loop between them.
 */
#define SOLARIS_IDLE_POLL_NS  (100 * SCALE_US)
#define SOLARIS_IDLE_GAP_NS   (20 * SCALE_US)

static bool solaris_idle_polled(CPUSPARCState *env)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now - env->solaris_idle_last > SOLARIS_IDLE_GAP_NS) {
        env->solaris_idle_since = now;
    }
    env->solaris_idle_last = now;
    return now - env->solaris_idle_since >= SOLARIS_IDLE_POLL_NS;
}

/*
 * The host address of the kernel's word at addr, or NULL if it is not in
 * RAM. The kernel maps its CPU structures for good, so this is looked up
 * once (by a page table walk: another CPU may have flushed the TLB entry
 * since the loop's load).
 */
uint32_t *sparc_solaris_idle_host(CPUSPARCState *env, target_ulong addr)
{
    CPUState *cs = env_cpu(env);
    MemoryRegion *mr;
    hwaddr pa, xlat, len = 4;

    if (env->solaris_idle_nr && env->solaris_idle_va == addr) {
        return env->solaris_idle_nr;
    }
    if (addr & 3) {
        return NULL;
    }
    if (env->mmuregs[0] & MMU_E) {
        pa = sparc_cpu_get_phys_addr_debug(cs, addr);
        if (pa == -1) {
            return NULL;
        }
    } else {
        /*
         * MMU off: data addresses are physical. (The debug lookup tries an
         * instruction fetch first, which boot mode takes from the PROM.)
         */
        pa = addr;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(cs->as, pa, &xlat, &len, false,
                                 MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) || memory_region_is_ram_device(mr) ||
        len < 4) {
        return NULL;
    }
    env->solaris_idle_va = addr;
    env->solaris_idle_nr = qemu_map_ram_ptr(mr->ram_block, xlat);
    return env->solaris_idle_nr;
}

/* Read a 4-byte kernel variable; false if it is not in RAM */
static bool solaris_idle_read(CPUSPARCState *env, target_ulong addr,
                              uint32_t *val)
{
    uint32_t *host = sparc_solaris_idle_host(env, addr);

    if (!host) {
        return false;
    }
    *val = be32_to_cpu(qatomic_read(host));
    return true;
}

/*
 * Solaris is at the call through idle_cpu in its idle loop. Halt until the
 * next interrupt when no thread is runnable, and go on at the call then.
 */
void HELPER(solaris_idle)(CPUSPARCState *env, target_ulong pc,
                          target_ulong nrunnable)
{
    CPUState *cs = env_cpu(env);
    uint32_t val;

    /* Interrupts are enabled and none is pending */
    if (!env->psret || env->psrpil ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_HARD)) {
        return;
    }
    if (!solaris_idle_read(env, nrunnable, &val) || val) {
        return;
    }
    if (!solaris_idle_polled(env)) {
        return;
    }

    trace_sparc_solaris_idle(pc);
    env->pc = pc;
    env->npc = pc + 4;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * Solaris 2.1 and 2.2 have no idle_cpu. Their idle thread spins on the
 * dispatcher's own state:
 *
 *   2.1:  while (!(dqactmap & (1 << CPU->cpu_id)))   no thread for us
 *             ;
 *   2.2:  while (ncpus == 1) {
 *             if (CPU->cpu_disp.disp_nrunnable != 0)
 *                 swtch();
 *         }
 *
 * The translator finds the annulled branch back to the top of the loop
 * (gen_solaris_early_idle() in translate.c). At it, this helper halts the
 * CPU when the loop has nothing to do: (*work & mask) is 0 and, in 2.2,
 * ncpus is 1. Then, as above, interrupts must be enabled at level 0 with
 * none pending. The CPU goes on at the branch after the next interrupt,
 * with the condition codes the loop set, so the loop runs its round as
 * before.
 */
void HELPER(solaris_early_idle)(CPUSPARCState *env, target_ulong pc,
                                target_ulong work, target_ulong mask,
                                target_ulong ncpus)
{
    CPUState *cs = env_cpu(env);
    uint32_t val;

    /* Interrupts are enabled and none is pending */
    if (!env->psret || env->psrpil ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_HARD)) {
        return;
    }
    if (!sparc_idle_read(env, work, 4, &val) || (val & mask)) {
        return;
    }
    if (ncpus && (!sparc_idle_read(env, ncpus, 4, &val) || val != 1)) {
        return;
    }
    if (!solaris_idle_polled(env)) {
        return;
    }

    trace_sparc_solaris_idle(pc);
    env->pc = pc;
    env->npc = pc + 4;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}
