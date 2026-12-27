/*
 * Acorn AKA31 SCSI expansion card (podule) for the Archimedes.
 *
 * A WD33C93A SCSI controller and a NEC uPD71071 DMA controller moving
 * bytes between the SCSI bus and 64 KB of RAM on the card; the host
 * copies the data in and out of that RAM.  The card's 64 KB ROM holds
 * the RISC OS SCSI filing system.
 *
 * IOC space (one byte a word):
 *   0x0000-0x1fff  read: the ROM, 2 KB a page
 *   0x2000         read: interrupt status (bit 0 any, 1 DMA terminal
 *                  count, 3 SCSI controller); write: clear terminal count
 *   0x3000         write: page register (bits 0-5 ROM and RAM page,
 *                  bit 6 interrupt enable, bit 7 SCSI controller reset)
 * MEMC space:
 *   0x0000-0x1fff  the RAM, 4 KB a page, one halfword a word: read on
 *                  data lines 0-15, written from lines 16-31
 *   0x2000-0x2fff  the WD33C93A (address bit 2 is its A0)
 *   0x3000-0x3fff  the uPD71071 (register: address bits 4-2, then bit 9)
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: Arculator (podules/aka31), MAME (scsi_acorn.cpp,
 * am9517a.cpp) and the uPD71071 data sheet.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn.h"
#include "hw/scsi/wd33c93.h"
#include "migration/vmstate.h"
#include "hw/core/cpu.h"
#include "trace.h"

#define AKA31_ROM_SIZE  (64 * KiB)
#define AKA31_RAM_SIZE  (64 * KiB)

#define INT_ANY         0x01
#define INT_TC          0x02
#define INT_SBIC        0x08

#define PAGE_MASK_BITS  0x3f
#define PAGE_INT_EN     0x40
#define PAGE_RESET      0x80

#define DMA_MODE_DIR_MASK   0x0c
#define DMA_MODE_TO_MEM     0x04    /* I/O to memory: a device read */
#define DMA_MODE_FROM_MEM   0x08    /* memory to I/O: a device write */
#define DMA_MODE_AUTOINIT   0x10
#define DMA_MODE_DEC        0x20
#define DMA_DEVCTL_DISABLE  0x04

OBJECT_DECLARE_SIMPLE_TYPE(AcornAKA31State, ACORN_AKA31)

typedef struct UPD71071Channel {
    uint32_t base_addr, addr;
    uint16_t base_count, count;
    uint8_t mode;
} UPD71071Channel;

struct AcornAKA31State {
    SysBusDevice parent_obj;

    MemoryRegion ioc, memc;
    qemu_irq irq;
    char *romfile;
    uint8_t *rom;
    uint8_t ram[AKA31_RAM_SIZE];
    uint8_t page;
    bool tc_int, sbic_int;
    WD33C93State *wd;

    /* uPD71071 */
    UPD71071Channel ch[4];
    uint8_t selch;
    bool base_only;
    uint8_t devctl[2];
    uint8_t status;
    uint8_t mask;
    uint8_t request;
    uint16_t temp;
};

static void aka31_update_irq(AcornAKA31State *s)
{
    bool any = s->tc_int || s->sbic_int;

    qemu_set_irq(s->irq, any && (s->page & PAGE_INT_EN));
}

static void aka31_sbic_irq(void *opaque, int n, int level)
{
    AcornAKA31State *s = opaque;

    s->sbic_int = level;
    aka31_update_irq(s);
}

/* ---- uPD71071, channel 0 wired to the WD33C93A ---- */

static int aka31_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    AcornAKA31State *s = opaque;
    UPD71071Channel *c = &s->ch[0];
    int n;

    if ((s->mask & 1) || (s->devctl[0] & DMA_DEVCTL_DISABLE) ||
        (c->mode & DMA_MODE_DIR_MASK) !=
            (to_mem ? DMA_MODE_TO_MEM : DMA_MODE_FROM_MEM)) {
        return 0;
    }
    for (n = 0; n < len; n++) {
        uint8_t *p = &s->ram[c->addr & (AKA31_RAM_SIZE - 1)];

        if (to_mem) {
            *p = buf[n];
        } else {
            buf[n] = *p;
        }
        c->addr += (c->mode & DMA_MODE_DEC) ? -1 : 1;
        if (c->count-- == 0) {
            /* terminal count */
            n++;
            s->status |= 1;
            if (c->mode & DMA_MODE_AUTOINIT) {
                c->addr = c->base_addr;
                c->count = c->base_count;
            } else {
                s->mask |= 1;
            }
            s->tc_int = true;
            aka31_update_irq(s);
            break;
        }
    }
    trace_acorn_aka31_dma(to_mem, n, c->addr, c->count);
    return n;
}

static unsigned aka31_dma_reg(hwaddr addr)
{
    return (extract32(addr, 2, 3) << 1) | extract32(addr, 9, 1);
}

static uint8_t aka31_dma_read(AcornAKA31State *s, unsigned reg)
{
    UPD71071Channel *c = &s->ch[s->selch];
    uint32_t a = s->base_only ? c->base_addr : c->addr;
    uint16_t n = s->base_only ? c->base_count : c->count;
    uint8_t v;

    switch (reg) {
    case 0x1:
        return (1 << s->selch) | (s->base_only ? 0x10 : 0);
    case 0x2:
        return n;
    case 0x3:
        return n >> 8;
    case 0x4:
        return a;
    case 0x5:
        return a >> 8;
    case 0x6:
        return a >> 16;
    case 0x7:
        return a >> 24;
    case 0x8:
        return s->devctl[0];
    case 0x9:
        return s->devctl[1];
    case 0xa:
        return c->mode;
    case 0xb:
        v = s->status;
        s->status &= 0xf0;
        return v;
    case 0xc:
        return s->temp;
    case 0xd:
        return s->temp >> 8;
    case 0xe:
        return s->request;
    case 0xf:
        return s->mask;
    }
    return 0;
}

static void aka31_dma_write(AcornAKA31State *s, unsigned reg, uint8_t val)
{
    UPD71071Channel *c = &s->ch[s->selch];

    trace_acorn_aka31_dma_reg(reg, val);
    switch (reg) {
    case 0x0:
        if (val & 1) {
            memset(s->ch, 0, sizeof(s->ch));
            s->selch = 0;
            s->base_only = false;
            s->devctl[0] = s->devctl[1] = 0;
            s->status = 0;
            s->mask = 0x0f;
            s->request = 0;
        }
        break;
    case 0x1:
        s->selch = val & 3;
        s->base_only = val & 4;
        break;
    case 0x2:
    case 0x3: {
        unsigned sh = (reg - 2) * 8;

        c->base_count = deposit32(c->base_count, sh, 8, val);
        if (!s->base_only) {
            c->count = deposit32(c->count, sh, 8, val);
        }
        break;
    }
    case 0x4:
    case 0x5:
    case 0x6:
    case 0x7: {
        unsigned sh = (reg - 4) * 8;

        c->base_addr = deposit32(c->base_addr, sh, 8, val);
        if (!s->base_only) {
            c->addr = deposit32(c->addr, sh, 8, val);
        }
        break;
    }
    case 0x8:
    case 0x9:
        s->devctl[reg - 8] = val;
        break;
    case 0xa:
        c->mode = val;
        s->status &= ~(1 << s->selch);
        break;
    case 0xc:
        s->temp = deposit32(s->temp, 0, 8, val);
        break;
    case 0xd:
        s->temp = deposit32(s->temp, 8, 8, val);
        break;
    case 0xe:
        s->request = val;
        break;
    case 0xf:
        s->mask = val & 0x0f;
        break;
    }
    wd33c93_dma_kick(s->wd);
}

/* ---- IOC space ---- */

static uint64_t aka31_ioc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornAKA31State *s = opaque;

    switch (addr & 0x3000) {
    case 0x0000:
    case 0x1000: {
        uint32_t off = ((s->page & PAGE_MASK_BITS) << 11) |
                       ((addr & 0x1fff) >> 2);

        return s->rom[off & (AKA31_ROM_SIZE - 1)];
    }
    case 0x2000:
        return (s->tc_int ? INT_TC : 0) | (s->sbic_int ? INT_SBIC : 0) |
               ((s->tc_int || s->sbic_int) ? INT_ANY : 0);
    default:
        return 0xff;
    }
}

static void aka31_ioc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    AcornAKA31State *s = opaque;

    switch (addr & 0x3000) {
    case 0x2000:
        s->tc_int = false;
        aka31_update_irq(s);
        break;
    case 0x3000:
        trace_acorn_aka31_page(val);
        s->page = val;
        wd33c93_set_reset(s->wd, val & PAGE_RESET);
        aka31_update_irq(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "aka31: IOC write 0x%04x = 0x%x\n",
                      (unsigned)addr, (unsigned)val);
        break;
    }
}

static const MemoryRegionOps aka31_ioc_ops = {
    .read = aka31_ioc_read,
    .write = aka31_ioc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ---- MEMC space ---- */

static uint32_t aka31_ram_off(AcornAKA31State *s, hwaddr addr)
{
    /* one halfword of RAM a word; byte 1 of the word is its high byte */
    return ((((s->page & PAGE_MASK_BITS) << 11) | ((addr & 0x1ffc) >> 2))
            << 1 | (addr & 1)) & (AKA31_RAM_SIZE - 1);
}

static uint64_t aka31_memc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornAKA31State *s = opaque;
    uint32_t off;

    switch (addr & 0x3000) {
    case 0x0000:
    case 0x1000:
        off = aka31_ram_off(s, addr);
        trace_acorn_aka31_ram_read(addr, size, off,
                                   current_cpu ?
                                   current_cpu->cc->get_pc(current_cpu) : 0);
        if (size == 1) {
            return s->ram[off];
        }
        off &= ~1;
        return s->ram[off] | (s->ram[off + 1] << 8);
    case 0x2000:
        return wd33c93_read(s->wd, (addr >> 2) & 1);
    default:
        if (s->page & PAGE_RESET) {
            return 0xff;
        }
        return aka31_dma_read(s, aka31_dma_reg(addr));
    }
}

static void aka31_memc_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    AcornAKA31State *s = opaque;
    uint32_t off;

    switch (addr & 0x3000) {
    case 0x0000:
    case 0x1000:
        off = aka31_ram_off(s, addr);
        if (size == 1) {
            s->ram[off] = val;
        } else {
            /* writes take the halfword from data lines 16 to 31 */
            if (size == 4) {
                val >>= 16;
            }
            off &= ~1;
            s->ram[off] = val;
            s->ram[off + 1] = val >> 8;
        }
        break;
    case 0x2000:
        wd33c93_write(s->wd, (addr >> 2) & 1, val);
        break;
    default:
        if (!(s->page & PAGE_RESET)) {
            aka31_dma_write(s, aka31_dma_reg(addr), val);
        }
        break;
    }
}

static const MemoryRegionOps aka31_memc_ops = {
    .read = aka31_memc_read,
    .write = aka31_memc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void aka31_reset(DeviceState *dev)
{
    AcornAKA31State *s = ACORN_AKA31(dev);

    s->page = 0;
    s->tc_int = false;
    s->mask = 0x0f;
    s->status = 0;
    aka31_update_irq(s);
}

static void aka31_realize(DeviceState *dev, Error **errp)
{
    AcornAKA31State *s = ACORN_AKA31(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *path = NULL;
    g_autofree uint8_t *data = NULL;
    gsize len;

    if (!s->romfile) {
        error_setg(errp, "aka31: needs romfile, the card's ROM");
        return;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    if (!path || !g_file_get_contents(path, (char **)&data, &len, NULL)) {
        error_setg(errp, "aka31: cannot read the ROM '%s'", s->romfile);
        return;
    }
    s->rom = g_malloc0(AKA31_ROM_SIZE);
    for (gsize i = 0; i < AKA31_ROM_SIZE; i++) {
        s->rom[i] = len ? data[i % len] : 0xff;
    }

    memory_region_init_io(&s->ioc, OBJECT(dev), &aka31_ioc_ops, s,
                          "aka31.ioc", ACORN_PODULE_SPACE);
    memory_region_init_io(&s->memc, OBJECT(dev), &aka31_memc_ops, s,
                          "aka31.memc", ACORN_PODULE_SPACE);
    sysbus_init_mmio(sbd, &s->ioc);
    sysbus_init_mmio(sbd, &s->memc);
    sysbus_init_irq(sbd, &s->irq);

    s->wd = WD33C93(qdev_new(TYPE_WD33C93));
    object_property_add_child(OBJECT(dev), "wd33c93a", OBJECT(s->wd));
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->wd), errp)) {
        return;
    }
    qdev_connect_gpio_out(DEVICE(s->wd), 0,
                          qemu_allocate_irq(aka31_sbic_irq, s, 0));
    wd33c93_set_dma(s->wd, aka31_dma, s);
}

SCSIBus *acorn_aka31_scsi_bus(DeviceState *dev)
{
    return &ACORN_AKA31(dev)->wd->bus;
}

static const VMStateDescription vmstate_aka31_ch = {
    .name = "acorn-aka31/dma-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(base_addr, UPD71071Channel),
        VMSTATE_UINT32(addr, UPD71071Channel),
        VMSTATE_UINT16(base_count, UPD71071Channel),
        VMSTATE_UINT16(count, UPD71071Channel),
        VMSTATE_UINT8(mode, UPD71071Channel),
        VMSTATE_END_OF_LIST()
    }
};

/* A saved state is the guest's to shape: keep its indices in range */
static int aka31_post_load(void *opaque, int version_id)
{
    AcornAKA31State *s = opaque;

    if (s->selch >= ARRAY_SIZE(s->ch)) {
        return -EINVAL;
    }

    return 0;
}

static const VMStateDescription vmstate_aka31 = {
    .name = "acorn-aka31",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = aka31_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(ram, AcornAKA31State, AKA31_RAM_SIZE),
        VMSTATE_UINT8(page, AcornAKA31State),
        VMSTATE_BOOL(tc_int, AcornAKA31State),
        VMSTATE_BOOL(sbic_int, AcornAKA31State),
        VMSTATE_STRUCT_ARRAY(ch, AcornAKA31State, 4, 1, vmstate_aka31_ch,
                             UPD71071Channel),
        VMSTATE_UINT8(selch, AcornAKA31State),
        VMSTATE_BOOL(base_only, AcornAKA31State),
        VMSTATE_UINT8_ARRAY(devctl, AcornAKA31State, 2),
        VMSTATE_UINT8(status, AcornAKA31State),
        VMSTATE_UINT8(mask, AcornAKA31State),
        VMSTATE_UINT8(request, AcornAKA31State),
        VMSTATE_UINT16(temp, AcornAKA31State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property aka31_properties[] = {
    DEFINE_PROP_STRING("romfile", AcornAKA31State, romfile),
};

static void aka31_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = aka31_realize;
    device_class_set_legacy_reset(dc, aka31_reset);
    dc->vmsd = &vmstate_aka31;
    device_class_set_props(dc, aka31_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo aka31_info = {
    .name = TYPE_ACORN_AKA31,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornAKA31State),
    .class_init = aka31_class_init,
};

static void aka31_register_types(void)
{
    type_register_static(&aka31_info);
}

type_init(aka31_register_types)
