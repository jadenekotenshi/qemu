/*
 * QEMU model of SUN GEM ethernet controller
 *
 * Copyright 2016 Ben Herrenschmidt
 * Copyright 2017 Mark Cave-Ayland
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_SUNGEM_H
#define HW_NET_SUNGEM_H

#include "hw/core/qdev.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "system/memory.h"

#define SUNGEM_MAX_PACKET       9016

#define SUNGEM_MMIO_SIZE        0x200000
#define SUNGEM_MMIO_GREG_SIZE   0x2000
#define SUNGEM_MMIO_TXDMA_SIZE  0x1000
#define SUNGEM_MMIO_RXDMA_SIZE  0x2000
#define SUNGEM_MMIO_WOL_SIZE    0x14
#define SUNGEM_MMIO_MAC_SIZE    0x200
#define SUNGEM_MMIO_MIF_SIZE    0x20
#define SUNGEM_MMIO_PCS_SIZE    0x60

/*
 * The bus independent part of the GEM chip, shared by the PCI card (sungem)
 * and the SBus card (sun-gem-sbus).
 */
typedef struct SunGEMState {
    NICState *nic;
    NICConf conf;
    uint32_t phy_addr;

    AddressSpace *as;           /* where descriptors and buffers live */
    bool big_endian;            /* registers and descriptors (SBus) */
    bool serdes;                /* fiber on the PCS, no PHY on the MIF */
    void (*set_irq)(void *opaque, int level);
    void *irq_opaque;

    MemoryRegion sungem;        /* all the register blocks */
    MemoryRegion greg;
    MemoryRegion txdma;
    MemoryRegion rxdma;
    MemoryRegion wol;
    MemoryRegion mac;
    MemoryRegion mif;
    MemoryRegion pcs;
    MemoryRegionOps ops[7];

    uint32_t gregs[SUNGEM_MMIO_GREG_SIZE >> 2];
    uint32_t txdmaregs[SUNGEM_MMIO_TXDMA_SIZE >> 2];
    uint32_t rxdmaregs[SUNGEM_MMIO_RXDMA_SIZE >> 2];
    uint32_t macregs[SUNGEM_MMIO_MAC_SIZE >> 2];
    uint32_t mifregs[SUNGEM_MMIO_MIF_SIZE >> 2];
    uint32_t pcsregs[SUNGEM_MMIO_PCS_SIZE >> 2];

    /* Cache some useful things */
    uint32_t rx_mask;
    uint32_t tx_mask;

    /* Current tx packet */
    uint8_t tx_data[SUNGEM_MAX_PACKET];
    uint32_t tx_size;
    uint64_t tx_first_ctl;
} SunGEMState;

void sungem_core_realize(SunGEMState *s, Object *owner, DeviceState *dev,
                         AddressSpace *as, bool big_endian,
                         void (*set_irq)(void *opaque, int level),
                         void *irq_opaque);
void sungem_core_reset(SunGEMState *s);
/* a write to the software reset register, which SBus has elsewhere */
void sungem_core_soft_reset(SunGEMState *s, uint32_t bits);

#define VMSTATE_SUNGEM_CORE(_f, _type)                                      \
    VMSTATE_MACADDR(_f.conf.macaddr, _type),                                \
    VMSTATE_UINT32(_f.phy_addr, _type),                                     \
    VMSTATE_UINT32_ARRAY(_f.gregs, _type, (SUNGEM_MMIO_GREG_SIZE >> 2)),    \
    VMSTATE_UINT32_ARRAY(_f.txdmaregs, _type,                               \
                         (SUNGEM_MMIO_TXDMA_SIZE >> 2)),                    \
    VMSTATE_UINT32_ARRAY(_f.rxdmaregs, _type,                               \
                         (SUNGEM_MMIO_RXDMA_SIZE >> 2)),                    \
    VMSTATE_UINT32_ARRAY(_f.macregs, _type, (SUNGEM_MMIO_MAC_SIZE >> 2)),   \
    VMSTATE_UINT32_ARRAY(_f.mifregs, _type, (SUNGEM_MMIO_MIF_SIZE >> 2)),   \
    VMSTATE_UINT32_ARRAY(_f.pcsregs, _type, (SUNGEM_MMIO_PCS_SIZE >> 2)),   \
    VMSTATE_UINT32(_f.rx_mask, _type),                                      \
    VMSTATE_UINT32(_f.tx_mask, _type),                                      \
    VMSTATE_UINT8_ARRAY(_f.tx_data, _type, SUNGEM_MAX_PACKET),              \
    VMSTATE_UINT32(_f.tx_size, _type),                                      \
    VMSTATE_UINT64(_f.tx_first_ctl, _type)

#endif
