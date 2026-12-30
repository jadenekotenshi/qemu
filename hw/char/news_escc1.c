/*
 * Serial ports of the Sony NEWS workstations with an APbus: WSC-ESCC1
 *
 * The chip (CXD8421Q) joins a Z85230 ESCC with a WSC-FIFO:
 *
 *   00000  registers of the FIFO. Its channels: 0 port B out, 1 port B in,
 *          2 port A out, 3 port A in
 *   40000  port B: +0 control, +4 data, +8 lines that the ESCC has not got,
 *          +c drivers
 *   50000  port A
 *   60000  +0 interrupt status, 1s clear the lines' changes: 01 the ESCC,
 *          02 one-shot, 04 DSR B, 08 DSR A, 10 RI B, 20 RI A
 *          +4 the same bits on
 *   70000  wait states
 *   80000  RAM of the FIFO
 *
 * The ports ask the FIFO for data on the ESCC's W/REQ (in) and DTR/REQ (out).
 *
 * The addresses are from MAME's news_r4k.cpp, which is Copyright (c)
 * Brice Onken, BSD-3-Clause, and from NetBSD's newsmips.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/char/escc.h"
#include "hw/char/news_escc1.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/dma/news_fifo.h"
#include "hw/misc/news_apbus.h"
#include "migration/vmstate.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(NewsESCC1State, NEWS_ESCC1)

#define ESCC1_HZ        9830400

#define WIN_PORT_B      0x40000
#define WIN_PORT_A      0x50000
#define WIN_STATUS      0x60000
#define WIN_RAM         0x80000

/* the lines beside a port */
#define EXT_DSR         0x02
#define EXT_DTR         0x04

#define INT_SCC         0x01

struct NewsESCC1State {
    SysBusDevice parent_obj;

    MemoryRegion mr, io;
    ESCCState escc;
    NewsFIFOState *fifo;
    MemoryRegion *escc_mr;
    qemu_irq irq, fifo_irq;

    bool scc_irq[2];
    uint32_t intmask;
    uint32_t drivers[2];        /* by ESCCChnID, as the next */
    uint8_t dtr[2];
};

static uint32_t escc1_intstat(NewsESCC1State *s)
{
    return s->scc_irq[0] || s->scc_irq[1] ? INT_SCC : 0;
}

static void escc1_update_irq(NewsESCC1State *s)
{
    qemu_set_irq(s->irq, !!(escc1_intstat(s) & s->intmask));
}

static void escc1_set_scc_irq(void *opaque, int n, int level)
{
    NewsESCC1State *s = opaque;

    s->scc_irq[n] = level;
    escc1_update_irq(s);
}

static void escc1_set_fifo_irq(void *opaque, int n, int level)
{
    NewsESCC1State *s = opaque;

    qemu_set_irq(s->fifo_irq, level);
}

static uint64_t escc1_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsESCC1State *s = opaque;
    hwaddr offset = addr & 0xfffc;
    int port = (addr & 0xf0000) == WIN_PORT_A - WIN_PORT_B ? escc_chn_a
                                                           : escc_chn_b;
    uint64_t val = 0;

    switch (addr & 0xf0000) {
    case WIN_PORT_A - WIN_PORT_B:
    case 0:
        switch (offset) {
        case 0x0:
        case 0x4:
            memory_region_dispatch_read(s->escc_mr, (offset >> 2) +
                                        (port == escc_chn_a ? 2 : 0), &val,
                                        MO_8, MEMTXATTRS_UNSPECIFIED);
            break;
        case 0x8:
            /* a terminal is there */
            val = EXT_DSR | s->dtr[port];
            break;
        case 0xc:
            val = s->drivers[port];
            break;
        }
        break;
    case WIN_STATUS - WIN_PORT_B:
        val = offset == 0 ? escc1_intstat(s) : offset == 4 ? s->intmask : 0;
        break;
    }
    trace_news_escc1_read(addr + WIN_PORT_B, val);
    return news_apbus_lane(val, addr, size);
}

static void escc1_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NewsESCC1State *s = opaque;
    hwaddr offset = addr & 0xfffc;
    int port = (addr & 0xf0000) == WIN_PORT_A - WIN_PORT_B ? escc_chn_a
                                                           : escc_chn_b;

    trace_news_escc1_write(addr + WIN_PORT_B, val);
    switch (addr & 0xf0000) {
    case WIN_PORT_A - WIN_PORT_B:
    case 0:
        switch (offset) {
        case 0x0:
        case 0x4:
            memory_region_dispatch_write(s->escc_mr, (offset >> 2) +
                                         (port == escc_chn_a ? 2 : 0),
                                         val & 0xff, MO_8,
                                         MEMTXATTRS_UNSPECIFIED);
            break;
        case 0x8:
            s->dtr[port] = val & EXT_DTR;
            break;
        case 0xc:
            s->drivers[port] = val;
            break;
        }
        break;
    case WIN_STATUS - WIN_PORT_B:
        if (offset == 4) {
            s->intmask = val;
            escc1_update_irq(s);
        }
        break;
    }
}

static const MemoryRegionOps escc1_ops = {
    .read = escc1_read,
    .write = escc1_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint8_t escc1_dma_read_a(void *opaque)
{
    return escc_dma_read(opaque, escc_chn_a);
}

static void escc1_dma_write_a(void *opaque, uint8_t val)
{
    escc_dma_write(opaque, escc_chn_a, val);
}

static uint8_t escc1_dma_read_b(void *opaque)
{
    return escc_dma_read(opaque, escc_chn_b);
}

static void escc1_dma_write_b(void *opaque, uint8_t val)
{
    escc_dma_write(opaque, escc_chn_b, val);
}

static void escc1_reset(DeviceState *dev)
{
    NewsESCC1State *s = NEWS_ESCC1(dev);

    s->intmask = 0;
    s->drivers[0] = s->drivers[1] = 0;
    s->dtr[0] = s->dtr[1] = 0;
    escc1_update_irq(s);
}

static void escc1_init(Object *obj)
{
    NewsESCC1State *s = NEWS_ESCC1(obj);

    object_initialize_child(obj, "escc", &s->escc, TYPE_ESCC);
    object_property_add_alias(obj, "chrA", OBJECT(&s->escc), "chrA");
    object_property_add_alias(obj, "chrB", OBJECT(&s->escc), "chrB");
}

static void escc1_realize(DeviceState *dev, Error **errp)
{
    NewsESCC1State *s = NEWS_ESCC1(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    DeviceState *escc = DEVICE(&s->escc);
    DeviceState *fifo = qdev_new(TYPE_NEWS_FIFO);
    SysBusDevice *fifo_sbd = SYS_BUS_DEVICE(fifo);

    qdev_prop_set_uint32(fifo, "nr", 1);
    memory_region_init(&s->mr, OBJECT(dev), "news-escc1", 1 * MiB);
    sysbus_init_mmio(sbd, &s->mr);
    memory_region_init_io(&s->io, OBJECT(dev), &escc1_ops, s, "news-escc1.io",
                          WIN_RAM - WIN_PORT_B);
    memory_region_add_subregion(&s->mr, WIN_PORT_B, &s->io);
    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->fifo_irq);
    qdev_init_gpio_in_named(dev, escc1_set_scc_irq, "scc-irq", 2);
    qdev_init_gpio_in_named(dev, escc1_set_fifo_irq, "fifo-irq", 1);

    qdev_prop_set_uint32(escc, "frequency", ESCC1_HZ);
    qdev_prop_set_uint32(escc, "it_shift", 0);
    qdev_prop_set_uint32(escc, "chnAtype", escc_serial);
    qdev_prop_set_uint32(escc, "chnBtype", escc_serial);
    qdev_prop_set_bit(escc, "vector-readback", true);
    qdev_prop_set_bit(escc, "modem-lines", true);
    if (!sysbus_realize(SYS_BUS_DEVICE(escc), errp)) {
        return;
    }
    s->escc_mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(escc), 0);

    object_property_add_child(OBJECT(dev), "fifo", OBJECT(fifo));
    s->fifo = NEWS_FIFO(fifo);
    if (!sysbus_realize_and_unref(fifo_sbd, errp)) {
        return;
    }
    memory_region_add_subregion(&s->mr, 0,
                                sysbus_mmio_get_region(fifo_sbd, 0));
    memory_region_add_subregion(&s->mr, WIN_RAM,
                                sysbus_mmio_get_region(fifo_sbd, 1));
    sysbus_connect_irq(fifo_sbd, 0,
                       qdev_get_gpio_in_named(dev, "fifo-irq", 0));

    news_fifo_set_device(s->fifo, 0, NULL, escc1_dma_write_b, &s->escc);
    news_fifo_set_device(s->fifo, 1, escc1_dma_read_b, NULL, &s->escc);
    news_fifo_set_device(s->fifo, 2, NULL, escc1_dma_write_a, &s->escc);
    news_fifo_set_device(s->fifo, 3, escc1_dma_read_a, NULL, &s->escc);
    qdev_connect_gpio_out_named(escc, ESCC_TX_DREQ, escc_chn_b,
                                qdev_get_gpio_in(fifo, 0));
    qdev_connect_gpio_out_named(escc, ESCC_RX_DREQ, escc_chn_b,
                                qdev_get_gpio_in(fifo, 1));
    qdev_connect_gpio_out_named(escc, ESCC_TX_DREQ, escc_chn_a,
                                qdev_get_gpio_in(fifo, 2));
    qdev_connect_gpio_out_named(escc, ESCC_RX_DREQ, escc_chn_a,
                                qdev_get_gpio_in(fifo, 3));

    sysbus_connect_irq(SYS_BUS_DEVICE(escc), 0,
                       qdev_get_gpio_in_named(dev, "scc-irq", 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(escc), 1,
                       qdev_get_gpio_in_named(dev, "scc-irq", 1));
}

static const VMStateDescription vmstate_escc1 = {
    .name = TYPE_NEWS_ESCC1,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL_ARRAY(scc_irq, NewsESCC1State, 2),
        VMSTATE_UINT32(intmask, NewsESCC1State),
        VMSTATE_UINT32_ARRAY(drivers, NewsESCC1State, 2),
        VMSTATE_UINT8_ARRAY(dtr, NewsESCC1State, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void escc1_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = escc1_realize;
    dc->vmsd = &vmstate_escc1;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, escc1_reset);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo escc1_info = {
    .name = TYPE_NEWS_ESCC1,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsESCC1State),
    .instance_init = escc1_init,
    .class_init = escc1_class_init,
};

static void escc1_register_types(void)
{
    type_register_static(&escc1_info);
}

type_init(escc1_register_types)
