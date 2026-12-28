/*
 * NEC uPD7201 multiprotocol serial controller, asynchronous mode
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Two channels like those of a Zilog SIO, with NEC's own interrupt
 * registers.  The four registers are data A, control A, data B and
 * control B, 1 << "reg-shift" bytes apart, and a control access goes to the
 * register that the last write to WR0 named.  Only the asynchronous mode,
 * and interrupts without an acknowledge cycle (the CPU reads the cause
 * from RR2 of channel B), are modelled: the way the NCR Tower uses it.
 *
 * The baud rates come from outside of the chip.  The model does not know
 * them: a character takes 100 us to send, and characters come in at the
 * rate of 9600 baud at most, so that a guest can keep up with typed-in
 * scripts.
 *
 * Reference: NEC uPD7201A data sheet and technical manual.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/char/upd7201.h"
#include "migration/vmstate.h"
#include "trace.h"

#define TX_CHAR_NS      (100 * SCALE_US)
#define RX_CHAR_NS      (1040 * SCALE_US)

/* WR0 commands */
enum {
    CMD_NULL,
    CMD_SEND_ABORT,
    CMD_RESET_EXT,
    CMD_CHANNEL_RESET,
    CMD_RX_NEXT,
    CMD_RESET_TX,
    CMD_ERROR_RESET,
    CMD_EOI,
};

#define WR1_EXT_IE      0x01
#define WR1_TX_IE       0x02
#define WR1_RX_MODE     0x18
#define WR1_RX_FIRST    0x08

#define WR3_RX_ENABLE   0x01
#define WR5_TX_ENABLE   0x08

#define RR0_RX_READY    0x01
#define RR0_INT_PENDING 0x02
#define RR0_TX_EMPTY    0x04
#define RR0_DCD         0x08
#define RR0_SYNC        0x10
#define RR0_CTS         0x20
#define RR0_BREAK       0x80

#define RR1_ALL_SENT    0x01
#define RR1_OVERRUN     0x20
#define RR1_ERRORS      0x70

/* The causes in RR2 of channel B, "status affects vector" */
enum {
    CAUSE_TX_B, CAUSE_EXT_B, CAUSE_RX_B, CAUSE_SPECIAL_B,
    CAUSE_TX_A, CAUSE_EXT_A, CAUSE_RX_A, CAUSE_SPECIAL_A,
    CAUSE_NONE = CAUSE_SPECIAL_A,
};

static bool upd7201_rx_irq(UPD7201Channel *c)
{
    return c->rx_ip && (c->wr[1] & WR1_RX_MODE);
}

static bool upd7201_tx_irq(UPD7201Channel *c)
{
    return c->tx_ip && (c->wr[1] & WR1_TX_IE);
}

static bool upd7201_ext_irq(UPD7201Channel *c)
{
    return c->ext_ip && (c->wr[1] & WR1_EXT_IE);
}

/* The highest cause: RxA, TxA, RxB, TxB, ExtA, ExtB */
static int upd7201_cause(UPD7201State *s)
{
    UPD7201Channel *a = &s->ch[0], *b = &s->ch[1];

    if (upd7201_rx_irq(a)) {
        return a->rx_error ? CAUSE_SPECIAL_A : CAUSE_RX_A;
    }
    if (upd7201_tx_irq(a)) {
        return CAUSE_TX_A;
    }
    if (upd7201_rx_irq(b)) {
        return b->rx_error ? CAUSE_SPECIAL_B : CAUSE_RX_B;
    }
    if (upd7201_tx_irq(b)) {
        return CAUSE_TX_B;
    }
    if (upd7201_ext_irq(a)) {
        return CAUSE_EXT_A;
    }
    if (upd7201_ext_irq(b)) {
        return CAUSE_EXT_B;
    }
    return -1;
}

static void upd7201_update_irq(UPD7201State *s)
{
    qemu_set_irq(s->irq, upd7201_cause(s) >= 0);
}

static void upd7201_channel_reset(UPD7201Channel *c)
{
    timer_del(c->tx_timer);
    memset(c->wr, 0, sizeof(c->wr));
    c->reg = 0;
    c->rx_count = 0;
    c->rx_error = 0;
    c->rx_wait_first = false;
    c->break_seen = false;
    c->tx_empty = true;
    c->rx_ip = c->tx_ip = c->ext_ip = false;
}

/* -------- the line -------- */

static void upd7201_tx_done(void *opaque)
{
    UPD7201Channel *c = opaque;

    qemu_chr_fe_write_all(&c->chr, &c->tx_data, 1);
    c->tx_empty = true;
    c->tx_ip = true;
    upd7201_update_irq(c->chip);
}

static void upd7201_tx(UPD7201Channel *c, uint8_t val)
{
    c->tx_ip = false;
    if (!c->tx_empty) {
        /* the register had a character: send it first */
        timer_del(c->tx_timer);
        qemu_chr_fe_write_all(&c->chr, &c->tx_data, 1);
    }
    c->tx_data = val;
    c->tx_empty = false;
    timer_mod(c->tx_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TX_CHAR_NS);
    upd7201_update_irq(c->chip);
}

static int upd7201_can_receive(void *opaque)
{
    UPD7201Channel *c = opaque;

    return c->rx_count < UPD7201_FIFO && !timer_pending(c->rx_timer);
}

static void upd7201_rx_push(UPD7201Channel *c, uint8_t val)
{
    if (c->rx_count == UPD7201_FIFO) {
        c->rx_error |= RR1_OVERRUN;
        c->rx_count--;
    }
    c->rx_fifo[c->rx_count++] = val;
    if ((c->wr[1] & WR1_RX_MODE) != WR1_RX_FIRST || c->rx_wait_first) {
        c->rx_wait_first = false;
        c->rx_ip = true;
    }
    upd7201_update_irq(c->chip);
}

static void upd7201_receive(void *opaque, const uint8_t *buf, int size)
{
    UPD7201Channel *c = opaque;

    /* take the next one no sooner than a line of 9600 baud could send it */
    timer_mod(c->rx_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + RX_CHAR_NS);
    upd7201_rx_push(c, buf[0]);
}

static void upd7201_rx_next(void *opaque)
{
    UPD7201Channel *c = opaque;

    qemu_chr_fe_accept_input(&c->chr);
}

static void upd7201_event(void *opaque, QEMUChrEvent event)
{
    UPD7201Channel *c = opaque;

    if (event == CHR_EVENT_BREAK) {
        c->break_seen = true;
        c->ext_ip = true;
        upd7201_rx_push(c, 0);
    }
}

static uint8_t upd7201_rx(UPD7201Channel *c)
{
    uint8_t val = c->rx_fifo[0];

    if (c->rx_count) {
        c->rx_count--;
        memmove(c->rx_fifo, c->rx_fifo + 1, c->rx_count);
    }
    c->rx_ip = c->rx_count && (c->wr[1] & WR1_RX_MODE) != WR1_RX_FIRST;
    upd7201_update_irq(c->chip);
    qemu_chr_fe_accept_input(&c->chr);
    return val;
}

void upd7201_putc(UPD7201State *s, int channel, uint8_t c)
{
    qemu_chr_fe_write_all(&s->ch[channel].chr, &c, 1);
}

int upd7201_getc(UPD7201State *s, int channel)
{
    UPD7201Channel *c = &s->ch[channel];

    return c->rx_count ? upd7201_rx(c) : -1;
}

/* -------- the registers -------- */

static uint8_t upd7201_control_read(UPD7201State *s, UPD7201Channel *c)
{
    int reg = c->reg;
    uint8_t val = 0;
    int cause;

    c->reg = 0;
    switch (reg) {
    case 0:
        if (c->rx_count) {
            val |= RR0_RX_READY;
        }
        if (c == &s->ch[0] && s->int_pending) {
            val |= RR0_INT_PENDING;
        }
        if (c->tx_empty) {
            val |= RR0_TX_EMPTY;
        }
        /* something is plugged in: carrier, clear to send */
        if (qemu_chr_fe_backend_connected(&c->chr)) {
            /*
             * In asynchronous mode the SYNC pin is a spare input; boards
             * put another modem line on it, such as DSR.
             */
            val |= RR0_DCD | RR0_SYNC | RR0_CTS;
        }
        if (c->break_seen) {
            val |= RR0_BREAK;
        }
        break;
    case 1:
        val = c->rx_error | (c->tx_empty ? RR1_ALL_SENT : 0);
        break;
    case 2:
        if (c == &s->ch[1]) {
            /*
             * This read takes the place of the acknowledge cycle.  RR0 of
             * channel A then tells if the cause is one: a request that
             * comes between the two reads does not show there.
             */
            cause = upd7201_cause(s);
            s->int_pending = cause >= 0;
            if (cause < 0) {
                cause = CAUSE_NONE;
            }
            val = c->wr[2];
            if (c->wr[1] & 0x04) {
                /* the 8086 vector mode has the cause in bits 0-2 */
                if ((s->ch[0].wr[2] & 0x38) == 0x30) {
                    val = (val & ~0x07) | cause;
                } else {
                    val = (val & ~0x1c) | cause << 2;
                }
            }
        }
        break;
    default:
        break;
    }
    return val;
}

static void upd7201_control_write(UPD7201State *s, UPD7201Channel *c,
                                  uint8_t val)
{
    int reg = c->reg;

    if (reg) {
        c->reg = 0;
        c->wr[reg] = val;
        if (reg == 1 && (val & WR1_RX_MODE) == WR1_RX_FIRST) {
            c->rx_wait_first = true;
        }
        upd7201_update_irq(s);
        return;
    }

    c->reg = val & 7;
    switch ((val >> 3) & 7) {
    case CMD_RESET_EXT:
        c->ext_ip = false;
        c->break_seen = false;
        break;
    case CMD_CHANNEL_RESET:
        upd7201_channel_reset(c);
        break;
    case CMD_RX_NEXT:
        c->rx_wait_first = true;
        break;
    case CMD_RESET_TX:
        c->tx_ip = false;
        break;
    case CMD_ERROR_RESET:
        c->rx_error = 0;
        break;
    case CMD_SEND_ABORT:
        qemu_log_mask(LOG_UNIMP, "upd7201: SDLC mode\n");
        break;
    case CMD_EOI:
        s->int_pending = false;
        break;
    case CMD_NULL:
        break;
    }
    upd7201_update_irq(s);
}

static uint64_t upd7201_read(void *opaque, hwaddr addr, unsigned size)
{
    UPD7201State *s = opaque;
    int reg = addr >> s->reg_shift;
    UPD7201Channel *c = &s->ch[(reg >> 1) & 1];
    uint8_t val = reg & 1 ? upd7201_control_read(s, c) : upd7201_rx(c);

    trace_upd7201_read(reg, val);
    return val;
}

static void upd7201_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    UPD7201State *s = opaque;
    int reg = addr >> s->reg_shift;
    UPD7201Channel *c = &s->ch[(reg >> 1) & 1];

    trace_upd7201_write(reg, val);
    if (reg & 1) {
        upd7201_control_write(s, c, val);
    } else {
        upd7201_tx(c, val);
    }
}

static const MemoryRegionOps upd7201_ops = {
    .read = upd7201_read,
    .write = upd7201_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void upd7201_reset_hold(Object *obj, ResetType type)
{
    UPD7201State *s = UPD7201(obj);

    for (int i = 0; i < UPD7201_CHANNELS; i++) {
        upd7201_channel_reset(&s->ch[i]);
    }
    s->int_pending = false;
    upd7201_update_irq(s);
}

static void upd7201_realize(DeviceState *dev, Error **errp)
{
    UPD7201State *s = UPD7201(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &upd7201_ops, s,
                          TYPE_UPD7201, 4 << s->reg_shift);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    for (int i = 0; i < UPD7201_CHANNELS; i++) {
        UPD7201Channel *c = &s->ch[i];

        c->chip = s;
        c->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, upd7201_tx_done, c);
        c->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, upd7201_rx_next, c);
        qemu_chr_fe_set_handlers(&c->chr, upd7201_can_receive,
                                 upd7201_receive, upd7201_event, NULL, c,
                                 NULL, true);
    }
}

static void upd7201_init(Object *obj)
{
    UPD7201State *s = UPD7201(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_upd7201_channel = {
    .name = "upd7201-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(tx_timer, UPD7201Channel),
        VMSTATE_TIMER_PTR(rx_timer, UPD7201Channel),
        VMSTATE_UINT8_ARRAY(wr, UPD7201Channel, 8),
        VMSTATE_UINT8(reg, UPD7201Channel),
        VMSTATE_UINT8_ARRAY(rx_fifo, UPD7201Channel, UPD7201_FIFO),
        VMSTATE_UINT8(rx_count, UPD7201Channel),
        VMSTATE_UINT8(rx_error, UPD7201Channel),
        VMSTATE_BOOL(rx_wait_first, UPD7201Channel),
        VMSTATE_BOOL(break_seen, UPD7201Channel),
        VMSTATE_UINT8(tx_data, UPD7201Channel),
        VMSTATE_BOOL(tx_empty, UPD7201Channel),
        VMSTATE_BOOL(rx_ip, UPD7201Channel),
        VMSTATE_BOOL(tx_ip, UPD7201Channel),
        VMSTATE_BOOL(ext_ip, UPD7201Channel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_upd7201 = {
    .name = TYPE_UPD7201,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, UPD7201State, UPD7201_CHANNELS, 1,
                             vmstate_upd7201_channel, UPD7201Channel),
        VMSTATE_BOOL(int_pending, UPD7201State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property upd7201_properties[] = {
    DEFINE_PROP_CHR("chrA", UPD7201State, ch[0].chr),
    DEFINE_PROP_CHR("chrB", UPD7201State, ch[1].chr),
    DEFINE_PROP_UINT8("reg-shift", UPD7201State, reg_shift, 0),
};

static void upd7201_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "NEC uPD7201 serial controller";
    dc->realize = upd7201_realize;
    dc->vmsd = &vmstate_upd7201;
    rc->phases.hold = upd7201_reset_hold;
    device_class_set_props(dc, upd7201_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo upd7201_types[] = {
    {
        .name = TYPE_UPD7201,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(UPD7201State),
        .instance_init = upd7201_init,
        .class_init = upd7201_class_init,
    },
};

DEFINE_TYPES(upd7201_types)
