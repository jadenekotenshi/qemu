/*
 * Acorn IOC (I/O controller).
 *
 * Interrupt status/mask/request for IRQ A, IRQ B and FIQ, four 16-bit
 * timers counting at 2 MHz (0 and 1 interrupt; 2 and 3 are the serial
 * and keyboard baud rates), the KART serial link to the keyboard, and the
 * six-bit control port whose bits 0 and 1 drive the I2C bus to the
 * PCF8583 clock and CMOS RAM.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Acorn IOC datasheet, MAME (acorn_ioc.cpp) and
 * Arculator (ioc.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"

#define IOC_CLOCK_HZ 2000000

static void acorn_ioc_update(AcornIOCState *s)
{
    uint8_t a = s->irqa | IOC_IRQA_FORCE;
    uint8_t b = s->irqb;
    uint8_t f = s->fiqs | IOC_FIQ_FORCE;

    qemu_set_irq(s->irq, (a & s->mska) || (b & s->mskb));
    qemu_set_irq(s->fiq, (f & s->mskf) != 0);
}

/*
 * Inputs.  IRQ B and FIQ sources are levels; IRQ A bits 0, 1 (printer
 * busy, ring) are levels too, bit 2 latches on a falling edge, bit 3
 * (flyback) on a rising edge.
 */
static void acorn_ioc_set_input(void *opaque, int n, int level)
{
    AcornIOCState *s = opaque;
    uint8_t bit = 1 << (n & 7);

    if (n == IOC_GPIO_IRQA(3)) {
        s->flyback = level;
    }
    if (n < 8) {
        bool was = s->irqa_in & bit;

        if (level) {
            s->irqa_in |= bit;
        } else {
            s->irqa_in &= ~bit;
        }
        switch (bit) {
        case IOC_IRQA_PRINTER_ACK:
            if (was && !level) {
                s->irqa |= bit;
            }
            break;
        case IOC_IRQA_VFLYBACK:
            if (!was && level) {
                s->irqa |= bit;
            }
            break;
        default:
            s->irqa = level ? s->irqa | bit : s->irqa & ~bit;
            break;
        }
    } else if (n < 16) {
        s->irqb = level ? s->irqb | bit : s->irqb & ~bit;
    } else {
        s->fiqs = level ? s->fiqs | bit : s->fiqs & ~bit;
    }
    acorn_ioc_update(s);
}

/* Control port lines C0 to C5 driven from outside, such as floppy ready */
static void acorn_ioc_set_ctrl_input(void *opaque, int n, int level)
{
    AcornIOCState *s = opaque;

    if (level) {
        s->ctrl_in |= 1 << n;
    } else {
        s->ctrl_in &= ~(1 << n);
    }
}

void acorn_ioc_set_flyback(AcornIOCState *s, bool level)
{
    acorn_ioc_set_input(s, IOC_GPIO_IRQA(3), level);
}

/* ---- timers ---- */

static int64_t acorn_ioc_period_ns(AcornIOCState *s, int n)
{
    uint32_t count = s->latch[n] ? s->latch[n] + 1 : 0x10001;

    return muldiv64(count, NANOSECONDS_PER_SECOND, IOC_CLOCK_HZ);
}

static uint16_t acorn_ioc_timer_value(AcornIOCState *s, int n)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t count = s->latch[n] ? s->latch[n] + 1 : 0x10000;
    uint64_t ticks = muldiv64(now - s->t_start[n], IOC_CLOCK_HZ,
                              NANOSECONDS_PER_SECOND);

    return s->latch[n] - (ticks % count);
}

static void acorn_ioc_timer_go(AcornIOCState *s, int n)
{
    s->t_start[n] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (n < 2) {
        timer_mod(s->timer[n], s->t_start[n] + acorn_ioc_period_ns(s, n));
    }
}

static void acorn_ioc_timer_cb(AcornIOCState *s, int n)
{
    s->irqa |= n ? IOC_IRQA_TIMER1 : IOC_IRQA_TIMER0;
    acorn_ioc_update(s);
    s->t_start[n] += acorn_ioc_period_ns(s, n);
    timer_mod(s->timer[n], s->t_start[n] + acorn_ioc_period_ns(s, n));
}

static void acorn_ioc_timer0_cb(void *opaque)
{
    acorn_ioc_timer_cb(opaque, 0);
}

static void acorn_ioc_timer1_cb(void *opaque)
{
    acorn_ioc_timer_cb(opaque, 1);
}

/* ---- KART ---- */

static void acorn_ioc_kart_tx_cb(void *opaque)
{
    AcornIOCState *s = opaque;

    s->irqb |= IOC_IRQB_KART_TX;
    acorn_ioc_update(s);
}

void acorn_ioc_kart_receive(AcornIOCState *s, uint8_t val)
{
    s->kart_rx = val;
    s->irqb |= IOC_IRQB_KART_RX;
    acorn_ioc_update(s);
}

/* ---- control port and I2C ---- */

static void acorn_ioc_ctrl_write(AcornIOCState *s, uint8_t val)
{
    int sda = val & 1, scl = (val >> 1) & 1;

    /* Apply a falling clock first, a rising one last. */
    if (!scl) {
        bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SCL, scl);
        s->sda_out = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SDA, sda);
    } else {
        s->sda_out = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SDA, sda);
        s->sda_out = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SCL, scl);
    }
    s->ctrl = val & 0x3f;
}

static uint8_t acorn_ioc_ctrl_read(AcornIOCState *s)
{
    uint8_t v = s->ctrl & s->ctrl_in & 0x3c;

    v |= (s->ctrl & 1) & s->sda_out;
    v |= s->ctrl & 2;
    if (s->irqa_in & IOC_IRQA_PRINTER_ACK) {
        v |= 0x40;
    }
    if (s->flyback) {
        v |= 0x80;
    }
    return v;
}

/* ---- registers ---- */

uint8_t acorn_ioc_read(AcornIOCState *s, hwaddr addr)
{
    int n;

    switch (addr & 0x7c) {
    case 0x00:
        return acorn_ioc_ctrl_read(s);
    case 0x04:
        s->irqb &= ~IOC_IRQB_KART_RX;
        acorn_ioc_update(s);
        return s->kart_rx;
    case 0x10:
        return s->irqa | IOC_IRQA_FORCE;
    case 0x14:
        return (s->irqa | IOC_IRQA_FORCE) & s->mska;
    case 0x18:
        return s->mska;
    case 0x20:
        return s->irqb;
    case 0x24:
        return s->irqb & s->mskb;
    case 0x28:
        return s->mskb;
    case 0x30:
        return s->fiqs | IOC_FIQ_FORCE;
    case 0x34:
        return (s->fiqs | IOC_FIQ_FORCE) & s->mskf;
    case 0x38:
        return s->mskf;
    case 0x40: case 0x50: case 0x60: case 0x70:
        n = (addr >> 4) & 3;
        return s->out[n] & 0xff;
    case 0x44: case 0x54: case 0x64: case 0x74:
        n = (addr >> 4) & 3;
        return s->out[n] >> 8;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "acorn-ioc: read of register 0x%02x\n",
                      (unsigned)(addr & 0x7c));
        return 0;
    }
}

void acorn_ioc_write(AcornIOCState *s, hwaddr addr, uint8_t val)
{
    int n = (addr >> 4) & 3;

    switch (addr & 0x7c) {
    case 0x00:
        acorn_ioc_ctrl_write(s, val);
        break;
    case 0x04:
        s->irqb &= ~IOC_IRQB_KART_TX;
        acorn_ioc_update(s);
        if (s->kbd) {
            acorn_kbd_host_write(s->kbd, val);
        }
        /* A byte takes about 320 us at 31250 baud. */
        timer_mod(s->kart_tx_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 320 * SCALE_US);
        break;
    case 0x14:
        /* Clear the latched IRQ A sources */
        s->irqa &= ~(val & (IOC_IRQA_PRINTER_ACK | IOC_IRQA_VFLYBACK |
                            IOC_IRQA_POR | IOC_IRQA_TIMER0 |
                            IOC_IRQA_TIMER1));
        acorn_ioc_update(s);
        break;
    case 0x18:
        s->mska = val;
        acorn_ioc_update(s);
        break;
    case 0x28:
        s->mskb = val;
        acorn_ioc_update(s);
        break;
    case 0x38:
        s->mskf = val;
        acorn_ioc_update(s);
        break;
    case 0x40: case 0x50: case 0x60: case 0x70:
        s->latch[n] = (s->latch[n] & 0xff00) | val;
        break;
    case 0x44: case 0x54: case 0x64: case 0x74:
        s->latch[n] = (s->latch[n] & 0x00ff) | (val << 8);
        break;
    case 0x48: case 0x58: case 0x68: case 0x78:
        acorn_ioc_timer_go(s, n);
        break;
    case 0x4c: case 0x5c: case 0x6c: case 0x7c:
        s->out[n] = acorn_ioc_timer_value(s, n);
        break;
    case 0x24: case 0x34:
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "acorn-ioc: write of register 0x%02x = 0x%02x\n",
                      (unsigned)(addr & 0x7c), val);
        break;
    }
}

static void acorn_ioc_reset(DeviceState *dev)
{
    AcornIOCState *s = ACORN_IOC(dev);

    s->irqa = IOC_IRQA_POR | (s->irqa_in & 0x03);
    s->irqb = IOC_IRQB_KART_TX | s->irqb_in;
    s->fiqs = s->fiq_in;
    s->mska = s->mskb = s->mskf = 0;
    s->ctrl = 0x3f;
    for (int i = 0; i < 4; i++) {
        s->latch[i] = 0;
        s->out[i] = 0;
        s->t_start[i] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    timer_del(s->timer[0]);
    timer_del(s->timer[1]);
    timer_del(s->kart_tx_timer);
    s->sda_out = 1;
    if (s->kbd) {
        acorn_kbd_reset(s->kbd);
    }
    acorn_ioc_update(s);
}

static void acorn_ioc_realize(DeviceState *dev, Error **errp)
{
    AcornIOCState *s = ACORN_IOC(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->fiq);
    qdev_init_gpio_in(dev, acorn_ioc_set_input, 24);
    qdev_init_gpio_in_named(dev, acorn_ioc_set_ctrl_input, "ctrl", 6);

    s->timer[0] = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_ioc_timer0_cb, s);
    s->timer[1] = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_ioc_timer1_cb, s);
    s->kart_tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                    acorn_ioc_kart_tx_cb, s);

    s->i2c = i2c_init_bus(dev, "i2c");
    bitbang_i2c_init(&s->bitbang, s->i2c);
    s->ctrl_in = 0xff;
    /* No printer: its ACK line idles high. */
    s->irqa_in |= IOC_IRQA_PRINTER_ACK;
    s->kbd = acorn_kbd_new(s);
}

static const VMStateDescription vmstate_acorn_ioc = {
    .name = "acorn-ioc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(irqa, AcornIOCState),
        VMSTATE_UINT8(irqb, AcornIOCState),
        VMSTATE_UINT8(fiqs, AcornIOCState),
        VMSTATE_UINT8(irqa_in, AcornIOCState),
        VMSTATE_UINT8(irqb_in, AcornIOCState),
        VMSTATE_UINT8(fiq_in, AcornIOCState),
        VMSTATE_UINT8(mska, AcornIOCState),
        VMSTATE_UINT8(mskb, AcornIOCState),
        VMSTATE_UINT8(mskf, AcornIOCState),
        VMSTATE_UINT16_ARRAY(latch, AcornIOCState, 4),
        VMSTATE_UINT16_ARRAY(out, AcornIOCState, 4),
        VMSTATE_INT64_ARRAY(t_start, AcornIOCState, 4),
        VMSTATE_TIMER_PTR(timer[0], AcornIOCState),
        VMSTATE_TIMER_PTR(timer[1], AcornIOCState),
        VMSTATE_UINT8(ctrl, AcornIOCState),
        VMSTATE_UINT8(ctrl_in, AcornIOCState),
        VMSTATE_BOOL(flyback, AcornIOCState),
        VMSTATE_UINT8(kart_rx, AcornIOCState),
        VMSTATE_TIMER_PTR(kart_tx_timer, AcornIOCState),
        VMSTATE_INT32(sda_out, AcornIOCState),
        VMSTATE_END_OF_LIST()
    }
};

static void acorn_ioc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = acorn_ioc_realize;
    device_class_set_legacy_reset(dc, acorn_ioc_reset);
    dc->vmsd = &vmstate_acorn_ioc;
}

static const TypeInfo acorn_ioc_info = {
    .name = TYPE_ACORN_IOC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornIOCState),
    .class_init = acorn_ioc_class_init,
};

static void acorn_ioc_register_types(void)
{
    type_register_static(&acorn_ioc_info);
}

type_init(acorn_ioc_register_types)
