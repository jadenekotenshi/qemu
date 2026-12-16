/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ISA Tseng Labs ET3000 and ET4000 Super VGAs, the extended registers that
 * their high-resolution modes use, on QEMU's VGA core.
 *
 * ET3000 cards of 1988-1990: Orchid Designer and ProDesigner, Genoa Super
 * VGA 5200-5400, STB VGA Extra/EM, Techmar VGA AD, Quadram Spectra.
 *
 * ET3000: ATC 16h bit 4 (high resolution) makes each character clock 16
 * pixels: the display width, the row offset and the start address double.
 * CRTC 23h bit 1 is start address bit 16, CRTC 25h bit 2 is vertical
 * display end bit 10 and bit 7 interlace. The CRTC has 17 address bits, so
 * a plane is 128K, not 64K. Port 3CDh selects 64K segments.
 *
 * ET4000: 1 MB. 256-colour modes up to 1024x768 are packed pixels (chain 4
 * with linear addresses), one byte a pixel when ATC 10h bit 6 (pixel clock
 * / 2) is off. Port 3CDh bits 3-0 select the 64K write segment and bits
 * 7-4 the read segment. CRTC 33h bits 1-0 are start address bits 17-16,
 * CRTC 35h bit 2 is vertical display end bit 10 and bit 7 interlace, CRTC
 * 3Fh bit 7 is row offset bit 8. vgamem_mb=2 gives 2 MB, and port 3CBh
 * bits 1-0 and 5-4 then add write and read segment bits 5-4, as on the
 * ET4000/W32 (1280x1024 in 256 colours needs 1.25 MB). The KEY sequence
 * (3BFh, 3D8h) is taken and not needed: the registers are always open.
 *
 * Register meanings as in 86Box src/video/vid_et3000.c and vid_et4000.c:
 * Copyright 2016-2018 Miran Grca.
 *
 * Not done: the ET3000's 256-colour high-resolution modes and separate
 * read and write segments, 128K segments, clock selection, the ET4000's
 * 15/16-bit colour (Sierra DAC) and linear memory above 1 MB (CRTC 36h).
 * No vendor option ROM is included; QEMU's VGA BIOS is the default,
 * romfile= loads another.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "vga_int.h"
#include "vga_regs.h"

#define TYPE_ET3000 "et3000"
#define TYPE_ET4000 "et4000"
OBJECT_DECLARE_SIMPLE_TYPE(ET3000State, ET3000)

#define ET3000_ATC_MISC     0x16 /* bit 4: high resolution */
#define ET3000_ATC_17       0x17
#define ET3000_CRTC_RAS_CAS 0x23 /* bit 1: start address bit 16 */
#define ET3000_CRTC_OVF_HI  0x25 /* bit 2: VDE bit 10, bit 7: interlace */
#define ET4000_CRTC_START   0x33 /* bits 1-0: start address bits 17-16 */
#define ET4000_CRTC_OVF_HI  0x35 /* bit 2: VDE bit 10, bit 7: interlace */
#define ET4000_CRTC_HOVF    0x3f /* bit 7: row offset bit 8 */

struct ET3000State {
    ISADevice parent_obj;
    VGACommonState vga;
    MemoryRegion ports;
    MemoryRegion bank;   /* ET4000: A0000-AFFFF while read != write segment */
    char *romfile;
    bool et4000;
    void (*vga_params)(VGACommonState *, VGADisplayParams *);
    void (*vga_resolution)(VGACommonState *, int *, int *);
    uint8_t atc[2];      /* ATC 16h, 17h */
    uint8_t sr[2];       /* TS 06h, 07h */
    uint8_t segment;     /* 3CDh */
    uint8_t segment_hi;  /* 3CBh (ET4000 with 2 MB) */
    uint32_t read_offset;
    uint32_t write_offset;
};

static ET3000State *et3000_of(VGACommonState *vga)
{
    return container_of(vga, ET3000State, vga);
}

static bool et3000_highres(ET3000State *s)
{
    /* ET3000, 16 and 4 colours only: the 256-colour modes are not done. */
    return !s->et4000 && (s->atc[0] & 0x10) &&
           ((s->vga.gr[VGA_GFX_MODE] >> 5) & 3) < 2;
}

static void et3000_params(VGACommonState *vga, VGADisplayParams *params)
{
    ET3000State *s = et3000_of(vga);

    s->vga_params(vga, params);
    if (s->et4000) {
        params->start_addr |= (vga->cr[ET4000_CRTC_START] & 3) << 16;
        params->line_offset |= (vga->cr[ET4000_CRTC_HOVF] & 0x80) << 4;
        return;
    }
    params->start_addr |= (vga->cr[ET3000_CRTC_RAS_CAS] & 2) << 15;
    if (et3000_highres(s)) {
        params->line_offset <<= 1;
        params->start_addr <<= 1;
    }
}

static void et3000_resolution(VGACommonState *vga, int *width, int *height)
{
    ET3000State *s = et3000_of(vga);
    uint8_t ovf = vga->cr[s->et4000 ? ET4000_CRTC_OVF_HI : ET3000_CRTC_OVF_HI];

    s->vga_resolution(vga, width, height);
    if (ovf & 4) {
        *height += 0x400;
    }
    if (ovf & 0x80) {
        /* The CRTC counts lines per field; memory holds whole frames. */
        *height *= 2;
    }
    if (et3000_highres(s)) {
        *width *= 2;
    }
}

static int et4000_get_bpp(VGACommonState *vga)
{
    /*
     * 256 colours with the full pixel clock: one byte a pixel. With ATC 10h
     * bit 6 on (mode 13h) the core draws each byte twice, as a VGA does.
     */
    if (((vga->gr[VGA_GFX_MODE] >> 5) & 3) >= 2 &&
        !(vga->ar[VGA_ATC_MODE] & 0x40)) {
        return 8;
    }
    return 0;
}

static void et3000_update_bank(ET3000State *s)
{
    VGACommonState *vga = &s->vga;
    unsigned segs = vga->vram_size >> 16;
    unsigned rd, wr;
    bool split;

    if (!s->et4000) {
        /*
         * Bits 7-6 = 01: 64K segments at A0000, bits 2-0 the write segment.
         * QEMU's VGA core has one bank for reads and writes and applies it
         * only to the 64K map (GR06 memory map 1).
         */
        vga_set_bank_offset(vga, ((s->segment >> 6) & 3) == 1 ?
                                 (s->segment & 7) << 16 : 0);
        return;
    }
    wr = ((s->segment & 0x0f) | (s->segment_hi & 0x03) << 4) & (segs - 1);
    rd = ((s->segment >> 4) | (s->segment_hi & 0x30)) & (segs - 1);
    s->read_offset = rd << 16;
    s->write_offset = wr << 16;
    vga_set_bank_offset(vga, s->write_offset);
    /*
     * The core's bank serves both reads and writes. Packed pixels with two
     * segments (a copy from one part of the screen to another) go through
     * this window instead. Planar modes use the write segment for both.
     */
    split = rd != wr && (vga->sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) &&
            ((vga->gr[VGA_GFX_MISC] >> 2) & 3) == 1;
    memory_region_set_enabled(&s->bank, split);
}

static uint64_t et4000_bank_read(void *opaque, hwaddr addr, unsigned size)
{
    ET3000State *s = opaque;

    return s->vga.vram_ptr[(s->read_offset + addr) & (s->vga.vram_size - 1)];
}

static void et4000_bank_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    ET3000State *s = opaque;
    uint32_t off = (s->write_offset + addr) & (s->vga.vram_size - 1);

    if (s->vga.sr[VGA_SEQ_PLANE_WRITE] & (1 << (off & 3))) {
        s->vga.vram_ptr[off] = val;
        memory_region_set_dirty(&s->vga.vram, off, 1);
    }
}

static const MemoryRegionOps et4000_bank_ops = {
    .read = et4000_bank_read,
    .write = et4000_bank_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static bool et3000_port_valid(ET3000State *s, unsigned port)
{
    if (s->et4000 && (port == 0x3bf || port == 0x3d8)) {
        return true;    /* KEY */
    }
    return port == 0x3b4 || port == 0x3b5 || port == 0x3ba ||
           (port >= 0x3c0 && port <= 0x3cf) ||
           port == 0x3d4 || port == 0x3d5 || port == 0x3da;
}

static uint64_t et3000_port_read(void *opaque, hwaddr addr, unsigned size)
{
    ET3000State *s = opaque;
    VGACommonState *vga = &s->vga;
    unsigned port = 0x3b0 + addr;
    unsigned index;

    if (!et3000_port_valid(s, port)) {
        return 0xff;
    }
    switch (port) {
    case 0x3bf:
    case 0x3d8:
        return 0xff;
    case 0x3c1:
        index = vga->ar_index & 0x1f;
        if (index == ET3000_ATC_MISC || index == ET3000_ATC_17) {
            return s->atc[index - ET3000_ATC_MISC];
        }
        break;
    case 0x3c5:
        if (vga->sr_index == 6 || vga->sr_index == 7) {
            return s->sr[vga->sr_index - 6];
        }
        break;
    case 0x3cb:
        if (s->et4000) {
            return s->segment_hi;
        }
        break;
    case 0x3cd:
        return s->segment;
    }
    return vga_ioport_read(vga, port);
}

static void et3000_port_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    ET3000State *s = opaque;
    VGACommonState *vga = &s->vga;
    unsigned port = 0x3b0 + addr;
    unsigned index;

    if (!et3000_port_valid(s, port)) {
        return;
    }
    val &= 0xff;
    switch (port) {
    case 0x3bf:
    case 0x3d8:
        return;
    case 0x3c0:
        index = vga->ar_index & 0x1f;
        if (vga->ar_flip_flop &&
            (index == ET3000_ATC_MISC || index == ET3000_ATC_17)) {
            s->atc[index - ET3000_ATC_MISC] = val;
        }
        break;
    case 0x3c5:
        if (vga->sr_index == 6 || vga->sr_index == 7) {
            s->sr[vga->sr_index - 6] = val;
            return;
        }
        break;
    case 0x3cb:
        if (s->et4000) {
            s->segment_hi = val;
            et3000_update_bank(s);
            return;
        }
        break;
    case 0x3cd:
        s->segment = val;
        et3000_update_bank(s);
        return;
    }
    vga_ioport_write(vga, port, val);
    if (s->et4000 && (port == 0x3c5 || port == 0x3cf)) {
        /* SR04 (chain 4) and GR06 (memory map) decide the read window. */
        et3000_update_bank(s);
    }
}

static const MemoryRegionOps et3000_port_ops = {
    .read = et3000_port_read,
    .write = et3000_port_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 2 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static void et3000_reset(DeviceState *dev)
{
    ET3000State *s = ET3000(dev);

    vga_common_reset(&s->vga);
    memset(s->atc, 0, sizeof(s->atc));
    memset(s->sr, 0, sizeof(s->sr));
    s->segment = 0;
    s->segment_hi = 0;
    if (s->et4000) {
        et3000_update_bank(s);
    }
}

static void et3000_realize(DeviceState *dev, Error **errp)
{
    ET3000State *s = ET3000(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    VGACommonState *vga = &s->vga;
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion *lowmem;

    if (!vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    if (s->et4000) {
        /* 256K a plane with 1 MB; packed pixels reach all of it. */
        vga->plane_addr_mask = vga->vram_size - 1;
        vga->get_bpp = et4000_get_bpp;
    } else {
        /* 17 CRTC address bits: 128K a plane, 1024x768 in 16 colours. */
        vga->plane_addr_mask = 512 * KiB - 1;
    }
    if (rom_add_vga(s->romfile ? s->romfile : VGABIOS_FILENAME) < 0) {
        error_setg(errp, "could not load VGA BIOS '%s'",
                   s->romfile ? s->romfile : VGABIOS_FILENAME);
        return;
    }
    s->vga_params = vga->get_params;
    s->vga_resolution = vga->get_resolution;
    vga->get_params = et3000_params;
    vga->get_resolution = et3000_resolution;

    vga->legacy_address_space = isa_address_space(isa);
    lowmem = vga_init_io(vga, OBJECT(dev), &vga_ports, &vbe_ports);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                        lowmem, 1);
    memory_region_set_coalescing(lowmem);
    if (s->et4000) {
        /* Above the core's chain 4 alias (priority 2). */
        memory_region_init_io(&s->bank, OBJECT(dev), &et4000_bank_ops, s,
                              "et4000-bank", 64 * KiB);
        memory_region_set_enabled(&s->bank, false);
        memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                            &s->bank, 3);
    }
    /* No VBE: the ET3000 and ET4000 have none. */
    memory_region_init_io(&s->ports, OBJECT(dev), &et3000_port_ops, s,
                          s->et4000 ? "et4000-vga" : "et3000-vga", 0x30);
    memory_region_add_subregion(isa_address_space_io(isa), 0x3b0, &s->ports);
    vga->con = qemu_graphic_console_create(dev, 0, vga->hw_ops, vga);
}

static int et3000_post_load(void *opaque, int version_id)
{
    et3000_update_bank(opaque);
    return 0;
}

static const VMStateDescription et3000_vmstate = {
    .name = TYPE_ET3000,
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = et3000_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(vga, ET3000State, 0, vmstate_vga_common,
                       VGACommonState),
        VMSTATE_UINT8_ARRAY(atc, ET3000State, 2),
        VMSTATE_UINT8_ARRAY(sr, ET3000State, 2),
        VMSTATE_UINT8(segment, ET3000State),
        VMSTATE_UINT8_V(segment_hi, ET3000State, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property et3000_properties[] = {
    /*
     * The ET3000 cards had 512K, the ET4000 ones 1 MB (the ET4000/W32 up to
     * 4 MB); QEMU's VGA core counts whole MiB.
     */
    DEFINE_PROP_UINT32("vgamem_mb", ET3000State, vga.vram_size_mb, 1),
    DEFINE_PROP_STRING("romfile", ET3000State, romfile),
};

static void et3000_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = et3000_realize;
    dc->vmsd = &et3000_vmstate;
    device_class_set_legacy_reset(dc, et3000_reset);
    device_class_set_props(dc, et3000_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static void et4000_instance_init(Object *obj)
{
    ET3000(obj)->et4000 = true;
}

static const TypeInfo et3000_info = {
    .name = TYPE_ET3000,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(ET3000State),
    .class_init = et3000_class_init,
};

static const TypeInfo et4000_info = {
    .name = TYPE_ET4000,
    .parent = TYPE_ET3000,
    .instance_init = et4000_instance_init,
};

static void et3000_register_types(void)
{
    type_register_static(&et3000_info);
    type_register_static(&et4000_info);
}

type_init(et3000_register_types)
