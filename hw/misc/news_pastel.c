/*
 * APbus controller of the Sony NWS-4000, "pastel" in NEWS-OS
 *
 * Interrupts of the devices: the CPU's INT0 and INT1 each have a word of
 * status and one of enables. Bits 0-3 are the slots 1-4, 6-11 and 31 the
 * devices on the board.
 *
 * DMA goes through a map that is in RAM, an 8 KiB table of 2048 words, one
 * for each page of 8 KiB. Bits 25-6 of an entry are the number of the
 * physical page of 4 KiB, bit 1 is "valid".
 *
 *   00  bits 7-4: revision
 *   04  mode
 *   10  interrupt enables, a word each for INT0 to INT5
 *   30  interrupt status, the same
 *   50  errors: 50-60 bus fail, 68-70 I/O, 80-9c DMA. None happens here.
 *       54 also has 400: the power supply is good
 *   a4  address of the DMA map
 *   b0  forget what is known of the map
 *
 * From what the kernel of NEWS-OS 6.1.2 does with it, and NetBSD's newsmips.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "hw/core/irq.h"
#include "hw/misc/news_apbus.h"
#include "hw/misc/news_pastel.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

#define PASTEL_SIZE     0x100

#define R_REVISION      (0x00 / 4)
#define R_INTEN         (0x10 / 4)
#define R_INTST         (0x30 / 4)
#define R_FAIL          (0x54 / 4)
#define FAIL_POWER_GOOD 0x400
#define R_MAP_BASE      (0xa4 / 4)
#define R_MAP_FLUSH     (0xb0 / 4)

#define REVISION        2

#define MAP_ENTRIES     2048
#define MAP_PAGE        (8 * KiB)
#define ENTRY_VALID     0x00000002
#define ENTRY_PFN(e)    extract32(e, 6, 20)
#define PFN_SIZE        (4 * KiB)

#define TYPE_NEWS_PASTEL_DMA "news-pastel-dma"

struct NewsPastelState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    IOMMUMemoryRegion dma;
    qemu_irq irq[NEWS_PASTEL_LEVELS];

    uint32_t regs[PASTEL_SIZE / 4];
};

static IOMMUTLBEntry pastel_translate(IOMMUMemoryRegion *mr, hwaddr addr,
                                      IOMMUAccessFlags flag, int idx)
{
    NewsPastelState *s = container_of(mr, NewsPastelState, dma);
    IOMMUTLBEntry ret = {
        .target_as = &address_space_memory,
        .iova = addr & ~(hwaddr)(MAP_PAGE - 1),
        .addr_mask = MAP_PAGE - 1,
        .perm = IOMMU_NONE,
    };
    hwaddr n = addr / MAP_PAGE;
    uint32_t entry = 0;

    if (n < MAP_ENTRIES) {
        entry = address_space_ldl_be(&address_space_memory,
                                     s->regs[R_MAP_BASE] + n * 4,
                                     MEMTXATTRS_UNSPECIFIED, NULL);
    }
    if (entry & ENTRY_VALID) {
        ret.translated_addr = (hwaddr)ENTRY_PFN(entry) * PFN_SIZE;
        ret.perm = IOMMU_RW;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "news-pastel: DMA at 0x%08"
                      HWADDR_PRIx " has no valid map entry\n", addr);
    }
    return ret;
}

static void pastel_update_irq(NewsPastelState *s, int level)
{
    qemu_set_irq(s->irq[level],
                 !!(s->regs[R_INTST + level] & s->regs[R_INTEN + level]));
}

static void pastel_set_irq(void *opaque, int n, int on)
{
    NewsPastelState *s = opaque;
    int level = n / 32;

    trace_news_pastel_irq(level, n % 32, on);
    s->regs[R_INTST + level] = deposit32(s->regs[R_INTST + level], n % 32, 1,
                                         !!on);
    pastel_update_irq(s, level);
}

static uint64_t pastel_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsPastelState *s = opaque;

    return news_apbus_lane(s->regs[addr / 4], addr, size);
}

static void pastel_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    NewsPastelState *s = opaque;
    int reg = addr / 4;

    trace_news_pastel_write(addr, val);
    switch (reg) {
    case R_REVISION:
    case R_INTST ... R_INTST + 5:
    case R_MAP_FLUSH:           /* the map is read for each transfer */
        break;
    case R_FAIL:                /* these are errors, cleared by ones */
    case 0x58 / 4:
    case 0x68 / 4:
    case 0x80 / 4:
    case 0x90 / 4:
    case 0xd4 / 4:
        break;
    default:
        s->regs[reg] = val;
        if (reg >= R_INTEN && reg < R_INTEN + NEWS_PASTEL_LEVELS) {
            pastel_update_irq(s, reg - R_INTEN);
        }
        break;
    }
}

static const MemoryRegionOps pastel_ops = {
    .read = pastel_read,
    .write = pastel_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

MemoryRegion *news_pastel_dma_mr(NewsPastelState *s)
{
    return MEMORY_REGION(&s->dma);
}

static void pastel_reset(DeviceState *dev)
{
    NewsPastelState *s = NEWS_PASTEL(dev);
    int i;

    /* the status is what the devices say: they have their own reset */
    for (i = 0; i < ARRAY_SIZE(s->regs); i++) {
        if (i < R_INTST || i >= R_INTST + NEWS_PASTEL_LEVELS) {
            s->regs[i] = 0;
        }
    }
    s->regs[R_REVISION] = REVISION << 4;
    s->regs[R_FAIL] = FAIL_POWER_GOOD;
    for (i = 0; i < NEWS_PASTEL_LEVELS; i++) {
        pastel_update_irq(s, i);
    }
}

static void pastel_realize(DeviceState *dev, Error **errp)
{
    NewsPastelState *s = NEWS_PASTEL(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int i;

    memory_region_init_io(&s->mr, OBJECT(dev), &pastel_ops, s, "news-pastel",
                          PASTEL_SIZE);
    sysbus_init_mmio(sbd, &s->mr);
    memory_region_init_iommu(&s->dma, sizeof(s->dma), TYPE_NEWS_PASTEL_DMA,
                             OBJECT(dev), "news-pastel.dma", 4 * GiB);
    for (i = 0; i < NEWS_PASTEL_LEVELS; i++) {
        sysbus_init_irq(sbd, &s->irq[i]);
    }
    qdev_init_gpio_in(dev, pastel_set_irq, NEWS_PASTEL_LEVELS * 32);
}

static const VMStateDescription vmstate_pastel = {
    .name = TYPE_NEWS_PASTEL,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, NewsPastelState, PASTEL_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void pastel_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = pastel_realize;
    dc->vmsd = &vmstate_pastel;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, pastel_reset);
}

static void pastel_dma_class_init(ObjectClass *oc, const void *data)
{
    IOMMU_MEMORY_REGION_CLASS(oc)->translate = pastel_translate;
}

static const TypeInfo pastel_types[] = {
    {
        .name = TYPE_NEWS_PASTEL,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NewsPastelState),
        .class_init = pastel_class_init,
    }, {
        .name = TYPE_NEWS_PASTEL_DMA,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = pastel_dma_class_init,
    },
};

DEFINE_TYPES(pastel_types)
