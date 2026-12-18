/*
 * Apple NuBus Ethernet card with a DP8390, as A/UX's ae6 driver drives it
 *
 * A/UX calls it "ae - 3Com 10 Mb/s Ethernet interface" (ae(5)); its
 * autoconfig takes the card with board ID 8 (/etc/master.d/ae6). The card
 * decodes 20 address bits, so its 1 MB repeats through the slot's 16 MB:
 *   0x0d0000  RAM, 16 KB, repeated through 64 KB (the driver checks for
 *             the repeat at +16 KB to tell 16 KB from 64 KB)
 *   0x0e0000  DP8390 registers, one every 4 bytes, in reverse order:
 *             register 15 at +0x00, the command register at +0x3c
 *   0x0f0000  Declaration ROM, on byte lane 0, its end at 0x0fffff
 * The DP8390 puts received frames into the RAM and sends from it; the CPU
 * reads and writes the RAM itself, with no remote DMA.
 *
 * The register layout, A/UX 0.7's sys/if_ae6.h and Linux's mac8390.c
 * (back4_offsets) agree. The Declaration ROM is made here: a board
 * sResource and an Ethernet sResource (128) with the station address in
 * entry 0x80, where A/UX's slot_ether_addr() and Linux read it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/nubus/nubus.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "ne2000.h"

#define TYPE_NUBUS_AE6 "nubus-ae6"
OBJECT_DECLARE_SIMPLE_TYPE(NubusAe6State, NUBUS_AE6)

#define AE6_CARD_SIZE   (1 * MiB)
#define AE6_RAM_OFS     0x0d0000
#define AE6_RAM_SIZE    (16 * KiB)
#define AE6_REGS_OFS    0x0e0000
#define AE6_ROM_BYTES   0x400
#define AE6_ROM_SIZE    (AE6_ROM_BYTES * 4)
#define AE6_BOARD_ID    8

struct NubusAe6State {
    NubusDevice parent_obj;

    NE2000State ne2000;
    MemoryRegion card;
    MemoryRegion ram;
    MemoryRegion regs;
    MemoryRegion rom;
    MemoryRegion mirror[NUBUS_SLOT_SIZE / AE6_CARD_SIZE];
};

static uint64_t ae6_ram_read(void *opaque, hwaddr addr, unsigned size)
{
    NubusAe6State *s = opaque;

    return ldn_be_p(&s->ne2000.mem[addr % AE6_RAM_SIZE], size);
}

static void ae6_ram_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    NubusAe6State *s = opaque;

    stn_be_p(&s->ne2000.mem[addr % AE6_RAM_SIZE], size, val);
}

static const MemoryRegionOps ae6_ram_ops = {
    .read = ae6_ram_read,
    .write = ae6_ram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
        .unaligned = true,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
        .unaligned = true,
    },
};

/* Register 15 - n at 4 * n: the chip sees only byte lane 0 */
static uint64_t ae6_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    NubusAe6State *s = opaque;

    if (addr & 3) {
        return 0xff;
    }
    return ne2000_ioport_read(&s->ne2000, 15 - ((addr >> 2) & 15));
}

static void ae6_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NubusAe6State *s = opaque;

    if (!(addr & 3)) {
        ne2000_ioport_write(&s->ne2000, 15 - ((addr >> 2) & 15), val);
    }
}

static const MemoryRegionOps ae6_regs_ops = {
    .read = ae6_regs_read,
    .write = ae6_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* Declaration ROM, AE6_ROM_BYTES bytes; the sResource directory at 0 */

typedef struct {
    uint8_t b[AE6_ROM_BYTES];
    uint32_t pos;
} Ae6Rom;

static void ar_u8(Ae6Rom *r, uint8_t v)
{
    r->b[r->pos++] = v;
}

static void ar_u16(Ae6Rom *r, uint16_t v)
{
    ar_u8(r, v >> 8);
    ar_u8(r, v);
}

static void ar_u32(Ae6Rom *r, uint32_t v)
{
    ar_u16(r, v >> 16);
    ar_u16(r, v);
}

static void ar_ofs(Ae6Rom *r, uint8_t id, uint32_t target)
{
    ar_u32(r, (id << 24) | ((target - r->pos) & 0xffffff));
}

static void ar_dat(Ae6Rom *r, uint8_t id, uint32_t val)
{
    ar_u32(r, (id << 24) | (val & 0xffffff));
}

static uint32_t ar_cstr(Ae6Rom *r, const char *str)
{
    uint32_t at = r->pos;

    memcpy(&r->b[r->pos], str, strlen(str) + 1);
    r->pos += strlen(str) + 1;
    return at;
}

static void ae6_make_rom(uint8_t *rom, const uint8_t *macaddr)
{
    Ae6Rom rr = { .pos = 12 }, *r = &rr;
    uint32_t board_name, ether_name, vendor, board_type, ether_type;
    uint32_t vendor_info, enaddr, board, ether, hdr, crc, i;

    board_name = ar_cstr(r, "Apple NuBus Ethernet Card");
    ether_name = ar_cstr(r, "Network_Ethernet_Apple_3Com");
    vendor = ar_cstr(r, "Apple Computer");
    r->pos = ROUND_UP(r->pos, 4);

    enaddr = r->pos;
    for (i = 0; i < 6; i++) {
        ar_u8(r, macaddr[i]);
    }
    r->pos = ROUND_UP(r->pos, 4);

    board_type = r->pos;
    ar_u16(r, 0x0001);              /* catBoard */
    ar_u16(r, 0x0000);              /* typeBoard */
    ar_u32(r, 0);
    ether_type = r->pos;
    ar_u16(r, 0x0004);              /* catNetwork */
    ar_u16(r, 0x0001);              /* typeEthernet */
    ar_u16(r, 0x0001);              /* drSwApple */
    ar_u16(r, 0x0001);              /* drHw3Com */

    vendor_info = r->pos;
    ar_ofs(r, 1, vendor);           /* vendorId */
    ar_u32(r, 0xff000000);

    board = r->pos;
    ar_ofs(r, 1, board_type);       /* sRsrcType */
    ar_ofs(r, 2, board_name);       /* sRsrcName */
    ar_dat(r, 32, AE6_BOARD_ID);    /* boardId */
    ar_ofs(r, 36, vendor_info);     /* vendorInfo */
    ar_u32(r, 0xff000000);

    ether = r->pos;
    ar_ofs(r, 1, ether_type);       /* sRsrcType */
    ar_ofs(r, 2, ether_name);       /* sRsrcName */
    ar_dat(r, 8, 1);                /* sRsrcHWDevId */
    ar_ofs(r, 0x80, enaddr);        /* the station address */
    ar_u32(r, 0xff000000);

    r->pos = 0;
    ar_ofs(r, 1, board);
    ar_ofs(r, 128, ether);
    ar_u32(r, 0xff000000);

    /* the format block, in the last 20 bytes */
    hdr = r->pos = AE6_ROM_BYTES - 20;
    ar_ofs(r, 0, 0);                /* fhDirOffset */
    ar_u32(r, AE6_ROM_BYTES);       /* fhLength */
    ar_u32(r, 0);                   /* fhCRC, below */
    ar_u8(r, 1);                    /* fhROMRev */
    ar_u8(r, 1);                    /* fhFormat: appleFormat */
    ar_u32(r, 0x5a932bc7);          /* fhTstPat */
    ar_u8(r, 0);                    /* fhReserved */
    ar_u8(r, 0xe1);                 /* fhByteLanes: lane 0 */

    crc = 0;
    for (i = 0; i < AE6_ROM_BYTES; i++) {
        crc = (crc << 1) | (crc >> 31);
        if (i < hdr + 8 || i >= hdr + 12) {
            crc += r->b[i];
        }
    }
    stl_be_p(&r->b[hdr + 8], crc);

    /* byte lane 0: each byte at an address that is a multiple of 4 */
    memset(rom, 0xff, AE6_ROM_SIZE);
    for (i = 0; i < AE6_ROM_BYTES; i++) {
        rom[i * 4] = r->b[i];
    }
}

static void ae6_set_irq(void *opaque, int n, int level)
{
    nubus_set_irq(NUBUS_DEVICE(opaque), level);
}

static NetClientInfo net_ae6_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = ne2000_receive,
};

static DeviceRealize ae6_parent_realize;

static void ae6_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    NubusAe6State *s = NUBUS_AE6(dev);
    NubusDevice *nd = NUBUS_DEVICE(dev);
    NE2000State *ne = &s->ne2000;
    int i;

    ae6_parent_realize(dev, errp);
    if (*errp) {
        return;
    }

    memory_region_init(&s->card, OBJECT(dev), "nubus-ae6", AE6_CARD_SIZE);
    memory_region_init_io(&s->ram, OBJECT(dev), &ae6_ram_ops, s,
                          "nubus-ae6-ram", 64 * KiB);
    memory_region_add_subregion(&s->card, AE6_RAM_OFS, &s->ram);
    memory_region_init_io(&s->regs, OBJECT(dev), &ae6_regs_ops, s,
                          "nubus-ae6-regs", 64 * KiB);
    memory_region_add_subregion(&s->card, AE6_REGS_OFS, &s->regs);

    qemu_macaddr_default_if_unset(&ne->c.macaddr);
    memory_region_init_rom(&s->rom, OBJECT(dev), "nubus-ae6-rom",
                           AE6_ROM_SIZE, errp);
    if (*errp) {
        return;
    }
    ae6_make_rom(memory_region_get_ram_ptr(&s->rom), ne->c.macaddr.a);
    memory_region_add_subregion(&s->card, AE6_CARD_SIZE - AE6_ROM_SIZE,
                                &s->rom);

    for (i = 0; i < ARRAY_SIZE(s->mirror); i++) {
        memory_region_init_alias(&s->mirror[i], OBJECT(dev), "nubus-ae6",
                                 &s->card, 0, AE6_CARD_SIZE);
        memory_region_add_subregion(&nd->slot_mem, i * AE6_CARD_SIZE,
                                    &s->mirror[i]);
    }

    ne->dp8390_rx = true;
    ne->irq = qemu_allocate_irq(ae6_set_irq, s, 0);
    ne2000_reset(ne);
    ne->nic = qemu_new_nic(&net_ae6_info, &ne->c,
                           object_get_typename(OBJECT(dev)), dev->id,
                           &dev->mem_reentrancy_guard, ne);
    qemu_format_nic_info_str(qemu_get_queue(ne->nic), ne->c.macaddr.a);
}

static void ae6_reset(DeviceState *dev)
{
    ne2000_reset(&NUBUS_AE6(dev)->ne2000);
}

static const VMStateDescription vmstate_ae6 = {
    .name = "nubus-ae6",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(ne2000, NubusAe6State, 0, vmstate_ne2000,
                       NE2000State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ae6_properties[] = {
    DEFINE_NIC_PROPERTIES(NubusAe6State, ne2000.c),
};

static void ae6_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    ae6_parent_realize = dc->realize;
    dc->realize = ae6_realize;
    dc->desc = "Apple NuBus Ethernet card (DP8390, A/UX ae6)";
    device_class_set_legacy_reset(dc, ae6_reset);
    dc->vmsd = &vmstate_ae6;
    device_class_set_props(dc, ae6_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo ae6_type_info = {
    .name = TYPE_NUBUS_AE6,
    .parent = TYPE_NUBUS_DEVICE,
    .instance_size = sizeof(NubusAe6State),
    .class_init = ae6_class_init,
};

static void ae6_register_types(void)
{
    type_register_static(&ae6_type_info);
}

type_init(ae6_register_types)
