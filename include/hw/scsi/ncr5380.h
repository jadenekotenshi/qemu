/*
 * NCR 5380 SCSI controller, also Sony's CXD1180
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SCSI_NCR5380_H
#define HW_SCSI_NCR5380_H

#include "hw/core/sysbus.h"
#include "hw/scsi/scsi.h"
#include "qom/object.h"

/* MMIO region 0: eight byte registers. Interrupt 0: the IRQ pin */
#define TYPE_NCR5380 "ncr5380"
OBJECT_DECLARE_SIMPLE_TYPE(NCR5380State, NCR5380)

/*
 * The board's DMA: move len bytes between buf and memory, to memory when
 * to_mem is set. Returns how many it took: 0 while it is off.
 */
typedef int (*NCR5380DMAFunc)(void *opaque, uint8_t *buf, int len,
                              bool to_mem);

void ncr5380_set_dma(NCR5380State *s, NCR5380DMAFunc fn, void *opaque);
/* The board's DMA has been turned on */
void ncr5380_dma_kick(NCR5380State *s);
SCSIBus *ncr5380_bus(NCR5380State *s);

#endif
