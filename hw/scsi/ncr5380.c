/*
 * NCR 5380 SCSI controller, also Sony's CXD1180
 *
 * Eight byte registers. The chip is a window on the SCSI bus: software does
 * the arbitration, the selection and the handshake of each byte itself, and
 * in DMA mode the chip does the handshake for data that a DMA controller
 * moves. The targets are LEMU's SCSI devices; this file plays their side of
 * the bus. The chip is always the initiator here, and its EOP pin, which ends
 * a DMA, is not modelled.
 *
 * After the 5380 in hw/m68k/atari-scsi.c, which follows Hatari's ncr5380.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/scsi/ncr5380.h"
#include "migration/vmstate.h"
#include "scsi/constants.h"
#include "trace.h"

/* bus phases: MSG, C/D, I/O */
#define PH_DATA_OUT     0
#define PH_DATA_IN      1
#define PH_CMD          2
#define PH_STATUS       3
#define PH_MSG_OUT      6
#define PH_MSG_IN       7

/* 1: initiator command register */
#define ICR_RST         0x80
#define ICR_AIP         0x40    /* read */
#define ICR_LA          0x20    /* read */
#define ICR_ACK         0x10
#define ICR_BSY         0x08
#define ICR_SEL         0x04
#define ICR_ATN         0x02
#define ICR_DB          0x01
#define ICR_WRITE       0x9f

/* 2: mode register */
#define MR_TARGET       0x40
#define MR_MON_BSY      0x04
#define MR_DMA          0x02
#define MR_ARB          0x01

/* 3: target command register */
#define TCR_PHASE       0x07

/* 4: current bus status */
#define CSB_RST         0x80
#define CSB_BSY         0x40
#define CSB_REQ         0x20
#define CSB_SEL         0x02

/* 5: bus and status */
#define BSR_DRQ         0x40
#define BSR_IRQ         0x10
#define BSR_PHASE_MATCH 0x08
#define BSR_BUSY_ERR    0x04
#define BSR_ATN         0x02
#define BSR_ACK         0x01

typedef enum {
    T_FREE,         /* bus free */
    T_SELECTED,     /* BSY answered, waiting for SEL to go */
    T_PHASE,        /* connected, in phase, REQ when ready */
} TargetState;

struct NCR5380State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    SCSIBus bus;
    qemu_irq irq;
    NCR5380DMAFunc dma;
    void *dma_opaque;

    uint8_t odr, icr, mode, tcr;
    bool irq_on;
    bool busy_err;
    bool aip;
    int dma_dir;        /* 1 send, -1 receive, 0 none */
    bool in_dma;
    bool mismatch;

    /* the target's side */
    TargetState tstate;
    int target;
    int lun;            /* -1: no IDENTIFY message yet */
    uint8_t phase;
    bool ready;
    bool ack_pending;
    uint8_t ack_byte;
    uint8_t cdb[16];
    uint32_t cdb_len, cdb_want;
    uint8_t status;
    uint8_t msg_in;
    SCSIRequest *req;
    uint8_t *buf;
    uint32_t buf_len, buf_pos;
    bool data_in;
    bool req_done;
};

void ncr5380_set_dma(NCR5380State *s, NCR5380DMAFunc fn, void *opaque)
{
    s->dma = fn;
    s->dma_opaque = opaque;
}

SCSIBus *ncr5380_bus(NCR5380State *s)
{
    return &s->bus;
}

static void ncr_set_irq(NCR5380State *s, bool on)
{
    if (s->irq_on != on) {
        s->irq_on = on;
        trace_ncr5380_irq(on);
        qemu_set_irq(s->irq, on);
    }
}

static bool target_req(NCR5380State *s)
{
    return s->tstate == T_PHASE && s->ready && !s->ack_pending;
}

static bool phase_match(NCR5380State *s)
{
    return s->tstate == T_PHASE && s->phase == (s->tcr & TCR_PHASE);
}

/* ---- the target's side ------------------------------------------------- */

static void target_go_free(NCR5380State *s)
{
    SCSIRequest *req = s->req;

    if (req) {
        s->req = NULL;
        scsi_req_cancel(req);
        scsi_req_unref(req);
    }
    if (s->tstate != T_FREE && (s->mode & MR_MON_BSY)) {
        s->busy_err = true;
        ncr_set_irq(s, true);
    }
    s->tstate = T_FREE;
    s->ready = false;
    s->ack_pending = false;
    s->buf = NULL;
}

static void target_go_phase(NCR5380State *s, uint8_t phase)
{
    trace_ncr5380_phase(phase);
    s->phase = phase;
    s->ready = true;
}

static void target_run_cdb(NCR5380State *s)
{
    SCSIDevice *dev;
    int32_t len;
    int lun = s->lun < 0 ? s->cdb[1] >> 5 : s->lun;

    trace_ncr5380_command(s->target, lun, s->cdb[0], s->cdb_len);
    dev = scsi_device_find(&s->bus, 0, s->target, lun);
    if (!dev) {
        s->status = CHECK_CONDITION;
        target_go_phase(s, PH_STATUS);
        return;
    }
    s->ready = false;
    s->req_done = false;
    s->buf = NULL;
    s->req = scsi_req_new(dev, 0, lun, s->cdb, s->cdb_len, s);
    len = scsi_req_enqueue(s->req);
    if (len && !s->req_done) {
        s->data_in = len > 0;
        scsi_req_continue(s->req);
    }
}

static uint32_t cdb_length(uint8_t op)
{
    switch (op >> 5) {
    case 0:
    case 6:             /* vendor's */
        return 6;
    case 4:
        return 16;
    case 5:
        return 12;
    default:
        return 10;
    }
}

/* The byte that the target drives in a phase to the initiator */
static uint8_t target_peek(NCR5380State *s)
{
    switch (s->phase) {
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

static void target_data_done(NCR5380State *s, uint32_t n)
{
    s->buf_pos += n;
    if (s->buf_pos >= s->buf_len) {
        s->buf = NULL;
        s->ready = false;
        scsi_req_continue(s->req);
    }
}

/* A handshake is done: the target has taken the byte, or moves on */
static void target_ack(NCR5380State *s, uint8_t out)
{
    if (s->tstate != T_PHASE || !s->ready) {
        return;
    }
    switch (s->phase) {
    case PH_DATA_IN:
    case PH_DATA_OUT:
        if (s->phase == PH_DATA_OUT) {
            s->buf[s->buf_pos] = out;
        }
        target_data_done(s, 1);
        break;
    case PH_STATUS:
        s->msg_in = 0x00;               /* command complete */
        target_go_phase(s, PH_MSG_IN);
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
            s->cdb_len = 0;
            target_go_phase(s, PH_CMD);
        }
        break;
    case PH_CMD:
        if (s->cdb_len == 0) {
            s->cdb_want = cdb_length(out);
        }
        s->cdb[s->cdb_len++] = out;
        if (s->cdb_len >= s->cdb_want) {
            target_run_cdb(s);
        }
        break;
    }
}

/* SEL without BSY, and the bit of a target on the data bus, select it */
static void target_check_select(NCR5380State *s)
{
    int id;

    if (s->tstate == T_FREE) {
        if ((s->icr & (ICR_SEL | ICR_BSY | ICR_DB)) != (ICR_SEL | ICR_DB)) {
            return;
        }
        for (id = 0; id < 8; id++) {
            if ((s->odr & (1 << id)) && scsi_device_find(&s->bus, 0, id, 0)) {
                s->tstate = T_SELECTED;
                s->target = id;
                s->lun = -1;
                s->ready = false;
                s->ack_pending = false;
                return;
            }
        }
    } else if (s->tstate == T_SELECTED && !(s->icr & ICR_SEL)) {
        s->tstate = T_PHASE;
        s->cdb_len = 0;
        target_go_phase(s, (s->icr & ICR_ATN) ? PH_MSG_OUT : PH_CMD);
    }
}

/* ---- DMA --------------------------------------------------------------- */

static bool ncr_dma_ready(NCR5380State *s)
{
    return s->dma_dir && (s->mode & MR_DMA) && target_req(s) &&
           phase_match(s) && (s->phase & 1) == (s->dma_dir < 0);
}

static void ncr_dma_run(NCR5380State *s)
{
    if (s->in_dma || !s->dma) {
        return;
    }
    s->in_dma = true;
    while (ncr_dma_ready(s)) {
        bool in = s->phase & 1;
        int n;

        if (s->buf) {
            n = s->dma(s->dma_opaque, s->buf + s->buf_pos,
                       s->buf_len - s->buf_pos, in);
            if (n <= 0) {
                break;
            }
            target_data_done(s, n);
        } else {
            uint8_t b = in ? target_peek(s) : 0;

            if (s->dma(s->dma_opaque, &b, 1, in) <= 0) {
                break;
            }
            target_ack(s, b);
        }
    }
    s->in_dma = false;
}

/*
 * After each event: move the data that can move. In DMA mode, a REQ in
 * another phase than that of the TCR ends the DMA with an interrupt.
 */
static void ncr_update(NCR5380State *s)
{
    bool mismatch;

    if (s->in_dma) {
        return;
    }
    ncr_dma_run(s);
    mismatch = (s->mode & MR_DMA) && !(s->mode & MR_TARGET) &&
               target_req(s) && !phase_match(s);
    if (mismatch && !s->mismatch) {
        ncr_set_irq(s, true);
    }
    s->mismatch = mismatch;
}

void ncr5380_dma_kick(NCR5380State *s)
{
    ncr_update(s);
}

static void ncr_transfer_data(SCSIRequest *req, uint32_t len)
{
    NCR5380State *s = req->hba_private;

    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    target_go_phase(s, s->data_in ? PH_DATA_IN : PH_DATA_OUT);
    ncr_update(s);
}

static void ncr_command_complete(SCSIRequest *req, size_t resid)
{
    NCR5380State *s = req->hba_private;

    s->status = req->status;
    s->req = NULL;
    s->req_done = true;
    s->buf = NULL;
    scsi_req_unref(req);
    target_go_phase(s, PH_STATUS);
    ncr_update(s);
}

static void ncr_request_cancelled(SCSIRequest *req)
{
    /* target_go_free() has dropped it */
}

static const struct SCSIBusInfo ncr_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = ncr_transfer_data,
    .complete = ncr_command_complete,
    .cancel = ncr_request_cancelled,
};

/* ---- registers --------------------------------------------------------- */

static uint8_t ncr_bus_data(NCR5380State *s)
{
    if (s->tstate == T_PHASE && (s->phase & 1)) {
        return target_peek(s);
    }
    return s->aip || (s->icr & ICR_DB) ? s->odr : 0;
}

static uint8_t ncr_bus_status(NCR5380State *s)
{
    uint8_t val = 0;

    if (s->icr & ICR_RST) {
        val |= CSB_RST;
    }
    if (s->tstate != T_FREE || (s->icr & ICR_BSY) || s->aip) {
        val |= CSB_BSY;
    }
    if (s->icr & ICR_SEL) {
        val |= CSB_SEL;
    }
    if (s->tstate == T_PHASE) {
        val |= s->phase << 2;
        val |= target_req(s) ? CSB_REQ : 0;
    }
    return val;
}

static uint8_t ncr_bus_and_status(NCR5380State *s)
{
    return (ncr_dma_ready(s) ? BSR_DRQ : 0) |
           (s->irq_on ? BSR_IRQ : 0) |
           (phase_match(s) || (s->tstate != T_PHASE && !(s->tcr & TCR_PHASE))
            ? BSR_PHASE_MATCH : 0) |
           (s->busy_err ? BSR_BUSY_ERR : 0) |
           (s->icr & ICR_ATN ? BSR_ATN : 0) |
           (s->icr & ICR_ACK ? BSR_ACK : 0);
}

static uint64_t ncr_read(void *opaque, hwaddr addr, unsigned size)
{
    NCR5380State *s = opaque;
    uint8_t val = 0;

    switch (addr) {
    case 0:
        val = ncr_bus_data(s);
        break;
    case 1:
        val = (s->icr & ICR_WRITE) | (s->aip ? ICR_AIP : 0);
        break;
    case 2:
        val = s->mode;
        break;
    case 3:
        val = s->tcr;
        break;
    case 4:
        val = ncr_bus_status(s);
        break;
    case 5:
        val = ncr_bus_and_status(s);
        break;
    case 6:
        val = ncr_bus_data(s);
        if (ncr_dma_ready(s) && s->dma_dir < 0) {
            /* the CPU does the DMA */
            target_ack(s, 0);
            ncr_update(s);
        }
        break;
    case 7:
        s->busy_err = false;
        ncr_set_irq(s, false);
        break;
    }
    trace_ncr5380_read(addr, val);
    return val;
}

static void ncr_reset_bus(NCR5380State *s)
{
    s->mode = 0;
    s->tcr = 0;
    target_go_free(s);
    s->busy_err = false;
    s->aip = false;
    s->dma_dir = 0;
    s->mismatch = false;
}

static void ncr_write_icr(NCR5380State *s, uint8_t val)
{
    uint8_t old = s->icr;

    s->icr = val & ICR_WRITE;
    if ((val & ICR_RST) && !(old & ICR_RST)) {
        ncr_reset_bus(s);
        ncr_set_irq(s, true);
        return;
    }
    if ((val & ICR_ACK) && !(old & ICR_ACK) && target_req(s)) {
        s->ack_pending = true;
        s->ack_byte = s->odr;
    } else if (!(val & ICR_ACK) && s->ack_pending) {
        s->ack_pending = false;
        target_ack(s, s->ack_byte);
    }
    target_check_select(s);
}

static void ncr_write_mode(NCR5380State *s, uint8_t val)
{
    if (!(val & MR_ARB)) {
        s->aip = false;
    } else if (!(s->mode & MR_ARB)) {
        s->aip = s->tstate == T_FREE;
    }
    if (!(val & MR_DMA)) {
        s->dma_dir = 0;
    }
    /* It is the level of BSY that counts: the bus may be free already */
    if ((val & MR_MON_BSY) && s->tstate == T_FREE && !(s->icr & ICR_BSY)) {
        s->busy_err = true;
        ncr_set_irq(s, true);
    }
    s->mode = val;
}

static void ncr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NCR5380State *s = opaque;

    trace_ncr5380_write(addr, val);
    switch (addr) {
    case 0:
        s->odr = val;
        if (ncr_dma_ready(s) && s->dma_dir > 0) {
            target_ack(s, val);
        }
        target_check_select(s);
        break;
    case 1:
        ncr_write_icr(s, val);
        break;
    case 2:
        ncr_write_mode(s, val);
        break;
    case 3:
        s->tcr = val & 0x0f;
        break;
    case 5:             /* start DMA send */
    case 7:             /* start DMA receive */
        if (s->mode & MR_DMA) {
            s->dma_dir = addr == 5 ? 1 : -1;
        }
        break;
    }
    ncr_update(s);
}

static const MemoryRegionOps ncr_ops = {
    .read = ncr_read,
    .write = ncr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void ncr_reset(DeviceState *dev)
{
    NCR5380State *s = NCR5380(dev);

    ncr_reset_bus(s);
    s->odr = 0;
    s->icr = 0;
    ncr_set_irq(s, false);
}

static void ncr_realize(DeviceState *dev, Error **errp)
{
    NCR5380State *s = NCR5380(dev);

    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &ncr_scsi_info);
}

static void ncr_init(Object *obj)
{
    NCR5380State *s = NCR5380(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mr, obj, &ncr_ops, s, TYPE_NCR5380, 8);
    sysbus_init_mmio(sbd, &s->mr);
    sysbus_init_irq(sbd, &s->irq);
}

static const VMStateDescription vmstate_ncr5380 = {
    .name = TYPE_NCR5380,
    .unmigratable = true,
};

static void ncr_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ncr_realize;
    dc->vmsd = &vmstate_ncr5380;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    device_class_set_legacy_reset(dc, ncr_reset);
}

static const TypeInfo ncr_info = {
    .name = TYPE_NCR5380,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NCR5380State),
    .instance_init = ncr_init,
    .class_init = ncr_class_init,
};

static void ncr_register_types(void)
{
    type_register_static(&ncr_info);
}

type_init(ncr_register_types)
