/*
 * Interface for an MMU outside the ARM core, such as the Acorn MEMC that
 * translates every address of the ARM2 and ARM3.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_EXT_MMU_H
#define HW_ARM_EXT_MMU_H

#include "qom/object.h"
#include "exec/hwaddr.h"
#include "exec/mmu-access-type.h"

#define TYPE_ARM_EXTERNAL_MMU "arm-external-mmu"
typedef struct ArmExternalMMUClass ArmExternalMMUClass;
DECLARE_CLASS_CHECKERS(ArmExternalMMUClass, ARM_EXTERNAL_MMU,
                       TYPE_ARM_EXTERNAL_MMU)
#define ARM_EXTERNAL_MMU(obj) \
    INTERFACE_CHECK(ArmExternalMMU, (obj), TYPE_ARM_EXTERNAL_MMU)

typedef struct ArmExternalMMU ArmExternalMMU;

struct ArmExternalMMUClass {
    InterfaceClass parent_class;

    /**
     * translate: translate one CPU address.
     * @mmu: the object implementing this interface
     * @addr: the address the CPU puts out
     * @access: load, store or instruction fetch
     * @user: the CPU is in user mode
     * @debug: a debugger's access (gdbstub, the monitor), not the CPU's:
     *         it must change no state
     * @phys: set to the physical address
     * @prot: set to the PAGE_READ/PAGE_WRITE/PAGE_EXEC rights of the page
     * @lg_page_size: set to log2 of the size of the mapping
     *
     * Returns false if the access aborts.  The rights returned must hold
     * for every access of the same kind and privilege to the page, as the
     * result is cached in the TLB; call tlb_flush() on every CPU when the
     * mapping changes.
     */
    bool (*translate)(ArmExternalMMU *mmu, uint32_t addr,
                      MMUAccessType access, bool user, bool debug,
                      hwaddr *phys, int *prot, int *lg_page_size);
};

#endif
