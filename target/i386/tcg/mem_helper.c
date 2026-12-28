/*
 *  x86 memory access helpers
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "cpu.h"
#ifdef TARGET_IA64
#include "target/ia64/ia32/mem-helper-adapter.h"
#endif
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "qemu/int128.h"
#include "qemu/atomic128.h"
#include "tcg/tcg.h"
#include "helper-tcg.h"

#ifndef X86_CPU_ARCH_ENV
#define X86_CPU_ARCH_ENV(env) (env)
#endif

/*
 * A string instruction's operand ends at offset END, past the limit of
 * segment SEG.  That is a fault, unless SEG is an expand-down data segment,
 * which holds the offsets above its limit.  Some guests use the fault: the
 * QNX 4 kernel copies messages through a 4 KB window segment and moves the
 * window to the next page on the #GP.
 */
void HELPER(seg_limit_fault)(CPUX86State *env, uint32_t seg,
                             target_ulong end, uint32_t size)
{
    SegmentCache *sc = &env->segs[seg];
    target_ulong start = end - (size - 1);

    if ((sc->flags & (DESC_S_MASK | DESC_CS_MASK | DESC_E_MASK)) ==
        (DESC_S_MASK | DESC_E_MASK)) {
        target_ulong top = (sc->flags & DESC_B_MASK) ? 0xffffffff : 0xffff;

        if (start > sc->limit && end <= top) {
            return;
        }
    }
    raise_exception_err_ra(env, seg == R_SS ? EXCP0C_STACK : EXCP0D_GPF, 0,
                           GETPC());
}

void HELPER(boundw)(CPUX86State *env, target_ulong a0, int v)
{
    int low, high;

    low = cpu_ldsw_le_data_ra(X86_CPU_ARCH_ENV(env), a0, GETPC());
    high = cpu_ldsw_le_data_ra(X86_CPU_ARCH_ENV(env), a0 + 2, GETPC());
    v = (int16_t)v;
    if (v < low || v > high) {
        if (env->hflags & HF_MPX_EN_MASK) {
            env->bndcs_regs.sts = 0;
        }
        raise_exception_ra(env, EXCP05_BOUND, GETPC());
    }
}

void HELPER(boundl)(CPUX86State *env, target_ulong a0, int v)
{
    int low, high;

    low = cpu_ldl_le_data_ra(X86_CPU_ARCH_ENV(env), a0, GETPC());
    high = cpu_ldl_le_data_ra(X86_CPU_ARCH_ENV(env), a0 + 4, GETPC());
    if (v < low || v > high) {
        if (env->hflags & HF_MPX_EN_MASK) {
            env->bndcs_regs.sts = 0;
        }
        raise_exception_ra(env, EXCP05_BOUND, GETPC());
    }
}
