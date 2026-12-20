/*
 * Adaptec AIC-6250 SCSI protocol chip, as an initiator on a QEMU SCSI bus.
 *
 * The register model follows the AIC-6250 data book (1988) and MAME's
 * aic6250.cpp (BSD-3-Clause, Patrick Mackinlay). The chip handshakes each
 * byte with REQ and ACK; QEMU SCSI devices work a command at a time. The
 * code below plays the target's side of the bus: it asks for message and
 * command bytes, runs the command on the QEMU device, and offers the data,
 * the status and the COMMAND COMPLETE message, one REQ at a time. The
 * target answers at once, so a handshake never waits for it, except while
 * the QEMU device reads or writes its disk.
 *
 * Not done: target mode, disconnect and reselection, synchronous transfers
 * (the target rejects SDTR), parity.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/scsi/scsi.h"
#include "scsi/constants.h"
#include "scsi/utils.h"
#include "trace.h"
#include "aic6250.h"

/* register 03 (W): interrupt mask 0 */
#define R03_EN_SELECT_INT       0x01
#define R03_EN_RESEL_INT        0x02
#define R03_EN_SEL_OUT_INT      0x04
#define R03_EN_CMD_DONE_INT     0x08
#define R03_EN_ERROR_INT        0x10
#define R03_EN_AUTO_ATN         0x20
#define R03_ARB_SEL_START       0x40
#define R03_INT_MASK            0x0f
/* register 05 (R): FIFO status, (W): DMA control */
#define R05R_FIFO_FULL          0x08
#define R05R_FIFO_EMPTY         0x10
#define R05R_OFFSET_COUNT_ZERO  0x20
#define R05W_DMA_XFER_EN        0x01
#define R05W_TRANSFER_DIR       0x02    /* 1: from memory to SCSI */
/* register 06 (W): interrupt mask 1 */
#define R06_EN_PHASE_CHANGE_INT 0x01
#define R06_EN_SCSI_PARITY_INT  0x02
#define R06_EN_BUS_FREE_INT     0x04
#define R06_EN_PHASE_MISMATCH   0x08
#define R06_EN_MEM_PARITY_INT   0x10
#define R06_EN_SCSI_RST_INT     0x20
#define R06_EN_SCSI_REQ_ON_INT  0x40
/* register 07 (R): status 0 */
#define R07R_DMA_BYTE_CNT_ZERO  0x01
#define R07R_PHASE_CHG_ATN      0x02
#define R07R_SCSI_REQ_ON        0x04
#define R07R_SCSI_PARITY_ERR    0x08
#define R07R_BUS_FREE_DETECT    0x10
#define R07R_PHASE_MISMATCH     0x20
#define R07R_MEMORY_PARITY_ERR  0x40
#define R07R_SCSI_RST_OCCURRED  0x80
#define R07R_ERROR_MASK         0xfa
/* register 07 (W): control 0 */
#define R07W_SCSI_ID            0x07
#define R07W_TARGET_MODE        0x20
#define R07W_P_MEM_RW           0x40
#define R07W_P_MEM_CYCLE_REQ    0x80
/* register 08 (R): status 1 */
#define R08R_SELECTED           0x01
#define R08R_RESELECTED         0x02
#define R08R_SEL_OUT            0x04
#define R08R_CMD_DONE           0x08
#define R08R_ERROR              0x10
#define R08R_SCSI_RST_IN        0x20
#define R08R_RESERVED           0x40
#define R08R_MEM_CYCLE_CMPL     0x80
/* register 08 (W): control 1 */
#define R08W_CHIP_SW_RESET      0x01
#define R08W_SCSI_RST_OUT       0x02
#define R08W_PHASE_CHANGE_MODE  0x08
#define R08W_AUTO_SCSI_PIO_REQ  0x80
/* register 09: SCSI signals */
#define R09_ACK                 0x01
#define R09_REQ                 0x02
#define R09_BSY                 0x04
#define R09_SEL                 0x08
#define R09_ATN                 0x10
#define R09_MSG                 0x20
#define R09_IO                  0x40
#define R09_CD                  0x80
#define R09_PHASE               0xe0

/* bus phases, as C/D, I/O and MSG in register 09 */
#define PH_DATA_OUT             0x00
#define PH_DATA_IN              R09_IO
#define PH_COMMAND              R09_CD
#define PH_STATUS               (R09_CD | R09_IO)
#define PH_MSG_OUT              (R09_CD | R09_MSG)
#define PH_MSG_IN               (R09_CD | R09_IO | R09_MSG)

enum {
    AIC_IDLE,
    AIC_SELECTING,              /* SEL out, waiting for the target */
    AIC_DMA_IN,
    AIC_DMA_OUT,
    AIC_AUTO_PIO,
};

static void aic_update(AIC6250State *s);

/* ---- the target's side of the bus -------------------------------------- */

static void tgt_bus_free(AIC6250State *s)
{
    if (s->sreq) {
        SCSIRequest *r = s->sreq;

        s->sreq = NULL;
        scsi_req_cancel(r);
    }
    s->bsy = s->req = false;
    s->phase = 0;
    s->data = 0;
    s->buf = NULL;
    s->buf_len = s->buf_pos = 0;
}

/* the target asks for a byte, or offers one, in this phase */
static void tgt_request(AIC6250State *s, uint8_t phase, uint8_t data)
{
    s->phase = phase;
    s->data = data;
    s->req = true;
}

static void tgt_msg_in(AIC6250State *s, const uint8_t *msg, int len)
{
    memcpy(s->msg_in, msg, len);
    s->msg_in_len = len;
    s->msg_in_pos = 0;
    tgt_request(s, PH_MSG_IN, msg[0]);
}

static void tgt_start_command(AIC6250State *s)
{
    SCSIDevice *dev;
    SCSIRequest *r;
    int32_t len;

    dev = scsi_device_find(&s->bus, 0, s->target, s->lun);
    if (!dev) {
        /* nothing answers for this LUN: let the device's LUN 0 say so */
        dev = scsi_device_find(&s->bus, 0, s->target, 0);
    }
    trace_aic6250_command(s->target, s->lun, s->cdb[0], s->cdb_len);
    s->req = false;
    s->cmd_done = false;
    r = scsi_req_new(dev, s->tag++, s->lun, s->cdb, s->cdb_len, s);
    s->sreq = r;
    len = scsi_req_enqueue(r);
    if (len && s->sreq == r) {
        scsi_req_continue(r);
    }
}

/* the length of the message at msg_out[i] */
static int tgt_msg_len(AIC6250State *s, int i)
{
    uint8_t m = s->msg_out[i];

    if (m == 0x01) {                            /* extended */
        return i + 1 < s->msg_out_len ? s->msg_out[i + 1] + 2 : 2;
    }
    return (m >= 0x20 && m < 0x30) ? 2 : 1;
}

static void tgt_message_out_done(AIC6250State *s)
{
    int i;

    /*
     * Take IDENTIFY, ABORT and BUS DEVICE RESET; ignore the rest, SDTR
     * included, as MAME's disks do: the IOP firmware expects COMMAND next.
     */
    for (i = 0; i < s->msg_out_len; i += tgt_msg_len(s, i)) {
        uint8_t m = s->msg_out[i];

        trace_aic6250_message_out(m, s->msg_out_len);
        if (m & 0x80) {                         /* IDENTIFY */
            s->lun = m & 0x07;
        } else if (m == 0x06 || m == 0x0c) {    /* ABORT, BUS DEVICE RESET */
            s->msg_out_len = 0;
            tgt_bus_free(s);
            return;
        }
    }
    s->msg_out_len = 0;
    tgt_request(s, PH_COMMAND, 0);
}

/* the initiator asserts ACK: the target takes or gives up the byte */
static uint8_t tgt_ack(AIC6250State *s, uint8_t out)
{
    uint8_t in = s->data;

    if (!s->req) {
        return in;
    }
    s->req = false;
    switch (s->phase) {
    case PH_MSG_OUT:
        if (s->msg_out_len < sizeof(s->msg_out)) {
            s->msg_out[s->msg_out_len++] = out;
        }
        break;
    case PH_COMMAND:
        if (s->cdb_pos < sizeof(s->cdb)) {
            s->cdb[s->cdb_pos++] = out;
        }
        break;
    case PH_DATA_OUT:
        if (s->buf && s->buf_pos < s->buf_len) {
            s->buf[s->buf_pos] = out;
        }
        s->buf_pos++;
        break;
    case PH_DATA_IN:
        s->buf_pos++;
        break;
    case PH_MSG_IN:
        s->msg_in_pos++;
        break;
    }
    return in;
}

/* the initiator drops ACK: the target goes on to the next byte or phase */
static void tgt_release(AIC6250State *s)
{
    if (!s->bsy || s->req) {
        return;
    }
    switch (s->phase) {
    case PH_MSG_OUT: {
        int i = 0, need;

        do {
            need = i + tgt_msg_len(s, i);
            i = need;
        } while (i < s->msg_out_len);
        if (s->atn || s->msg_out_len < need) {
            tgt_request(s, PH_MSG_OUT, 0);
        } else {
            tgt_message_out_done(s);
        }
        break;
    }
    case PH_COMMAND:
        if (s->cdb_pos == 1) {
            s->cdb_len = scsi_cdb_length(s->cdb);
            if (s->cdb_len <= 0) {
                s->cdb_len = 6;
            }
        }
        if (s->cdb_pos < s->cdb_len) {
            tgt_request(s, PH_COMMAND, 0);
        } else {
            if (!s->msg_out_len && s->cdb_len > 1) {
                s->lun = s->cdb[1] >> 5;        /* no IDENTIFY: SCSI-1 LUN */
            }
            tgt_start_command(s);
        }
        break;
    case PH_DATA_OUT:
    case PH_DATA_IN:
        if (s->buf_pos < s->buf_len) {
            tgt_request(s, s->phase,
                        s->phase == PH_DATA_IN ? s->buf[s->buf_pos] : 0);
        } else if (s->sreq) {
            s->buf = NULL;
            scsi_req_continue(s->sreq);
        }
        break;
    case PH_STATUS:
        tgt_msg_in(s, (const uint8_t[]){ 0x00 }, 1);    /* COMMAND COMPLETE */
        break;
    case PH_MSG_IN:
        if (s->msg_in_pos < s->msg_in_len) {
            tgt_request(s, PH_MSG_IN, s->msg_in[s->msg_in_pos]);
        } else if (s->cmd_done) {
            s->cmd_done = false;
            tgt_bus_free(s);                    /* after COMMAND COMPLETE */
        } else {
            tgt_request(s, PH_COMMAND, 0);      /* after SDTR or REJECT */
        }
        break;
    }
}

static void tgt_select(AIC6250State *s, int target, bool atn)
{
    s->target = target;
    s->lun = 0;
    s->cdb_pos = s->cdb_len = 0;
    s->msg_out_len = 0;
    s->msg_in_len = s->msg_in_pos = 0;
    s->cmd_done = false;
    s->bsy = true;
    tgt_request(s, atn ? PH_MSG_OUT : PH_COMMAND, 0);
}

static void aic_transfer_data(SCSIRequest *r, uint32_t len)
{
    AIC6250State *s = r->hba_private;

    if (r != s->sreq) {
        return;
    }
    s->buf = scsi_req_get_buf(r);
    s->buf_len = len;
    s->buf_pos = 0;
    if (r->cmd.mode == SCSI_XFER_FROM_DEV) {
        tgt_request(s, PH_DATA_IN, s->buf[0]);
    } else {
        tgt_request(s, PH_DATA_OUT, 0);
    }
    aic_update(s);
}

static void aic_command_complete(SCSIRequest *r, size_t resid)
{
    AIC6250State *s = r->hba_private;

    trace_aic6250_status(r->status, resid);
    if (r == s->sreq) {
        s->sreq = NULL;
        s->buf = NULL;
        s->cmd_done = true;
        tgt_request(s, PH_STATUS, r->status);
    }
    scsi_req_unref(r);
    aic_update(s);
}

static void aic_request_cancelled(SCSIRequest *r)
{
    AIC6250State *s = r->hba_private;

    if (r == s->sreq) {
        s->sreq = NULL;
    }
    scsi_req_unref(r);
}

static const struct SCSIBusInfo aic6250_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = aic_transfer_data,
    .complete = aic_command_complete,
    .cancel = aic_request_cancelled,
};

/* ---- the chip ---------------------------------------------------------- */

static uint8_t aic_signals(AIC6250State *s)
{
    uint8_t v = 0;

    if (s->bsy) {
        v |= R09_BSY | s->phase;
    }
    if (s->req) {
        v |= R09_REQ;
    }
    if (s->ack) {
        v |= R09_ACK;
    }
    if (s->atn) {
        v |= R09_ATN;
    }
    if (s->state == AIC_SELECTING) {
        v |= R09_SEL;
    }
    return v;
}

static bool aic_phase_ok(AIC6250State *s)
{
    return s->bsy && s->req &&
           (s->scsi_signal_reg & R09_PHASE) == s->phase;
}

static void aic_fifo_push(AIC6250State *s, uint8_t v)
{
    if (s->fifo_len < AIC6250_FIFO_SIZE) {
        s->fifo[(s->fifo_head + s->fifo_len++) % AIC6250_FIFO_SIZE] = v;
    }
}

static uint8_t aic_fifo_pop(AIC6250State *s)
{
    uint8_t v;

    if (!s->fifo_len) {
        return 0;
    }
    v = s->fifo[s->fifo_head];
    s->fifo_head = (s->fifo_head + 1) % AIC6250_FIFO_SIZE;
    s->fifo_len--;
    return v;
}

static void aic_cmd_done(AIC6250State *s)
{
    s->status_reg_1 |= R08R_CMD_DONE;
    s->state = AIC_IDLE;
}

/* one REQ/ACK handshake by the chip itself */
static uint8_t aic_handshake(AIC6250State *s, uint8_t out)
{
    uint8_t in;

    s->status_reg_0 &= ~R07R_SCSI_REQ_ON;
    in = tgt_ack(s, out);
    tgt_release(s);
    return in;
}

/* run the chip's own work: selection, automatic PIO, DMA */
static void aic_step(AIC6250State *s)
{
    bool progress = true;

    while (progress) {
        progress = false;
        switch (s->state) {
        case AIC_AUTO_PIO:
            if (s->bsy && s->req) {
                /* the I/O line gives the direction */
                uint8_t phase = s->phase;

                if (phase & R09_IO) {
                    s->scsi_latch_data = aic_handshake(s, 0);
                } else {
                    aic_handshake(s, s->scsi_id_data);
                }
                trace_aic6250_pio(phase, phase & R09_IO ? s->scsi_latch_data
                                                        : s->scsi_id_data);
                s->control_reg_1 &= ~R08W_AUTO_SCSI_PIO_REQ;
                aic_cmd_done(s);
            }
            break;
        case AIC_DMA_IN:
            while (s->dma_count && s->fifo_len < AIC6250_FIFO_SIZE &&
                   aic_phase_ok(s) && (s->phase & R09_IO)) {
                aic_fifo_push(s, aic_handshake(s, 0));
                s->dma_count--;
                progress = true;
            }
            if (!s->dma_count && !s->fifo_len) {
                s->dma_cntrl &= ~R05W_DMA_XFER_EN;
                aic_cmd_done(s);
            }
            break;
        case AIC_DMA_OUT:
            while (s->fifo_len && s->dma_count &&
                   aic_phase_ok(s) && !(s->phase & R09_IO)) {
                aic_handshake(s, aic_fifo_pop(s));
                s->dma_count--;
                progress = true;
            }
            if (!s->dma_count) {
                s->fifo_len = 0;
                s->dma_cntrl &= ~R05W_DMA_XFER_EN;
                aic_cmd_done(s);
            }
            break;
        }
    }
}

static void aic_int_check(AIC6250State *s)
{
    bool irq = false;
    uint8_t m1 = s->int_msk_reg_1, st0 = s->status_reg_0;

    if (s->int_msk_reg_0 & s->status_reg_1 & R03_INT_MASK) {
        irq = true;
    }
    /*
     * The IOP firmware waits for a slow target's REQ with only this enable
     * set (register 03 is 0 then), so REQ ON must not need EN_ERROR_INT.
     * MAME gates it, but its targets never make the firmware wait.
     */
    if ((m1 & R06_EN_SCSI_REQ_ON_INT) && (st0 & R07R_SCSI_REQ_ON)) {
        irq = true;
    }
    if (s->int_msk_reg_0 & R03_EN_ERROR_INT) {
        if (((m1 & R06_EN_PHASE_CHANGE_INT) && (st0 & R07R_PHASE_CHG_ATN)) ||
            ((m1 & R06_EN_SCSI_PARITY_INT) && (st0 & R07R_SCSI_PARITY_ERR)) ||
            ((m1 & R06_EN_BUS_FREE_INT) && (st0 & R07R_BUS_FREE_DETECT)) ||
            ((m1 & R06_EN_PHASE_MISMATCH) && (st0 & R07R_PHASE_MISMATCH)) ||
            ((m1 & R06_EN_MEM_PARITY_INT) && (st0 & R07R_MEMORY_PARITY_ERR)) ||
            ((m1 & R06_EN_SCSI_RST_INT) && (st0 & R07R_SCSI_RST_OCCURRED)) ||
            ((m1 & R06_EN_SCSI_REQ_ON_INT) && (st0 & R07R_SCSI_REQ_ON))) {
            irq = true;
        }
    }
    if (irq != s->irq) {
        s->irq = irq;
        trace_aic6250_irq(irq, s->status_reg_0, s->status_reg_1);
        s->set_irq(s->opaque, irq);
    }
}

/*
 * The bus or the chip changed: note the events, go on, interrupt.
 * The target sets a new phase first and raises REQ after it, as real
 * targets do, so a phase change alone never counts as a phase mismatch.
 * SCSI device callbacks may come in while this runs: they only ask for
 * another round.
 */
static void aic_update(AIC6250State *s)
{
    if (s->updating) {
        s->update_again = true;
        return;
    }
    s->updating = true;
    do {
        uint8_t ctrl = aic_signals(s), old = s->last_ctrl;

        s->update_again = false;
        if (((ctrl ^ old) & R09_PHASE) &&
            (s->control_reg_1 & R08W_PHASE_CHANGE_MODE)) {
            s->status_reg_0 |= R07R_PHASE_CHG_ATN;
        }
        if ((ctrl & R09_REQ) && (!(old & R09_REQ) ||
                                 ((ctrl ^ old) & R09_PHASE))) {
            s->status_reg_0 |= R07R_SCSI_REQ_ON;
            /*
             * The latch takes the bus on REQ: the IOP firmware reads the
             * status and message bytes there before it ACKs them.
             */
            if (ctrl & R09_IO) {
                s->scsi_latch_data = s->data;
            }
        }
        if ((old & (R09_BSY | R09_SEL)) && !(ctrl & (R09_BSY | R09_SEL))) {
            s->status_reg_0 |= R07R_BUS_FREE_DETECT;
        }
        s->last_ctrl = ctrl;
        if (ctrl != old) {
            trace_aic6250_bus(ctrl);
        }
        aic_step(s);
        if (aic_signals(s) != s->last_ctrl) {
            s->update_again = true;
        }
    } while (s->update_again);
    aic_int_check(s);
    s->updating = false;
    if (aic6250_breq(s)) {
        s->kick_dma(s->opaque);
    }
}

static void aic_start_selection(AIC6250State *s)
{
    int own = s->control_reg_0 & R07W_SCSI_ID;
    uint8_t ids = s->scsi_id_data & ~(1 << own);
    int target = ids ? ctz32(ids) : -1;

    s->state = AIC_SELECTING;
    s->status_reg_1 |= R08R_SEL_OUT;
    trace_aic6250_select(target);
    if (target < 0 || s->bsy || !scsi_device_find(&s->bus, 0, target, 0)) {
        return;         /* no answer: the firmware gives up by itself */
    }
    s->int_msk_reg_0 &= ~R03_ARB_SEL_START;
    s->status_reg_1 &= ~R08R_SEL_OUT;
    s->source_dest_id = s->scsi_id_data;
    aic_cmd_done(s);
    tgt_select(s, target, s->int_msk_reg_0 & R03_EN_AUTO_ATN);
}

static void aic_scsi_reset(AIC6250State *s)
{
    tgt_bus_free(s);
    s->fifo_len = 0;
    s->scsi_signal_reg = 0;
    s->atn = s->ack = false;
    s->int_msk_reg_0 &= ~R03_ARB_SEL_START;
    s->status_reg_0 &= ~(R07R_SCSI_REQ_ON | R07R_SCSI_PARITY_ERR |
                         R07R_PHASE_MISMATCH);
    s->status_reg_0 |= R07R_SCSI_RST_OCCURRED;
    if (s->int_msk_reg_1 & R06_EN_BUS_FREE_INT) {
        s->status_reg_0 |= R07R_BUS_FREE_DETECT;
    }
    s->control_reg_0 &= ~(0x08 | 0x10 | R07W_TARGET_MODE);
    s->status_reg_1 &= ~(R08R_SELECTED | R08R_RESELECTED | R08R_SEL_OUT);
    s->control_reg_1 &= ~R08W_AUTO_SCSI_PIO_REQ;
    s->state = AIC_IDLE;
    s->last_ctrl = 0;
}

static void aic_chip_reset(AIC6250State *s)
{
    s->offset_cntrl = s->dma_cntrl = 0;
    s->port_a_latch = s->port_b_latch = 0;
    s->fifo_len = 0;
    s->scsi_signal_reg = 0;
    s->int_msk_reg_0 = 0;
    s->status_reg_0 &= R07R_PHASE_CHG_ATN | R07R_DMA_BYTE_CNT_ZERO;
    s->control_reg_0 &= R07W_P_MEM_RW;
    s->status_reg_1 = R08R_RESERVED;
    s->state = AIC_IDLE;
}

static uint8_t aic_reg_read(AIC6250State *s, int reg)
{
    switch (reg) {
    case 0x0:
        return s->dma_count;
    case 0x1:
        return s->dma_count >> 8;
    case 0x2:
        return s->dma_count >> 16;
    case 0x5:
        return (s->fifo_len ? 0 : R05R_FIFO_EMPTY) |
               (s->fifo_len == AIC6250_FIFO_SIZE ? R05R_FIFO_FULL : 0) |
               R05R_OFFSET_COUNT_ZERO | (s->fifo_len & 7);
    case 0x6:
        return 0x02;                            /* revision */
    case 0x7:
        return (s->status_reg_0 & ~R07R_DMA_BYTE_CNT_ZERO) |
               (s->dma_count ? 0 : R07R_DMA_BYTE_CNT_ZERO);
    case 0x8:
        return s->status_reg_1 |
               ((s->status_reg_0 & R07R_ERROR_MASK) ? R08R_ERROR : 0);
    case 0x9:
        return aic_signals(s);
    case 0xa:
        /* the bus: the target's byte in an input phase */
        return (s->bsy && (s->phase & R09_IO)) ? s->data : s->scsi_id_data;
    case 0xb:
        return s->source_dest_id;
    case 0xc:
        return s->memory_data;
    case 0xd:
        return s->port_a_latch ^ 0xff;
    case 0xe:
        return s->port_b_latch;
    case 0xf:
        return s->scsi_latch_data;
    }
    return 0xff;
}

static void aic_reg_write(AIC6250State *s, int reg, uint8_t val)
{
    uint8_t old;

    switch (reg) {
    case 0x0:
        s->dma_count = (s->dma_count & ~0x0000ff) | val;
        break;
    case 0x1:
        s->dma_count = (s->dma_count & ~0x00ff00) | (val << 8);
        break;
    case 0x2:
        s->dma_count = (s->dma_count & ~0xff0000) | (val << 16);
        break;
    case 0x3:
        old = s->int_msk_reg_0;
        if (!(val & R03_EN_SELECT_INT)) {
            s->status_reg_1 &= ~R08R_SELECTED;
        }
        if (!(val & R03_EN_RESEL_INT)) {
            s->status_reg_1 &= ~R08R_RESELECTED;
        }
        if (!(val & R03_EN_CMD_DONE_INT)) {
            s->status_reg_1 &= ~R08R_CMD_DONE;
        }
        s->int_msk_reg_0 = val;
        if ((old ^ val) & R03_ARB_SEL_START) {
            if (val & R03_ARB_SEL_START) {
                if (s->state == AIC_IDLE) {
                    aic_start_selection(s);
                }
            } else if (s->state == AIC_SELECTING) {
                s->state = AIC_IDLE;            /* selection given up */
                s->status_reg_1 &= ~R08R_SEL_OUT;
            }
        }
        break;
    case 0x4:
        s->offset_cntrl = val;
        break;
    case 0x5:
        old = s->dma_cntrl;
        s->dma_cntrl = val;
        if (!(old & R05W_DMA_XFER_EN) && (val & R05W_DMA_XFER_EN)) {
            trace_aic6250_dma(val & R05W_TRANSFER_DIR ? 1 : 0, s->dma_count);
            s->fifo_len = 0;
            if (val & R05W_TRANSFER_DIR) {
                s->state = AIC_DMA_OUT;
                s->dma_fetch = s->dma_count;
            } else {
                s->state = AIC_DMA_IN;
            }
        } else if ((old & R05W_DMA_XFER_EN) && !(val & R05W_DMA_XFER_EN) &&
                   (s->state == AIC_DMA_IN || s->state == AIC_DMA_OUT)) {
            s->state = AIC_IDLE;
        }
        break;
    case 0x6:
        if (!(val & R06_EN_BUS_FREE_INT)) {
            s->status_reg_0 &= ~R07R_BUS_FREE_DETECT;
        }
        s->int_msk_reg_1 = val;
        break;
    case 0x7:
        s->control_reg_0 = val;
        if (val & R07W_P_MEM_CYCLE_REQ) {
            s->status_reg_1 &= ~R08R_MEM_CYCLE_CMPL;
        }
        break;
    case 0x8:
        if (val & R08W_CHIP_SW_RESET) {
            aic_chip_reset(s);
            s->control_reg_1 = R08W_CHIP_SW_RESET;
            break;
        }
        old = s->control_reg_1;
        s->control_reg_1 = val;
        if ((val & R08W_SCSI_RST_OUT) && !(old & R08W_SCSI_RST_OUT)) {
            trace_aic6250_bus_reset();
            aic_scsi_reset(s);
            s->control_reg_1 = val & ~R08W_AUTO_SCSI_PIO_REQ;
        }
        if (!(old & R08W_AUTO_SCSI_PIO_REQ) &&
            (val & R08W_AUTO_SCSI_PIO_REQ) && s->state == AIC_IDLE) {
            s->state = AIC_AUTO_PIO;
        }
        break;
    case 0x9: {
        bool ack = val & R09_ACK;

        if (s->control_reg_0 & R07W_TARGET_MODE) {
            s->scsi_signal_reg = val;
            break;
        }
        s->atn = val & R09_ATN;
        s->scsi_signal_reg = val;
        if (aic_phase_ok(s) || !s->req) {
            s->status_reg_0 &= ~R07R_PHASE_MISMATCH;
        }
        if (ack && !s->ack) {
            s->status_reg_0 &= ~R07R_SCSI_REQ_ON;
            s->scsi_latch_data = tgt_ack(s, s->scsi_id_data);
        } else if (!ack && s->ack) {
            s->ack = false;
            tgt_release(s);
        }
        s->ack = ack;
        break;
    }
    case 0xa:
        s->scsi_id_data = val;
        break;
    case 0xc:
        s->memory_data = val;
        break;
    case 0xd:
        s->port_a_latch = val;
        break;
    case 0xe:
        s->port_b_latch = val;
        break;
    case 0xf:
        /* target mode BSY reset: not modelled */
        break;
    }
}

uint8_t aic6250_read(AIC6250State *s, int port)
{
    int reg = s->addr;
    uint8_t val;

    if (!port) {
        return s->addr;
    }
    val = aic_reg_read(s, reg);
    if (reg < 8) {
        s->addr = (reg + 1) & 0x0f;
    }
    trace_aic6250_read(reg, val);
    return val;
}

void aic6250_write(AIC6250State *s, int port, uint8_t val)
{
    int reg = s->addr;

    if (!port) {
        s->addr = val & 0x0f;
        return;
    }
    trace_aic6250_write(reg, val);
    aic_reg_write(s, reg, val);
    if (reg < 8) {
        s->addr = (reg + 1) & 0x0f;
    }
    aic_update(s);
}

/* ---- DMA --------------------------------------------------------------- */

bool aic6250_breq(AIC6250State *s)
{
    if (s->control_reg_0 & R07W_P_MEM_CYCLE_REQ) {
        return true;
    }
    switch (s->state) {
    case AIC_DMA_IN:
        return s->fifo_len >= 2 || (s->fifo_len && !s->dma_count);
    case AIC_DMA_OUT:
        return s->dma_fetch && s->fifo_len <= AIC6250_FIFO_SIZE - 2;
    }
    return false;
}

/* a 16-bit DMA cycle to memory: two bytes from the FIFO, first one low */
uint16_t aic6250_dma_read16(AIC6250State *s)
{
    uint16_t v;

    if ((s->control_reg_0 & (R07W_P_MEM_CYCLE_REQ | R07W_P_MEM_RW)) ==
        (R07W_P_MEM_CYCLE_REQ | R07W_P_MEM_RW)) {
        s->status_reg_1 |= R08R_MEM_CYCLE_CMPL;
        s->control_reg_0 &= ~R07W_P_MEM_CYCLE_REQ;
        v = s->memory_data | (s->port_b_latch << 8);
    } else {
        v = aic_fifo_pop(s);
        v |= aic_fifo_pop(s) << 8;
    }
    aic_update(s);
    return v;
}

/* a 16-bit DMA cycle from memory */
void aic6250_dma_write16(AIC6250State *s, uint16_t val)
{
    if ((s->control_reg_0 & (R07W_P_MEM_CYCLE_REQ | R07W_P_MEM_RW)) ==
        R07W_P_MEM_CYCLE_REQ) {
        s->status_reg_1 |= R08R_MEM_CYCLE_CMPL;
        s->control_reg_0 &= ~R07W_P_MEM_CYCLE_REQ;
        s->memory_data = val;
        s->port_b_latch = val >> 8;
    } else {
        aic_fifo_push(s, val);
        if (s->dma_fetch) {
            s->dma_fetch--;
        }
        if (s->dma_fetch) {
            aic_fifo_push(s, val >> 8);
            s->dma_fetch--;
        }
    }
    aic_update(s);
}

/* ---- setup ------------------------------------------------------------- */

void aic6250_reset(AIC6250State *s)
{
    tgt_bus_free(s);
    aic_scsi_reset(s);
    aic_chip_reset(s);
    s->status_reg_0 = 0;
    s->control_reg_1 = 0;
    s->addr = 0;
    s->atn = s->ack = s->rst = false;
    if (s->irq) {
        s->irq = false;
        s->set_irq(s->opaque, 0);
    }
}

void aic6250_init(AIC6250State *s, DeviceState *host)
{
    scsi_bus_init(&s->bus, sizeof(s->bus), host, &aic6250_scsi_info);
}
