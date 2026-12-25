/*
 * FAS366 wide SCSI controller with the SBus DMA engine next to it, as on
 * the Ultra 1 Creator and Ultra 2 boards and the SunSwift card
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SCSI_FAS366_H
#define HW_SCSI_FAS366_H

#include "hw/core/sysbus.h"
#include "hw/scsi/esp.h"
#include "qom/object.h"

#define TYPE_SUN_FAS366 "sun-fas366"
OBJECT_DECLARE_SIMPLE_TYPE(SunFAS366State, SUN_FAS366)

/*
 * MMIO region 0: the DMA engine's four registers
 * MMIO region 1: the FAS366's registers, one byte in each word
 */
struct SunFAS366State {
    SysBusDevice parent_obj;

    MemoryRegion dma_regs;
    MemoryRegion fas_regs;
    MemoryRegion *dma_mr;       /* what DMA addresses refer to */
    AddressSpace dma_as;
    qemu_irq irq;

    ESPState esp;
    bool fas_irq;
    uint32_t csr;
    uint32_t addr;
    uint32_t count;
    uint32_t test;
};

#endif
