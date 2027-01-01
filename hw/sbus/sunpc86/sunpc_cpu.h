/*
 * The SunPC card's 5x86: 86Box's 386/486 interpreter behind a small interface
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SUNPC_CPU_H
#define SUNPC_CPU_H

#include <stdbool.h>
#include <stdint.h>

/* The core keeps its state in globals: there can be one per process. */
typedef struct SunPCCPUOps {
    /* physical memory; an access of 2 or 4 bytes is within one page */
    uint32_t (*mem_read)(void *opaque, uint32_t addr, unsigned size);
    void (*mem_write)(void *opaque, uint32_t addr, uint32_t val,
                      unsigned size);
    uint32_t (*io_read)(void *opaque, uint16_t port, unsigned size);
    void (*io_write)(void *opaque, uint16_t port, uint32_t val,
                     unsigned size);
    int (*intack)(void *opaque);        /* the vector, or -1 */
    void (*halt)(void *opaque);         /* wait for an interrupt */
    void (*ferr)(void *opaque);         /* the FERR# pin goes active */
} SunPCCPUOps;

void sunpc_cpu_init(const SunPCCPUOps *ops, void *opaque);
void sunpc_cpu_reset(void);
/* run for about CLOCKS clock cycles */
void sunpc_cpu_run(int clocks);
/* leave sunpc_cpu_run() after this instruction */
void sunpc_cpu_stop(void);
/* the INTR pin, from any thread */
void sunpc_cpu_set_intr(bool level);
bool sunpc_cpu_intr_enabled(void);
/* the FERR# pin, and IGNNE# until FERR# is inactive again; in its thread */
bool sunpc_cpu_ferr(void);
void sunpc_cpu_ignne(void);
/* the A20M# pin */
void sunpc_cpu_mask_a20(bool mask);
void sunpc_cpu_describe(char *buf, unsigned len);

#endif
