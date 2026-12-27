/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The SLIC bus of a Sequent Symmetry, and the boards on it
 */

#ifndef HW_MISC_SEQUENT_SLICBUS_H
#define HW_MISC_SEQUENT_SLICBUS_H

#include "hw/core/cpu.h"
#include "qom/object.h"

#define TYPE_SEQUENT_SLICBUS "sequent-slicbus"
OBJECT_DECLARE_SIMPLE_TYPE(SequentSLICBus, SEQUENT_SLICBUS)

#define SEQUENT_SLICBUS_NODES   64

/* Board types (slicreg.h) */
#define SEQUENT_SLB_SGS2PROC    0x0a    /* i486 */
#define SEQUENT_SLB_SSM2        0x0c

/* A board that is not a processor gets its messages through this. */
typedef void SequentSLICMessageFn(void *opaque, unsigned bin, uint8_t data);

void sequent_slicbus_add_cpu(SequentSLICBus *bus, unsigned node,
                             uint8_t board_type, CPUState *cs);
void sequent_slicbus_add_board(SequentSLICBus *bus, unsigned node,
                               uint8_t board_type,
                               SequentSLICMessageFn *fn, void *opaque);

/*
 * Behind a slave register of a board there can be another chip (a
 * "subslave") with registers of its own: the first write chooses one of
 * them, what follows is its data.
 */
typedef struct SequentSLICSubslave {
    uint8_t addr;                       /* the slave register */
    uint8_t (*read)(void *opaque, uint8_t reg);
    void (*write)(void *opaque, uint8_t reg, uint8_t val);
} SequentSLICSubslave;

void sequent_slicbus_board_subslave(SequentSLICBus *bus, unsigned node,
                                    const SequentSLICSubslave *sub);

/* Send an interrupt message, as a board does; false: nobody took it */
bool sequent_slicbus_mintr(SequentSLICBus *bus, uint8_t dest, unsigned bin,
                           uint8_t data);

/* Processor control, for the SSM's scan commands */
bool sequent_slicbus_start_cpu(SequentSLICBus *bus, unsigned node);
bool sequent_slicbus_hold_cpu(SequentSLICBus *bus, unsigned node);
bool sequent_slicbus_cpu_held(SequentSLICBus *bus, unsigned node);

/*
 * The processor that runs now has nothing to do. ENGINE is the linear
 * address of its struct engine: sleep until an interrupt comes or another
 * processor writes there that it has work.
 */
void sequent_slicbus_idle(SequentSLICBus *bus, uint32_t engine);

/* The processor that runs now looked where nothing answers: it gets an NMI */
void sequent_slicbus_bus_error(SequentSLICBus *bus);

/* The processor that runs at reset */
void sequent_slicbus_boot_cpu(SequentSLICBus *bus, unsigned node);

#define TYPE_SEQUENT_SSM "sequent-ssm"

/* What the firmware booted: the kernel and /etc/bootflags ask the SSM */
void sequent_ssm_booted(DeviceState *ssm, const char *name);

#endif
