/*
 * SGI Indy (IP24) board chips
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MIPS_SGI_INDY_H
#define HW_MIPS_SGI_INDY_H

#include "hw/core/sysbus.h"
#include "hw/scsi/wd33c93.h"

/*
 * Memory controller: sysbus mmio 0 = registers (0x1fa00000, 128 KiB),
 * irq 0 = GIO DMA done.  It maps the RAM banks itself, as the PROM
 * programs them.
 */
#define TYPE_SGI_MC "sgi-mc"

#define SGI_MC_BANKS 4

void sgi_mc_set_ram(DeviceState *dev, MemoryRegion *ram,
                    const uint32_t bank_mb[SGI_MC_BANKS]);
/* A GIO address that no board answers; true: end the read with a bus error */
bool sgi_mc_gio_timeout(DeviceState *dev, uint32_t addr);
/* An address that nothing decodes */
void sgi_mc_cpu_error(DeviceState *dev, uint32_t addr);

/*
 * Peripheral controller with SCSI, Ethernet and the DS1386: sysbus mmio 0 =
 * registers (0x1fb80000, 512 KiB); irqs 0 SCSI, 1 Ethernet, 2 PBUS DMA.
 */
#define TYPE_SGI_HPC3 "sgi-hpc3"

#define SGI_HPC3_IRQ_SCSI   0
#define SGI_HPC3_IRQ_ENET   1
#define SGI_HPC3_IRQ_PBUS   2
#define SGI_HPC3_IRQS       3

WD33C93State *sgi_hpc3_scsi(DeviceState *dev);
void sgi_hpc3_set_hal2(DeviceState *dev, DeviceState *hal2);

/*
 * IOC2 with INT3, 8254, SCC and keyboard controller: sysbus mmio 0 =
 * registers (HPC3 + 0x59800, 256 bytes); irqs 0-4 = CPU IP2-IP6.
 * GPIO inputs: the interrupt sources, SGI_IOC_L0(n), _L1(n) and _MAP(n).
 */
#define TYPE_SGI_IOC2 "sgi-ioc2"

#define SGI_IOC_L0(n)       (n)
#define SGI_IOC_L1(n)       (8 + (n))
#define SGI_IOC_MAP(n)      (16 + (n))
#define SGI_IOC_INPUTS      24

#define SGI_L0_FIFO         0
#define SGI_L0_SCSI0        1
#define SGI_L0_SCSI1        2
#define SGI_L0_ETHERNET     3
#define SGI_L0_MC_DMA       4
#define SGI_L0_PARALLEL     5
#define SGI_L0_GRAPHICS     6
#define SGI_L0_MAP          7

#define SGI_L1_GP0          0
#define SGI_L1_PANEL        1
#define SGI_L1_GP2          2
#define SGI_L1_MAP          3
#define SGI_L1_HPC_DMA      4
#define SGI_L1_AC_FAIL      5
#define SGI_L1_VIDEO        6
#define SGI_L1_RETRACE      7

#define SGI_MAP_KEYBOARD    4
#define SGI_MAP_SERIAL      5

#endif
