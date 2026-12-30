/*
 * Run the code of a slow ROM at a fixed speed
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * A boot PROM may count loops for its time limits, so that it fails its own
 * self-tests on a processor that is too fast.  The translator calls this
 * helper before each instruction in the pages that the machine named in
 * slow_code_addr and slow_code_size.  It waits until slow_code_ns have gone
 * by for each instruction before this one.
 */

#include "qemu/osdep.h"
#include "qemu/processor.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "exec/helper-proto.h"

/* Later than this, as after an interrupt handler elsewhere: don't catch up */
#define SLOW_CODE_LATE_NS   (20 * SCALE_US)

void HELPER(slow_code)(CPUX86State *env)
{
    int64_t now = get_clock();

    if (now - env->slow_code_next > SLOW_CODE_LATE_NS) {
        env->slow_code_next = now;
    }
    while (now < env->slow_code_next) {
        cpu_relax();
        now = get_clock();
    }
    env->slow_code_next += env->slow_code_ns;
}
