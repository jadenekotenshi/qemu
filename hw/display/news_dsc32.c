/*
 * Sony DSC-32, the colour frame buffer of the NEWS NWS-5000 series
 *
 * 1280x1024 with a byte per pixel in a memory of 2048x2048, a Bt468 RAMDAC
 * with a 64x64 cursor, and an engine that fills and copies rectangles, draws
 * lines and expands bitmaps to two colours. The bitmaps are in single planes
 * of the memory, or come from the CPU. The CPU sees the memory too, and the
 * engine's function, plane mask and clip rectangle work on what it writes.
 *
 * The registers are known from what NEWS-OS 4.2.1 and its X server do with
 * them. Operations take no time here.
 *
 * The card has a ROM with a driver for the monitor of the workstation. There
 * is no dump of Sony's, so this one is made here: its driver gives the
 * arguments of each operation to registers that only this card has, and the
 * text is drawn here, with the font of a PC in double size. See
 * dsc32_text().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/display/news_dsc32.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "ui/vgafont.h"
#include "trace.h"
#include "news_dsc32_rom.c.inc"

OBJECT_DECLARE_SIMPLE_TYPE(NewsDsc32State, NEWS_DSC32)

#define FB_WIDTH        1280
#define FB_HEIGHT       1024
#define FB_STRIDE       2048
#define FB_LINES        2048

#define REGS_SIZE       (16 * KiB)
#define ROM_SIZE        (4 * KiB)

#define FRAME_NS        (NANOSECONDS_PER_SECOND / 60)

/* registers */
#define REG_ID          0x0004
#define  ID_CARD        0x0008
#define REG_INTEN       0x000c
#define REG_INTST       0x0014
#define  INT_VSYNC      0x1000
#define REG_ROP_LEFT    0x002c          /* operations in the queue */
#define REG_ROP_STATUS  0x005c

/* the engine; positions and sizes have X in the high half */
#define REG_LINE        0x1000
#define  LINE_PHASE(v)  extract32(v, 0, 5)
#define  LINE_DASHES(v) (extract32(v, 8, 5) + 1)
#define  LINE_NOT_LAST  0x10000         /* leave out the last pixel */
#define  LINE_DASHED    0x20000
#define REG_DASHES      0x1004
#define REG_MODE        0x1008
#define  MODE_PLANE(v)  extract32(v, 0, 3)  /* that has the bitmap */
#define  MODE_UP        0x0100          /* copy from the bottom line up */
#define  MODE_LEFT      0x0200          /* and from the right */
#define  MODE_OP        0x3000
#define   OP_COPY       0x0000
#define   OP_EXPAND     0x1000
#define   OP_FILL       0x2000
#define   OP_EXPAND_CPU 0x3000
#define REG_FUNC        0x100c          /* as in X11 */
#define  FUNC_COPY      3
#define REG_CTRL        0x1010
#define  CTRL_ORIGIN    0x0001
#define  CTRL_CLIP      0x0002
#define  CTRL_TRANSP    0x0008          /* only the ones of a bitmap */
#define  CTRL_VIDEO_ON  0x1000
#define REG_ORIGIN      0x1014          /* added to the destination */
#define REG_PLANE_MASK  0x101c
#define REG_FG          0x1020
#define REG_BG          0x1024
#define REG_SEG_START   0x1028
#define REG_SEG_END     0x102c          /* draws the line */
#define REG_POINT       0x1030          /* draws a line from the last point */
#define REG_SRC         0x1038
#define REG_DST         0x1040
#define REG_SIZE        0x1044          /* starts */
#define REG_CLIP        0x1048
#define REG_CLIP_SIZE   0x104c
#define REG_DATA        0x1050          /* bits from the CPU */
#define ENGINE_REGS     ((REG_DATA - REG_LINE) / 4)

#define MASKED_UNNEEDED_MAX 256

#define REG_MONITOR     0x2004
#define  MONITOR_COLOR  1               /* 1280x1024 */
#define REG_DAC_ADDR_LO 0x3004
#define REG_DAC_ADDR_HI 0x300c
#define REG_DAC_DATA    0x3014
#define REG_DAC_PALETTE 0x301c

/* only in this card, for the driver in its ROM */
#define REG_TEXT_ARG    0x3800
#define REG_TEXT_CMD    0x3820

/* what the RAMDAC has at its addresses */
#define DAC_OVERLAY     0x100
#define DAC_CURSOR_PEN  0x181
#define DAC_COMMAND0    0x201
#define  DAC_CMD0_BLANK 0x20
#define DAC_CURSOR_CMD  0x300
#define  CURSOR_PLANES  0xc0
#define  CROSS_PLANES   0x30
#define DAC_CURSOR_POS  0x301           /* X and Y, 12 bits each */
#define DAC_CURSOR_RAM  0x400
#define DAC_CURSOR_END  0x800

#define CURSOR_SIZE     64
/* the cursor's position in the screen's corner, from Sony's timing */
#define CURSOR_X0       321
#define CURSOR_Y0       4
/* of the middle of the pattern, from its first pixel */
#define CURSOR_MIDDLE   31

/*
 * The monitor's text screen. The kernel of NEWS-OS goes on from it with its
 * own text of this size at this place, and clears nothing before.
 */
#define CHAR_W          15
#define CHAR_H          30
#define COLUMNS         80
#define ROWS            33
#define TEXT_X0         ((FB_WIDTH - COLUMNS * CHAR_W) / 2)
#define TEXT_Y0         ((FB_HEIGHT - ROWS * CHAR_H) / 2)
#define PEN_BLACK       0x00
#define PEN_WHITE       0xff

enum {
    TEXT_OPEN = 1,
    TEXT_INFO = 3100,
    TEXT_PUTC,
    TEXT_CLEAR,
    TEXT_CLEAR_EOL,
    TEXT_CLEAR_EOD,
    TEXT_SCROLL_UP,
    TEXT_SCROLL_DOWN,
};

enum {
    ARG_COLUMNS, ARG_ROWS, ARG_TOP, ARG_BOTTOM, ARG_X, ARG_Y, ARG_ROP, ARG_CHAR,
    ARG_COUNT
};
struct NewsDsc32State {
    SysBusDevice parent_obj;

    MemoryRegion fb_mr, vram, masked, rom, regs;
    QemuConsole *con;
    qemu_irq irq;
    QEMUTimer *vsync_timer;
    int64_t vsync_next;

    uint32_t inten, intst;
    uint32_t engine[ENGINE_REGS];
    uint32_t text_arg[ARG_COUNT];

    /* the engine */
    bool line_started;                  /* the last point is a point */
    int16_t line_x, line_y;
    uint32_t line_pixels;               /* so many since its start */
    uint32_t data_words;                /* that it still wants of the CPU */
    uint32_t data_done;

    uint16_t dac_addr;
    uint8_t dac_rgb;                    /* the next byte of a colour */
    uint8_t palette[256][3];
    uint8_t cursor_pen[3][3];
    uint8_t dac_cmd0;
    uint8_t cursor_cmd;
    uint8_t cursor_pos[4];
    uint8_t cursor_ram[CURSOR_SIZE * CURSOR_SIZE / 4];

    /* not in the migration stream */
    uint32_t pen[256];
    uint32_t cursor_rgb[3];
    bool pens_changed;
    bool video_was_on;
    int masked_unneeded;                /* accesses in a row */
    bool full_update;
    bool line_changed[FB_HEIGHT];
};

static uint32_t dsc32_reg(NewsDsc32State *s, hwaddr addr)
{
    return s->engine[(addr - REG_LINE) / 4];
}

static bool dsc32_video_on(NewsDsc32State *s)
{
    return dsc32_reg(s, REG_CTRL) & CTRL_VIDEO_ON;
}

/* ---- vertical retrace --------------------------------------------------- */

static void dsc32_update_irq(NewsDsc32State *s)
{
    qemu_set_irq(s->irq, !!(s->intst & s->inten & INT_VSYNC));
}

/* The status is a latch. The timer only runs when somebody waits for it */
static void dsc32_vsync_check(NewsDsc32State *s)
{
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->vsync_next) {
        s->intst |= INT_VSYNC;
    }
    if ((s->inten & INT_VSYNC) && !(s->intst & INT_VSYNC)) {
        timer_mod(s->vsync_timer, s->vsync_next);
    }
    dsc32_update_irq(s);
}

static void dsc32_vsync(void *opaque)
{
    dsc32_vsync_check(opaque);
}

static void dsc32_intst_clear(NewsDsc32State *s, uint32_t bits)
{
    if (bits & INT_VSYNC) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        s->vsync_next = now - now % FRAME_NS + FRAME_NS;
        s->intst &= ~INT_VSYNC;
    }
    dsc32_vsync_check(s);
}

/* ---- memory ------------------------------------------------------------- */

static uint8_t *dsc32_line(NewsDsc32State *s, int y)
{
    return memory_region_get_ram_ptr(&s->vram) + y * FB_STRIDE;
}

/* ---- the engine ---------------------------------------------------------- */

static uint8_t dsc32_func(uint32_t func, uint8_t src, uint8_t dst)
{
    /* bit 3 of the function is for source 0, destination 0, and so on */
    return (func & 1 ? src & dst : 0) | (func & 2 ? src & ~dst : 0) |
           (func & 4 ? ~src & dst : 0) | (func & 8 ? ~src & ~dst : 0);
}

typedef struct Dsc32Area {
    int x0, y0, x1, y1;                 /* the last two are outside */
} Dsc32Area;

/* Where the engine may draw */
static Dsc32Area dsc32_clip(NewsDsc32State *s)
{
    Dsc32Area a = { 0, 0, FB_STRIDE, FB_LINES };

    if (dsc32_reg(s, REG_CTRL) & CTRL_CLIP) {
        uint32_t pos = dsc32_reg(s, REG_CLIP);
        uint32_t size = dsc32_reg(s, REG_CLIP_SIZE);
        int x = sextract32(pos, 16, 16), y = sextract32(pos, 0, 16);

        a.x0 = MAX(a.x0, x);
        a.y0 = MAX(a.y0, y);
        a.x1 = MIN(a.x1, x + (int)extract32(size, 16, 16));
        a.y1 = MIN(a.y1, y + (int)extract32(size, 0, 16));
    }
    return a;
}

/* A position for the engine's output */
static void dsc32_dst(NewsDsc32State *s, uint32_t val, int *x, int *y)
{
    *x = sextract32(val, 16, 16);
    *y = sextract32(val, 0, 16);
    if (dsc32_reg(s, REG_CTRL) & CTRL_ORIGIN) {
        uint32_t origin = dsc32_reg(s, REG_ORIGIN);

        *x += sextract32(origin, 16, 16);
        *y += sextract32(origin, 0, 16);
    }
}

/* Pixels in a line; bits, if there are any, says which ones to draw */
static void dsc32_put_line(NewsDsc32State *s, const Dsc32Area *clip,
                           int x, int y, int width, const uint8_t *src,
                           const uint8_t *bits)
{
    uint32_t func = dsc32_reg(s, REG_FUNC);
    uint8_t mask = dsc32_reg(s, REG_PLANE_MASK);
    int first = MAX(clip->x0 - x, 0), last = MIN(clip->x1 - x, width);
    uint8_t *dst;
    int i;

    if (y < clip->y0 || y >= clip->y1 || first >= last) {
        return;
    }
    dst = dsc32_line(s, y);
    if (func == FUNC_COPY && mask == 0xff && !bits) {
        memcpy(dst + x + first, src + first, last - first);
    } else {
        for (i = first; i < last; i++) {
            if (!bits || bits[i]) {
                uint8_t *p = dst + x + i;

                *p = (*p & ~mask) | (dsc32_func(func, src[i], *p) & mask);
            }
        }
    }
    memory_region_set_dirty(&s->vram, y * FB_STRIDE + x + first, last - first);
}

/*
 * What the CPU writes goes through the same function, planes and clip
 * rectangle as what the engine draws. Most of the time they change nothing, and
 * then the CPU has the memory itself; else this region is in front of it. It
 * goes away only after some accesses that did not need it, because the X server
 * sets the registers for every operation.
 */
static bool dsc32_masked_needed(NewsDsc32State *s)
{
    return (uint8_t)dsc32_reg(s, REG_PLANE_MASK) != 0xff ||
           dsc32_reg(s, REG_FUNC) != FUNC_COPY ||
           (dsc32_reg(s, REG_CTRL) & CTRL_CLIP);
}

static void dsc32_masked_update(NewsDsc32State *s)
{
    if (dsc32_masked_needed(s)) {
        s->masked_unneeded = 0;
        memory_region_set_enabled(&s->masked, true);
    }
}

static void dsc32_masked_access(NewsDsc32State *s)
{
    if (!dsc32_masked_needed(s) &&
        ++s->masked_unneeded >= MASKED_UNNEEDED_MAX) {
        memory_region_set_enabled(&s->masked, false);
    }
}

static uint64_t dsc32_masked_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsDsc32State *s = opaque;

    dsc32_masked_access(s);
    return ldn_be_p(memory_region_get_ram_ptr(&s->vram) + addr, size);
}

static void dsc32_masked_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    NewsDsc32State *s = opaque;
    Dsc32Area clip = dsc32_clip(s);
    uint8_t pixels[8];

    dsc32_masked_access(s);
    stn_be_p(pixels, size, val);
    dsc32_put_line(s, &clip, addr % FB_STRIDE, addr / FB_STRIDE, size, pixels,
                   NULL);
}

static const MemoryRegionOps dsc32_masked_ops = {
    .read = dsc32_masked_read,
    .write = dsc32_masked_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void dsc32_fill(NewsDsc32State *s, int x, int y, int w, int h)
{
    Dsc32Area clip = dsc32_clip(s);
    uint8_t line[FB_STRIDE];

    /* no need for what is outside */
    w = MIN(x + w, clip.x1);
    x = MAX(x, clip.x0);
    w -= x;
    h = MIN(y + h, clip.y1);
    y = MAX(y, clip.y0);
    if (w <= 0) {
        return;
    }
    memset(line, dsc32_reg(s, REG_FG), w);
    for (; y < h; y++) {
        dsc32_put_line(s, &clip, x, y, w, line, NULL);
    }
}

/* A line of the memory, zeros outside of it */
static void dsc32_get_line(NewsDsc32State *s, int x, int y, int w,
                           uint8_t *line)
{
    int first = MAX(-x, 0), last = MIN(FB_STRIDE - x, w);

    memset(line, 0, w);
    if (y >= 0 && y < FB_LINES && first < last) {
        memcpy(line + first, dsc32_line(s, y) + x + first, last - first);
    }
}

/* Bits to colours. Returns which pixels to draw, NULL for all */
static const uint8_t *dsc32_expand(NewsDsc32State *s, const uint8_t *bits,
                                   uint8_t *line, int w)
{
    uint8_t fg = dsc32_reg(s, REG_FG), bg = dsc32_reg(s, REG_BG);
    int i;

    for (i = 0; i < w; i++) {
        line[i] = bits[i] ? fg : bg;
    }
    return dsc32_reg(s, REG_CTRL) & CTRL_TRANSP ? bits : NULL;
}

static void dsc32_copy(NewsDsc32State *s, int x, int y, int w, int h)
{
    uint32_t mode = dsc32_reg(s, REG_MODE), src = dsc32_reg(s, REG_SRC);
    int sx = sextract32(src, 16, 16), sy = sextract32(src, 0, 16);
    bool expand = (mode & MODE_OP) == OP_EXPAND;
    int step = mode & MODE_UP ? -1 : 1;
    Dsc32Area clip = dsc32_clip(s);
    uint8_t line[FB_STRIDE], bits[FB_STRIDE];
    const uint8_t *draw = NULL;
    int i;

    if (mode & MODE_LEFT) {
        /* the positions are those of the right edge */
        x -= w - 1;
        sx -= w - 1;
    }
    w = MIN(w, FB_STRIDE);
    for (; h; h--, y += step, sy += step) {
        if (y < clip.y0 || y >= clip.y1) {
            continue;
        }
        dsc32_get_line(s, sx, sy, w, expand ? bits : line);
        if (expand) {
            for (i = 0; i < w; i++) {
                bits[i] &= 1 << MODE_PLANE(mode);
            }
            draw = dsc32_expand(s, bits, line, w);
        }
        dsc32_put_line(s, &clip, x, y, w, line, draw);
    }
}

/*
 * A bitmap from the CPU: each line starts with a new word, and the source's X
 * says how many bits of it to skip
 */
static int dsc32_data_skip(NewsDsc32State *s)
{
    return extract32(dsc32_reg(s, REG_SRC), 16, 5);
}

static int dsc32_data_line_words(NewsDsc32State *s)
{
    return DIV_ROUND_UP(dsc32_data_skip(s) +
                        extract32(dsc32_reg(s, REG_SIZE), 16, 16), 32);
}

static void dsc32_data(NewsDsc32State *s, uint32_t val)
{
    int words, skip, width, x, y, i, n;
    Dsc32Area clip = dsc32_clip(s);
    uint8_t line[32], bits[32];

    if (!s->data_words) {
        qemu_log_mask(LOG_GUEST_ERROR, "news-dsc32: data without a command\n");
        return;
    }
    words = dsc32_data_line_words(s);
    skip = dsc32_data_skip(s);
    width = extract32(dsc32_reg(s, REG_SIZE), 16, 16);
    dsc32_dst(s, dsc32_reg(s, REG_DST), &x, &y);

    n = s->data_done % words * 32 - skip;       /* pixels before this word */
    for (i = 0; i < 32; i++) {
        bits[i] = val >> (31 - i) & 1;
    }
    i = MAX(-n, 0);
    dsc32_put_line(s, &clip, x + n + i, y + s->data_done / words,
                   MIN(32, width - n) - i, line + i,
                   dsc32_expand(s, bits, line, 32) ? bits + i : NULL);
    s->data_done++;
    s->data_words--;
}

static void dsc32_start(NewsDsc32State *s)
{
    uint32_t size = dsc32_reg(s, REG_SIZE);
    int w = extract32(size, 16, 16), h = extract32(size, 0, 16);
    int x, y;

    dsc32_dst(s, dsc32_reg(s, REG_DST), &x, &y);
    trace_news_dsc32_start(dsc32_reg(s, REG_MODE), dsc32_reg(s, REG_FUNC),
                           dsc32_reg(s, REG_SRC), x, y, w, h);
    s->data_words = 0;
    if (!w || !h) {
        return;
    }
    switch (dsc32_reg(s, REG_MODE) & MODE_OP) {
    case OP_FILL:
        dsc32_fill(s, x, y, w, h);
        break;
    case OP_COPY:
    case OP_EXPAND:
        dsc32_copy(s, x, y, w, h);
        break;
    case OP_EXPAND_CPU:
        s->data_words = dsc32_data_line_words(s) * h;
        s->data_done = 0;
        break;
    }
}

/* A line, often without its last pixel, by which the next line begins */
static void dsc32_draw_line(NewsDsc32State *s, int x0, int y0, int x1, int y1)
{
    uint32_t ctrl = dsc32_reg(s, REG_LINE);
    uint32_t dashes = dsc32_reg(s, REG_DASHES);
    uint8_t fg = dsc32_reg(s, REG_FG);
    int dx = ABS(x1 - x0), dy = ABS(y1 - y0);
    int xstep = x1 < x0 ? -1 : 1, ystep = y1 < y0 ? -1 : 1;
    bool steep = dy > dx;
    int count = MAX(dx, dy), add = 2 * MIN(dx, dy), err = -count;
    int pixels = ctrl & LINE_NOT_LAST ? count : count + 1;
    Dsc32Area clip = dsc32_clip(s);
    int i;

    trace_news_dsc32_line(ctrl, x0, y0, x1, y1);
    for (i = 0; i < pixels; i++) {
        uint8_t pen = fg;
        bool draw = true;

        if (ctrl & LINE_DASHED) {
            int len = LINE_DASHES(ctrl);
            int n = (LINE_PHASE(ctrl) + s->line_pixels) % len;

            /* the first pixel has the highest bit */
            if (!(dashes >> (len - 1 - n) & 1)) {
                draw = !(dsc32_reg(s, REG_CTRL) & CTRL_TRANSP);
                pen = dsc32_reg(s, REG_BG);
            }
        }
        if (draw) {
            dsc32_put_line(s, &clip, x0, y0, 1, &pen, NULL);
        }
        s->line_pixels++;
        err += add;
        if (steep || err >= 0) {
            y0 += ystep;
        }
        if (!steep || err >= 0) {
            x0 += xstep;
        }
        if (err >= 0) {
            err -= 2 * count;
        }
    }
}

static void dsc32_segment(NewsDsc32State *s)
{
    int x0, y0, x1, y1;

    dsc32_dst(s, dsc32_reg(s, REG_SEG_START), &x0, &y0);
    dsc32_dst(s, dsc32_reg(s, REG_SEG_END), &x1, &y1);
    s->line_pixels = 0;
    dsc32_draw_line(s, x0, y0, x1, y1);
}

static void dsc32_point(NewsDsc32State *s)
{
    int x, y;

    dsc32_dst(s, dsc32_reg(s, REG_POINT), &x, &y);
    if (s->line_started) {
        dsc32_draw_line(s, s->line_x, s->line_y, x, y);
    } else {
        s->line_pixels = 0;
    }
    s->line_started = true;
    s->line_x = x;
    s->line_y = y;
}

static void dsc32_engine_write(NewsDsc32State *s, hwaddr addr, uint32_t val)
{
    s->engine[(addr - REG_LINE) / 4] = val;
    switch (addr) {
    case REG_LINE:
        s->line_started = false;
        break;
    case REG_CTRL:
        s->full_update |= dsc32_video_on(s) != s->video_was_on;
        s->video_was_on = dsc32_video_on(s);
        dsc32_masked_update(s);
        break;
    case REG_FUNC:
    case REG_PLANE_MASK:
        dsc32_masked_update(s);
        break;
    case REG_SEG_END:
        dsc32_segment(s);
        break;
    case REG_POINT:
        dsc32_point(s);
        break;
    case REG_SIZE:
        dsc32_start(s);
        break;
    }
}

/* ---- RAMDAC ------------------------------------------------------------- */

static int dsc32_cursor_x(NewsDsc32State *s)
{
    return (lduw_le_p(s->cursor_pos) & 0xfff) - CURSOR_X0;
}

static int dsc32_cursor_y(NewsDsc32State *s)
{
    return (lduw_le_p(s->cursor_pos + 2) & 0xfff) - CURSOR_Y0;
}

static void dsc32_cursor_changed(NewsDsc32State *s)
{
    int y = dsc32_cursor_y(s) - CURSOR_MIDDLE;
    int first = MAX(y, 0), last = MIN(y + CURSOR_SIZE, FB_HEIGHT);

    if (s->cursor_cmd & CROSS_PLANES) {
        s->full_update = true;
    } else if ((s->cursor_cmd & CURSOR_PLANES) && first < last) {
        memset(&s->line_changed[first], true, last - first);
    }
}

/* The place of a byte in the RAMDAC, NULL if it is not known here */
static uint8_t *dsc32_dac_reg(NewsDsc32State *s, uint16_t addr)
{
    if (addr >= DAC_CURSOR_RAM && addr < DAC_CURSOR_END) {
        return &s->cursor_ram[addr - DAC_CURSOR_RAM];
    }
    if (addr >= DAC_CURSOR_POS &&
        addr < DAC_CURSOR_POS + sizeof(s->cursor_pos)) {
        return &s->cursor_pos[addr - DAC_CURSOR_POS];
    }
    switch (addr) {
    case DAC_COMMAND0:
        return &s->dac_cmd0;
    case DAC_CURSOR_CMD:
        return &s->cursor_cmd;
    default:
        return NULL;
    }
}

/* Colours have three bytes at one address */
static uint8_t *dsc32_dac_color(NewsDsc32State *s, uint16_t addr)
{
    if (addr < ARRAY_SIZE(s->palette)) {
        return s->palette[addr];
    }
    if (addr >= DAC_CURSOR_PEN &&
        addr < DAC_CURSOR_PEN + ARRAY_SIZE(s->cursor_pen)) {
        return s->cursor_pen[addr - DAC_CURSOR_PEN];
    }
    return NULL;
}

static bool dsc32_dac_is_color(uint16_t addr)
{
    return addr < 0x200;
}

static void dsc32_dac_next(NewsDsc32State *s)
{
    if (dsc32_dac_is_color(s->dac_addr) && ++s->dac_rgb < 3) {
        return;
    }
    s->dac_rgb = 0;
    s->dac_addr = (s->dac_addr + 1) & 0xfff;
}

static uint8_t dsc32_dac_read(NewsDsc32State *s)
{
    uint8_t val = 0;
    uint8_t *p;

    if (dsc32_dac_is_color(s->dac_addr)) {
        p = dsc32_dac_color(s, s->dac_addr);
        val = p ? p[s->dac_rgb] : 0;
    } else {
        p = dsc32_dac_reg(s, s->dac_addr);
        val = p ? *p : 0;
    }
    dsc32_dac_next(s);
    return val;
}

static void dsc32_dac_write(NewsDsc32State *s, uint8_t val)
{
    uint8_t *p;

    trace_news_dsc32_dac(s->dac_addr, s->dac_rgb, val);
    if (dsc32_dac_is_color(s->dac_addr)) {
        p = dsc32_dac_color(s, s->dac_addr);
        if (p) {
            p[s->dac_rgb] = val;
            s->pens_changed = true;
        }
    } else {
        p = dsc32_dac_reg(s, s->dac_addr);
        if (p) {
            /* redraw where the cursor was and where it is now */
            dsc32_cursor_changed(s);
            *p = val;
            dsc32_cursor_changed(s);
            if (p == &s->dac_cmd0 || p == &s->cursor_cmd) {
                s->full_update = true;
            }
        }
    }
    dsc32_dac_next(s);
}

/* ---- text for the monitor ----------------------------------------------- */

static uint8_t *dsc32_text_line(NewsDsc32State *s, int y)
{
    return dsc32_line(s, TEXT_Y0 + y) + TEXT_X0;
}

static void dsc32_rows_dirty(NewsDsc32State *s, int first, int count)
{
    memory_region_set_dirty(&s->vram, (TEXT_Y0 + first * CHAR_H) * FB_STRIDE,
                            count * CHAR_H * FB_STRIDE);
}

static void dsc32_putc(NewsDsc32State *s, uint8_t ch, int col, int row,
                       uint32_t func)
{
    const uint8_t *glyph = &vgafont16[ch * 16];
    int x, y;

    if (col < 0 || col >= COLUMNS || row < 0 || row >= ROWS) {
        return;
    }
    for (y = 0; y < CHAR_H; y++) {
        uint8_t *p = dsc32_text_line(s, row * CHAR_H + y) + col * CHAR_W;
        uint8_t bits = glyph[y / 2];

        for (x = 0; x < CHAR_W; x++) {
            uint8_t pen = bits & (0x80 >> (x / 2)) ? PEN_WHITE : PEN_BLACK;

            p[x] = dsc32_func(func, pen, p[x]);
        }
    }
    dsc32_rows_dirty(s, row, 1);
}

/* Rows first to last, from a column on */
static void dsc32_text_clear(NewsDsc32State *s, int col, int first, int last)
{
    int y;

    first = MAX(first, 0);
    last = MIN(last, ROWS - 1);
    if (col < 0 || col >= COLUMNS || first > last) {
        return;
    }
    for (y = first * CHAR_H; y < (last + 1) * CHAR_H; y++) {
        memset(dsc32_text_line(s, y) + col * CHAR_W, PEN_BLACK,
               (COLUMNS - col) * CHAR_W);
    }
    dsc32_rows_dirty(s, first, last + 1 - first);
}

static void dsc32_text_scroll(NewsDsc32State *s, int top, int bottom, bool up)
{
    int rows = bottom - top;

    if (top < 0 || bottom >= ROWS || rows < 0) {
        return;
    }
    memmove(dsc32_line(s, TEXT_Y0 + (top + !up) * CHAR_H),
            dsc32_line(s, TEXT_Y0 + (top + up) * CHAR_H),
            rows * CHAR_H * FB_STRIDE);
    dsc32_rows_dirty(s, top, rows + 1);
    dsc32_text_clear(s, 0, up ? bottom : top, up ? bottom : top);
}

/* The monitor or the kernel wants to write: is there a picture? */
static void dsc32_text_open(NewsDsc32State *s)
{
    if (dsc32_video_on(s)) {
        return;
    }
    memset(s->palette[PEN_BLACK], 0, sizeof(s->palette[0]));
    memset(s->palette[PEN_WHITE], 0xff, sizeof(s->palette[0]));
    s->pens_changed = true;
    dsc32_engine_write(s, REG_CTRL, CTRL_VIDEO_ON);
}

static void dsc32_text(NewsDsc32State *s, uint32_t cmd)
{
    uint32_t *arg = s->text_arg;
    int x = arg[ARG_X], y = arg[ARG_Y];

    trace_news_dsc32_text(cmd, x, y, arg[ARG_TOP], arg[ARG_BOTTOM],
                          arg[ARG_ROP], arg[ARG_CHAR]);
    switch (cmd) {
    case TEXT_OPEN:
        dsc32_text_open(s);
        break;
    case TEXT_INFO:
        arg[ARG_COLUMNS] = COLUMNS;
        arg[ARG_ROWS] = ROWS;
        break;
    case TEXT_PUTC:
        if (arg[ARG_CHAR] > 0xff) {
            /* two bytes of a Kanji, as wide as two characters */
            dsc32_putc(s, arg[ARG_CHAR] >> 8, x, y, arg[ARG_ROP]);
            x++;
        }
        dsc32_putc(s, arg[ARG_CHAR], x, y, arg[ARG_ROP]);
        break;
    case TEXT_CLEAR:
        memset(dsc32_line(s, 0), PEN_BLACK, FB_HEIGHT * FB_STRIDE);
        memory_region_set_dirty(&s->vram, 0, FB_HEIGHT * FB_STRIDE);
        break;
    case TEXT_CLEAR_EOL:
        dsc32_text_clear(s, x, y, y);
        break;
    case TEXT_CLEAR_EOD:
        dsc32_text_clear(s, x, y, y);
        dsc32_text_clear(s, 0, y + 1, ROWS - 1);
        break;
    case TEXT_SCROLL_UP:
    case TEXT_SCROLL_DOWN:
        dsc32_text_scroll(s, arg[ARG_TOP], arg[ARG_BOTTOM],
                          cmd == TEXT_SCROLL_UP);
        break;
    }
}

/* ---- registers ---------------------------------------------------------- */

static uint64_t dsc32_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsDsc32State *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case REG_ID:
        val = ID_CARD;
        break;
    case REG_INTEN:
        val = s->inten;
        break;
    case REG_INTST:
        dsc32_vsync_check(s);
        val = s->intst;
        break;
    case REG_ROP_LEFT:
    case REG_ROP_STATUS:
        /* always ready */
        break;
    case REG_LINE ... REG_DATA - 4:
        val = dsc32_reg(s, addr);
        break;
    case REG_MONITOR:
        val = MONITOR_COLOR;
        break;
    case REG_DAC_ADDR_LO:
        val = s->dac_addr & 0xff;
        break;
    case REG_DAC_ADDR_HI:
        val = s->dac_addr >> 8;
        break;
    case REG_DAC_DATA:
    case REG_DAC_PALETTE:
        val = dsc32_dac_read(s);
        break;
    case REG_TEXT_ARG ... REG_TEXT_ARG + sizeof(s->text_arg) - 4:
        val = s->text_arg[(addr - REG_TEXT_ARG) / 4];
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "news-dsc32: read of 0x%04" HWADDR_PRIx "\n",
                      addr);
        break;
    }
    trace_news_dsc32_read(addr, val);
    return val;
}

static void dsc32_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NewsDsc32State *s = opaque;

    trace_news_dsc32_write(addr, val);
    switch (addr) {
    case REG_INTEN:
        s->inten = val;
        dsc32_vsync_check(s);
        break;
    case REG_INTST:
        dsc32_intst_clear(s, val);
        break;
    case REG_LINE ... REG_DATA - 4:
        dsc32_engine_write(s, addr, val);
        break;
    case REG_DATA:
        dsc32_data(s, val);
        break;
    case REG_DAC_ADDR_LO:
        s->dac_addr = (s->dac_addr & 0xf00) | (val & 0xff);
        s->dac_rgb = 0;
        break;
    case REG_DAC_ADDR_HI:
        s->dac_addr = (s->dac_addr & 0xff) | (val & 0xf) << 8;
        s->dac_rgb = 0;
        break;
    case REG_DAC_DATA:
    case REG_DAC_PALETTE:
        dsc32_dac_write(s, val);
        break;
    case REG_TEXT_ARG ... REG_TEXT_ARG + sizeof(s->text_arg) - 4:
        s->text_arg[(addr - REG_TEXT_ARG) / 4] = val;
        break;
    case REG_TEXT_CMD:
        dsc32_text(s, val);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "news-dsc32: write of 0x%04" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", addr, val);
        break;
    }
}

static const MemoryRegionOps dsc32_ops = {
    .read = dsc32_read,
    .write = dsc32_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- the picture -------------------------------------------------------- */

static uint32_t dsc32_rgb(const uint8_t *c)
{
    return rgb_to_pixel32(c[0], c[1], c[2]);
}

static void dsc32_draw_cursor(NewsDsc32State *s, uint32_t *line, int y)
{
    int planes = s->cursor_cmd >> 6;
    int cx = dsc32_cursor_x(s), cy = dsc32_cursor_y(s);
    int cross = (s->cursor_cmd & CROSS_PLANES) >> 4;
    int row = y - cy + CURSOR_MIDDLE;
    int i, x;

    if (cross) {
        for (x = 0; x < FB_WIDTH; x++) {
            if (y == cy || x == cx) {
                line[x] = s->cursor_rgb[cross - 1];
            }
        }
    }
    if (!planes || row < 0 || row >= CURSOR_SIZE) {
        return;
    }
    for (i = 0; i < CURSOR_SIZE; i++) {
        uint8_t byte = s->cursor_ram[(row * CURSOR_SIZE + i) / 4];
        int pix = byte >> (6 - i % 4 * 2) & planes;

        x = cx - CURSOR_MIDDLE + i;
        if (pix && x >= 0 && x < FB_WIDTH) {
            line[x] = s->cursor_rgb[pix - 1];
        }
    }
}

static bool dsc32_display(void *opaque)
{
    NewsDsc32State *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    bool on = dsc32_video_on(s) && !(s->dac_cmd0 & DAC_CMD0_BLANK);
    DirtyBitmapSnapshot *snap;
    int i, x, y, first = -1;

    if (surface_width(surface) != FB_WIDTH ||
        surface_height(surface) != FB_HEIGHT) {
        qemu_console_resize(s->con, FB_WIDTH, FB_HEIGHT);
        surface = qemu_console_surface(s->con);
        s->full_update = true;
    }
    if (s->pens_changed) {
        for (i = 0; i < ARRAY_SIZE(s->pen); i++) {
            s->pen[i] = dsc32_rgb(s->palette[i]);
        }
        for (i = 0; i < ARRAY_SIZE(s->cursor_rgb); i++) {
            s->cursor_rgb[i] = dsc32_rgb(s->cursor_pen[i]);
        }
        s->pens_changed = false;
        s->full_update = true;
    }

    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0,
                                                  FB_HEIGHT * FB_STRIDE,
                                                  DIRTY_MEMORY_VGA);
    for (y = 0; y < FB_HEIGHT; y++) {
        uint32_t *dst;
        const uint8_t *src;

        if (!s->full_update && !s->line_changed[y] &&
            !memory_region_snapshot_get_dirty(&s->vram, snap, y * FB_STRIDE,
                                              FB_WIDTH)) {
            if (first >= 0) {
                qemu_console_update(s->con, 0, first, FB_WIDTH, y - first);
                first = -1;
            }
            continue;
        }
        dst = (uint32_t *)(surface_data(surface) + y * surface_stride(surface));
        src = dsc32_line(s, y);
        if (on) {
            for (x = 0; x < FB_WIDTH; x++) {
                dst[x] = s->pen[src[x]];
            }
            dsc32_draw_cursor(s, dst, y);
        } else {
            memset(dst, 0, FB_WIDTH * 4);
        }
        s->line_changed[y] = false;
        if (first < 0) {
            first = y;
        }
    }
    g_free(snap);
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, FB_WIDTH, FB_HEIGHT - first);
    }
    s->full_update = false;
    return true;
}

static void dsc32_invalidate(void *opaque)
{
    NewsDsc32State *s = opaque;

    s->full_update = true;
}

static const GraphicHwOps dsc32_gfx_ops = {
    .invalidate = dsc32_invalidate,
    .gfx_update = dsc32_display,
};

/* ---- the card's ROM ------------------------------------------------------ */

/*
 * What the monitor wants to see: a header for the card, one for each driver
 * and one for each kind of CPU, then the driver.
 */
#define ROM_MAGIC       0x41427573
#define ROM_DRIVER      0xc0
#define ROM_CODE        0x140
#define ROM_OBJECT      0x160

#define ROM_ATTR_CHAR   0x01
#define ROM_ATTR_BITMAP 0x08
#define ROM_CPU_R4000   0x160

static void dsc32_make_rom(uint8_t *rom)
{
    uint8_t sum = 0;
    int i;

    QEMU_BUILD_BUG_ON(ROM_OBJECT + sizeof(dsc32_driver) > ROM_SIZE);

    memset(rom, 0, ROM_SIZE);
    stl_be_p(rom, ROM_MAGIC);
    stl_be_p(rom + 4, ROM_SIZE);
    stl_be_p(rom + 16, 1);                      /* revision of the format */
    stl_be_p(rom + 20, NEWS_DSC32_VRAM_SIZE);   /* address space */
    stl_be_p(rom + 24, ROM_DRIVER);
    pstrcpy((char *)rom + 28, 16, "LEMU");
    pstrcpy((char *)rom + 44, 32, "DSC-32");
    pstrcpy((char *)rom + 76, 16, "1.0");

    rom += ROM_DRIVER;
    pstrcpy((char *)rom, 12, "xa");
    stl_be_p(rom + 12, ROM_ATTR_CHAR | ROM_ATTR_BITMAP);
    stl_be_p(rom + 16, 1);                      /* revision */
    stl_be_p(rom + 20, ROM_CODE);
    stl_be_p(rom + 28, 1);                      /* controllers */
    stl_be_p(rom + 32, NEWS_DSC32_REGS_OFFSET);
    rom -= ROM_DRIVER;

    stl_be_p(rom + ROM_CODE, ROM_CPU_R4000);
    stl_be_p(rom + ROM_CODE + 4, ROM_OBJECT);
    stl_be_p(rom + ROM_CODE + 8, sizeof(dsc32_driver));
    memcpy(rom + ROM_OBJECT, dsc32_driver, sizeof(dsc32_driver));

    for (i = 0; i < ROM_SIZE; i++) {
        sum += rom[i];
    }
    rom[15] = -sum;
}

/* ---- device -------------------------------------------------------------- */

static void dsc32_reset(DeviceState *dev)
{
    NewsDsc32State *s = NEWS_DSC32(dev);

    timer_del(s->vsync_timer);
    s->inten = s->intst = 0;
    s->vsync_next = 0;
    memset(s->engine, 0, sizeof(s->engine));
    s->engine[(REG_FUNC - REG_LINE) / 4] = FUNC_COPY;
    s->engine[(REG_PLANE_MASK - REG_LINE) / 4] = 0xff;
    s->masked_unneeded = 0;
    memory_region_set_enabled(&s->masked, false);
    s->video_was_on = s->line_started = false;
    s->line_pixels = s->data_words = s->data_done = 0;
    s->dac_addr = s->dac_rgb = 0;
    s->dac_cmd0 = s->cursor_cmd = 0;
    memset(s->text_arg, 0, sizeof(s->text_arg));
    s->pens_changed = true;
}

static void dsc32_realize(DeviceState *dev, Error **errp)
{
    NewsDsc32State *s = NEWS_DSC32(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init(&s->fb_mr, OBJECT(s), "news-dsc32.fb",
                       NEWS_DSC32_VRAM_SIZE);
    if (!memory_region_init_ram(&s->vram, OBJECT(s), "news-dsc32.vram",
                                NEWS_DSC32_VRAM_SIZE, errp)) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    memory_region_add_subregion(&s->fb_mr, 0, &s->vram);
    memory_region_init_io(&s->masked, OBJECT(s), &dsc32_masked_ops, s,
                          "news-dsc32.masked", NEWS_DSC32_VRAM_SIZE);
    memory_region_set_enabled(&s->masked, false);
    memory_region_add_subregion_overlap(&s->fb_mr, 0, &s->masked, 1);
    sysbus_init_mmio(sbd, &s->fb_mr);

    if (!memory_region_init_rom(&s->rom, OBJECT(s), "news-dsc32.rom",
                                ROM_SIZE, errp)) {
        return;
    }
    dsc32_make_rom(memory_region_get_ram_ptr(&s->rom));
    sysbus_init_mmio(sbd, &s->rom);

    memory_region_init_io(&s->regs, OBJECT(s), &dsc32_ops, s,
                          "news-dsc32.regs", REGS_SIZE);
    sysbus_init_mmio(sbd, &s->regs);
    sysbus_init_irq(sbd, &s->irq);

    s->vsync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsc32_vsync, s);
    s->con = qemu_graphic_console_create(dev, 0, &dsc32_gfx_ops, s);
    qemu_console_resize(s->con, FB_WIDTH, FB_HEIGHT);
}

static int dsc32_post_load(void *opaque, int version_id)
{
    NewsDsc32State *s = opaque;

    dsc32_masked_update(s);
    s->dac_rgb %= 3;
    if (!dsc32_data_line_words(s)) {
        s->data_words = 0;
    }
    s->pens_changed = true;
    return 0;
}

static const VMStateDescription vmstate_dsc32 = {
    .name = TYPE_NEWS_DSC32,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = dsc32_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(vsync_timer, NewsDsc32State),
        VMSTATE_INT64(vsync_next, NewsDsc32State),
        VMSTATE_UINT32(inten, NewsDsc32State),
        VMSTATE_UINT32(intst, NewsDsc32State),
        VMSTATE_UINT32_ARRAY(engine, NewsDsc32State, ENGINE_REGS),
        VMSTATE_BOOL(line_started, NewsDsc32State),
        VMSTATE_INT16(line_x, NewsDsc32State),
        VMSTATE_INT16(line_y, NewsDsc32State),
        VMSTATE_UINT32(line_pixels, NewsDsc32State),
        VMSTATE_UINT32(data_words, NewsDsc32State),
        VMSTATE_UINT32(data_done, NewsDsc32State),
        VMSTATE_UINT32_ARRAY(text_arg, NewsDsc32State, ARG_COUNT),
        VMSTATE_UINT16(dac_addr, NewsDsc32State),
        VMSTATE_UINT8(dac_rgb, NewsDsc32State),
        VMSTATE_UINT8_2DARRAY(palette, NewsDsc32State, 256, 3),
        VMSTATE_UINT8_2DARRAY(cursor_pen, NewsDsc32State, 3, 3),
        VMSTATE_UINT8(dac_cmd0, NewsDsc32State),
        VMSTATE_UINT8(cursor_cmd, NewsDsc32State),
        VMSTATE_UINT8_ARRAY(cursor_pos, NewsDsc32State, 4),
        VMSTATE_UINT8_ARRAY(cursor_ram, NewsDsc32State,
                            CURSOR_SIZE * CURSOR_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void dsc32_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Sony DSC-32 frame buffer";
    dc->realize = dsc32_realize;
    dc->vmsd = &vmstate_dsc32;
    device_class_set_legacy_reset(dc, dsc32_reset);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo dsc32_info = {
    .name = TYPE_NEWS_DSC32,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsDsc32State),
    .class_init = dsc32_class_init,
};

static void dsc32_register_types(void)
{
    type_register_static(&dsc32_info);
}

type_init(dsc32_register_types)
