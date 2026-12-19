/*
 * Acorn VIDC1a video and sound controller.
 *
 * Registers are written as whole words to 0x3400000: bits 31-26 select
 * the register and the rest is the value.  The picture is fetched by the
 * MEMC from physical RAM, starting at Vinit and wrapping from Vend back
 * to Vstart; the 32-pixel, 2-bpp pointer comes from Cinit.  Sound is
 * eight time-multiplexed channels of 8-bit logarithmic samples, also
 * fetched by the MEMC, each slot with its own stereo position.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Acorn VIDC datasheet, MAME (acorn_vidc.cpp) and
 * Arculator (vidc.c, sound.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "trace.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"

#define VIDC_HOST_RATE 48000

enum {
    VIDC_HCR = 0x80 >> 2, VIDC_HSWR, VIDC_HBSR, VIDC_HDSR, VIDC_HDER,
    VIDC_HBER, VIDC_HCSR, VIDC_HIR,
    VIDC_VCR, VIDC_VSWR, VIDC_VBSR, VIDC_VDSR, VIDC_VDER, VIDC_VBER,
    VIDC_VCSR, VIDC_VCER,
    VIDC_SFR = 0xc0 >> 2,
    VIDC_CONTROL = 0xe0 >> 2,
};

static uint32_t vidc_rgb(uint32_t v)
{
    unsigned r = v & 0xf, g = (v >> 4) & 0xf, b = (v >> 8) & 0xf;

    return rgb_to_pixel32(r * 17, g * 17, b * 17);
}

static unsigned vidc_raw(AcornVIDCState *s, int reg)
{
    return (s->regs[reg] >> 14) & 0x3ff;
}

static unsigned vidc_bpp_shift(AcornVIDCState *s)
{
    return (s->control >> 2) & 3;    /* 1, 2, 4, 8 bpp */
}

/*
 * Interlace (control bit 6, which RISC OS sets from *Configure TV) only
 * shifts the sync of every other field: both fields show the same lines.
 * On a TV the low resolution modes then fill the screen, so frames of up
 * to 300 lines are shown twice as tall; the 480-line multisync modes are
 * shown as they are.
 */
static bool vidc_interlaced(AcornVIDCState *s)
{
    int lines = vidc_raw(s, VIDC_VDER) - vidc_raw(s, VIDC_VDSR);

    return ((s->control >> 6) & 1) && lines <= 300;
}

/* Display area, from the timing registers (as MAME works them out) */
static void vidc_geometry(AcornVIDCState *s, int *w, int *h)
{
    int x0 = vidc_raw(s, VIDC_HDSR), x1 = vidc_raw(s, VIDC_HDER);
    int y0 = vidc_raw(s, VIDC_VDSR), y1 = vidc_raw(s, VIDC_VDER);

    *w = (x1 - x0) * 2;
    *h = (y1 - y0) << vidc_interlaced(s);
    if (*w <= 0 || *w > 2048 || *h <= 0 || *h > 1024) {
        *w = 640;
        *h = 256;
    }
}

static void vidc_update_palette(AcornVIDCState *s)
{
    if (vidc_bpp_shift(s) == 3) {
        /*
         * 8 bpp: the low four bits pick a palette entry, which gives the
         * low bits of each gun; the high four bits give the rest.
         */
        for (int i = 0; i < 256; i++) {
            uint32_t p = s->palette[i & 15];
            unsigned r = (p & 7) | ((i & 0x10) >> 1);
            unsigned g = ((p >> 4) & 3) | ((i & 0x60) >> 3);
            unsigned b = ((p >> 8) & 7) | ((i & 0x80) >> 4);

            s->pal_rgb[i] = rgb_to_pixel32(r * 17, g * 17, b * 17);
        }
    } else {
        for (int i = 0; i < 16; i++) {
            s->pal_rgb[i] = vidc_rgb(s->palette[i]);
        }
    }
}

void acorn_vidc_write(AcornVIDCState *s, uint32_t val)
{
    unsigned reg = (val >> 26) & 0x3f;
    uint32_t v = val & 0xffffff;

    s->regs[reg] = v;
    if (reg < 16) {
        s->palette[reg] = v & 0x1fff;
    } else if (reg == 16) {
        s->border = v & 0x1fff;
    } else if (reg >= 17 && reg <= 19) {
        s->cursor_pal[reg - 17] = v & 0x1fff;
    } else if (reg >= 0x60 >> 2 && reg <= 0x7c >> 2) {
        s->stereo[(reg - (0x60 >> 2) + 7) & 7] = v & 7;
    } else if (reg == VIDC_SFR) {
        s->sfr = v & 0xff;
    } else if (reg == VIDC_CONTROL) {
        s->control = v;
    }
    if (reg >= 0x80 >> 2) {
        trace_acorn_vidc_timing(reg << 2, v >> 14, v);
    }
    s->invalidate = true;
}

/* ---- display ---- */

static uint8_t vidc_ram_byte(AcornVIDCState *s, uint32_t addr)
{
    uint8_t *ram = memory_region_get_ram_ptr(s->ram);

    return ram[addr % s->ram_size];
}

static bool vidc_update(void *opaque)
{
    AcornVIDCState *s = opaque;
    AcornMEMCState *m = s->memc;
    DisplaySurface *surface;
    uint32_t *dst;
    int w, h, stride;
    unsigned shift = vidc_bpp_shift(s), bpp = 1 << shift;
    unsigned mask = (1 << bpp) - 1;
    uint32_t addr, start, end;
    int lines;

    vidc_geometry(s, &w, &h);
    if (w != s->width || h != s->height) {
        s->width = w;
        s->height = h;
        qemu_console_resize(s->con, w, h);
    }
    surface = qemu_console_surface(s->con);
    dst = surface_data(surface);
    stride = surface_stride(surface) / 4;

    if (!acorn_memc_video_dma(m)) {
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                dst[y * stride + x] = vidc_rgb(s->border);
            }
        }
        qemu_console_update_full(s->con);
        return true;
    }

    vidc_update_palette(s);
    start = m->vstart;
    end = m->vend + 16;
    addr = m->vinit;
    lines = vidc_interlaced(s) ? h / 2 : h;

    for (int y = 0; y < lines; y++) {
        uint32_t *row = dst + (y << vidc_interlaced(s)) * stride;

        for (int x = 0; x < w; x += 8 / bpp) {
            uint8_t b = vidc_ram_byte(s, addr);

            for (unsigned i = 0; i < 8 / bpp && x + i < w; i++) {
                row[x + i] = s->pal_rgb[(b >> (i * bpp)) & mask];
            }
            if (++addr >= end) {
                addr = start;
            }
        }
        if (vidc_interlaced(s)) {
            memcpy(row + stride, row, w * 4);
        }
    }

    /* The pointer: 32 pixels of 2 bpp, colour 0 transparent */
    if (s->regs[VIDC_VCER]) {
        int cx = (int)((s->regs[VIDC_HCSR] >> 13) & 0x7ff) + 6 -
                 (int)vidc_raw(s, VIDC_HDSR) * 2;
        int cy0 = vidc_raw(s, VIDC_VCSR), cy1 = vidc_raw(s, VIDC_VCER);
        int dy = vidc_raw(s, VIDC_VDSR);
        static const int xstep[4] = { 19, 11, 7, 5 };
        uint32_t caddr = m->cinit;

        cx -= xstep[shift];
        for (int y = cy0; y < cy1; y++) {
            int sy = (y - dy) << vidc_interlaced(s);

            for (int x = 0; x < 32; x += 4) {
                uint8_t b = vidc_ram_byte(s, caddr++);

                for (int i = 0; i < 4; i++) {
                    unsigned c = (b >> (i * 2)) & 3;
                    int sx = cx + x + i;

                    if (!c || sx < 0 || sx >= w || sy < 0 || sy >= h) {
                        continue;
                    }
                    dst[sy * stride + sx] = vidc_rgb(s->cursor_pal[c - 1]);
                    if (vidc_interlaced(s) && sy + 1 < h) {
                        dst[(sy + 1) * stride + sx] =
                            vidc_rgb(s->cursor_pal[c - 1]);
                    }
                }
            }
        }
    }
    qemu_console_update_full(s->con);
    return true;
}

static void vidc_invalidate(void *opaque)
{
    AcornVIDCState *s = opaque;

    s->invalidate = true;
}

static const GraphicHwOps vidc_ops = {
    .invalidate = vidc_invalidate,
    .gfx_update = vidc_update,
};

/*
 * Flyback: from the end of the display (VDER) to its start (VDSR) in the
 * next frame.  The frame period comes from HCR, VCR and the pixel clock.
 */
static int64_t vidc_line_ns(AcornVIDCState *s)
{
    /* VIDC divides its clock by 3, 2, 1.5 or 1 */
    static const uint32_t mul[4] = { 2, 3, 4, 6 };
    uint32_t hcr = vidc_raw(s, VIDC_HCR) * 2 + 2;
    uint64_t pixclk = (uint64_t)(s->clock ? s->clock : 24000000) *
                      mul[s->control & 3] / 6;

    if (hcr < 64) {
        return 64000;   /* 64 us: a TV line */
    }
    return muldiv64(hcr, NANOSECONDS_PER_SECOND, pixclk);
}

void acorn_vidc_set_clock(AcornVIDCState *s, uint32_t hz)
{
    s->clock = hz;
}

static void vidc_vsync_cb(void *opaque)
{
    AcornVIDCState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t line = vidc_line_ns(s);
    int vcr = vidc_raw(s, VIDC_VCR) + 1;
    int vdsr = vidc_raw(s, VIDC_VDSR) + 1;
    int vder = vidc_raw(s, VIDC_VDER) + 1;

    if (vcr < 32 || vder <= vdsr || vder > vcr) {
        vcr = 312;
        vdsr = 40;
        vder = 296;
    }
    s->in_flyback = !s->in_flyback;
    qemu_set_irq(s->flyback, s->in_flyback);
    if (s->in_flyback) {
        /* until the display starts in the next frame */
        timer_mod(s->vsync_timer, now + (vcr - vder + vdsr) * line);
    } else {
        timer_mod(s->vsync_timer, now + (vder - vdsr) * line);
    }
}

/* ---- sound ---- */

/* Make up to 256 host frames of sound; returns how many were taken */
static int vidc_audio_fill(AcornVIDCState *s, int avail)
{
    AcornMEMCState *m = s->memc;
    static const int pan_l[8] = { 128, 256, 212, 172, 128, 84, 44, 0 };
    int16_t buf[512];
    int frames = MIN(avail / 4, (int)ARRAY_SIZE(buf) / 2);
    bool on = acorn_memc_sound_dma(m);
    /* VIDC bytes per host frame, 16.16 */
    uint32_t step = ((uint64_t)1000000 << 16) /
                    ((uint64_t)VIDC_HOST_RATE * ((s->sfr ? s->sfr : 46) + 2));

    for (int f = 0; f < frames; f++) {
        int32_t l = 0, r = 0;
        int n = 0;

        s->snd_frac += step;
        while (s->snd_frac >= 0x10000) {
            s->snd_frac -= 0x10000;
            if (on) {
                int32_t v;
                unsigned slot = s->snd_chan & 7;

                if (s->snd_idx >= 16) {
                    uint32_t pos = acorn_memc_sound_next(m);

                    for (int i = 0; i < 16; i++) {
                        s->snd_buf[i] = vidc_ram_byte(s, pos + i);
                    }
                    s->snd_idx = 0;
                }
                v = s->ulaw[s->snd_buf[s->snd_idx++]];
                l += v * pan_l[s->stereo[slot]] / 256;
                r += v * (256 - pan_l[s->stereo[slot]]) / 256;
                n++;
                s->snd_chan++;
            }
        }
        if (n) {
            s->snd_l = l / n;
            s->snd_r = r / n;
        } else if (!on) {
            s->snd_l = s->snd_r = 0;
        }
        buf[f * 2] = s->snd_l;
        buf[f * 2 + 1] = s->snd_r;
    }
    return audio_be_write(s->audio_be, s->voice, buf, frames * 4) / 4;
}

/*
 * Fill all the space the backend offers: the sound DMA moves on with
 * the frames made, so making fewer would slow the guest's sound down.
 */
static void vidc_audio_cb(void *opaque, int avail)
{
    AcornVIDCState *s = opaque;

    while (avail >= 4) {
        int n = MIN(avail / 4, 256);

        if (vidc_audio_fill(s, avail) < n) {
            break;
        }
        avail -= n * 4;
    }
}

static void acorn_vidc_reset(DeviceState *dev)
{
    AcornVIDCState *s = ACORN_VIDC(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->palette, 0, sizeof(s->palette));
    s->control = 0;
    s->sfr = 0;
    for (int i = 0; i < 8; i++) {
        s->stereo[i] = 4;
    }
    s->snd_idx = 16;
    s->snd_chan = 0;
    s->in_flyback = true;
    vidc_vsync_cb(s);
}

static void acorn_vidc_realize(DeviceState *dev, Error **errp)
{
    AcornVIDCState *s = ACORN_VIDC(dev);
    struct audsettings as = {
        .freq = VIDC_HOST_RATE,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = HOST_BIG_ENDIAN,
    };

    if (!s->memc || !s->ram) {
        error_setg(errp, "acorn-vidc: memc and ram links are needed");
        return;
    }
    s->ram_size = memory_region_size(s->ram);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->flyback);
    s->con = qemu_graphic_console_create(dev, 0, &vidc_ops, s);
    s->width = 640;
    s->height = 256;
    qemu_console_resize(s->con, s->width, s->height);
    s->vsync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vidc_vsync_cb, s);

    /* The VIDC1a's logarithmic DAC: sign in bit 0, chord, point */
    for (int raw = 0; raw < 256; raw++) {
        int chord = raw >> 5, point = (raw >> 1) & 15;
        int v = (((16 + point) << chord) - 16) * 8;

        s->ulaw[raw] = (raw & 1) ? -v : v;
    }

    /* With no audiodev given, this picks QEMU's default backend. */
    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, NULL, "acorn-vidc", s,
                                 vidc_audio_cb, &as);
    audio_be_set_active_out(s->audio_be, s->voice, true);
}

/* A saved state is the guest's to shape: keep its indices in range */
static int vidc_post_load(void *opaque, int version_id)
{
    AcornVIDCState *s = opaque;

    for (int i = 0; i < ARRAY_SIZE(s->stereo); i++) {
        if (s->stereo[i] > 7) {
            return -EINVAL;
        }
    }

    return 0;
}

static const VMStateDescription vmstate_acorn_vidc = {
    .name = "acorn-vidc",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = vidc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, AcornVIDCState, 64),
        VMSTATE_UINT32_ARRAY(palette, AcornVIDCState, 16),
        VMSTATE_UINT32(border, AcornVIDCState),
        VMSTATE_UINT32_ARRAY(cursor_pal, AcornVIDCState, 3),
        VMSTATE_UINT32(control, AcornVIDCState),
        VMSTATE_UINT8_ARRAY(stereo, AcornVIDCState, 8),
        VMSTATE_UINT8(sfr, AcornVIDCState),
        VMSTATE_BOOL(in_flyback, AcornVIDCState),
        VMSTATE_TIMER_PTR(vsync_timer, AcornVIDCState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property acorn_vidc_properties[] = {
    DEFINE_PROP_LINK("memc", AcornVIDCState, memc, TYPE_ACORN_MEMC,
                     AcornMEMCState *),
    DEFINE_PROP_LINK("ram", AcornVIDCState, ram, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_AUDIO_PROPERTIES(AcornVIDCState, audio_be),
};

static void acorn_vidc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = acorn_vidc_realize;
    device_class_set_legacy_reset(dc, acorn_vidc_reset);
    dc->vmsd = &vmstate_acorn_vidc;
    device_class_set_props(dc, acorn_vidc_properties);
}

static const TypeInfo acorn_vidc_info = {
    .name = TYPE_ACORN_VIDC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornVIDCState),
    .class_init = acorn_vidc_class_init,
};

static void acorn_vidc_register_types(void)
{
    type_register_static(&acorn_vidc_info);
}

type_init(acorn_vidc_register_types)
