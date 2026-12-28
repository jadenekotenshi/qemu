/*
 * Calls of user programs that the board answers itself
 *
 * A user program makes software trap TT_HOSTCALL ("ta 0x4c") to reach a
 * service of the host, such as its OpenGL (hw/sparc/sun4m_hostcall.c).
 * With a board that takes it the guest's kernel never sees the trap.
 * Solaris 7 has no use for it: there a program that makes it gets SIGILL.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto.h"

void HELPER(hostcall)(CPUSPARCState *env)
{
    CPUState *cs = env_cpu(env);

    if (!env_archcpu(env)->hostcall(env)) {
        cs->exception_index = TT_TRAP + TT_HOSTCALL;
        cpu_loop_exit(cs);
    }
}
