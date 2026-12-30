/*
 * MIPS: give the delay loops of a guest the speed of its real CPU
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * NEWS-OS measures its CPU at boot: it runs the loop of its DELAY() a
 * million times and divides by the milliseconds that passed. TCG runs the
 * loop in less than a tick of the clock, and the kernel dies of a division
 * by zero. All its later delays depend on the result too.
 *
 * So the translator finds such loops (gen_delay_loop()), which do nothing
 * but count a register down, and calls helper_delay_loop() in each round.
 * The helper takes as many rounds off the register as the real CPU, at
 * delay_loop_hz, had done since the round before. The loop stays a loop:
 * interrupts come in as always.
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "exec/helper-proto.h"

/* After such a gap this is another loop, or the host was busy elsewhere */
#define DELAY_LOOP_GAP_NS   SCALE_MS

/*
 * count is the register before the round at pc takes one off it, and
 * cycles what a round costs. Return what the register shall be instead.
 */
target_ulong HELPER(delay_loop)(CPUMIPSState *env, target_ulong count,
                                target_ulong pc, uint32_t cycles)
{
    MIPSCPU *cpu = env_archcpu(env);
    int64_t round = (int64_t)cycles * NANOSECONDS_PER_SECOND /
                    cpu->delay_loop_hz;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t n = (int32_t)count;
    int64_t done;

    if (cpu->delay_loop_pc != pc ||
        now - cpu->delay_loop_last > DELAY_LOOP_GAP_NS) {
        cpu->delay_loop_pc = pc;
        cpu->delay_loop_last = now;
    }
    if (n <= 0) {
        return count;
    }
    done = (now - cpu->delay_loop_last) / round;
    cpu->delay_loop_last += done * round;
    /* the loop itself takes one off */
    n = n + 1 - done;
    if (n <= 1) {
        cpu->delay_loop_pc = 0;
        n = 1;
    }
    return (target_long)(int32_t)n;
}
