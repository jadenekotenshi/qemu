/*
 * SunOS 4.0 on the Sun386i: halt the CPU in the idle loop
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * SunOS 4.0 has no hlt.  With nothing to run it spins in swtch(), so an idle
 * guest keeps a host core busy.  One round of that loop is:
 *
 *   top:   if (whichqs) ...                  a process to run
 *          ...
 *          if (qrunflag & 1) ...             run the STREAMS queues
 *          ...
 *          idleflag = 1; spl0(); nop;        <- the translator's hook
 *          idleflag = 0; goto top;
 *
 * The translator calls helper_sunos_idle() after a nop with a "movb" behind
 * it.  The helper looks at the instructions around it, takes the addresses
 * of the two variables from them, and halts the CPU when both are 0,
 * interrupts are enabled and none is pending.  Only an interrupt can change
 * that.  The CPU goes on after the nop then, so the guest counts its idle
 * time as before.
 *
 * Waking a host thread takes longer than a gap in the work often lasts, as
 * when a disk request completes at once.  So the loop spins on for 100 us
 * before the first halt, as KVM's halt polling does.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto.h"

/*
 * Spin on for this long after the loop first found no work.  A round that
 * comes more than SUNOS_IDLE_GAP_NS after the one before means that the
 * guest left the loop between them.
 */
#define SUNOS_IDLE_POLL_NS  (100 * SCALE_US)
#define SUNOS_IDLE_GAP_NS   (20 * SCALE_US)

/* The code around the nop */
#define BEFORE  53              /* testb $1, qrunflag */
#define AFTER   13              /* nop; movb $0, idleflag; jmp top */

static bool sunos_idle_polled(CPUX86State *env)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now - env->sunos_idle_last > SUNOS_IDLE_GAP_NS) {
        env->sunos_idle_since = now;
    }
    env->sunos_idle_last = now;
    return now - env->sunos_idle_since >= SUNOS_IDLE_POLL_NS;
}

/* Nothing to run, at the end of the idle loop?  nop: where the nop is. */
static bool sunos_idle_no_work(CPUState *cs, uint32_t nop)
{
    uint8_t c[BEFORE + AFTER], t[7], qrunflag;
    uint8_t *p = c + BEFORE;
    uint32_t whichqs;

    if (cpu_memory_rw_debug(cs, nop - BEFORE, c, sizeof(c), false) ||
        lduw_le_p(c) != 0x05f6 || c[6] != 1 ||          /* testb $1, mem */
        lduw_le_p(p - 12) != 0x05c6 || p[-6] != 1 ||    /* movb $1, mem */
        p[-5] != 0xe8 ||                                /* call */
        lduw_le_p(p + 1) != 0x05c6 || p[7] != 0 ||      /* movb $0, mem */
        ldl_le_p(p + 3) != ldl_le_p(p - 10) ||
        p[8] != 0xe9) {                                 /* jmp */
        return false;
    }
    if (cpu_memory_rw_debug(cs, nop + AFTER + ldl_le_p(p + 9), t, sizeof(t),
                            false) ||
        lduw_le_p(t) != 0xbc0f || t[2] != 0x35) {       /* bsf mem, %esi */
        return false;
    }
    return !cpu_memory_rw_debug(cs, ldl_le_p(t + 3), &whichqs, 4, false) &&
           !whichqs &&
           !cpu_memory_rw_debug(cs, ldl_le_p(c + 2), &qrunflag, 1, false) &&
           !(qrunflag & 1);
}

/* eip is already after the nop */
void HELPER(sunos_idle)(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    if (!(env->eflags & IF_MASK) ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_HARD) ||
        !sunos_idle_no_work(cs, env->segs[R_CS].base + env->eip - 1) ||
        !sunos_idle_polled(env)) {
        return;
    }
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}
