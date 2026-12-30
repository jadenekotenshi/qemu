/*
 * HP 1TV3-0302 "SPIFI3" SCSI controller, as in the Sony NEWS workstations
 *
 * MMIO region 0: the registers. Interrupt 0. Property "bus-nr": the bus gets
 * the name "scsi." with this number. "select-latency-us": how long a target
 * takes to answer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SCSI_SPIFI3_H
#define HW_SCSI_SPIFI3_H

#include "hw/core/sysbus.h"
#include "hw/scsi/scsi.h"
#include "qom/object.h"

#define TYPE_SPIFI3 "spifi3"
OBJECT_DECLARE_SIMPLE_TYPE(SPIFI3State, SPIFI3)

#define SPIFI3_REGS     40
#define SPIFI3_CMBUFS   8
#define SPIFI3_CMBUF    16

/*
 * The board's DMA: moves up to len bytes and returns how many. 0: it is not
 * ready; the board calls spifi3_dma_kick() when it becomes ready.
 */
typedef int (*SPIFI3DMAFunc)(void *opaque, uint8_t *buf, int len, bool to_mem);

struct SPIFI3State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    qemu_irq irq;
    SCSIBus bus;
    uint32_t bus_nr;            /* of the board's buses, for its name */

    uint8_t regs[SPIFI3_REGS];
    uint8_t cmbuf[SPIFI3_CMBUFS][SPIFI3_CMBUF];

    /* the command on the bus */
    uint8_t phase;
    uint8_t target;
    uint8_t lun;
    uint8_t xfer;               /* what the chip does in the data phase */
    uint8_t status;
    uint32_t count;             /* bytes that the driver still wants */
    SCSIRequest *req;
    uint8_t *buf;
    uint32_t buf_len;
    uint32_t buf_pos;
    bool running;
    QEMUTimer *select_timer;
    uint32_t select_latency_us;

    SPIFI3DMAFunc dma;
    void *dma_opaque;
};

void spifi3_set_dma(SPIFI3State *s, SPIFI3DMAFunc fn, void *opaque);
void spifi3_dma_kick(SPIFI3State *s);

#endif
