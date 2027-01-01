/*
 * QEMU Sun4m iommu emulation
 *
 * Copyright (c) 2003-2005 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#ifndef SUN4M_IOMMU_H
#define SUN4M_IOMMU_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define IOMMU_NREGS         (4 * 4096 / 4)
#define IOMMU_MBUS_MASTERS  4

struct IOMMUState {
    SysBusDevice parent_obj;

    AddressSpace iommu_as;
    IOMMUMemoryRegion iommu;

    MemoryRegion iomem;
    uint32_t regs[IOMMU_NREGS];
    hwaddr iostart;
    qemu_irq irq;
    /* the arbiter enable bits of MBus masters 0x8 to 0xb */
    qemu_irq mbus_grant[IOMMU_MBUS_MASTERS];
    bool read_fault_irq; /* interrupt the CPU for a faulting read too */
    uint32_t version;
    uint32_t base_mask;     /* the bits the page table base register keeps */
    uint32_t sbcfg_mask;    /* the bits the SBus slot configuration keeps */
    uint32_t tlb_data_mask; /* the bits the TLB data entries keep */
    /*
     * Honour the control register's enable bit: with it clear, DVMA
     * addresses go to memory untranslated.
     */
    bool enable_bit;
};
typedef struct IOMMUState IOMMUState;

#define TYPE_SUN4M_IOMMU "sun4m-iommu"
DECLARE_INSTANCE_CHECKER(IOMMUState, SUN4M_IOMMU,
                         TYPE_SUN4M_IOMMU)

#define TYPE_SUN4M_IOMMU_MEMORY_REGION "sun4m-iommu-memory-region"

void sun4m_iommu_cpu_write_error(IOMMUState *s, hwaddr addr, unsigned size,
                                 unsigned mid, bool supervisor);

#endif
