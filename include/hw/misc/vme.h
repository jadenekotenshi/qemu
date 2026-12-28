/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A VME bus, and the SSM's bridge to it
 */

#ifndef HW_MISC_VME_H
#define HW_MISC_VME_H

#include "hw/core/qdev.h"
#include "hw/misc/sequent_slicbus.h"
#include "system/memory.h"
#include "qom/object.h"

#define TYPE_VME_BUS "vme-bus"
OBJECT_DECLARE_SIMPLE_TYPE(VMEBus, VME_BUS)

#define TYPE_VME_DEVICE "vme-device"
OBJECT_DECLARE_SIMPLE_TYPE(VMEDevice, VME_DEVICE)

/* Address spaces, by the address modifier */
#define VME_AM_IS_A16(am)       (((am) & 0x3b) == 0x29)
#define VME_AM_IS_A24(am)       (((am) & 0x38) == 0x38)
#define VME_AM_IS_A32(am)       (((am) & 0x38) == 0x08)

struct VMEBus {
    BusState parent_obj;

    MemoryRegion a16, a24;              /* the cards put their windows here */
    AddressSpace as16, as24;

    /* What the bridge does for a card */
    MemTxResult (*dma)(VMEBus *bus, uint8_t am, uint32_t addr, void *buf,
                       uint32_t len, bool to_memory);
    void (*interrupt)(VMEBus *bus, unsigned level, uint8_t vector);
};

struct VMEDevice {
    DeviceState parent_obj;
};

static inline VMEBus *vme_bus(VMEDevice *dev)
{
    return VME_BUS(qdev_get_parent_bus(DEVICE(dev)));
}

#define TYPE_SEQUENT_VME "sequent-vme"
OBJECT_DECLARE_SIMPLE_TYPE(SequentVMEState, SEQUENT_VME)

/* A command for the VME service of the SSM (ssm_misc.h); false: unknown */
bool sequent_vme_command(SequentVMEState *s, uint8_t cmd, uint32_t un);

/* The I/O PIC decodes these bits of the address; 0: off */
void sequent_vme_set_window(SequentVMEState *s, uint32_t phys);

#endif
