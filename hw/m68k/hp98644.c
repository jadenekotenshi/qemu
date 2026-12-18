/*
 * HP 98644A asynchronous serial interface (DIO)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * An 8250 behind the DIO card registers, after MAME's hp98644.cpp
 * (BSD-3-Clause, Sven Schnelle) and NetBSD's dcareg.h: the ID at 0x01
 * (0x80 set when the "remote" switch makes it the console), interrupt
 * control at 0x03, and the 8250 on the odd bytes from 0x11.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/char/serial.h"
#include "hw/m68k/hp300.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(HP98644State, HP300_SERIAL)

#define IC_IE   0x80
#define IC_IR   0x40

struct HP98644State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    SerialState uart;
    qemu_irq irq[HP300_IRQ_LEVELS];
    qemu_irq uart_irq;

    uint8_t level;
    bool remote;
    uint8_t ic;
    bool uart_int;
    bool tx_pending;    /* a byte is on its way out */
    uint8_t tx_byte;
    QEMUTimer *tx_timer;
};

static void hp98644_update(HP98644State *s)
{
    for (int i = 3; i <= 6; i++) {
        qemu_set_irq(s->irq[i], i == s->level && (s->ic & IC_IE) &&
                     s->uart_int);
    }
}

static void hp98644_uart_irq(void *opaque, int n, int level)
{
    HP98644State *s = opaque;

    s->uart_int = level;
    hp98644_update(s);
}

/*
 * QEMU's 8250 sends a byte at once, and its transmitter is empty again in
 * the same instant. HP-UX's driver then sends all it has in one loop and
 * misses waking the writer, which waits for the queue to drain: output
 * stops. So the card keeps each byte for one character time, with the
 * transmitter busy, as the real line is, then gives it to the 8250.
 */
static int64_t hp98644_char_ns(HP98644State *s)
{
    uint64_t div = s->uart.divider ? s->uart.divider : 1;

    return div * 10 * NANOSECONDS_PER_SECOND / s->uart.baudbase;
}

static void hp98644_tx_timer(void *opaque)
{
    HP98644State *s = opaque;

    if (s->tx_pending) {
        s->tx_pending = false;
        serial_io_ops.write(&s->uart, 0, s->tx_byte, 1);
    }
}

static uint64_t hp98644_read(void *opaque, hwaddr addr, unsigned size)
{
    HP98644State *s = opaque;

    addr &= 0x7ff;
    if (!(addr & 1)) {
        return 0xff;
    }
    if (addr >= 0x10 && addr < 0x20) {
        int reg = (addr - 0x10) >> 1;
        uint64_t v = serial_io_ops.read(&s->uart, reg, 1);

        if (reg == 5 && s->tx_pending) {
            v &= ~0x60;     /* THRE, TEMT */
        }
        return v;
    }
    switch (addr) {
    case 0x01:
        return 0x02 | (s->remote ? 0x80 : 0);
    case 0x03:
        return s->ic | (s->uart_int ? IC_IR : 0) | ((s->level - 3) << 4);
    default:
        return 0xff;
    }
}

static void hp98644_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    HP98644State *s = opaque;

    addr &= 0x7ff;
    if (!(addr & 1)) {
        return;
    }
    if (addr >= 0x10 && addr < 0x20) {
        int reg = (addr - 0x10) >> 1;

        if (reg == 0 && !(s->uart.lcr & 0x80) && !(s->uart.mcr & 0x10)) {
            /* THR: out after one character time */
            if (s->tx_pending) {
                /* overrun of the holding register: the last byte wins */
                s->tx_byte = val;
                return;
            }
            s->tx_pending = true;
            s->tx_byte = val;
            timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      hp98644_char_ns(s));
            return;
        }
        serial_io_ops.write(&s->uart, reg, val, 1);
        return;
    }
    switch (addr) {
    case 0x01:
        s->ic = 0;
        s->tx_pending = false;
        timer_del(s->tx_timer);
        serial_reset(&s->uart);
        hp98644_update(s);
        break;
    case 0x03:
        s->ic = val & IC_IE;
        hp98644_update(s);
        break;
    }
}

static const MemoryRegionOps hp98644_ops = {
    .read = hp98644_read,
    .write = hp98644_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void hp98644_reset(DeviceState *dev)
{
    HP98644State *s = HP300_SERIAL(dev);

    s->ic = 0;
    s->tx_pending = false;
    timer_del(s->tx_timer);
    hp98644_update(s);
}

static void hp98644_init(Object *obj)
{
    HP98644State *s = HP300_SERIAL(obj);

    object_initialize_child(obj, "uart", &s->uart, TYPE_SERIAL);
    qdev_alias_all_properties(DEVICE(&s->uart), obj);
}

static void hp98644_realize(DeviceState *dev, Error **errp)
{
    HP98644State *s = HP300_SERIAL(dev);

    if (s->level < 3 || s->level > 6) {
        error_setg(errp, "hp98644: level must be 3 to 6");
        return;
    }
    if (!qdev_realize(DEVICE(&s->uart), NULL, errp)) {
        return;
    }
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hp98644_tx_timer, s);
    s->uart_irq = qemu_allocate_irq(hp98644_uart_irq, s, 0);
    s->uart.irq = s->uart_irq;
    memory_region_init_io(&s->mr, OBJECT(dev), &hp98644_ops, s,
                          "hp98644", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);
}

static const VMStateDescription vmstate_hp98644 = {
    .name = "hp98644",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(uart, HP98644State, 0, vmstate_serial, SerialState),
        VMSTATE_UINT8(ic, HP98644State),
        VMSTATE_BOOL(uart_int, HP98644State),
        VMSTATE_BOOL(tx_pending, HP98644State),
        VMSTATE_UINT8(tx_byte, HP98644State),
        VMSTATE_TIMER_PTR(tx_timer, HP98644State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hp98644_properties[] = {
    DEFINE_PROP_UINT8("level", HP98644State, level, 5),
    DEFINE_PROP_BOOL("remote", HP98644State, remote, false),
};

static void hp98644_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hp98644_realize;
    device_class_set_legacy_reset(dc, hp98644_reset);
    dc->vmsd = &vmstate_hp98644;
    device_class_set_props(dc, hp98644_properties);
}

static const TypeInfo hp98644_info = {
    .name = TYPE_HP300_SERIAL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HP98644State),
    .instance_init = hp98644_init,
    .class_init = hp98644_class_init,
};

static void hp98644_register_types(void)
{
    type_register_static(&hp98644_info);
}

type_init(hp98644_register_types)
