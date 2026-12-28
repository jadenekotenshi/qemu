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

/* 80-bit software floating point: the core runs with fpu_softfloat = 0 */
#define NO_CONST(name) extern const long long name[2]; \
    const long long name[2] = { 0, 0 };
NO_CONST(Const_1) NO_CONST(Const_L2E) NO_CONST(Const_L2T) NO_CONST(Const_LG2)
NO_CONST(Const_LN2) NO_CONST(Const_PI) NO_CONST(Const_Z)
NO_CONST(float32_default_nan) NO_CONST(float64_default_nan)
NEVER(extF80_add)
NEVER(extF80_class)
NEVER(extF80_compare)
NEVER(extF80_div)
NEVER(extF80_extract)
NEVER(extF80_isNaN)
NEVER(extF80_isSignalingNaN)
NEVER(extF80_mul)
NEVER(extF80_roundToInt)
NEVER(extF80_scale)
NEVER(extF80_sqrt)
NEVER(extF80_sub)
NEVER(extF80_to_f32)
NEVER(extF80_to_f64)
NEVER(extF80_to_i32)
NEVER(extF80_to_i64)
NEVER(f2xm1)
NEVER(f2xm1_387)
NEVER(f32_isNaN)
NEVER(f32_isSignalingNaN)
NEVER(f32_to_extF80)
NEVER(f64_isNaN)
NEVER(f64_isSignalingNaN)
NEVER(f64_to_extF80)
NEVER(fcos)
NEVER(floatx80_ieee754_remainder)
NEVER(floatx80_remainder)
NEVER(fpatan)
NEVER(fsin)
NEVER(fsincos)
NEVER(ftan)
NEVER(fyl2x)
NEVER(fyl2xp1)
NEVER(i32_to_extF80)
NEVER(i64_to_extF80)
NEVER(softfloat_propagateNaNExtF80UI)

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
