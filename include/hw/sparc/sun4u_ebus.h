/*
 * The EBus (PCIO) of the PCI sun4u machines, hw/sparc64/sun4u.c
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SPARC_SUN4U_EBUS_H
#define HW_SPARC_SUN4U_EBUS_H

#include "hw/pci/pci_device.h"

#define TYPE_EBUS "ebus"

/* With the property "ultra5": BAR1, where the devices are */
MemoryRegion *sun4u_ebus_bar1(PCIDevice *ebus);
/* and an alias of it, for OpenBoot before it has set up PCI */
MemoryRegion *sun4u_ebus_bar1_boot(PCIDevice *ebus);

/* Take the subsystem IDs that QEMU gives the devices away for OpenBoot */
void sun4u_obp_pci_ids(PCIBus *bus);

#endif
