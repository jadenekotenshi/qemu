/*
 * Sony CXD1185 SCSI protocol controller, as initiator
 *
 * Sixteen byte registers:
 *
 *   0 r status    w command          8 rw count, middle
 *   1 rw data (a FIFO of 16 bytes)   9 rw count, high
 *   2 r interrupts 1 (clears them)   a rw interrupt enable 1
 *   3 r interrupts 2   w environment b rw interrupt enable 2
 *   4 r bus lines      w timer       c rw mode
 *   5 r FIFO status                  d rw synchronous transfers
 *   6 rw target and own ID           e rw SCSI control
 *   7 rw count, low                  f rw port pins
 *
 * The chip is modelled a phase at a time over QEMU's SCSI layer: the
 * selected target is a small state machine (message out, command, data,
 * status, message in) driven by the SCSIRequest of its command. A change
 * of phase sets PHC, the end of a command FNC, bus free DCNT.
 *
 * Not modelled: target mode, reselection (QEMU's targets never
 * disconnect), synchronous timing.
 *
 * Written from MAME's cxd1185.cpp, which is Copyright (c) Patrick
 * Mackinlay, BSD-3-Clause, and the driver in 4.4BSD
 * (sys/news3400/hbdev/scsi_1185.c). The target side follows wd33c93.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/scsi/cxd1185.h"
#include "migration/vmstate.h"
#include "trace.h"

/* status */
#define ST_CIP      0x01    /* command in progress */
#define ST_MIRQ     0x02    /* an interrupt is pending */
#define ST_TRBZ     0x04    /* the count is zero */
#define ST_TARG     0x08
#define ST_INIT     0x10

/* command */
#define CMD_CODE    0x0f
#define CMD_TRBE    0x10    /* use the count */
#define CMD_DMA     0x20
#define CMD_CAT     0xc0

/* interrupts 1 */
#define I1_ARBF     0x01
#define I1_STO      0x10    /* selection timeout */

/* interrupts 2 */
#define I2_RMSG     0x01    /* REQ in a message phase */
#define I2_PHC      0x10    /* phase change */
#define I2_SRST     0x20    /* bus reset */
#define I2_DCNT     0x40    /* disconnected */
#define I2_FNC      0x80    /* function complete */

#define FIFO_FULL   0x10
#define FIFO_EMPTY  0x80

#define ENV_SIRM    0x10    /* the interrupt line is active low */

/* bus lines, in register 4 */
#define MON_ATN     0x01
#define MON_ACK     0x02
#define MON_REQ     0x04
#define MON_IO      0x08
#define MON_CD      0x10
#define MON_MSG     0x20
#define MON_BSY     0x80

#define MODE_SPHI   0x08    /* no PHC interrupt until the FIFO is empty */
#define MODE_TMSL   0x10

/* bus phases (MSG, C/D, I/O) */
#define PH_DATA_OUT     0
#define PH_DATA_IN      1
#define PH_COMMAND      2
#define PH_STATUS       3
#define PH_MSG_OUT      6
#define PH_MSG_IN       7

#define SEL_TIMEOUT_NS  250000

static bool phase_is_in(int phase)
{
    return phase & 1;
}

static void cxd_update_irq(CXD1185State *s)
{
    uint8_t req2 = s->int_req[1];
    bool on = false;

    if ((s->mode & MODE_SPHI) && s->fifo_len && s->dma_in) {
        req2 &= ~I2_PHC;
    }
    if (s->int_req[0] || req2) {
        s->status |= ST_MIRQ;
        on = (s->int_req[0] & s->int_auth[0]) || (req2 & s->int_auth[1]);
    } else {
        s->status &= ~ST_MIRQ;
    }
    trace_cxd1185_irq(s->int_req[0], req2, on);
    qemu_set_irq(s->irq, on != !!(s->environ_reg & ENV_SIRM));
}

/* ---- the target, a phase at a time ------------------------------------- */

static void tgt_clear(CXD1185State *s)
{
    s->msgout_len = 0;
    s->cdb_len = s->cdb_need = 0;
    s->after_msgin = -1;
    s->buf = NULL;
    s->buf_len = s->buf_pos = 0;
    s->ack = false;
}

static void tgt_drop(CXD1185State *s)
{
    if (s->sreq) {
        scsi_req_cancel(s->sreq);
    }
    s->connected = false;
    s->req = false;
    s->atn = false;
    s->phase = -1;
    s->status &= ~ST_INIT;
    tgt_clear(s);
}

static void tgt_disconnect(CXD1185State *s)
{
    tgt_drop(s);
    s->int_req[1] |= I2_DCNT;
}

static void tgt_enter(CXD1185State *s, int phase)
{
    if (phase != s->phase) {
        trace_cxd1185_phase(s->target, phase);
        s->phase = phase;
        s->int_req[1] |= I2_PHC;
        if (phase >= PH_MSG_OUT) {
            s->int_req[1] |= I2_RMSG;
        }
    }
    s->req = true;
}

static void tgt_msgin(CXD1185State *s, uint8_t msg, int after)
{
    s->msgin = msg;
    s->after_msgin = after;
    tgt_enter(s, PH_MSG_IN);
}

static bool tgt_select(CXD1185State *s, int id, bool atn)
{
    SCSIDevice *dev;

    if (id == (s->idr & 7)) {
        return false;
    }
    dev = scsi_device_find(&s->bus, 0, id, 0);
    if (!dev || dev->id != id) {
        return false;
    }
    tgt_clear(s);
    s->connected = true;
    s->target = id;
    s->lun = 0;
    s->dev = dev;
    s->atn = atn;
    s->phase = -1;
    s->status |= ST_INIT;
    tgt_enter(s, atn ? PH_MSG_OUT : PH_COMMAND);
    return true;
}

static void tgt_start_command(CXD1185State *s)
{
    SCSIDevice *dev = scsi_device_find(&s->bus, 0, s->target, s->lun);
    int32_t len;

    trace_cxd1185_cdb(s->target, s->lun, s->cdb[0], s->cdb[1], s->cdb[2],
                      s->cdb[3], s->cdb[4], s->cdb[5]);
    s->req = false;
    s->sreq = scsi_req_new(dev ?: s->dev, s->tag++, s->lun, s->cdb,
                           s->cdb_len, s);
    len = scsi_req_enqueue(s->sreq);
    if (len != 0 && s->sreq) {
        scsi_req_continue(s->sreq);
    }
}

static void tgt_msgout_done(CXD1185State *s)
{
    int next = s->cdb_len ? s->after_msgin : PH_COMMAND;
    bool reject = false;
    uint32_t i = 0;

    while (i < s->msgout_len) {
        uint8_t m = s->msgout[i];

        trace_cxd1185_msgout(m);
        if (m & 0x80) {
            s->lun = m & 7;             /* IDENTIFY */
            i++;
        } else if (m == 0x01) {         /* extended: no SDTR, no WDTR */
            reject = true;
            i += 2 + (i + 1 < s->msgout_len ? s->msgout[i + 1] : 0);
        } else if (m == 0x06 || m == 0x0c) {
            /* ABORT, BUS DEVICE RESET: the target goes bus free */
            tgt_disconnect(s);
            return;
        } else if (m >= 0x20 && m <= 0x2f) {
            i += 2;
            reject = true;
        } else {
            if (m != 0x07 && m != 0x08) {   /* MESSAGE REJECT, NOP */
                reject = true;
            }
            i++;
        }
    }
    s->msgout_len = 0;
    if (next < 0) {
        next = PH_COMMAND;
    }
    if (reject) {
        tgt_msgin(s, 0x07, next);
    } else {
        tgt_enter(s, next);
    }
}

/* The initiator sends a byte in MESSAGE OUT, COMMAND or DATA OUT */
static void tgt_put(CXD1185State *s, uint8_t b)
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
        if (s->cdb_len == 0) {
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

/* The initiator takes a byte in DATA IN, STATUS or MESSAGE IN */
static uint8_t tgt_get(CXD1185State *s)
{
    uint8_t b = 0;

    switch (s->phase) {
    case PH_DATA_IN:
        b = s->buf[s->buf_pos++];
        if (s->buf_pos >= s->buf_len) {
            s->req = false;
            scsi_req_continue(s->sreq);
        }
        break;
    case PH_STATUS:
        b = s->status_byte;
        tgt_msgin(s, 0x00, -1);     /* COMMAND COMPLETE, then bus free */
        break;
    case PH_MSG_IN:
        b = s->msgin;
        s->req = false;             /* until the initiator drops ACK */
        s->ack = true;
        break;
    }
    return b;
}

static void tgt_ack_release(CXD1185State *s)
{
    if (!s->connected || !s->ack) {
        return;
    }
    s->ack = false;
    if (s->after_msgin < 0 && s->cdb_len) {
        tgt_disconnect(s);
    } else if (s->atn) {
        tgt_enter(s, PH_MSG_OUT);
    } else {
        tgt_enter(s, s->after_msgin < 0 ? PH_COMMAND : s->after_msgin);
    }
}

/* ---- SCSI layer -------------------------------------------------------- */

static void cxd_run(CXD1185State *s);

/*
 * The target has a new phase.  A transfer that was waiting for it goes on, or
 * ends, before the CPU can look: a driver that saw the phase change without
 * the end of the transfer would give its next command too early and lose it.
 */
static void cxd_target_ready(CXD1185State *s)
{
    if (!s->running) {          /* else cxd_run() is the caller and goes on */
        cxd_run(s);
    }
}

static void cxd_transfer_data(SCSIRequest *req, uint32_t len)
{
    CXD1185State *s = req->hba_private;

    if (req != s->sreq) {
        return;
    }
    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    tgt_enter(s, req->cmd.mode == SCSI_XFER_TO_DEV ? PH_DATA_OUT
                                                   : PH_DATA_IN);
    cxd_target_ready(s);
}

static void cxd_command_complete(SCSIRequest *req, size_t resid)
{
    CXD1185State *s = req->hba_private;

    if (req != s->sreq) {
        return;
    }
    trace_cxd1185_complete(req->status);
    s->status_byte = req->status;
    s->sreq = NULL;
    s->buf = NULL;
    scsi_req_unref(req);
    tgt_enter(s, PH_STATUS);
    cxd_target_ready(s);
}

static void cxd_request_cancelled(SCSIRequest *req)
{
    CXD1185State *s = req->hba_private;

    if (req == s->sreq) {
        s->sreq = NULL;
        s->buf = NULL;
        scsi_req_unref(req);
    }
}

static const struct SCSIBusInfo cxd1185_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = cxd_transfer_data,
    .complete = cxd_command_complete,
    .cancel = cxd_request_cancelled,
};

/* ---- the chip's commands ----------------------------------------------- */

static void fifo_push(CXD1185State *s, uint8_t b)
{
    if (s->fifo_len < CXD1185_FIFO) {
        s->fifo[s->fifo_len++] = b;
    }
}

static uint8_t fifo_pop(CXD1185State *s)
{
    uint8_t b;

    if (!s->fifo_len) {
        return 0;
    }
    b = s->fifo[0];
    memmove(s->fifo, s->fifo + 1, --s->fifo_len);
    return b;
}

static void cxd_finish(CXD1185State *s)
{
    s->status &= ~ST_CIP;
    s->cmd = 0;
    s->int_req[1] |= I2_FNC;
}

static uint32_t cxd_left(CXD1185State *s)
{
    return s->cmd & CMD_TRBE ? s->count : 1;
}

/* n bytes have gone over the bus; true when these were the last ones */
static bool cxd_moved(CXD1185State *s, uint32_t n)
{
    if (!(s->cmd & CMD_TRBE)) {
        return true;
    }
    s->count -= n;
    if (!s->count) {
        s->status |= ST_TRBZ;
        return true;
    }
    return false;
}

/* The FIFO's bytes go to memory, as far as the DMA takes them */
static void cxd_drain_fifo(CXD1185State *s)
{
    int n;

    if (!s->dma_in || !s->fifo_len || !s->dma) {
        return;
    }
    n = s->dma(s->dma_opaque, s->fifo, s->fifo_len, true);
    if (n > 0) {
        s->fifo_len -= n;
        memmove(s->fifo, s->fifo + n, s->fifo_len);
    }
}

/* A data phase and DMA: whole blocks at once. False: wait for the DMA */
static bool cxd_dma_step(CXD1185State *s, bool in, bool *last)
{
    uint32_t n = MIN(cxd_left(s), s->buf_len - s->buf_pos);
    int moved = 0;

    if (in) {
        cxd_drain_fifo(s);
    }
    if (!in || !s->fifo_len) {
        moved = s->dma ? s->dma(s->dma_opaque, s->buf + s->buf_pos, n, in)
                       : 0;
    }
    if (moved <= 0) {
        /* the FIFO takes what it can until the channel is on */
        if (in && s->fifo_len < CXD1185_FIFO) {
            fifo_push(s, tgt_get(s));
            *last = cxd_moved(s, 1);
            return true;
        }
        return false;
    }
    s->buf_pos += moved;
    *last = cxd_moved(s, moved);
    if (s->buf_pos >= s->buf_len) {
        s->req = false;
        scsi_req_continue(s->sreq);
    }
    return true;
}

/* One step of Transfer Information or Transfer Pad; false: it waits */
static bool cxd_xfer_step(CXD1185State *s)
{
    bool pad = (s->cmd & CMD_CODE) == 1;
    bool in, last = false;

    if (!s->connected) {
        cxd_finish(s);
        return false;
    }
    if (!s->req) {
        return false;
    }
    if (s->xfer_phase < 0) {
        s->xfer_phase = s->phase;
        s->dma_in = (s->cmd & CMD_DMA) && phase_is_in(s->phase);
    } else if (s->phase != s->xfer_phase) {
        cxd_finish(s);
        return false;
    }
    in = phase_is_in(s->phase);
    if ((s->cmd & CMD_TRBE) && !s->count) {
        s->status |= ST_TRBZ;
        cxd_finish(s);
        return false;
    }

    if (pad) {
        if (in) {
            tgt_get(s);
        } else {
            tgt_put(s, 0);
        }
        last = cxd_moved(s, 1);
    } else if ((s->cmd & CMD_DMA) && s->phase <= PH_DATA_IN) {
        if (!cxd_dma_step(s, in, &last)) {
            return false;
        }
    } else if (in) {
        if (s->fifo_len == CXD1185_FIFO) {
            return false;
        }
        fifo_push(s, tgt_get(s));
        last = cxd_moved(s, 1);
        if (s->cmd & CMD_DMA) {
            cxd_drain_fifo(s);
        }
    } else {
        uint8_t b;

        if (s->fifo_len) {
            b = fifo_pop(s);
        } else if (!(s->cmd & CMD_DMA) || !s->dma ||
                   s->dma(s->dma_opaque, &b, 1, false) != 1) {
            return false;
        }
        tgt_put(s, b);
        last = cxd_moved(s, 1);
    }

    /* ACK stays up after a single byte of MESSAGE IN, and only then */
    if (s->ack && (s->cmd & CMD_TRBE)) {
        tgt_ack_release(s);
    }
    if (last) {
        cxd_finish(s);
        return false;
    }
    return true;
}

static void cxd_run(CXD1185State *s)
{
    s->running = true;
    cxd_drain_fifo(s);
    if ((s->status & ST_CIP) && (s->cmd & CMD_CAT) == CMD_CAT) {
        while (cxd_xfer_step(s)) {
            /* the next step */
        }
    } else if ((s->status & ST_CIP) && (s->cmd & CMD_CAT) == 0x40) {
        if (tgt_select(s, s->idr >> 5, (s->cmd & CMD_CODE) == 2)) {
            cxd_finish(s);
        } else if (!timer_pending(s->sel_timer)) {
            timer_mod(s->sel_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    SEL_TIMEOUT_NS);
        }
    }
    s->running = false;
    cxd_update_irq(s);
}

static void cxd_bh(void *opaque)
{
    cxd_run(opaque);
}

static void cxd_sel_timeout(void *opaque)
{
    CXD1185State *s = opaque;

    if ((s->status & ST_CIP) && (s->cmd & CMD_CAT) == 0x40) {
        s->int_req[0] |= I1_STO;
        cxd_finish(s);
        cxd_update_irq(s);
    }
}

/* everything but the environment register */
static void cxd_chip_reset(CXD1185State *s)
{
    timer_del(s->sel_timer);
    tgt_drop(s);
    s->status = 0;
    s->cmd = 0;
    s->int_req[0] = s->int_req[1] = 0;
    s->int_auth[0] = s->int_auth[1] = 0;
    s->timer = 0;
    s->idr = 0;
    s->mode = 0;
    s->sync_ctrl = 0;
    s->scsi_ctrl = 0;
    s->ioport = 0;
    s->count = 0;
    s->fifo_len = 0;
    s->pio_data = s->pio_ctrl = false;
    s->dma_in = false;
    s->xfer_phase = -1;
}

static void cxd_command(CXD1185State *s, uint8_t val)
{
    uint8_t cat = val & CMD_CAT;
    uint8_t op = val & (CMD_CAT | CMD_CODE);

    trace_cxd1185_command(val, s->count);
    if ((s->status & ST_CIP) && val != 0x01) {
        return;
    }
    if ((cat == 0x40 && (s->status & (ST_INIT | ST_TARG))) ||
        (cat == 0x80) ||
        (cat == 0xc0 && !(s->status & ST_INIT))) {
        return;                 /* not in this state of the bus */
    }

    switch (op) {
    case 0x00:                  /* no operation */
        break;
    case 0x01:                  /* reset the chip */
        cxd_chip_reset(s);
        cxd_update_irq(s);
        return;
    case 0x02:                  /* reset the bus */
        tgt_drop(s);
        bus_cold_reset(BUS(&s->bus));
        s->int_req[1] |= I2_SRST;
        if (s->mode & MODE_TMSL) {
            s->int_req[0] |= I1_STO;
        }
        break;
    case 0x03:                  /* flush the FIFO */
        s->fifo_len = 0;
        break;
    case 0x04:
    case 0x05:
        s->pio_ctrl = op == 0x04;
        break;
    case 0x06:
    case 0x07:
        s->pio_data = op == 0x06;
        break;
    case 0x41:                  /* select, without and with ATN */
    case 0x42:
    case 0xc0:                  /* transfer information, pad */
    case 0xc1:
        s->status |= ST_CIP;
        s->status &= ~ST_TRBZ;
        s->cmd = val;
        s->dma_in = false;
        s->xfer_phase = -1;
        qemu_bh_schedule(s->bh);
        return;
    case 0x43:                  /* reselection on, off */
    case 0x44:
        break;
    case 0xc2:                  /* release ACK */
        tgt_ack_release(s);
        break;
    case 0xc3:
        s->atn = true;
        break;
    case 0xc4:
        s->atn = false;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd1185: command 0x%02x\n", val);
        break;
    }
    s->int_req[1] |= I2_FNC;
    cxd_update_irq(s);
}

/* ---- registers --------------------------------------------------------- */

static uint8_t cxd_bus_lines(CXD1185State *s)
{
    uint8_t val = 0;

    if (s->connected) {
        val |= MON_BSY;
        if (s->phase >= 0) {
            val |= (s->phase & 4 ? MON_MSG : 0) | (s->phase & 2 ? MON_CD : 0) |
                   (s->phase & 1 ? MON_IO : 0);
        }
        val |= (s->req ? MON_REQ : 0) | (s->ack ? MON_ACK : 0) |
               (s->atn ? MON_ATN : 0);
    }
    return val;
}

static uint64_t cxd_read(void *opaque, hwaddr addr, unsigned size)
{
    CXD1185State *s = opaque;
    uint8_t val = 0;

    switch (addr) {
    case 0x0:
        if ((s->status & ST_CIP) && !s->running) {
            /*
             * The driver polls for the end of its command.  NetBSD's gives
             * up after some reads, and takes a status byte that did not come
             * yet as GOOD: do not let it wait for the main loop.
             */
            cxd_run(s);
        }
        val = s->status;
        break;
    case 0x1:
        val = fifo_pop(s);
        if (s->status & ST_CIP) {
            cxd_run(s);
        } else {
            cxd_update_irq(s);
        }
        break;
    case 0x2:
    case 0x3:
        val = s->int_req[addr - 2];
        s->int_req[addr - 2] = 0;
        cxd_update_irq(s);
        break;
    case 0x4:
        val = cxd_bus_lines(s);
        break;
    case 0x5:
        val = (s->fifo_len & 0x0f) |
              (s->fifo_len == CXD1185_FIFO ? FIFO_FULL : 0) |
              (!s->fifo_len ? FIFO_EMPTY : 0);
        break;
    case 0x6:
        val = s->idr;
        break;
    case 0x7:
    case 0x8:
    case 0x9:
        val = s->count >> ((addr - 7) * 8);
        break;
    case 0xa:
    case 0xb:
        val = s->int_auth[addr - 0xa];
        break;
    case 0xc:
        val = s->mode;
        break;
    case 0xd:
        val = s->sync_ctrl;
        break;
    case 0xe:
        val = s->scsi_ctrl;
        break;
    case 0xf:
        val = s->ioport;
        break;
    }
    trace_cxd1185_read(addr, val);
    return val;
}

static void cxd_write(void *opaque, hwaddr addr, uint64_t data, unsigned size)
{
    CXD1185State *s = opaque;
    uint8_t val = data;

    trace_cxd1185_write(addr, val);
    switch (addr) {
    case 0x0:
        cxd_command(s, val);
        break;
    case 0x1:
        fifo_push(s, val);
        if (s->status & ST_CIP) {
            cxd_run(s);
        }
        break;
    case 0x3:
        s->environ_reg = val;
        cxd_update_irq(s);
        break;
    case 0x4:
        s->timer = val;
        break;
    case 0x6:
        s->idr = val;
        break;
    case 0x7:
    case 0x8:
    case 0x9:
        s->count = deposit32(s->count, (addr - 7) * 8, 8, val);
        break;
    case 0xa:
    case 0xb:
        s->int_auth[addr - 0xa] = val;
        cxd_update_irq(s);
        break;
    case 0xc:
        s->mode = val;
        cxd_update_irq(s);
        break;
    case 0xd:
        s->sync_ctrl = val;
        break;
    case 0xe:
        s->scsi_ctrl = val;
        break;
    case 0xf: {
        /* bits 7-4 make pins 3-0 outputs */
        uint8_t out = val >> 4;

        s->ioport = (val & 0xf0) | (val & out) | (s->ioport & 0x0f & ~out);
        if (s->port) {
            s->port(s->port_opaque, s->ioport & out);
        }
        break;
    }
    default:
        break;
    }
}

static const MemoryRegionOps cxd_ops = {
    .read = cxd_read,
    .write = cxd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

void cxd1185_set_dma(CXD1185State *s, CXD1185DMAFunc fn, void *opaque)
{
    s->dma = fn;
    s->dma_opaque = opaque;
}

void cxd1185_dma_kick(CXD1185State *s)
{
    qemu_bh_schedule(s->bh);
}

void cxd1185_set_port(CXD1185State *s, CXD1185PortFunc fn, void *opaque)
{
    s->port = fn;
    s->port_opaque = opaque;
}

void cxd1185_port_in(CXD1185State *s, uint8_t val)
{
    uint8_t out = s->ioport >> 4;

    s->ioport = (s->ioport & ~(0x0f & ~out)) | (val & 0x0f & ~out);
}

static void cxd_reset(DeviceState *dev)
{
    CXD1185State *s = CXD1185(dev);

    s->environ_reg = 0;
    cxd_chip_reset(s);
    cxd_update_irq(s);
}

static void cxd_realize(DeviceState *dev, Error **errp)
{
    CXD1185State *s = CXD1185(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->mr, OBJECT(dev), &cxd_ops, s, "cxd1185", 0x10);
    sysbus_init_mmio(sbd, &s->mr);
    sysbus_init_irq(sbd, &s->irq);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &cxd1185_scsi_info);
    s->bh = qemu_bh_new_guarded(cxd_bh, s, &dev->mem_reentrancy_guard);
    s->sel_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cxd_sel_timeout, s);
}

static const VMStateDescription vmstate_cxd1185 = {
    .name = TYPE_CXD1185,
    .unmigratable = 1,
};

static void cxd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = cxd_realize;
    dc->vmsd = &vmstate_cxd1185;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    device_class_set_legacy_reset(dc, cxd_reset);
}

static const TypeInfo cxd_info = {
    .name = TYPE_CXD1185,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CXD1185State),
    .class_init = cxd_class_init,
};

static void cxd_register_types(void)
{
    type_register_static(&cxd_info);
}

type_init(cxd_register_types)
