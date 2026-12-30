/*
 * Sony NEWS DMA controller (DMAC 0448), four channels
 *
 * Each channel has a map of 256 physical page numbers (4 KiB pages), an
 * offset in the page and a count of bytes. The channel that the registers
 * show is chosen with GSEL. A channel runs from the write that sets its on
 * bit until the count is zero. The monitor ROM leaves the bit set, starts
 * the next floppy command and only then sets up the channel for it.
 *
 *   02 r  CSTAT   status: 80 the count is zero
 *   03 w  CCTL    01 on, 02 to memory, 04 reset, 08 interrupt at zero,
 *                 10 auto-pad
 *   04-06 CTRC    count, low byte first
 *   07    CTAG    entry of the map
 *   08    CWID    width of the transfers
 *   09-0a COFS    offset in the page, low byte first
 *   0c-0d CMAP    page number, high byte first
 *   0e w  GSEL    channel
 *   0f r  GSTAT   per channel: 1 << 2n interrupt, 2 << 2n request
 *
 * The interrupt line is the OR of the devices' interrupts: SCSI on
 * channel 0, floppy on channel 1.
 *
 * Written from the drivers in 4.4BSD (sys/news3400/hbdev/dmac_0448.h) and
 * NetBSD, and from MAME's dmac_0448.cpp, which is
 * Copyright (c) Patrick Mackinlay, BSD-3-Clause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "hw/core/irq.h"
#include "hw/dma/news_dmac.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

#define PAGE_BITS_DMAC  12
#define PAGE_LEN        (1 << PAGE_BITS_DMAC)

#define CS_ENABLE       0x01
#define CS_MODE         0x02    /* to memory */
#define CS_RESET        0x04
#define CS_ZINTEN       0x08
#define CS_APAD         0x10
#define CS_TCZ          0x80

#define GSTAT_INTS      0x55

static void dmac_update_irq(NewsDMACState *s)
{
    qemu_set_irq(s->irq, (s->gstat & GSTAT_INTS) != 0);
}

static void dmac_set_dev_irq(void *opaque, int n, int level)
{
    NewsDMACState *s = opaque;
    uint8_t mask = 1 << (n * 2);

    s->gstat = level ? s->gstat | mask : s->gstat & ~mask;
    dmac_update_irq(s);
}

void news_dmac_set_drq(NewsDMACState *s, int channel, bool on)
{
    uint8_t mask = 2 << (channel * 2);

    s->gstat = on ? s->gstat | mask : s->gstat & ~mask;
}

void news_dmac_set_kick(NewsDMACState *s, int channel, NewsDMACKick kick,
                        void *opaque)
{
    s->chan[channel].kick = kick;
    s->chan[channel].kick_opaque = opaque;
}

int news_dmac_transfer(NewsDMACState *s, int channel, uint8_t *buf, int len,
                       bool to_mem)
{
    NewsDMACChannel *c = &s->chan[channel];
    int done = 0;

    if (!(c->cctl & CS_ENABLE)) {
        return 0;
    }
    if (to_mem != !!(c->cctl & CS_MODE)) {
        qemu_log_mask(LOG_GUEST_ERROR, "news-dmac: channel %d is set for the "
                      "other direction\n", channel);
        return 0;
    }

    while (done < len && c->run) {
        hwaddr addr = ((hwaddr)c->cmap[c->ctag] << PAGE_BITS_DMAC) | c->cofs;
        uint32_t n = MIN(MIN(len - done, c->ctrc), PAGE_LEN - c->cofs);

        address_space_rw(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                         buf + done, n, to_mem);
        trace_news_dmac_transfer(channel, to_mem, addr, n);
        done += n;
        c->ctrc -= n;
        c->cofs += n;
        if (c->cofs == PAGE_LEN) {
            c->cofs = 0;
            c->ctag++;
        }
        if (!c->ctrc) {
            c->cstat |= CS_TCZ;
            c->run = false;
        }
    }
    if (done < len && (c->cctl & CS_APAD) && (c->cstat & CS_TCZ)) {
        if (!to_mem) {
            memset(buf + done, 0, len - done);
        }
        done = len;
    }
    return done;
}

/* ---- the ISA DMA interface, for the floppy controller ------------------ */

static bool dmac_isa_has_autoinit(IsaDma *obj, int nchan)
{
    return false;
}

static int dmac_isa_read_memory(IsaDma *obj, int nchan, void *buf, int pos,
                                int len)
{
    return news_dmac_transfer(NEWS_DMAC(obj), nchan, buf, len, false);
}

static int dmac_isa_write_memory(IsaDma *obj, int nchan, void *buf, int pos,
                                 int len)
{
    return news_dmac_transfer(NEWS_DMAC(obj), nchan, buf, len, true);
}

static void dmac_isa_run(void *opaque)
{
    NewsDMACState *s = opaque;
    int i;

    for (i = 0; i < NEWS_DMAC_CHANNELS; i++) {
        NewsDMACChannel *c = &s->chan[i];

        if (c->dreq && c->handler && c->run) {
            c->handler(c->handler_opaque, i, 0, c->ctrc);
        }
    }
}

static void dmac_isa_hold_dreq(IsaDma *obj, int nchan)
{
    NewsDMACState *s = NEWS_DMAC(obj);

    s->chan[nchan].dreq = true;
    news_dmac_set_drq(s, nchan, true);
    qemu_bh_schedule(s->bh);
}

static void dmac_isa_release_dreq(IsaDma *obj, int nchan)
{
    NewsDMACState *s = NEWS_DMAC(obj);

    s->chan[nchan].dreq = false;
    news_dmac_set_drq(s, nchan, false);
}

static void dmac_isa_schedule(IsaDma *obj)
{
    qemu_bh_schedule(NEWS_DMAC(obj)->bh);
}

static void dmac_isa_register(IsaDma *obj, int nchan,
                              IsaDmaTransferHandler handler, void *opaque)
{
    NewsDMACState *s = NEWS_DMAC(obj);

    s->chan[nchan].handler = handler;
    s->chan[nchan].handler_opaque = opaque;
}

/* ---- registers --------------------------------------------------------- */

static uint64_t dmac_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsDMACState *s = opaque;
    NewsDMACChannel *c = &s->chan[s->gsel & 3];
    uint8_t val = 0xff;

    switch (addr) {
    case 0x2:
        val = c->cstat;
        break;
    case 0x4:
        val = c->ctrc;
        break;
    case 0x5:
        val = c->ctrc >> 8;
        break;
    case 0x6:
        val = c->ctrc >> 16;
        break;
    case 0x7:
        val = c->ctag;
        break;
    case 0x8:
        val = c->cwid;
        break;
    case 0x9:
        val = c->cofs;
        break;
    case 0xa:
        val = c->cofs >> 8;
        break;
    case 0xc:
        val = c->cmap[c->ctag] >> 8;
        break;
    case 0xd:
        val = c->cmap[c->ctag];
        break;
    case 0xf:
        val = s->gstat;
        break;
    }
    trace_news_dmac_read(s->gsel & 3, addr, val);
    return val;
}

static void dmac_write(void *opaque, hwaddr addr, uint64_t data,
                       unsigned size)
{
    NewsDMACState *s = opaque;
    int n = s->gsel & 3;
    NewsDMACChannel *c = &s->chan[n];
    uint8_t val = data;

    trace_news_dmac_write(n, addr, val);
    switch (addr) {
    case 0x3:
        c->cctl = val;
        c->run = false;
        if (val & CS_RESET) {
            c->cstat = 0;
        }
        if (val & CS_ENABLE) {
            c->run = c->ctrc != 0;
            c->cstat = deposit32(c->cstat, 7, 1, !c->run);
            if (c->kick) {
                c->kick(c->kick_opaque);
            }
            if (c->dreq) {
                qemu_bh_schedule(s->bh);
            }
        }
        break;
    case 0x4:
        c->ctrc = deposit32(c->ctrc, 0, 8, val);
        break;
    case 0x5:
        c->ctrc = deposit32(c->ctrc, 8, 8, val);
        break;
    case 0x6:
        c->ctrc = deposit32(c->ctrc, 16, 8, val);
        break;
    case 0x7:
        c->ctag = val;
        break;
    case 0x8:
        c->cwid = val;
        break;
    case 0x9:
        c->cofs = deposit32(c->cofs, 0, 8, val);
        break;
    case 0xa:
        c->cofs = deposit32(c->cofs, 8, 4, val);
        break;
    case 0xc:
        c->cmap[c->ctag] = deposit32(c->cmap[c->ctag], 8, 8, val);
        break;
    case 0xd:
        c->cmap[c->ctag] = deposit32(c->cmap[c->ctag], 0, 8, val);
        break;
    case 0xe:
        s->gsel = val;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "news-dmac: write 0x%02x to 0x%"
                      HWADDR_PRIx "\n", val, addr);
        break;
    }
}

static const MemoryRegionOps dmac_ops = {
    .read = dmac_read,
    .write = dmac_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void dmac_reset(DeviceState *dev)
{
    NewsDMACState *s = NEWS_DMAC(dev);
    int i;

    s->gsel = 0;
    s->gstat = 0;
    for (i = 0; i < NEWS_DMAC_CHANNELS; i++) {
        NewsDMACChannel *c = &s->chan[i];

        c->cstat = c->cctl = c->ctag = c->cwid = 0;
        c->ctrc = 0;
        c->cofs = 0;
        c->dreq = c->run = false;
        memset(c->cmap, 0, sizeof(c->cmap));
    }
    dmac_update_irq(s);
}

static const VMStateDescription vmstate_dmac_channel = {
    .name = "news-dmac-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(cstat, NewsDMACChannel),
        VMSTATE_UINT8(cctl, NewsDMACChannel),
        VMSTATE_BOOL(run, NewsDMACChannel),
        VMSTATE_UINT32(ctrc, NewsDMACChannel),
        VMSTATE_UINT8(ctag, NewsDMACChannel),
        VMSTATE_UINT8(cwid, NewsDMACChannel),
        VMSTATE_UINT16(cofs, NewsDMACChannel),
        VMSTATE_UINT16_ARRAY(cmap, NewsDMACChannel, 256),
        VMSTATE_BOOL(dreq, NewsDMACChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_dmac = {
    .name = TYPE_NEWS_DMAC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(gsel, NewsDMACState),
        VMSTATE_UINT8(gstat, NewsDMACState),
        VMSTATE_STRUCT_ARRAY(chan, NewsDMACState, NEWS_DMAC_CHANNELS, 1,
                             vmstate_dmac_channel, NewsDMACChannel),
        VMSTATE_END_OF_LIST()
    }
};

static void dmac_init(Object *obj)
{
    NewsDMACState *s = NEWS_DMAC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mr, obj, &dmac_ops, s, "news-dmac", 0x10);
    sysbus_init_mmio(sbd, &s->mr);
    sysbus_init_irq(sbd, &s->irq);
    /* the devices' interrupts */
    qdev_init_gpio_in(DEVICE(obj), dmac_set_dev_irq, NEWS_DMAC_CHANNELS);
}

static void dmac_realize(DeviceState *dev, Error **errp)
{
    NewsDMACState *s = NEWS_DMAC(dev);

    s->bh = qemu_bh_new_guarded(dmac_isa_run, s, &dev->mem_reentrancy_guard);
}

static void dmac_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    IsaDmaClass *idc = ISADMA_CLASS(oc);

    dc->realize = dmac_realize;
    dc->vmsd = &vmstate_dmac;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, dmac_reset);

    idc->has_autoinitialization = dmac_isa_has_autoinit;
    idc->read_memory = dmac_isa_read_memory;
    idc->write_memory = dmac_isa_write_memory;
    idc->hold_DREQ = dmac_isa_hold_dreq;
    idc->release_DREQ = dmac_isa_release_dreq;
    idc->schedule = dmac_isa_schedule;
    idc->register_channel = dmac_isa_register;
}

static const TypeInfo dmac_info = {
    .name = TYPE_NEWS_DMAC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsDMACState),
    .instance_init = dmac_init,
    .class_init = dmac_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_ISADMA },
        { }
    },
};

static void dmac_register_types(void)
{
    type_register_static(&dmac_info);
}

type_init(dmac_register_types)
