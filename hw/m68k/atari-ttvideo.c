/*
 * Atari TT030 video (the TT shifter)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After the Atari TT030 Hardware Reference Manual and Hatari's video.c
 * (GPLv2+). Six modes, the screen in ST-RAM as interleaved bit planes:
 *
 *   mode  name     size        planes   shown as
 *   0     ST low   320 x 200   4        640 x 400 (pixels doubled)
 *   1     ST mid   640 x 200   2        640 x 400 (lines doubled)
 *   2     ST high  640 x 400   1        640 x 400
 *   4     TT mid   640 x 480   4        640 x 480
 *   6     TT high  1280 x 960  1        1280 x 960
 *   7     TT low   320 x 480   8        640 x 480 (pixels doubled)
 *
 * Region 0 at 0xff8200 (the shifter registers, see video_io_ok() for
 * the bytes that answer), region 1 at 0xff8400: the 256 TT palette
 * registers, 0x0RGB. The 16 ST palette registers at 0xff8240 show the
 * TT bank that 0xff8263 selects.
 *
 * GPIO out "vbl" pulses at the start of each frame.
 *
 * For lemu's mouse tools it reports TOS's pointer as a hardware cursor
 * (see video_cursor_state()), so they move it in a closed loop.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/atari.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "../display/framebuffer.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariTTVideoState, ATARI_TTVIDEO)

enum {
    ST_LOW = 0, ST_MID = 1, ST_HIGH = 2, TT_MID = 4, TT_HIGH = 6, TT_LOW = 7
};

typedef struct VideoMode {
    int width, height, planes;
    int xs, ys;                 /* the scale on the host */
    int hz;
} VideoMode;

static const VideoMode modes[8] = {
    [ST_LOW]  = { 320, 200, 4, 2, 2, 60 },
    [ST_MID]  = { 640, 200, 2, 1, 2, 60 },
    [ST_HIGH] = { 640, 400, 1, 1, 1, 71 },
    [3]       = { 640, 400, 1, 1, 1, 71 },
    [TT_MID]  = { 640, 480, 4, 1, 1, 60 },
    [5]       = { 640, 480, 4, 1, 1, 60 },
    [TT_HIGH] = { 1280, 960, 1, 1, 1, 71 },
    [TT_LOW]  = { 320, 480, 8, 2, 1, 60 },
};

struct AtariTTVideoState {
    SysBusDevice parent_obj;

    MemoryRegion regs_mr;
    MemoryRegion pal_mr;
    QemuConsole *con;
    MemoryRegionSection fbsection;
    QEMUTimer *vbl_timer;
    qemu_irq vbl;
    bool mono;                  /* a monochrome monitor (property) */

    uint32_t base;              /* the screen address */
    uint8_t sync;
    uint8_t st_res;
    uint8_t tt_mode;            /* 0xff8262: mode and special bits */
    uint8_t tt_bank;            /* 0xff8263: ST palette bank */
    uint8_t fine[2];            /* 0xff8264-5 */
    uint16_t pal[256];
    int64_t frame_start;

    /* what the last update drew */
    bool invalidate;
    uint32_t drawn_base;
    int drawn_mode;
    uint32_t colours[256];
    int out_w, out_h;
    uint32_t la_base;           /* TOS's Line-A variables, if found */
    int64_t la_next_ms;         /* ... look for them again from then */
};

static int video_mode(AtariTTVideoState *s)
{
    return s->tt_mode & 7;
}

static int64_t frame_ns(AtariTTVideoState *s)
{
    return NANOSECONDS_PER_SECOND / modes[video_mode(s)].hz;
}

/* ---- palette ---- */

static uint16_t tt_to_st(uint16_t c)
{
    return ((c & 0xeee) >> 1) | ((c & 0x111) << 3);
}

static uint16_t st_to_tt(uint16_t c)
{
    return ((c & 0x777) << 1) | ((c & 0x888) >> 3);
}

static uint32_t tt_colour(AtariTTVideoState *s, uint16_t c)
{
    unsigned r, g, b;

    if (s->tt_mode & 0x80) {
        /* hyper mono: the low byte is a grey level */
        r = g = b = c & 0xff;
    } else {
        r = (c >> 8) & 15;
        g = (c >> 4) & 15;
        b = c & 15;
        r |= r << 4;
        g |= g << 4;
        b |= b << 4;
    }
    return rgb_to_pixel32(r, g, b);
}

static void video_palette(AtariTTVideoState *s)
{
    int mode = video_mode(s);
    int n = 1 << modes[mode].planes;
    int bank = n <= 16 ? s->tt_bank * 16 : 0;

    if (mode == TT_HIGH) {
        s->colours[0] = rgb_to_pixel32(255, 255, 255);
        s->colours[1] = rgb_to_pixel32(0, 0, 0);
        return;
    }
    if (modes[mode].planes == 1) {
        /* duochrome: the last two TT colours, bit 1 of colour 0 swaps them */
        int inv = (s->pal[0] >> 1) & 1;

        s->colours[inv] = tt_colour(s, s->pal[254]);
        s->colours[inv ^ 1] = tt_colour(s, s->pal[255]);
        return;
    }
    for (int i = 0; i < n; i++) {
        s->colours[i] = tt_colour(s, s->pal[(bank + i) & 255]);
    }
}

/* ---- drawing ---- */

typedef struct DrawCtx {
    AtariTTVideoState *s;
    int planes;
    int xs, ys;
    int stride;
} DrawCtx;

static void draw_line(void *opaque, uint8_t *d, const uint8_t *src,
                      int width, int pitch)
{
    DrawCtx *c = opaque;
    uint32_t *dst = (uint32_t *)d;
    const uint32_t *col = c->s->colours;
    int planes = c->planes;

    for (int x = 0; x < width; x += 16) {
        uint16_t w[8];

        for (int p = 0; p < planes; p++) {
            w[p] = lduw_be_p(src + 2 * p);
        }
        src += 2 * planes;
        for (int b = 15; b >= 0; b--) {
            unsigned v = 0;
            uint32_t px;

            for (int p = 0; p < planes; p++) {
                v |= ((w[p] >> b) & 1) << p;
            }
            px = col[v];
            *dst++ = px;
            if (c->xs == 2) {
                *dst++ = px;
            }
        }
    }
    if (c->ys == 2) {
        memcpy(d + c->stride, d, width * c->xs * 4);
    }
}

static void video_invalidate(void *opaque)
{
    AtariTTVideoState *s = opaque;

    s->invalidate = true;
}

static bool video_update(void *opaque)
{
    AtariTTVideoState *s = opaque;
    int mode = video_mode(s);
    const VideoMode *m = &modes[mode];
    int ow = m->width * m->xs, oh = m->height * m->ys;
    int src_width = m->width * m->planes / 8;
    DisplaySurface *surface;
    DrawCtx ctx;
    int first = 0, last = 0;

    if (ow != s->out_w || oh != s->out_h) {
        qemu_console_resize(s->con, ow, oh);
        s->out_w = ow;
        s->out_h = oh;
        s->invalidate = true;
    }
    surface = qemu_console_surface(s->con);
    if (surface_bits_per_pixel(surface) != 32) {
        return true;
    }
    if (s->invalidate || s->base != s->drawn_base || mode != s->drawn_mode) {
        framebuffer_update_memory_section(&s->fbsection, get_system_memory(),
                                          s->base, m->height, src_width);
        s->drawn_base = s->base;
        s->drawn_mode = mode;
        s->invalidate = true;
    }
    if (!s->fbsection.mr) {
        return true;
    }
    if (s->invalidate) {
        video_palette(s);
    }
    ctx.s = s;
    ctx.planes = m->planes;
    ctx.xs = m->xs;
    ctx.ys = m->ys;
    ctx.stride = surface_stride(surface);
    framebuffer_update_display(surface, &s->fbsection, m->width, m->height,
                               src_width, surface_stride(surface) * m->ys,
                               4 * m->xs, s->invalidate, draw_line, &ctx,
                               &first, &last);
    if (first >= 0) {
        qemu_console_update(s->con, 0, first * m->ys, ow,
                            (last - first + 1) * m->ys);
    }
    s->invalidate = false;
    return true;
}

/*
 * TOS's pointer: GCURX and GCURY in the Line-A variables, which the
 * VDI's mouse code (and NVDI's) keeps up to date; M_HID_CT is 0 while it
 * shows.  Nothing tells where the variables are, so look for them as
 * Hatari does: the block in the first MB of ST-RAM where the screen's
 * size, planes and bytes per line are those of the mode.
 */
#define LA_GCURX        (-0x25a)
#define LA_GCURY        (-0x258)
#define LA_M_HID_CT     (-0x256)
#define LA_V_REZ_HZ     (-0x00c)
#define LA_V_REZ_VT     (-0x004)
#define LA_BYTES_LIN    (-0x002)
#define LA_PLANES       0x000
#define LA_WIDTH        0x002
#define LA_BLOCK        (0x25a + LA_WIDTH + 2)  /* GCURX to WIDTH */
#define LA_SCAN_END     0x100000
#define LA_SCAN_MS      1000                    /* at most this often */

/* @v: the variables' block, LA_BLOCK bytes from GCURX */
static bool la_ok(const VideoMode *m, const uint8_t *v)
{
    const uint8_t *b = v + 0x25a;
    int planes = lduw_be_p(b + LA_PLANES);
    int hz = lduw_be_p(b + LA_V_REZ_HZ), vt = lduw_be_p(b + LA_V_REZ_VT);
    int bl = lduw_be_p(b + LA_BYTES_LIN);
    int16_t x = lduw_be_p(b + LA_GCURX), y = lduw_be_p(b + LA_GCURY);

    return planes == m->planes && hz == m->width && vt == m->height &&
           bl == lduw_be_p(b + LA_WIDTH) && bl == hz * planes / 8 &&
           x >= 0 && x < hz && y >= 0 && y < vt;
}

static bool la_read(uint32_t a, uint8_t *v, int len)
{
    return address_space_read(&address_space_memory, a,
                              MEMTXATTRS_UNSPECIFIED, v,
                              len) == MEMTX_OK;
}

/* Where the Line-A variables are now (their base), or 0 */
static uint32_t la_find(AtariTTVideoState *s, const VideoMode *m)
{
    uint8_t v[LA_BLOCK];
    int64_t now;

    if (s->la_base && la_read(s->la_base - 0x25a, v, sizeof(v)) &&
        la_ok(m, v)) {
        return s->la_base;
    }
    s->la_base = 0;
    now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (now >= s->la_next_ms) {
        g_autofree uint8_t *ram = g_malloc(LA_SCAN_END);
        uint32_t a;

        s->la_next_ms = now + LA_SCAN_MS;
        if (la_read(0, ram, LA_SCAN_END)) {
            for (a = 0x400; a + LA_BLOCK <= LA_SCAN_END; a += 2) {
                if (la_ok(m, ram + a)) {
                    s->la_base = a + 0x25a;
                    break;
                }
            }
        }
    }
    return s->la_base;
}

/*
 * The cursor box is the pixel of the hotspot (two with doubled pixels),
 * so lemu learns the hotspot as its corner; one shape, as Line-A does
 * not tell the VDI's mouse form from NVDI's or the AES's own.
 */
static bool video_cursor_state(void *opaque, QemuCursorState *cs)
{
    AtariTTVideoState *s = opaque;
    const VideoMode *m = &modes[video_mode(s)];
    uint32_t base = la_find(s, m);
    uint8_t v[6];

    if (!base || !la_read(base + LA_GCURX, v, sizeof(v))) {
        return false;
    }
    cs->visible = !lduw_be_p(v + 4);
    cs->x = (int16_t)lduw_be_p(v) * m->xs;
    cs->y = (int16_t)lduw_be_p(v + 2) * m->ys;
    cs->w = m->xs;
    cs->h = m->ys;
    cs->shape = 1;
    return true;
}

static const GraphicHwOps video_gfx_ops = {
    .invalidate = video_invalidate,
    .gfx_update = video_update,
    .cursor_state = video_cursor_state,
};

/* ---- VBL ---- */

static void video_vbl(void *opaque)
{
    AtariTTVideoState *s = opaque;

    s->frame_start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    qemu_irq_pulse(s->vbl);
    timer_mod(s->vbl_timer, s->frame_start + frame_ns(s));
}

/* the address the shifter reads now */
static uint32_t video_counter(AtariTTVideoState *s)
{
    const VideoMode *m = &modes[video_mode(s)];
    uint32_t size = m->width * m->height * m->planes / 8;
    int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->frame_start;
    uint64_t pos = (uint64_t)t * size / frame_ns(s);

    return s->base + MIN(pos, size) ;
}

/* ---- registers ---- */

static void video_set_mode(AtariTTVideoState *s, uint8_t mode)
{
    if (mode != s->tt_mode) {
        s->tt_mode = mode;
        s->invalidate = true;
    }
    if ((mode & 7) <= ST_HIGH) {
        s->st_res = mode & 3;
    }
}

/* the bytes of 0xff8200 that answer; the others give a bus error */
static bool video_io_ok(hwaddr a)
{
    return a <= 0x0f || (a >= 0x40 && a <= 0x7f);
}

static uint8_t video_reg_read(AtariTTVideoState *s, hwaddr a)
{
    if (a >= 0x40 && a < 0x60) {
        uint16_t c = tt_to_st(s->pal[(s->tt_bank * 16 + (a - 0x40) / 2) &
                                     255]);

        return (a & 1) ? c : c >> 8;
    }
    switch (a) {
    case 0x01:
        return s->base >> 16;
    case 0x03:
        return s->base >> 8;
    case 0x0d:
        return s->base;
    case 0x05:
        return video_counter(s) >> 16;
    case 0x07:
        return video_counter(s) >> 8;
    case 0x09:
        return video_counter(s);
    case 0x0a:
        return s->sync;
    case 0x60:
        return s->st_res;
    case 0x62:
        return s->tt_mode;
    case 0x63:
        return s->tt_bank;
    case 0x64:
    case 0x65:
        return s->fine[a - 0x64];
    case 0x0b:
    case 0x0c:
    case 0x61:
        return 0;
    }
    if (a >= 0x66) {
        return 0;
    }
    return 0xff;
}

static void video_reg_write(AtariTTVideoState *s, hwaddr a, uint8_t v)
{
    switch (a) {
    case 0x01:
        s->base = (s->base & 0x00ffff) | (v << 16);
        break;
    case 0x03:
        s->base = (s->base & 0xff00ff) | (v << 8);
        break;
    case 0x0d:
        s->base = (s->base & 0xffff00) | v;
        break;
    case 0x0a:
        s->sync = v;
        break;
    case 0x60:
        s->st_res = v & 3;
        video_set_mode(s, (s->tt_mode & 0x90) | (v & 3));
        break;
    case 0x62:
        video_set_mode(s, v & 0x97);
        break;
    case 0x63:
        if ((v & 15) != s->tt_bank) {
            s->tt_bank = v & 15;
            s->invalidate = true;
        }
        break;
    case 0x64:
    case 0x65:
        s->fine[a - 0x64] = v;
        break;
    }
}

static MemTxResult video_read(void *opaque, hwaddr addr, uint64_t *data,
                              unsigned size, MemTxAttrs attrs)
{
    AtariTTVideoState *s = opaque;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        if (!video_io_ok(addr + i)) {
            return MEMTX_DECODE_ERROR;
        }
    }
    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | video_reg_read(s, addr + i);
    }
    *data = v;
    return MEMTX_OK;
}

static MemTxResult video_write(void *opaque, hwaddr addr, uint64_t data,
                               unsigned size, MemTxAttrs attrs)
{
    AtariTTVideoState *s = opaque;

    for (unsigned i = 0; i < size; i++) {
        if (!video_io_ok(addr + i)) {
            return MEMTX_DECODE_ERROR;
        }
    }
    if (addr >= 0x40 && addr < 0x60) {
        /* ST palette: words only, byte writes do nothing on the TT */
        if (size < 2 || (addr & 1)) {
            return MEMTX_OK;
        }
        for (unsigned i = 0; i < size; i += 2) {
            uint16_t c = data >> (8 * (size - 2 - i));
            int n = (s->tt_bank * 16 + (addr + i - 0x40) / 2) & 255;

            s->pal[n] = st_to_tt(c & 0xfff);
        }
        s->invalidate = true;
        return MEMTX_OK;
    }
    if (addr == 0x62 && size == 2) {
        video_reg_write(s, 0x62, data >> 8);
        video_reg_write(s, 0x63, data);
        return MEMTX_OK;
    }
    for (unsigned i = 0; i < size; i++) {
        video_reg_write(s, addr + i, data >> (8 * (size - 1 - i)));
    }
    return MEMTX_OK;
}

static const MemoryRegionOps video_ops = {
    .read_with_attrs = video_read,
    .write_with_attrs = video_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint64_t pal_read(void *opaque, hwaddr addr, unsigned size)
{
    AtariTTVideoState *s = opaque;
    uint16_t c = s->pal[(addr >> 1) & 255];

    if (size == 1) {
        return (addr & 1) ? (c & 0xff) : (c >> 8);
    }
    return c;
}

static void pal_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    AtariTTVideoState *s = opaque;
    int n = (addr >> 1) & 255;

    if (size == 1) {
        if (addr & 1) {
            s->pal[n] = (s->pal[n] & 0xff00) | val;
        } else {
            s->pal[n] = (s->pal[n] & 0x00ff) | (val << 8);
        }
    } else {
        s->pal[n] = val;
    }
    s->pal[n] &= 0x0fff;
    s->invalidate = true;
}

static const MemoryRegionOps pal_ops = {
    .read = pal_read,
    .write = pal_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* ---- device ---- */

static void video_reset(DeviceState *dev)
{
    AtariTTVideoState *s = ATARI_TTVIDEO(dev);

    s->base = 0;
    s->sync = 0;
    s->st_res = s->mono ? ST_HIGH : ST_LOW;
    s->tt_mode = s->st_res;
    s->tt_bank = 0;
    s->fine[0] = s->fine[1] = 0;
    s->invalidate = true;
    s->la_base = 0;
    s->la_next_ms = 0;
    video_vbl(s);
}

static void video_realize(DeviceState *dev, Error **errp)
{
    AtariTTVideoState *s = ATARI_TTVIDEO(dev);

    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, video_vbl, s);
    s->con = qemu_graphic_console_create(dev, 0, &video_gfx_ops, s);
    s->out_w = 640;
    s->out_h = 400;
    qemu_console_resize(s->con, s->out_w, s->out_h);
}

static void video_init(Object *obj)
{
    AtariTTVideoState *s = ATARI_TTVIDEO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->regs_mr, obj, &video_ops, s,
                          "atari-ttvideo.regs", 0x100);
    sysbus_init_mmio(sbd, &s->regs_mr);
    memory_region_init_io(&s->pal_mr, obj, &pal_ops, s,
                          "atari-ttvideo.palette", 0x200);
    sysbus_init_mmio(sbd, &s->pal_mr);
    qdev_init_gpio_out_named(DEVICE(obj), &s->vbl, "vbl", 1);
}

static int video_post_load(void *opaque, int version_id)
{
    AtariTTVideoState *s = opaque;

    s->invalidate = true;
    return 0;
}

static const VMStateDescription vmstate_video = {
    .name = "atari-ttvideo",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = video_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(base, AtariTTVideoState),
        VMSTATE_UINT8(sync, AtariTTVideoState),
        VMSTATE_UINT8(st_res, AtariTTVideoState),
        VMSTATE_UINT8(tt_mode, AtariTTVideoState),
        VMSTATE_UINT8(tt_bank, AtariTTVideoState),
        VMSTATE_UINT8_ARRAY(fine, AtariTTVideoState, 2),
        VMSTATE_UINT16_ARRAY(pal, AtariTTVideoState, 256),
        VMSTATE_INT64(frame_start, AtariTTVideoState),
        VMSTATE_TIMER_PTR(vbl_timer, AtariTTVideoState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property video_properties[] = {
    DEFINE_PROP_BOOL("mono", AtariTTVideoState, mono, true),
};

static void video_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = video_realize;
    device_class_set_legacy_reset(dc, video_reset);
    dc->vmsd = &vmstate_video;
    device_class_set_props(dc, video_properties);
    dc->desc = "Atari TT video";
}

static const TypeInfo video_info = {
    .name = TYPE_ATARI_TTVIDEO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariTTVideoState),
    .instance_init = video_init,
    .class_init = video_class_init,
};

static void video_register_types(void)
{
    type_register_static(&video_info);
}

type_init(video_register_types)
