/*
 * Motorola 88000 gdb server stub
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "gdbstub/helpers.h"

/*
 * The layout that GDB has always had for the 88000: the general registers,
 * psr, fpsr, fpcr, and the addresses in the pipeline.
 */
enum {
    REG_PSR = 32, REG_FPSR, REG_FPCR, REG_SXIP, REG_SNIP, REG_SFIP,
};

int m88k_cpu_gdb_read_register(CPUState *cs, GByteArray *buf, int n)
{
    CPUM88KState *env = cpu_env(cs);
    uint32_t next = env->dflag ? env->jmp_pc : env->pc + 4;

    switch (n) {
    case 0 ... 31:
        return gdb_get_reg32(buf, env->r[n]);
    case REG_PSR:
        return gdb_get_reg32(buf, m88k_get_psr(env));
    case REG_FPSR:
        return gdb_get_reg32(buf, env->fpsr);
    case REG_FPCR:
        return gdb_get_reg32(buf, env->fpcr);
    case REG_SXIP:
        return gdb_get_reg32(buf, env->pc);
    case REG_SNIP:
        return gdb_get_reg32(buf, next);
    case REG_SFIP:
        return gdb_get_reg32(buf, next + 4);
    }
    return 0;
}

int m88k_cpu_gdb_write_register(CPUState *cs, uint8_t *buf, int n)
{
    CPUM88KState *env = cpu_env(cs);
    uint32_t val = ldl_be_p(buf);

    switch (n) {
    case 0:
        break;
    case 1 ... 31:
        env->r[n] = val;
        break;
    case REG_PSR:
        m88k_set_psr(env, val);
        break;
    case REG_FPSR:
        m88k_set_fpsr(env, val);
        break;
    case REG_FPCR:
        m88k_set_fpcr(env, val);
        break;
    case REG_SXIP:
        if (env->pc != (val & ~3)) {
            env->pc = val & ~3;
            env->dflag = 0;
        }
        break;
    case REG_SNIP:
        env->jmp_pc = val & ~3;
        env->dflag = env->jmp_pc != env->pc + 4;
        break;
    case REG_SFIP:
        break;
    default:
        return 0;
    }
    return 4;
}
