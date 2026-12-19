/*
 * Apple Lisa video
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The Lisa's video is a state machine run by a 256-byte PROM, the video
 * state ROM: every 16 pixel clocks it reads the byte at the horizontal
 * counter, plus bit 8 and bit 14 of the word address as address bits 6
 * and 7.  The byte gives the syncs, the blanking, the end of line and of
 * frame, the retrace interrupt and, in bit 7, one bit of the machine's
 * serial number.  Decoding the ROM to find the screen size and the
 * interrupt time follows MAME's lisavideo.cpp (Olivier Galibert,
 * BSD-3-Clause).
 *
 * The frame is 1 bit per pixel, 1 is black, at base << 15 in the physical
 * memory, base being the 6-bit video latch at $FCE800.
 *
 * The serial number: Lisa software (SERNUM in the Lisa OS) waits for the
 * retrace interrupt, then reads bit 15 of the MMU registers 112 times in
 * MOVEM bursts whose spacing walks one line (56 states) of the state ROM
 * twice: once in the top half of the frame and once, after a delay, in
 * the bottom half.  The timing of a 68000 cannot be had here, so after a
 * status read that sees the interrupt the reads return the two lines
 * bit after bit.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/lisa_video.h"
#include "framebuffer.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"

#define VS_HSYNC_END    0x01    /* zero the counter: end of line */
#define VS_VSYNC        0x02
#define VS_ACTIVE       0x04    /* the address counts */
#define VS_FRAME_END    0x08    /* zero the address: end of frame */
#define VS_CSYNC        0x10
#define VS_VSINT        0x20    /* low: retrace interrupt */
#define VS_HSYNC        0x40
#define VS_SN           0x80

static uint32_t lisa_video_step_now(LisaVideoState *s)
{
    uint64_t ticks = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                              s->pixel_clock, NANOSECONDS_PER_SECOND) / 16;

    return ticks % s->nsteps;
}

static int64_t lisa_video_ns_to_step(LisaVideoState *s, uint32_t step)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t ticks = muldiv64(now, s->pixel_clock, NANOSECONDS_PER_SECOND) /
                     16;
    uint64_t frame = ticks - ticks % s->nsteps;
    uint64_t when = frame + step;

    if (when <= ticks) {
        when += s->nsteps;
    }
    return muldiv64(when * 16, NANOSECONDS_PER_SECOND, s->pixel_clock) + 1;
}

static void lisa_video_update_irq(LisaVideoState *s)
{
    qemu_set_irq(s->vint, s->vint_masked);
}

/* The timer runs at the start of the retrace interrupt and of the frame */
static void lisa_video_tick(void *opaque)
{
    LisaVideoState *s = opaque;
    uint32_t step = lisa_video_step_now(s);

    if (step >= s->vsint_start) {
        s->vint_raw = true;
        if (!s->vtmsk && !s->vint_masked) {
            s->vint_masked = true;
            lisa_video_update_irq(s);
        }
        timer_mod(s->timer, lisa_video_ns_to_step(s, 0));
    } else {
        s->vint_raw = false;
        timer_mod(s->timer, lisa_video_ns_to_step(s, s->vsint_start));
    }
}

void lisa_video_set_vtmsk(LisaVideoState *s, bool disable)
{
    s->vtmsk = disable;
    if (disable && s->vint_masked) {
        s->vint_masked = false;
        lisa_video_update_irq(s);
    }
}

void lisa_video_set_base(LisaVideoState *s, uint8_t val)
{
    if ((s->base ^ val) & 0x3f) {
        s->invalidate = true;
    }
    s->base = val;
}

uint8_t lisa_video_get_base(LisaVideoState *s)
{
    return s->base;
}

uint16_t lisa_video_status(LisaVideoState *s)
{
    uint32_t step = lisa_video_step_now(s);
    const LisaVideoStep *st = &s->steps[step];
    uint32_t addr = ((s->base & 0x3f) << 15) + st->address * 2;
    uint16_t pixels = 0;

    if (s->vint_masked) {
        /* a reader of the serial number has synchronised */
        s->sn_index = 0;
        s->sn_step = step;
    }
    if (addr >= s->ram_base &&
        addr - s->ram_base + 2 <= memory_region_size(s->ram)) {
        pixels = lduw_be_p((uint8_t *)memory_region_get_ram_ptr(s->ram) +
                           addr - s->ram_base);
    }
    return (s->vint_masked ? 0x00 : 0x04) | ((pixels & 0x0100) ? 0x10 : 0) |
           ((st->value & VS_CSYNC) ? 0x20 : 0) | 0x80;
}

bool lisa_video_sn(LisaVideoState *s)
{
    if (s->sn_valid && s->sn_index < 112) {
        const LisaVideoStep *st = &s->steps[s->sn_step];
        int half = (st->address & 0x4000) ? 1 : 0;
        int k = s->sn_index++;

        if (k >= 56) {
            half ^= 1;
            k -= 56;
        }
        return s->sn[half][(st->counter + 1 + k) % 56];
    }
    return s->steps[lisa_video_step_now(s)].value & VS_SN;
}

static void lisa_video_draw_line(void *opaque, uint8_t *d, const uint8_t *src,
                                 int width, int pitch)
{
    uint32_t *buf = (uint32_t *)d;

    for (int i = 0; i < width / 8; i++) {
        uint8_t v = src[i];

        for (int b = 7; b >= 0; b--) {
            *buf++ = (v >> b) & 1 ? 0xff000000 : 0xffffffff;
        }
    }
}

static bool lisa_video_update(void *opaque)
{
    LisaVideoState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    uint32_t addr = (s->base & 0x3f) << 15;
    uint32_t stride = s->width / 8;
    int first = 0, last = 0;

    if (addr < s->ram_base ||
        addr - s->ram_base + stride * s->height >
        memory_region_size(s->ram)) {
        /* the frame is outside the memory: nothing to show */
        if (s->invalidate) {
            memset(surface_data(surface), 0xff,
                   surface_stride(surface) * s->height);
            qemu_console_update(s->con, 0, 0, s->width, s->height);
            s->invalidate = false;
        }
        return true;
    }
    if (s->invalidate) {
        framebuffer_update_memory_section(&s->fbsection, get_system_memory(),
                                          s->phys_window + addr, s->height,
                                          stride);
    }
    /*
     * Always draw it all: the frame is only 32 KB, and the board's MMU
     * writes it through other RAMBlocks, whose writes the dirty bitmap of
     * this one does not see.
     */
    framebuffer_update_display(surface, &s->fbsection, s->width, s->height,
                               stride, s->width * 4, 0, true,
                               lisa_video_draw_line, s, &first, &last);
    s->invalidate = false;
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, s->width, last - first + 1);
    }
    return true;
}

static void lisa_video_invalidate(void *opaque)
{
    LisaVideoState *s = opaque;

    s->invalidate = true;
}

static const GraphicHwOps lisa_video_ops = {
    .invalidate = lisa_video_invalidate,
    .gfx_update = lisa_video_update,
};

void lisa_video_set_rom(LisaVideoState *s, const uint8_t *rom)
{
    memcpy(s->vprom, rom, sizeof(s->vprom));
}

/* Run one frame of the state machine and find its size and timing */
static bool lisa_video_analyze(LisaVideoState *s, Error **errp)
{
    uint32_t counter = 0, address = 0, x = 0, y = 0;
    uint32_t max_vx = 0, max_vy = 0, cap = 64 * 1024;
    GArray *steps = g_array_new(false, false, sizeof(LisaVideoStep));
    bool vsint_found = false;

    for (;;) {
        uint8_t v = s->vprom[counter | ((address & 0x100) ? 0x40 : 0) |
                             ((address & 0x4000) ? 0x80 : 0)];
        LisaVideoStep st = {
            .address = address, .counter = counter, .value = v,
        };

        g_array_append_val(steps, st);
        if ((v & VS_ACTIVE) && (v & VS_VSYNC)) {
            /* the visible area */
            max_vx = MAX(max_vx, x + 16);
            if (x == 96) {
                max_vy = MAX(max_vy, y + 1);
            }
        }
        if (!vsint_found && !(v & VS_VSINT)) {
            s->vsint_start = steps->len - 1;
            vsint_found = true;
        }
        if (v & VS_ACTIVE) {
            address++;
        }
        if (v & VS_FRAME_END) {
            break;
        }
        if (v & VS_HSYNC_END) {
            counter = 0;
            x = 0;
            y++;
        } else {
            counter = (counter + 1) & 0x3f;
            x += 16;
        }
        if (steps->len > cap) {
            g_array_free(steps, true);
            error_setg(errp, "lisa-video: the video state ROM never ends "
                       "a frame");
            return false;
        }
    }

    s->nsteps = steps->len;
    s->steps = (LisaVideoStep *)g_array_free(steps, false);
    s->width = max_vx ? max_vx : 720;
    s->height = max_vy ? max_vy : 364;

    /* The serial number: bit 7 of the first 56 bytes of each half */
    s->sn_valid = true;
    for (int i = 0; i < 56; i++) {
        s->sn[0][i] = (s->vprom[i] & VS_SN) ? 1 : 0;
        s->sn[1][i] = (s->vprom[0x80 + i] & VS_SN) ? 1 : 0;
    }
    return true;
}

static void lisa_video_reset_hold(Object *obj, ResetType type)
{
    LisaVideoState *s = LISA_VIDEO(obj);

    s->base = 0x3f;
    s->vtmsk = false;
    s->vint_masked = false;
    s->vint_raw = false;
    s->sn_index = 112;
    s->invalidate = true;
    lisa_video_update_irq(s);
    timer_mod(s->timer, lisa_video_ns_to_step(s, s->vsint_start));
}

static void lisa_video_realize(DeviceState *dev, Error **errp)
{
    LisaVideoState *s = LISA_VIDEO(dev);

    if (!s->ram) {
        error_setg(errp, "lisa-video: no memory to display");
        return;
    }
    if (!lisa_video_analyze(s, errp)) {
        return;
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lisa_video_tick, s);
    s->con = qemu_graphic_console_create(dev, 0, &lisa_video_ops, s);
    qemu_console_resize(s->con, s->width, s->height);
}

static void lisa_video_init(Object *obj)
{
    LisaVideoState *s = LISA_VIDEO(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->vint);
}

static int lisa_video_post_load(void *opaque, int version_id)
{
    LisaVideoState *s = opaque;

    /* sn_step is a step of this video state ROM's frame */
    if (s->sn_index < 0 || s->sn_index > 112 || s->sn_step >= s->nsteps) {
        return -EINVAL;
    }
    s->invalidate = true;
    return 0;
}

static const VMStateDescription vmstate_lisa_video = {
    .name = "lisa-video",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = lisa_video_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(base, LisaVideoState),
        VMSTATE_BOOL(vint_raw, LisaVideoState),
        VMSTATE_BOOL(vtmsk, LisaVideoState),
        VMSTATE_BOOL(vint_masked, LisaVideoState),
        VMSTATE_INT32(sn_index, LisaVideoState),
        VMSTATE_UINT32(sn_step, LisaVideoState),
        VMSTATE_TIMER_PTR(timer, LisaVideoState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lisa_video_properties[] = {
    DEFINE_PROP_LINK("ram", LisaVideoState, ram, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_UINT32("ram-base", LisaVideoState, ram_base, 0),
    /* where the CPU's address space shows physical address 0 */
    DEFINE_PROP_UINT64("phys-window", LisaVideoState, phys_window, 0),
    DEFINE_PROP_UINT32("pixel-clock", LisaVideoState, pixel_clock, 20375040),
};

static void lisa_video_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = lisa_video_realize;
    dc->vmsd = &vmstate_lisa_video;
    rc->phases.hold = lisa_video_reset_hold;
    device_class_set_props(dc, lisa_video_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo lisa_video_info = {
    .name = TYPE_LISA_VIDEO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(LisaVideoState),
    .instance_init = lisa_video_init,
    .class_init = lisa_video_class_init,
};

static void lisa_video_register_types(void)
{
    type_register_static(&lisa_video_info);
}

type_init(lisa_video_register_types)
