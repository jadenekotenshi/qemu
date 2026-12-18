/*
 * Macintosh II family SCSI: NCR 5380 with the GLUE's pseudo-DMA
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The 5380's registers are at 0x50010000 (register = (address >> 4) & 7,
 * data on the even byte). Address bit 9 is DACK: register 0 written
 * there, or register 6 read there, moves one byte of a DMA transfer
 * with the REQ/ACK handshake. 0x50012000 (and 0x50006000) is the GLUE's
 * pseudo-DMA window: each byte of an access, up to a long, moves one
 * byte, and the GLUE holds the CPU (DSACK) until the 5380 has DRQ. The
 * SCSI Manager's blind transfers and A/UX read and write it with
 * MOVE.L, checking DRQ only before the first byte.
 *
 * Here the targets are QEMU SCSI devices and this file plays their side
 * of the bus, as atari-scsi.c does (whose 5380 core this is). A target
 * has its data ready before it raises REQ, so the CPU never needs to be
 * held; an access when no byte is there ends in a bus error, as the
 * GLUE's timeout does.
 *
 * The IRQ goes to VIA2 CB2 and DRQ to VIA2 CA2, both active low there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/scsi/scsi.h"
#include "scsi/constants.h"
#include "system/memory.h"
#include "system/block-backend.h"

#define TYPE_MACII_SCSI "macii-scsi"
OBJECT_DECLARE_SIMPLE_TYPE(MacIISCSIState, MACII_SCSI)

/* bus phases: MSG, C/D, I/O */
#define PH_DATA_OUT     0
#define PH_DATA_IN      1
#define PH_CMD          2
#define PH_STATUS       3
#define PH_MSG_OUT      6
#define PH_MSG_IN       7

/* 5380 initiator command register */
#define ICR_RST         0x80
#define ICR_AIP         0x40    /* read */
#define ICR_LA          0x20    /* read */
#define ICR_ACK         0x10
#define ICR_BSY         0x08
#define ICR_SEL         0x04
#define ICR_ATN         0x02
#define ICR_DB          0x01

/* mode register */
#define MR_TARGET       0x40
#define MR_EOP_IE       0x08
#define MR_MON_BSY      0x04
#define MR_DMA          0x02
#define MR_ARB          0x01

/* current bus status */
#define CSB_RST         0x80
#define CSB_BSY         0x40
#define CSB_REQ         0x20
#define CSB_SEL         0x02

/* bus and status */
#define BSR_END_DMA     0x80
#define BSR_DRQ         0x40
#define BSR_IRQ         0x10
#define BSR_PHASE_MATCH 0x08
#define BSR_BUSY_ERR    0x04
#define BSR_ATN         0x02
#define BSR_ACK         0x01

#define TCR_LBS         0x80    /* last byte sent, read */

#define DACK            0x200   /* address bit 9 in the register window */

typedef enum {
    T_FREE,         /* bus free */
    T_SELECTED,     /* BSY answered, waiting for SEL to go */
    T_PHASE,        /* connected, in t_phase, REQ when t_ready */
} TState;

struct MacIISCSIState {
    SysBusDevice parent_obj;

    MemoryRegion reg_mr;
    MemoryRegion pdma_mr;
    SCSIBus bus;
    qemu_irq irq;
    qemu_irq drq;

    /* 5380 */
    uint8_t odr, icr, mr, tcr, ser;
    bool irq_on;
    bool drq_on;
    bool end_dma;
    bool lbs;
    bool busy_err;
    bool aip;
    int32_t dma_dir;    /* 1 send, -1 initiator receive, 0 none */
    bool mismatch;
    /*
     * After a DMA byte the target drops REQ for a moment before it raises
     * it for the next one. The status registers show that gap once each:
     * code that waits for REQ to drop between blocks sees it.
     */
    bool gap_req;
    bool gap_drq;
    /*
     * DMA send: the 5380 latches the byte the host gives it and asks
     * (DRQ) for the next one as soon as its latch is empty, before it
     * knows whether the target wants more. So after the last byte DRQ
     * comes once more, and drivers write one byte that is never sent.
     */
    bool odr_full;

    /* the target's side */
    TState tstate;
    int target;
    uint8_t t_phase;
    bool t_ready;
    bool ack_pending;
    uint8_t ack_byte;
    uint8_t lun;
    uint8_t cdb[16];
    uint32_t cdb_len;
    uint32_t cdb_want;
    uint8_t status;
    uint8_t msg_in;
    SCSIRequest *req;
    uint8_t *buf;
    uint32_t buf_len;
    uint32_t buf_pos;
    bool data_in;
    bool req_done;
};

/* ---- interrupts ---- */

static void ncr_set_irq(MacIISCSIState *s)
{
    if (!s->irq_on) {
        s->irq_on = true;
        qemu_irq_raise(s->irq);
    }
}

static void ncr_clear_irq(MacIISCSIState *s)
{
    if (s->irq_on) {
        s->irq_on = false;
        qemu_irq_lower(s->irq);
    }
}

static bool t_req(MacIISCSIState *s)
{
    return s->tstate == T_PHASE && s->t_ready && !s->ack_pending;
}

/*
 * DRQ: in DMA send, while the output latch is empty; in DMA receive,
 * while the target has REQ for a byte in the TCR's phase.
 */
static bool ncr_drq(MacIISCSIState *s)
{
    if (!(s->mr & MR_DMA)) {
        return false;
    }
    if (s->dma_dir > 0) {
        return !s->odr_full;
    }
    return s->dma_dir < 0 && t_req(s) && s->t_phase == (s->tcr & 7) &&
           (s->t_phase & 1);
}

static void target_ack(MacIISCSIState *s, uint8_t out);

/* DMA send: hand the latched byte to the target when it asks for one */
static void ncr_send_latched(MacIISCSIState *s)
{
    if (s->dma_dir > 0 && (s->mr & MR_DMA) && s->odr_full && t_req(s) &&
        s->t_phase == (s->tcr & 7) && !(s->t_phase & 1)) {
        s->odr_full = false;
        target_ack(s, s->odr);
    }
}

/*
 * In DMA mode, REQ in another phase than the TCR's raises the phase
 * mismatch interrupt and ends the DMA. Called after every event, so it
 * sees each time the condition starts.
 */
static void ncr_update(MacIISCSIState *s)
{
    bool mm, drq;

    ncr_send_latched(s);
    mm = (s->mr & MR_DMA) && !(s->mr & MR_TARGET) && t_req(s) &&
         s->t_phase != (s->tcr & 7);

    if (mm && !s->mismatch) {
        s->end_dma = true;
        s->lbs = true;
        ncr_set_irq(s);
    }
    s->mismatch = mm;

    drq = ncr_drq(s);
    if (drq != s->drq_on) {
        s->drq_on = drq;
        qemu_set_irq(s->drq, drq);
    }
}

/* ---- the target's side ---- */

static void target_go_free(MacIISCSIState *s)
{
    if (s->req) {
        scsi_req_cancel(s->req);
        s->req = NULL;
    }
    if (s->tstate != T_FREE && (s->mr & MR_MON_BSY)) {
        s->busy_err = true;
        ncr_set_irq(s);
    }
    s->tstate = T_FREE;
    s->t_ready = false;
    s->ack_pending = false;
    s->buf = NULL;
}

static void target_status_phase(MacIISCSIState *s)
{
    s->t_phase = PH_STATUS;
    s->t_ready = true;
}

static void target_run_cdb(MacIISCSIState *s)
{
    SCSIDevice *dev;
    int32_t len;
    uint8_t lun = s->lun;

    dev = scsi_device_find(&s->bus, 0, s->target, lun);
    if (!dev || dev->lun != lun) {
        s->status = CHECK_CONDITION;
        target_status_phase(s);
        return;
    }
    s->req_done = false;
    s->buf = NULL;
    s->req = scsi_req_new(dev, 0, lun, s->cdb, s->cdb_len, s);
    len = scsi_req_enqueue(s->req);
    if (s->req_done) {
        return;     /* finished at once: in status phase */
    }
    if (len == 0) {
        s->t_ready = false;     /* waits for complete */
        return;
    }
    s->data_in = len > 0;
    s->t_phase = s->data_in ? PH_DATA_IN : PH_DATA_OUT;
    s->t_ready = false;
    scsi_req_continue(s->req);
}

static void maciiscsi_transfer_data(SCSIRequest *req, uint32_t len)
{
    MacIISCSIState *s = req->hba_private;

    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    s->t_phase = s->data_in ? PH_DATA_IN : PH_DATA_OUT;
    s->t_ready = true;
    ncr_update(s);
}

static void maciiscsi_command_complete(SCSIRequest *req, size_t resid)
{
    MacIISCSIState *s = req->hba_private;

    s->status = req->status;
    scsi_req_unref(req);
    s->req = NULL;
    s->req_done = true;
    s->buf = NULL;
    target_status_phase(s);
    ncr_update(s);
}

static void maciiscsi_request_cancelled(SCSIRequest *req)
{
    MacIISCSIState *s = req->hba_private;

    if (s->req == req) {
        scsi_req_unref(req);
        s->req = NULL;
    }
}

static uint32_t cdb_length(uint8_t op)
{
    switch (op >> 5) {
    case 0:
        return 6;
    case 4:
        return 16;
    case 5:
        return 12;
    default:
        return 10;
    }
}

/* The byte the target drives in an input phase */
static uint8_t target_peek(MacIISCSIState *s)
{
    switch (s->t_phase) {
    case PH_DATA_IN:
        return s->buf ? s->buf[s->buf_pos] : 0;
    case PH_STATUS:
        return s->status;
    case PH_MSG_IN:
        return s->msg_in;
    default:
        return 0;
    }
}

/* A REQ/ACK handshake is done: the target takes the byte or moves on */
static void target_ack(MacIISCSIState *s, uint8_t out)
{
    if (s->tstate != T_PHASE || !s->t_ready) {
        return;
    }
    switch (s->t_phase) {
    case PH_DATA_IN:
    case PH_DATA_OUT:
        if (!s->buf) {
            return;
        }
        if (s->t_phase == PH_DATA_OUT) {
            s->buf[s->buf_pos] = out;
        }
        if (++s->buf_pos >= s->buf_len) {
            s->buf = NULL;
            s->t_ready = false;
            scsi_req_continue(s->req);
        }
        break;
    case PH_STATUS:
        s->msg_in = 0x00;   /* command complete */
        s->t_phase = PH_MSG_IN;
        break;
    case PH_MSG_IN:
        target_go_free(s);
        break;
    case PH_MSG_OUT:
        if (out & 0x80) {
            s->lun = out & 7;           /* identify */
        } else if (out == 0x06 || out == 0x0c) {    /* abort, reset */
            target_go_free(s);
            return;
        }
        if (!(s->icr & ICR_ATN)) {
            s->t_phase = PH_CMD;
            s->cdb_len = 0;
        }
        break;
    case PH_CMD:
        if (s->cdb_len == 0) {
            s->cdb_want = cdb_length(out);
        }
        s->cdb[s->cdb_len++] = out;
        if (s->cdb_len >= s->cdb_want) {
            if (s->lun == 0xff) {
                s->lun = s->cdb[1] >> 5;
            }
            target_run_cdb(s);
        }
        break;
    }
}

/* SEL with BSY released and a target's bit on the data bus selects it */
static void target_check_select(MacIISCSIState *s)
{
    if (s->tstate == T_FREE) {
        if ((s->icr & (ICR_SEL | ICR_BSY | ICR_DB)) != (ICR_SEL | ICR_DB)) {
            return;
        }
        for (int id = 0; id < 7; id++) {
            if ((s->odr & (1 << id)) && scsi_device_find(&s->bus, 0, id, 0)) {
                s->tstate = T_SELECTED;
                s->target = id;
                s->lun = 0xff;
                s->t_ready = false;
                s->ack_pending = false;
                return;
            }
        }
    } else if (s->tstate == T_SELECTED && !(s->icr & ICR_SEL)) {
        s->tstate = T_PHASE;
        s->t_phase = (s->icr & ICR_ATN) ? PH_MSG_OUT : PH_CMD;
        s->cdb_len = 0;
        s->t_ready = true;
    }
}

/* ---- the 5380 ---- */

static bool ncr_drives_data(MacIISCSIState *s)
{
    if (s->aip) {
        return true;
    }
    if (!(s->icr & ICR_DB)) {
        return false;
    }
    return s->tstate != T_PHASE || !(s->t_phase & 1);
}

static uint8_t ncr_bus_data(MacIISCSIState *s)
{
    if (s->tstate == T_PHASE && (s->t_phase & 1)) {
        return target_peek(s);
    }
    return ncr_drives_data(s) ? s->odr : 0;
}

static uint8_t ncr_csb(MacIISCSIState *s)
{
    uint8_t v = 0;

    if (s->icr & ICR_RST) {
        v |= CSB_RST;
    }
    if (s->tstate != T_FREE || (s->icr & ICR_BSY) || s->aip) {
        v |= CSB_BSY;
    }
    if (s->icr & ICR_SEL) {
        v |= CSB_SEL;
    }
    if (s->tstate == T_PHASE) {
        v |= s->t_phase << 2;
        if (t_req(s) && !s->gap_req) {
            v |= CSB_REQ;
        }
    }
    s->gap_req = false;
    return v;
}

static uint8_t ncr_bsr(MacIISCSIState *s)
{
    uint8_t v = 0;
    bool match = s->tstate == T_PHASE && s->t_phase == (s->tcr & 7);

    if (s->end_dma) {
        v |= BSR_END_DMA;
    }
    if (ncr_drq(s) && !s->gap_drq) {
        v |= BSR_DRQ;
    }
    s->gap_drq = false;
    if (s->irq_on) {
        v |= BSR_IRQ;
    }
    if (match || (s->tstate != T_PHASE && (s->tcr & 7) == 0)) {
        v |= BSR_PHASE_MATCH;
    }
    if (s->busy_err) {
        v |= BSR_BUSY_ERR;
    }
    if (s->icr & ICR_ATN) {
        v |= BSR_ATN;
    }
    if (s->icr & ICR_ACK) {
        v |= BSR_ACK;
    }
    return v;
}

/*
 * One byte of a DMA transfer, with the DACK handshake. Returns false
 * when the 5380 has no DRQ: no byte moves.
 */
static bool ncr_dma_byte(MacIISCSIState *s, bool in, uint8_t *val)
{
    if (!ncr_drq(s) || (s->dma_dir < 0) != in) {
        return false;
    }
    if (in) {
        *val = target_peek(s);
        target_ack(s, 0);
    } else {
        s->odr = *val;
        s->odr_full = true;
    }
    s->gap_req = s->gap_drq = true;
    ncr_update(s);
    return true;
}

/*
 * A driver that polls for REQ gives up after a count of polls: A/UX's
 * sash takes 125000 as a protocol error. A real disk answers long
 * before a 16 MHz 68030 counts that far, but QEMU's disk I/O runs
 * beside the CPU and may take longer than the emulated loop. So when
 * the target waits for its disk and the driver polls, wait here for
 * the I/O to finish, as ide_cancel_dma_sync does.
 */
static void target_wait_io(MacIISCSIState *s)
{
    if (s->tstate == T_PHASE && !s->t_ready && s->req && s->req->dev &&
        s->req->dev->conf.blk) {
        blk_drain(s->req->dev->conf.blk);
    }
}

static uint8_t ncr_read(MacIISCSIState *s, int reg)
{
    if (reg == 4 || reg == 5) {
        target_wait_io(s);
    }
    switch (reg) {
    case 0:
        return ncr_bus_data(s);
    case 1:
        return (s->icr & 0x9f) | (s->aip ? ICR_AIP : 0);
    case 2:
        return s->mr;
    case 3:
        return (s->tcr & 0x0f) | (s->lbs ? TCR_LBS : 0);
    case 4:
        return ncr_csb(s);
    case 5:
        return ncr_bsr(s);
    case 6:
        return ncr_bus_data(s);
    case 7:
        ncr_clear_irq(s);
        s->busy_err = false;
        return 0;
    }
    return 0;
}

static void ncr_reset_bus(MacIISCSIState *s)
{
    target_go_free(s);
    s->busy_err = false;
    s->aip = false;
    s->dma_dir = 0;
    s->odr_full = false;
    s->end_dma = false;
    s->lbs = false;
}

static void ncr_write(MacIISCSIState *s, int reg, uint8_t val)
{
    uint8_t old;

    switch (reg) {
    case 0:
        s->odr = val;
        target_check_select(s);
        break;
    case 1:
        old = s->icr;
        s->icr = val & 0x9f;
        if ((val & ICR_RST) && !(old & ICR_RST)) {
            ncr_reset_bus(s);
            s->mr = 0;
            s->tcr = 0;
            ncr_set_irq(s);
            break;
        }
        if (!(s->mr & MR_DMA)) {
            if ((val & ICR_ACK) && !(old & ICR_ACK) && t_req(s)) {
                s->ack_pending = true;
                s->ack_byte = s->odr;
            } else if (!(val & ICR_ACK) && (old & ICR_ACK) &&
                       s->ack_pending) {
                s->ack_pending = false;
                target_ack(s, s->ack_byte);
            }
        }
        target_check_select(s);
        break;
    case 2:
        old = s->mr;
        s->mr = val;
        if ((val & MR_ARB) && !(old & MR_ARB)) {
            s->aip = s->tstate == T_FREE;
        } else if (!(val & MR_ARB)) {
            s->aip = false;
        }
        if (!(val & MR_DMA)) {
            s->dma_dir = 0;
            s->end_dma = false;
            s->lbs = false;
            s->odr_full = false;
        }
        break;
    case 3:
        s->tcr = val & 0x0f;
        break;
    case 4:
        s->ser = val;
        break;
    case 5:
        if (s->mr & MR_DMA) {
            s->dma_dir = 1;
            s->end_dma = false;
            s->lbs = false;
            s->odr_full = false;
        }
        break;
    case 6:
        break;          /* target receive: never a target */
    case 7:
        if (s->mr & MR_DMA) {
            s->dma_dir = -1;
            s->end_dma = false;
        }
        break;
    }
    ncr_update(s);
}

/* ---- the register window, 0x50010000 ---- */

static MemTxResult reg_read(void *opaque, hwaddr addr, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    MacIISCSIState *s = opaque;
    int reg = (addr >> 4) & 7;
    uint8_t v;

    if ((addr & DACK) && reg == 6 && s->dma_dir < 0) {
        if (!ncr_dma_byte(s, true, &v)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "macii-scsi: DACK read without DRQ\n");
            v = 0;
        }
    } else {
        v = ncr_read(s, reg);
    }
    *data = v * 0x01010101u;
    if (size < 4) {
        *data &= (1ull << (size * 8)) - 1;
    }
    return MEMTX_OK;
}

static MemTxResult reg_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size, MemTxAttrs attrs)
{
    MacIISCSIState *s = opaque;
    int reg = (addr >> 4) & 7;
    uint8_t v = val >> ((size - 1) * 8);    /* the even (high) byte */

    if ((addr & DACK) && reg == 0 && s->dma_dir > 0) {
        if (!ncr_dma_byte(s, false, &v)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "macii-scsi: DACK write without DRQ\n");
        }
        return MEMTX_OK;
    }
    ncr_write(s, reg, v);
    return MEMTX_OK;
}

static const MemoryRegionOps reg_ops = {
    .read_with_attrs = reg_read,
    .write_with_attrs = reg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- the pseudo-DMA window, 0x50012000 ---- */

static MemTxResult pdma_read(void *opaque, hwaddr addr, uint64_t *data,
                             unsigned size, MemTxAttrs attrs)
{
    MacIISCSIState *s = opaque;
    uint64_t v = 0;
    uint8_t b;

    for (unsigned i = 0; i < size; i++) {
        if (!ncr_dma_byte(s, true, &b)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "macii-scsi: pseudo-DMA read without DRQ "
                          "(byte %u of %u)\n", i, size);
            return MEMTX_ERROR;
        }
        v = (v << 8) | b;
    }
    *data = v;
    return MEMTX_OK;
}

static MemTxResult pdma_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size, MemTxAttrs attrs)
{
    MacIISCSIState *s = opaque;
    uint8_t b;

    for (unsigned i = 0; i < size; i++) {
        b = val >> ((size - 1 - i) * 8);
        if (!ncr_dma_byte(s, false, &b)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "macii-scsi: pseudo-DMA write without DRQ "
                          "(byte %u of %u)\n", i, size);
            return MEMTX_ERROR;
        }
    }
    return MEMTX_OK;
}

static const MemoryRegionOps pdma_ops = {
    .read_with_attrs = pdma_read,
    .write_with_attrs = pdma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const struct SCSIBusInfo maciiscsi_info = {
    .tcq = false,
    .max_target = 6,
    .max_lun = 7,
    .transfer_data = maciiscsi_transfer_data,
    .complete = maciiscsi_command_complete,
    .cancel = maciiscsi_request_cancelled,
};

static void maciiscsi_reset(DeviceState *dev)
{
    MacIISCSIState *s = MACII_SCSI(dev);

    ncr_reset_bus(s);
    s->odr = s->icr = s->mr = s->tcr = s->ser = 0;
    s->mismatch = false;
    s->gap_req = s->gap_drq = false;
    ncr_clear_irq(s);
    ncr_update(s);
}

static void maciiscsi_realize(DeviceState *dev, Error **errp)
{
    MacIISCSIState *s = MACII_SCSI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->reg_mr, OBJECT(dev), &reg_ops, s,
                          "macii-ncr5380", 0x2000);
    memory_region_init_io(&s->pdma_mr, OBJECT(dev), &pdma_ops, s,
                          "macii-scsi-pdma", 0x2000);
    sysbus_init_mmio(sbd, &s->reg_mr);
    sysbus_init_mmio(sbd, &s->pdma_mr);
    qdev_init_gpio_out_named(dev, &s->irq, "irq", 1);
    qdev_init_gpio_out_named(dev, &s->drq, "drq", 1);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &maciiscsi_info);
}

static void maciiscsi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = maciiscsi_realize;
    device_class_set_legacy_reset(dc, maciiscsi_reset);
    dc->desc = "Macintosh II SCSI (NCR 5380 and pseudo-DMA)";
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo maciiscsi_info_type = {
    .name = TYPE_MACII_SCSI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MacIISCSIState),
    .class_init = maciiscsi_class_init,
};

static void maciiscsi_register_types(void)
{
    type_register_static(&maciiscsi_info_type);
}

type_init(maciiscsi_register_types)
