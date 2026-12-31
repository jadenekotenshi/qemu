/*
 * Sun Psycho (U2P): the UPA to PCI bridge of the UltraSPARC-II machines
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PCI_HOST_PSYCHO_H
#define HW_PCI_HOST_PSYCHO_H

#include "hw/core/sysbus.h"
#include "hw/pci/pci_host.h"
#include "hw/sparc/sun4u_iommu.h"
#include "target/sparc/cpu-qom.h"
#include "qom/object.h"

#define TYPE_PSYCHO "sun4u-psycho"
OBJECT_DECLARE_SIMPLE_TYPE(PsychoState, PSYCHO)
#define TYPE_PSYCHO_PBM "sun4u-psycho-pbm"
OBJECT_DECLARE_SIMPLE_TYPE(PsychoPbm, PSYCHO_PBM)

#define PSYCHO_REGS_SIZE    0x10000
#define PSYCHO_NUM_INO      64
#define PSYCHO_MAX_CPUS     4

/*
 * Interrupt numbers: the PCI slots have bus B << 4 | slot << 2 | pin, the
 * others are the on-board devices'
 */
#define PSYCHO_INO_SCSI     0x20
#define PSYCHO_INO_ETH      0x21
#define PSYCHO_INO_BPP      0x22
#define PSYCHO_INO_AUDIO_R  0x23
#define PSYCHO_INO_AUDIO_P  0x24
#define PSYCHO_INO_PFAIL    0x25
#define PSYCHO_INO_SCSI2    0x26
#define PSYCHO_INO_FLOPPY   0x27
#define PSYCHO_INO_KBD      0x29
#define PSYCHO_INO_MOUSE    0x2a
#define PSYCHO_INO_SERIAL   0x2b
#define PSYCHO_INO_TIMER0   0x2c
#define PSYCHO_INO_GFX0     0x33    /* the UPA graphics cards' */
#define PSYCHO_INO_GFX1     0x34

enum { PSYCHO_BUS_A, PSYCHO_BUS_B };

/* One of the two PCI buses: A, 66 MHz, and B, 33 MHz */
struct PsychoPbm {
    PCIHostState parent_obj;

    PsychoState *psycho;
    MemoryRegion mem;
    MemoryRegion io;
    /* what the devices of the bus reach */
    MemoryRegion dma;
    MemoryRegion dma_peer;
    MemoryRegion dma_iommu;
    MemoryRegion dma_bypass;
    AddressSpace dma_as;
    unsigned id;
    uint8_t busno;
};

typedef struct PsychoTimer {
    PsychoState *psycho;
    QEMUTimer *timer;
    uint32_t limit;     /* with its flags, as written */
    int64_t epoch;      /* the virtual time the count was 0 */
    int64_t due;        /* when the interrupt is */
} PsychoTimer;

struct PsychoState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    MemoryRegion config;
    IOMMUState *iommu;
    SPARCCPU *cpu[PSYCHO_MAX_CPUS];
    PsychoPbm pbm[2];

    uint64_t regs[PSYCHO_REGS_SIZE / 8];
    PsychoTimer timer[2];

    uint64_t irq_in;        /* the interrupt lines that are up */
    uint64_t latched;       /* one-shot sources not yet sent */
    uint64_t pending;       /* sent, and not yet cleared by the guest */
    uint32_t last;          /* the ino sent last, for a fair turn */
};

/* pin: 0 to 3; returns the ino of a pin of a PCI device */
typedef int (*psycho_map_irq_fn)(PCIDevice *dev, int pin);

PCIBus *psycho_pci_bus(PsychoState *s, unsigned bus);
void psycho_map_irq(PsychoState *s, unsigned bus, psycho_map_irq_fn fn);

#endif
