/*
 * What 86Box's 386/486 core refers to but a 486 on the SunPC card never uses
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>

#define NOTHING(name) void name(void); void name(void) {}
#define NEVER(name) void name(void); \
    void name(void) { fprintf(stderr, "sunpc: %s\n", #name); abort(); }

/* other parts of a PC, reset by the processor's */
NOTHING(cpu_car_invalidate) NOTHING(cpu_car_update) NOTHING(cpu_gxm_reset)
NOTHING(cpu_update_waitstates) NOTHING(cpu_ven_reset)
NOTHING(cpu_pc98_interrupt_wait) NOTHING(cpu_pc98_memory_wait_impl)
NOTHING(device_reset_all) NOTHING(dma_reset) NOTHING(dma_set_at)
NOTHING(startblit) NOTHING(endblit) NOTHING(ioapic_processor_reset)
NOTHING(lapic_index_board_reset) NOTHING(mem_held_promote)
NOTHING(pci_reset) NOTHING(ppi_reset) NOTHING(smram_backup_all)
NOTHING(smram_recalc_all) NOTHING(inboard_post_fixups)
NOTHING(SF_FPU_reset)

/* other processors and interrupt controllers */
NEVER(cpu_lapic_highest_deliverable_irr_index)
NEVER(cpu_pc98_vx_bus_active_impl)
NEVER(debugger_instruction)
NEVER(ioapic_external_interrupt_pending)
NEVER(ioapic_external_interrupt_vector)
NEVER(ioapic_lint1_raise)
NEVER(ioapic_pic_fallback_allowed)
NEVER(pae_load_pdptes)
NEVER(reset_808x)
NEVER(reset_vx0)
NEVER(xtce_reset)
