/*
 * Sony NEWS DMA controller (WSC-ICKDMAC, 0266), one channel, for SCSI
 *
 * It has a map of 128 physical page numbers (4 KiB pages), an offset in the
 * page and a count of bytes. All registers have 32 bits:
 *
 *   00 rw CONTROL  01 on, 02 to memory, 04 reset
 *   04 r  STATUS   01 on, 02 to memory, 08 interrupt of the device,
 *                  10 the count is zero
 *   08 rw TCOUNT   bytes to go
 *   0c w  TAG      entry of the map
 *   10 rw OFFSET   offset in the page
 *   14 rw ENTRY    page number in the entry TAG
 *
 * NEWS-OS gives counts that are smaller than the block that the disk wants,
 * so the chip must fill up a transfer by itself, as the later ones do when
 * they are told to.
 *
 * Written from NetBSD's sys/arch/news68k/dev/dmac_0266.h and MAME's
 * dmac_0266.cpp, which is Copyright (c) Patrick Mackinlay, BSD-3-Clause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/dma/news_dmac_0266.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

#define DMAC_PAGE_BITS  12
#define DMAC_PAGE_LEN   (1 << DMAC_PAGE_BITS)
#define DMAC_ENTRIES    128

#define CTL_ENABLE      0x01
#define CTL_TO_MEM      0x02
#define CTL_RESET       0x04
#define STAT_INT        0x08
#define STAT_TCZ        0x10

struct NewsDMAC0266State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    uint32_t control;
    uint32_t status;
    uint32_t tcount;
    uint32_t tag;
    uint32_t offset;
    uint32_t map[DMAC_ENTRIES];

    void (*kick)(void *opaque);
    void *kick_opaque;
};

void news_dmac_0266_set_kick(NewsDMAC0266State *s, void (*kick)(void *),
                             void *opaque)
{
    s->kick = kick;
    s->kick_opaque = opaque;
}

int news_dmac_0266_transfer(NewsDMAC0266State *s, uint8_t *buf, int len,
                            bool to_mem)
{
    int done = 0;

    if (!(s->control & CTL_ENABLE)) {
        return 0;
    }
    if (to_mem != !!(s->control & CTL_TO_MEM)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "news-dmac-0266: set for the other direction\n");
        return 0;
    }

    while (done < len && s->tcount) {
        hwaddr addr = ((hwaddr)s->map[s->tag % DMAC_ENTRIES] <<
                       DMAC_PAGE_BITS) | s->offset;
        uint32_t n = MIN(MIN(len - done, s->tcount),
                         DMAC_PAGE_LEN - s->offset);

        address_space_rw(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                         buf + done, n, to_mem);
        trace_news_dmac_transfer(0, to_mem, addr, n);
        done += n;
        s->tcount -= n;
        s->offset += n;
        if (s->offset == DMAC_PAGE_LEN) {
            s->offset = 0;
            s->tag++;
        }
        if (!s->tcount) {
            s->status |= STAT_TCZ;
        }
    }
    if (done < len && !to_mem) {
        memset(buf + done, 0, len - done);
    }
    return len;
}

/* A soft reset keeps the map */
static void dmac_soft_reset(NewsDMAC0266State *s)
{
    s->control = 0;
    s->status &= STAT_INT;
    s->tcount = 0;
    s->tag = 0;
    s->offset = 0;
}

static uint64_t dmac_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsDMAC0266State *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case 0x00:
        val = s->control;
        break;
    case 0x04:
        val = s->status | (s->control & (CTL_ENABLE | CTL_TO_MEM));
        break;
    case 0x08:
        val = s->tcount;
        break;
    case 0x10:
        val = s->offset;
        break;
    case 0x14:
        val = s->map[s->tag % DMAC_ENTRIES];
        break;
    }
    trace_news_dmac_read(0, addr, val);
    return val;
}

static void dmac_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NewsDMAC0266State *s = opaque;

    trace_news_dmac_write(0, addr, val);
    switch (addr) {
    case 0x00:
        if (val & CTL_RESET) {
            dmac_soft_reset(s);
            break;
        }
        s->control = val;
        if ((val & CTL_ENABLE) && s->kick) {
            s->kick(s->kick_opaque);
        }
        break;
    case 0x08:
        s->tcount = val;
        break;
    case 0x0c:
        s->tag = val;
        break;
    case 0x10:
        s->offset = val & (DMAC_PAGE_LEN - 1);
        break;
    case 0x14:
        s->map[s->tag % DMAC_ENTRIES] = val & 0x7fff;
        break;
    }
}

static const MemoryRegionOps dmac_ops = {
    .read = dmac_read,
    .write = dmac_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void dmac_set_dev_irq(void *opaque, int n, int level)
{
    NewsDMAC0266State *s = opaque;

    s->status = level ? s->status | STAT_INT : s->status & ~STAT_INT;
}

static void dmac_reset(DeviceState *dev)
{
    NewsDMAC0266State *s = NEWS_DMAC_0266(dev);

    dmac_soft_reset(s);
    memset(s->map, 0, sizeof(s->map));
}

static void dmac_init(Object *obj)
{
    NewsDMAC0266State *s = NEWS_DMAC_0266(obj);

    memory_region_init_io(&s->mr, obj, &dmac_ops, s, TYPE_NEWS_DMAC_0266,
                          0x18);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    qdev_init_gpio_in(DEVICE(obj), dmac_set_dev_irq, 1);
}

static const VMStateDescription vmstate_dmac = {
    .name = TYPE_NEWS_DMAC_0266,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(control, NewsDMAC0266State),
        VMSTATE_UINT32(status, NewsDMAC0266State),
        VMSTATE_UINT32(tcount, NewsDMAC0266State),
        VMSTATE_UINT32(tag, NewsDMAC0266State),
        VMSTATE_UINT32(offset, NewsDMAC0266State),
        VMSTATE_UINT32_ARRAY(map, NewsDMAC0266State, DMAC_ENTRIES),
        VMSTATE_END_OF_LIST()
    }
};

static void dmac_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_dmac;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, dmac_reset);
}

static const TypeInfo dmac_info = {
    .name = TYPE_NEWS_DMAC_0266,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsDMAC0266State),
    .instance_init = dmac_init,
    .class_init = dmac_class_init,
};

static void dmac_register_types(void)
{
    type_register_static(&dmac_info);
}

type_init(dmac_register_types)
