/*
 * Western Digital WD33C93A SCSI bus interface controller.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SCSI_WD33C93_H
#define HW_SCSI_WD33C93_H

#include "hw/core/qdev.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/scsi/scsi.h"
#include "qom/object.h"

#define TYPE_WD33C93 "wd33c93a"
OBJECT_DECLARE_SIMPLE_TYPE(WD33C93State, WD33C93)

/*
 * The board's DMA: move up to len bytes between buf and memory, to
 * memory when to_mem is set.  It returns how many it moved, 0 when the
 * DMA channel is not ready; the board calls wd33c93_dma_kick() when it
 * becomes ready.
 */
typedef int (*WD33C93DMAFunc)(void *opaque, uint8_t *buf, int len,
                              bool to_mem);

#define WD33C93_FIFO    12

struct WD33C93State {
    SysBusDevice parent_obj;

    SCSIBus bus;
    qemu_irq irq;
    QEMUTimer *timer;
    QEMUBH *bh;
    QEMUTimer *disc_timer;
    WD33C93DMAFunc dma;
    void *dma_opaque;

    uint8_t regs[32];
    uint8_t addr;
    uint8_t aux;
    uint8_t irqq[4];
    int nirq;
    uint32_t tc;
    bool in_reset;
    int64_t dma_next_ns;    /* no DMA burst before this time */

    /* properties: the pace of the DMA (0 ns: at once), and the late 0x85 */
    uint32_t dma_burst;
    uint64_t dma_burst_ns;
    uint64_t disconnect_ns;
    bool sync;              /* the targets agree to synchronous transfers */

    /* the command in progress */
    uint8_t cmd;
    bool busy;
    int xfer_phase;
    bool data_full;     /* data register holds a byte for the host */
    uint8_t fifo[WD33C93_FIFO];     /* bytes from the host for the target */
    uint32_t fifo_len;
    uint8_t data;

    /* the selected target, as the chip sees the bus */
    bool connected;
    int target;
    int lun;
    int phase;
    bool req;
    bool atn;
    SCSIDevice *dev;
    SCSIRequest *sreq;
    uint32_t tag;
    uint8_t msgout[16];
    int msgout_len;
    uint8_t cdb[16];
    int cdb_len, cdb_need;
    uint8_t msgin[8];
    int msgin_len, msgin_pos;
    int after_msgin;    /* phase after MSG IN, or -1 to disconnect */
    int pending_phase;  /* phase to go on with after MSG OUT, or -1 */
    bool svc_wanted;    /* report the target's next request (0x88) */
    bool dbr;
    uint8_t status_byte;
    uint8_t *buf;
    uint32_t buf_len, buf_pos;
};

uint8_t wd33c93_read(WD33C93State *s, int a0);
void wd33c93_write(WD33C93State *s, int a0, uint8_t val);
void wd33c93_set_reset(WD33C93State *s, bool active);
void wd33c93_set_dma(WD33C93State *s, WD33C93DMAFunc fn, void *opaque);
void wd33c93_dma_kick(WD33C93State *s);

#endif
