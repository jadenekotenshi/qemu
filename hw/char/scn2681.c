/*
 * Signetics SCN2681 / Motorola MC68681 dual serial controller (DUART)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Two asynchronous channels, a counter/timer, seven input and eight output
 * pins.  The character time follows the baud rate of the transmitter; the
 * receiver takes characters from the back end as fast as the software reads
 * them.  Not modelled: the local and remote loopback modes, multidrop mode
 * and the external clocks.
 *
 * Reference: Signetics SCN2681 and Motorola MC68681 data sheets.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/char/scn2681.h"
#include "migration/vmstate.h"
#include "trace.h"

/* The registers; those of a channel are at 0 and 8 */
enum {
    REG_MR,
    REG_SR_CSR,
    REG_CR,
    REG_HR,
    REG_IPCR_ACR,
    REG_ISR_IMR,
    REG_CTU,
    REG_CTL,
    REG_IVR = 12,
    REG_IP_OPCR,
    REG_START_SET,
    REG_STOP_CLEAR,
};

#define SR_RXRDY        0x01
#define SR_FFULL        0x02
#define SR_TXRDY        0x04
#define SR_TXEMT        0x08
#define SR_OVERRUN      0x10
#define SR_FRAMING      0x40
#define SR_BREAK        0x80

#define ISR_TXRDY(ch)   (0x01 << ((ch) * 4))
#define ISR_RXRDY(ch)   (0x02 << ((ch) * 4))
#define ISR_BREAK(ch)   (0x04 << ((ch) * 4))
#define ISR_COUNTER     0x08
#define ISR_INPUT       0x80

#define MR1_BITS        0x03
#define MR1_NO_PARITY   0x10
#define MR1_FFULL_INT   0x40

#define VECTOR_UNINIT   0x0f

static bool scn2681_rx_int(SCN2681Channel *c)
{
    return c->mr[0] & MR1_FFULL_INT ? c->rx_count == SCN2681_FIFO :
                                      c->rx_count != 0;
}

static bool scn2681_tx_ready(SCN2681Channel *c)
{
    return c->tx_on && !c->hold_full;
}

static uint8_t scn2681_isr(SCN2681State *s)
{
    uint8_t isr = s->isr;       /* the latched ones */

    for (int i = 0; i < SCN2681_CHANNELS; i++) {
        if (scn2681_tx_ready(&s->ch[i])) {
            isr |= ISR_TXRDY(i);
        }
        if (scn2681_rx_int(&s->ch[i])) {
            isr |= ISR_RXRDY(i);
        }
    }
    if (s->ip_delta & s->acr & 0x0f) {
        isr |= ISR_INPUT;
    }
    return isr;
}

/* Bring the outputs up to date: 1 for a pin that is low */
static void scn2681_update(SCN2681State *s)
{
    uint8_t pins = s->opr;

    if (s->opcr & 0x10) {
        pins = deposit32(pins, 4, 1, scn2681_rx_int(&s->ch[0]));
    }
    if (s->opcr & 0x20) {
        pins = deposit32(pins, 5, 1, scn2681_rx_int(&s->ch[1]));
    }
    if (s->opcr & 0x40) {
        pins = deposit32(pins, 6, 1, scn2681_tx_ready(&s->ch[0]));
    }
    if (s->opcr & 0x80) {
        pins = deposit32(pins, 7, 1, scn2681_tx_ready(&s->ch[1]));
    }
    for (int i = 0; i < SCN2681_OUTPUTS; i++) {
        qemu_set_irq(s->op[i], pins >> i & 1);
    }
    qemu_set_irq(s->irq, (scn2681_isr(s) & s->imr) != 0);
}

/* -------- the counter/timer -------- */

static int64_t scn2681_ct_tick(SCN2681State *s)
{
    int div = 1;

    switch (s->acr >> 4 & 7) {
    case 3:                     /* counter, crystal / 16 */
    case 7:                     /* timer, crystal / 16 */
        div = 16;
        break;
    case 6:                     /* timer, crystal */
        break;
    default:
        /* IP2 and the transmitter clocks: near enough for a time-out */
        div = 16;
        break;
    }
    return muldiv64(NANOSECONDS_PER_SECOND, div, s->frequency);
}

static bool scn2681_ct_is_timer(SCN2681State *s)
{
    return s->acr & 0x40;
}

static void scn2681_ct_load(SCN2681State *s)
{
    int64_t ticks = MAX(s->ct_preset, 2);

    s->ct_start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->ct_run = true;
    /* the timer's output is a square wave: an edge up each 2 * preset */
    timer_mod(s->ct_timer, s->ct_start + ticks * scn2681_ct_tick(s) *
                           (scn2681_ct_is_timer(s) ? 2 : 1));
}

static void scn2681_ct_expired(void *opaque)
{
    SCN2681State *s = opaque;

    s->isr |= ISR_COUNTER;
    if (scn2681_ct_is_timer(s)) {
        scn2681_ct_load(s);
    }
    scn2681_update(s);
}

static uint16_t scn2681_ct_value(SCN2681State *s)
{
    int64_t n = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->ct_start) /
                scn2681_ct_tick(s);

    if (!s->ct_run) {
        return s->ct_preset;
    }
    if (scn2681_ct_is_timer(s)) {
        n %= MAX(s->ct_preset, 2);
    }
    return s->ct_preset - n;
}

/* -------- the lines -------- */

static int64_t scn2681_char_ns(SCN2681Channel *c)
{
    /* by the low digit of CSR, with ACR bit 7 clear and set */
    static const uint32_t baud[2][13] = {
        { 50, 110, 134, 200, 300, 600, 1200, 1050, 2400, 4800, 7200, 9600,
          38400 },
        { 75, 110, 134, 150, 300, 600, 1200, 2000, 2400, 4800, 1800, 9600,
          19200 },
    };
    SCN2681State *s = c->chip;
    int bits = 7 + (c->mr[0] & MR1_BITS) + !(c->mr[0] & MR1_NO_PARITY);
    int sel = c->csr & 15;
    uint32_t rate;

    if (sel < 13) {
        rate = baud[s->acr >> 7][sel];
    } else {
        /* the timer, or a clock from outside */
        rate = NANOSECONDS_PER_SECOND /
               (scn2681_ct_tick(s) * 2 * MAX(s->ct_preset, 2) * 16);
    }
    return bits * NANOSECONDS_PER_SECOND / MAX(rate, 50);
}

static void scn2681_send(SCN2681Channel *c, uint8_t data)
{
    c->shift = data;
    c->shift_full = true;
    qemu_chr_fe_write_all(&c->chr, &data, 1);
    timer_mod(c->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                           scn2681_char_ns(c));
}

static void scn2681_tx_done(void *opaque)
{
    SCN2681Channel *c = opaque;

    c->shift_full = false;
    if (c->hold_full) {
        c->hold_full = false;
        scn2681_send(c, c->hold);
    }
    scn2681_update(c->chip);
}

static void scn2681_tx(SCN2681Channel *c, uint8_t data)
{
    if (!c->tx_on) {
        return;
    }
    if (c->shift_full) {
        c->hold = data;
        c->hold_full = true;
    } else {
        scn2681_send(c, data);
    }
    scn2681_update(c->chip);
}

static int scn2681_can_receive(void *opaque)
{
    SCN2681Channel *c = opaque;

    return c->rx_on ? SCN2681_FIFO - c->rx_count : 0;
}

static void scn2681_push(SCN2681Channel *c, uint8_t data, uint8_t stat)
{
    if (c->rx_count == SCN2681_FIFO) {
        c->overrun = true;
        return;
    }
    c->rx_fifo[c->rx_count] = data;
    c->rx_stat[c->rx_count++] = stat;
}

static void scn2681_receive(void *opaque, const uint8_t *buf, int size)
{
    SCN2681Channel *c = opaque;
    uint8_t mask = 0xff >> (3 - (c->mr[0] & MR1_BITS));

    for (int i = 0; i < size; i++) {
        scn2681_push(c, buf[i] & mask, 0);
    }
    scn2681_update(c->chip);
}

static void scn2681_event(void *opaque, QEMUChrEvent event)
{
    SCN2681Channel *c = opaque;
    SCN2681State *s = c->chip;

    if (event == CHR_EVENT_BREAK && c->rx_on) {
        scn2681_push(c, 0, SR_BREAK);
        s->isr |= ISR_BREAK(c - s->ch);
        scn2681_update(s);
    }
}

static uint8_t scn2681_rx(SCN2681Channel *c)
{
    uint8_t data = c->rx_fifo[0];

    if (c->rx_count) {
        c->rx_count--;
        memmove(c->rx_fifo, c->rx_fifo + 1, SCN2681_FIFO - 1);
        memmove(c->rx_stat, c->rx_stat + 1, SCN2681_FIFO - 1);
        scn2681_update(c->chip);
        qemu_chr_fe_accept_input(&c->chr);
    }
    return data;
}

static uint8_t scn2681_status(SCN2681Channel *c)
{
    uint8_t sr = 0;

    if (c->rx_count) {
        sr |= SR_RXRDY | c->rx_stat[0];
    }
    if (c->rx_count == SCN2681_FIFO) {
        sr |= SR_FFULL;
    }
    if (scn2681_tx_ready(c)) {
        sr |= SR_TXRDY;
        if (!c->shift_full) {
            sr |= SR_TXEMT;
        }
    }
    if (c->overrun) {
        sr |= SR_OVERRUN;
    }
    return sr;
}

static void scn2681_command(SCN2681Channel *c, uint8_t val)
{
    SCN2681State *s = c->chip;

    switch (val >> 4 & 7) {
    case 1:
        c->mr_ptr = 0;
        break;
    case 2:
        c->rx_on = false;
        c->rx_count = 0;
        c->overrun = false;
        break;
    case 3:
        timer_del(c->tx_timer);
        c->tx_on = c->shift_full = c->hold_full = false;
        break;
    case 4:
        c->overrun = false;
        memset(c->rx_stat, 0, sizeof(c->rx_stat));
        break;
    case 5:
        s->isr &= ~ISR_BREAK(c - s->ch);
        break;
    default:
        break;
    }
    if (val & 0x01) {
        c->rx_on = true;
    }
    if (val & 0x02) {
        c->rx_on = false;
    }
    if (val & 0x04) {
        c->tx_on = true;
    }
    if (val & 0x08) {
        c->tx_on = false;
    }
    scn2681_update(s);
    qemu_chr_fe_accept_input(&c->chr);
}

/* -------- the registers -------- */

static uint64_t scn2681_read(void *opaque, hwaddr addr, unsigned size)
{
    SCN2681State *s = opaque;
    int reg = addr >> s->reg_shift & 15;
    SCN2681Channel *c = &s->ch[reg >> 3];
    uint8_t val = 0xff;

    switch (reg) {
    case REG_MR:
    case REG_MR + 8:
        val = c->mr[c->mr_ptr];
        c->mr_ptr = 1;
        break;
    case REG_SR_CSR:
    case REG_SR_CSR + 8:
        val = scn2681_status(c);
        break;
    case REG_HR:
    case REG_HR + 8:
        val = scn2681_rx(c);
        break;
    case REG_IPCR_ACR:
        val = s->ip_delta << 4 | (s->ip & 0x0f);
        s->ip_delta = 0;
        scn2681_update(s);
        break;
    case REG_ISR_IMR:
        val = scn2681_isr(s);
        break;
    case REG_CTU:
        val = scn2681_ct_value(s) >> 8;
        break;
    case REG_CTL:
        val = scn2681_ct_value(s);
        break;
    case REG_IVR:
        val = s->ivr;
        break;
    case REG_IP_OPCR:
        val = s->ip | 0x80;
        break;
    case REG_START_SET:
        scn2681_ct_load(s);
        break;
    case REG_STOP_CLEAR:
        s->isr &= ~ISR_COUNTER;
        if (!scn2681_ct_is_timer(s)) {
            s->ct_preset = scn2681_ct_value(s);
            s->ct_run = false;
            timer_del(s->ct_timer);
        }
        scn2681_update(s);
        break;
    default:
        break;
    }
    trace_scn2681_read(reg, val);
    return val;
}

static void scn2681_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    SCN2681State *s = opaque;
    int reg = addr >> s->reg_shift & 15;
    SCN2681Channel *c = &s->ch[reg >> 3];

    trace_scn2681_write(reg, val);
    switch (reg) {
    case REG_MR:
    case REG_MR + 8:
        c->mr[c->mr_ptr] = val;
        c->mr_ptr = 1;
        break;
    case REG_SR_CSR:
    case REG_SR_CSR + 8:
        c->csr = val;
        break;
    case REG_CR:
    case REG_CR + 8:
        scn2681_command(c, val);
        break;
    case REG_HR:
    case REG_HR + 8:
        scn2681_tx(c, val);
        break;
    case REG_IPCR_ACR:
        s->acr = val;
        break;
    case REG_ISR_IMR:
        s->imr = val;
        break;
    case REG_CTU:
        s->ct_preset = deposit32(s->ct_preset, 8, 8, val);
        break;
    case REG_CTL:
        s->ct_preset = deposit32(s->ct_preset, 0, 8, val);
        break;
    case REG_IVR:
        s->ivr = val;
        break;
    case REG_IP_OPCR:
        s->opcr = val;
        break;
    case REG_START_SET:
        s->opr |= val;
        break;
    case REG_STOP_CLEAR:
        s->opr &= ~val;
        break;
    default:
        break;
    }
    scn2681_update(s);
}

static const MemoryRegionOps scn2681_ops = {
    .read = scn2681_read,
    .write = scn2681_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void scn2681_set_input(void *opaque, int n, int level)
{
    SCN2681State *s = opaque;
    uint8_t old = s->ip;

    s->ip = deposit32(s->ip, n, 1, !!level);
    if (n < 4 && s->ip != old) {
        s->ip_delta |= 1 << n;
        scn2681_update(s);
    }
}

uint8_t scn2681_vector(SCN2681State *s)
{
    return s->ivr;
}

static void scn2681_reset_hold(Object *obj, ResetType type)
{
    SCN2681State *s = SCN2681(obj);

    for (int i = 0; i < SCN2681_CHANNELS; i++) {
        SCN2681Channel *c = &s->ch[i];

        timer_del(c->tx_timer);
        c->mr_ptr = 0;
        c->rx_on = c->tx_on = c->overrun = false;
        c->shift_full = c->hold_full = false;
        c->rx_count = 0;
    }
    timer_del(s->ct_timer);
    s->ct_run = false;
    s->acr = s->imr = s->isr = s->opcr = s->opr = s->ip_delta = 0;
    s->ivr = VECTOR_UNINIT;
    scn2681_update(s);
}

static void scn2681_realize(DeviceState *dev, Error **errp)
{
    SCN2681State *s = SCN2681(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &scn2681_ops, s,
                          TYPE_SCN2681, 16 << s->reg_shift);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    s->ct_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, scn2681_ct_expired, s);
    for (int i = 0; i < SCN2681_CHANNELS; i++) {
        SCN2681Channel *c = &s->ch[i];

        c->chip = s;
        c->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, scn2681_tx_done, c);
        qemu_chr_fe_set_handlers(&c->chr, scn2681_can_receive,
                                 scn2681_receive, scn2681_event, NULL, c,
                                 NULL, true);
    }
}

static void scn2681_init(Object *obj)
{
    SCN2681State *s = SCN2681(obj);

    s->ip = 0x7f;               /* open pins are high */
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->op, "op", SCN2681_OUTPUTS);
    qdev_init_gpio_in_named(DEVICE(obj), scn2681_set_input, "ip",
                            SCN2681_INPUTS);
}

static const VMStateDescription vmstate_scn2681_channel = {
    .name = "scn2681-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(tx_timer, SCN2681Channel),
        VMSTATE_UINT8_ARRAY(mr, SCN2681Channel, 2),
        VMSTATE_UINT8(mr_ptr, SCN2681Channel),
        VMSTATE_UINT8(csr, SCN2681Channel),
        VMSTATE_BOOL(rx_on, SCN2681Channel),
        VMSTATE_BOOL(tx_on, SCN2681Channel),
        VMSTATE_UINT8_ARRAY(rx_fifo, SCN2681Channel, SCN2681_FIFO),
        VMSTATE_UINT8_ARRAY(rx_stat, SCN2681Channel, SCN2681_FIFO),
        VMSTATE_UINT8(rx_count, SCN2681Channel),
        VMSTATE_BOOL(overrun, SCN2681Channel),
        VMSTATE_UINT8(shift, SCN2681Channel),
        VMSTATE_UINT8(hold, SCN2681Channel),
        VMSTATE_BOOL(shift_full, SCN2681Channel),
        VMSTATE_BOOL(hold_full, SCN2681Channel),
        VMSTATE_END_OF_LIST()
    }
};

static int scn2681_post_load(void *opaque, int version_id)
{
    SCN2681State *s = opaque;

    for (int i = 0; i < SCN2681_CHANNELS; i++) {
        if (s->ch[i].mr_ptr > 1 || s->ch[i].rx_count > SCN2681_FIFO) {
            return -EINVAL;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_scn2681 = {
    .name = TYPE_SCN2681,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = scn2681_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, SCN2681State, SCN2681_CHANNELS, 1,
                             vmstate_scn2681_channel, SCN2681Channel),
        VMSTATE_UINT8(acr, SCN2681State),
        VMSTATE_UINT8(imr, SCN2681State),
        VMSTATE_UINT8(isr, SCN2681State),
        VMSTATE_UINT8(ivr, SCN2681State),
        VMSTATE_UINT8(opcr, SCN2681State),
        VMSTATE_UINT8(opr, SCN2681State),
        VMSTATE_UINT8(ip, SCN2681State),
        VMSTATE_UINT8(ip_delta, SCN2681State),
        VMSTATE_UINT16(ct_preset, SCN2681State),
        VMSTATE_BOOL(ct_run, SCN2681State),
        VMSTATE_INT64(ct_start, SCN2681State),
        VMSTATE_TIMER_PTR(ct_timer, SCN2681State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property scn2681_properties[] = {
    DEFINE_PROP_CHR("chrA", SCN2681State, ch[0].chr),
    DEFINE_PROP_CHR("chrB", SCN2681State, ch[1].chr),
    /* the registers are 1 << reg-shift bytes apart */
    DEFINE_PROP_UINT8("reg-shift", SCN2681State, reg_shift, 0),
    DEFINE_PROP_UINT32("frequency", SCN2681State, frequency, 3686400),
};

static void scn2681_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "Signetics SCN2681 / Motorola MC68681 DUART";
    dc->realize = scn2681_realize;
    dc->vmsd = &vmstate_scn2681;
    rc->phases.hold = scn2681_reset_hold;
    device_class_set_props(dc, scn2681_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo scn2681_types[] = {
    {
        .name = TYPE_SCN2681,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SCN2681State),
        .instance_init = scn2681_init,
        .class_init = scn2681_class_init,
    },
};

DEFINE_TYPES(scn2681_types)
