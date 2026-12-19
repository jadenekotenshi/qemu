/*
 * Acorn VIDC20, the Risc PC's video and sound controller.
 *
 * Registers are written as words whose top bits pick one: the 256-entry
 * palette (with its address register), the border and three pointer
 * colours, the horizontal and vertical timing, sound frequency and
 * control, the control register (bits per pixel in bits 5-7) and the
 * frequency synthesizer.  Pixels come by IOMD's video DMA, from VRAM or
 * DRAM, at 1, 2, 4, 8, 16 or 32 bits; the pointer by its cursor DMA, 32
 * pixels of 2 bits a line.  Sound comes by IOMD's sound DMA: 16-bit
 * stereo in serial mode, else the VIDC1's 8-bit logarithmic samples, a
 * byte per channel in turn, each channel placed by its stereo image
 * register, as RISC OS 3.5 uses it.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the VIDC20 datasheet and RPCEmu (vidc20.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn_riscpc.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "trace.h"

#define VIDC20_HOST_RATE 44100
#define VIDC20_RING      16384      /* stereo frames */

typedef struct VIDC20Ring {
    int16_t buf[VIDC20_RING * 2];
    uint32_t head, tail;
    uint32_t frac;
} VIDC20Ring;

static VIDC20Ring *vidc20_ring(AcornVIDC20State *s)
{
    return s->ring;
}

static uint32_t vidc20_rgb(uint32_t v)
{
    return rgb_to_pixel32(v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff);
}

static unsigned vidc20_bpp(AcornVIDC20State *s)
{
    static const unsigned bpp[8] = { 1, 2, 4, 8, 16, 32, 32, 32 };

    return bpp[(s->control >> 5) & 7];
}

static void vidc20_geometry(AcornVIDC20State *s, int *w, int *h)
{
    int ww = (int)s->hder - (int)s->hdsr;
    int hh = (int)s->vder - (int)s->vdsr;

    if (ww < 16 || ww > 2048 || hh < 16 || hh > 2048) {
        ww = 640;
        hh = 480;
    }
    *w = ww;
    *h = hh;
}

static bool vidc20_serial(AcornVIDC20State *s)
{
    return s->sctl & 2;
}

/* Stereo frames a second (serial), or bytes a second (8-bit) */
static uint32_t vidc20_rate(AcornVIDC20State *s)
{
    uint32_t div = (s->sfr & 0xff) + 2;

    if (vidc20_serial(s)) {
        /* 1 MHz or 705.6 kHz reference, four ticks a sample */
        return ((s->sctl & 1) ? 1000000 : 705600) / div / 4;
    }
    /* 8-bit: a byte every SFR + 2 microseconds */
    return 1000000 / div;
}

int64_t acorn_vidc20_sound_ns(AcornVIDC20State *s, uint32_t len)
{
    uint32_t units = vidc20_serial(s) ? len / 4 : len;

    return muldiv64(units ? units : 1, NANOSECONDS_PER_SECOND,
                    vidc20_rate(s));
}

/* One stereo frame into the ring, resampled to the host rate */
static void vidc20_put(AcornVIDC20State *s, VIDC20Ring *r, uint32_t step,
                       int16_t l, int16_t rr)
{
    r->frac += step;
    while (r->frac >= 0x10000) {
        r->frac -= 0x10000;
        if (((r->head + 1) % VIDC20_RING) == r->tail) {
            return;             /* full: drop */
        }
        r->buf[r->head * 2] = l;
        r->buf[r->head * 2 + 1] = rr;
        r->head = (r->head + 1) % VIDC20_RING;
    }
}

void acorn_vidc20_play(AcornVIDC20State *s, hwaddr addr, uint32_t len)
{
    static const int pan_l[8] = { 128, 256, 212, 172, 128, 84, 44, 0 };
    VIDC20Ring *r = vidc20_ring(s);
    uint32_t rate = vidc20_rate(s);
    g_autofree uint8_t *data = NULL;
    uint32_t step;

    if (!s->voice || !len || !rate) {
        return;
    }
    data = g_malloc(len);
    address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                       data, len);
    if (vidc20_serial(s)) {
        /* host frames per guest frame, 16.16 */
        step = ((uint64_t)VIDC20_HOST_RATE << 16) / rate;
        for (uint32_t i = 0; i + 4 <= len; i += 4) {
            vidc20_put(s, r, step, ldl_le_p(data + i) & 0xffff,
                       ldl_le_p(data + i) >> 16);
        }
        return;
    }
    /* 8-bit: the eight channels in turn make one stereo frame */
    step = ((uint64_t)VIDC20_HOST_RATE << 16) / (rate / 8 ? rate / 8 : 1);
    for (uint32_t i = 0; i < len; i++) {
        unsigned slot = s->snd_chan++ & 7;
        int32_t v = s->ulaw[data[i]];

        s->snd_l += v * pan_l[s->stereo[slot]] / 256;
        s->snd_r += v * (256 - pan_l[s->stereo[slot]]) / 256;
        if (slot == 7) {
            vidc20_put(s, r, step, s->snd_l / 8, s->snd_r / 8);
            s->snd_l = s->snd_r = 0;
        }
    }
}

/* Hand the backend up to 512 frames; returns how many it took */
static int vidc20_audio_fill(AcornVIDC20State *s, int avail)
{
    VIDC20Ring *r = vidc20_ring(s);
    int16_t buf[1024];
    int frames = MIN(avail / 4, (int)ARRAY_SIZE(buf) / 2);
    int f;

    for (f = 0; f < frames; f++) {
        if (r->tail == r->head) {
            buf[f * 2] = buf[f * 2 + 1] = 0;
            continue;
        }
        buf[f * 2] = r->buf[r->tail * 2];
        buf[f * 2 + 1] = r->buf[r->tail * 2 + 1];
        r->tail = (r->tail + 1) % VIDC20_RING;
    }
    return audio_be_write(s->audio_be, s->voice, buf, frames * 4) / 4;
}

/* Fill all the space the backend offers, not just one buffer's worth */
static void vidc20_audio_cb(void *opaque, int avail)
{
    AcornVIDC20State *s = opaque;

    while (avail >= 4) {
        int n = MIN(avail / 4, 512);

        if (vidc20_audio_fill(s, avail) < n) {
            break;
        }
        avail -= n * 4;
    }
}

void acorn_vidc20_write(AcornVIDC20State *s, uint32_t val)
{
    switch (val >> 28) {
    case 0:
        s->palette[s->palindex++] = val & 0x0fffffff;
        s->invalidate = true;
        break;
    case 1:
        s->palindex = val & 0xff;
        break;
    case 4:
        s->border = val & 0x0fffffff;
        break;
    case 5: case 6: case 7:
        s->cursor_pal[(val >> 28) - 5] = val & 0x0fffffff;
        break;
    case 8: case 9:
        switch (val >> 24) {
        case 0x80:
            s->hcr = val & 0x3ffc;
            break;
        case 0x83:
            s->hdsr = val & 0x3ffe;
            break;
        case 0x84:
            s->hder = val & 0x3ffe;
            break;
        case 0x86:
            s->hcsr = val & 0x3fff;
            break;
        case 0x90:
            s->vcr = val & 0x1fff;
            break;
        case 0x93:
            s->vdsr = val & 0x1fff;
            break;
        case 0x94:
            s->vder = val & 0x1fff;
            break;
        case 0x96:
            s->vcsr = val & 0x1fff;
            break;
        case 0x97:
            s->vcer = val & 0x1fff;
            break;
        default:
            break;          /* sync, border and interlace: not needed */
        }
        break;
    case 0xa:
        /* stereo image of an 8-bit channel: 1 left to 7 right */
        trace_acorn_vidc20_sound(val);
        s->stereo[(val >> 24) & 7] = val & 7;
        break;
    case 0xb:
        trace_acorn_vidc20_sound(val);
        if ((val >> 24) == 0xb0) {
            s->sfr = val & 0xffffff;
        } else if ((val >> 24) == 0xb1) {
            s->sctl = val & 0xffffff;
        }
        break;
    case 0xc:
        s->ereg = val & 0x0fffffff;
        break;
    case 0xd:
        s->fsyn = val & 0x0fffffff;
        break;
    case 0xe:
        s->control = val & 0x0fffffff;
        s->invalidate = true;
        break;
    case 0xf:
        s->dctl = val & 0x0fffffff;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "acorn-vidc20: register write 0x%08x\n",
                      val);
        break;
    }
}

/* Read a run of screen memory, wrapping from the end of the buffer */
static void vidc20_fetch(AcornVIDC20State *s, uint32_t *addr, uint8_t *dst,
                         uint32_t len)
{
    AcornIOMDState *m = s->iomd;
    uint32_t start = m->vidstart, end;

    /*
     * VIDEND is the last transfer's address: 16 bytes before the end
     * when the screen is in DRAM (VIDINIT bit 28), half the VRAM's
     * serial access memory before it in VRAM, a length VIDCR's low four
     * bits give in 256 bytes (2 KB with 2 MB of VRAM, 1 KB with 1 MB).
     */
    if (m->vidinit & 0x10000000) {
        end = m->vidend + 16;
    } else {
        end = m->vidend + ((m->vidcr & 0xf) ? (m->vidcr & 0xf) * 256 : 2048);
    }

    while (len) {
        uint32_t chunk = len;

        if (end > *addr && *addr + chunk > end) {
            chunk = end - *addr;
        }
        address_space_read(&address_space_memory, *addr,
                           MEMTXATTRS_UNSPECIFIED, dst, chunk);
        dst += chunk;
        len -= chunk;
        *addr += chunk;
        if (*addr >= end && end > start) {
            *addr = start + (*addr - end);
        }
    }
}

static bool vidc20_update(void *opaque)
{
    AcornVIDC20State *s = opaque;
    AcornIOMDState *m = s->iomd;
    DisplaySurface *surface;
    uint32_t *dst, pal[256];
    int w, h, stride;
    unsigned bpp = vidc20_bpp(s);
    uint32_t addr, rowbytes;
    g_autofree uint8_t *line = NULL;

    vidc20_geometry(s, &w, &h);
    if (w != s->width || h != s->height) {
        s->width = w;
        s->height = h;
        qemu_console_resize(s->con, w, h);
    }
    surface = qemu_console_surface(s->con);
    dst = surface_data(surface);
    stride = surface_stride(surface) / 4;

    if (!(m->vidcr & 0x20)) {
        uint32_t c = vidc20_rgb(s->border);

        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                dst[y * stride + x] = c;
            }
        }
        qemu_console_update_full(s->con);
        return true;
    }

    for (int i = 0; i < 256; i++) {
        pal[i] = vidc20_rgb(s->palette[i]);
    }
    rowbytes = w * bpp / 8;
    line = g_malloc(rowbytes + 4);
    addr = m->vidinit & 0x1ffffff0;

    for (int y = 0; y < h; y++) {
        uint32_t *row = dst + y * stride;

        vidc20_fetch(s, &addr, line, rowbytes);
        switch (bpp) {
        case 1: case 2: case 4: {
            unsigned mask = (1 << bpp) - 1;

            for (int x = 0; x < w; x++) {
                unsigned bit = x * bpp;

                row[x] = pal[(line[bit >> 3] >> (bit & 7)) & mask];
            }
            break;
        }
        case 8:
            for (int x = 0; x < w; x++) {
                row[x] = pal[line[x]];
            }
            break;
        case 16:
            for (int x = 0; x < w; x++) {
                uint16_t p = line[x * 2] | (line[x * 2 + 1] << 8);
                /* 5:5:5, each through the palette's own channel */
                uint8_t r = (p & 0x1f) << 3, g = ((p >> 5) & 0x1f) << 3;
                uint8_t b = ((p >> 10) & 0x1f) << 3;

                row[x] = rgb_to_pixel32(r | r >> 5, g | g >> 5, b | b >> 5);
            }
            break;
        default:
            for (int x = 0; x < w; x++) {
                row[x] = rgb_to_pixel32(line[x * 4], line[x * 4 + 1],
                                        line[x * 4 + 2]);
            }
            break;
        }
    }

    /* The pointer: 32 pixels of 2 bpp, colour 0 transparent */
    if (s->vcer > s->vcsr) {
        int cx = (int)s->hcsr - (int)s->hdsr;
        int cy = (int)s->vcsr - (int)s->vdsr;
        uint32_t caddr = m->curinit;
        uint8_t cur[8];

        for (int y = 0; y < (int)(s->vcer - s->vcsr); y++) {
            address_space_read(&address_space_memory, caddr,
                               MEMTXATTRS_UNSPECIFIED, cur, 8);
            caddr += 8;
            for (int x = 0; x < 32; x++) {
                unsigned c = (cur[x >> 2] >> ((x & 3) * 2)) & 3;
                int sx = cx + x, sy = cy + y;

                if (c && sx >= 0 && sx < w && sy >= 0 && sy < h) {
                    dst[sy * stride + sx] = vidc20_rgb(s->cursor_pal[c - 1]);
                }
            }
        }
    }
    qemu_console_update_full(s->con);
    return true;
}

static void vidc20_invalidate(void *opaque)
{
    AcornVIDC20State *s = opaque;

    s->invalidate = true;
}

static const GraphicHwOps vidc20_ops = {
    .invalidate = vidc20_invalidate,
    .gfx_update = vidc20_update,
};

/*
 * Flyback: the vertical blanking interval, about 1.3 ms of each frame.
 * The frame takes VCR lines of HCR pixels at the pixel clock; without
 * the clock (the frequency synthesizer) assume 60 Hz.
 */
static void vidc20_vsync_cb(void *opaque)
{
    AcornVIDC20State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t frame = NANOSECONDS_PER_SECOND / 60;
    int64_t blank = 1300 * SCALE_US;

    s->in_flyback = !s->in_flyback;
    if (s->iomd) {
        acorn_iomd_set_flyback(s->iomd, s->in_flyback);
    }
    timer_mod(s->vsync_timer,
              now + (s->in_flyback ? blank : frame - blank));
}

static void acorn_vidc20_reset(DeviceState *dev)
{
    AcornVIDC20State *s = ACORN_VIDC20(dev);
    VIDC20Ring *r = vidc20_ring(s);

    memset(s->palette, 0, sizeof(s->palette));
    s->palindex = 0;
    s->control = 0;
    s->hdsr = s->hder = s->vdsr = s->vder = 0;
    s->vcsr = s->vcer = 0;
    s->sfr = 0;
    s->sctl = 0;
    r->head = r->tail = r->frac = 0;
    for (int i = 0; i < 8; i++) {
        s->stereo[i] = 4;
    }
    s->snd_chan = 0;
    s->snd_l = s->snd_r = 0;
    s->in_flyback = true;
    vidc20_vsync_cb(s);
}

static void acorn_vidc20_realize(DeviceState *dev, Error **errp)
{
    AcornVIDC20State *s = ACORN_VIDC20(dev);
    struct audsettings as = {
        .freq = VIDC20_HOST_RATE,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = HOST_BIG_ENDIAN,
    };

    if (!s->iomd) {
        error_setg(errp, "acorn-vidc20: the iomd link is needed");
        return;
    }
    s->iomd->vidc = s;
    s->ring = g_new0(VIDC20Ring, 1);
    /* the VIDC1's logarithmic DAC: sign in bit 0, chord, point */
    for (int raw = 0; raw < 256; raw++) {
        int chord = raw >> 5, point = (raw >> 1) & 15;
        int v = (((16 + point) << chord) - 16) * 8;

        s->ulaw[raw] = (raw & 1) ? -v : v;
    }
    s->con = qemu_graphic_console_create(dev, 0, &vidc20_ops, s);
    s->width = 640;
    s->height = 480;
    qemu_console_resize(s->con, s->width, s->height);
    s->vsync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vidc20_vsync_cb, s);

    /* With no audiodev given, this picks QEMU's default backend. */
    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, NULL, "acorn-vidc20", s,
                                 vidc20_audio_cb, &as);
    audio_be_set_active_out(s->audio_be, s->voice, true);
}

/* A saved state is the guest's to shape: keep its indices in range */
static int vidc20_post_load(void *opaque, int version_id)
{
    AcornVIDC20State *s = opaque;

    for (int i = 0; i < ARRAY_SIZE(s->stereo); i++) {
        if (s->stereo[i] > 7) {
            return -EINVAL;
        }
    }

    return 0;
}

static const VMStateDescription vmstate_acorn_vidc20 = {
    .name = "acorn-vidc20",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = vidc20_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(palette, AcornVIDC20State, 256),
        VMSTATE_UINT8(palindex, AcornVIDC20State),
        VMSTATE_UINT32(border, AcornVIDC20State),
        VMSTATE_UINT32_ARRAY(cursor_pal, AcornVIDC20State, 3),
        VMSTATE_UINT32(hcr, AcornVIDC20State),
        VMSTATE_UINT32(hdsr, AcornVIDC20State),
        VMSTATE_UINT32(hder, AcornVIDC20State),
        VMSTATE_UINT32(hcsr, AcornVIDC20State),
        VMSTATE_UINT32(vcr, AcornVIDC20State),
        VMSTATE_UINT32(vdsr, AcornVIDC20State),
        VMSTATE_UINT32(vder, AcornVIDC20State),
        VMSTATE_UINT32(vcsr, AcornVIDC20State),
        VMSTATE_UINT32(vcer, AcornVIDC20State),
        VMSTATE_UINT32(control, AcornVIDC20State),
        VMSTATE_UINT32(sfr, AcornVIDC20State),
        VMSTATE_UINT32(sctl, AcornVIDC20State),
        VMSTATE_UINT32(fsyn, AcornVIDC20State),
        VMSTATE_UINT32(ereg, AcornVIDC20State),
        VMSTATE_UINT32(dctl, AcornVIDC20State),
        VMSTATE_UINT8_ARRAY(stereo, AcornVIDC20State, 8),
        VMSTATE_UINT32(snd_chan, AcornVIDC20State),
        VMSTATE_BOOL(in_flyback, AcornVIDC20State),
        VMSTATE_TIMER_PTR(vsync_timer, AcornVIDC20State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property acorn_vidc20_properties[] = {
    DEFINE_PROP_LINK("iomd", AcornVIDC20State, iomd, TYPE_ACORN_IOMD,
                     AcornIOMDState *),
    DEFINE_AUDIO_PROPERTIES(AcornVIDC20State, audio_be),
};

static void acorn_vidc20_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = acorn_vidc20_realize;
    device_class_set_legacy_reset(dc, acorn_vidc20_reset);
    dc->vmsd = &vmstate_acorn_vidc20;
    device_class_set_props(dc, acorn_vidc20_properties);
    dc->user_creatable = false;
}

static const TypeInfo acorn_vidc20_info = {
    .name = TYPE_ACORN_VIDC20,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornVIDC20State),
    .class_init = acorn_vidc20_class_init,
};

static void acorn_vidc20_register_types(void)
{
    type_register_static(&acorn_vidc20_info);
}

type_init(acorn_vidc20_register_types)
