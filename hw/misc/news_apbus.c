/*
 * APbus of the Sony NEWS workstations with an R4000: the bus controller
 *
 * DMA on the APbus goes through a map of 16384 entries of 8 bytes, one for
 * each page of 4 KiB. The low word of an entry has the number of the
 * physical page (bits 19-0), "coherent" (30) and "valid" (31). An address
 * with bit 31 set does not go through the map: bits 29-0 are the physical
 * address.
 *
 * Of the registers only what the monitor ROM wants to see is known: that
 * the bus is ready and has no errors.
 *
 * Written from MAME's news_r4k.cpp, which is Copyright (c) Brice Onken,
 * BSD-3-Clause, and what the kernel of NEWS-OS 4.2.1 does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/misc/news_apbus.h"
#include "system/address-spaces.h"
#include "trace.h"

#define APBUS_REGS      0x90
#define APBUS_MAP       (128 * KiB)
#define APBUS_PAGE      (4 * KiB)

#define DMA_DIRECT      0x80000000
#define DMA_DIRECT_MASK 0x3fffffff
#define ENTRY_VALID     0x80000000
#define ENTRY_PAGE      0x000fffff

#define TYPE_NEWS_APBUS_DMA "news-apbus-dma"

struct NewsAPbusState {
    SysBusDevice parent_obj;

    MemoryRegion regs, map;
    IOMMUMemoryRegion dma;
    uint8_t *entries;
};

static IOMMUTLBEntry apbus_translate(IOMMUMemoryRegion *mr, hwaddr addr,
                                     IOMMUAccessFlags flag, int idx)
{
    NewsAPbusState *s = container_of(mr, NewsAPbusState, dma);
    IOMMUTLBEntry ret = {
        .target_as = &address_space_memory,
        .iova = addr & ~(hwaddr)(APBUS_PAGE - 1),
        .addr_mask = APBUS_PAGE - 1,
        .perm = IOMMU_RW,
    };

    if (addr & DMA_DIRECT) {
        ret.translated_addr = ret.iova & DMA_DIRECT_MASK;
    } else {
        hwaddr n = addr / APBUS_PAGE;
        uint32_t entry = n < APBUS_MAP / 8 ? ldl_be_p(s->entries + n * 8 + 4)
                                           : 0;

        if (entry & ENTRY_VALID) {
            ret.translated_addr = (hwaddr)(entry & ENTRY_PAGE) * APBUS_PAGE;
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "news-apbus: DMA at 0x%08"
                          HWADDR_PRIx " has no valid map entry\n", addr);
            ret.perm = IOMMU_NONE;
        }
    }
    return ret;
}

static uint64_t apbus_read(void *opaque, hwaddr addr, unsigned size)
{
    static const uint32_t ready[] = { 0, 1, 1, 0xc8, 0x32 };
    uint32_t val = addr / 4 < ARRAY_SIZE(ready) ? ready[addr / 4] : 0;

    return news_apbus_lane(val, addr, size);
}

static void apbus_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned size)
{
    trace_news_apbus_write(addr, val);
}

static const MemoryRegionOps apbus_ops = {
    .read = apbus_read,
    .write = apbus_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

MemoryRegion *news_apbus_dma_mr(NewsAPbusState *s)
{
    return MEMORY_REGION(&s->dma);
}

static void apbus_realize(DeviceState *dev, Error **errp)
{
    NewsAPbusState *s = NEWS_APBUS(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->regs, OBJECT(dev), &apbus_ops, s, "news-apbus",
                          APBUS_REGS);
    sysbus_init_mmio(sbd, &s->regs);
    if (!memory_region_init_ram(&s->map, OBJECT(dev), "news-apbus.dma-map",
                                APBUS_MAP, errp)) {
        return;
    }
    s->entries = memory_region_get_ram_ptr(&s->map);
    sysbus_init_mmio(sbd, &s->map);
    memory_region_init_iommu(&s->dma, sizeof(s->dma), TYPE_NEWS_APBUS_DMA,
                             OBJECT(dev), "news-apbus.dma", 4 * GiB);
}

static void apbus_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = apbus_realize;
    dc->user_creatable = false;
}

static void apbus_dma_class_init(ObjectClass *oc, const void *data)
{
    IOMMU_MEMORY_REGION_CLASS(oc)->translate = apbus_translate;
}

static const TypeInfo apbus_types[] = {
    {
        .name = TYPE_NEWS_APBUS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NewsAPbusState),
        .class_init = apbus_class_init,
    }, {
        .name = TYPE_NEWS_APBUS_DMA,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = apbus_dma_class_init,
    },
};

DEFINE_TYPES(apbus_types)
