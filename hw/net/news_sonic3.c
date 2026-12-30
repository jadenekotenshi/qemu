/*
 * Sony WSC-SONIC3: the DMA controller of the Ethernet port on the APbus
 *
 * The Ethernet chip, a DP83932 SONIC, sees only 32 KiB of RAM, at each
 * address again. This chip copies packets between that RAM and the main
 * memory. Its registers are words:
 *
 *   00  interrupts: 0001 to 0008 the Ethernet chips, 0010 error, 0020 sent,
 *       0040 received; 0100 to 4000 the enables of these; 10000 and 20000
 *       where the error was; 80000000 big-endian. Writing a zero clears
 *       those that say that something has happened
 *   04  configuration, 08 revision
 *   0c  receive: address in the RAM, 10 in the main memory, 14 count of
 *       bytes, 80000000 starts
 *   18  send: as receive
 *   24  the six addresses and counts as they are now
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/news_apbus.h"
#include "hw/net/news_sonic3.h"
#include "migration/vmstate.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"

enum {
    R_CTRL, R_CONF, R_REV,
    R_RX,
    R_TX = R_RX + 3,
    R_RX_NOW = R_TX + 3,
    SONIC3_REGS = R_RX_NOW + 6,
};

/* of the three registers of a direction */
enum { D_RAM, D_MAIN, D_COUNT, D_REGS };

#define CTRL_BIG        0x80000000
#define CTRL_RX_ERROR   0x00020000
#define CTRL_TX_ERROR   0x00010000
#define CTRL_RX_DONE    0x00000040
#define CTRL_TX_DONE    0x00000020
#define CTRL_ERROR      0x00000010
#define CTRL_CHIP       0x00000001
#define CTRL_EVENTS     (CTRL_RX_ERROR | CTRL_TX_ERROR | CTRL_RX_DONE | \
                         CTRL_TX_DONE | CTRL_ERROR)
#define CTRL_CHIPS      0x0000000f
#define CTRL_ENABLES    0x00007f00
#define CTRL_ENABLE_SHIFT 8

#define COUNT_START     0x80000000
#define COUNT_MASK      0x0000ffff

#define REVISION        3

#define SONIC3_RAM      (32 * KiB)

struct NewsSONIC3State {
    SysBusDevice parent_obj;

    MemoryRegion mr, ram, chip_mr;
    MemoryRegion *dma_mr;
    AddressSpace as;
    qemu_irq irq;

    uint32_t regs[SONIC3_REGS];
};

MemoryRegion *news_sonic3_chip_mr(NewsSONIC3State *s)
{
    return &s->chip_mr;
}

static void sonic3_update_irq(NewsSONIC3State *s)
{
    uint32_t ctrl = s->regs[R_CTRL];

    qemu_set_irq(s->irq, !!(ctrl & (ctrl & CTRL_ENABLES) >>
                            CTRL_ENABLE_SHIFT));
}

static void sonic3_set_chip_irq(void *opaque, int n, int level)
{
    NewsSONIC3State *s = opaque;

    s->regs[R_CTRL] = level ? s->regs[R_CTRL] | CTRL_CHIP :
                              s->regs[R_CTRL] & ~CTRL_CHIP;
    sonic3_update_irq(s);
}

static void sonic3_copy(NewsSONIC3State *s, bool rx)
{
    uint32_t *dir = &s->regs[rx ? R_RX : R_TX];
    uint32_t *now = dir + R_RX_NOW - R_RX;
    uint32_t len = dir[D_COUNT] & COUNT_MASK;
    uint32_t ram = dir[D_RAM] % SONIC3_RAM;
    MemTxResult res = MEMTX_ERROR;

    trace_news_sonic3_copy(rx ? "receive" : "send", ram, dir[D_MAIN], len);
    if (len <= SONIC3_RAM - ram) {
        void *p = memory_region_get_ram_ptr(&s->ram) + ram;

        res = dma_memory_rw(&s->as, dir[D_MAIN], p, len,
                            rx ? DMA_DIRECTION_FROM_DEVICE :
                                 DMA_DIRECTION_TO_DEVICE,
                            MEMTXATTRS_UNSPECIFIED);
    }
    if (res == MEMTX_OK) {
        now[D_RAM] = dir[D_RAM] + len;
        now[D_MAIN] = dir[D_MAIN] + len;
        now[D_COUNT] = 0;
        s->regs[R_CTRL] |= rx ? CTRL_RX_DONE : CTRL_TX_DONE;
    } else {
        s->regs[R_CTRL] |= CTRL_ERROR | (rx ? CTRL_RX_ERROR : CTRL_TX_ERROR);
    }
    dir[D_COUNT] = 0;
    sonic3_update_irq(s);
}

static uint64_t sonic3_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsSONIC3State *s = opaque;
    int reg = addr >> 2;
    uint32_t val = reg < SONIC3_REGS ? s->regs[reg] : 0;

    trace_news_sonic3_read(addr, val);
    return news_apbus_lane(val, addr, size);
}

static void sonic3_write(void *opaque, hwaddr addr, uint64_t data,
                         unsigned size)
{
    NewsSONIC3State *s = opaque;
    uint32_t val = data;

    trace_news_sonic3_write(addr, val);
    switch (addr >> 2) {
    case R_CTRL:
        s->regs[R_CTRL] = (val & CTRL_ENABLES) |
                          (s->regs[R_CTRL] & val & CTRL_EVENTS) |
                          (s->regs[R_CTRL] & (CTRL_BIG | CTRL_CHIPS));
        sonic3_update_irq(s);
        break;
    case R_CONF:
    case R_RX + D_RAM:
    case R_RX + D_MAIN:
    case R_TX + D_RAM:
    case R_TX + D_MAIN:
        s->regs[addr >> 2] = val;
        break;
    case R_RX + D_COUNT:
    case R_TX + D_COUNT:
        s->regs[addr >> 2] = val;
        if (val & COUNT_START) {
            sonic3_copy(s, addr >> 2 == R_RX + D_COUNT);
        }
        break;
    }
}

static const MemoryRegionOps sonic3_ops = {
    .read = sonic3_read,
    .write = sonic3_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* the RAM as the Ethernet chip sees it */
static uint64_t sonic3_chip_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsSONIC3State *s = opaque;

    return ldn_be_p(memory_region_get_ram_ptr(&s->ram) + addr % SONIC3_RAM,
                    size);
}

static void sonic3_chip_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    NewsSONIC3State *s = opaque;

    stn_be_p(memory_region_get_ram_ptr(&s->ram) + addr % SONIC3_RAM, size,
             val);
}

static const MemoryRegionOps sonic3_chip_ops = {
    .read = sonic3_chip_read,
    .write = sonic3_chip_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

static void sonic3_reset(DeviceState *dev)
{
    NewsSONIC3State *s = NEWS_SONIC3(dev);
    uint32_t chip = s->regs[R_CTRL] & CTRL_CHIPS;

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[R_CTRL] = CTRL_BIG | chip;
    s->regs[R_REV] = REVISION;
    sonic3_update_irq(s);
}

static void sonic3_realize(DeviceState *dev, Error **errp)
{
    NewsSONIC3State *s = NEWS_SONIC3(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->dma_mr) {
        error_setg(errp, TYPE_NEWS_SONIC3 " needs its dma-mr");
        return;
    }
    if (!memory_region_init_ram(&s->ram, OBJECT(dev), "news-sonic3.ram",
                                SONIC3_RAM, errp)) {
        return;
    }
    address_space_init(&s->as, s->dma_mr, "news-sonic3");
    memory_region_init_io(&s->mr, OBJECT(dev), &sonic3_ops, s, "news-sonic3",
                          SONIC3_REGS * 4);
    memory_region_init_io(&s->chip_mr, OBJECT(dev), &sonic3_chip_ops, s,
                          "news-sonic3-chip", 4 * GiB);
    sysbus_init_mmio(sbd, &s->mr);
    sysbus_init_mmio(sbd, &s->ram);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in(dev, sonic3_set_chip_irq, 1);
}

static const VMStateDescription vmstate_sonic3 = {
    .name = TYPE_NEWS_SONIC3,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, NewsSONIC3State, SONIC3_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sonic3_properties[] = {
    DEFINE_PROP_LINK("dma-mr", NewsSONIC3State, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void sonic3_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Sony SONIC3 Ethernet DMA";
    dc->user_creatable = false;
    dc->realize = sonic3_realize;
    dc->vmsd = &vmstate_sonic3;
    device_class_set_props(dc, sonic3_properties);
    device_class_set_legacy_reset(dc, sonic3_reset);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo sonic3_types[] = {
    {
        .name = TYPE_NEWS_SONIC3,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NewsSONIC3State),
        .class_init = sonic3_class_init,
    },
};

DEFINE_TYPES(sonic3_types)
