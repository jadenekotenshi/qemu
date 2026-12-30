/*
 * m68k: give the delay loops of a guest the speed of its real CPU
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * The 68030 kernels of NEWS-OS measure their CPU at boot: they run the loop
 * of their DELAY() a million times and divide by the milliseconds that
 * passed. TCG runs the loop in less than a tick of the clock, and the kernel
 * dies of a division by zero. All its later delays depend on the result too.
 *
 * So the translator finds that loop (gen_delay_loop()), which does nothing
 * but count a register down, and calls helper_delay_loop() in each round.
 * The helper takes as many rounds off the register as the real CPU, at
 * delay_loop_hz, had done since the round before. The loop stays a loop:
 * interrupts come in as always. target/mips/tcg/delay_loop.c is the same for
 * the R3000 models.
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "exec/helper-proto.h"

/* After such a gap this is another loop, or the host was busy elsewhere */
#define DELAY_LOOP_GAP_NS   SCALE_MS

/* subql #1,%dn and a bgts that is taken, from the 68030's cache */
#define DELAY_LOOP_CYCLES   8

/*
 * count is the register before the round at pc takes one off it. Return
 * what the register shall be instead.
 */
uint32_t HELPER(delay_loop)(CPUM68KState *env, uint32_t count, uint32_t pc)
{
    M68kCPU *cpu = env_archcpu(env);
    int64_t round = DELAY_LOOP_CYCLES * NANOSECONDS_PER_SECOND /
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
    return n;
}
