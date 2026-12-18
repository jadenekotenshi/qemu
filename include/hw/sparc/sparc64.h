#ifndef HW_SPARC_SPARC64_H
#define HW_SPARC_SPARC64_H

#include "target/sparc/cpu-qom.h"

#define IVEC_MAX             0x40

SPARCCPU *sparc64_cpu_devinit(const char *cpu_type, uint64_t prom_addr);

/*
 * Create and realize a CPU with its tick/stick/hstick timers but WITHOUT
 * registering a reset handler: for machines that own the CPU reset state
 * (sun4v-ldom, whose hypervisor is native).
 */
SPARCCPU *sparc64_cpu_create(const char *cpu_type);
void sparc64_cpu_reset_timers(SPARCCPU *cpu);
void sparc64_cpu_stop_timers(SPARCCPU *cpu);
/* when the last %tick_cmpr interrupt was due, in virtual ns; opaque = cpu */
int64_t sparc64_cpu_tick_irq_due(void *opaque);

void sparc64_cpu_set_ivec_irq(void *opaque, int irq, int level);

#endif
