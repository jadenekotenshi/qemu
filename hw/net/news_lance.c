/*
 * Ethernet of the Sony NEWS workstations: an Am7990 with RAM of its own
 *
 * The CPU and the chip share 16 KiB of RAM; the chip sees nothing else.
 * The OMRON LUNA-88K has the same with 128 KiB.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/news_lance.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "pcnet.h"

struct NewsLanceState {
    SysBusDevice parent_obj;

    PCNetState lance;
    MemoryRegion regs;
    MemoryRegion ram_mr;
    uint8_t *ram;
    uint32_t ram_size;
};

/*
 * With do_bswap the data is in memory order. Without it the words go
 * low byte first, and this RAM holds them high byte first.
 */
static bool news_lance_dma_read(void *opaque, hwaddr addr, uint8_t *buf,
                                int len, int do_bswap)
{
    NewsLanceState *s = opaque;
    int flip = do_bswap ? 0 : 1;
    int i;

    for (i = 0; i < len; i++) {
        buf[i] = s->ram[((addr + i) ^ flip) & (s->ram_size - 1)];
    }
    return true;
}

static bool news_lance_dma_write(void *opaque, hwaddr addr, uint8_t *buf,
                                 int len, int do_bswap)
{
    NewsLanceState *s = opaque;
    int flip = do_bswap ? 0 : 1;
    int i;

    for (i = 0; i < len; i++) {
        s->ram[((addr + i) ^ flip) & (s->ram_size - 1)] = buf[i];
    }
    return true;
}

static uint64_t news_lance_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsLanceState *s = opaque;

    return pcnet_ioport_readw(&s->lance, addr & 2);
}

static void news_lance_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NewsLanceState *s = opaque;

    pcnet_ioport_writew(&s->lance, addr & 2, val);
}

static const MemoryRegionOps news_lance_ops = {
    .read = news_lance_read,
    .write = news_lance_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
};

static NetClientInfo news_lance_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static void news_lance_reset(DeviceState *dev)
{
    pcnet_h_reset(&NEWS_LANCE(dev)->lance);
}

static void news_lance_realize(DeviceState *dev, Error **errp)
{
    NewsLanceState *s = NEWS_LANCE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!is_power_of_2(s->ram_size)) {
        error_setg(errp, "ram-size must be a power of two");
        return;
    }

    memory_region_init_io(&s->regs, OBJECT(dev), &news_lance_ops, s,
                          "news-lance", 4);
    sysbus_init_mmio(sbd, &s->regs);
    if (!memory_region_init_ram(&s->ram_mr, OBJECT(dev), "news-lance.ram",
                                s->ram_size, errp)) {
        return;
    }
    s->ram = memory_region_get_ram_ptr(&s->ram_mr);
    sysbus_init_mmio(sbd, &s->ram_mr);
    sysbus_init_irq(sbd, &s->lance.irq);
    s->lance.phys_mem_read = news_lance_dma_read;
    s->lance.phys_mem_write = news_lance_dma_write;
    s->lance.dma_opaque = dev;
    s->lance.lance_compat = true;
    s->lance.lance_loop = true;
    s->lance.stop_clears_txon = true;
    qemu_macaddr_default_if_unset(&s->lance.conf.macaddr);
    pcnet_common_init(dev, &s->lance, &news_lance_net_info);
}

static const VMStateDescription vmstate_news_lance = {
    .name = TYPE_NEWS_LANCE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(lance, NewsLanceState, 0, vmstate_pcnet, PCNetState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property news_lance_properties[] = {
    DEFINE_NIC_PROPERTIES(NewsLanceState, lance.conf),
    DEFINE_PROP_UINT32("ram-size", NewsLanceState, ram_size, 16 * KiB),
};

static void news_lance_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = news_lance_realize;
    dc->vmsd = &vmstate_news_lance;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_legacy_reset(dc, news_lance_reset);
    device_class_set_props(dc, news_lance_properties);
}

const uint8_t *news_lance_mac(NewsLanceState *s)
{
    return s->lance.conf.macaddr.a;
}

static const TypeInfo news_lance_info = {
    .name = TYPE_NEWS_LANCE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsLanceState),
    .class_init = news_lance_class_init,
};

static void news_lance_register_types(void)
{
    type_register_static(&news_lance_info);
}

type_init(news_lance_register_types)
