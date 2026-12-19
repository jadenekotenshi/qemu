/*
 * MOS/Rockwell 6551 ACIA (asynchronous serial interface).
 *
 * Four registers: data, status (writing it resets the chip), command and
 * control.  Characters go out to and come in from a character device at
 * the programmed baud rate; the interrupt is raised for a received
 * character and, when the command register asks for it, for an empty
 * transmitter.  Reading the status register clears it.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Rockwell R6551 datasheet and MAME (mos6551.cpp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/char/mos6551.h"
#include "migration/vmstate.h"
#include "trace.h"

#define SR_PARITY   0x01
#define SR_FRAMING  0x02
#define SR_OVERRUN  0x04
#define SR_RDRF     0x08
#define SR_TDRE     0x10
#define SR_DCD      0x20    /* high: no carrier */
#define SR_DSR      0x40    /* high: not ready */
#define SR_IRQ      0x80

#define IRQ_RDRF    1
#define IRQ_TDRE    2

static const uint32_t mos6551_baud[16] = {
    9600,   /* 16x external clock: on the Archimedes it runs at 9600 */
    50, 75, 110, 135, 150, 300, 600, 1200, 1800, 2400, 3600, 4800, 7200,
    9600, 19200
};

static bool mos6551_dtr(MOS6551State *s)
{
    return s->command & 1;
}

static bool mos6551_rx_irq_enabled(MOS6551State *s)
{
    return mos6551_dtr(s) && !(s->command & 2);
}

static bool mos6551_tx_irq_enabled(MOS6551State *s)
{
    return mos6551_dtr(s) && ((s->command >> 2) & 3) == 1;
}

static void mos6551_update_irq(MOS6551State *s)
{
    if (!mos6551_rx_irq_enabled(s)) {
        s->irq_state &= ~IRQ_RDRF;
    }
    if (!mos6551_tx_irq_enabled(s)) {
        s->irq_state &= ~IRQ_TDRE;
    }
    qemu_set_irq(s->irq, s->irq_state != 0);
}

/* One character time at the programmed rate: start, 8 data, stop bits */
static int64_t mos6551_char_ns(MOS6551State *s)
{
    return NANOSECONDS_PER_SECOND * 10 / mos6551_baud[s->control & 15];
}

static void mos6551_tx_cb(void *opaque)
{
    MOS6551State *s = opaque;

    if (!(s->status & SR_TDRE)) {
        trace_mos6551_tx(s->tdr);
        if (mos6551_dtr(s)) {
            qemu_chr_fe_write_all(&s->chr, &s->tdr, 1);
        }
        s->status |= SR_TDRE;
        s->irq_state |= IRQ_TDRE;
        mos6551_update_irq(s);
    }
}

static int mos6551_can_receive(void *opaque)
{
    MOS6551State *s = opaque;

    return !(s->status & SR_RDRF) && !timer_pending(s->rx_timer);
}

static void mos6551_receive(void *opaque, const uint8_t *buf, int size)
{
    MOS6551State *s = opaque;

    if (size < 1) {
        return;
    }
    trace_mos6551_rx(buf[0]);
    if (s->status & SR_RDRF) {
        s->status |= SR_OVERRUN;
    }
    s->rdr = buf[0];
    s->status |= SR_RDRF;
    s->irq_state |= IRQ_RDRF;
    mos6551_update_irq(s);
    /* take the next character no sooner than the line could send it */
    timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              mos6551_char_ns(s));
}

static void mos6551_rx_cb(void *opaque)
{
    MOS6551State *s = opaque;

    qemu_chr_fe_accept_input(&s->chr);
}

uint8_t mos6551_read(MOS6551State *s, unsigned reg)
{
    uint8_t v;

    switch (reg & 3) {
    case 0:
        v = s->rdr;
        s->status &= ~(SR_PARITY | SR_FRAMING | SR_OVERRUN | SR_RDRF);
        qemu_chr_fe_accept_input(&s->chr);
        break;
    case 1:
        v = s->status | (s->irq_state ? SR_IRQ : 0);
        s->irq_state = 0;
        mos6551_update_irq(s);
        break;
    case 2:
        v = s->command;
        break;
    default:
        v = s->control;
        break;
    }
    return v;
}

void mos6551_write(MOS6551State *s, unsigned reg, uint8_t val)
{
    trace_mos6551_write(reg & 3, val);
    switch (reg & 3) {
    case 0:
        s->tdr = val;
        s->status &= ~SR_TDRE;
        s->irq_state &= ~IRQ_TDRE;
        mos6551_update_irq(s);
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  mos6551_char_ns(s));
        break;
    case 1:
        /* programmed reset */
        s->status &= ~SR_OVERRUN;
        s->command &= ~0x1f;
        mos6551_update_irq(s);
        break;
    case 2:
        s->command = val;
        /* an empty transmitter interrupts as soon as it is enabled */
        if ((s->status & SR_TDRE) && mos6551_tx_irq_enabled(s)) {
            s->irq_state |= IRQ_TDRE;
        }
        mos6551_update_irq(s);
        break;
    default:
        s->control = val;
        break;
    }
}

static void mos6551_reset(DeviceState *dev)
{
    MOS6551State *s = MOS6551(dev);

    timer_del(s->tx_timer);
    timer_del(s->rx_timer);
    s->status = SR_TDRE;    /* DCD and DSR active (low) */
    s->command = 0;
    s->control = 0;
    s->irq_state = 0;
    mos6551_update_irq(s);
}

static void mos6551_realize(DeviceState *dev, Error **errp)
{
    MOS6551State *s = MOS6551(dev);

    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mos6551_tx_cb, s);
    s->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mos6551_rx_cb, s);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    qemu_chr_fe_set_handlers(&s->chr, mos6551_can_receive, mos6551_receive,
                             NULL, NULL, s, NULL, true);
}

static const VMStateDescription vmstate_mos6551 = {
    .name = "mos6551",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(rdr, MOS6551State),
        VMSTATE_UINT8(tdr, MOS6551State),
        VMSTATE_UINT8(status, MOS6551State),
        VMSTATE_UINT8(command, MOS6551State),
        VMSTATE_UINT8(control, MOS6551State),
        VMSTATE_UINT8(irq_state, MOS6551State),
        VMSTATE_TIMER_PTR(tx_timer, MOS6551State),
        VMSTATE_TIMER_PTR(rx_timer, MOS6551State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property mos6551_properties[] = {
    DEFINE_PROP_CHR("chardev", MOS6551State, chr),
};

static void mos6551_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = mos6551_realize;
    device_class_set_legacy_reset(dc, mos6551_reset);
    dc->vmsd = &vmstate_mos6551;
    device_class_set_props(dc, mos6551_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo mos6551_info = {
    .name = TYPE_MOS6551,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MOS6551State),
    .class_init = mos6551_class_init,
};

static void mos6551_register_types(void)
{
    type_register_static(&mos6551_info);
}

type_init(mos6551_register_types)
