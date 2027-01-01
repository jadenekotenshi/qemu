/*
 * Fujitsu MB89352 SCSI protocol controller (SPC)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The chip of the OMRON LUNA workstations and the Sharp X68030, as the
 * initiator.  It selects a target, moves the bytes of one bus phase with its
 * Transfer command, and lets the host do a byte by hand with Set ACK/REQ
 * and Reset ACK/REQ.  The data of a Transfer go through an 8 byte FIFO: by
 * DMA, or by the host through DREG.
 *
 * The bus is modelled a phase at a time over QEMU's SCSI layer, as in
 * wd33c93.c: the target is a small state machine, driven by the SCSIRequest
 * of its command.  Not modelled: the target role, reselection, parity
 * errors, and what the diagnostic mode does with the chip's own outputs.
 *
 * References: the MB87030/MB89352 data sheets, the spc(4) drivers of NetBSD
 * and OpenBSD, and MAME (mb87030.cpp by Sven Schnelle).
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/scsi/mb89352.h"
#include "migration/vmstate.h"
#include "scsi/constants.h"
#include "scsi/utils.h"
#include "trace.h"

enum {
    R_BDID, R_SCTL, R_SCMD, R_TMOD, R_INTS, R_PSNS_SDGC, R_SSTS, R_SERR,
    R_PCTL, R_MBC, R_DREG, R_TEMP, R_TCH, R_TCM, R_TCL, R_EXBF,
};

#define SCTL_INT_ENABLE     0x01
#define SCTL_DIAG           0x20
#define SCTL_CTRL_RESET     0x40
#define SCTL_DISABLE        0x80

#define SCMD_TERM           0x01    /* pad: go on past the count */
#define SCMD_PROGRAM        0x04    /* data through DREG, not by DMA */
#define SCMD_RST_OUT        0x10
#define SCMD_COMMAND(v)     ((v) >> 5)
enum {
    CMD_BUS_RELEASE, CMD_SELECT, CMD_RESET_ATN, CMD_SET_ATN,
    CMD_TRANSFER, CMD_PAUSE, CMD_RESET_ACK, CMD_SET_ACK,
};

#define INTS_TIMEOUT        0x04
#define INTS_SERVICE        0x08
#define INTS_COMPLETE       0x10
#define INTS_DISCONNECTED   0x20

#define PSNS_BSY            0x08
#define PSNS_SEL            0x10
#define PSNS_ATN            0x20
#define PSNS_ACK            0x40
#define PSNS_REQ            0x80

#define SSTS_EMPTY          0x01
#define SSTS_FULL           0x02
#define SSTS_TC_ZERO        0x04
#define SSTS_XFER           0x10
#define SSTS_BUSY           0x20
#define SSTS_INITIATOR      0x80

#define SERR_XFER_OUT       0x20
#define SDGC_XFER_ENABLE    0x20
#define PCTL_BUS_FREE_IE    0x80

/* bus phases: MSG, C/D, I/O, as in PCTL and PSNS */
#define PH_DATA_OUT         0
#define PH_DATA_IN          1
#define PH_COMMAND          2
#define PH_STATUS           3
#define PH_MSG_OUT          6
#define PH_MSG_IN           7

/* No target answers: shorter than the 250 ms that drivers ask for */
#define SPC_TIMEOUT_NS      (2 * SCALE_MS)

static void mb89352_run(MB89352State *s);

static bool phase_is_in(int phase)
{
    return phase & 1;
}

/* -------- the interrupt and DREQ lines -------- */

/* The host shall read or write DREG: an interrupt for it, if enabled */
static bool mb89352_xfer_out(MB89352State *s)
{
    if (!(s->sdgc & SDGC_XFER_ENABLE) || s->xfer_dma) {
        return false;
    }
    if (phase_is_in(s->pctl)) {
        return s->fifo_len;
    }
    return s->xfer && !s->fifo_len && s->tc && s->req;
}

static void mb89352_update(MB89352State *s)
{
    bool dreq = false;

    if (s->xfer && s->xfer_dma) {
        if (phase_is_in(s->pctl)) {
            dreq = s->fifo_len;
        } else {
            dreq = s->req && s->phase == (s->pctl & 7) &&
                   s->fifo_len < MB89352_FIFO && s->tc > s->fifo_len;
        }
    }
    qemu_set_irq(s->irq, (s->sctl & SCTL_INT_ENABLE) &&
                         (s->ints || mb89352_xfer_out(s)));
    qemu_set_irq(s->dreq, dreq);
}

static void mb89352_raise(MB89352State *s, uint8_t ints)
{
    trace_mb89352_ints(ints);
    s->ints |= ints;
}

/* -------- the target, a phase at a time -------- */

static void tgt_bus_free(MB89352State *s)
{
    if (s->sreq) {
        scsi_req_cancel(s->sreq);
    }
    s->connected = false;
    s->req = s->ack = s->atn = false;
    s->phase = -1;
    s->buf = NULL;
    s->buf_len = s->buf_pos = 0;
    s->cdb_len = s->cdb_need = s->msgout_len = 0;
    s->pending_phase = s->after_msgin = -1;
}

/* Go to a phase, by way of MESSAGE OUT when the initiator asks for it */
static void tgt_enter(MB89352State *s, int phase)
{
    if (s->atn && phase != PH_MSG_OUT) {
        s->pending_phase = phase;
        phase = PH_MSG_OUT;
    }
    trace_mb89352_phase(s->target, phase);
    s->phase = phase;
    s->req = true;
}

static void tgt_msgin(MB89352State *s, uint8_t msg, int after)
{
    s->msgin = msg;
    s->after_msgin = after;
    tgt_enter(s, PH_MSG_IN);
}

static void tgt_start_command(MB89352State *s)
{
    SCSIDevice *dev;
    int32_t len;

    if (s->lun < 0) {
        /* no IDENTIFY message: the LUN is in the command, as in SCSI-1 */
        s->lun = s->cdb[1] >> 5;
    }
    dev = scsi_device_find(&s->bus, 0, s->target, s->lun);
    trace_mb89352_cdb(s->target, s->lun, s->cdb[0], s->cdb_len);
    s->req = false;
    s->sreq = scsi_req_new(dev ?: s->dev, s->tag++, s->lun, s->cdb,
                           s->cdb_len, s);
    len = scsi_req_enqueue(s->sreq);
    if (len != 0 && s->sreq) {
        scsi_req_continue(s->sreq);
    }
}

static void tgt_msgout_done(MB89352State *s)
{
    int next = s->pending_phase < 0 ? PH_COMMAND : s->pending_phase;
    bool reject = false;
    int i = 0;

    while (i < s->msgout_len) {
        uint8_t m = s->msgout[i++];

        if (m & 0x80) {                         /* IDENTIFY */
            s->lun = m & 7;
        } else if (m == 0x06 || m == 0x0c) {    /* ABORT, DEVICE RESET */
            tgt_bus_free(s);
            return;
        } else if (m == 0x01) {                 /* extended: none of them */
            i += 1 + (i < s->msgout_len ? s->msgout[i] : 0);
            reject = true;
        } else if (m != 0x05 && m != 0x07 && m != 0x08) {
            reject = true;
        }
    }
    s->msgout_len = 0;
    s->pending_phase = -1;
    if (reject) {
        tgt_msgin(s, 0x07, next);
    } else {
        tgt_enter(s, next);
    }
}

/* The target takes a byte in MESSAGE OUT, COMMAND or DATA OUT */
static void tgt_put(MB89352State *s, uint8_t b)
{
    switch (s->phase) {
    case PH_MSG_OUT:
        if (s->msgout_len < sizeof(s->msgout)) {
            s->msgout[s->msgout_len++] = b;
        }
        if (!s->atn) {
            tgt_msgout_done(s);
        }
        break;
    case PH_COMMAND:
        if (!s->cdb_len) {
            int len = scsi_cdb_length(&b);

            s->cdb_need = len > 0 ? len : 6;
        }
        s->cdb[s->cdb_len++] = b;
        if (s->cdb_len >= s->cdb_need) {
            tgt_start_command(s);
        }
        break;
    case PH_DATA_OUT:
        s->buf[s->buf_pos++] = b;
        if (s->buf_pos >= s->buf_len) {
            s->req = false;
            scsi_req_continue(s->sreq);
        }
        break;
    }
}

/* The byte on the bus in DATA IN, STATUS or MESSAGE IN */
static uint8_t tgt_peek(MB89352State *s)
{
    switch (s->phase) {
    case PH_DATA_IN:
        return s->buf[s->buf_pos];
    case PH_STATUS:
        return s->status_byte;
    case PH_MSG_IN:
        return s->msgin;
    }
    return 0;
}

static uint8_t tgt_get(MB89352State *s)
{
    uint8_t b = tgt_peek(s);

    switch (s->phase) {
    case PH_DATA_IN:
        if (++s->buf_pos >= s->buf_len) {
            s->req = false;
            scsi_req_continue(s->sreq);
        }
        break;
    case PH_STATUS:
        tgt_msgin(s, 0x00, -1);     /* COMMAND COMPLETE, then bus free */
        break;
    case PH_MSG_IN:
        s->req = false;             /* until the initiator drops ACK */
        break;
    }
    return b;
}

/* The initiator drops ACK: the target goes on after a message */
static void tgt_ack_dropped(MB89352State *s)
{
    if (!s->connected || s->phase != PH_MSG_IN || s->req) {
        return;
    }
    if (s->after_msgin < 0) {
        tgt_bus_free(s);
    } else {
        tgt_enter(s, s->after_msgin);
    }
}

static bool tgt_select(MB89352State *s)
{
    uint8_t ids = s->temp & ~(1 << s->bdid);
    SCSIDevice *dev;
    int id;

    if (!ids) {
        return false;
    }
    id = ctz32(ids);
    dev = scsi_device_find(&s->bus, 0, id, 0);
    if (!dev || dev->id != id) {
        return false;
    }
    s->connected = true;
    s->target = id;
    s->lun = -1;
    s->dev = dev;
    tgt_enter(s, s->atn ? PH_MSG_OUT : PH_COMMAND);
    return true;
}

/* -------- the SCSI layer -------- */

static void mb89352_transfer_data(SCSIRequest *req, uint32_t len)
{
    MB89352State *s = req->hba_private;

    if (req != s->sreq) {
        return;
    }
    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    tgt_enter(s, req->cmd.mode == SCSI_XFER_TO_DEV ? PH_DATA_OUT
                                                   : PH_DATA_IN);
    mb89352_run(s);
}

static void mb89352_command_complete(SCSIRequest *req, size_t resid)
{
    MB89352State *s = req->hba_private;

    if (req != s->sreq) {
        return;
    }
    s->status_byte = req->status;
    s->sreq = NULL;
    s->buf = NULL;
    scsi_req_unref(req);
    tgt_enter(s, PH_STATUS);
    mb89352_run(s);
}

static void mb89352_request_cancelled(SCSIRequest *req)
{
    MB89352State *s = req->hba_private;

    if (req == s->sreq) {
        s->sreq = NULL;
        s->buf = NULL;
        scsi_req_unref(req);
    }
}

static const struct SCSIBusInfo mb89352_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = mb89352_transfer_data,
    .complete = mb89352_command_complete,
    .cancel = mb89352_request_cancelled,
};

/* -------- the chip's commands -------- */

static void mb89352_finish(MB89352State *s, uint8_t ints)
{
    s->xfer = false;
    s->xfer_seen = false;
    mb89352_raise(s, ints);
}

static uint8_t mb89352_fifo_pop(MB89352State *s)
{
    uint8_t b = s->fifo[0];

    memmove(s->fifo, s->fifo + 1, --s->fifo_len);
    return b;
}

/* One byte of a Transfer over the bus; false while it has to wait */
static bool mb89352_xfer_step(MB89352State *s)
{
    bool term = s->scmd & SCMD_TERM;
    int phase = s->phase;
    bool in = phase_is_in(s->pctl);
    uint8_t b;

    if (!s->connected) {
        s->xfer = s->xfer_seen = false;
        return false;
    }
    if (!s->tc && !term && !s->xfer_empty) {
        if (in && s->fifo_len) {
            return false;       /* the host has to take the last bytes */
        }
        mb89352_finish(s, INTS_COMPLETE);
        return false;
    }
    if (!s->req) {
        return false;
    }
    if (phase != (s->pctl & 7)) {
        mb89352_finish(s, INTS_SERVICE);
        return false;
    }
    if (!s->tc && !term) {
        /* a Transfer of no bytes: it only looks at the phase */
        mb89352_finish(s, INTS_COMPLETE);
        return false;
    }

    if (in) {
        if (s->tc && s->fifo_len == MB89352_FIFO) {
            return false;
        }
        b = tgt_get(s);
        if (s->tc) {
            s->fifo[s->fifo_len++] = b;
            s->tc--;
        }
        if (phase == PH_MSG_IN) {
            if (s->tc) {
                tgt_ack_dropped(s);
            } else {
                /* ACK stays, for the host to accept the message */
                s->ack = true;
                s->ack_phase = phase;
            }
        }
        return true;
    }

    if (s->tc) {
        if (!s->fifo_len) {
            return false;
        }
        b = mb89352_fifo_pop(s);
        s->tc--;
    } else {
        b = s->temp;
    }
    if (phase == PH_MSG_OUT && !s->tc) {
        s->atn = false;         /* dropped with the last byte */
    }
    tgt_put(s, b);
    return true;
}

static void mb89352_run(MB89352State *s)
{
    bool was_connected = s->connected;

    /* the target can answer at once, from inside of a step */
    if (s->running) {
        return;
    }
    s->running = true;
    while (s->xfer && mb89352_xfer_step(s)) {
        /* go on */
    }
    s->running = false;
    if (was_connected && !s->connected) {
        mb89352_raise(s, INTS_DISCONNECTED);
    }
    mb89352_update(s);
}

/* What happens a moment after the host's access */
static void mb89352_bh(void *opaque)
{
    MB89352State *s = opaque;

    if (s->bh_ints) {
        mb89352_raise(s, s->bh_ints);
        s->bh_ints = 0;
    }
    if (s->selecting) {
        if (tgt_select(s)) {
            s->selecting = false;
            mb89352_raise(s, INTS_COMPLETE);
        } else {
            timer_mod(s->timeout, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                  SPC_TIMEOUT_NS);
        }
    }
    mb89352_run(s);
}

static void mb89352_timeout(void *opaque)
{
    MB89352State *s = opaque;

    if (s->selecting) {
        s->tc = 0;
        mb89352_raise(s, INTS_TIMEOUT);
        mb89352_update(s);
    }
}

/* Later, and outside of the access that caused it */
static void mb89352_disconnected(MB89352State *s)
{
    s->bh_ints |= INTS_DISCONNECTED;
    qemu_bh_schedule(s->bh);
}

static void mb89352_abort(MB89352State *s)
{
    timer_del(s->timeout);
    qemu_bh_cancel(s->bh);
    s->bh_ints = 0;
    s->selecting = s->xfer = s->xfer_seen = false;
    s->fifo_len = 0;
    tgt_bus_free(s);
}

static void mb89352_command(MB89352State *s, uint8_t val)
{
    trace_mb89352_command(val);
    s->scmd = val;
    if (val & SCMD_RST_OUT) {
        mb89352_abort(s);
        bus_cold_reset(BUS(&s->bus));
        return;
    }

    switch (SCMD_COMMAND(val)) {
    case CMD_BUS_RELEASE:
        if (s->selecting) {
            timer_del(s->timeout);
            s->selecting = false;
        }
        if (!s->connected) {
            s->atn = false;
        }
        break;
    case CMD_SELECT:
        if (!s->connected) {
            s->selecting = true;
            qemu_bh_schedule(s->bh);
        }
        break;
    case CMD_RESET_ATN:
        s->atn = false;
        break;
    case CMD_SET_ATN:
        s->atn = true;
        break;
    case CMD_TRANSFER:
        if (!s->connected) {
            break;
        }
        s->xfer = s->xfer_seen = true;
        s->xfer_dma = !(val & SCMD_PROGRAM);
        s->xfer_empty = !s->tc;
        s->fifo_len = 0;
        qemu_bh_schedule(s->bh);
        break;
    case CMD_PAUSE:
        break;
    case CMD_RESET_ACK:
        if (s->ack) {
            s->ack = false;
            tgt_ack_dropped(s);
            if (!s->connected) {
                mb89352_disconnected(s);
            }
        }
        break;
    case CMD_SET_ACK:
        if (s->connected && s->req && !s->ack) {
            s->ack = true;
            s->ack_phase = s->phase;
            if (phase_is_in(s->phase)) {
                s->temp = tgt_get(s);
            } else {
                tgt_put(s, s->temp);
                if (!s->connected) {
                    mb89352_disconnected(s);
                }
            }
        }
        break;
    }
}

/* -------- DMA -------- */

uint32_t mb89352_dma_read(MB89352State *s, uint8_t *buf, uint32_t len)
{
    uint32_t done = 0;

    while (done < len && s->fifo_len) {
        buf[done++] = mb89352_fifo_pop(s);
    }
    /* and on, past the FIFO, as far as the target has data */
    if (s->xfer && s->req && s->phase == PH_DATA_IN &&
        (s->pctl & 7) == PH_DATA_IN) {
        uint32_t n = MIN(MIN(len - done, s->tc), s->buf_len - s->buf_pos);

        if (n) {
            memcpy(buf + done, s->buf + s->buf_pos, n);
            done += n;
            s->tc -= n;
            s->buf_pos += n - 1;
            tgt_get(s);
        }
    }
    mb89352_run(s);
    return done;
}

uint32_t mb89352_dma_write(MB89352State *s, const uint8_t *buf, uint32_t len)
{
    uint32_t done = 0;

    if (s->xfer && s->req && s->phase == PH_DATA_OUT &&
        (s->pctl & 7) == PH_DATA_OUT && !s->fifo_len) {
        uint32_t n = MIN(MIN(len, s->tc), s->buf_len - s->buf_pos);

        if (n) {
            memcpy(s->buf + s->buf_pos, buf, n);
            done = n;
            s->tc -= n;
            s->buf_pos += n - 1;
            tgt_put(s, buf[n - 1]);
        }
    }
    while (done < len && s->fifo_len < MB89352_FIFO && s->tc > s->fifo_len) {
        s->fifo[s->fifo_len++] = buf[done++];
    }
    mb89352_run(s);
    return done;
}

/* -------- the registers -------- */

static uint8_t mb89352_psns(MB89352State *s)
{
    uint8_t val = 0;

    if (s->sctl & SCTL_DIAG) {
        return s->sdgc & ~(SDGC_XFER_ENABLE | PSNS_SEL);
    }
    if (s->connected || s->ack) {
        val = PSNS_BSY | (s->ack ? s->ack_phase : s->phase);
        if (s->ack) {
            val |= PSNS_ACK;
        } else if (s->req) {
            val |= PSNS_REQ;
        }
    } else if (s->selecting) {
        val = PSNS_SEL;
    }
    return val | (s->atn ? PSNS_ATN : 0);
}

static uint8_t mb89352_ssts(MB89352State *s)
{
    uint8_t val = 0;

    if (s->connected) {
        val |= SSTS_INITIATOR;
    }
    if (s->selecting || s->xfer) {
        val |= SSTS_BUSY;
    }
    if (s->xfer_seen) {
        val |= SSTS_XFER;
    }
    if (!s->tc) {
        val |= SSTS_TC_ZERO;
    }
    if (!s->fifo_len) {
        val |= SSTS_EMPTY;
    } else if (s->fifo_len == MB89352_FIFO) {
        val |= SSTS_FULL;
    }
    return val;
}

static uint64_t mb89352_read(void *opaque, hwaddr addr, unsigned size)
{
    MB89352State *s = opaque;
    int reg = addr >> s->reg_shift;
    uint8_t val = 0;

    switch (reg) {
    case R_BDID:
        val = 1 << s->bdid;
        break;
    case R_SCTL:
        val = s->sctl;
        break;
    case R_SCMD:
        val = s->scmd;
        break;
    case R_INTS:
        val = s->ints;
        break;
    case R_PSNS_SDGC:
        val = mb89352_psns(s);
        break;
    case R_SSTS:
        val = mb89352_ssts(s);
        break;
    case R_SERR:
        val = mb89352_xfer_out(s) ? SERR_XFER_OUT : 0;
        break;
    case R_PCTL:
        val = s->pctl;
        break;
    case R_DREG:
        if (s->fifo_len) {
            s->dreg = mb89352_fifo_pop(s);
            mb89352_run(s);
        }
        val = s->dreg;
        break;
    case R_TEMP:
        /* the lines themselves, while the target holds the status there */
        if (s->connected && s->req && !s->ack && s->phase == PH_STATUS &&
            (s->pctl & 7) == PH_STATUS && !s->xfer) {
            s->temp = tgt_peek(s);
        }
        val = s->temp;
        break;
    case R_TCH:
        val = s->tc >> 16;
        break;
    case R_TCM:
        val = s->tc >> 8;
        break;
    case R_TCL:
        val = s->tc;
        break;
    default:
        break;
    }
    trace_mb89352_read(reg, val);
    return val;
}

static void mb89352_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    MB89352State *s = opaque;
    int reg = addr >> s->reg_shift;

    trace_mb89352_write(reg, val);
    switch (reg) {
    case R_BDID:
        s->bdid = val & 7;
        break;
    case R_SCTL:
        s->sctl = val;
        if (val & (SCTL_DISABLE | SCTL_CTRL_RESET)) {
            mb89352_abort(s);
            s->ints = 0;
        }
        break;
    case R_SCMD:
        mb89352_command(s, val);
        break;
    case R_INTS:
        if (s->selecting && (s->ints & val & INTS_TIMEOUT)) {
            /* with a new count it goes on, without one it gives up */
            s->selecting = s->tc;
            if (s->selecting) {
                qemu_bh_schedule(s->bh);
            }
        }
        s->ints &= ~val;
        break;
    case R_PSNS_SDGC:
        s->sdgc = val;
        break;
    case R_PCTL:
        s->pctl = val;
        if ((val & PCTL_BUS_FREE_IE) && !s->connected && !s->selecting &&
            !(s->sctl & (SCTL_DISABLE | SCTL_CTRL_RESET))) {
            mb89352_disconnected(s);
        }
        break;
    case R_DREG:
        s->dreg = val;
        if (s->fifo_len < MB89352_FIFO) {
            s->fifo[s->fifo_len++] = val;
        }
        mb89352_run(s);
        break;
    case R_TEMP:
        s->temp = val;
        break;
    case R_TCH:
        s->tc = deposit32(s->tc, 16, 8, val);
        break;
    case R_TCM:
        s->tc = deposit32(s->tc, 8, 8, val);
        break;
    case R_TCL:
        s->tc = deposit32(s->tc, 0, 8, val);
        break;
    default:
        break;
    }
    mb89352_update(s);
}

static const MemoryRegionOps mb89352_ops = {
    .read = mb89352_read,
    .write = mb89352_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the device -------- */

static void mb89352_reset_hold(Object *obj, ResetType type)
{
    MB89352State *s = MB89352(obj);

    mb89352_abort(s);
    s->bdid = s->scmd = s->ints = s->sdgc = s->pctl = 0;
    s->temp = s->dreg = 0;
    s->sctl = SCTL_DISABLE;
    s->tc = 0;
    mb89352_update(s);
}

static void mb89352_realize(DeviceState *dev, Error **errp)
{
    MB89352State *s = MB89352(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &mb89352_ops, s,
                          TYPE_MB89352, 16 << s->reg_shift);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    s->timeout = timer_new_ns(QEMU_CLOCK_VIRTUAL, mb89352_timeout, s);
    s->bh = qemu_bh_new_guarded(mb89352_bh, s, &dev->mem_reentrancy_guard);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &mb89352_scsi_info);
    s->phase = -1;
}

static void mb89352_init(Object *obj)
{
    MB89352State *s = MB89352(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out(DEVICE(obj), &s->dreq, 1);
}

/* A saved state is the guest's to shape: keep its indices in range */
static int mb89352_post_load(void *opaque, int version_id)
{
    MB89352State *s = opaque;

    if (s->fifo_len > MB89352_FIFO || s->bdid > 7) {
        return -EINVAL;
    }
    /*
     * The command on the bus is not saved.  The host sees that the target
     * left the bus too early, and does the command again.
     */
    if (s->connected) {
        s->connected = false;
        s->xfer = s->xfer_seen = false;
        mb89352_disconnected(s);
    }
    return 0;
}

static const VMStateDescription vmstate_mb89352 = {
    .name = TYPE_MB89352,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mb89352_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(bdid, MB89352State),
        VMSTATE_UINT8(sctl, MB89352State),
        VMSTATE_UINT8(scmd, MB89352State),
        VMSTATE_UINT8(ints, MB89352State),
        VMSTATE_UINT8(sdgc, MB89352State),
        VMSTATE_UINT8(pctl, MB89352State),
        VMSTATE_UINT8(temp, MB89352State),
        VMSTATE_UINT8(dreg, MB89352State),
        VMSTATE_UINT32(tc, MB89352State),
        VMSTATE_UINT8_ARRAY(fifo, MB89352State, MB89352_FIFO),
        VMSTATE_UINT8(fifo_len, MB89352State),
        VMSTATE_BOOL(selecting, MB89352State),
        VMSTATE_BOOL(connected, MB89352State),
        VMSTATE_TIMER_PTR(timeout, MB89352State),
        VMSTATE_END_OF_LIST()
    },
};

static const Property mb89352_properties[] = {
    DEFINE_PROP_UINT8("regshift", MB89352State, reg_shift, 0),
};

static void mb89352_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = mb89352_realize;
    dc->vmsd = &vmstate_mb89352;
    dc->desc = "Fujitsu MB89352 SCSI protocol controller";
    dc->user_creatable = false;
    device_class_set_props(dc, mb89352_properties);
    rc->phases.hold = mb89352_reset_hold;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo mb89352_types[] = {
    {
        .name = TYPE_MB89352,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MB89352State),
        .instance_init = mb89352_init,
        .class_init = mb89352_class_init,
    },
};

DEFINE_TYPES(mb89352_types)
