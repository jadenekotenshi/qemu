/*
 * Western Digital WD33C93A SCSI bus interface controller, as initiator.
 *
 * The host sees two ports: writing port 0 selects a register, reading it
 * gives the auxiliary status; port 1 reads and writes the selected
 * register, and the register number then steps on (but not past the
 * command and data registers).
 *
 * The chip is modelled a phase at a time over QEMU's SCSI layer: the
 * selected target is a small state machine (message out, command, data,
 * status, message in) driven by the SCSIRequest of its command.  Both
 * ways of driving the chip work: the combination command Select and
 * Transfer, which runs a whole command and interrupts once, and the
 * low-level Select, Transfer Info and Negate ACK, which interrupt at
 * each phase with 0x18 | phase or 0x88 | phase.  Data phases go through
 * the data register (polled) or the board's DMA.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the WD33C93A data sheet, MAME (wd33c9x.cpp) and Arculator
 * (podules/aka31).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/scsi/wd33c93.h"
#include "scsi/constants.h"
#include "scsi/utils.h"
#include "qemu/bswap.h"
#include "migration/vmstate.h"
#include "trace.h"

/* registers */
#define R_OWN_ID        0x00
#define R_CONTROL       0x01
#define R_TIMEOUT       0x02
#define R_CDB1          0x03
#define R_TARGET_LUN    0x0f
#define R_CMD_PHASE     0x10
#define R_SYNC          0x11
#define R_TC_MSB        0x12
#define R_TC_MID        0x13
#define R_TC_LSB        0x14
#define R_DEST_ID       0x15
#define R_SOURCE_ID     0x16
#define R_STATUS        0x17
#define R_COMMAND       0x18
#define R_DATA          0x19
#define R_AUX           0x1f

#define OWN_EAF         0x08
#define CONTROL_EDI     0x08
#define CONTROL_DM      0xe0

#define AUX_DBR         0x01
#define AUX_CIP         0x10
#define AUX_BSY         0x20
#define AUX_LCI         0x40
#define AUX_INT         0x80

/* commands */
#define CMD_RESET       0x00
#define CMD_ABORT       0x01
#define CMD_ASSERT_ATN  0x02
#define CMD_NEGATE_ACK  0x03
#define CMD_DISCONNECT  0x04
#define CMD_SEL_ATN     0x06
#define CMD_SEL         0x07
#define CMD_SAT_ATN     0x08
#define CMD_SAT         0x09
#define CMD_SET_IDI     0x0f
#define CMD_TRANSLATE   0x18
#define CMD_XFER_INFO   0x20
#define CMD_SBT         0x80

/* SCSI status register values */
#define ST_RESET            0x00
#define ST_RESET_EAF        0x01
#define ST_SELECT_OK        0x11
#define ST_TRANSLATE_OK     0x15
#define ST_SAT_OK           0x16
#define ST_XFER_OK          0x18    /* | phase */
#define ST_XFER_MSG_IN      0x20    /* paused with ACK asserted */
#define ST_SAVE_PTRS        0x21
#define ST_SEL_ABORTED      0x22
#define ST_INVALID_CMD      0x40
#define ST_UNEXP_DISC       0x41
#define ST_SEL_TIMEOUT      0x42
#define ST_LBA_TOO_LARGE    0x45
#define ST_UNEXP_PHASE      0x48    /* | phase */
#define ST_DISCONNECT       0x85
#define ST_REQ              0x88    /* | phase */

/* bus phases (MSG, C/D, I/O) */
#define PH_DATA_OUT     0
#define PH_DATA_IN      1
#define PH_COMMAND      2
#define PH_STATUS       3
#define PH_MSG_OUT      6
#define PH_MSG_IN       7

#define WD_STEP_NS          4000
#define WD_SEL_TIMEOUT_NS   250000

/*
 * Timing that drivers count on, as in Arculator (whose AKA31 runs
 * RISC iX): DMA runs at a disc's pace, 512 bytes each 100 us, and the
 * disconnection after Select-and-Transfer is reported 2.5 ms after the
 * command completes.  Drivers copy the last command's data out of the
 * card's buffer meanwhile, before they start the next.  These are the
 * defaults of the properties; a board with DMA to main memory needs neither.
 */
#define WD_DMA_BURST        512
#define WD_DMA_BURST_NS     100000
#define WD_DISCONNECT_NS    2500000

static bool phase_is_in(int phase)
{
    return phase & 1;
}

/* ---- interrupts ---- */

static void wd_update_irq(WD33C93State *s)
{
    qemu_set_irq(s->irq, !s->in_reset && (s->aux & AUX_INT));
}

static void wd_push_irq(WD33C93State *s, uint8_t status)
{
    trace_wd33c93_irq(status, s->regs[R_CMD_PHASE]);
    if (!(s->aux & AUX_INT)) {
        s->regs[R_STATUS] = status;
        s->aux |= AUX_INT;
        wd_update_irq(s);
    } else if (s->nirq < ARRAY_SIZE(s->irqq)) {
        s->irqq[s->nirq++] = status;
    }
}

/* The host has read the status: the next interrupt that waits comes up */
static void wd_next_irq(WD33C93State *s)
{
    s->regs[R_STATUS] = s->irqq[0];
    memmove(s->irqq, s->irqq + 1, --s->nirq);
    s->aux |= AUX_INT;
    trace_wd33c93_irq(s->regs[R_STATUS], s->regs[R_CMD_PHASE]);
    wd_update_irq(s);
}

static void wd_kick_after(WD33C93State *s, int64_t ns)
{
    int64_t when = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns;

    if (!timer_pending(s->timer) || timer_expire_time_ns(s->timer) > when) {
        timer_mod(s->timer, when);
    }
}

static void wd_kick(WD33C93State *s)
{
    if (s->dma_burst_ns) {
        wd_kick_after(s, WD_STEP_NS);
    } else {
        /*
         * No bus speed to model: go on at once.  Not with a timer: a host
         * without ppoll() rounds its sleep up to a millisecond.
         */
        qemu_bh_schedule(s->bh);
    }
}

static void wd_finish(WD33C93State *s, uint8_t status)
{
    s->busy = false;
    s->dbr = false;
    s->aux &= ~(AUX_BSY | AUX_CIP);
    wd_push_irq(s, status);
}

static void wd_set_tc(WD33C93State *s, uint32_t tc)
{
    s->tc = tc;
    s->regs[R_TC_MSB] = tc >> 16;
    s->regs[R_TC_MID] = tc >> 8;
    s->regs[R_TC_LSB] = tc;
}

static void wd_load_tc(WD33C93State *s)
{
    if (s->cmd & CMD_SBT) {
        s->tc = 1;
    } else {
        s->tc = (s->regs[R_TC_MSB] << 16) | (s->regs[R_TC_MID] << 8) |
                s->regs[R_TC_LSB];
    }
}

/* ---- the target, a phase at a time ---- */

static void tgt_clear(WD33C93State *s)
{
    s->msgout_len = 0;
    s->cdb_len = s->cdb_need = 0;
    s->msgin_len = s->msgin_pos = 0;
    s->after_msgin = -1;
    s->pending_phase = -1;
    s->buf = NULL;
    s->buf_len = s->buf_pos = 0;
}

static void tgt_disconnect(WD33C93State *s)
{
    if (s->sreq) {
        scsi_req_cancel(s->sreq);
    }
    s->connected = false;
    s->req = false;
    s->atn = false;
    s->phase = -1;
    tgt_clear(s);
}

/* Go to a phase, by way of MESSAGE OUT when the initiator asks for it */
static void tgt_enter(WD33C93State *s, int phase)
{
    if (s->atn && phase != PH_MSG_OUT) {
        s->pending_phase = phase;
        phase = PH_MSG_OUT;
    }
    trace_wd33c93_phase(s->target, phase);
    s->phase = phase;
}

static void tgt_msgin(WD33C93State *s, uint8_t msg, int after)
{
    s->msgin[0] = msg;
    s->msgin_len = 1;
    s->msgin_pos = 0;
    s->after_msgin = after;
    tgt_enter(s, PH_MSG_IN);
    s->req = true;
}

static bool tgt_select(WD33C93State *s, int id, bool atn)
{
    SCSIDevice *dev;

    if (id == (s->regs[R_OWN_ID] & 7)) {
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
    s->req = true;
    tgt_enter(s, atn ? PH_MSG_OUT : PH_COMMAND);
    return true;
}

static void tgt_start_command(WD33C93State *s)
{
    SCSIDevice *dev = scsi_device_find(&s->bus, 0, s->target, s->lun);
    int32_t len;

    trace_wd33c93_cdb(s->target, s->lun, s->cdb[0], s->cdb_len);
    if (s->cdb_len == 10) {
        trace_wd33c93_cdb10(s->cdb[0], ldl_be_p(&s->cdb[2]),
                            lduw_be_p(&s->cdb[7]));
    } else if (s->cdb_len == 6) {
        trace_wd33c93_cdb10(s->cdb[0], ldl_be_p(&s->cdb[0]) & 0x1fffff,
                            s->cdb[4]);
    }
    s->req = false;
    s->sreq = scsi_req_new(dev ?: s->dev, s->tag++, s->lun, s->cdb,
                           s->cdb_len, s);
    len = scsi_req_enqueue(s->sreq);
    if (len != 0 && s->sreq) {
        scsi_req_continue(s->sreq);
    }
}

static void tgt_msgout_done(WD33C93State *s)
{
    bool reject = false;
    const uint8_t *sdtr = NULL;
    int i = 0, next;

    while (i < s->msgout_len) {
        uint8_t m = s->msgout[i];

        trace_wd33c93_msgout(m);
        if (m & 0x80) {
            s->lun = m & 7;         /* IDENTIFY */
            i++;
        } else if (m == 0x01) {     /* extended: SDTR perhaps, no WDTR */
            if (s->sync && i + 4 < s->msgout_len && s->msgout[i + 1] == 3 &&
                s->msgout[i + 2] == 0x01) {
                sdtr = &s->msgout[i];
            } else {
                reject = true;
            }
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

    next = s->pending_phase;
    s->pending_phase = -1;
    if (next < 0) {
        next = PH_COMMAND;
    }
    if (reject) {
        tgt_msgin(s, 0x07, next);
    } else if (sdtr) {
        /* agree to what the initiator asks for */
        tgt_msgin(s, 0x01, next);
        memcpy(s->msgin, sdtr, 5);
        s->msgin_len = 5;
    } else {
        tgt_enter(s, next);
        s->req = true;
    }
}

/* The initiator sends a byte in MESSAGE OUT, COMMAND or DATA OUT */
static void tgt_put(WD33C93State *s, uint8_t b)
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
static uint8_t tgt_get(WD33C93State *s)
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
        b = s->msgin[s->msgin_pos++];
        s->req = false;             /* until the initiator drops ACK */
        break;
    }
    return b;
}

static void tgt_ack_release(WD33C93State *s)
{
    if (!s->connected || s->phase != PH_MSG_IN || s->req) {
        return;
    }
    if (s->msgin_pos < s->msgin_len) {
        s->req = true;
    } else if (s->after_msgin < 0) {
        tgt_disconnect(s);
    } else {
        tgt_enter(s, s->after_msgin);
        s->req = true;
    }
}

/* ---- SCSI layer ---- */

static void wd_transfer_data(SCSIRequest *req, uint32_t len)
{
    WD33C93State *s = req->hba_private;

    if (req != s->sreq) {
        return;
    }
    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    tgt_enter(s, req->cmd.mode == SCSI_XFER_TO_DEV ? PH_DATA_OUT
                                                   : PH_DATA_IN);
    s->req = true;
    wd_kick(s);
}

static void wd_command_complete(SCSIRequest *req, size_t resid)
{
    WD33C93State *s = req->hba_private;

    if (req != s->sreq) {
        return;
    }
    s->status_byte = req->status;
    s->sreq = NULL;
    s->buf = NULL;
    scsi_req_unref(req);
    tgt_enter(s, PH_STATUS);
    s->req = true;
    wd_kick(s);
}

static void wd_request_cancelled(SCSIRequest *req)
{
    WD33C93State *s = req->hba_private;

    if (req == s->sreq) {
        s->sreq = NULL;
        s->buf = NULL;
        scsi_req_unref(req);
    }
}

static const struct SCSIBusInfo wd33c93_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = wd_transfer_data,
    .complete = wd_command_complete,
    .cancel = wd_request_cancelled,
};

/* ---- the chip's commands ---- */

static bool wd_dma_mode(WD33C93State *s)
{
    return (s->regs[R_CONTROL] & CONTROL_DM) != 0;
}

static void wd_sub_tc(WD33C93State *s, uint32_t n)
{
    wd_set_tc(s, s->tc > n ? s->tc - n : 0);
}

static bool wd_is_sat(WD33C93State *s)
{
    uint8_t cc = s->cmd & 0x7f;

    return cc == CMD_SAT || cc == CMD_SAT_ATN;
}

/* One step of a data phase; false while waiting for the host or DMA */
/* The chip takes the next byte from the host out of its FIFO */
static uint8_t wd_fifo_pop(WD33C93State *s)
{
    uint8_t b = s->fifo[0];

    memmove(s->fifo, s->fifo + 1, --s->fifo_len);
    return b;
}

static bool wd_data_step(WD33C93State *s)
{
    bool in = phase_is_in(s->phase);

    if (s->tc == 0) {
        if (s->data_full && in) {
            return false;
        }
        if (wd_is_sat(s)) {
            s->regs[R_CMD_PHASE] = 0x46;
            wd_finish(s, ST_UNEXP_PHASE | s->phase);
        } else {
            wd_finish(s, ST_XFER_OK | s->phase);
        }
        return false;
    }

    if (wd_dma_mode(s)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        uint32_t n = MIN(MIN(s->tc, s->buf_len - s->buf_pos), s->dma_burst);
        int moved;

        if (now < s->dma_next_ns) {
            wd_kick_after(s, s->dma_next_ns - now);
            return false;
        }
        moved = s->dma ? s->dma(s->dma_opaque, s->buf + s->buf_pos, n, in)
                       : 0;
        if (moved <= 0) {
            return false;
        }
        trace_wd33c93_dma(in, moved);
        s->buf_pos += moved;
        wd_sub_tc(s, moved);
        if (s->buf_pos >= s->buf_len) {
            s->req = false;
            scsi_req_continue(s->sreq);
        }
        if (!s->dma_burst_ns) {
            return true;
        }
        /* the next burst comes when the disc would have sent it */
        s->dma_next_ns = now + s->dma_burst_ns * moved / s->dma_burst;
        wd_kick_after(s, s->dma_next_ns - now);
        return false;
    }

    if (in) {
        if (s->data_full) {
            return false;
        }
        s->data = tgt_get(s);
        s->data_full = true;
        s->dbr = true;
    } else {
        if (!s->fifo_len) {
            s->dbr = true;
            return false;
        }
        tgt_put(s, wd_fifo_pop(s));
    }
    wd_sub_tc(s, 1);
    return true;
}

static bool wd_sat_step(WD33C93State *s)
{
    uint8_t cc = s->cmd & 0x7f;

    if (!s->connected) {
        if (s->regs[R_CMD_PHASE] >= 0x10) {
            /* the target went away in the middle */
            wd_finish(s, ST_UNEXP_DISC);
            return false;
        }
        if (!tgt_select(s, s->regs[R_DEST_ID] & 7, cc == CMD_SAT_ATN)) {
            wd_finish(s, ST_SEL_TIMEOUT);
            return false;
        }
        s->regs[R_CMD_PHASE] = 0x10;
        return true;
    }
    if (!s->req) {
        return false;
    }
    if (s->data_full && s->phase != PH_DATA_IN) {
        /* the host has not read the last byte of the data phase yet */
        return false;
    }

    switch (s->phase) {
    case PH_MSG_OUT:
        s->atn = false;
        tgt_put(s, 0x80 | (s->regs[R_TARGET_LUN] & 7));
        s->regs[R_CMD_PHASE] = 0x20;
        return true;
    case PH_COMMAND: {
        uint8_t cp = s->regs[R_CMD_PHASE];
        int i = (cp >= 0x30 && cp <= 0x3c) ? cp - 0x30 : 0;

        tgt_put(s, s->regs[R_CDB1 + MIN(i, 11)]);
        s->regs[R_CMD_PHASE] = 0x30 + MIN(i + 1, 12);
        return true;
    }
    case PH_DATA_IN:
    case PH_DATA_OUT:
        return wd_data_step(s);
    case PH_STATUS:
        s->regs[R_TARGET_LUN] = tgt_get(s);
        s->regs[R_CMD_PHASE] = 0x50;
        return true;
    case PH_MSG_IN: {
        uint8_t m = tgt_get(s);

        if (m == 0x00) {
            /*
             * COMMAND COMPLETE: the target goes bus free.  With EDI the
             * chip interrupts once, when it has; without, it interrupts
             * on the message and again for the disconnection.
             */
            s->regs[R_CMD_PHASE] = 0x60;
            tgt_ack_release(s);
            wd_finish(s, ST_SAT_OK);
            if (!(s->regs[R_CONTROL] & CONTROL_EDI)) {
                timer_mod(s->disc_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                          + s->disconnect_ns);
            }
            return false;
        }
        if (m == 0x02) {
            s->regs[R_CMD_PHASE] = 0x41;
            tgt_ack_release(s);
            wd_finish(s, ST_SAVE_PTRS);
            return false;
        }
        tgt_ack_release(s);
        return true;
    }
    default:
        wd_finish(s, ST_UNEXP_PHASE | (s->phase & 7));
        return false;
    }
}

static bool wd_xfer_info_step(WD33C93State *s)
{
    bool in;

    if (!s->connected) {
        wd_finish(s, ST_DISCONNECT);
        return false;
    }
    if (!s->req) {
        if (s->phase == PH_MSG_IN && s->tc == 0 && !s->data_full) {
            /*
             * The host has the last byte: the chip stops with ACK asserted.
             * Not earlier: drivers take an interrupt with a byte still to
             * read for a transfer that was cut short.
             */
            wd_finish(s, ST_XFER_MSG_IN);
        }
        return false;
    }
    if (s->phase != s->xfer_phase) {
        if (s->data_full && phase_is_in(s->xfer_phase)) {
            return false;
        }
        wd_finish(s, ST_XFER_OK | s->phase);
        return false;
    }
    if (s->phase == PH_DATA_IN || s->phase == PH_DATA_OUT) {
        return wd_data_step(s);
    }

    in = phase_is_in(s->phase);
    if (s->tc == 0) {
        if (s->data_full && in) {
            return false;
        }
        wd_finish(s, ST_XFER_OK | s->phase);
        return false;
    }
    if (in) {
        int phase = s->phase;

        if (s->data_full) {
            return false;
        }
        s->data = tgt_get(s);
        s->data_full = true;
        s->dbr = true;
        wd_sub_tc(s, 1);
        if (phase == PH_MSG_IN) {
            if (s->tc == 0) {
                return false;
            }
            tgt_ack_release(s);
        }
    } else {
        uint8_t b;

        if (!s->fifo_len) {
            s->dbr = true;
            return false;
        }
        b = wd_fifo_pop(s);
        wd_sub_tc(s, 1);
        if (s->phase == PH_MSG_OUT && s->tc == 0) {
            s->atn = false;         /* dropped with the last byte */
        }
        tgt_put(s, b);
    }
    return true;
}

static void wd_translate(WD33C93State *s)
{
    uint32_t secs = s->regs[R_CDB1], heads = s->regs[R_CDB1 + 1];
    uint32_t cyls = (s->regs[R_CDB1 + 2] << 8) | s->regs[R_CDB1 + 3];
    uint32_t lba = ldl_be_p(&s->regs[R_CDB1 + 4]);
    uint32_t per_cyl = secs * heads, cyl, rem;

    if (!per_cyl) {
        wd_finish(s, ST_LBA_TOO_LARGE);
        return;
    }
    cyl = lba / per_cyl;
    rem = lba % per_cyl;
    s->regs[R_CDB1 + 8] = rem % secs;
    s->regs[R_CDB1 + 9] = rem / secs;
    s->regs[R_CDB1 + 10] = cyl >> 8;
    s->regs[R_CDB1 + 11] = cyl;
    wd_finish(s, cyl >= cyls ? ST_LBA_TOO_LARGE : ST_TRANSLATE_OK);
}

static void wd_run(WD33C93State *s)
{
    int guard = 0;

    /* CIP is up only while the chip reads the command, BSY until its end */
    s->aux &= ~AUX_CIP;
    while (s->busy && guard++ < 1000000) {
        bool more;

        switch (s->cmd & 0x7f) {
        case CMD_RESET:
            tgt_disconnect(s);
            wd_finish(s, (s->regs[R_OWN_ID] & OWN_EAF) ? ST_RESET_EAF
                                                       : ST_RESET);
            more = false;
            break;
        case CMD_SEL:
        case CMD_SEL_ATN:
            if (!tgt_select(s, s->regs[R_DEST_ID] & 7,
                            (s->cmd & 0x7f) == CMD_SEL_ATN)) {
                wd_finish(s, ST_SEL_TIMEOUT);
            } else {
                wd_finish(s, ST_SELECT_OK);
                wd_push_irq(s, ST_REQ | s->phase);
            }
            more = false;
            break;
        case CMD_SAT:
        case CMD_SAT_ATN:
            more = wd_sat_step(s);
            break;
        case CMD_XFER_INFO:
            more = wd_xfer_info_step(s);
            break;
        case CMD_TRANSLATE:
            wd_translate(s);
            more = false;
            break;
        default:
            wd_finish(s, ST_INVALID_CMD);
            more = false;
            break;
        }
        if (!more) {
            break;
        }
    }
}

static void wd_timer(void *opaque)
{
    WD33C93State *s = opaque;

    if (s->in_reset) {
        return;
    }
    if (!(s->aux & AUX_INT) && s->nirq) {
        wd_next_irq(s);
    }
    wd_run(s);
    if (!s->busy && s->svc_wanted && !(s->aux & AUX_INT)) {
        if (!s->connected) {
            s->svc_wanted = false;
            wd_push_irq(s, ST_DISCONNECT);
        } else if (s->req) {
            s->svc_wanted = false;
            wd_push_irq(s, ST_REQ | s->phase);
        }
    }
}

/* The disconnection after Select-and-Transfer, reported late */
static void wd_disc_timer(void *opaque)
{
    WD33C93State *s = opaque;

    if (!s->in_reset) {
        wd_push_irq(s, ST_DISCONNECT);
    }
}

/*
 * The data register was read or written.  Go on at once on a board that wants
 * no pace: guests that poll for DBR give up after a count of loops.
 */
static void wd_kick_data(WD33C93State *s)
{
    if (s->dma_burst_ns) {
        wd_kick(s);
    } else {
        wd_run(s);
    }
}

static void wd_command(WD33C93State *s, uint8_t val)
{
    uint8_t cc = val & 0x7f;

    trace_wd33c93_command(val);
    if (cc != CMD_RESET && (s->aux & AUX_INT)) {
        s->aux |= AUX_LCI;
        return;
    }
    if (s->busy && cc != CMD_RESET && cc != CMD_ABORT) {
        s->aux |= AUX_LCI;
        return;
    }
    s->aux &= ~AUX_LCI;
    s->regs[R_COMMAND] = val;

    switch (cc) {
    case CMD_ASSERT_ATN:
        s->atn = true;
        return;
    case CMD_NEGATE_ACK:
        if (s->connected && s->phase == PH_MSG_IN && !s->req) {
            tgt_ack_release(s);
            s->svc_wanted = true;
            if (s->dma_burst_ns) {
                wd_kick(s);
            } else {
                wd_timer(s);
            }
        }
        return;
    case CMD_DISCONNECT:
        s->svc_wanted = false;
        tgt_disconnect(s);
        return;
    case CMD_SET_IDI:
        return;
    case CMD_ABORT:
        s->busy = false;
        s->svc_wanted = false;
        s->aux &= ~(AUX_BSY | AUX_CIP);
        tgt_disconnect(s);
        wd_push_irq(s, ST_SEL_ABORTED);
        return;
    case CMD_RESET:
        tgt_disconnect(s);
        s->nirq = 0;
        s->aux = 0;
        memset(&s->regs[R_CONTROL], 0, R_SOURCE_ID - R_CONTROL);
        s->data_full = false;
        s->fifo_len = 0;
        s->svc_wanted = false;
        wd_update_irq(s);
        break;
    case CMD_SAT:
    case CMD_SAT_ATN:
        if (!s->connected) {
            s->regs[R_CMD_PHASE] = 0;
        }
        wd_load_tc(s);
        s->data_full = false;
        s->fifo_len = 0;
        break;
    case CMD_XFER_INFO:
        wd_load_tc(s);
        s->xfer_phase = s->phase;
        s->data_full = false;
        s->fifo_len = 0;
        break;
    }

    s->cmd = val;
    s->busy = true;
    s->svc_wanted = false;
    s->aux |= AUX_BSY | AUX_CIP;
    if ((cc == CMD_SEL || cc == CMD_SEL_ATN || cc == CMD_SAT ||
         cc == CMD_SAT_ATN) && !s->connected &&
        !scsi_device_find(&s->bus, 0, s->regs[R_DEST_ID] & 7, 0)) {
        wd_kick_after(s, WD_SEL_TIMEOUT_NS);
    } else if (cc == CMD_RESET) {
        wd_kick_data(s);
    } else {
        wd_kick(s);
    }
}

/* ---- host interface ---- */

uint8_t wd33c93_read(WD33C93State *s, int a0)
{
    uint8_t reg, v;

    if (s->in_reset) {
        return 0xff;
    }
    if (!a0) {
        return (s->aux & ~AUX_DBR) | (s->dbr ? AUX_DBR : 0);
    }
    reg = s->addr;
    if (reg < R_COMMAND) {
        s->addr = (reg + 1) & 0x1f;
    }
    switch (reg) {
    case R_STATUS:
        v = s->regs[R_STATUS];
        s->aux &= ~AUX_INT;
        wd_update_irq(s);
        if (s->nirq && !s->dma_burst_ns) {
            wd_next_irq(s);
        } else if (s->nirq || s->svc_wanted) {
            wd_kick(s);
        }
        break;
    case R_DATA:
        v = s->data;
        if (s->data_full) {
            s->data_full = false;
            s->dbr = false;
            if (s->busy) {
                wd_kick_data(s);
            }
        }
        break;
    case R_AUX:
        v = (s->aux & ~AUX_DBR) | (s->dbr ? AUX_DBR : 0);
        break;
    default:
        v = s->regs[reg];
        break;
    }
    trace_wd33c93_read(reg, v);
    return v;
}

void wd33c93_write(WD33C93State *s, int a0, uint8_t val)
{
    uint8_t reg;

    if (s->in_reset) {
        return;
    }
    if (!a0) {
        s->addr = val & 0x1f;
        return;
    }
    reg = s->addr;
    if (reg < R_COMMAND) {
        s->addr = (reg + 1) & 0x1f;
    }
    trace_wd33c93_write(reg, val);
    switch (reg) {
    case R_COMMAND:
        wd_command(s, val);
        break;
    case R_DATA:
        if (s->fifo_len < WD33C93_FIFO) {
            s->fifo[s->fifo_len++] = val;
        }
        /* DBR stays up as long as there is room, and bytes to come */
        if (s->fifo_len == WD33C93_FIFO || s->fifo_len >= s->tc) {
            s->dbr = false;
        }
        wd_kick_data(s);
        break;
    case R_STATUS:
    case R_AUX:
        break;
    default:
        s->regs[reg] = val;
        break;
    }
}

void wd33c93_set_dma(WD33C93State *s, WD33C93DMAFunc fn, void *opaque)
{
    s->dma = fn;
    s->dma_opaque = opaque;
}

void wd33c93_dma_kick(WD33C93State *s)
{
    if (s->busy) {
        wd_kick(s);
    }
}

static void wd_hard_reset(WD33C93State *s)
{
    timer_del(s->timer);
    timer_del(s->disc_timer);
    qemu_bh_cancel(s->bh);
    tgt_disconnect(s);
    memset(s->regs, 0, sizeof(s->regs));
    s->addr = 0;
    s->aux = 0;
    s->nirq = 0;
    s->busy = false;
    s->data_full = false;
    s->fifo_len = 0;
    s->dbr = false;
    s->svc_wanted = false;
    s->tc = 0;
}

/* The chip's MR line: while held, nothing answers; on release it resets */
void wd33c93_set_reset(WD33C93State *s, bool active)
{
    if (active == s->in_reset) {
        return;
    }
    s->in_reset = active;
    wd_hard_reset(s);
    if (!active) {
        /* it comes out of reset with an interrupt, status 0 */
        s->cmd = CMD_RESET;
        s->busy = true;
        wd_kick(s);
    }
    wd_update_irq(s);
}

static void wd33c93_reset(DeviceState *dev)
{
    WD33C93State *s = WD33C93(dev);

    s->in_reset = false;
    wd_hard_reset(s);
    wd_update_irq(s);
}

static void wd33c93_realize(DeviceState *dev, Error **errp)
{
    WD33C93State *s = WD33C93(dev);

    if (!s->dma_burst) {
        error_setg(errp, "dma-burst must not be 0");
        return;
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wd_timer, s);
    s->disc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wd_disc_timer, s);
    s->bh = qemu_bh_new_guarded(wd_timer, s, &dev->mem_reentrancy_guard);
    qdev_init_gpio_out(dev, &s->irq, 1);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &wd33c93_scsi_info);
    s->phase = -1;
}

/* A saved state is the guest's to shape: keep its indices in range */
static int wd33c93_post_load(void *opaque, int version_id)
{
    WD33C93State *s = opaque;

    if (s->addr >= ARRAY_SIZE(s->regs) ||
        s->nirq < 0 || s->nirq > ARRAY_SIZE(s->irqq)) {
        return -EINVAL;
    }
    if (!s->dma_burst_ns) {
        /* a bottom half that waited was not saved: look again, once we run */
        wd_kick_after(s, 0);
    }

    return 0;
}

static const VMStateDescription vmstate_wd33c93 = {
    .name = "wd33c93a",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = wd33c93_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, WD33C93State, 32),
        VMSTATE_UINT8(addr, WD33C93State),
        VMSTATE_UINT8(aux, WD33C93State),
        VMSTATE_UINT8_ARRAY(irqq, WD33C93State, 4),
        VMSTATE_INT32(nirq, WD33C93State),
        VMSTATE_UINT32(tc, WD33C93State),
        VMSTATE_BOOL(in_reset, WD33C93State),
        VMSTATE_TIMER_PTR(timer, WD33C93State),
        VMSTATE_TIMER_PTR(disc_timer, WD33C93State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property wd33c93_properties[] = {
    DEFINE_PROP_UINT32("dma-burst", WD33C93State, dma_burst, WD_DMA_BURST),
    DEFINE_PROP_UINT64("dma-burst-ns", WD33C93State, dma_burst_ns,
                       WD_DMA_BURST_NS),
    DEFINE_PROP_UINT64("disconnect-ns", WD33C93State, disconnect_ns,
                       WD_DISCONNECT_NS),
    DEFINE_PROP_BOOL("sync", WD33C93State, sync, false),
};

static void wd33c93_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = wd33c93_realize;
    device_class_set_legacy_reset(dc, wd33c93_reset);
    dc->vmsd = &vmstate_wd33c93;
    device_class_set_props(dc, wd33c93_properties);
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo wd33c93_info = {
    .name = TYPE_WD33C93,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(WD33C93State),
    .class_init = wd33c93_class_init,
};

static void wd33c93_register_types(void)
{
    type_register_static(&wd33c93_info);
}

type_init(wd33c93_register_types)
