/*
 * Chips and Technologies 82C710 Universal Peripheral Controller, as on
 * the Acorn A5000: floppy disc controller, IDE interface, 16450 serial
 * port and printer port.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The board passes PC port numbers (address bits 2-11 of &3010000) and
 * the DMA acknowledges; the parts sit at their usual ports: IDE at &1F0
 * and &3F6, the floppy controller at &3F0, the serial port at &3F8, the
 * printer at &278.  The configuration sequence (&55 at &2FA, &AA, &36
 * and the configuration address at &3FA, its complement at &2FA) opens
 * the configuration registers at &390/&391; they are kept, but the
 * parts stay where they are.  The 82C711's sequence (&55 twice at &3F0)
 * works too, and is how the Risc PC's FDC37C665, modelled here too, is
 * configured.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/arm/acorn.h"
#include "hw/block/upd72065.h"
#include "hw/char/serial-mm.h"
#include "hw/ide/mmio.h"
#include "migration/vmstate.h"
#include "system/memory.h"

enum {
    OUT_FDC,
    OUT_FDRQ,
    OUT_IDE,
    OUT_SERIAL,
    OUT_LPT,
    OUT_INDEX,
};

static const uint8_t cfg_defaults[16] = {
    0x0e, 0x00, 0x08, 0x00, 0xfe, 0xbe, 0x9e, 0x00,
    0xec, 0xb0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

static uint64_t c710_dispatch_read(MemoryRegion *mr, hwaddr addr, MemOp op)
{
    uint64_t v = 0;

    memory_region_dispatch_read(mr, addr, &v, op, MEMTXATTRS_UNSPECIFIED);
    return v;
}

static void c710_dispatch_write(MemoryRegion *mr, hwaddr addr, uint64_t v,
                                MemOp op)
{
    memory_region_dispatch_write(mr, addr, v, op, MEMTXATTRS_UNSPECIFIED);
}

static MemoryRegion *c710_ide(Acorn82C710State *s, int n)
{
    return sysbus_mmio_get_region(SYS_BUS_DEVICE(s->ide), n);
}

/* Printer status: not busy, no ACK, paper, selected, no error */
static uint8_t c710_lpt_status(Acorn82C710State *s)
{
    return 0xdf;
}

static void c710_lpt_ack_cb(void *opaque)
{
    Acorn82C710State *s = opaque;

    qemu_irq_lower(s->out[OUT_LPT]);
}

static void c710_lpt_ctrl(Acorn82C710State *s, uint8_t val)
{
    /* bit 0 is the strobe; the byte goes out when it goes on */
    if ((val & 1) && !(s->lpt_ctrl & 1)) {
        if (qemu_chr_fe_backend_connected(&s->lpt)) {
            qemu_chr_fe_write_all(&s->lpt, &s->lpt_data, 1);
        }
        if (val & 0x10) {
            /* the printer's ACK, if its interrupt is on */
            qemu_irq_raise(s->out[OUT_LPT]);
            timer_mod(s->lpt_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * SCALE_US);
        }
    }
    s->lpt_ctrl = val;
}

uint32_t acorn_82c710_read(Acorn82C710State *s, unsigned port, unsigned size)
{
    port &= 0x3ff;

    if (s->cfg_mode == 5 && port == (s->cfg_addr << 2) + 1) {
        return s->cfg[s->cfg_index];
    }
    if (s->cfg711 == 2 && port == 0x3f1) {
        if (s->cfg_index == 0x0d && s->device_id) {
            return s->device_id;
        }
        return s->cfg[s->cfg_index];
    }
    if (port == 0x1f0) {
        return c710_dispatch_read(c710_ide(s, 0), 0, MO_16);
    }
    if (port > 0x1f0 && port < 0x1f8) {
        return c710_dispatch_read(c710_ide(s, 0), port & 7, MO_8);
    }
    if (port == 0x3f6) {
        return c710_dispatch_read(c710_ide(s, 1), 0, MO_8);
    }
    if (port >= 0x3f2 && port < 0x3f8) {
        return upd72065_read(UPD72065(s->fdc), port & 7);
    }
    if (port >= 0x3f8) {
        return c710_dispatch_read(sysbus_mmio_get_region(
                                      SYS_BUS_DEVICE(s->serial), 0),
                                  port & 7, MO_8);
    }
    switch (port) {
    case 0x278:
        return s->lpt_data;
    case 0x279:
        return c710_lpt_status(s);
    case 0x27a:
        return s->lpt_ctrl | 0xe0;
    }
    qemu_log_mask(LOG_UNIMP, "82c710: read of port 0x%03x\n", port);
    return 0xff;
}

/* The configuration sequence and registers */
static void c710_cfg_write(Acorn82C710State *s, unsigned port, uint8_t val)
{
    switch (s->cfg_mode) {
    case 0:
        if (port == 0x2fa && val == 0x55) {
            s->cfg_mode++;
        }
        break;
    case 1:
        s->cfg_mode = (port == 0x3fa && val == 0xaa) ? 2 : 0;
        break;
    case 2:
        s->cfg_mode = (port == 0x3fa && val == 0x36) ? 3 : 0;
        break;
    case 3:
        if (port == 0x3fa) {
            s->cfg_addr = val;
            s->cfg[15] = val;
            s->cfg_mode = 4;
        } else {
            s->cfg_mode = 0;
        }
        break;
    case 4:
        s->cfg_mode = (port == 0x2fa && val == (uint8_t)~s->cfg_addr) ? 5 : 0;
        break;
    case 5:
        if (port == (s->cfg_addr << 2)) {
            s->cfg_index = val & 15;
        } else if (port == (s->cfg_addr << 2) + 1) {
            s->cfg[s->cfg_index] = val;
            if (s->cfg_index == 15) {
                s->cfg_mode = 0;
            }
        }
        break;
    }
}

/*
 * The 82C711's configuration, which RISC OS 3.10 uses: &55 twice at
 * &3F0 opens it, then &3F0 takes an index and &3F1 the data, and &AA at
 * &3F0 closes it.  True if the write went there.
 */
static bool c711_cfg_write(Acorn82C710State *s, unsigned port, uint8_t val)
{
    if (port == 0x3f0) {
        if (s->cfg711 < 2) {
            s->cfg711 = val == 0x55 ? s->cfg711 + 1 : 0;
        } else if (val == 0xaa) {
            s->cfg711 = 0;
        } else {
            s->cfg_index = val & 15;
        }
        return true;
    }
    if (port == 0x3f1 && s->cfg711 == 2) {
        s->cfg[s->cfg_index] = val;
        return true;
    }
    return false;
}

void acorn_82c710_write(Acorn82C710State *s, unsigned port, uint32_t val,
                        unsigned size)
{
    port &= 0x3ff;

    if (c711_cfg_write(s, port, val)) {
        return;
    }

    if (port == 0x2fa || port == 0x3fa || s->cfg_mode == 5) {
        c710_cfg_write(s, port, val);
    }
    if (port == 0x1f0) {
        c710_dispatch_write(c710_ide(s, 0), 0, val & 0xffff, MO_16);
    } else if (port > 0x1f0 && port < 0x1f8) {
        c710_dispatch_write(c710_ide(s, 0), port & 7, val & 0xff, MO_8);
    } else if (port == 0x3f6) {
        c710_dispatch_write(c710_ide(s, 1), 0, val & 0xff, MO_8);
    } else if (port >= 0x3f2 && port < 0x3f8) {
        upd72065_write(UPD72065(s->fdc), port & 7, val);
    } else if (port >= 0x3f8) {
        c710_dispatch_write(sysbus_mmio_get_region(
                                SYS_BUS_DEVICE(s->serial), 0),
                            port & 7, val & 0xff, MO_8);
    } else if (port == 0x278) {
        s->lpt_data = val;
    } else if (port == 0x27a) {
        c710_lpt_ctrl(s, val);
    } else if (port != 0x2fa && s->cfg_mode != 5) {
        qemu_log_mask(LOG_UNIMP, "82c710: write of port 0x%03x = 0x%02x\n",
                      port, val & 0xff);
    }
}

uint8_t acorn_82c710_dack_read(Acorn82C710State *s, bool tc)
{
    return upd72065_dack_read(UPD72065(s->fdc), tc);
}

void acorn_82c710_dack_write(Acorn82C710State *s, uint8_t val, bool tc)
{
    upd72065_dack_write(UPD72065(s->fdc), val, tc);
}

void acorn_82c710_attach(Acorn82C710State *s, DriveInfo *hd0,
                         DriveInfo *hd1)
{
    mmio_ide_init_drives(s->ide, hd0, hd1);
}

static void c710_forward_irq(void *opaque, int n, int level)
{
    Acorn82C710State *s = opaque;

    qemu_set_irq(s->out[n], level);
}

static void c710_instance_init(Object *obj)
{
    Acorn82C710State *s = ACORN_82C710(obj);

    s->fdc = qdev_new(TYPE_UPD72065);
    object_property_add_child(obj, "fdc", OBJECT(s->fdc));
    object_unref(OBJECT(s->fdc));
    object_property_add_alias(obj, "fdd0", OBJECT(s->fdc), "drive0");
    object_property_add_alias(obj, "fdd1", OBJECT(s->fdc), "drive1");

    s->serial = qdev_new(TYPE_SERIAL_MM);
    object_property_add_child(obj, "serial", OBJECT(s->serial));
    object_unref(OBJECT(s->serial));
    object_property_add_alias(obj, "chardev", OBJECT(s->serial), "chardev");

    s->ide = qdev_new(TYPE_MMIO_IDE);
    object_property_add_child(obj, "ide", OBJECT(s->ide));
    object_unref(OBJECT(s->ide));
}

static void c710_realize(DeviceState *dev, Error **errp)
{
    Acorn82C710State *s = ACORN_82C710(dev);
    qemu_irq *fwd;

    for (int i = 0; i < ARRAY_SIZE(s->out); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->out[i]);
    }
    fwd = qemu_allocate_irqs(c710_forward_irq, s, ARRAY_SIZE(s->out));

    if (!sysbus_realize(SYS_BUS_DEVICE(s->fdc), errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(s->fdc), 0, fwd[OUT_FDC]);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->fdc), 1, fwd[OUT_FDRQ]);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->fdc), 2, fwd[OUT_INDEX]);

    /* a 16450 on a 1.8432 MHz clock */
    qdev_prop_set_uint32(s->serial, "baudbase", 115200);
    qdev_prop_set_uint8(s->serial, "endianness", DEVICE_LITTLE_ENDIAN);
    if (!sysbus_realize(SYS_BUS_DEVICE(s->serial), errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(s->serial), 0, fwd[OUT_SERIAL]);

    /*
     * Drives keep an interrupt pending while nIEN masks it: ADFS writes
     * the next sector with nIEN set, and its end would be lost.
     */
    qdev_prop_set_bit(s->ide, "strict-ata", true);
    /*
     * RISC OS 3.7's ADFS leaves a transfer unread and goes on; its CD
     * driver asks for SFF-8020's READ HEADER and MODE SELECT.
     */
    qdev_prop_set_bit(s->ide, "regs-during-drq", true);
    qdev_prop_set_bit(s->ide, "atapi-sff8020", true);
    /* mmio-ide takes its IRQ line as it realizes: connect it first */
    sysbus_connect_irq(SYS_BUS_DEVICE(s->ide), 0, fwd[OUT_IDE]);
    if (!sysbus_realize(SYS_BUS_DEVICE(s->ide), errp)) {
        return;
    }

    s->lpt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, c710_lpt_ack_cb, s);
}

static void c710_reset(DeviceState *dev)
{
    Acorn82C710State *s = ACORN_82C710(dev);

    memcpy(s->cfg, cfg_defaults, sizeof(s->cfg));
    s->cfg_mode = 0;
    s->cfg711 = 0;
    s->cfg_index = 0;
    s->cfg_addr = 0xe4;          /* configuration registers at &390 */
    s->lpt_ctrl = 0;
}

/* A saved state is the guest's to shape: keep its indices in range */
static int c710_post_load(void *opaque, int version_id)
{
    Acorn82C710State *s = opaque;

    if (s->cfg_index >= ARRAY_SIZE(s->cfg)) {
        return -EINVAL;
    }

    return 0;
}

static const VMStateDescription vmstate_c710 = {
    .name = "acorn-82c710",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = c710_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(lpt_data, Acorn82C710State),
        VMSTATE_UINT8(lpt_ctrl, Acorn82C710State),
        VMSTATE_UINT8(cfg_mode, Acorn82C710State),
        VMSTATE_UINT8(cfg711, Acorn82C710State),
        VMSTATE_UINT8(cfg_index, Acorn82C710State),
        VMSTATE_UINT8(cfg_addr, Acorn82C710State),
        VMSTATE_UINT8_ARRAY(cfg, Acorn82C710State, 16),
        VMSTATE_TIMER_PTR(lpt_timer, Acorn82C710State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property c710_properties[] = {
    DEFINE_PROP_CHR("lpt", Acorn82C710State, lpt),
    /*
     * What configuration register &0D reads: 0 on the 82C710/711, &65 on
     * the SMC FDC37C665 of the Risc PC, whose kernel (from RISC OS 3.6)
     * looks for it before it tells ADFS that there is IDE.
     */
    DEFINE_PROP_UINT8("device-id", Acorn82C710State, device_id, 0),
};

static void c710_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = c710_realize;
    device_class_set_legacy_reset(dc, c710_reset);
    dc->vmsd = &vmstate_c710;
    device_class_set_props(dc, c710_properties);
    /* the board wires it up */
    dc->user_creatable = false;
}

static const TypeInfo c710_info = {
    .name = TYPE_ACORN_82C710,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Acorn82C710State),
    .instance_init = c710_instance_init,
    .class_init = c710_class_init,
};

static void c710_register_types(void)
{
    type_register_static(&c710_info);
}

type_init(c710_register_types)
