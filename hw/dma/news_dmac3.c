/*
 * Sony DMAC3: the DMA controller of a SCSI bus on the APbus
 *
 * Its registers are words:
 *
 *   00  01 on, 02 to memory, 04 reset, 08 pad, 10 and 20 bursts of the
 *       memory and of the device
 *   04  interrupts: 0001 the device, 0002 its enable, 0020 enable and 0040
 *       count is zero, 0100 end, 0200 enable and 0400 end, 1000 request,
 *       2000 enable and 4000 request, 8000 parity error. Writing a one
 *       clears those that say that something has happened
 *   08  count of bytes
 *   0c  address
 *   10  configuration
 *
 * The registers are from NetBSD's newsmips and MAME's dmac3.cpp, which is
 * Copyright (c) Brice Onken, BSD-3-Clause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/news_dmac3.h"
#include "hw/misc/news_apbus.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"

enum { R_CSTAT, R_ICTL, R_COUNT, R_ADDR, R_CONF, DMAC3_REGS };

#define CS_ON           0x01
#define CS_TO_MEM       0x02
#define CS_RESET        0x04

#define IC_DEV          0x0001
#define IC_DEV_ON       0x0002
#define IC_ZERO_ON      0x0020
#define IC_ZERO         0x0040
#define IC_ENABLES      0x2222
#define IC_EVENTS       0xc440

struct NewsDMAC3State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    MemoryRegion *dma_mr;
    AddressSpace as;
    qemu_irq irq;

    uint32_t regs[DMAC3_REGS];
    bool dev_irq;

    NewsDMAC3Kick kick;
    void *kick_opaque;
};

static void dmac3_update_irq(NewsDMAC3State *s)
{
    uint32_t ictl = s->regs[R_ICTL];

    qemu_set_irq(s->irq, (s->dev_irq && (ictl & IC_DEV_ON)) ||
                         ((ictl & IC_ZERO) && (ictl & IC_ZERO_ON)));
}

static void dmac3_set_dev_irq(void *opaque, int n, int level)
{
    NewsDMAC3State *s = opaque;

    s->dev_irq = level;
    dmac3_update_irq(s);
}

void news_dmac3_set_kick(NewsDMAC3State *s, NewsDMAC3Kick kick, void *opaque)
{
    s->kick = kick;
    s->kick_opaque = opaque;
}

int news_dmac3_transfer(NewsDMAC3State *s, uint8_t *buf, int len, bool to_mem)
{
    uint32_t n = MIN(len, s->regs[R_COUNT]);

    if (!(s->regs[R_CSTAT] & CS_ON) ||
        to_mem != !!(s->regs[R_CSTAT] & CS_TO_MEM) || !n) {
        return 0;
    }
    trace_news_dmac3_transfer(to_mem, s->regs[R_ADDR], n);
    dma_memory_rw(&s->as, s->regs[R_ADDR], buf, n,
                  to_mem ? DMA_DIRECTION_FROM_DEVICE : DMA_DIRECTION_TO_DEVICE,
                  MEMTXATTRS_UNSPECIFIED);
    s->regs[R_ADDR] += n;
    s->regs[R_COUNT] -= n;
    if (!s->regs[R_COUNT]) {
        s->regs[R_ICTL] |= IC_ZERO;
        dmac3_update_irq(s);
    }
    return n;
}

static uint64_t dmac3_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsDMAC3State *s = opaque;
    int reg = addr >> 2;
    uint32_t val = reg < DMAC3_REGS ? s->regs[reg] : 0;

    if (reg == R_ICTL && s->dev_irq) {
        val |= IC_DEV;
    }
    trace_news_dmac3_read(reg, val);
    return news_apbus_lane(val, addr, size);
}

static void dmac3_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NewsDMAC3State *s = opaque;
    int reg = addr >> 2;

    trace_news_dmac3_write(reg, val);
    switch (reg) {
    case R_CSTAT:
        if (val & CS_RESET) {
            s->regs[R_COUNT] = 0;
            s->regs[R_ICTL] &= ~IC_EVENTS;
        }
        s->regs[R_CSTAT] = val;
        if ((val & CS_ON) && s->kick) {
            s->kick(s->kick_opaque);
        }
        break;
    case R_ICTL:
        s->regs[R_ICTL] = (val & IC_ENABLES) |
                          (s->regs[R_ICTL] & IC_EVENTS & ~val);
        break;
    case R_COUNT:
    case R_ADDR:
    case R_CONF:
        s->regs[reg] = val;
        break;
    }
    dmac3_update_irq(s);
}

static const MemoryRegionOps dmac3_ops = {
    .read = dmac3_read,
    .write = dmac3_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void dmac3_reset(DeviceState *dev)
{
    NewsDMAC3State *s = NEWS_DMAC3(dev);

    memset(s->regs, 0, sizeof(s->regs));
    dmac3_update_irq(s);
}

static void dmac3_realize(DeviceState *dev, Error **errp)
{
    NewsDMAC3State *s = NEWS_DMAC3(dev);

    if (!s->dma_mr) {
        error_setg(errp, TYPE_NEWS_DMAC3 " needs the property dma-mr");
        return;
    }
    address_space_init(&s->as, s->dma_mr, "news-dmac3");
    memory_region_init_io(&s->mr, OBJECT(dev), &dmac3_ops, s, "news-dmac3",
                          DMAC3_REGS * 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    qdev_init_gpio_in(dev, dmac3_set_dev_irq, 1);
}

static const VMStateDescription vmstate_dmac3 = {
    .name = TYPE_NEWS_DMAC3,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, NewsDMAC3State, DMAC3_REGS),
        VMSTATE_BOOL(dev_irq, NewsDMAC3State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property dmac3_properties[] = {
    DEFINE_PROP_LINK("dma-mr", NewsDMAC3State, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void dmac3_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, dmac3_properties);
    dc->realize = dmac3_realize;
    dc->vmsd = &vmstate_dmac3;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, dmac3_reset);
}

static const TypeInfo dmac3_info = {
    .name = TYPE_NEWS_DMAC3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsDMAC3State),
    .class_init = dmac3_class_init,
};

static void dmac3_register_types(void)
{
    type_register_static(&dmac3_info);
}

type_init(dmac3_register_types)
