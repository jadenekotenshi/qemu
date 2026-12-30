/*
 * NeXT NBIC, the NeXTbus interface of the 68040 cube's CPU board
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M68K_NEXT_NBIC_H
#define HW_M68K_NEXT_NBIC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEXT_NBIC "next-nbic"
OBJECT_DECLARE_SIMPLE_TYPE(NeXTNBICState, NEXT_NBIC)

/* Memory regions: 0 is the registers, 1 what the chip shows in slot 0 */
#define NEXT_NBIC_REGS_SIZE     8
#define NEXT_NBIC_SLOT_OFFSET   0x00ffffe8
#define NEXT_NBIC_SLOT_SIZE     24

struct NeXTNBICState {
    SysBusDevice parent_obj;

    MemoryRegion regs;
    MemoryRegion slot;

    uint32_t control;
    uint32_t id;
    uint8_t int_mask;
};

#endif /* HW_M68K_NEXT_NBIC_H */
