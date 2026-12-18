/*
 * HP 98265A SCSI interface (DIO) with its Fujitsu MB87030 SPC
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The card registers and the SPC follow MAME's hp98265a.cpp and
 * mb87030.cpp (BSD-3-Clause, Sven Schnelle) and NetBSD's spcreg.h. MAME
 * drives the SCSI bus signal by signal; here the SPC is the initiator on
 * a QEMU SCSI bus, and the target's side of the bus (phases, REQ, the
 * byte it offers) is worked out from the QEMU request in progress. Each
 * handshake completes at once: a transfer moves as many bytes as the
 * FIFO, the count and the target allow. Targets do not disconnect.
 *
 * Card registers, odd bytes: 0x01 ID (7), 0x03 interrupt and DMA control,
 * 0x05 SCSI data bus, 0x07 configuration; the SPC from 0x21.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/scsi/scsi.h"
#include "hw/m68k/hp300.h"
#include "migration/vmstate.h"
#include "scsi/constants.h"

OBJECT_DECLARE_SIMPLE_TYPE(HP98265AState, HP300_SCSI)

/* SPC registers */
#define SPC_BDID    0
#define SPC_SCTL    1
#define SPC_SCMD    2
#define SPC_TMOD    3
#define SPC_INTS    4
#define SPC_PSNS    5   /* write: SDGC */
#define SPC_SSTS    6
#define SPC_SERR    7
#define SPC_PCTL    8
#define SPC_MBC     9
#define SPC_DREG    10
#define SPC_TEMP    11
#define SPC_TCH     12
#define SPC_TCM     13
#define SPC_TCL     14
#define SPC_EXBF    15

#define SCTL_INT_ENABLE     0x01
#define SCTL_DIAG_MODE      0x20
#define SCTL_CONTROL_RESET  0x40
#define SCTL_RESET_DISABLE  0x80

#define SCMD_TERM_MODE      0x01
#define SCMD_PRG_XFER       0x04
#define SCMD_RST_OUT        0x10
#define SCMD_CMD_MASK       0xe0
#define SCMD_BUS_RELEASE    0x00
#define SCMD_SELECT         0x20
#define SCMD_RESET_ATN      0x40
#define SCMD_SET_ATN        0x60
#define SCMD_TRANSFER       0x80
#define SCMD_XFER_PAUSE     0xa0
#define SCMD_RESET_ACK_REQ  0xc0
#define SCMD_SET_ACK_REQ    0xe0

#define INTS_SPC_TIMEOUT    0x04
#define INTS_SERVICE_REQ    0x08
#define INTS_CMD_COMPLETE   0x10
#define INTS_DISCONNECTED   0x20

#define SSTS_DREQ_EMPTY     0x01
#define SSTS_DREQ_FULL      0x02
#define SSTS_TC_ZERO        0x04
#define SSTS_XFER_IN_PROG   0x10
#define SSTS_SPC_BUSY       0x20
#define SSTS_TARG_CONNECTED 0x40
#define SSTS_INIT_CONNECTED 0x80

#define PCTL_BUS_FREE_IE    0x80

#define PSNS_IO     0x01
#define PSNS_CD     0x02
#define PSNS_MSG    0x04
#define PSNS_BSY    0x08
#define PSNS_SEL    0x10
#define PSNS_ATN    0x20
#define PSNS_ACK    0x40
#define PSNS_REQ    0x80

/* SCSI phases as MSG, C/D, I/O */
#define PH_DATA_OUT 0
#define PH_DATA_IN  1
#define PH_CMD      2
#define PH_STATUS   3
#define PH_MSG_OUT  6
#define PH_MSG_IN   7

/* Card */
#define CSR_IE      0x80
#define CSR_IR      0x40
#define CSR_DE0     0x01
#define CSR_DE1     0x02

#define SPC_FIFO    8

typedef enum {
    T_FREE,         /* bus free */
    T_SELECTING,    /* waiting for the selection time-out */
    T_PHASE,        /* connected, in phase t_phase, REQ when t_ready */
} TState;

struct HP98265AState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    SCSIBus bus;
    qemu_irq irq[HP300_IRQ_LEVELS];
    DeviceState *dma;
    HP300DMAClient dmac;
    QEMUTimer *sel_timer;

    uint8_t level;
    uint8_t csr;

    /* SPC */
    uint8_t bdid, sctl, scmd, tmod, ints, sdgc, ssts, serr, pctl;
    uint8_t dreg, temp, exbf;
    uint32_t tc;
    uint8_t fifo[SPC_FIFO];
    uint32_t fifo_head, fifo_count;
    bool xfer;          /* a transfer command is running */
    bool dma_mode;
    bool atn;
    bool ack;           /* initiator holds ACK */
    bool spc_irq;

    /* the target's side */
    TState tstate;
    int target;
    uint8_t t_phase;
    bool t_ready;       /* REQ */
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
    bool in_step;
    bool step_again;
};

static void spc_step(HP98265AState *s);

/* ---- interrupts and DMA requests ---- */

static void card_update_irq(HP98265AState *s)
{
    bool irq = (s->sctl & SCTL_INT_ENABLE) && s->ints;

    s->spc_irq = irq;
    for (int i = 3; i <= 6; i++) {
        qemu_set_irq(s->irq[i], i == s->level && (s->csr & CSR_IE) && irq);
    }
}

static bool spc_dreq(HP98265AState *s)
{
    if (!s->xfer || !s->dma_mode || s->tstate != T_PHASE) {
        return false;
    }
    if (s->t_phase & PSNS_IO) {
        return s->fifo_count > 0;
    }
    return s->fifo_count < SPC_FIFO && s->tc > s->fifo_count;
}

static void card_update_dma(HP98265AState *s)
{
    bool dreq = spc_dreq(s);
    bool old0 = s->dmac.dreq[0], old1 = s->dmac.dreq[1];

    s->dmac.dreq[0] = dreq && (s->csr & CSR_DE0);
    s->dmac.dreq[1] = dreq && (s->csr & CSR_DE1);
    if (s->dma && (s->dmac.dreq[0] != old0 || s->dmac.dreq[1] != old1) &&
        (s->dmac.dreq[0] || s->dmac.dreq[1])) {
        hp300_dma_kick(s->dma);
    }
}

/* ---- FIFO ---- */

static void fifo_push(HP98265AState *s, uint8_t v)
{
    s->fifo[(s->fifo_head + s->fifo_count) % SPC_FIFO] = v;
    s->fifo_count++;
}

static uint8_t fifo_pop(HP98265AState *s)
{
    uint8_t v = s->fifo[s->fifo_head];

    s->fifo_head = (s->fifo_head + 1) % SPC_FIFO;
    s->fifo_count--;
    return v;
}

/* ---- the target ---- */

static void target_go_free(HP98265AState *s)
{
    if (s->req) {
        scsi_req_cancel(s->req);
        s->req = NULL;
    }
    s->tstate = T_FREE;
    s->t_ready = false;
    s->buf = NULL;
    s->ack = false;
}

static void target_status_phase(HP98265AState *s)
{
    s->t_phase = PH_STATUS;
    s->t_ready = true;
}

static void target_run_cdb(HP98265AState *s)
{
    SCSIDevice *dev;
    int32_t len;
    uint8_t lun = s->lun;

    dev = scsi_device_find(&s->bus, 0, s->target, lun);
    if (!dev) {
        dev = scsi_device_find(&s->bus, 0, s->target, 0);
    }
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
        /* waits for complete */
        s->t_ready = false;
        return;
    }
    s->data_in = len > 0;
    s->t_phase = s->data_in ? PH_DATA_IN : PH_DATA_OUT;
    s->t_ready = false;
    scsi_req_continue(s->req);
}

static void spc_transfer_data(SCSIRequest *req, uint32_t len)
{
    HP98265AState *s = req->hba_private;

    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    s->t_phase = s->data_in ? PH_DATA_IN : PH_DATA_OUT;
    s->t_ready = true;
    spc_step(s);
}

static void spc_command_complete(SCSIRequest *req, size_t resid)
{
    HP98265AState *s = req->hba_private;

    s->status = req->status;
    scsi_req_unref(req);
    s->req = NULL;
    s->req_done = true;
    s->buf = NULL;
    target_status_phase(s);
    spc_step(s);
}

static void spc_request_cancelled(SCSIRequest *req)
{
    HP98265AState *s = req->hba_private;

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
    case 1:
    case 2:
        return 10;
    case 4:
        return 16;
    case 5:
        return 12;
    default:
        return 10;
    }
}

/* The byte the target offers in an input phase */
static uint8_t target_peek(HP98265AState *s)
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

/* Handshake done: the target takes a byte or lets go of one */
static void target_ack(HP98265AState *s, uint8_t out)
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
        if ((out & 0x80)) {
            s->lun = out & 7;
        } else if (out == 0x06 || out == 0x0c) {    /* abort, reset */
            target_go_free(s);
            return;
        }
        if (!s->atn) {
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

/* ---- the SPC ---- */

static void spc_cmd_complete(HP98265AState *s)
{
    s->xfer = false;
    s->ints |= INTS_CMD_COMPLETE;
    s->ssts &= ~(SSTS_SPC_BUSY | SSTS_XFER_IN_PROG);
    card_update_irq(s);
}

static uint8_t psns(HP98265AState *s)
{
    uint8_t v = 0;

    if (s->tstate == T_PHASE) {
        v |= PSNS_BSY | s->t_phase;
        if (s->t_ready && !s->ack) {
            v |= PSNS_REQ;
        }
    }
    if (s->ack) {
        v |= PSNS_ACK;
    }
    if (s->atn) {
        v |= PSNS_ATN;
    }
    return v;
}

static void spc_disconnected(HP98265AState *s)
{
    s->xfer = false;
    s->ssts &= ~(SSTS_INIT_CONNECTED | SSTS_TARG_CONNECTED |
                 SSTS_SPC_BUSY | SSTS_XFER_IN_PROG);
    s->ints |= INTS_DISCONNECTED;
    card_update_irq(s);
}

static void spc_step_once(HP98265AState *s)
{
    bool was_connected = s->ssts & SSTS_INIT_CONNECTED;

    for (;;) {
        if (s->tstate == T_FREE) {
            break;
        }
        if (!s->xfer || s->tstate != T_PHASE || !s->t_ready || s->ack) {
            break;
        }
        if (!s->tc) {
            break;
        }
        if (s->t_phase != (s->pctl & 7)) {
            /* the target wants another phase */
            s->xfer = false;
            s->ints |= INTS_SERVICE_REQ;
            s->ssts &= ~(SSTS_SPC_BUSY | SSTS_XFER_IN_PROG);
            card_update_irq(s);
            break;
        }
        if (s->t_phase & PSNS_IO) {
            if (s->fifo_count >= SPC_FIFO) {
                break;
            }
            fifo_push(s, target_peek(s));
            s->tc--;
            if (!s->tc && s->t_phase == PH_MSG_IN) {
                /* ACK stays on the last message byte */
                s->ack = true;
                break;
            }
            target_ack(s, 0);
        } else {
            uint8_t b;

            if (!s->fifo_count) {
                break;
            }
            b = fifo_pop(s);
            s->tc--;
            if (!s->tc && s->t_phase == PH_MSG_OUT) {
                s->atn = false;
            }
            target_ack(s, b);
        }
    }
    if (s->xfer && !s->tc && (!(s->pctl & PSNS_IO) || !s->fifo_count)) {
        spc_cmd_complete(s);
    }
    if (was_connected && s->tstate == T_FREE &&
        (s->ssts & SSTS_INIT_CONNECTED)) {
        spc_disconnected(s);
    }
    card_update_dma(s);
}

/* The target can call back from inside a step: run steps one by one */
static void spc_step(HP98265AState *s)
{
    if (s->in_step) {
        s->step_again = true;
        return;
    }
    s->in_step = true;
    do {
        s->step_again = false;
        spc_step_once(s);
    } while (s->step_again);
    s->in_step = false;
}

static void spc_select_timeout(void *opaque)
{
    HP98265AState *s = opaque;

    if (s->tstate == T_SELECTING) {
        s->tc = 0;
        s->ints |= INTS_SPC_TIMEOUT;
        card_update_irq(s);
    }
}

static void spc_select(HP98265AState *s)
{
    int target = -1;
    uint8_t ids = s->temp & ~(1 << s->bdid);

    for (int i = 7; i >= 0; i--) {
        if (ids & (1 << i)) {
            target = i;
            break;
        }
    }
    s->ssts |= SSTS_SPC_BUSY | SSTS_INIT_CONNECTED;
    s->ssts &= ~SSTS_TARG_CONNECTED;
    s->target = target;
    if (target >= 0 && scsi_device_find(&s->bus, 0, target, 0)) {
        s->tstate = T_PHASE;
        s->lun = 0xff;
        s->cdb_len = 0;
        s->t_ready = true;
        s->t_phase = s->atn ? PH_MSG_OUT : PH_CMD;
        s->ssts &= ~SSTS_SPC_BUSY;
        s->ints |= INTS_CMD_COMPLETE;
        card_update_irq(s);
        return;
    }
    /* nobody answers: time out as the SPC does, from TC */
    s->tstate = T_SELECTING;
    timer_mod(s->sel_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)(((s->tc & ~0xff) + 15) * 2) * 125);
}

/*
 * SCTL's control reset stops the command the SPC runs and empties the
 * FIFO; the connection, the phase and TC stay. After a short data-in
 * phase HP-UX writes SCMD back (a transfer, which meets the status
 * phase), gives a control reset and goes on by hand without clearing
 * INTS: the service request of the stopped transfer must go too, or
 * HP-UX resets the bus when the target lets go.
 */
static void spc_control_reset(HP98265AState *s)
{
    s->xfer = false;
    s->fifo_head = s->fifo_count = 0;
    s->ssts &= ~(SSTS_SPC_BUSY | SSTS_XFER_IN_PROG);
    s->ints &= ~INTS_SERVICE_REQ;
    card_update_dma(s);
}

static void spc_reset(HP98265AState *s)
{
    s->bdid = 0;
    s->sctl = SCTL_RESET_DISABLE;
    s->scmd = 0;
    s->tmod = 0;
    s->ints = 0;
    s->sdgc = 0;
    s->ssts = 0;
    s->serr = 0;
    s->pctl = 0;
    s->dreg = 0;
    s->temp = 0;
    s->tc = 0;
    s->exbf = 0;
    s->fifo_head = s->fifo_count = 0;
    s->xfer = false;
    s->atn = false;
    target_go_free(s);
    timer_del(s->sel_timer);
    card_update_irq(s);
    card_update_dma(s);
}

static void spc_scmd(HP98265AState *s, uint8_t val)
{
    s->scmd = val;
    if (val & SCMD_RST_OUT) {
        s->fifo_count = 0;
        s->xfer = false;
        s->atn = false;
        target_go_free(s);
        bus_cold_reset(BUS(&s->bus));
        s->ssts &= ~(SSTS_INIT_CONNECTED | SSTS_TARG_CONNECTED |
                     SSTS_SPC_BUSY | SSTS_XFER_IN_PROG);
        card_update_irq(s);
        card_update_dma(s);
        return;
    }
    switch (val & SCMD_CMD_MASK) {
    case SCMD_BUS_RELEASE:
        if (s->tstate == T_SELECTING) {
            s->tstate = T_FREE;
            timer_del(s->sel_timer);
            s->ssts &= ~(SSTS_INIT_CONNECTED | SSTS_SPC_BUSY);
        }
        break;
    case SCMD_SELECT:
        spc_select(s);
        break;
    case SCMD_RESET_ATN:
        /* the target looks at ATN after the next message byte */
        s->atn = false;
        break;
    case SCMD_SET_ATN:
        s->atn = true;
        break;
    case SCMD_TRANSFER:
        if (!(s->ssts & (SSTS_INIT_CONNECTED | SSTS_TARG_CONNECTED))) {
            break;
        }
        s->dma_mode = !(val & SCMD_PRG_XFER);
        s->ssts |= SSTS_SPC_BUSY | SSTS_XFER_IN_PROG;
        s->xfer = true;
        if (s->tstate == T_PHASE && s->t_ready && !s->tc &&
            s->t_phase == (s->pctl & 7)) {
            /* a count of 0 only checks the phase */
            spc_cmd_complete(s);
            break;
        }
        spc_step(s);
        break;
    case SCMD_XFER_PAUSE:
        break;
    case SCMD_RESET_ACK_REQ:
        if (s->ack) {
            s->ack = false;
            if (s->tstate == T_PHASE && (s->t_phase & PSNS_IO)) {
                target_ack(s, 0);
            } else {
                target_ack(s, s->temp);
            }
            if (s->tstate == T_FREE && (s->ssts & SSTS_INIT_CONNECTED)) {
                spc_disconnected(s);
            }
        }
        break;
    case SCMD_SET_ACK_REQ:
        if ((s->ssts & SSTS_INIT_CONNECTED) && s->tstate == T_PHASE &&
            s->t_ready) {
            if (s->t_phase & PSNS_IO) {
                s->temp = target_peek(s);
            }
            s->ack = true;
        }
        break;
    }
    spc_step(s);
}

static uint8_t spc_read(HP98265AState *s, int reg)
{
    uint8_t v = 0;

    switch (reg) {
    case SPC_BDID:
        return 1 << s->bdid;
    case SPC_SCTL:
        return s->sctl;
    case SPC_SCMD:
        return s->scmd;
    case SPC_TMOD:
        return s->tmod;
    case SPC_INTS:
        return s->ints;
    case SPC_PSNS:
        return psns(s);
    case SPC_SSTS:
        v = s->ssts & ~(SSTS_DREQ_EMPTY | SSTS_DREQ_FULL | SSTS_TC_ZERO);
        if (!s->tc) {
            v |= SSTS_TC_ZERO;
        }
        if (!s->fifo_count) {
            v |= SSTS_DREQ_EMPTY;
        }
        if (s->fifo_count == SPC_FIFO) {
            v |= SSTS_DREQ_FULL;
        }
        return v;
    case SPC_SERR:
        return s->serr;
    case SPC_PCTL:
        return s->pctl;
    case SPC_MBC:
        return 0;
    case SPC_DREG:
        if (s->fifo_count) {
            s->dreg = fifo_pop(s);
        }
        spc_step(s);
        return s->dreg;
    case SPC_TEMP:
        /*
         * While REQ is on in an input phase the target's byte is on the
         * bus: drivers read it before they raise ACK (NetBSD's spc for
         * status and messages, HP-UX's polled code after a bus reset).
         */
        if ((s->ssts & SSTS_INIT_CONNECTED) && !s->xfer &&
            s->tstate == T_PHASE && s->t_ready && !s->ack &&
            (s->t_phase & PSNS_IO)) {
            s->temp = target_peek(s);
        }
        return s->temp;
    case SPC_TCH:
        return s->tc >> 16;
    case SPC_TCM:
        return s->tc >> 8;
    case SPC_TCL:
        return s->tc;
    case SPC_EXBF:
        return s->exbf;
    }
    return v;
}

static void spc_write(HP98265AState *s, int reg, uint8_t val)
{
    switch (reg) {
    case SPC_BDID:
        s->bdid = val & 7;
        break;
    case SPC_SCTL:
        if (val & SCTL_CONTROL_RESET) {
            spc_control_reset(s);
        }
        s->sctl = val;
        card_update_irq(s);
        break;
    case SPC_SCMD:
        spc_scmd(s, val);
        break;
    case SPC_TMOD:
        s->tmod = val;
        break;
    case SPC_INTS:
        if (s->tstate == T_SELECTING && (s->ints & val & INTS_SPC_TIMEOUT)) {
            if (!s->tc) {
                /* give up the selection */
                s->tstate = T_FREE;
                s->ssts &= ~(SSTS_INIT_CONNECTED | SSTS_TARG_CONNECTED |
                             SSTS_SPC_BUSY);
            } else {
                timer_mod(s->sel_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          (int64_t)(((s->tc & ~0xff) + 15) * 2) * 125);
            }
        }
        s->ints &= ~val;
        card_update_irq(s);
        break;
    case SPC_PSNS:
        s->sdgc = val;
        break;
    case SPC_PCTL:
        s->pctl = val;
        if ((val & PCTL_BUS_FREE_IE) && s->tstate == T_FREE) {
            /* the SPC sees a free bus */
            s->ssts &= ~(SSTS_INIT_CONNECTED | SSTS_TARG_CONNECTED |
                         SSTS_SPC_BUSY | SSTS_XFER_IN_PROG);
            s->ints = INTS_DISCONNECTED;
            card_update_irq(s);
        }
        break;
    case SPC_DREG:
        s->dreg = val;
        if (s->fifo_count < SPC_FIFO) {
            fifo_push(s, val);
        }
        spc_step(s);
        break;
    case SPC_TEMP:
        s->temp = val;
        break;
    case SPC_TCH:
        s->tc = (s->tc & 0x00ffff) | (val << 16);
        break;
    case SPC_TCM:
        s->tc = (s->tc & 0xff00ff) | (val << 8);
        break;
    case SPC_TCL:
        s->tc = (s->tc & 0xffff00) | val;
        break;
    case SPC_EXBF:
        s->exbf = val;
        break;
    }
}

/*
 * ---- DMA ----
 *
 * The DMA controller can run inside a step, when the disk's data comes
 * in: then the step that refills the FIFO waits until this one ends, so
 * the request must follow the FIFO here, or the DMA reads an empty FIFO.
 */

static uint8_t card_dma_read(void *opaque, int channel)
{
    HP98265AState *s = opaque;

    if (s->fifo_count) {
        s->dreg = fifo_pop(s);
    }
    spc_step(s);
    card_update_dma(s);
    return s->dreg;
}

static void card_dma_write(void *opaque, int channel, uint8_t val)
{
    HP98265AState *s = opaque;

    s->dreg = val;
    if (s->fifo_count < SPC_FIFO) {
        fifo_push(s, val);
    }
    spc_step(s);
    card_update_dma(s);
}

/* ---- card ---- */

static uint64_t card_read(void *opaque, hwaddr addr, unsigned size)
{
    HP98265AState *s = opaque;

    addr &= 0xffff;
    if (!(addr & 1)) {
        return 0xff;
    }
    if (addr >= 0x20 && addr < 0x40) {
        return spc_read(s, (addr - 0x20) >> 1);
    }
    switch (addr) {
    case 0x01:
        return 0x07;
    case 0x03:
        return s->csr | (s->spc_irq ? CSR_IR : 0) | ((s->level - 3) << 4);
    case 0x05:
        return target_peek(s);
    case 0x07:
        return 0x88;
    default:
        return 0xff;
    }
}

static void card_reset(HP98265AState *s)
{
    s->csr = 0;
    spc_reset(s);
}

static void card_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HP98265AState *s = opaque;

    addr &= 0xffff;
    if (!(addr & 1)) {
        return;
    }
    if (addr >= 0x20 && addr < 0x40) {
        spc_write(s, (addr - 0x20) >> 1, val);
        return;
    }
    switch (addr) {
    case 0x01:
        card_reset(s);
        break;
    case 0x03:
        s->csr = val & 0x8f;
        card_update_irq(s);
        card_update_dma(s);
        break;
    }
}

static const MemoryRegionOps card_ops = {
    .read = card_read,
    .write = card_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static const struct SCSIBusInfo hp98265a_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = spc_transfer_data,
    .complete = spc_command_complete,
    .cancel = spc_request_cancelled,
};

static void hp98265a_reset(DeviceState *dev)
{
    card_reset(HP300_SCSI(dev));
}

static void hp98265a_realize(DeviceState *dev, Error **errp)
{
    HP98265AState *s = HP300_SCSI(dev);

    memory_region_init_io(&s->mr, OBJECT(dev), &card_ops, s, "hp98265a",
                          0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &hp98265a_scsi_info);
    s->sel_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spc_select_timeout, s);
    s->dmac.opaque = s;
    s->dmac.read = card_dma_read;
    s->dmac.write = card_dma_write;
    if (s->dma) {
        hp300_dma_register(s->dma, &s->dmac);
    }
}

static const Property hp98265a_properties[] = {
    DEFINE_PROP_UINT8("level", HP98265AState, level, 4),
    DEFINE_PROP_LINK("dma", HP98265AState, dma, TYPE_DEVICE, DeviceState *),
};

static void hp98265a_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hp98265a_realize;
    device_class_set_legacy_reset(dc, hp98265a_reset);
    device_class_set_props(dc, hp98265a_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    /* a request in progress can't be saved */
    dc->user_creatable = false;
}

static const TypeInfo hp98265a_info = {
    .name = TYPE_HP300_SCSI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HP98265AState),
    .class_init = hp98265a_class_init,
};

static void hp98265a_register_types(void)
{
    type_register_static(&hp98265a_info);
}

type_init(hp98265a_register_types)
