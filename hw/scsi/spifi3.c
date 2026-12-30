/*
 * HP 1TV3-0302 "SPIFI3" SCSI controller, as in the Sony NEWS workstations
 *
 * The chip goes through the phases of a command by itself as far as the
 * driver has prepared them, and asks the driver when it does not know how
 * to go on. This is a model of what the driver sees, as the initiator:
 *
 *   - it writes the target to SELECT. The chip sends the messages from the
 *     command buffer and asks for the command (or: the selection timed out);
 *   - it writes the command to the same buffer and "command out" to PR_CMD.
 *     Or the command was there from the start, with its own bit in CMLEN and
 *     the message in IDENTIFY: then the chip sends both;
 *   - when the target has data, the chip asks what to do, or gets on with it
 *     if AUTO_DATA names the target;
 *   - it sets up the DMA and the count and starts "data in" or "data out".
 *     If the target has more than that, the chip asks again, and the driver
 *     lets it pad;
 *   - the chip gets the status by itself if the target's bit in AUTO_STAT is
 *     on, and turns the bit off. Then the command is complete.
 *
 * Targets do not disconnect. Not modelled: tags, the target's role,
 * synchronous transfers (a target ignores the driver's message about them),
 * and the byte transfers through the FIFO.
 *
 * The registers are from NetBSD's newsmips and MAME's spifi3.cpp, which is
 * Copyright (c) Brice Onken and Tsubai Masanari, BSD-3-Clause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/news_apbus.h"
#include "hw/scsi/spifi3.h"
#include "migration/vmstate.h"
#include "scsi/constants.h"
#include "trace.h"

enum {
    R_SP_STAT = 0, R_CMLEN = 1, R_CMDPAGE = 2, R_CNT_HI = 3, R_CNT_MID = 4,
    R_CNT_LOW = 5, R_SVP_HI = 6, R_SVP_MID = 7, R_SVP_LOW = 8, R_INTR = 9,
    R_INTMASK = 10, R_PR_CTRL = 11, R_PR_STAT = 12, R_INIT_STAT = 13,
    R_FIFO_CTRL = 14, R_FIFO_DATA = 15, R_CONFIG = 16, R_DATA_XFER = 17,
    R_AUTO_CMD = 18, R_AUTO_STAT = 19, R_RESELECT = 20, R_SELECT = 21,
    R_PR_CMD = 22, R_AUX_CTRL = 23, R_AUTO_DATA = 24, R_LOOP_CTRL = 25,
    R_LOOP_DATA = 26, R_IDENTIFY = 27, R_COMPLETE = 28, R_SCSI_STATUS = 29,
    R_DATA = 30, R_INT_COND = 31, R_FAST_WIDE = 32, R_EXT_CTRL = 33,
    R_EXT_STAT = 34,
};

/* SP_STAT: the state in the high half, 8 if it waits for the driver */
#define SP_ASKS         0x08

#define CMLEN_LEN       0x0f
#define CMLEN_AUTO_MSG  0x40
#define CMLEN_AUTO_CMD  0x80

#define INTR_ASK        0x01    /* BSRQ: the target's REQ waits for you */
#define INTR_TIMEOUT    0x08
#define INTR_COMPLETE   0x80

#define SEL_START       0x08
#define SEL_TARGET(v)   extract32(v, 4, 3)

/* PR_CMD */
#define PC_CODE         0x07
#define PC_NO_JUMP      0x80
enum {
    PC_DATA_OUT, PC_DATA_IN, PC_COMMAND, PC_STATUS, PC_PAD, PC_NEXT_IN,
    PC_MSG_OUT, PC_MSG_IN,
};

#define CONFIG_ID       0x07

#define AUX_SETRST      0x20    /* reset the bus */
#define AUX_CRST        0x40    /* and the chip */

#define ADATA_ID        0x07
#define ADATA_IN        0x40
#define ADATA_ON        0x80

#define FIFO_EMPTY      0x08    /* eight free slots */

/* INT_COND: why it asks */
#define IC_DATA_OFF     0x02    /* no automatic data */
#define IC_MSG_OFF      0x06
#define IC_COMMAND_OFF  0x0a
#define IC_STATUS_OFF   0x0e
#define IC_PHASE_ZERO   0x80    /* other phase than expected, count is 0 */
#define IC_PHASE        0x81    /* and is not */

enum { PH_FREE, PH_MSG_OUT, PH_COMMAND, PH_DATA_OUT, PH_DATA_IN, PH_STATUS };

/* the phases in SP_STAT, and the bus lines for them in PR_STAT */
static const struct {
    uint8_t state, lines;
} spifi_phase[] = {
    [PH_FREE] = { 0x0, 0x00 },
    [PH_MSG_OUT] = { 0x4, 0x30 },
    [PH_COMMAND] = { 0x5, 0x10 },
    [PH_DATA_OUT] = { 0xe, 0x00 },
    [PH_DATA_IN] = { 0xf, 0x08 },
    [PH_STATUS] = { 0xc, 0x18 },
};

enum { XFER_NONE, XFER_DMA, XFER_PAD };

/* in a command buffer after the command */
#define CMBUF_STATUS    15

static void spifi_update_irq(SPIFI3State *s)
{
    qemu_set_irq(s->irq, !!(s->regs[R_INTR] & ~s->regs[R_INTMASK]));
}

static void spifi_raise(SPIFI3State *s, uint8_t intr)
{
    s->regs[R_INTR] |= intr;
    trace_spifi3_intr(intr, s->regs[R_SP_STAT], s->regs[R_INT_COND]);
    spifi_update_irq(s);
}

static void spifi_enter(SPIFI3State *s, int phase)
{
    s->phase = phase;
    s->regs[R_SP_STAT] = spifi_phase[phase].state << 4;
    s->regs[R_PR_STAT] = spifi_phase[phase].lines;
}

static void spifi_ask(SPIFI3State *s, uint8_t cond)
{
    s->regs[R_SP_STAT] |= SP_ASKS;
    s->regs[R_INT_COND] = cond;
    spifi_raise(s, INTR_ASK);
}

static void spifi_get_count(SPIFI3State *s)
{
    s->count = s->regs[R_CNT_HI] << 16 | s->regs[R_CNT_MID] << 8 |
               s->regs[R_CNT_LOW];
}

static void spifi_put_count(SPIFI3State *s)
{
    s->regs[R_CNT_HI] = s->regs[R_SVP_HI] = s->count >> 16;
    s->regs[R_CNT_MID] = s->regs[R_SVP_MID] = s->count >> 8;
    s->regs[R_CNT_LOW] = s->regs[R_SVP_LOW] = s->count;
}

/* ---- the target -------------------------------------------------------- */

static void spifi_drop(SPIFI3State *s)
{
    if (s->req) {
        SCSIRequest *req = s->req;

        s->req = NULL;
        scsi_req_cancel(req);
        scsi_req_unref(req);
    }
    s->buf = NULL;
    s->buf_len = s->buf_pos = 0;
    s->xfer = XFER_NONE;
    spifi_enter(s, PH_FREE);
}

/* The status and "command complete" have come, and the target has gone */
static void spifi_finish(SPIFI3State *s)
{
    trace_spifi3_complete(s->target, s->status, s->count);
    s->cmbuf[s->target][CMBUF_STATUS] = s->status;
    s->cmbuf[s->regs[R_CONFIG] & CONFIG_ID][0] = 0;
    s->regs[R_AUTO_STAT] &= ~(1 << s->target);
    s->regs[R_INIT_STAT] = s->target;
    spifi_enter(s, PH_FREE);
    spifi_raise(s, INTR_COMPLETE);
}

/* Move the data that the target has, or takes, as far as the DMA goes */
static void spifi_run(SPIFI3State *s)
{
    if (s->running) {
        return;
    }
    s->running = true;
    while (s->xfer != XFER_NONE && s->buf_pos < s->buf_len) {
        bool in = s->phase == PH_DATA_IN;
        int n = s->buf_len - s->buf_pos;

        if (s->xfer == XFER_PAD) {
            if (!in) {
                memset(s->buf + s->buf_pos, 0, n);
            }
        } else {
            if (!s->count) {
                s->xfer = XFER_NONE;
                spifi_ask(s, IC_PHASE_ZERO);
                break;
            }
            n = s->dma ? s->dma(s->dma_opaque, s->buf + s->buf_pos,
                                MIN(n, s->count), in) : 0;
            if (n <= 0) {
                break;
            }
            s->count -= n;
            spifi_put_count(s);
        }
        s->buf_pos += n;
        if (s->buf_pos == s->buf_len) {
            s->buf_pos = s->buf_len = 0;
            scsi_req_continue(s->req);
        }
    }
    s->running = false;
}

static void spifi_transfer_data(SCSIRequest *req, uint32_t len)
{
    SPIFI3State *s = req->hba_private;
    bool first = s->phase == PH_COMMAND;
    bool in = req->cmd.mode != SCSI_XFER_TO_DEV;
    uint8_t adata = s->regs[R_AUTO_DATA];

    if (req != s->req) {
        return;
    }
    s->buf = scsi_req_get_buf(req);
    s->buf_len = len;
    s->buf_pos = 0;
    if (first) {
        spifi_enter(s, in ? PH_DATA_IN : PH_DATA_OUT);
        if ((adata & ADATA_ON) && (adata & ADATA_ID) == s->target &&
            !!(adata & ADATA_IN) == in) {
            spifi_get_count(s);
            s->xfer = XFER_DMA;
        } else {
            spifi_ask(s, IC_DATA_OFF);
        }
    }
    spifi_run(s);
}

static void spifi_command_complete(SCSIRequest *req, size_t resid)
{
    SPIFI3State *s = req->hba_private;

    if (req != s->req) {
        return;
    }
    s->status = req->status;
    s->req = NULL;
    s->buf = NULL;
    s->buf_len = s->buf_pos = 0;
    s->xfer = XFER_NONE;
    scsi_req_unref(req);
    spifi_enter(s, PH_STATUS);
    if (s->regs[R_AUTO_STAT] & (1 << s->target)) {
        spifi_finish(s);
    } else {
        spifi_ask(s, IC_STATUS_OFF);
    }
}

static void spifi_request_cancelled(SCSIRequest *req)
{
    SPIFI3State *s = req->hba_private;

    if (req == s->req) {
        s->req = NULL;
        s->buf = NULL;
        s->buf_len = s->buf_pos = 0;
        s->xfer = XFER_NONE;
        spifi_enter(s, PH_FREE);
        scsi_req_unref(req);
    }
}

static const struct SCSIBusInfo spifi3_scsi_info = {
    .tcq = false,
    .max_target = 7,
    .max_lun = 7,
    .transfer_data = spifi_transfer_data,
    .complete = spifi_command_complete,
    .cancel = spifi_request_cancelled,
};

/* ---- what the driver starts -------------------------------------------- */

/* The messages after the selection: the first one names the unit */
static void spifi_message_out(SPIFI3State *s)
{
    uint8_t msg = s->cmbuf[s->regs[R_CONFIG] & CONFIG_ID][0];

    if ((s->regs[R_CMLEN] & CMLEN_LEN) && (msg & 0x80)) {
        s->lun = msg & 7;
    }
    spifi_enter(s, PH_COMMAND);
    spifi_ask(s, IC_COMMAND_OFF);
}

static void spifi_command(SPIFI3State *s)
{
    uint8_t *cdb = s->cmbuf[s->regs[R_CONFIG] & CONFIG_ID];
    int len = s->regs[R_CMLEN] & CMLEN_LEN;
    SCSIDevice *dev = scsi_device_find(&s->bus, 0, s->target, s->lun);

    trace_spifi3_command(s->target, s->lun, cdb[0], len);
    if (!dev) {
        /* gone since the selection */
        spifi_drop(s);
        spifi_raise(s, INTR_TIMEOUT);
        return;
    }
    s->regs[R_SP_STAT] &= ~SP_ASKS;
    s->req = scsi_req_new(dev, 0, s->lun, cdb, len, s);
    if (scsi_req_enqueue(s->req)) {
        scsi_req_continue(s->req);
    }
}

static void spifi_select(SPIFI3State *s, uint8_t target)
{
    trace_spifi3_select(target);
    if (s->phase != PH_FREE) {
        qemu_log_mask(LOG_GUEST_ERROR, "spifi3: selection on a busy bus\n");
        return;
    }
    s->target = target;
    s->lun = 0;
    s->regs[R_CMDPAGE] = target;
    s->regs[R_INIT_STAT] = target;
    if (!scsi_device_find(&s->bus, 0, target, 0)) {
        spifi_raise(s, INTR_TIMEOUT);
        return;
    }
    if (s->regs[R_CMLEN] & CMLEN_AUTO_CMD) {
        s->lun = s->regs[R_IDENTIFY] & 7;
        spifi_enter(s, PH_COMMAND);
        spifi_command(s);
        return;
    }
    spifi_enter(s, PH_MSG_OUT);
    if (s->regs[R_CMLEN] & CMLEN_AUTO_MSG) {
        spifi_message_out(s);
    } else {
        spifi_ask(s, IC_MSG_OFF);
    }
}

static void spifi_selected(void *opaque)
{
    SPIFI3State *s = opaque;

    spifi_select(s, SEL_TARGET(s->regs[R_SELECT]));
}

static void spifi_data(SPIFI3State *s, bool in)
{
    if (s->phase != (in ? PH_DATA_IN : PH_DATA_OUT)) {
        spifi_get_count(s);
        spifi_ask(s, s->count ? IC_PHASE : IC_PHASE_ZERO);
        return;
    }
    s->regs[R_SP_STAT] &= ~SP_ASKS;
    spifi_get_count(s);
    s->xfer = XFER_DMA;
    spifi_run(s);
}

static void spifi_pr_cmd(SPIFI3State *s, uint8_t val)
{
    if (val & PC_NO_JUMP) {
        return;                 /* only the bits above the code */
    }
    if (s->phase == PH_FREE) {
        qemu_log_mask(LOG_GUEST_ERROR, "spifi3: PR_CMD 0x%02x on a free bus\n",
                      val);
        return;
    }
    switch (val & PC_CODE) {
    case PC_DATA_OUT:
    case PC_DATA_IN:
        spifi_data(s, (val & PC_CODE) == PC_DATA_IN);
        return;
    case PC_PAD:
        if (s->phase == PH_DATA_IN || s->phase == PH_DATA_OUT) {
            s->regs[R_SP_STAT] &= ~SP_ASKS;
            s->xfer = XFER_PAD;
            spifi_run(s);
            return;
        }
        break;
    case PC_COMMAND:
        if (s->phase == PH_COMMAND && !s->req) {
            spifi_command(s);
            return;
        }
        break;
    case PC_STATUS:
        if (s->phase == PH_STATUS) {
            spifi_finish(s);
            return;
        }
        break;
    case PC_MSG_OUT:
        if (s->phase == PH_MSG_OUT) {
            spifi_message_out(s);
            return;
        }
        break;
    }
    qemu_log_mask(LOG_UNIMP, "spifi3: PR_CMD 0x%02x in phase %d\n", val,
                  s->phase);
}

static void spifi_chip_reset(SPIFI3State *s)
{
    timer_del(s->select_timer);
    spifi_drop(s);
    memset(s->regs, 0, sizeof(s->regs));
    s->count = 0;
    /* what the monitor ROM knows the chip by */
    s->regs[R_SCSI_STATUS] = 1;
}

/* ---- registers --------------------------------------------------------- */

#define CMBUF_OFFSET    0x200

static uint8_t *spifi_cmbuf(SPIFI3State *s, hwaddr addr)
{
    unsigned n = (addr - CMBUF_OFFSET) >> 2;

    return &s->cmbuf[n / SPIFI3_CMBUF][n % SPIFI3_CMBUF];
}

static uint64_t spifi_read(void *opaque, hwaddr addr, unsigned size)
{
    SPIFI3State *s = opaque;
    int reg = addr >> 2;
    uint8_t val = 0;

    if (addr >= CMBUF_OFFSET) {
        val = *spifi_cmbuf(s, addr);
    } else if (reg == R_FIFO_CTRL) {
        val = FIFO_EMPTY;
    } else if (reg < SPIFI3_REGS) {
        val = s->regs[reg];
    }
    trace_spifi3_read(addr, val);
    return news_apbus_lane(val, addr, size);
}

static void spifi_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SPIFI3State *s = opaque;
    int reg = addr >> 2;

    trace_spifi3_write(addr, val);
    if (addr >= CMBUF_OFFSET) {
        *spifi_cmbuf(s, addr) = val;
        return;
    }
    switch (reg) {
    case R_SP_STAT:
    case R_PR_STAT:
    case R_INIT_STAT:
    case R_FIFO_CTRL:
        break;
    case R_INTR:
        s->regs[R_INTR] &= val;
        break;
    case R_AUTO_STAT:
        s->regs[R_AUTO_STAT] |= val;
        break;
    case R_SELECT:
        s->regs[R_SELECT] = val & ~SEL_START;
        if (val & SEL_START) {
            timer_mod(s->select_timer,
                      qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) +
                      s->select_latency_us);
        }
        break;
    case R_PR_CMD:
        s->regs[R_PR_CMD] = val;
        spifi_pr_cmd(s, val);
        break;
    case R_AUX_CTRL:
        if (val & AUX_CRST) {
            spifi_chip_reset(s);
        }
        if ((val & AUX_SETRST) && !(s->regs[R_AUX_CTRL] & AUX_SETRST)) {
            timer_del(s->select_timer);
            spifi_drop(s);
            bus_cold_reset(BUS(&s->bus));
        }
        s->regs[R_AUX_CTRL] = val;
        break;
    default:
        if (reg < SPIFI3_REGS) {
            s->regs[reg] = val;
        }
        break;
    }
    spifi_update_irq(s);
}

static const MemoryRegionOps spifi_ops = {
    .read = spifi_read,
    .write = spifi_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

void spifi3_set_dma(SPIFI3State *s, SPIFI3DMAFunc fn, void *opaque)
{
    s->dma = fn;
    s->dma_opaque = opaque;
}

void spifi3_dma_kick(SPIFI3State *s)
{
    spifi_run(s);
}

static void spifi_reset(DeviceState *dev)
{
    SPIFI3State *s = SPIFI3(dev);

    spifi_chip_reset(s);
    memset(s->cmbuf, 0, sizeof(s->cmbuf));
    spifi_update_irq(s);
}

static void spifi_realize(DeviceState *dev, Error **errp)
{
    SPIFI3State *s = SPIFI3(dev);
    g_autofree char *name = NULL;

    memory_region_init_io(&s->mr, OBJECT(dev), &spifi_ops, s, "spifi3",
                          CMBUF_OFFSET + sizeof(s->cmbuf) * 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    name = g_strdup_printf("scsi.%u", s->bus_nr);
    scsi_bus_init_named(&s->bus, sizeof(s->bus), dev, &spifi3_scsi_info,
                        name);
    s->bus.busnr = s->bus_nr;
    s->select_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, spifi_selected, s);
}

static void spifi_unrealize(DeviceState *dev)
{
    timer_free(SPIFI3(dev)->select_timer);
}

static const VMStateDescription vmstate_spifi3 = {
    .name = TYPE_SPIFI3,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, SPIFI3State, SPIFI3_REGS),
        VMSTATE_UINT8_2DARRAY(cmbuf, SPIFI3State, SPIFI3_CMBUFS,
                              SPIFI3_CMBUF),
        VMSTATE_UINT8(phase, SPIFI3State),
        VMSTATE_UINT8(target, SPIFI3State),
        VMSTATE_UINT8(lun, SPIFI3State),
        VMSTATE_UINT8(xfer, SPIFI3State),
        VMSTATE_UINT8(status, SPIFI3State),
        VMSTATE_UINT32(count, SPIFI3State),
        VMSTATE_TIMER_PTR(select_timer, SPIFI3State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property spifi_properties[] = {
    DEFINE_PROP_UINT32("bus-nr", SPIFI3State, bus_nr, 0),
    /*
     * What a disk needs to answer. With 0 a command is done before the system
     * looks again. The init of NEWS-OS 6.1.2 then may miss the end of its
     * first child, which it tests for just before pause(), and wait for ever.
     */
    DEFINE_PROP_UINT32("select-latency-us", SPIFI3State, select_latency_us,
                       500),
};

static void spifi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, spifi_properties);
    dc->realize = spifi_realize;
    dc->unrealize = spifi_unrealize;
    dc->vmsd = &vmstate_spifi3;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    device_class_set_legacy_reset(dc, spifi_reset);
}

static const TypeInfo spifi_info = {
    .name = TYPE_SPIFI3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SPIFI3State),
    .class_init = spifi_class_init,
};

static void spifi_register_types(void)
{
    type_register_static(&spifi_info);
}

type_init(spifi_register_types)
