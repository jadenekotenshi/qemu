/*
 * Fujitsu MB89352 SCSI protocol controller (SPC)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SCSI_MB89352_H
#define HW_SCSI_MB89352_H

#include "hw/core/sysbus.h"
#include "hw/scsi/scsi.h"
#include "qom/object.h"

#define TYPE_MB89352 "mb89352"
OBJECT_DECLARE_SIMPLE_TYPE(MB89352State, MB89352)

#define MB89352_FIFO    8

/*
 * One MMIO region: the 16 registers, 1 << "regshift" bytes apart.  Sysbus
 * IRQ 0 is INTR.  The unnamed GPIO output 0 is DREQ: while it is high, the
 * board's DMA moves bytes with mb89352_dma_read() and mb89352_dma_write().
 */
struct MB89352State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    SCSIBus bus;
    qemu_irq irq;
    qemu_irq dreq;
    QEMUBH *bh;
    QEMUTimer *timeout;
    uint8_t reg_shift;

    uint8_t bdid, sctl, scmd, ints, sdgc, pctl, temp, dreg;
    uint32_t tc;
    uint8_t fifo[MB89352_FIFO];
    uint8_t fifo_len;

    bool selecting;         /* a Select command waits for the target */
    bool xfer;              /* a Transfer command runs */
    bool xfer_dma;
    bool xfer_empty;        /* the Transfer began with a count of 0 */
    bool xfer_seen;         /* XFER IN PROGRESS, until the next interrupt */
    bool running;           /* inside mb89352_run() */
    uint8_t bh_ints;        /* interrupts to raise from the bottom half */

    /* the SCSI bus */
    bool connected;
    bool req, ack, atn;
    uint8_t ack_phase;      /* the phase of the byte that ACK is for */
    int phase;              /* -1: bus free */

    /* the target */
    int target, lun;
    SCSIDevice *dev;
    SCSIRequest *sreq;
    uint32_t tag;
    uint8_t cdb[16];
    int cdb_len, cdb_need;
    uint8_t msgout[16];
    int msgout_len;
    uint8_t msgin;
    int after_msgin;        /* the phase after MESSAGE IN, or -1: bus free */
    int pending_phase;      /* the phase after MESSAGE OUT, or -1 */
    uint8_t status_byte;
    uint8_t *buf;
    uint32_t buf_len, buf_pos;
};

/* The board's DMA: move up to len bytes; they return how many it was */
uint32_t mb89352_dma_read(MB89352State *s, uint8_t *buf, uint32_t len);
uint32_t mb89352_dma_write(MB89352State *s, const uint8_t *buf, uint32_t len);

#endif
