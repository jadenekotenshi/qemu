/*
 * QLogic ISP1000 fast/wide SCSI on an SBus card, as in Sun's SBus Fast/Wide
 * SCSI adapters (SWIS/S, single ended, and DWIS/S, differential).
 *
 * The chip has a RISC processor that runs firmware the driver loads. This
 * takes the firmware, checks its checksum and then does itself what it does:
 * mailbox commands, a ring with requests and a ring with responses.
 *
 *   -device sun-isp-sbus,id=fw
 *   -device scsi-hd,bus=fw.0,scsi-id=1,drive=...
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "hw/core/qdev-properties.h"
#include "hw/sbus/sbus_card.h"
#include "hw/scsi/scsi.h"
#include "migration/vmstate.h"
#include "scsi/constants.h"
#include "system/dma.h"
#include "trace.h"

#define TYPE_SUN_ISP "sun-isp-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunISPState, SUN_ISP)

#define ISP_REGS_OFF        0x10000
#define ISP_REGS_SIZE       0x450
#define ISP_LEVEL           3
#define ISP_TARGETS         16
#define ISP_LUNS            32
#define ISP_ENTRY           64
#define ISP_MAX_ACTIVE      256
#define ISP_RAM_WORDS       0x10000

/* registers, all 16 bits */
#define BIU_ID_LO           0x000
#define BIU_ID_HI           0x002
#define BIU_CONF0           0x004
#define BIU_ICR             0x008
#define   ICR_RISC_INT        0x0004
#define   ICR_ENABLE          0x0002
#define   ICR_SOFT_RESET      0x0001
#define BIU_ISR             0x00a
#define   ISR_RISC_INT        0x0004
#define   ISR_PENDING         0x0002
#define BIU_SEMA            0x00c
#define   SEMA_LOCK           0x0001
#define MBOX0               0x080
#define MBOX4               0x088
#define MBOX5               0x08a
#define SXP_PINS_DIFF       0x276
#define   PINS_DIFF_MODE      0x0100
#define HCCR                0x440
#define   HCCR_HOST_INT       0x0080
#define   HCCR_PAUSED         0x0020
#define   HCCR_CMD_RESET      0x1
#define   HCCR_CMD_PAUSE      0x2
#define   HCCR_CMD_RELEASE    0x3
#define   HCCR_CMD_SET_HOST   0x5
#define   HCCR_CMD_CLEAR_HOST 0x6
#define   HCCR_CMD_CLEAR_RISC 0x7

/* mailbox commands */
#define MBC_NOP             0x00
#define MBC_LOAD_RAM        0x01
#define MBC_EXECUTE         0x02
#define MBC_DUMP_RAM        0x03
#define MBC_WRITE_WORD      0x04
#define MBC_READ_WORD       0x05
#define MBC_REG_TEST        0x06
#define MBC_CHECKSUM        0x07
#define MBC_ABOUT           0x08
#define MBC_CHECK_FW        0x0e
#define MBC_INIT_REQ        0x10
#define MBC_INIT_RSP        0x11
#define MBC_WAKE_UP         0x13
#define MBC_STOP_FW         0x14
#define MBC_ABORT           0x15
#define MBC_ABORT_DEVICE    0x16
#define MBC_ABORT_TARGET    0x17
#define MBC_BUS_RESET       0x18
#define MBC_STOP_QUEUE      0x19
#define MBC_START_QUEUE     0x1a
#define MBC_STEP_QUEUE      0x1b
#define MBC_ABORT_QUEUE     0x1c
#define MBC_QUEUE_STATUS    0x1d
#define MBC_FW_STATUS       0x1f
#define MBC_GET_FIRST       0x20
#define MBC_GET_TARGET      0x28
#define MBC_GET_QUEUE       0x29
#define MBC_GET_LAST        0x2a
#define MBC_SET_FIRST       0x30
#define MBC_SET_TARGET      0x38
#define MBC_SET_QUEUE       0x39
#define MBC_SET_LAST        0x3a
#define MBC_SET_BDR_DELAY   0x3b
#define MBC_SET_OVERRUN     0x5a

#define MBS_COMPLETE        0x4000
#define MBS_INVALID         0x4001
#define MBS_HOST_ERROR      0x4002
#define MBS_TEST_FAILED     0x4003
#define MBS_ERROR           0x4005

/* the kinds of ring entries */
#define ENTRY_COMMAND       1
#define ENTRY_CONTINUATION  2
#define ENTRY_STATUS        3
#define ENTRY_MARKER        4
#define ENTRY_EXTENDED      5

#define CTL_READ            0x20
#define CTL_WRITE           0x40

#define CS_COMPLETE         0x00
#define CS_INCOMPLETE       0x01
#define CS_DMA_ERROR        0x02
#define CS_RESET            0x04
#define CS_ABORTED          0x05
#define CS_OVERRUN          0x07
#define CS_UNDERRUN         0x15

#define SF_GOT_BUS          0x0100
#define SF_GOT_TARGET       0x0200
#define SF_SENT_CDB         0x0400
#define SF_DATA             0x0800
#define SF_GOT_STATUS       0x1000
#define SF_GOT_SENSE        0x2000

#define TARGET_ARQ          0x0400      /* request sense by itself */

typedef struct ISPSegment {
    uint32_t addr;
    uint32_t len;
} ISPSegment;

typedef struct ISPRequest {
    SCSIRequest *req;
    uint32_t handle;
    uint8_t sysdef;             /* the driver's, goes back to it */
    uint8_t target;
    uint8_t lun;
    unsigned nseg;
    ISPSegment *seg;
    uint32_t total;             /* of all segments */
    uint32_t done;
    unsigned cur;               /* where the next byte goes */
    uint32_t cur_off;
    bool dma_error;
    QTAILQ_ENTRY(ISPRequest) next;
} ISPRequest;

typedef struct ISPStatus {
    uint8_t entry[ISP_ENTRY];
    QSIMPLEQ_ENTRY(ISPStatus) next;
} ISPStatus;

typedef struct ISPRing {
    uint32_t addr;
    uint16_t len;               /* 0: the driver has not made it */
    uint16_t in;
    uint16_t out;
} ISPRing;

struct SunISPState {
    SBusCard parent_obj;

    SCSIBus bus;
    MemoryRegion regs_mr;
    QEMUBH *bh;
    bool differential;

    uint16_t regs[ISP_REGS_SIZE / 2];
    uint16_t mb_in[8];
    uint16_t mb_out[8];
    uint16_t icr;
    bool sema;
    bool risc_int;
    bool host_int;
    bool paused;
    uint16_t *ram;

    uint16_t param[MBC_GET_LAST - MBC_GET_FIRST + 1][3];
    uint16_t target[ISP_TARGETS][2];
    uint16_t queue[ISP_TARGETS][ISP_LUNS][2];

    ISPRing req;
    ISPRing rsp;
    uint16_t rsp_seen;          /* the "in" the driver has read last */
    uint16_t rsp_raised;        /* the "in" when the interrupt came up */
    unsigned active;
    uint16_t cancel_status;
    QTAILQ_HEAD(, ISPRequest) requests;
    QSIMPLEQ_HEAD(, ISPStatus) pending;     /* no room in the ring yet */
};

static void isp_update_irq(SunISPState *s)
{
    sbus_card_set_irq(SBUS_CARD(s), 0, ISP_LEVEL,
                      s->risc_int && (s->icr & ICR_ENABLE) &&
                      (s->icr & ICR_RISC_INT));
}

static void isp_raise(SunISPState *s)
{
    if (!s->risc_int) {
        s->rsp_raised = s->rsp.in;
    }
    s->risc_int = true;
    isp_update_irq(s);
}

static bool isp_dma(SunISPState *s, uint32_t addr, void *buf, uint32_t len,
                    DMADirection dir)
{
    if (dma_memory_rw(&SBUS_CARD(s)->dma_as, addr, buf, len, dir,
                      MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "sun-isp: DMA error, %u bytes at "
                      "0x%08x\n", len, addr);
        return false;
    }
    return true;
}

/* put the responses that wait into the ring, as far as there is room */
static void isp_flush_pending(SunISPState *s)
{
    bool any = false;
    ISPStatus *st;

    while (s->rsp.len && (st = QSIMPLEQ_FIRST(&s->pending))) {
        uint16_t next = (s->rsp.in + 1) % s->rsp.len;

        if (next == s->rsp.out) {
            break;
        }
        isp_dma(s, s->rsp.addr + s->rsp.in * ISP_ENTRY, st->entry, ISP_ENTRY,
                DMA_DIRECTION_FROM_DEVICE);
        s->rsp.in = next;
        s->mb_out[5] = next;
        any = true;
        QSIMPLEQ_REMOVE_HEAD(&s->pending, next);
        g_free(st);
    }
    if (any) {
        isp_raise(s);
    }
}

static void isp_drop_pending(SunISPState *s)
{
    ISPStatus *st;

    while ((st = QSIMPLEQ_FIRST(&s->pending))) {
        QSIMPLEQ_REMOVE_HEAD(&s->pending, next);
        g_free(st);
    }
}

static void isp_respond(SunISPState *s, const ISPRequest *r,
                        uint16_t completion, uint16_t state, uint8_t status,
                        uint32_t residual, const uint8_t *sense,
                        unsigned sense_len)
{
    ISPStatus *st = g_new0(ISPStatus, 1);
    uint8_t *e = st->entry;

    trace_sun_isp_response(r->handle, completion, status, residual);
    e[0] = 1;
    e[1] = ENTRY_STATUS;
    e[3] = r->sysdef;
    stl_be_p(e + 4, r->handle);
    stw_be_p(e + 8, status);
    stw_be_p(e + 10, completion);
    stw_be_p(e + 12, state);
    stw_be_p(e + 18, sense_len);
    stl_be_p(e + 20, residual);
    memcpy(e + 32, sense, MIN(sense_len, 32));
    QSIMPLEQ_INSERT_TAIL(&s->pending, st, next);
    isp_flush_pending(s);
}

static void isp_request_free(SunISPState *s, ISPRequest *r)
{
    QTAILQ_REMOVE(&s->requests, r, next);
    s->active--;
    g_free(r->seg);
    g_free(r);
    /* the ring may have been waiting for this one */
    qemu_bh_schedule(s->bh);
}

static void isp_transfer_data(SCSIRequest *req, uint32_t len)
{
    ISPRequest *r = req->hba_private;
    SunISPState *s = container_of(req->bus, SunISPState, bus);
    uint8_t *buf = scsi_req_get_buf(req);
    DMADirection dir = req->cmd.mode == SCSI_XFER_TO_DEV ?
                       DMA_DIRECTION_TO_DEVICE : DMA_DIRECTION_FROM_DEVICE;

    r->done += len;
    while (len && r->cur < r->nseg) {
        ISPSegment *seg = &r->seg[r->cur];
        uint32_t n = MIN(len, seg->len - r->cur_off);

        if (n && !isp_dma(s, seg->addr + r->cur_off, buf, n, dir)) {
            r->dma_error = true;
        }
        buf += n;
        len -= n;
        r->cur_off += n;
        if (r->cur_off == seg->len) {
            r->cur++;
            r->cur_off = 0;
        }
    }
    if (len && dir == DMA_DIRECTION_TO_DEVICE) {
        memset(buf, 0, len);    /* the device wants more than there is */
    }
    scsi_req_continue(req);
}

static void isp_command_complete(SCSIRequest *req, size_t resid)
{
    ISPRequest *r = req->hba_private;
    SunISPState *s = container_of(req->bus, SunISPState, bus);
    uint16_t state = SF_GOT_BUS | SF_GOT_TARGET | SF_SENT_CDB | SF_GOT_STATUS;
    uint16_t completion = CS_COMPLETE;
    uint32_t moved = r->done > resid ? r->done - resid : 0;
    uint32_t left = r->total > moved ? r->total - moved : 0;
    uint8_t sense[32] = { 0 };
    int sense_len = 0;

    if (moved) {
        state |= SF_DATA;
    }
    if (req->status == CHECK_CONDITION &&
        (s->target[r->target][0] & TARGET_ARQ)) {
        sense_len = scsi_req_get_sense(req, sense, sizeof(sense));
        state |= SF_GOT_SENSE;
    } else if (r->dma_error) {
        completion = CS_DMA_ERROR;
    } else if (moved > r->total) {
        completion = CS_OVERRUN;
    } else if (left) {
        completion = CS_UNDERRUN;
    }
    isp_respond(s, r, completion, state, req->status, left, sense,
                sense_len);
    req->hba_private = NULL;
    isp_request_free(s, r);
    scsi_req_unref(req);
}

static void isp_request_cancelled(SCSIRequest *req)
{
    ISPRequest *r = req->hba_private;
    SunISPState *s = container_of(req->bus, SunISPState, bus);
    static const uint8_t none[32];

    if (r) {
        isp_respond(s, r, s->cancel_status,
                    SF_GOT_BUS | SF_GOT_TARGET | SF_SENT_CDB, 0, r->total,
                    none, 0);
        req->hba_private = NULL;
        isp_request_free(s, r);
        scsi_req_unref(req);
    }
}

static const SCSIBusInfo isp_scsi_info = {
    .tcq = true,
    .max_target = ISP_TARGETS - 1,
    .max_lun = ISP_LUNS - 1,

    .transfer_data = isp_transfer_data,
    .complete = isp_command_complete,
    .cancel = isp_request_cancelled,
};

static void isp_ring_entry(SunISPState *s, unsigned n, uint8_t *entry)
{
    uint16_t idx = (s->req.out + n) % s->req.len;

    memset(entry, 0, ISP_ENTRY);
    isp_dma(s, s->req.addr + idx * ISP_ENTRY, entry, ISP_ENTRY,
            DMA_DIRECTION_TO_DEVICE);
}

static void isp_start_command(SunISPState *s, const uint8_t *e, unsigned count)
{
    bool extended = e[1] == ENTRY_EXTENDED;
    unsigned max_cdb = extended ? 44 : 12;
    unsigned cdb_len = MIN(lduw_be_p(e + 10), max_cdb);
    /* the segments only count if the command says that it moves data */
    unsigned nseg = lduw_be_p(e + 12) & (CTL_READ | CTL_WRITE) ?
                    lduw_be_p(e + 18) : 0;
    uint8_t cdb[44], cont[ISP_ENTRY];
    ISPRequest *r;
    SCSIDevice *dev;
    static const uint8_t none[32];
    int32_t len;

    r = g_new0(ISPRequest, 1);
    r->sysdef = e[3];
    r->handle = ldl_be_p(e + 4);
    r->target = e[8] & (ISP_TARGETS - 1);
    r->lun = e[9] & (ISP_LUNS - 1);
    memcpy(cdb, e + 20, max_cdb);

    /* four segments with the command, seven in each continuation */
    r->seg = g_new0(ISPSegment, 4 + 7 * count);
    for (unsigned i = 0; !extended && i < 4 && r->nseg < nseg; i++) {
        r->seg[r->nseg].addr = ldl_be_p(e + 32 + i * 8);
        r->seg[r->nseg++].len = ldl_be_p(e + 36 + i * 8);
    }
    for (unsigned n = 1; n < count && r->nseg < nseg; n++) {
        isp_ring_entry(s, n, cont);
        for (unsigned i = 0; i < 7 && r->nseg < nseg; i++) {
            r->seg[r->nseg].addr = ldl_be_p(cont + 8 + i * 8);
            r->seg[r->nseg++].len = ldl_be_p(cont + 12 + i * 8);
        }
    }
    for (unsigned i = 0; i < r->nseg; i++) {
        r->total += r->seg[i].len;
    }
    trace_sun_isp_command(r->handle, r->target, r->lun, cdb[0], r->total);

    dev = cdb_len ? scsi_device_find(&s->bus, 0, r->target, r->lun) : NULL;
    if (!dev) {
        isp_respond(s, r, CS_INCOMPLETE, SF_GOT_BUS, 0, r->total,
                    none, 0);
        g_free(r->seg);
        g_free(r);
        return;
    }
    QTAILQ_INSERT_TAIL(&s->requests, r, next);
    s->active++;
    r->req = scsi_req_new(dev, r->handle, r->lun, cdb, cdb_len, r);
    len = scsi_req_enqueue(r->req);
    if (len) {
        scsi_req_continue(r->req);
    }
}

static void isp_run_requests(void *opaque)
{
    SunISPState *s = opaque;
    uint8_t entry[ISP_ENTRY];

    while (s->req.len && !s->paused && s->req.out != s->req.in &&
           s->active < ISP_MAX_ACTIVE) {
        unsigned avail = (s->req.in + s->req.len - s->req.out) % s->req.len;
        unsigned count;

        isp_ring_entry(s, 0, entry);
        count = MIN(MAX(entry[0], 1), avail);
        switch (entry[1]) {
        case ENTRY_COMMAND:
        case ENTRY_EXTENDED:
            isp_start_command(s, entry, count);
            break;
        case ENTRY_MARKER:
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "sun-isp: request entry type %u\n",
                          entry[1]);
            break;
        }
        /* a reset can come out of the command */
        if (s->req.len) {
            s->req.out = (s->req.out + count) % s->req.len;
            s->mb_out[4] = s->req.out;
        }
    }
}

/* cancel what TARGET (-1: all) and LUN (-1: all) have, or one HANDLE */
static bool isp_cancel(SunISPState *s, int target, int lun, bool by_handle,
                       uint32_t handle, uint16_t status)
{
    ISPRequest *r, *next;
    bool any = false;

    s->cancel_status = status;
    QTAILQ_FOREACH_SAFE(r, &s->requests, next, next) {
        if ((target < 0 || r->target == target) &&
            (lun < 0 || r->lun == lun) &&
            (!by_handle || r->handle == handle)) {
            any = true;
            scsi_req_cancel(r->req);
        }
    }
    return any;
}

static void isp_stop(SunISPState *s)
{
    s->req.len = 0;
    s->rsp.len = 0;
    isp_cancel(s, -1, -1, false, 0, CS_RESET);
    isp_drop_pending(s);
}

static uint16_t isp_checksum(SunISPState *s, uint16_t addr)
{
    uint16_t len = s->ram[(uint16_t)(addr + 3)];
    uint16_t sum = 0;

    for (unsigned i = 0; i < len; i++) {
        sum += s->ram[(uint16_t)(addr + i)];
    }
    return sum;
}

static uint16_t isp_load_dump(SunISPState *s, bool dump)
{
    uint16_t addr = s->mb_in[1];
    uint32_t dma = (uint32_t)s->mb_in[2] << 16 | s->mb_in[3];

    for (unsigned i = 0; i < s->mb_in[4]; i++) {
        uint16_t *word = &s->ram[(uint16_t)(addr + i)];
        uint8_t b[2];

        stw_be_p(b, *word);
        if (!isp_dma(s, dma + i * 2, b, 2, dump ? DMA_DIRECTION_FROM_DEVICE
                                                : DMA_DIRECTION_TO_DEVICE)) {
            return MBS_HOST_ERROR;
        }
        *word = lduw_be_p(b);
    }
    return MBS_COMPLETE;
}

static void isp_mailbox_command(SunISPState *s)
{
    const uint16_t *in = s->mb_in;
    uint16_t *out = s->mb_out;
    uint16_t cmd = in[0], status = MBS_COMPLETE;
    unsigned target = (in[1] >> 8) & (ISP_TARGETS - 1);
    unsigned lun = in[1] & (ISP_LUNS - 1);

    out[1] = in[1];
    out[2] = in[2];
    out[3] = in[3];
    switch (cmd) {
    case MBC_NOP:
    case MBC_WAKE_UP:
        break;
    case MBC_LOAD_RAM:
    case MBC_DUMP_RAM:
        status = isp_load_dump(s, cmd == MBC_DUMP_RAM);
        break;
    case MBC_EXECUTE:
    case MBC_STOP_FW:
        isp_stop(s);
        break;
    case MBC_WRITE_WORD:
        s->ram[in[1]] = in[2];
        break;
    case MBC_READ_WORD:
        out[2] = s->ram[in[1]];
        break;
    case MBC_REG_TEST:
        out[4] = in[4];
        out[5] = in[5];
        break;
    case MBC_CHECKSUM:
    case MBC_CHECK_FW:
        out[1] = isp_checksum(s, in[1]);
        status = out[1] ? MBS_TEST_FAILED : MBS_COMPLETE;
        break;
    case MBC_ABOUT:
        out[1] = 1;
        out[2] = 37;
        out[3] = 0;
        break;
    case MBC_INIT_REQ:
        s->req.addr = (uint32_t)in[2] << 16 | in[3];
        s->req.len = in[1];
        s->req.in = s->req.out = in[1] ? in[4] % in[1] : 0;
        out[4] = s->req.out;
        break;
    case MBC_INIT_RSP:
        s->rsp.addr = (uint32_t)in[2] << 16 | in[3];
        s->rsp.len = in[1];
        s->rsp.in = s->rsp.out = in[1] ? in[5] % in[1] : 0;
        out[5] = s->rsp.in;
        s->rsp_seen = s->rsp.in;
        break;
    case MBC_ABORT:
        if (!isp_cancel(s, target, lun, true, (uint32_t)in[2] << 16 | in[3],
                        CS_ABORTED)) {
            status = MBS_ERROR;
        }
        break;
    case MBC_ABORT_DEVICE:
    case MBC_ABORT_QUEUE:
        isp_cancel(s, target, lun, false, 0, CS_ABORTED);
        break;
    case MBC_ABORT_TARGET:
        isp_cancel(s, target, -1, false, 0, CS_ABORTED);
        break;
    case MBC_BUS_RESET:
        s->cancel_status = CS_RESET;
        bus_cold_reset(BUS(&s->bus));
        break;
    case MBC_STOP_QUEUE:
    case MBC_START_QUEUE:
    case MBC_STEP_QUEUE:
    case MBC_SET_BDR_DELAY:
    case MBC_SET_OVERRUN:
        break;
    case MBC_QUEUE_STATUS:
        out[2] = 0;
        out[3] = 0;
        break;
    case MBC_FW_STATUS:
        out[1] = ISP_MAX_ACTIVE;
        out[2] = ISP_MAX_ACTIVE;
        break;
    case MBC_GET_TARGET:
        out[2] = s->target[target][0];
        out[3] = s->target[target][1];
        break;
    case MBC_SET_TARGET:
        s->target[target][0] = in[2];
        s->target[target][1] = in[3];
        break;
    case MBC_GET_QUEUE:
        out[2] = s->queue[target][lun][0];
        out[3] = s->queue[target][lun][1];
        break;
    case MBC_SET_QUEUE:
        s->queue[target][lun][0] = in[2];
        s->queue[target][lun][1] = in[3];
        break;
    default:
        if (cmd >= MBC_GET_FIRST && cmd <= MBC_GET_LAST) {
            memcpy(&out[1], s->param[cmd - MBC_GET_FIRST],
                   sizeof(s->param[0]));
        } else if (cmd >= MBC_SET_FIRST && cmd <= MBC_SET_LAST) {
            memcpy(s->param[cmd - MBC_SET_FIRST], &in[1],
                   sizeof(s->param[0]));
        } else {
            qemu_log_mask(LOG_UNIMP, "sun-isp: mailbox command 0x%x\n", cmd);
            status = MBS_INVALID;
        }
        break;
    }
    trace_sun_isp_mailbox(cmd, in[1], in[2], in[3], status);
    out[0] = status;
    s->sema = true;
    isp_raise(s);
}

static void isp_chip_reset(SunISPState *s)
{
    isp_stop(s);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->mb_in, 0, sizeof(s->mb_in));
    memset(s->mb_out, 0, sizeof(s->mb_out));
    /* what the ROM leaves there: "ISP   " */
    s->mb_out[1] = 0x4953;
    s->mb_out[2] = 0x5020;
    s->mb_out[3] = 0x2020;
    memset(s->param, 0, sizeof(s->param));
    s->param[0][0] = 7;         /* initiator ID */
    for (int i = 0; i < ISP_TARGETS; i++) {
        s->target[i][0] = 0xe400;
        s->target[i][1] = 0;
        for (int j = 0; j < ISP_LUNS; j++) {
            s->queue[i][j][0] = 64;
            s->queue[i][j][1] = 16;
        }
    }
    s->icr = 0;
    s->sema = false;
    s->risc_int = false;
    s->host_int = false;
    s->paused = false;
    isp_update_irq(s);
}

static uint64_t isp_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunISPState *s = opaque;
    uint16_t val = s->regs[addr / 2];

    switch (addr) {
    case BIU_ID_LO:
        val = 0x1077;
        break;
    case BIU_ID_HI:
        val = 0x1000;
        break;
    case BIU_CONF0:
        val = 1;                /* the first revision */
        break;
    case BIU_ICR:
        val = s->icr;
        break;
    case BIU_ISR:
        val = s->risc_int ? ISR_RISC_INT | ISR_PENDING : 0;
        break;
    case BIU_SEMA:
        val = s->sema ? SEMA_LOCK : 0;
        break;
    case MBOX0 ... MBOX0 + 0xe:
        val = s->mb_out[(addr - MBOX0) / 2];
        if (addr == MBOX5) {
            s->rsp_seen = val;
        }
        break;
    case SXP_PINS_DIFF:
        val = s->differential ? PINS_DIFF_MODE : 0;
        break;
    case HCCR:
        val = (s->host_int ? HCCR_HOST_INT : 0) |
              (s->paused ? HCCR_PAUSED : 0);
        break;
    }
    trace_sun_isp_read(addr, val);
    return val;
}

static void isp_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    SunISPState *s = opaque;

    trace_sun_isp_write(addr, val);
    switch (addr) {
    case BIU_ICR:
        if (val & ICR_SOFT_RESET) {
            isp_chip_reset(s);
        }
        s->icr = val & ~ICR_SOFT_RESET;
        isp_update_irq(s);
        return;
    case BIU_SEMA:
        s->sema = val & SEMA_LOCK;
        return;
    case MBOX0 ... MBOX0 + 0xe:
        s->mb_in[(addr - MBOX0) / 2] = val;
        if (addr == MBOX4 && s->req.len) {
            s->req.in = val % s->req.len;
            qemu_bh_schedule(s->bh);
        } else if (addr == MBOX5 && s->rsp.len) {
            s->rsp.out = val % s->rsp.len;
            isp_flush_pending(s);
        }
        return;
    case HCCR:
        switch ((val >> 12) & 0xf) {
        case HCCR_CMD_RESET:
            isp_stop(s);
            s->mb_out[0] = 0;
            s->host_int = false;
            s->risc_int = false;
            isp_update_irq(s);
            break;
        case HCCR_CMD_PAUSE:
            s->paused = true;
            break;
        case HCCR_CMD_RELEASE:
            s->paused = false;
            qemu_bh_schedule(s->bh);
            break;
        case HCCR_CMD_SET_HOST:
            isp_mailbox_command(s);
            break;
        case HCCR_CMD_CLEAR_HOST:
            s->host_int = false;
            break;
        case HCCR_CMD_CLEAR_RISC:
            /*
             * A response that came after the interrupt, and that the driver
             * has not seen, must not lose its own interrupt.
             */
            s->risc_int = s->rsp.len && s->rsp.in != s->rsp_seen &&
                          s->rsp.in != s->rsp_raised;
            isp_update_irq(s);
            break;
        }
        return;
    }
    s->regs[addr / 2] = val;
}

static const MemoryRegionOps isp_regs_ops = {
    .read = isp_regs_read,
    .write = isp_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void sun_isp_realize(SBusCard *card, Error **errp)
{
    SunISPState *s = SUN_ISP(card);
    static const uint32_t regs[1][2] = { { ISP_REGS_OFF, ISP_REGS_SIZE } };

    s->ram = g_new0(uint16_t, ISP_RAM_WORDS);
    s->bh = qemu_bh_new_guarded(isp_run_requests, s,
                                &DEVICE(card)->mem_reentrancy_guard);
    memory_region_init_io(&s->regs_mr, OBJECT(card), &isp_regs_ops, s,
                          "sun-isp.regs", ISP_REGS_SIZE);
    memory_region_add_subregion(&card->slot_mr, ISP_REGS_OFF, &s->regs_mr);
    scsi_bus_init(&s->bus, sizeof(s->bus), DEVICE(card), &isp_scsi_info);

    sbus_fcode_name(card, "SUNW,isp");
    sbus_fcode_str(card, "device_type", "scsi");
    sbus_fcode_str(card, "model", "QLGC,ISP1000");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, ISP_LEVEL);
    sbus_fcode_int(card, "clock-frequency", 40000000);
    sbus_fcode_int(card, "burst-sizes", 0x3f);
    sbus_fcode_int(card, "scsi-initiator-id", 7);
    if (s->differential) {
        sbus_fcode_flag(card, "differential");
    }
}

static void sun_isp_instance_init(Object *obj)
{
    SunISPState *s = SUN_ISP(obj);

    QTAILQ_INIT(&s->requests);
    QSIMPLEQ_INIT(&s->pending);
}

static void sun_isp_reset(DeviceState *dev)
{
    isp_chip_reset(SUN_ISP(dev));
}

static const Property sun_isp_properties[] = {
    DEFINE_PROP_BOOL("differential", SunISPState, differential, false),
};

static const VMStateDescription vmstate_sun_isp = {
    .name = TYPE_SUN_ISP,
    .unmigratable = 1,
};

static void sun_isp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_isp_realize;
    dc->vmsd = &vmstate_sun_isp;
    device_class_set_legacy_reset(dc, sun_isp_reset);
    device_class_set_props(dc, sun_isp_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    dc->desc = "SBus fast/wide SCSI (QLogic ISP1000)";
}

static const TypeInfo sun_isp_types[] = {
    {
        .name          = TYPE_SUN_ISP,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunISPState),
        .instance_init = sun_isp_instance_init,
        .class_init    = sun_isp_class_init,
    },
};

DEFINE_TYPES(sun_isp_types)
