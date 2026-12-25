/*
 * Sun SYSIO: the UPA to SBus bridge of the SBus sun4u machines
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SPARC_SUN4U_SYSIO_H
#define HW_SPARC_SUN4U_SYSIO_H

#include "hw/core/sysbus.h"
#include "hw/sparc/sun4u_iommu.h"
#include "target/sparc/cpu-qom.h"
#include "qom/object.h"

#define TYPE_SUN4U_SYSIO "sun4u-sysio"
OBJECT_DECLARE_SIMPLE_TYPE(SysioState, SUN4U_SYSIO)

#define SYSIO_REGS_SIZE     0x8000
#define SYSIO_NUM_INO       64
#define SYSIO_MAX_CPUS      2

/* interrupt numbers of the on-board devices; the slots have slot * 8 + level */
#define SYSIO_INO_SCSI      0x20
#define SYSIO_INO_ETH       0x21
#define SYSIO_INO_BPP       0x22
#define SYSIO_INO_AUDIO     0x24
#define SYSIO_INO_PFAIL     0x25
#define SYSIO_INO_ZS        0x28
#define SYSIO_INO_FLOPPY    0x29
#define SYSIO_INO_THERMAL   0x2a
#define SYSIO_INO_KBD       0x2b
#define SYSIO_INO_MOUSE     0x2c
#define SYSIO_INO_SERIAL    0x2d
#define SYSIO_INO_TIMER0    0x30
#define SYSIO_INO_TIMER1    0x31
#define SYSIO_INO_UE        0x34
#define SYSIO_INO_CE        0x35
#define SYSIO_INO_SBERR     0x36
#define SYSIO_INO_PM        0x37
/*
 * Not a number of the chip's: the line of the graphics card in the UPA slot.
 * It is a pulse, and the guest sets the whole vector that it sends.
 */
#define SYSIO_INO_GFX       0x3f

typedef struct SysioTimer {
    SysioState *sysio;
    QEMUTimer *timer;
    uint32_t limit;     /* with its flags, as written */
    int64_t epoch;      /* the virtual time the count was 0 */
    int64_t due;        /* when the interrupt is */
} SysioTimer;

struct SysioState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    IOMMUState *iommu;
    SPARCCPU *cpu[SYSIO_MAX_CPUS];

    uint64_t regs[SYSIO_REGS_SIZE / 8];
    SysioTimer timer[2];

    uint64_t irq_in;        /* the interrupt lines that are up */
    uint64_t latched;       /* one-shot sources (the timers) not yet sent */
    uint64_t pending;       /* sent, and not yet cleared by the guest */
    uint32_t last;          /* the ino sent last, for a fair turn */
};

#endif
