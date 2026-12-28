/*
 * SGI Newport graphics, also called XL or NG1: the graphics board of the
 * Indy and an option for the Indigo 2.
 *
 * The REX3 raster engine (sgi_newport_rex3.c) is what the host sees. The
 * display back end (sgi_newport_disp.c) hangs off its display control bus.
 * This file has the bus side, the interrupts and the console.
 *
 * Drawing is done when a register write returns: STATUS always says idle,
 * with an empty FIFO.
 *
 * A guest writes the drawing registers millions of times each second, so
 * the CPU thread does it without the BQL and from the middle of a translation
 * block (memory_region_enable_io_in_tb). The raster engine has a lock of its
 * own. The rest of the device is under the BQL, which is taken first.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * The parts that come from IRIS are under this licence:
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/display/sgi_newport.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "sgi_newport_int.h"
#include "trace.h"

#define NEWPORT_SLOT_SIZE   (4 * MiB)

/* a 64-bit bus, transceivers, FIFO thresholds of 8 and 16, refresh count 1 */
#define CONFIG_RESET        0x230c6

/* until the guest has loaded a video timing table */
#define RETRACE_DEFAULT_NS  (NANOSECONDS_PER_SECOND / 60)
/* how long the back end is busy after an access to the video option */
#define BACKBUSY_NS         SCALE_MS

OBJECT_DECLARE_SIMPLE_TYPE(SGINewportState, SGI_NEWPORT)

struct SGINewportState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    QemuConsole *con;
    qemu_irq retrace_irq;
    qemu_irq fifo_irq;

    QemuSpin rex3_lock;             /* the registers of rex3 and ref */
    NewportRex3 rex3;
    NewportDisplay disp;
    uint32_t config;
    uint32_t status;
    int64_t backbusy_until;

    QEMUTimer *retrace_timer;
    int64_t retrace_next;
    int64_t retrace_period;

    uint32_t fb_words;
    uint32_t *rgb;
    uint32_t *aux;
    uint8_t dirty[NEWPORT_FB_HEIGHT];       /* lines of the frame buffer */
    uint8_t lines[NEWPORT_FB_HEIGHT];       /* lines of the screen */

    /* x-check: a second engine that only has the generic path */
    bool check;
    bool generic;
    NewportRex3 ref;
    uint8_t go_dirty[NEWPORT_FB_HEIGHT];
    uint8_t ref_dirty[NEWPORT_FB_HEIGHT];
};

/* ---- Drawing ---------------------------------------------------------- */

static void newport_check_go(SGINewportState *s, uint32_t reg)
{
    NewportRex3 *r = &s->rex3;
    uint32_t dm0 = r->drawmode0, dm1 = r->drawmode1, clip = r->clipmode;
    size_t len = NEWPORT_FB_STRIDE * sizeof(uint32_t);
    bool bad;
    int y;

    memset(s->go_dirty, 0, sizeof(s->go_dirty));
    memset(s->ref_dirty, 0, sizeof(s->ref_dirty));
    r->dirty = s->go_dirty;
    newport_rex3_go(r, reg);
    r->dirty = s->dirty;
    newport_rex3_go(&s->ref, reg);

    bad = memcmp(r, &s->ref, NEWPORT_REX3_REGS_SIZE);
    for (y = 0; y < NEWPORT_FB_HEIGHT; y++) {
        size_t line = y * NEWPORT_FB_STRIDE;

        s->dirty[y] |= s->go_dirty[y] | s->ref_dirty[y];
        if ((s->go_dirty[y] || s->ref_dirty[y]) &&
            (memcmp(r->rgb + line, s->ref.rgb + line, len) ||
             memcmp(r->aux + line, s->ref.aux + line, len))) {
            memcpy(r->rgb + line, s->ref.rgb + line, len);
            memcpy(r->aux + line, s->ref.aux + line, len);
            bad = true;
        }
    }
    if (bad) {
        error_report("sgi-newport: fast path differs from the generic one: "
                     "DRAWMODE0 %08x DRAWMODE1 %08x CLIPMODE %08x",
                     dm0, dm1, clip);
        memcpy(r, &s->ref, NEWPORT_REX3_REGS_SIZE);
    }
}

static void newport_go(SGINewportState *s, uint32_t reg)
{
    qemu_spin_lock(&s->rex3_lock);
    trace_sgi_newport_go(reg, s->rex3.drawmode0, s->rex3.drawmode1,
                         s->rex3.xstart >> 11, s->rex3.ystart >> 11,
                         s->rex3.xend >> 11, s->rex3.yend >> 11);
    if (unlikely(s->check)) {
        newport_check_go(s, reg);
    } else {
        newport_rex3_go(&s->rex3, reg);
    }
    qemu_spin_unlock(&s->rex3_lock);
}

/* ---- Registers -------------------------------------------------------- */

static uint32_t newport_dcb_access(SGINewportState *s, bool write, uint32_t val)
{
    BQL_LOCK_GUARD();
    uint32_t mode = s->disp.dcbmode;
    bool busy;

    if (write) {
        trace_sgi_newport_dcb_write(mode, val);
        newport_dcb_write(&s->disp, val, &busy);
    } else {
        val = newport_dcb_read(&s->disp, &busy);
        trace_sgi_newport_dcb_read(mode, val);
    }
    if (busy) {
        qatomic_set(&s->backbusy_until,
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BACKBUSY_NS);
    }
    return val;
}

static void newport_dcb_reset_access(SGINewportState *s)
{
    BQL_LOCK_GUARD();

    newport_dcb_reset(&s->disp);
    qatomic_set(&s->backbusy_until, 0);
}

static uint32_t newport_read_status(SGINewportState *s, bool clear)
{
    uint32_t val = qatomic_read(&s->status);
    int64_t busy = qatomic_read(&s->backbusy_until);

    if (clear) {
        if (val & (STATUS_VRINT | STATUS_GFIFO_INT)) {
            BQL_LOCK_GUARD();
            val = s->status;
            qatomic_set(&s->status, val & ~(STATUS_VRINT | STATUS_GFIFO_INT));
            qemu_irq_lower(s->retrace_irq);
            qemu_irq_lower(s->fifo_irq);
        }
        if (busy && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < busy) {
            val |= STATUS_BACKBUSY;
        }
    }
    return val | STATUS_VERSION;
}

static uint32_t newport_read32(SGINewportState *s, uint32_t reg)
{
    uint32_t val;

    switch (reg) {
    case REX3_CONFIG:
        return s->config & 0x1fffff;
    case REX3_STATUS:
        return newport_read_status(s, true);
    case REX3_USER_STATUS:
        return newport_read_status(s, false);
    case REX3_DCBMODE:
        return s->disp.dcbmode & 0x1fffffff;
    case REX3_DCBDATA0:
    case REX3_DCBDATA1:
        return newport_dcb_access(s, false, 0);
    default:
        qemu_spin_lock(&s->rex3_lock);
        val = newport_rex3_read(&s->rex3, reg);
        qemu_spin_unlock(&s->rex3_lock);
        return val;
    }
}

static void newport_write32(SGINewportState *s, uint32_t reg, uint32_t val)
{
    switch (reg) {
    case REX3_CONFIG:
        s->config = val;
        break;
    case REX3_STATUS:
    case REX3_USER_STATUS:
        break;
    case REX3_DCBMODE:
        s->disp.dcbmode = val;
        break;
    case REX3_DCBDATA0:
    case REX3_DCBDATA1:
        newport_dcb_access(s, true, val);
        break;
    case REX3_DCBRESET:
        newport_dcb_reset_access(s);
        break;
    default:
        qemu_spin_lock(&s->rex3_lock);
        newport_rex3_write(&s->rex3, reg, val);
        if (unlikely(s->check)) {
            newport_rex3_write(&s->ref, reg, val);
        }
        qemu_spin_unlock(&s->rex3_lock);
        break;
    }
}

static MemTxResult newport_mmio_read(void *opaque, hwaddr addr, uint64_t *data,
                                     unsigned size, MemTxAttrs attrs)
{
    SGINewportState *s = opaque;
    uint32_t offset = addr % REX3_WINDOW;
    uint32_t reg = offset & ~REX3_GO;
    bool go = offset & REX3_GO;
    uint64_t val;

    if (size < 4) {
        if ((offset & ~7) != REX3_DCBDATA0) {
            qemu_log_mask(LOG_GUEST_ERROR, "sgi-newport: %u-bit read at %04x\n",
                          size * 8, offset);
            return MEMTX_ERROR;
        }
        val = newport_dcb_access(s, false, 0);
        *data = size == 1 ? val >> 24 : extract32(val, (offset & 2) * 8, 16);
        trace_sgi_newport_read(offset, size, *data);
        return MEMTX_OK;
    }

    if (go && attrs.requester_id && reg == REX3_HOSTRW0) {
        /* DMA: see SGI_NEWPORT_DMA_ATTRS */
        newport_go(s, reg);
        go = false;
    }
    if (size == 4) {
        val = newport_read32(s, reg);
    } else if (reg == REX3_HOSTRW0) {
        qemu_spin_lock(&s->rex3_lock);
        val = s->rex3.hostrw;
        qemu_spin_unlock(&s->rex3_lock);
    } else {
        val = (uint64_t)newport_read32(s, reg) << 32;
        val |= newport_read32(s, reg + 4);
    }
    trace_sgi_newport_read(offset, size, val);
    if (go) {
        newport_go(s, 0);
    }
    *data = val;
    return MEMTX_OK;
}

static MemTxResult newport_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                                      unsigned size, MemTxAttrs attrs)
{
    SGINewportState *s = opaque;
    uint32_t offset = addr % REX3_WINDOW;
    uint32_t reg = offset & ~REX3_GO;

    trace_sgi_newport_write(offset, size, val);
    if (size < 4) {
        if ((offset & ~7) != REX3_DCBDATA0) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sgi-newport: %u-bit write at %04x\n",
                          size * 8, offset);
            return MEMTX_ERROR;
        }
        val <<= size == 1 ? 24 : (offset & 2) * 8;
        newport_dcb_access(s, true, val);
        return MEMTX_OK;
    }

    if (size == 4) {
        newport_write32(s, reg, val);
    } else if (reg == REX3_HOSTRW0) {
        qemu_spin_lock(&s->rex3_lock);
        newport_rex3_write_hostrw64(&s->rex3, val);
        if (unlikely(s->check)) {
            newport_rex3_write_hostrw64(&s->ref, val);
        }
        qemu_spin_unlock(&s->rex3_lock);
    } else {
        newport_write32(s, reg, val >> 32);
        reg += 4;
        newport_write32(s, reg, val);
    }
    if (offset & REX3_GO) {
        newport_go(s, reg);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps newport_mmio_ops = {
    .read_with_attrs = newport_mmio_read,
    .write_with_attrs = newport_mmio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

/* ---- The vertical retrace --------------------------------------------- */

/*
 * The refresh rate is what the VC2's timing table adds up to at the
 * RAMDAC's pixel clock. Nonsense, as while the guest loads the table or
 * the clock, leaves the last rate.
 */
static void newport_update_rate(SGINewportState *s)
{
    uint64_t clock = newport_display_pixel_clock(&s->disp);
    NewportTiming t;
    int64_t period;

    s->disp.timing_changed = false;
    if (!newport_display_timing(&s->disp, &t) || !clock ||
        t.v_total <= t.visible_lines || t.fields > 2) {
        return;
    }
    period = muldiv64((uint64_t)t.h_total * t.v_total, NANOSECONDS_PER_SECOND,
                      clock) / t.fields;
    if (period >= SCALE_MS && period <= NANOSECONDS_PER_SECOND &&
        period != s->retrace_period) {
        trace_sgi_newport_rate(t.h_total, t.v_total, t.fields, clock, period);
        s->retrace_period = period;
    }
}

static void newport_retrace(void *opaque)
{
    SGINewportState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->disp.timing_changed) {
        newport_update_rate(s);
    }
    newport_display_retrace(&s->disp);
    qatomic_set(&s->status, s->status | STATUS_VRINT);
    qemu_irq_raise(s->retrace_irq);

    /* If this is late, don't make up for it with a short frame. */
    s->retrace_next += s->retrace_period;
    if (s->retrace_next < now + s->retrace_period * 15 / 16) {
        s->retrace_next = now + s->retrace_period;
    }
    timer_mod(s->retrace_timer, s->retrace_next);
}

/* ---- The console ------------------------------------------------------ */

static bool newport_gfx_update(void *opaque)
{
    SGINewportState *s = opaque;
    NewportDisplay *d = &s->disp;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int y, first = -1;

    newport_display_update(d, qatomic_read(&s->rex3.topscan), s->dirty,
                           s->lines);
    if (surface_width(surface) != d->width ||
        surface_height(surface) != d->height) {
        trace_sgi_newport_size(d->width, d->height, d->cursor_x_adjust);
        qemu_console_resize(s->con, d->width, d->height);
        surface = qemu_console_surface(s->con);
        memset(s->lines, 1, sizeof(s->lines));
    }

    for (y = 0; y < d->height; y++) {
        if (s->lines[y]) {
            newport_display_line(d, s->rgb, s->aux, y,
                                 surface_data(surface) +
                                 y * surface_stride(surface));
            first = first < 0 ? y : first;
        } else if (first >= 0) {
            qemu_console_update(s->con, 0, first, d->width, y - first);
            first = -1;
        }
    }
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, d->width, y - first);
    }
    memset(s->lines, 0, sizeof(s->lines));
    return true;
}

static void newport_invalidate(void *opaque)
{
    SGINewportState *s = opaque;

    s->disp.all_changed = true;
}

static bool newport_cursor_state(void *opaque, QemuCursorState *cs)
{
    SGINewportState *s = opaque;
    const NewportVC2 *v = &s->disp.vc2;
    unsigned addr = v->regs[VC2_CURSOR_ENTRY_PTR];
    unsigned words;
    int size;

    newport_display_cursor(&s->disp, true, &cs->x, &cs->y, &size);
    cs->visible = (v->regs[VC2_DISPLAY_CONTROL] & VC2_CTRL_CURSOR_EN) &&
                  (v->regs[VC2_DISPLAY_CONTROL] & VC2_CTRL_DISPLAY_EN);
    cs->w = size;
    cs->h = size;
    words = size == 64 ? 256 : 128;
    if (addr + words <= VC2_RAM_WORDS) {
        cs->shape = qemu_cursor_shape(0, &v->ram[addr],
                                      words * sizeof(v->ram[0]));
    }
    return true;
}

static const GraphicHwOps newport_gfx_ops = {
    .invalidate = newport_invalidate,
    .gfx_update = newport_gfx_update,
    .cursor_state = newport_cursor_state,
};

void sgi_newport_cursor_pos(DeviceState *dev, int *x, int *y, bool *visible)
{
    SGINewportState *s = SGI_NEWPORT(dev);
    int size;

    newport_display_cursor(&s->disp, true, x, y, &size);
    *visible = s->disp.vc2.regs[VC2_DISPLAY_CONTROL] & VC2_CTRL_CURSOR_EN;
}

/* ---- The device ------------------------------------------------------- */

static void newport_sync_ref(SGINewportState *s)
{
    if (s->check) {
        memcpy(&s->ref, &s->rex3, NEWPORT_REX3_REGS_SIZE);
        memcpy(s->ref.rgb, s->rgb, NEWPORT_FB_WORDS * sizeof(uint32_t));
        memcpy(s->ref.aux, s->aux, NEWPORT_FB_WORDS * sizeof(uint32_t));
    }
}

static void newport_reset(DeviceState *dev)
{
    SGINewportState *s = SGI_NEWPORT(dev);

    newport_rex3_reset(&s->rex3);
    newport_display_reset(&s->disp);
    newport_sync_ref(s);
    s->config = CONFIG_RESET;
    s->status = 0;
    s->backbusy_until = 0;
    qemu_irq_lower(s->retrace_irq);
    qemu_irq_lower(s->fifo_irq);

    s->retrace_period = RETRACE_DEFAULT_NS;
    s->retrace_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      s->retrace_period;
    timer_mod(s->retrace_timer, s->retrace_next);
}

/* Does a pixel of the screen show the 24 bits as they are? */
static bool newport_is_rgb24(SGINewportState *s, int x, int y)
{
    uint32_t mode = newport_display_mode(&s->disp, x, y);

    if (extract32(mode, 8, 2) != 0 && extract32(mode, 10, 2) == 3) {
        return true;
    }
    trace_sgi_newport_not_rgb24(x, y, mode);
    return false;
}

/*
 * The guest's X server leaves the window alone, so nobody else draws these
 * pixels now, and this needs no lock.
 *
 * SGI's timing tables show two more columns than the screen has, 1282 for
 * 1280, and the X server's column 0 is the third one.
 */
bool sgi_newport_present(void *opaque, int x, int y, const uint8_t *bgra,
                         size_t stride, int width, int height)
{
    SGINewportState *s = opaque;
    int columns = qatomic_read(&s->disp.width);
    int lines = qatomic_read(&s->disp.height);
    unsigned topscan = qatomic_read(&s->rex3.topscan);
    int x0, x1, y0, y1, line, i;

    x += columns % 8;
    x0 = MAX(x, columns % 8);
    x1 = MIN(x + width, columns);
    y0 = MAX(y, 0);
    y1 = MIN(y + height, lines);
    if (x0 >= x1 || y0 >= y1) {
        return true;
    }
    if (!newport_is_rgb24(s, x0, y0) || !newport_is_rgb24(s, x1 - 1, y0) ||
        !newport_is_rgb24(s, x0, y1 - 1) ||
        !newport_is_rgb24(s, x1 - 1, y1 - 1) ||
        !newport_is_rgb24(s, (x0 + x1) / 2, (y0 + y1) / 2)) {
        return false;
    }
    for (line = y0; line < y1; line++) {
        const uint8_t *src = bgra + (line - y) * stride + (x0 - x) * 4;
        unsigned row = (topscan + 1 + line) % NEWPORT_FB_HEIGHT;
        uint32_t *dst = s->rgb + row * NEWPORT_FB_STRIDE + x0;

        for (i = 0; i < x1 - x0; i++) {
            /* 0xAARRGGBB to 0x00BBGGRR */
            dst[i] = bswap32(ldl_le_p(src + i * 4)) >> 8;
        }
        qatomic_store_release(&s->dirty[row], 1);
    }
    return true;
}

static void newport_realize(DeviceState *dev, Error **errp)
{
    SGINewportState *s = SGI_NEWPORT(dev);

    s->fb_words = NEWPORT_FB_WORDS;
    s->rgb = g_new0(uint32_t, NEWPORT_FB_WORDS);
    s->aux = g_new0(uint32_t, NEWPORT_FB_WORDS);
    s->disp.did = g_new0(uint8_t, NEWPORT_FB_WORDS);
    s->rex3.rgb = s->rgb;
    s->rex3.aux = s->aux;
    s->rex3.dirty = s->dirty;
    s->rex3.generic_only = s->generic;
    if (s->check) {
        s->ref.rgb = g_new0(uint32_t, NEWPORT_FB_WORDS);
        s->ref.aux = g_new0(uint32_t, NEWPORT_FB_WORDS);
        s->ref.dirty = s->ref_dirty;
        s->ref.generic_only = true;
    }
    newport_display_reset(&s->disp);

    s->retrace_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, newport_retrace, s);
    s->con = qemu_graphic_console_create(dev, 0, &newport_gfx_ops, s);
    qemu_console_resize(s->con, s->disp.width, s->disp.height);
}

static void newport_unrealize(DeviceState *dev)
{
    SGINewportState *s = SGI_NEWPORT(dev);

    qemu_graphic_console_close(s->con);
    timer_free(s->retrace_timer);
    g_free(s->rgb);
    g_free(s->aux);
    g_free(s->disp.did);
    g_free(s->ref.rgb);
    g_free(s->ref.aux);
}

static void newport_init(Object *obj)
{
    SGINewportState *s = SGI_NEWPORT(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &newport_mmio_ops, s, "sgi-newport",
                          NEWPORT_SLOT_SIZE);
    memory_region_enable_io_in_tb(&s->mmio);
    qemu_spin_init(&s->rex3_lock);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->retrace_irq);
    sysbus_init_irq(sbd, &s->fifo_irq);
}

static const VMStateDescription vmstate_newport_rex3 = {
    .name = "sgi-newport/rex3",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(drawmode0, NewportRex3),
        VMSTATE_UINT32(drawmode1, NewportRex3),
        VMSTATE_UINT32(lsmode, NewportRex3),
        VMSTATE_UINT32(lspattern, NewportRex3),
        VMSTATE_UINT32(lspatsave, NewportRex3),
        VMSTATE_UINT32(lssave, NewportRex3),
        VMSTATE_UINT32(lsrestore, NewportRex3),
        VMSTATE_UINT32(zpattern, NewportRex3),
        VMSTATE_UINT32(colorback, NewportRex3),
        VMSTATE_UINT32(colorvram, NewportRex3),
        VMSTATE_UINT32(alpharef, NewportRex3),
        VMSTATE_UINT32(stepz, NewportRex3),
        VMSTATE_UINT32(stall0, NewportRex3),
        VMSTATE_UINT32(stall1, NewportRex3),
        VMSTATE_UINT32_ARRAY(smaskx, NewportRex3, 5),
        VMSTATE_UINT32_ARRAY(smasky, NewportRex3, 5),
        VMSTATE_INT32(xstart, NewportRex3),
        VMSTATE_INT32(ystart, NewportRex3),
        VMSTATE_INT32(xend, NewportRex3),
        VMSTATE_INT32(yend, NewportRex3),
        VMSTATE_INT32(xsave, NewportRex3),
        VMSTATE_UINT32(xymove, NewportRex3),
        VMSTATE_UINT32(bresd, NewportRex3),
        VMSTATE_UINT32(bress1, NewportRex3),
        VMSTATE_UINT32(bresoctinc1, NewportRex3),
        VMSTATE_UINT32(bresrndinc2, NewportRex3),
        VMSTATE_UINT32(brese1, NewportRex3),
        VMSTATE_UINT32(bress2, NewportRex3),
        VMSTATE_UINT32(aweight0, NewportRex3),
        VMSTATE_UINT32(aweight1, NewportRex3),
        VMSTATE_UINT32(colorred, NewportRex3),
        VMSTATE_UINT32(coloralpha, NewportRex3),
        VMSTATE_UINT32(colorgrn, NewportRex3),
        VMSTATE_UINT32(colorblue, NewportRex3),
        VMSTATE_UINT32(colorx, NewportRex3),
        VMSTATE_INT32(slopered, NewportRex3),
        VMSTATE_INT32(slopealpha, NewportRex3),
        VMSTATE_INT32(slopegrn, NewportRex3),
        VMSTATE_INT32(slopeblue, NewportRex3),
        VMSTATE_UINT32(wrmask, NewportRex3),
        VMSTATE_UINT32(topscan, NewportRex3),
        VMSTATE_UINT32(xywin, NewportRex3),
        VMSTATE_UINT32(clipmode, NewportRex3),
        VMSTATE_UINT32(pat_bit, NewportRex3),
        VMSTATE_UINT32(zpat_bit, NewportRex3),
        VMSTATE_UINT32(hostcnt, NewportRex3),
        VMSTATE_UINT64(hostrw, NewportRex3),
        VMSTATE_UINT64(host_shifter, NewportRex3),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_newport_vc2 = {
    .name = "sgi-newport/vc2",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(index, NewportVC2),
        VMSTATE_UINT16_ARRAY(regs, NewportVC2, 32),
        VMSTATE_UINT16_ARRAY(ram, NewportVC2, VC2_RAM_WORDS),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_newport_xmap9 = {
    .name = "sgi-newport/xmap9",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(config, NewportXMAP9),
        VMSTATE_UINT8(cursor_cmap, NewportXMAP9),
        VMSTATE_UINT8(popup_cmap, NewportXMAP9),
        VMSTATE_UINT8(mode_addr, NewportXMAP9),
        VMSTATE_UINT32_ARRAY(mode, NewportXMAP9, 32),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_newport_cmap = {
    .name = "sgi-newport/cmap",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(addr_lo, NewportCMAP),
        VMSTATE_UINT8(addr_hi, NewportCMAP),
        VMSTATE_UINT8(rgb_counter, NewportCMAP),
        VMSTATE_UINT8(red, NewportCMAP),
        VMSTATE_UINT8(green, NewportCMAP),
        VMSTATE_UINT8(command, NewportCMAP),
        VMSTATE_UINT32_ARRAY(palette, NewportCMAP, CMAP_ENTRIES),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_newport_bt445 = {
    .name = "sgi-newport/bt445",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(addr, NewportBt445),
        VMSTATE_UINT8(rgb_counter, NewportBt445),
        VMSTATE_UINT8(read_enable, NewportBt445),
        VMSTATE_UINT8(blink_enable, NewportBt445),
        VMSTATE_UINT8(cmd0, NewportBt445),
        VMSTATE_UINT8_ARRAY(rgb_ctrl, NewportBt445, 0x28),
        VMSTATE_UINT8_ARRAY(setup, NewportBt445, 0x10),
        VMSTATE_UINT8_ARRAY(palette, NewportBt445, 256 * 3),
        VMSTATE_UINT8_ARRAY(overlay, NewportBt445, 16 * 3),
        VMSTATE_UINT8_ARRAY(cursor, NewportBt445, 4 * 3),
        VMSTATE_END_OF_LIST()
    }
};

static int newport_post_load(void *opaque, int version_id)
{
    SGINewportState *s = opaque;
    NewportDisplay *d = &s->disp;
    int i;

    if (s->rex3.pat_bit > 31 || s->rex3.zpat_bit > 31 ||
        s->rex3.hostcnt > 8 ||
        d->vc2.index > 31 || d->dac.rgb_counter > 2 ||
        d->cmap[0].rgb_counter > 2 || d->cmap[1].rgb_counter > 2 ||
        d->width < 1 || d->width > NEWPORT_FB_STRIDE ||
        d->height < 1 || d->height > NEWPORT_FB_HEIGHT ||
        s->retrace_period < SCALE_MS) {
        return -EINVAL;
    }
    for (i = 0; i < NEWPORT_FB_WORDS; i++) {
        d->did[i] &= 0x1f;
    }
    memset(s->dirty, 1, sizeof(s->dirty));
    newport_display_invalidate(d);
    newport_sync_ref(s);
    return 0;
}

static const VMStateDescription vmstate_newport = {
    .name = "sgi-newport",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = newport_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(rex3, SGINewportState, 1, vmstate_newport_rex3,
                       NewportRex3),
        VMSTATE_UINT32(config, SGINewportState),
        VMSTATE_UINT32(status, SGINewportState),
        VMSTATE_INT64(backbusy_until, SGINewportState),
        VMSTATE_TIMER_PTR(retrace_timer, SGINewportState),
        VMSTATE_INT64(retrace_next, SGINewportState),
        VMSTATE_INT64(retrace_period, SGINewportState),
        VMSTATE_UINT32(disp.dcbmode, SGINewportState),
        VMSTATE_UINT32(disp.dcbdata, SGINewportState),
        VMSTATE_STRUCT(disp.vc2, SGINewportState, 1, vmstate_newport_vc2,
                       NewportVC2),
        VMSTATE_STRUCT_ARRAY(disp.xmap, SGINewportState, 2, 1,
                             vmstate_newport_xmap9, NewportXMAP9),
        VMSTATE_STRUCT_ARRAY(disp.cmap, SGINewportState, 2, 1,
                             vmstate_newport_cmap, NewportCMAP),
        VMSTATE_STRUCT(disp.dac, SGINewportState, 1, vmstate_newport_bt445,
                       NewportBt445),
        VMSTATE_INT32(disp.width, SGINewportState),
        VMSTATE_INT32(disp.height, SGINewportState),
        VMSTATE_INT32(disp.cursor_x_adjust, SGINewportState),
        VMSTATE_VBUFFER_UINT32(disp.did, SGINewportState, 1, NULL, fb_words),
        VMSTATE_VARRAY_UINT32(rgb, SGINewportState, fb_words, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_VARRAY_UINT32(aux, SGINewportState, fb_words, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    }
};

static const Property newport_properties[] = {
    /* draw everything twice, also in the slow way, and compare */
    DEFINE_PROP_BOOL("x-check", SGINewportState, check, false),
    /* draw everything in the slow way */
    DEFINE_PROP_BOOL("x-generic", SGINewportState, generic, false),
};

static void newport_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SGI Newport (XL) graphics";
    dc->realize = newport_realize;
    dc->unrealize = newport_unrealize;
    dc->vmsd = &vmstate_newport;
    device_class_set_legacy_reset(dc, newport_reset);
    device_class_set_props(dc, newport_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo newport_info = {
    .name          = TYPE_SGI_NEWPORT,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SGINewportState),
    .instance_init = newport_init,
    .class_init    = newport_class_init,
};

static void newport_register_types(void)
{
    type_register_static(&newport_info);
}

type_init(newport_register_types)
