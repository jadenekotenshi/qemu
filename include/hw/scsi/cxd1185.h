/*
 * Sony CXD1185 SCSI protocol controller, as initiator
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SCSI_CXD1185_H
#define HW_SCSI_CXD1185_H

#include "hw/core/sysbus.h"
#include "hw/scsi/scsi.h"
#include "qom/object.h"

#define TYPE_CXD1185 "cxd1185"
OBJECT_DECLARE_SIMPLE_TYPE(CXD1185State, CXD1185)

/*
 * The board's DMA: move up to len bytes between buf and memory, to memory
 * when to_mem is set. It returns how many it moved, 0 when the channel is
 * not ready; the board calls cxd1185_dma_kick() when it becomes ready.
 */
typedef int (*CXD1185DMAFunc)(void *opaque, uint8_t *buf, int len,
                              bool to_mem);
/* the board's use of the four port pins changed */
typedef void (*CXD1185PortFunc)(void *opaque, uint8_t val);

#define CXD1185_FIFO    16

struct CXD1185State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    SCSIBus bus;
    qemu_irq irq;
    QEMUBH *bh;
    QEMUTimer *sel_timer;
    CXD1185DMAFunc dma;
    void *dma_opaque;
    CXD1185PortFunc port;
    void *port_opaque;

    /* registers */
    uint8_t status;
    uint8_t cmd;
    uint8_t int_req[2];
    uint8_t int_auth[2];
    uint8_t environ_reg;
    uint8_t timer;
    uint8_t idr;
    uint8_t mode;
    uint8_t sync_ctrl;
    uint8_t scsi_ctrl;
    uint8_t ioport;
    uint32_t count;
    uint8_t fifo[CXD1185_FIFO];
    uint32_t fifo_len;
    bool pio_data, pio_ctrl;
    bool dma_in;                /* the last transfer was DMA to memory */
    int32_t xfer_phase;         /* phase of the transfer, -1: none seen */
    bool running;               /* inside cxd_run() */

    /* the selected target, as the chip sees the bus */
    bool connected;
    int32_t target;
    int32_t lun;
    int32_t phase;              /* -1: bus free */
    bool req;
    bool ack;                   /* held after a byte of MESSAGE IN */
    bool atn;
    SCSIDevice *dev;
    SCSIRequest *sreq;
    uint32_t tag;
    uint8_t msgout[16];
    uint32_t msgout_len;
    uint8_t cdb[16];
    uint32_t cdb_len, cdb_need;
    uint8_t msgin;
    int32_t after_msgin;        /* phase after MESSAGE IN, -1: bus free */
    uint8_t status_byte;
    uint8_t *buf;
    uint32_t buf_len, buf_pos;
};

void cxd1185_set_dma(CXD1185State *s, CXD1185DMAFunc fn, void *opaque);
void cxd1185_dma_kick(CXD1185State *s);
void cxd1185_set_port(CXD1185State *s, CXD1185PortFunc fn, void *opaque);
/* what the board drives onto the port pins that are inputs */
void cxd1185_port_in(CXD1185State *s, uint8_t val);

#endif
