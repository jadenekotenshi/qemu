/*
 * Atari TT SCSI: NCR 5380 and the TT's SCSI DMA controller
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The 5380 answers on the odd bytes of 0xff8780-0xff878f (register =
 * (address >> 1) & 7); its IRQ goes to TT MFP GPIP7 (active high). The
 * DMA controller is at 0xff8700:
 *
 *   0x01 0x03 0x05 0x07  address, high byte first
 *   0x09 0x0b 0x0d 0x0f  byte count
 *   0x10-0x13            residue: the bytes of a last, part longword
 *                        that the controller read from SCSI
 *   0x14 (word)          control; low byte bit 0 direction (1 = memory
 *                        to SCSI), bit 1 enable, bit 6 count zero and
 *                        bit 7 bus error (both read only)
 *
 * The controller pulls TT MFP GPIP5 low when its count gets to zero or
 * a transfer gets a bus error; a write to the control register ends it.
 *
 * The targets are QEMU SCSI devices; this file plays their side of the
 * bus (selection, the phases and the REQ/ACK handshake), as hp98265a.c
 * does for the MB87030. After Hatari's ncr5380.c (GPLv2+), which is
 * the reference for what Atari System V V.4 and TOS expect of it:
 * among others, enabling DMA mode while the target is already in
 * another phase than the TCR's raises the phase mismatch interrupt.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/m68k/atari.h"
#include "hw/scsi/scsi.h"
#include "scsi/constants.h"
#include "system/address-spaces.h"
#include "system/memory.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariTTSCSIState, ATARI_TTSCSI)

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

/* DMA control, low byte */
#define DC_TO_SCSI      0x01
#define DC_ENABLE       0x02
#define DC_ZERO         0x40
#define DC_BUSERR       0x80

typedef enum {
    T_FREE,         /* bus free */
    T_SELECTED,     /* BSY answered, waiting for SEL to go */
    T_PHASE,        /* connected, in t_phase, REQ when t_ready */
} TState;

struct AtariTTSCSIState {
    SysBusDevice parent_obj;

    MemoryRegion ncr_mr;
    MemoryRegion dma_mr;
    SCSIBus bus;
    qemu_irq irq;
    qemu_irq dma_irq;

    /* 5380 */
    uint8_t odr, icr, mr, tcr, ser, idr;
    bool irq_on;
    bool end_dma;
    bool lbs;
    bool busy_err;
    bool aip;
    int dma_dir;        /* 1 send, -1 initiator receive, 0 none */
    bool mismatch;

    /* DMA controller */
    uint32_t dma_addr;
    uint32_t dma_count;
    uint8_t residue[4];
    uint8_t dc_hi, dc;
    bool dma_buserr;
    bool dma_irq_on;
    bool in_dma;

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

static void scsi_dma_run(AtariTTSCSIState *s);

/* ---- interrupts ---- */

static void ncr_set_irq(AtariTTSCSIState *s)
{
    if (!s->irq_on) {
        s->irq_on = true;
        qemu_irq_raise(s->irq);
    }
}

static void ncr_clear_irq(AtariTTSCSIState *s)
{
    if (s->irq_on) {
        s->irq_on = false;
        qemu_irq_lower(s->irq);
    }
}

static void dma_set_irq(AtariTTSCSIState *s, bool on)
{
    if (s->dma_irq_on != on) {
        s->dma_irq_on = on;
        qemu_set_irq(s->dma_irq, on);
    }
}

static bool t_req(AtariTTSCSIState *s)
{
    return s->tstate == T_PHASE && s->t_ready && !s->ack_pending;
}

/*
 * In DMA mode, REQ in another phase than the TCR's raises the phase
 * mismatch interrupt and ends the DMA. Called after every event, so it
 * sees each time the condition starts.
 */
static void ncr_check_phase(AtariTTSCSIState *s)
{
    bool mm = (s->mr & MR_DMA) && !(s->mr & MR_TARGET) && t_req(s) &&
              s->t_phase != (s->tcr & 7);

    if (mm && !s->mismatch) {
        s->end_dma = true;
        s->lbs = true;
        ncr_set_irq(s);
    }
    s->mismatch = mm;
}

static void ncr_update(AtariTTSCSIState *s)
{
    scsi_dma_run(s);
    ncr_check_phase(s);
}

/* ---- the target's side ---- */

static void target_go_free(AtariTTSCSIState *s)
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

static void target_status_phase(AtariTTSCSIState *s)
{
    s->t_phase = PH_STATUS;
    s->t_ready = true;
}

static void target_run_cdb(AtariTTSCSIState *s)
{
    SCSIDevice *dev;
    int32_t len;
    uint8_t lun = s->lun;

    dev = scsi_device_find(&s->bus, 0, s->target, lun);
    if (!dev) {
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

static void ttscsi_transfer_data(SCSIRequest *req, uint32_t len)
{
    AtariTTSCSIState *s = req->hba_private;

    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    s->t_phase = s->data_in ? PH_DATA_IN : PH_DATA_OUT;
    s->t_ready = true;
    ncr_update(s);
}

static void ttscsi_command_complete(SCSIRequest *req, size_t resid)
{
    AtariTTSCSIState *s = req->hba_private;

    s->status = req->status;
    scsi_req_unref(req);
    s->req = NULL;
    s->req_done = true;
    s->buf = NULL;
    target_status_phase(s);
    ncr_update(s);
}

static void ttscsi_request_cancelled(SCSIRequest *req)
{
    AtariTTSCSIState *s = req->hba_private;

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
static uint8_t target_peek(AtariTTSCSIState *s)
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
static void target_ack(AtariTTSCSIState *s, uint8_t out)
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
static void target_check_select(AtariTTSCSIState *s)
{
    if (s->tstate == T_FREE) {
        if ((s->icr & (ICR_SEL | ICR_BSY | ICR_DB)) != (ICR_SEL | ICR_DB)) {
            return;
        }
        for (int id = 0; id < 8; id++) {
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

/* ---- the DMA controller ---- */

static void dma_save_residue(AtariTTSCSIState *s)
{
    uint32_t base = s->dma_addr & ~3;
    int n = s->dma_addr & 3;

    memset(s->residue, 0, sizeof(s->residue));
    if (n) {
        address_space_read(&address_space_memory, base,
                           MEMTXATTRS_UNSPECIFIED, s->residue, n);
    }
}

/*
 * Move data while the 5380 is in DMA mode, the controller is on, and
 * the target has REQ in the TCR's data phase.
 */
static void scsi_dma_run(AtariTTSCSIState *s)
{
    bool moved = false;
    bool to_scsi = s->dc & DC_TO_SCSI;

    if (s->in_dma) {
        return;
    }
    s->in_dma = true;
    while (s->dma_dir && (s->mr & MR_DMA) && (s->dc & DC_ENABLE) &&
           s->dma_count && !s->dma_buserr && t_req(s) &&
           s->t_phase == (s->tcr & 7)) {
        bool in = s->t_phase & 1;
        uint32_t n;
        MemTxResult r;

        if (in == to_scsi) {
            break;      /* the controller goes the other way */
        }
        if ((s->t_phase == PH_DATA_IN || s->t_phase == PH_DATA_OUT) &&
            s->buf) {
            n = MIN(s->dma_count, s->buf_len - s->buf_pos);
            r = address_space_rw(&address_space_memory, s->dma_addr,
                                 MEMTXATTRS_UNSPECIFIED,
                                 s->buf + s->buf_pos, n, in);
            if (r != MEMTX_OK) {
                s->dma_buserr = true;
                break;
            }
            s->dma_addr += n;
            s->dma_count -= n;
            s->buf_pos += n;
            moved = true;
            if (s->buf_pos >= s->buf_len) {
                s->buf = NULL;
                s->t_ready = false;
                scsi_req_continue(s->req);
            }
        } else {
            uint8_t b = 0;

            if (in) {
                b = target_peek(s);
                r = address_space_write(&address_space_memory, s->dma_addr,
                                        MEMTXATTRS_UNSPECIFIED, &b, 1);
            } else {
                r = address_space_read(&address_space_memory, s->dma_addr,
                                       MEMTXATTRS_UNSPECIFIED, &b, 1);
            }
            if (r != MEMTX_OK) {
                s->dma_buserr = true;
                break;
            }
            s->dma_addr++;
            s->dma_count--;
            moved = true;
            target_ack(s, b);
        }
    }
    s->in_dma = false;
    if (moved && !to_scsi) {
        dma_save_residue(s);
    }
    if ((moved && s->dma_count == 0) || s->dma_buserr) {
        dma_set_irq(s, true);
    }
}

static uint8_t dma_status(AtariTTSCSIState *s)
{
    return (s->dc & 0x3f) | (s->dma_count ? 0 : DC_ZERO) |
           (s->dma_buserr ? DC_BUSERR : 0);
}

static void dma_write_ctrl(AtariTTSCSIState *s, uint8_t val)
{
    s->dc = val & 0x3f;
    dma_set_irq(s, false);
    if (s->dc & DC_ENABLE) {
        s->dma_buserr = false;
    }
    ncr_update(s);
}

static uint64_t dma_read(void *opaque, hwaddr addr, unsigned size)
{
    AtariTTSCSIState *s = opaque;

    if (addr < 0x10) {
        if (!(addr & 1)) {
            return 0;
        }
        if (addr < 8) {
            return s->dma_addr >> (8 * (3 - (addr >> 1)));
        }
        return s->dma_count >> (8 * (3 - ((addr - 8) >> 1)));
    }
    if (addr < 0x14) {
        return s->residue[addr - 0x10];
    }
    if (addr == 0x14) {
        return s->dc_hi;
    }
    if (addr == 0x15) {
        return dma_status(s);
    }
    return 0;
}

static void dma_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    AtariTTSCSIState *s = opaque;
    int shift;

    if (addr < 0x10) {
        if (!(addr & 1)) {
            return;
        }
        if (addr < 8) {
            shift = 8 * (3 - (addr >> 1));
            s->dma_addr = (s->dma_addr & ~(0xffu << shift)) |
                          ((uint32_t)(val & 0xff) << shift);
        } else {
            shift = 8 * (3 - ((addr - 8) >> 1));
            s->dma_count = (s->dma_count & ~(0xffu << shift)) |
                           ((uint32_t)(val & 0xff) << shift);
        }
        return;
    }
    if (addr < 0x14) {
        s->residue[addr - 0x10] = val;
        return;
    }
    if (addr == 0x14) {
        s->dc_hi = val;
        return;
    }
    if (addr == 0x15) {
        dma_write_ctrl(s, val);
    }
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read,
    .write = dma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* ---- the 5380 ---- */

static bool ncr_drives_data(AtariTTSCSIState *s)
{
    if (s->aip) {
        return true;
    }
    if (!(s->icr & ICR_DB)) {
        return false;
    }
    return s->tstate != T_PHASE || !(s->t_phase & 1);
}

static uint8_t ncr_bus_data(AtariTTSCSIState *s)
{
    if (s->tstate == T_PHASE && (s->t_phase & 1)) {
        return target_peek(s);
    }
    return ncr_drives_data(s) ? s->odr : 0;
}

static uint8_t ncr_csb(AtariTTSCSIState *s)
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
        if (t_req(s)) {
            v |= CSB_REQ;
        }
    }
    return v;
}

static uint8_t ncr_bsr(AtariTTSCSIState *s)
{
    uint8_t v = 0;
    bool match = s->tstate == T_PHASE && s->t_phase == (s->tcr & 7);

    if (s->end_dma) {
        v |= BSR_END_DMA;
    }
    if (s->dma_dir && !(s->dc & DC_ENABLE) && t_req(s) && match) {
        v |= BSR_DRQ;
    }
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

/* the CPU's DMA handshake through register 6 (in) or 0 (out) */
static void ncr_pseudo_dma(AtariTTSCSIState *s, uint8_t out)
{
    if (t_req(s) && s->t_phase == (s->tcr & 7)) {
        target_ack(s, out);
    }
}

static uint8_t ncr_read(AtariTTSCSIState *s, int reg)
{
    uint8_t v;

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
        v = ncr_bus_data(s);
        if (s->dma_dir < 0 && (s->mr & MR_DMA)) {
            ncr_pseudo_dma(s, 0);
            ncr_update(s);
        }
        s->idr = v;
        return v;
    case 7:
        ncr_clear_irq(s);
        s->busy_err = false;
        return 0;
    }
    return 0;
}

static void ncr_reset_bus(AtariTTSCSIState *s)
{
    target_go_free(s);
    s->busy_err = false;
    s->aip = false;
    s->dma_dir = 0;
    s->end_dma = false;
    s->lbs = false;
}

static void ncr_write(AtariTTSCSIState *s, int reg, uint8_t val)
{
    uint8_t old;

    switch (reg) {
    case 0:
        s->odr = val;
        if (s->dma_dir > 0 && (s->mr & MR_DMA)) {
            ncr_pseudo_dma(s, val);
        }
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

static uint64_t ncr_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    AtariTTSCSIState *s = opaque;

    if (!(addr & 1)) {
        return 0;
    }
    return ncr_read(s, (addr >> 1) & 7);
}

static void ncr_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    AtariTTSCSIState *s = opaque;

    if (addr & 1) {
        ncr_write(s, (addr >> 1) & 7, val);
    }
}

static const MemoryRegionOps ncr_ops = {
    .read = ncr_mmio_read,
    .write = ncr_mmio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static const struct SCSIBusInfo ttscsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = ttscsi_transfer_data,
    .complete = ttscsi_command_complete,
    .cancel = ttscsi_request_cancelled,
};

static void ttscsi_reset(DeviceState *dev)
{
    AtariTTSCSIState *s = ATARI_TTSCSI(dev);

    ncr_reset_bus(s);
    s->odr = s->icr = s->mr = s->tcr = s->ser = s->idr = 0;
    s->mismatch = false;
    ncr_clear_irq(s);
    s->dma_addr = 0;
    s->dma_count = 0;
    s->dc = s->dc_hi = 0;
    s->dma_buserr = false;
    memset(s->residue, 0, sizeof(s->residue));
    dma_set_irq(s, false);
}

static void ttscsi_realize(DeviceState *dev, Error **errp)
{
    AtariTTSCSIState *s = ATARI_TTSCSI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->ncr_mr, OBJECT(dev), &ncr_ops, s,
                          "atari-ncr5380", 0x10);
    memory_region_init_io(&s->dma_mr, OBJECT(dev), &dma_ops, s,
                          "atari-scsi-dma", 0x20);
    sysbus_init_mmio(sbd, &s->ncr_mr);
    sysbus_init_mmio(sbd, &s->dma_mr);
    qdev_init_gpio_out_named(dev, &s->irq, "irq", 1);
    qdev_init_gpio_out_named(dev, &s->dma_irq, "dma-irq", 1);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &ttscsi_info);
}

static void ttscsi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ttscsi_realize;
    device_class_set_legacy_reset(dc, ttscsi_reset);
    dc->desc = "Atari TT SCSI (NCR 5380 and DMA)";
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo ttscsi_info_type = {
    .name = TYPE_ATARI_TTSCSI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariTTSCSIState),
    .class_init = ttscsi_class_init,
};

static void ttscsi_register_types(void)
{
    type_register_static(&ttscsi_info_type);
}

type_init(ttscsi_register_types)
