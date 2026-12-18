/*
 * Apple Macintosh II Video Card ("Toby", TFB 1.x and a Bt453 RAMDAC)
 *
 * The first NuBus video card of the Mac II: 512 KB of VRAM and 640x480 at
 * 1, 2, 4 or 8 bits per pixel, 1024 pixels to a row of VRAM. A/UX 0.7
 * drives it itself (its NGC driver) and knows no other card.
 *
 * Slot space, as A/UX 0.7's struct ngc places it:
 *   0x000000  VRAM, 512 KB
 *   0x080000  TFB timing registers, 16, one every 4 bytes, repeated
 *   0x090000  Bt453: +0x14 and +0x1c address, +0x18 palette (R, G, B)
 *   0x0a0000  write: clear the VBL interrupt and enable it
 *             (with address bit 2 set: disable it)
 *   0x0d0000  read: 0 in vertical blanking, else 0xff
 *   0x0e0000  write: disable the VBL interrupt
 *   0xffc000  Declaration ROM, 4 KB on byte lane 0
 *
 * The card inverts all data: VRAM, TFB registers and the RAMDAC see the
 * complement of what the CPU writes. VRAM keeps what the CPU wrote here
 * and the display inverts it. A pixel value goes to the top bits of the
 * CLUT index, so 1 bit per pixel uses entries 0x00 and 0x80.
 *
 * The register map and the data inversion follow MAME's
 * src/devices/bus/nubus/nubus_m2video.cpp (BSD-3-Clause, copyright-holders:
 * R. Belmont). The card makes its own Declaration ROM: a board sResource
 * and a video sResource without a driver, so Mac OS does not use the card.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/nubus/nubus.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "migration/vmstate.h"

#define TYPE_NUBUS_TOBY "nubus-toby"
OBJECT_DECLARE_SIMPLE_TYPE(NubusTobyState, NUBUS_TOBY)

#define TOBY_VRAM_SIZE  (512 * KiB)
#define TOBY_REGS_OFS   0x080000
#define TOBY_REGS_SIZE  0x070000
#define TOBY_ROM_BYTES  0x1000
#define TOBY_ROM_SIZE   (TOBY_ROM_BYTES * 4)
#define TOBY_WIDTH      640
#define TOBY_HEIGHT     480
#define TOBY_BOARD_ID   0x0001

/* about 66.7 Hz, 45 of 525 lines in vertical blanking */
#define TOBY_FRAME_NS   15000000
#define TOBY_VBL_NS     (TOBY_FRAME_NS / 525 * 45)

#define TFB_MISC2       15

struct NubusTobyState {
    NubusDevice parent_obj;

    MemoryRegion vram;
    MemoryRegion regs;
    MemoryRegion rom;
    QemuConsole *con;
    QEMUTimer *vbl_timer;
    uint8_t *vram_ptr;

    uint8_t tfb[16];
    uint8_t mode;
    uint8_t clut_addr;
    uint8_t clut_step;
    uint8_t clut_rgb[3];
    uint8_t clut[256 * 3];
    uint32_t palette[256];
    uint8_t vbl_disable;
    uint8_t irq;
};

static uint32_t toby_rowbytes(NubusTobyState *s)
{
    return 128 << s->mode;
}

static void toby_invalidate(void *opaque)
{
    NubusTobyState *s = opaque;

    memory_region_set_dirty(&s->vram, 0, TOBY_VRAM_SIZE);
}

static void toby_set_irq(NubusTobyState *s, int level)
{
    s->irq = level;
    nubus_set_irq(NUBUS_DEVICE(s), level);
}

static void toby_vbl(void *opaque)
{
    NubusTobyState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!s->vbl_disable) {
        toby_set_irq(s, 1);
    }
    timer_mod(s->vbl_timer, (now + TOBY_FRAME_NS) / TOBY_FRAME_NS *
              TOBY_FRAME_NS);
}

static bool toby_in_vbl(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % TOBY_FRAME_NS <
           TOBY_VBL_NS;
}

static void toby_clut_entry(NubusTobyState *s, int i)
{
    s->palette[i] = rgb_to_pixel32(s->clut[i * 3], s->clut[i * 3 + 1],
                                   s->clut[i * 3 + 2]);
}

/* Registers */

static uint64_t toby_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    NubusTobyState *s = opaque;
    hwaddr ofs = addr + TOBY_REGS_OFS;
    uint8_t v = 0xff;

    switch (ofs & 0xff0000) {
    case 0x090000:
        switch ((ofs >> 2) & 3) {
        case 1:
        case 3:
            v = ~s->clut_addr;
            break;
        case 2:
            v = ~s->clut[s->clut_addr * 3 + s->clut_step];
            if (++s->clut_step == 3) {
                s->clut_step = 0;
                s->clut_addr++;
            }
            break;
        }
        break;
    case 0x0d0000:
        v = toby_in_vbl() ? 0 : 0xff;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "nubus-toby: read at 0x%" HWADDR_PRIx "\n",
                      ofs);
    }
    return size == 1 ? v : size == 2 ? v * 0x0101u : v * 0x01010101u;
}

static void toby_regs_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NubusTobyState *s = opaque;
    hwaddr ofs = addr + TOBY_REGS_OFS;
    uint8_t v = ~(val >> ((size - 1) * 8));   /* the byte at the address */
    int n;

    switch (ofs & 0xff0000) {
    case 0x080000:
        n = (ofs >> 2) & 15;
        s->tfb[n] = v;
        if (n == TFB_MISC2 && s->mode != ((v >> 4) & 3)) {
            s->mode = (v >> 4) & 3;
            toby_invalidate(s);
        }
        break;
    case 0x090000:
        switch ((ofs >> 2) & 3) {
        case 1:
        case 3:
            s->clut_addr = v;
            s->clut_step = 0;
            break;
        case 2:
            s->clut_rgb[s->clut_step++] = v;
            if (s->clut_step == 3) {
                memcpy(&s->clut[s->clut_addr * 3], s->clut_rgb, 3);
                toby_clut_entry(s, s->clut_addr);
                s->clut_step = 0;
                s->clut_addr++;
                toby_invalidate(s);
            }
            break;
        }
        break;
    case 0x0a0000:
        if (ofs & 4) {
            s->vbl_disable = 1;
        } else {
            s->vbl_disable = 0;
            toby_set_irq(s, 0);
        }
        break;
    case 0x0b0000:      /* interlace on and off: the display ignores it */
    case 0x0c0000:
        break;
    case 0x0e0000:
        s->vbl_disable = 1;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "nubus-toby: write at 0x%" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", ofs, val);
    }
}

static const MemoryRegionOps toby_regs_ops = {
    .read = toby_regs_read,
    .write = toby_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* Display */

static bool toby_update_display(void *opaque)
{
    NubusTobyState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    DirtyBitmapSnapshot *snap;
    uint32_t rb = toby_rowbytes(s);
    int bpp = 1 << s->mode;
    int y, ymin = -1;

    if (surface_width(surface) != TOBY_WIDTH ||
        surface_height(surface) != TOBY_HEIGHT) {
        qemu_console_resize(s->con, TOBY_WIDTH, TOBY_HEIGHT);
        surface = qemu_console_surface(s->con);
        toby_invalidate(s);
    }

    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, TOBY_VRAM_SIZE,
                                                  DIRTY_MEMORY_VGA);
    for (y = 0; y < TOBY_HEIGHT; y++) {
        const uint8_t *src = s->vram_ptr + y * rb;
        uint32_t *d;
        int x;

        if (!memory_region_snapshot_get_dirty(&s->vram, snap, y * rb, rb)) {
            if (ymin >= 0) {
                qemu_console_update(s->con, 0, ymin, TOBY_WIDTH, y - ymin);
                ymin = -1;
            }
            continue;
        }
        if (ymin < 0) {
            ymin = y;
        }
        d = (uint32_t *)(surface_data(surface) + y * surface_stride(surface));
        for (x = 0; x < TOBY_WIDTH; x++) {
            int bit = x * bpp;
            uint8_t px = (uint8_t)~src[bit >> 3] << (bit & 7);

            d[x] = s->palette[px & ~(0xff >> bpp)];
        }
    }
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, TOBY_WIDTH, TOBY_HEIGHT - ymin);
    }
    g_free(snap);
    return true;
}

static const GraphicHwOps toby_gfx_ops = {
    .invalidate = toby_invalidate,
    .gfx_update = toby_update_display,
};

/* Declaration ROM, 4 KB of bytes; the sResource directory at its start */

typedef struct {
    uint8_t b[TOBY_ROM_BYTES];
    uint32_t pos;
} TobyRom;

static void tr_u8(TobyRom *r, uint8_t v)
{
    r->b[r->pos++] = v;
}

static void tr_u16(TobyRom *r, uint16_t v)
{
    tr_u8(r, v >> 8);
    tr_u8(r, v);
}

static void tr_u32(TobyRom *r, uint32_t v)
{
    tr_u16(r, v >> 16);
    tr_u16(r, v);
}

static void tr_ofs(TobyRom *r, uint8_t id, uint32_t target)
{
    tr_u32(r, (id << 24) | ((target - r->pos) & 0xffffff));
}

static void tr_dat(TobyRom *r, uint8_t id, uint32_t val)
{
    tr_u32(r, (id << 24) | (val & 0xffffff));
}

static uint32_t tr_cstr(TobyRom *r, const char *str)
{
    uint32_t at = r->pos;

    memcpy(&r->b[r->pos], str, strlen(str) + 1);
    r->pos += strlen(str) + 1;
    return at;
}

static void toby_make_rom(uint8_t *rom)
{
    TobyRom rr = { .pos = 12 }, *r = &rr;
    uint32_t board_name, video_name, vendor, board_type, video_type;
    uint32_t vendor_info, board, video, hdr, crc, i;

    board_name = tr_cstr(r, "Macintosh II Video Card");
    video_name = tr_cstr(r, "Display_Video_Apple_Toby");
    vendor = tr_cstr(r, "Apple Computer");
    r->pos = ROUND_UP(r->pos, 4);

    board_type = r->pos;
    tr_u16(r, 0x0001);              /* catBoard */
    tr_u16(r, 0x0000);              /* typeBoard */
    tr_u32(r, 0);
    video_type = r->pos;
    tr_u16(r, 0x0003);              /* catDisplay */
    tr_u16(r, 0x0001);              /* typeVideo */
    tr_u16(r, 0x0001);              /* drSwApple */
    tr_u16(r, TOBY_BOARD_ID);       /* drHwTFB */

    vendor_info = r->pos;
    tr_ofs(r, 1, vendor);           /* vendorId */
    tr_u32(r, 0xff000000);

    board = r->pos;
    tr_ofs(r, 1, board_type);       /* sRsrcType */
    tr_ofs(r, 2, board_name);       /* sRsrcName */
    tr_dat(r, 32, TOBY_BOARD_ID);   /* boardId */
    tr_ofs(r, 36, vendor_info);     /* vendorInfo */
    tr_u32(r, 0xff000000);

    video = r->pos;
    tr_ofs(r, 1, video_type);       /* sRsrcType */
    tr_ofs(r, 2, video_name);       /* sRsrcName */
    tr_dat(r, 8, 1);                /* sRsrcHWDevId */
    tr_u32(r, 0xff000000);

    /* the directory, at the start: the offset A/UX 0.7 looks for */
    r->pos = 0;
    tr_ofs(r, 1, board);
    tr_ofs(r, 128, video);
    tr_u32(r, 0xff000000);

    /* the format block, in the last 20 bytes */
    hdr = r->pos = TOBY_ROM_BYTES - 20;
    tr_ofs(r, 0, 0);                /* fhDirOffset: 0x00fff014 */
    tr_u32(r, TOBY_ROM_BYTES);      /* fhLength */
    tr_u32(r, 0);                   /* fhCRC, below */
    tr_u8(r, 1);                    /* fhROMRev */
    tr_u8(r, 1);                    /* fhFormat: appleFormat */
    tr_u32(r, 0x5a932bc7);          /* fhTstPat */
    tr_u8(r, 0);                    /* fhReserved */
    tr_u8(r, 0xe1);                 /* fhByteLanes: lane 0 */

    crc = 0;
    for (i = 0; i < TOBY_ROM_BYTES; i++) {
        crc = (crc << 1) | (crc >> 31);
        if (i < hdr + 8 || i >= hdr + 12) {
            crc += r->b[i];
        }
    }
    stl_be_p(&r->b[hdr + 8], crc);

    /* byte lane 0: each byte at an address that is a multiple of 4 */
    memset(rom, 0xff, TOBY_ROM_SIZE);
    for (i = 0; i < TOBY_ROM_BYTES; i++) {
        rom[i * 4] = r->b[i];
    }
}

static DeviceRealize toby_parent_realize;

static void toby_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    NubusTobyState *s = NUBUS_TOBY(dev);
    NubusDevice *nd = NUBUS_DEVICE(dev);

    toby_parent_realize(dev, errp);
    if (*errp) {
        return;
    }

    memory_region_init_ram(&s->vram, OBJECT(dev), "nubus-toby-vram",
                           TOBY_VRAM_SIZE, errp);
    if (*errp) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);
    memory_region_add_subregion(&nd->slot_mem, 0, &s->vram);

    memory_region_init_io(&s->regs, OBJECT(dev), &toby_regs_ops, s,
                          "nubus-toby-regs", TOBY_REGS_SIZE);
    memory_region_add_subregion(&nd->slot_mem, TOBY_REGS_OFS, &s->regs);

    memory_region_init_rom(&s->rom, OBJECT(dev), "nubus-toby-rom",
                           TOBY_ROM_SIZE, errp);
    if (*errp) {
        return;
    }
    toby_make_rom(memory_region_get_ram_ptr(&s->rom));
    memory_region_add_subregion(&nd->slot_mem, NUBUS_SLOT_SIZE - TOBY_ROM_SIZE,
                                &s->rom);

    s->con = qemu_graphic_console_create(dev, 0, &toby_gfx_ops, s);
    qemu_console_resize(s->con, TOBY_WIDTH, TOBY_HEIGHT);

    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, toby_vbl, s);
    timer_mod(s->vbl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              TOBY_FRAME_NS);
}

static void toby_reset(DeviceState *dev)
{
    NubusTobyState *s = NUBUS_TOBY(dev);
    int i;

    memset(s->tfb, 0, sizeof(s->tfb));
    s->mode = 0;
    s->clut_addr = 0;
    s->clut_step = 0;
    /* until the guest loads the CLUT: black and white at 1 bit */
    for (i = 0; i < 256; i++) {
        memset(&s->clut[i * 3], i & 0x80 ? 0xff : 0, 3);
        toby_clut_entry(s, i);
    }
    s->vbl_disable = 1;
    toby_set_irq(s, 0);
    if (s->vram_ptr) {
        memset(s->vram_ptr, 0, TOBY_VRAM_SIZE);
        toby_invalidate(s);
    }
}

static int toby_post_load(void *opaque, int version_id)
{
    NubusTobyState *s = opaque;
    int i;

    for (i = 0; i < 256; i++) {
        toby_clut_entry(s, i);
    }
    nubus_set_irq(NUBUS_DEVICE(s), s->irq);
    toby_invalidate(s);
    return 0;
}

static const VMStateDescription vmstate_toby = {
    .name = "nubus-toby",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = toby_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(tfb, NubusTobyState, 16),
        VMSTATE_UINT8(mode, NubusTobyState),
        VMSTATE_UINT8(clut_addr, NubusTobyState),
        VMSTATE_UINT8(clut_step, NubusTobyState),
        VMSTATE_UINT8_ARRAY(clut_rgb, NubusTobyState, 3),
        VMSTATE_UINT8_ARRAY(clut, NubusTobyState, 256 * 3),
        VMSTATE_UINT8(vbl_disable, NubusTobyState),
        VMSTATE_UINT8(irq, NubusTobyState),
        VMSTATE_TIMER_PTR(vbl_timer, NubusTobyState),
        VMSTATE_END_OF_LIST()
    }
};

static void toby_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    toby_parent_realize = dc->realize;
    dc->realize = toby_realize;
    dc->desc = "Apple Macintosh II Video Card (Toby)";
    device_class_set_legacy_reset(dc, toby_reset);
    dc->vmsd = &vmstate_toby;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo toby_type_info = {
    .name = TYPE_NUBUS_TOBY,
    .parent = TYPE_NUBUS_DEVICE,
    .instance_size = sizeof(NubusTobyState),
    .class_init = toby_class_init,
};

static void toby_register_types(void)
{
    type_register_static(&toby_type_info);
}

type_init(toby_register_types)
