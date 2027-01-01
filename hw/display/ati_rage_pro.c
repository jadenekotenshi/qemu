/*
 * ATI mach64 3D Rage Pro (215GP, PCI 1002:4750) with 2 to 8 MiB of SGRAM:
 * the on-board graphics of the Sun Ultra 5 and Ultra 10 and Sun's PGX24
 * (SUNW,m64B), 4 MiB, the default; with vram-mb=8, Sun's PGX64, whose
 * memory holds 1280x1024 at 24 bits a pixel.
 *
 * Ported to QEMU from UltraViolet's model of the chip
 * (src/devices/mach64.cpp and mach64_engine.cpp, Copyright (C) 2026 Andy
 * Taylor, GPL-2.0-or-later, https://github.com/MW0MWZ/UltraViolet), which
 * runs Solaris 8 and 9 with CDE on the chip.
 *
 * BAR 0 is a 16 MiB aperture onto the frame buffer: the lower 8 MiB with
 * the register blocks at its top (block 1 at 0x7ff800, block 0 at 0x7ffc00,
 * as BUS_CNTL enables them), the upper 8 MiB the same memory and registers
 * again; each half can swap the bytes within 16- or 32-bit units
 * (MEM_CNTL), for big-endian hosts. BAR 1 is block 0 in I/O space, BAR 2 a
 * 4 KiB window with block 1 then block 0.
 *
 * Block 0 holds the CRTC, the palette DAC, the clock synthesiser (indexed
 * through CLOCK_CNTL), memory and bus set-up, the general-purpose pins
 * (GP_IO: the monitor's DDC lines), the hardware cursor and the 2D engine;
 * block 1 the multimedia and 3D registers, kept but not acted on. The scan
 * line and vertical blank follow the virtual clock at the rate the clock
 * synthesiser is set to: Solaris's m64 driver loads the palette from the
 * vertical line interrupt.
 *
 * The 2D engine draws each operation at once, pixel by pixel in the order
 * the chip visits them, or as HOST_DATA brings what it needs.
 *
 * No VGA: the chip's VGA core is not modelled. The FCode in the card's
 * expansion ROM sets the mode and gives OpenBoot its console.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "system/memory.h"
#include "ui/console.h"
#include "qom/object.h"

#define TYPE_ATI_RAGE_PRO "ati-rage-pro"
OBJECT_DECLARE_SIMPLE_TYPE(RageProState, ATI_RAGE_PRO)

#define RP_VENDOR_ATI   0x1002
#define RP_DEVICE_GP    0x4750
#define RP_HALF         (8 * MiB)

/* Block 0 registers (dword index) */
enum {
    CRTC_H_TOTAL_DISP = 0x00, CRTC_V_TOTAL_DISP = 0x02, CRTC_VLINE = 0x04,
    CRTC_OFF_PITCH = 0x05, CRTC_INT_CNTL = 0x06, CRTC_GEN_CNTL = 0x07,
    CUR_CLR0 = 0x18, CUR_CLR1 = 0x19, CUR_OFFSET = 0x1a,
    CUR_HORZ_VERT_POSN = 0x1b,
    CUR_HORZ_VERT_OFF = 0x1c, GP_IO = 0x1e, CLOCK_CNTL = 0x24, BUS_CNTL = 0x28,
    MEM_CNTL = 0x2c, DAC_REGS = 0x30, DAC_CNTL = 0x31, GEN_TEST_CNTL = 0x34,
    CONFIG_CNTL = 0x37, CONFIG_CHIP_ID = 0x38, CONFIG_STAT0 = 0x39,
    MPP_CONFIG = 0x3b, FIFO_STAT = 0xc4, GUI_STAT = 0xce,
    /* block 1 */
    GUI_CNTL = 0x100 + 0x5e,
};

/* 2D engine registers (block 0 dword index) */
enum {
    DST_OFF_PITCH = 0x40, DST_X = 0x41, DST_Y = 0x42, DST_Y_X = 0x43,
    DST_WIDTH = 0x44, DST_HEIGHT = 0x45, DST_HEIGHT_WIDTH = 0x46,
    DST_X_WIDTH = 0x47, DST_BRES_LNTH = 0x48, DST_BRES_ERR = 0x49,
    DST_BRES_INC = 0x4a, DST_BRES_DEC = 0x4b, DST_CNTL = 0x4c, DST_Y_X2 = 0x4d,
    LEAD_BRES_LNTH = 0x51, SRC_OFF_PITCH = 0x60, SRC_X = 0x61, SRC_Y = 0x62,
    SRC_Y_X = 0x63, SRC_WIDTH1 = 0x64, SRC_HEIGHT1 = 0x65,
    SRC_HEIGHT1_WIDTH1 = 0x66, SRC_X_START = 0x67, SRC_Y_START = 0x68,
    SRC_Y_X_START = 0x69, SRC_WIDTH2 = 0x6a, SRC_HEIGHT2 = 0x6b,
    SRC_HEIGHT2_WIDTH2 = 0x6c, SRC_CNTL = 0x6d, HOST_DATA0 = 0x80,
    HOST_DATA15 = 0x8f, HOST_CNTL = 0x90, PAT_REG0 = 0xa0, PAT_CNTL = 0xa2,
    SC_LEFT = 0xa8, SC_RIGHT = 0xa9, SC_LEFT_RIGHT = 0xaa, SC_TOP = 0xab,
    SC_BOTTOM = 0xac, SC_TOP_BOTTOM = 0xad, DP_BKGD_CLR = 0xb0,
    DP_FRGD_CLR = 0xb1, DP_WRITE_MASK = 0xb2, DP_CHAIN_MASK = 0xb3,
    DP_PIX_WIDTH = 0xb4, DP_MIX = 0xb5, DP_SRC = 0xb6, DP_FRGD_BKGD_CLR = 0xb8,
    DST_X_Y = 0xba, DST_WIDTH_HEIGHT = 0xbb, CLR_CMP_CLR = 0xc0,
    CLR_CMP_MSK = 0xc1, CLR_CMP_CNTL = 0xc2, GUI_TRAJ_CNTL = 0xcc,
    ENGINE_FIRST = 0x40,
};

/* CRTC_GEN_CNTL */
#define GEN_DBL_SCAN        (1u << 0)
#define GEN_DISPLAY_DIS     (1u << 6)
#define GEN_EXT_DISP        (1u << 24)
#define GEN_CRTC_EN         (1u << 25)
#define GEN_DISP_REQ_DIS    (1u << 26)

/*
 * CRTC_INT_CNTL: enables (kept), interrupt status (written 1 to clear),
 * live status.
 */
#define INT_VBLANK          (1u << 0)
#define INT_VBLANK_EN       (1u << 1)
#define INT_VBLANK_INT      (1u << 2)
#define INT_VLINE_EN        (1u << 3)
#define INT_VLINE_INT       (1u << 4)
#define INT_ODD_LINE        (1u << 5)
#define INT_ENABLES         ((1u << 1) | (1u << 3) | (1u << 7) | (1u << 9) | \
                             (1u << 16) | (1u << 18) | (1u << 20) | \
                             (1u << 22) | (1u << 24) | (1u << 26))
#define INT_STATUS          ((1u << 2) | (1u << 4) | (1u << 8) | (1u << 10) | \
                             (1u << 17) | (1u << 19) | (1u << 21) | \
                             (1u << 23) | (1u << 25) | (1u << 27) | (1u << 31))

/*
 * BUS_CNTL, as the Rage Pro has it: bit 23 read-only, bits 1 and 2
 * one-shots that read 0.
 */
#define BUS_APER_REG_DIS    (1u << 4)
#define BUS_EXT_REG_EN      (1u << 27)
#define BUS_READ_ONLY       (1u << 23)
#define BUS_ONE_SHOTS       ((1u << 1) | (1u << 2))

/*
 * GP_IO: what the pins the chip does not drive read; pin 7 reads low even
 * when driven high, as on a real Ultra 10. The monitor's DDC lines are pins
 * 13 (SCL) and 12 (SDA), open drain. No monitor answers on them: the FCode
 * then takes 1152 x 900, or the mode named in output-device.
 */
#define GP_IO_INPUTS        0x3f5c
#define GP_IO_HELD_LOW      0x0080
#define GP_IO_SCL           (1u << 13)
#define GP_IO_SDA           (1u << 12)

#define PLL_WR_EN           (1u << 9)

/*
 * DAC_CNTL: 8-bit entries; read-only the comparator output (7), the DAC
 * type (18:16) and the GIO pins (26:24).
 */
#define DAC_8BIT            (1u << 8)
#define DAC_READ_ONLY       0x07070080u

/* GEN_TEST_CNTL: the EEPROM data input (3) reads high: no EEPROM. */
#define GEN_EE_DATA_IN      (1u << 3)
#define GEN_CURSOR_EN       (1u << 7)
#define GEN_GUI_EN          (1u << 8)

/* DST_CNTL */
#define DST_X_DIR           (1u << 0)
#define DST_Y_DIR           (1u << 1)
#define DST_Y_MAJOR         (1u << 2)
#define DST_X_TILE          (1u << 3)
#define DST_Y_TILE          (1u << 4)
#define DST_LAST_PEL        (1u << 5)
#define DST_24_ROT_EN       (1u << 7)
#define DST_BRES_SIGN       (1u << 11)
/* SRC_CNTL */
#define SRC_PATT_EN         (1u << 0)
#define SRC_PATT_ROT_EN     (1u << 1)
#define SRC_LINEAR_EN       (1u << 2)
#define SRC_BYTE_ALIGN      (1u << 3)
#define SRC_LINE_X_DIR      (1u << 4)
/* HOST_CNTL */
#define HOST_BYTE_ALIGN     (1u << 0)
#define HOST_BE_EN     (1u << 1)
/* DP_PIX_WIDTH */
#define DP_HOST_TRIPLE      (1u << 13)
#define DP_LSB_FIRST        (1u << 24)
/* PAT_CNTL */
#define PAT_MONO            (1u << 0)
#define PAT_CLR_4X2         (1u << 1)
#define PAT_CLR_8X1         (1u << 2)
/* DP_SRC sources */
enum {
    SRC_BKGD = 0, SRC_FRGD = 1, SRC_HOST = 2, SRC_BLIT = 3, SRC_PATTERN = 4
};

/* Things a guest may ask of the engine that are not modelled, a bit each */
enum {
    UNIMP_TRAPEZOID, UNIMP_MIX, UNIMP_COLOUR_PATTERN, UNIMP_COMPARE,
    UNIMP_HOST_RTL, UNIMP_DST24_ROT,
};

/* The clock synthesiser's reference crystal */
#define XTAL_HZ             14.31818e6
/* With no usable pixel clock: the frame rate the scan runs at */
#define FALLBACK_HZ         66.0

#define HOST_WORDS          64

typedef struct RageProOp {
    bool active, line;
    int x, y, x0;
    unsigned width, height, col, row;
    /* lines: Bresenham error and steps, pixels left, if the last is drawn */
    int32_t err, inc, dec;
    unsigned count;
    bool last;
    /* blit source: position and how far along its span and rows */
    int sx, sy;
    unsigned scol, srow;
    bool second_span, second_rows;
    uint64_t sbit;
    unsigned triple;
    uint32_t triple_bit;
} RageProOp;

typedef struct RageProScanout {
    bool extended, blank, double_scan, wide_dac, nibble_swap;
    unsigned width, height, depth;
    uint32_t base, pitch;
    uint8_t mask;
} RageProScanout;

typedef struct RageProCursor {
    bool shown;
    int x, y;
    unsigned hoff, voff;
    uint32_t bits, colour[2];
} RageProCursor;

typedef struct RageProTiming {
    double line_ns;
    unsigned total, visible;
} RageProTiming;

struct RageProState {
    PCIDevice parent_obj;

    QemuConsole *con;
    MemoryRegion vram;
    uint8_t *vram_ptr;
    MemoryRegion bar0, bar0_bg, half_ram[2], half_swap[2], half_regs[2];
    MemoryRegion half_block[2][2];      /* of half_regs: [half][block] */
    MemoryRegion io, mmregs;
    uint32_t vram_mb, vram_size;

    uint32_t regs[512];
    uint8_t pll[64];
    uint8_t palette[256][3];
    uint8_t dac_windex, dac_rindex, dac_wphase, dac_rphase, dac_mask;
    uint8_t dac_latch[3];

    QEMUTimer *crtc_timer;
    int64_t latched_at;

    RageProOp op;
    uint32_t host[HOST_WORDS];
    unsigned host_len, host_word, host_bit;
    uint32_t engine_warned;
    uint64_t dirty_lo, dirty_hi;

    /* what the screen was last made from */
    bool full_update;
    RageProScanout shown;
    RageProCursor shown_cursor;
    uint8_t shown_palette[256][3];
};

static inline uint32_t lane_mask(unsigned lanes)
{
    uint32_t m = 0;

    for (unsigned i = 0; i < 4; i++) {
        if (lanes & (1u << i)) {
            m |= 0xffu << (8 * i);
        }
    }
    return m;
}

static inline int sext(uint32_t v, unsigned bits)
{
    uint32_t m = 1u << (bits - 1);

    v &= (1u << bits) - 1;
    return (int)(v ^ m) - (int)m;
}

static inline uint32_t width_mask(unsigned bpp)
{
    return bpp >= 32 ? 0xffffffffu : (1u << bpp) - 1;
}

/* ---- display timing ---- */

/*
 * The pixel clock from the clock synthesiser (VCLK0-3 as CLOCK_CNTL
 * selects), or 0 if it is not the source.
 */
static double rp_pixel_clock(RageProState *s)
{
    static const unsigned post_div[8] = { 1, 2, 4, 8, 3, 5, 6, 12 };
    unsigned n, fb, ref, post;

    if ((s->pll[0x05] & 3) != 3) {
        return 0;
    }
    n = s->regs[CLOCK_CNTL] & 3;
    fb = s->pll[0x07 + n];
    ref = s->pll[0x02];
    post = post_div[((s->pll[0x06] >> (2 * n)) & 3) |
                    (((s->pll[0x0b] >> (4 + n)) & 1) << 2)];
    if (!fb || !ref) {
        return 0;
    }
    return 2.0 * XTAL_HZ * fb / ref / post;
}

static RageProTiming rp_timing(RageProState *s)
{
    uint32_t h = s->regs[CRTC_H_TOTAL_DISP], v = s->regs[CRTC_V_TOTAL_DISP];
    unsigned htotal = ((h & 0x1ff) + 1) * 8;
    unsigned vvisible = ((v >> 16) & 0x7ff) + 1;
    unsigned vtotal = (v & 0x7ff) + 1;
    double clock = rp_pixel_clock(s);
    RageProTiming t;

    if (vtotal <= vvisible) {
        vtotal = vvisible + 1;
    }
    if (clock <= 0 || !(s->regs[CRTC_GEN_CNTL] & GEN_CRTC_EN)) {
        clock = FALLBACK_HZ * htotal * vtotal;
    }
    t.line_ns = MAX(1e9 * htotal / clock, 1.0);
    t.total = vtotal;
    t.visible = vvisible;
    return t;
}

static inline uint64_t line_at(const RageProTiming *t, int64_t ns)
{
    return (uint64_t)((double)ns / t->line_ns);
}

static inline int64_t start_of(const RageProTiming *t, uint64_t line)
{
    return (int64_t)ceil((double)line * t->line_ns);
}

static unsigned rp_current_line(RageProState *s)
{
    RageProTiming t = rp_timing(s);

    return line_at(&t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) % t.total;
}

/*
 * The chosen line's interrupt comes as the scan finishes the line, at the
 * start of the next: Solaris's driver asks for it at the last displayed
 * line and loads the palette from it only if vertical blank has begun.
 * Past the frame: never.
 */
static unsigned vline_event(uint32_t vline, unsigned total)
{
    unsigned line = vline & 0x7ff;

    return line < total ? (line + 1) % total : total;
}

/* Vertical blank and the chosen line latch their bits as the scan passes */
static void rp_latch_interrupts(RageProState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    RageProTiming t = rp_timing(s);
    uint64_t from = line_at(&t, s->latched_at), to = line_at(&t, now);
    unsigned v;

    s->latched_at = now;
    if (to <= from) {
        return;
    }
#define PASSED(l) ({ uint64_t first_ = (from / t.total) * t.total + (l); \
                     (first_ > from ? first_ : first_ + t.total) <= to; })
    if (PASSED(t.visible)) {
        s->regs[CRTC_INT_CNTL] |= INT_VBLANK_INT;
    }
    v = vline_event(s->regs[CRTC_VLINE], t.total);
    if (v < t.total && PASSED(v)) {
        s->regs[CRTC_INT_CNTL] |= INT_VLINE_INT;
    }
#undef PASSED
}

static void rp_update_irq(RageProState *s)
{
    uint32_t i = s->regs[CRTC_INT_CNTL];

    pci_set_irq(PCI_DEVICE(s),
                ((i & INT_VBLANK_INT) && (i & INT_VBLANK_EN)) ||
                ((i & INT_VLINE_INT) && (i & INT_VLINE_EN)));
}

/* The first line after @line that is line @at of a frame */
static uint64_t next_line_at(const RageProTiming *t, uint64_t line,
                             uint64_t at)
{
    uint64_t l = line / t->total * t->total + at;

    return l <= line ? l + t->total : l;
}

static void rp_schedule_interrupt(RageProState *s)
{
    uint32_t en = s->regs[CRTC_INT_CNTL] & (INT_VBLANK_EN | INT_VLINE_EN);
    RageProTiming t;
    uint64_t line, next = UINT64_MAX;
    unsigned v;

    timer_del(s->crtc_timer);
    if (!en) {
        return;
    }
    t = rp_timing(s);
    line = line_at(&t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    if (en & INT_VBLANK_EN) {
        next = MIN(next, next_line_at(&t, line, t.visible));
    }
    v = vline_event(s->regs[CRTC_VLINE], t.total);
    if ((en & INT_VLINE_EN) && v < t.total) {
        next = MIN(next, next_line_at(&t, line, v));
    }
    if (next != UINT64_MAX) {
        timer_mod(s->crtc_timer, start_of(&t, next));
    }
}

static void rp_crtc_timer(void *opaque)
{
    RageProState *s = opaque;

    rp_latch_interrupts(s);
    rp_update_irq(s);
    rp_schedule_interrupt(s);
}

/* ---- the frame buffer ---- */

/* BUS_CNTL's APER_REG_DIS turns both windows off, block 1 needs EXT_REG_EN */
static bool rp_window_on(RageProState *s, int block)
{
    uint32_t bus = s->regs[BUS_CNTL];

    return !(bus & BUS_APER_REG_DIS) && (block == 0 || (bus & BUS_EXT_REG_EN));
}

/*
 * Each half of the aperture maps the frame buffer straight while MEM_CNTL
 * swaps no bytes in it, else through rp_swap_ops. A register window that is
 * off leaves the memory there: X.Org's driver has the image of the pointer
 * in the last 1 KiB.
 */
static void rp_update_apertures(RageProState *s)
{
    for (int i = 0; i < 2; i++) {
        bool swap = (s->regs[MEM_CNTL] >> (i ? 26 : 24)) & 3;

        memory_region_set_enabled(&s->half_ram[i], !swap);
        memory_region_set_enabled(&s->half_swap[i], swap);
        for (int block = 0; block < 2; block++) {
            memory_region_set_enabled(&s->half_block[i][block],
                                      rp_window_on(s, block));
        }
    }
}

static void rp_mark(RageProState *s, uint64_t from, uint64_t to)
{
    if (from < s->dirty_lo) {
        s->dirty_lo = from;
    }
    if (to > s->dirty_hi) {
        s->dirty_hi = to;
    }
}

static void rp_flush_dirty(RageProState *s)
{
    if (s->dirty_lo < s->dirty_hi) {
        memory_region_set_dirty(&s->vram, s->dirty_lo,
                                MIN(s->dirty_hi, s->vram_size) - s->dirty_lo);
    }
    s->dirty_lo = UINT64_MAX;
    s->dirty_hi = 0;
}

static unsigned rp_swap_xor(RageProState *s, bool upper)
{
    unsigned swap = (s->regs[MEM_CNTL] >> (upper ? 26 : 24)) & 3;

    return swap == 1 ? 1 : swap == 2 ? 3 : 0;
}

static uint64_t rp_swap_read(RageProState *s, hwaddr addr, unsigned size,
                             bool upper)
{
    unsigned x = rp_swap_xor(s, upper);
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        hwaddr a = (addr + i) ^ x;

        if (a < s->vram_size) {
            v |= (uint64_t)s->vram_ptr[a] << (8 * i);
        }
    }
    return v;
}

static void rp_swap_write(RageProState *s, hwaddr addr, uint64_t value,
                          unsigned size, bool upper)
{
    unsigned x = rp_swap_xor(s, upper);

    for (unsigned i = 0; i < size; i++) {
        hwaddr a = (addr + i) ^ x;

        if (a < s->vram_size) {
            s->vram_ptr[a] = value >> (8 * i);
        }
    }
    memory_region_set_dirty(&s->vram, addr & ~3ULL, 8);
}

static uint64_t rp_swap_lo_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp_swap_read(opaque, addr, size, false);
}

static void rp_swap_lo_write(void *opaque, hwaddr addr, uint64_t v,
                             unsigned size)
{
    rp_swap_write(opaque, addr, v, size, false);
}

static uint64_t rp_swap_hi_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp_swap_read(opaque, addr, size, true);
}

static void rp_swap_hi_write(void *opaque, hwaddr addr, uint64_t v,
                             unsigned size)
{
    rp_swap_write(opaque, addr, v, size, true);
}

static const MemoryRegionOps rp_swap_ops[2] = {
    {
        .read = rp_swap_lo_read,
        .write = rp_swap_lo_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid = { .min_access_size = 1, .max_access_size = 8 },
        .impl = { .min_access_size = 1, .max_access_size = 8 },
    }, {
        .read = rp_swap_hi_read,
        .write = rp_swap_hi_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid = { .min_access_size = 1, .max_access_size = 8 },
        .impl = { .min_access_size = 1, .max_access_size = 8 },
    },
};

/* The aperture past the memory fitted: reads 0, keeps nothing */
static uint64_t rp_bg_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void rp_bg_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
}

static const MemoryRegionOps rp_bg_ops = {
    .read = rp_bg_read,
    .write = rp_bg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- the 2D engine ---- */

static void rp_unimp(RageProState *s, unsigned what, const char *text)
{
    if (!(s->engine_warned & (1u << what))) {
        s->engine_warned |= 1u << what;
        qemu_log_mask(LOG_UNIMP, "ati-rage-pro: engine: %s\n", text);
    }
}

static void rp_engine_reset(RageProState *s)
{
    memset(&s->op, 0, sizeof(s->op));
    s->host_len = s->host_word = s->host_bit = 0;
}

/* Bits a pixel for a DP_PIX_WIDTH code (packed 24 bpp: drawn as bytes) */
static unsigned bpp_of(unsigned code)
{
    switch (code) {
    case 0:
        return 1;
    case 1:
        return 4;
    case 3:
    case 4:
    case 15:
        return 16;
    case 6:
    case 11:
    case 12:
    case 14:
        return 32;
    default:
        return 8;
    }
}

/* The mixes (DP_MIX codes): s the source colour, d the destination */
static uint32_t rp_mix(unsigned code, uint32_t s, uint32_t d, uint32_t chain,
                       unsigned bpp)
{
    switch (code) {
    case 0x00: return ~d;
    case 0x01: return 0;
    case 0x02: return ~0u;
    case 0x03: return d;
    case 0x04: return ~s;
    case 0x05: return d ^ s;
    case 0x06: return ~d ^ s;
    case 0x07: return s;
    case 0x08: return ~d | ~s;
    case 0x09: return d | ~s;
    case 0x0a: return ~d | s;
    case 0x0b: return d | s;
    case 0x0c: return d & s;
    case 0x0d: return ~d & s;
    case 0x0e: return d & ~s;
    case 0x0f: return ~d & ~s;
    case 0x17: {
        /* the average of each component; DP_CHAIN_MASK marks their top bits */
        uint32_t r = 0;
        unsigned lo = 0;

        for (unsigned b = 0; b < bpp; b++) {
            uint32_t m;

            if (!((chain >> b) & 1) && b + 1 < bpp) {
                continue;
            }
            m = width_mask(b - lo + 1);
            r |= ((((d >> lo) & m) + ((s >> lo) & m)) >> 1) << lo;
            lo = b + 1;
        }
        return r;
    }
    default:
        return s;
    }
}

static unsigned rp_host_have(RageProState *s)
{
    return (s->host_len - s->host_word) * 32 - s->host_bit;
}

/*
 * The next @bits of host data, in the order the chip takes them: words in
 * order; within a word bytes in address order, and below 8 bits a pixel
 * the leftmost pixel in the high bits of each byte unless DP_BYTE_PIX_ORDER;
 * 16- and 32-bit pixels byte swapped with HOST_BIG_ENDIAN_EN.
 */
static bool rp_host_take(RageProState *s, unsigned bits, uint32_t *value)
{
    uint32_t w;

    if (rp_host_have(s) < bits) {
        return false;
    }
    w = s->host[s->host_word];
    if (bits < 8) {
        unsigned in = s->host_bit % 8;
        unsigned shift = (s->regs[DP_PIX_WIDTH] & DP_LSB_FIRST) ?
                         in : 8 - bits - in;

        *value = (w >> ((s->host_bit / 8) * 8 + shift)) & width_mask(bits);
    } else {
        *value = (w >> s->host_bit) & width_mask(bits);
        if (s->regs[HOST_CNTL] & HOST_BE_EN) {
            if (bits == 16) {
                *value = bswap16(*value);
            } else if (bits == 32) {
                *value = bswap32(*value);
            }
        }
    }
    s->host_bit += bits;
    if (s->host_bit >= 32) {
        s->host_bit = 0;
        s->host_word++;
    }
    return true;
}

static uint32_t rp_vram_get(RageProState *s, uint64_t bit, unsigned bpp,
                            bool lsb_first)
{
    uint64_t byte = bit / 8;
    uint32_t v = 0;

    if (byte >= s->vram_size) {
        return 0;
    }
    if (bpp < 8) {
        unsigned in = bit % 8, shift = lsb_first ? in : 8 - bpp - in;

        return (s->vram_ptr[byte] >> shift) & width_mask(bpp);
    }
    for (unsigned i = 0; i < bpp / 8 && byte + i < s->vram_size; i++) {
        v |= (uint32_t)s->vram_ptr[byte + i] << (8 * i);
    }
    return v;
}

static void rp_vram_put(RageProState *s, uint64_t bit, unsigned bpp,
                        bool lsb_first, uint32_t value)
{
    uint64_t byte = bit / 8;

    if (byte >= s->vram_size) {
        return;
    }
    rp_mark(s, byte, byte + 4);
    if (bpp < 8) {
        unsigned in = bit % 8, shift = lsb_first ? in : 8 - bpp - in;
        uint8_t m = width_mask(bpp) << shift;

        s->vram_ptr[byte] = (s->vram_ptr[byte] & ~m) | ((value << shift) & m);
        return;
    }
    for (unsigned i = 0; i < bpp / 8 && byte + i < s->vram_size; i++) {
        s->vram_ptr[byte + i] = value >> (8 * i);
    }
}

/* The blit source's current pixel */
static uint32_t rp_source_pixel(RageProState *s)
{
    const uint32_t *r = s->regs;
    unsigned bpp = bpp_of((r[DP_PIX_WIDTH] >> 8) & 0xf);
    bool lsb = r[DP_PIX_WIDTH] & DP_LSB_FIRST;
    uint64_t pitch, base;

    if (r[SRC_CNTL] & SRC_LINEAR_EN) {
        return rp_vram_get(s, s->op.sbit, bpp, lsb);
    }
    if (s->op.sx < 0 || s->op.sy < 0) {
        return 0;
    }
    pitch = (uint64_t)(r[SRC_OFF_PITCH] >> 22) * 8;
    base = (uint64_t)(r[SRC_OFF_PITCH] & 0xfffff) * 64;
    return rp_vram_get(s, base + ((uint64_t)s->op.sy * pitch +
                                  (uint64_t)s->op.sx) * bpp, bpp, lsb);
}

/*
 * Moves the blit source on after a pixel (@row_end: it ended a destination
 * row): along a linear source; for lines along x only; for rectangles
 * across SRC_WIDTH1 pixels then down a row (a plain copy), or round the
 * pattern's width and height (the first span and rows from SRC_X/SRC_Y and
 * SRC_WIDTH1/HEIGHT1, the rest from the START registers and WIDTH2/HEIGHT2
 * when rotating).
 */
static void rp_source_next(RageProState *s, bool row_end)
{
    const uint32_t *r = s->regs;
    RageProOp *op = &s->op;
    uint32_t sc = r[SRC_CNTL], dc = r[DST_CNTL];
    unsigned bpp = bpp_of((r[DP_PIX_WIDTH] >> 8) & 0xf);
    int xdir = (dc & DST_X_DIR) ? 1 : -1, ydir = (dc & DST_Y_DIR) ? 1 : -1;
    bool rotate;
    unsigned w;

    if (sc & SRC_LINEAR_EN) {
        op->sbit += bpp;
        if (row_end && (sc & SRC_BYTE_ALIGN)) {
            op->sbit = (op->sbit + 7) & ~7ULL;
        }
        return;
    }
    if (op->line) {
        op->sx += (sc & SRC_LINE_X_DIR) ? 1 : -1;
        return;
    }
    rotate = (sc & SRC_PATT_EN) && (sc & SRC_PATT_ROT_EN);
    w = op->second_span ? (r[SRC_WIDTH2] & 0x3fff) : (r[SRC_WIDTH1] & 0x3fff);
    if (!w) {
        w = op->width;
    }
    op->scol++;
    op->sx += xdir;
    if (!(sc & SRC_PATT_EN)) {
        if (op->scol >= w || row_end) {
            op->scol = 0;
            op->sx = sext(r[SRC_X], 14);
            op->sy += ydir;
        }
        return;
    }
    if (op->scol >= w && !row_end) {
        op->scol = 0;
        op->sx = rotate ? sext(r[SRC_X_START], 14) : sext(r[SRC_X], 14);
        op->second_span = rotate;
    }
    if (row_end) {
        unsigned h;

        op->scol = 0;
        op->sx = sext(r[SRC_X], 14);
        op->second_span = false;
        h = op->second_rows ? (r[SRC_HEIGHT2] & 0x7fff) :
                              (r[SRC_HEIGHT1] & 0x7fff);
        if (!h) {
            h = op->height;
        }
        op->sy += ydir;
        if (++op->srow >= h) {
            op->srow = 0;
            op->sy = rotate ? sext(r[SRC_Y_START], 15) : sext(r[SRC_Y], 15);
            op->second_rows = rotate;
        }
    }
}

/* One pixel at (x, y); false, with nothing used, if host data is short */
static bool rp_engine_pixel(RageProState *s, int x, int y, bool new_row)
{
    const uint32_t *r = s->regs;
    RageProOp *op = &s->op;
    uint32_t pw = r[DP_PIX_WIDTH], src = r[DP_SRC];
    unsigned dcode = pw & 0xf, dbpp = bpp_of(dcode);
    unsigned hbpp = bpp_of((pw >> 16) & 0xf);
    bool packed24 = dcode == 5, lsb = pw & DP_LSB_FIRST;
    unsigned mono_src = (src >> 16) & 3, fsrc = (src >> 8) & 7, bsrc = src & 7;
    bool colour_host = fsrc == SRC_HOST || bsrc == SRC_HOST;
    bool triple = (pw & DP_HOST_TRIPLE) && mono_src == 2;
    unsigned need, px, code, which;
    uint32_t host_colour = 0, blit_colour = 0, sc, d, result, cmp, mask;
    uint32_t against, wm;
    bool m = true, blit;
    int left, right, top, bottom;
    uint64_t pitch, at;

    /* host data: to the next byte at each row, then all this pixel needs */
    if (new_row && (r[HOST_CNTL] & HOST_BYTE_ALIGN) &&
        ((mono_src == 2 && !triple) || (colour_host && hbpp < 8)) &&
        s->host_bit % 8) {
        s->host_bit = (s->host_bit + 7) & ~7u;
        if (s->host_bit >= 32) {
            s->host_bit = 0;
            s->host_word++;
        }
    }
    need = (mono_src == 2 && op->triple == 0 ? 1 : 0) +
           (colour_host ? hbpp : 0);
    if (rp_host_have(s) < need) {
        return false;
    }

    /* the mono bit */
    px = packed24 ? (unsigned)x / 3 : (unsigned)x;
    switch (mono_src) {
    case 1: {
        unsigned row = (unsigned)y & 7, col = px & 7;
        uint32_t bits = r[PAT_REG0 + row / 4];

        m = (r[PAT_CNTL] & PAT_MONO) ?
            (bits >> ((row % 4) * 8 + (lsb ? col : 7 - col))) & 1 : true;
        break;
    }
    case 2:
        if (op->triple == 0) {
            rp_host_take(s, 1, &op->triple_bit);
        }
        m = op->triple_bit & 1;
        if (triple) {
            op->triple = (op->triple + 1) % 3;
        }
        break;
    case 3:
        m = rp_source_pixel(s) & 1;
        break;
    default:
        break;
    }

    /* the colour sources: host data and the blit source move on every pixel */
    if (colour_host) {
        rp_host_take(s, hbpp, &host_colour);
    }
    blit = fsrc == SRC_BLIT || bsrc == SRC_BLIT || mono_src == 3;
    if (blit) {
        blit_colour = rp_source_pixel(s);
    }
    which = m ? fsrc : bsrc;
    switch (which) {
    case SRC_BKGD:
        sc = r[DP_BKGD_CLR];
        break;
    case SRC_FRGD:
        sc = r[DP_FRGD_CLR];
        break;
    case SRC_HOST:
        sc = host_colour;
        break;
    case SRC_BLIT:
        sc = blit_colour;
        break;
    case SRC_PATTERN:
        if (r[PAT_CNTL] & PAT_CLR_4X2) {
            sc = (r[PAT_REG0 + ((unsigned)y & 1)] >> (8 * (px & 3))) & 0xff;
        } else if (r[PAT_CNTL] & PAT_CLR_8X1) {
            sc = (r[PAT_REG0 + ((px >> 2) & 1)] >> (8 * (px & 3))) & 0xff;
        } else {
            sc = 0;
        }
        break;
    default:
        sc = 0;
        break;
    }
    if (packed24 && (which == SRC_BKGD || which == SRC_FRGD)) {
        sc = (sc >> (8 * ((unsigned)x % 3))) & 0xff;
    }
    sc &= width_mask(dbpp);
    if (blit) {
        rp_source_next(s, !op->line && op->col + 1 == op->width);
    }

    /* where it goes */
    left = sext(r[SC_LEFT], 14);
    right = sext(r[SC_RIGHT], 14);
    top = sext(r[SC_TOP], 15);
    bottom = sext(r[SC_BOTTOM], 15);
    if (x < left || x > right || y < top || y > bottom || x < 0 || y < 0) {
        return true;
    }
    pitch = (uint64_t)(r[DST_OFF_PITCH] >> 22) * 8;
    at = (uint64_t)(r[DST_OFF_PITCH] & 0xfffff) * 64 +
         ((uint64_t)y * pitch + (uint64_t)x) * dbpp;
    d = rp_vram_get(s, at, dbpp, lsb);
    code = m ? (r[DP_MIX] >> 16) & 0x1f : r[DP_MIX] & 0x1f;
    result = rp_mix(code, sc, d, r[DP_CHAIN_MASK], dbpp);

    /* the colour compare: true leaves the destination as it is */
    cmp = r[CLR_CMP_CNTL];
    mask = r[CLR_CMP_MSK];
    against = (((cmp >> 24) & 3) == 1 ? sc : d) & mask;
    switch (cmp & 7) {
    case 1:
        return true;
    case 4:
        if (against != (r[CLR_CMP_CLR] & mask)) {
            return true;
        }
        break;
    case 5:
        if (against == (r[CLR_CMP_CLR] & mask)) {
            return true;
        }
        break;
    default:
        break;
    }
    wm = r[DP_WRITE_MASK];
    if (packed24) {
        wm = (wm >> (8 * ((unsigned)x % 3))) & 0xff;
    }
    wm &= width_mask(dbpp);
    rp_vram_put(s, at, dbpp, lsb, (d & ~wm) | (result & wm));
    return true;
}

static void rp_engine_finish(RageProState *s)
{
    uint32_t *r = s->regs;
    uint32_t dc = r[DST_CNTL];
    RageProOp *op = &s->op;

    if (op->line) {
        /* DST_X and DST_Y rest on the last pixel */
        r[DST_X] = (uint32_t)op->x & 0x3fff;
        r[DST_Y] = (uint32_t)op->y & 0x7fff;
    } else {
        /* tiling: the next rectangle beside or below this one */
        if (dc & DST_X_TILE) {
            int w = (int)op->width * ((dc & DST_X_DIR) ? 1 : -1);

            r[DST_X] = (uint32_t)(sext(r[DST_X], 14) + w) & 0x3fff;
        }
        if (dc & DST_Y_TILE) {
            int h = (int)op->height * ((dc & DST_Y_DIR) ? 1 : -1);

            r[DST_Y] = (uint32_t)(sext(r[DST_Y], 15) + h) & 0x7fff;
        }
    }
    op->active = false;
    s->host_len = s->host_word = s->host_bit = 0;
}

/* Draws until the operation is done or needs host data that has not come */
static void rp_engine_run(RageProState *s)
{
    RageProOp *op = &s->op;
    uint32_t dc = s->regs[DST_CNTL];
    int xdir = (dc & DST_X_DIR) ? 1 : -1, ydir = (dc & DST_Y_DIR) ? 1 : -1;

    while (op->active) {
        if (op->line) {
            bool draw = op->count > 1 || op->last;
            bool ymajor = dc & DST_Y_MAJOR;

            if (draw && !rp_engine_pixel(s, op->x, op->y, false)) {
                break;
            }
            if (op->count == 1) {
                rp_engine_finish(s);
                break;
            }
            op->count--;
            /* the major axis steps every pixel, the minor as the error says */
            if (ymajor) {
                op->y += ydir;
            } else {
                op->x += xdir;
            }
            if (op->err < 0 || (op->err == 0 && (dc & DST_BRES_SIGN))) {
                op->err += op->inc;
            } else {
                op->err += op->dec;
                if (ymajor) {
                    op->x += xdir;
                } else {
                    op->y += ydir;
                }
            }
            continue;
        }
        if (!rp_engine_pixel(s, op->x, op->y, op->col == 0)) {
            break;
        }
        if (++op->col < op->width) {
            op->x += xdir;
            continue;
        }
        op->col = 0;
        op->x = op->x0;
        op->y += ydir;
        if (++op->row == op->height) {
            rp_engine_finish(s);
        }
    }
    /* keep the host data still to be used at the start of the buffer */
    if (s->host_word) {
        memmove(s->host, s->host + s->host_word,
                (s->host_len - s->host_word) * sizeof(uint32_t));
        s->host_len -= s->host_word;
        s->host_word = 0;
    }
    rp_flush_dirty(s);
}

static void rp_engine_start(RageProState *s, bool line)
{
    const uint32_t *r = s->regs;
    RageProOp *op = &s->op;
    uint32_t src = r[DP_SRC];
    unsigned fn, codes[2];
    bool host;

    rp_engine_reset(s);
    op->line = line;
    op->x = op->x0 = sext(r[DST_X], 14);
    op->y = sext(r[DST_Y], 15);
    if (line) {
        op->count = r[DST_BRES_LNTH] & 0x7fff;
        op->last = r[DST_CNTL] & DST_LAST_PEL;
        op->err = sext(r[DST_BRES_ERR], 18);
        op->inc = sext(r[DST_BRES_INC], 18);
        op->dec = sext(r[DST_BRES_DEC], 18);
        if (!op->count) {
            return;
        }
    } else {
        op->width = r[DST_WIDTH] & 0x3fff;
        op->height = r[DST_HEIGHT] & 0x7fff;
        if (!op->width || !op->height) {
            return;
        }
    }
    op->sx = sext(r[SRC_X], 14);
    op->sy = sext(r[SRC_Y], 15);
    op->sbit = (uint64_t)(r[SRC_OFF_PITCH] & 0xfffff) * 64;
    host = ((src >> 16) & 3) == 2 || ((src >> 8) & 7) == SRC_HOST ||
           (src & 7) == SRC_HOST;
    if (host && !(r[DST_CNTL] & DST_X_DIR) && !line) {
        rp_unimp(s, UNIMP_HOST_RTL,
                 "host data drawn right to left: taken in the order it comes");
    }
    if (r[DST_CNTL] & DST_24_ROT_EN) {
        rp_unimp(s, UNIMP_DST24_ROT,
                 "DST_24_ROT_EN: packed 24 bpp drawn from DP_PIX_WIDTH");
    }
    codes[0] = (r[DP_MIX] >> 16) & 0x1f;
    codes[1] = r[DP_MIX] & 0x1f;
    for (int i = 0; i < 2; i++) {
        if ((codes[i] >= 0x10 && codes[i] <= 0x16) || codes[i] >= 0x18) {
            rp_unimp(s, UNIMP_MIX, "a reserved mix: drawn as the source");
        }
    }
    if ((((src >> 8) & 7) == SRC_PATTERN || (src & 7) == SRC_PATTERN) &&
        !(r[PAT_CNTL] & (PAT_CLR_4X2 | PAT_CLR_8X1))) {
        rp_unimp(s, UNIMP_COLOUR_PATTERN,
                 "a colour pattern without 4x2 or 8x1: drawn as 0");
    }
    fn = r[CLR_CMP_CNTL] & 7;
    if (fn != 0 && fn != 1 && fn != 4 && fn != 5) {
        rp_unimp(s, UNIMP_COMPARE,
                 "a colour compare other than never, always, equal, "
                 "not equal: ignored");
    }
    op->active = true;
    rp_engine_run(s);
}

static void rp_engine_write(RageProState *s, unsigned index, uint32_t v)
{
    uint32_t *r = s->regs;

    if (index >= HOST_DATA0 && index <= HOST_DATA15) {
        /* one register at sixteen addresses */
        if (!s->op.active) {
            return;
        }
        if (s->host_len < HOST_WORDS) {
            s->host[s->host_len++] = v;
        }
        rp_engine_run(s);
        return;
    }
    /* anything else while an operation waits for host data ends it there */
    if (s->op.active) {
        rp_engine_reset(s);
    }
    r[index] = v;
    switch (index) {
    case DST_Y_X:
    case DST_Y_X2:
        r[DST_Y] = v & 0xffff;
        r[DST_X] = v >> 16;
        break;
    case DST_X_Y:
        r[DST_X] = v & 0xffff;
        r[DST_Y] = v >> 16;
        break;
    case DST_WIDTH:
        if (!(v >> 31)) {       /* unless DST_WIDTH_FILL_DIS */
            rp_engine_start(s, false);
        }
        break;
    case DST_HEIGHT_WIDTH:
        r[DST_HEIGHT] = v & 0xffff;
        r[DST_WIDTH] = v >> 16;
        rp_engine_start(s, false);
        break;
    case DST_X_WIDTH:
        r[DST_X] = v & 0xffff;
        r[DST_WIDTH] = v >> 16;
        rp_engine_start(s, false);
        break;
    case DST_WIDTH_HEIGHT:
        r[DST_WIDTH] = v & 0xffff;
        r[DST_HEIGHT] = v >> 16;
        rp_engine_start(s, false);
        break;
    case DST_BRES_LNTH:
    case LEAD_BRES_LNTH:
        r[DST_BRES_LNTH] = r[LEAD_BRES_LNTH] = v;
        if (v & 0x8000) {
            rp_unimp(s, UNIMP_TRAPEZOID, "a trapezoid: not drawn");
        }
        if (!(v & 0x80008000)) {        /* not LINE_DIS, not a trapezoid */
            rp_engine_start(s, true);
        }
        break;
    case SRC_Y_X:
        r[SRC_Y] = v & 0xffff;
        r[SRC_X] = v >> 16;
        break;
    case SRC_HEIGHT1_WIDTH1:
        r[SRC_HEIGHT1] = v & 0xffff;
        r[SRC_WIDTH1] = v >> 16;
        break;
    case SRC_Y_X_START:
        r[SRC_Y_START] = v & 0xffff;
        r[SRC_X_START] = v >> 16;
        break;
    case SRC_HEIGHT2_WIDTH2:
        r[SRC_HEIGHT2] = v & 0xffff;
        r[SRC_WIDTH2] = v >> 16;
        break;
    case SC_LEFT_RIGHT:
        r[SC_LEFT] = v & 0xffff;
        r[SC_RIGHT] = v >> 16;
        break;
    case SC_TOP_BOTTOM:
        r[SC_TOP] = v & 0xffff;
        r[SC_BOTTOM] = v >> 16;
        break;
    case DP_FRGD_BKGD_CLR:
        r[DP_FRGD_CLR] = v & 0xffff;
        r[DP_BKGD_CLR] = v >> 16;
        break;
    case GUI_TRAJ_CNTL:
        /* DST_CNTL, SRC_CNTL's low byte, PAT_CNTL and HOST_CNTL at once */
        r[DST_CNTL] = (r[DST_CNTL] & ~0xffffu) | (v & 0xffff);
        r[SRC_CNTL] = (r[SRC_CNTL] & ~0xffu) | ((v >> 16) & 0xff);
        r[PAT_CNTL] = (v >> 24) & 7;
        r[HOST_CNTL] = ((v >> 28) & 1) | (((v >> 29) & 1) << 1);
        break;
    default:
        break;
    }
}

/* ---- registers ---- */

static uint32_t rp_reg_read(RageProState *s, unsigned index, unsigned lanes)
{
    uint32_t v;

    index &= 0x1ff;
    switch (index) {
    case CRTC_VLINE:
        return (s->regs[index] & 0x7ff) | ((rp_current_line(s) & 0x7ff) << 16);
    case CRTC_INT_CNTL: {
        RageProTiming t;
        unsigned line;

        rp_latch_interrupts(s);
        t = rp_timing(s);
        line = rp_current_line(s);
        return (s->regs[index] & ~(INT_VBLANK | INT_ODD_LINE)) |
               (line >= t.visible ? INT_VBLANK : 0) |
               ((line & 1) ? INT_ODD_LINE : 0);
    }
    case GP_IO: {
        /* pins the chip drives read what it drives, the others float */
        uint32_t dir = s->regs[index] >> 16;
        uint32_t low = dir & ~s->regs[index];
        uint32_t in = GP_IO_INPUTS & ~(low & (GP_IO_SCL | GP_IO_SDA));

        return (s->regs[index] & 0xffff0000) |
               (((s->regs[index] & dir) | (~dir & in)) & 0xffff &
                ~GP_IO_HELD_LOW);
    }
    case CLOCK_CNTL:
        return (s->regs[index] & 0xff00ffff) |
               ((uint32_t)s->pll[(s->regs[index] >> 10) & 0x3f] << 16);
    case DAC_REGS:
        v = 0;
        if (lanes & 1) {
            v |= s->dac_windex;
        }
        if (lanes & 2) {
            v |= (uint32_t)s->palette[s->dac_rindex][s->dac_rphase] << 8;
            if (++s->dac_rphase == 3) {
                s->dac_rphase = 0;
                s->dac_rindex++;
            }
        }
        if (lanes & 4) {
            v |= (uint32_t)s->dac_mask << 16;
        }
        if (lanes & 8) {
            v |= (uint32_t)s->dac_rindex << 24;
        }
        return v;
    case CONFIG_CNTL:
        return (s->regs[index] & ~0x3ff3u) | 2 |
               (((pci_get_bar_addr(PCI_DEVICE(s), 0) >> 22) & 0x3ff) << 4);
    case MPP_CONFIG:
        return s->regs[index] & ~(1u << 30);    /* never busy */
    case FIFO_STAT:
        return 0;                               /* never behind */
    case GUI_STAT: {
        /* free command FIFO entries; busy while an operation waits for data */
        static const uint32_t fifo_size[4] = { 192, 128, 64, 128 };

        return fifo_size[s->regs[GUI_CNTL] & 3] << 16 | (s->op.active ? 1 : 0);
    }
    default:
        return s->regs[index];
    }
}

static void rp_reg_write(RageProState *s, unsigned index, uint32_t value,
                         unsigned lanes)
{
    uint32_t mask = lane_mask(lanes), old, merged;

    index &= 0x1ff;
    old = s->regs[index];
    merged = (old & ~mask) | (value & mask);
    switch (index) {
    case CRTC_INT_CNTL:
        rp_latch_interrupts(s);
        s->regs[index] = (old & ~INT_ENABLES & ~(value & mask & INT_STATUS)) |
                         (merged & INT_ENABLES);
        rp_update_irq(s);
        rp_schedule_interrupt(s);
        break;
    case CLOCK_CNTL:
        s->regs[index] = merged & 0xff00ffff;
        if ((lanes & 4) && (merged & PLL_WR_EN)) {
            s->pll[(merged >> 10) & 0x3f] = merged >> 16;
        }
        rp_schedule_interrupt(s);
        break;
    case BUS_CNTL:
        s->regs[index] = (merged & ~BUS_READ_ONLY & ~BUS_ONE_SHOTS) |
                         (old & BUS_READ_ONLY);
        rp_update_apertures(s);
        break;
    case MEM_CNTL:
        s->regs[index] = merged;
        rp_update_apertures(s);
        break;
    case DAC_REGS:
        /* bytes in address order: write index, data, mask, read index */
        if (lanes & 1) {
            s->dac_windex = value;
            s->dac_wphase = 0;
        }
        if (lanes & 2) {
            bool wide = s->regs[DAC_CNTL] & DAC_8BIT;

            s->dac_latch[s->dac_wphase] = (value >> 8) & (wide ? 0xff : 0x3f);
            if (++s->dac_wphase == 3) {
                memcpy(s->palette[s->dac_windex++], s->dac_latch, 3);
                s->dac_wphase = 0;
            }
        }
        if (lanes & 4) {
            s->dac_mask = value >> 16;
        }
        if (lanes & 8) {
            s->dac_rindex = value >> 24;
            s->dac_rphase = 0;
        }
        break;
    case DAC_CNTL:
        s->regs[index] = (merged & ~DAC_READ_ONLY) | (old & DAC_READ_ONLY);
        break;
    case CONFIG_CHIP_ID:
    case FIFO_STAT:
    case GUI_STAT:
        break;          /* read-only */
    case GEN_TEST_CNTL:
        s->regs[index] = (merged & ~GEN_EE_DATA_IN) | (old & GEN_EE_DATA_IN);
        if ((old & GEN_GUI_EN) && !(merged & GEN_GUI_EN)) {
            rp_engine_reset(s);         /* on the falling edge */
        }
        break;
    default:
        if (index >= ENGINE_FIRST && index < 0x100) {
            rp_engine_write(s, index, merged);
            break;
        }
        s->regs[index] = merged;
        if (index <= CRTC_GEN_CNTL) {
            rp_schedule_interrupt(s);   /* the timing may have changed */
        }
        break;
    }
}

/* A block pair: block 1 at 0, block 0 at 0x400 */
static unsigned rp_pair_index(uint32_t at)
{
    return (at & 0x400) ? ((at >> 2) & 0xff) : 0x100 + ((at >> 2) & 0xff);
}

static uint64_t rp_regs_read(RageProState *s, uint32_t offset, unsigned size)
{
    uint64_t v = 0;

    for (unsigned done = 0; done < size;) {
        uint32_t at = offset + done, in = at & 3;
        unsigned n = MIN(size - done, 4 - in);
        unsigned lanes = ((1u << n) - 1) << in;
        uint32_t r = rp_reg_read(s, rp_pair_index(at), lanes);
        uint32_t m = n == 4 ? 0xffffffffu : (1u << (8 * n)) - 1;

        v |= (uint64_t)((r >> (8 * in)) & m) << (8 * done);
        done += n;
    }
    return v;
}

static void rp_regs_write(RageProState *s, uint32_t offset, unsigned size,
                          uint64_t value)
{
    for (unsigned done = 0; done < size;) {
        uint32_t at = offset + done, in = at & 3;
        unsigned n = MIN(size - done, 4 - in);
        unsigned lanes = ((1u << n) - 1) << in;

        rp_reg_write(s, rp_pair_index(at),
                     (uint32_t)(value >> (8 * done)) << (8 * in), lanes);
        done += n;
    }
}

/*
 * The register windows at the top of each half of BAR 0 (2 KiB: block 1,
 * then block 0). Block 1 only with BUS_CNTL's EXT_REG_EN; neither with
 * APER_REG_DIS (then the aperture there is memory, or with less than 8 MiB
 * fitted, nothing).
 * The upper half's window swaps bytes as MEM_CNTL swaps that half's memory
 * (an Ultra 10's PROM diagnostics walk the scratch registers there).
 */
static uint64_t rp_window_read(RageProState *s, hwaddr addr, unsigned size,
                               bool upper)
{
    unsigned x = upper ? rp_swap_xor(s, true) : 0;
    uint64_t v = 0;

    if (x == 0) {
        return rp_regs_read(s, addr, size);
    }
    if (size == 4 && x == 3) {
        return bswap32(rp_regs_read(s, addr, 4));
    }
    for (unsigned i = 0; i < size; i++) {
        v |= rp_regs_read(s, (addr + i) ^ x, 1) << (8 * i);
    }
    return v;
}

static void rp_window_write(RageProState *s, hwaddr addr, uint64_t value,
                            unsigned size, bool upper)
{
    unsigned x = upper ? rp_swap_xor(s, true) : 0;

    if (x == 0) {
        rp_regs_write(s, addr, size, value);
    } else if (size == 4 && x == 3) {
        rp_regs_write(s, addr, 4, bswap32(value));
    } else {
        for (unsigned i = 0; i < size; i++) {
            rp_regs_write(s, (addr + i) ^ x, 1, (value >> (8 * i)) & 0xff);
        }
    }
}

static uint64_t rp_win_lo_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp_window_read(opaque, addr, size, false);
}

static void rp_win_lo_write(void *opaque, hwaddr addr, uint64_t v,
                            unsigned size)
{
    rp_window_write(opaque, addr, v, size, false);
}

static uint64_t rp_win_hi_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp_window_read(opaque, addr, size, true);
}

static void rp_win_hi_write(void *opaque, hwaddr addr, uint64_t v,
                            unsigned size)
{
    rp_window_write(opaque, addr, v, size, true);
}

static const MemoryRegionOps rp_window_ops[2] = {
    {
        .read = rp_win_lo_read,
        .write = rp_win_lo_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid = { .min_access_size = 1, .max_access_size = 4 },
        .impl = { .min_access_size = 1, .max_access_size = 4 },
    }, {
        .read = rp_win_hi_read,
        .write = rp_win_hi_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid = { .min_access_size = 1, .max_access_size = 4 },
        .impl = { .min_access_size = 1, .max_access_size = 4 },
    },
};

/* BAR 1: block 0's first 0x100 bytes in I/O space */
static uint64_t rp_io_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp_regs_read(opaque, 0x400 + (addr & 0xff), size);
}

static void rp_io_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    rp_regs_write(opaque, 0x400 + (addr & 0xff), size, v);
}

static const MemoryRegionOps rp_io_ops = {
    .read = rp_io_read,
    .write = rp_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* BAR 2: block 1 then block 0 */
static uint64_t rp_mm_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr < 0x800 ? rp_regs_read(opaque, addr, size) : 0;
}

static void rp_mm_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr < 0x800) {
        rp_regs_write(opaque, addr, size, v);
    }
}

static const MemoryRegionOps rp_mm_ops = {
    .read = rp_mm_read,
    .write = rp_mm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- the screen ---- */

static const unsigned depth_bits[8] = { 0, 4, 8, 16, 16, 24, 32, 0 };

static RageProScanout rp_scanout(RageProState *s)
{
    uint32_t gen = s->regs[CRTC_GEN_CNTL];
    uint32_t h = s->regs[CRTC_H_TOTAL_DISP], v = s->regs[CRTC_V_TOTAL_DISP];
    RageProScanout sc = { 0 };

    sc.extended = gen & GEN_EXT_DISP;
    if (!sc.extended) {
        return sc;      /* the VGA display: not modelled */
    }
    sc.double_scan = gen & GEN_DBL_SCAN;
    sc.width = (((h >> 16) & 0x1ff) + 1) * 8;
    sc.height = (((v >> 16) & 0x7ff) + 1) / (sc.double_scan ? 2 : 1);
    sc.depth = (gen >> 8) & 7;
    sc.blank = !(gen & GEN_CRTC_EN) ||
               (gen & (GEN_DISPLAY_DIS | GEN_DISP_REQ_DIS)) ||
               !depth_bits[sc.depth];
    if (sc.blank) {
        return sc;
    }
    sc.wide_dac = s->regs[DAC_CNTL] & DAC_8BIT;
    sc.nibble_swap = (gen >> 11) & 1;
    sc.base = (s->regs[CRTC_OFF_PITCH] & 0xfffff) * 8;
    sc.pitch = (s->regs[CRTC_OFF_PITCH] >> 22) * 8 * depth_bits[sc.depth] / 8;
    sc.mask = s->dac_mask;
    return sc;
}

static RageProCursor rp_cursor(RageProState *s)
{
    RageProCursor c = { 0 };
    uint32_t posn = s->regs[CUR_HORZ_VERT_POSN];
    uint32_t off = s->regs[CUR_HORZ_VERT_OFF];
    uint32_t gen = s->regs[CRTC_GEN_CNTL];

    if (!(s->regs[GEN_TEST_CNTL] & GEN_CURSOR_EN) || !(gen & GEN_EXT_DISP) ||
        !(gen & GEN_CRTC_EN)) {
        return c;
    }
    c.shown = true;
    c.x = posn & 0x7ff;
    c.y = (int)((posn >> 16) & 0x7ff) / ((gen & GEN_DBL_SCAN) ? 2 : 1);
    c.hoff = off & 0x3f;
    c.voff = (off >> 16) & 0x3f;
    c.bits = (s->regs[CUR_OFFSET] & 0xfffff) * 8;
    c.colour[0] = s->regs[CUR_CLR0] >> 8;
    c.colour[1] = s->regs[CUR_CLR1] >> 8;
    return c;
}

static uint8_t rp_byte(RageProState *s, uint32_t a)
{
    return a < s->vram_size ? s->vram_ptr[a] : 0;
}

/* A row of the picture as the CRTC scans it out, without the cursor */
static void rp_draw_row(RageProState *s, const RageProScanout *sc,
                        const uint32_t lut[3][256], const uint32_t *ilut,
                        unsigned y, uint32_t *out)
{
    uint32_t row = sc->base + y * sc->pitch;
    const uint8_t *m = s->vram_ptr + row;
    bool inside = row + (sc->width * depth_bits[sc->depth] + 7) / 8 <=
                  s->vram_size;

    if (sc->depth == 2 && inside) {
        for (unsigned x = 0; x < sc->width; x++) {
            out[x] = ilut[m[x]];
        }
        return;
    }
#define B(a) (inside ? m[(a)] : rp_byte(s, row + (a)))
    for (unsigned x = 0; x < sc->width; x++) {
        uint32_t p;

        switch (sc->depth) {
        case 1: {
            /* 4 bpp: the first pixel in the high nibble unless swapped */
            uint32_t b = B(x / 2);
            bool high = ((x & 1) == 0) != sc->nibble_swap;

            out[x] = ilut[(high ? b >> 4 : b) & 0xf];
            break;
        }
        case 2:
            out[x] = ilut[B(x)];
            break;
        case 3:
            p = B(2 * x) | B(2 * x + 1) << 8;
            out[x] = lut[0][((p >> 10) & 31) << 3] |
                     lut[1][((p >> 5) & 31) << 3] | lut[2][(p & 31) << 3];
            break;
        case 4:
            p = B(2 * x) | B(2 * x + 1) << 8;
            out[x] = lut[0][((p >> 11) & 31) << 3] |
                     lut[1][((p >> 5) & 63) << 2] | lut[2][(p & 31) << 3];
            break;
        case 5:
            out[x] = lut[0][B(3 * x + 2)] | lut[1][B(3 * x + 1)] |
                     lut[2][B(3 * x)];
            break;
        default:
            out[x] = lut[0][B(4 * x + 2)] | lut[1][B(4 * x + 1)] |
                     lut[2][B(4 * x)];
            break;
        }
    }
#undef B
}

/*
 * The hardware cursor over a row: 64 x 64, two bits a pixel (the first in
 * the low bits of each byte), 16 bytes a row: colour 0, colour 1,
 * transparent, or the screen inverted.
 */
static void rp_draw_cursor(RageProState *s, const RageProCursor *c,
                           unsigned width, unsigned y, uint32_t *out)
{
    unsigned j;

    if (!c->shown || (int)y < c->y) {
        return;
    }
    j = y - c->y;
    if (j + c->voff >= 64) {
        return;
    }
    for (unsigned col = c->hoff; col < 64; col++) {
        int x = c->x + (int)(col - c->hoff);
        unsigned code;

        if (x < 0 || x >= (int)width) {
            continue;
        }
        code = (rp_byte(s, c->bits + (j + c->voff) * 16 + col / 4) >>
                ((col % 4) * 2)) & 3;
        if (code < 2) {
            out[x] = c->colour[code];
        } else if (code == 3) {
            out[x] = ~out[x] & 0xffffff;
        }
    }
}

static bool rp_cursor_rows(const RageProCursor *c, unsigned y)
{
    return c->shown && (int)y >= c->y && (int)y < c->y + 64 - (int)c->voff;
}

static bool rp_gfx_update(void *opaque)
{
    RageProState *s = opaque;
    RageProScanout sc = rp_scanout(s);
    RageProCursor c = sc.extended && !sc.blank ? rp_cursor(s)
                                               : (RageProCursor){0};
    DisplaySurface *surface = qemu_console_surface(s->con);
    DirtyBitmapSnapshot *snap;
    uint32_t lut[3][256], ilut[256];
    bool all, cursor_moved;
    unsigned top, bottom, row_bytes;
    uint8_t *data;
    int stride;

    if (!sc.extended || !sc.width || !sc.height) {
        /* no mode set: a black screen */
        if (!surface || surface_width(surface) != 640 ||
            surface_height(surface) != 480 || s->shown.extended) {
            qemu_console_resize(s->con, 640, 480);
            surface = qemu_console_surface(s->con);
            memset(surface_data(surface), 0,
                   surface_stride(surface) * surface_height(surface));
            qemu_console_update(s->con, 0, 0, 640, 480);
        }
        s->shown = sc;
        return true;
    }
    if (surface_width(surface) != sc.width ||
        surface_height(surface) != sc.height) {
        qemu_console_resize(s->con, sc.width, sc.height);
        surface = qemu_console_surface(s->con);
        s->full_update = true;
    }
    all = s->full_update || memcmp(&sc, &s->shown, sizeof(sc)) ||
          memcmp(s->palette, s->shown_palette, sizeof(s->palette));
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, s->vram_size,
                                                  DIRTY_MEMORY_VGA);
    cursor_moved = all || memcmp(&c, &s->shown_cursor, sizeof(c)) ||
                   (c.shown && memory_region_snapshot_get_dirty(&s->vram, snap,
                                                                c.bits, 1024));

    for (unsigned i = 0; i < 256; i++) {
        for (unsigned k = 0; k < 3; k++) {
            uint8_t e = s->palette[i][k];

            lut[k][i] = (sc.wide_dac ? e : (uint32_t)((e << 2) | (e >> 4))) <<
                        (16 - 8 * k);
        }
    }
    for (unsigned i = 0; i < 256; i++) {
        unsigned j = i & sc.mask;

        ilut[i] = lut[0][j] | lut[1][j] | lut[2][j];
    }

    data = surface_data(surface);
    stride = surface_stride(surface);
    row_bytes = (sc.width * depth_bits[sc.depth] + 7) / 8;
    top = sc.height;
    bottom = 0;
    for (unsigned y = 0; y < sc.height; y++) {
        uint32_t *out = (uint32_t *)(data + y * stride);
        bool redo = all;

        if (!redo && !sc.blank) {
            redo = memory_region_snapshot_get_dirty(&s->vram, snap,
                                                    sc.base + y * sc.pitch,
                                                    row_bytes);
        }
        if (!redo && cursor_moved &&
            (rp_cursor_rows(&c, y) || rp_cursor_rows(&s->shown_cursor, y))) {
            redo = true;
        }
        if (!redo) {
            continue;
        }
        if (sc.blank) {
            memset(out, 0, sc.width * 4);
        } else {
            rp_draw_row(s, &sc, (const uint32_t (*)[256])lut, ilut, y, out);
            rp_draw_cursor(s, &c, sc.width, y, out);
        }
        top = MIN(top, y);
        bottom = y + 1;
    }
    g_free(snap);
    if (top < bottom) {
        qemu_console_update(s->con, 0, top, sc.width, bottom - top);
    }
    s->full_update = false;
    s->shown = sc;
    s->shown_cursor = c;
    memcpy(s->shown_palette, s->palette, sizeof(s->palette));
    return true;
}

static void rp_invalidate(void *opaque)
{
    RageProState *s = opaque;

    s->full_update = true;
}

/* Where the hardware cursor's image is, for the MCP pointer tools */
static bool rp_cursor_state(void *opaque, QemuCursorState *cs)
{
    RageProState *s = opaque;
    RageProCursor c = rp_cursor(s);

    if (!c.shown) {
        return false;
    }
    cs->visible = true;
    cs->x = c.x - (int)c.hoff;
    cs->y = c.y - (int)c.voff;
    cs->w = 64;
    cs->h = 64;
    if (c.bits + 1024 <= s->vram_size) {
        cs->shape = qemu_cursor_shape(0, s->vram_ptr + c.bits, 1024);
    }
    return true;
}

static const GraphicHwOps rp_gfx_ops = {
    .invalidate = rp_invalidate,
    .gfx_update = rp_gfx_update,
    .cursor_state = rp_cursor_state,
};

/* ---- the device ---- */

static void rp_reset(DeviceState *dev)
{
    RageProState *s = ATI_RAGE_PRO(dev);
    static const uint8_t pll_defaults[] = {
        0, 0, 0x24, 0xcf, 0xf6, 0x04, 0x00, 0xfd, 0x8e, 0x9e, 0x65, 0x05, 0x40
    };

    timer_del(s->crtc_timer);
    s->latched_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[CRTC_GEN_CNTL] = GEN_DISP_REQ_DIS;  /* display requests off */
    /* the size field, as X.Org's driver names it: 2, 4, 6 or 8 MiB */
    s->regs[MEM_CNTL] = s->vram_mb == 2 ? 3 : s->vram_mb == 4 ? 7 :
                        s->vram_mb == 6 ? 9 : 0xb;
    /* as a real Ultra 10 reads them at power-on: internal DAC, SGRAM */
    s->regs[DAC_CNTL] = 0x87010182;
    s->regs[CONFIG_STAT0] = 0x0080001d;
    s->regs[BUS_CNTL] = 0x7b33a040;
    s->regs[GEN_TEST_CNTL] = GEN_EE_DATA_IN;
    s->regs[CONFIG_CHIP_ID] = 0x7c004750;       /* revision 0x7c */
    s->regs[GUI_CNTL] = 1;                      /* a 128-entry command FIFO */
    memset(s->pll, 0, sizeof(s->pll));
    memcpy(s->pll, pll_defaults, sizeof(pll_defaults));
    s->pll[0x12] = 0x80;
    s->pll[0x14] = 0x10;
    rp_engine_reset(s);
    s->engine_warned = 0;
    memset(s->palette, 0, sizeof(s->palette));
    s->dac_windex = s->dac_rindex = s->dac_wphase = s->dac_rphase = 0;
    s->dac_mask = 0xff;
    rp_update_apertures(s);
    rp_update_irq(s);
    s->full_update = true;
}

static void rp_realize(PCIDevice *pdev, Error **errp)
{
    RageProState *s = ATI_RAGE_PRO(pdev);
    DeviceState *dev = DEVICE(pdev);
    uint8_t *c = pdev->config;

    /*
     * As a real Ultra 10's config space: medium DEVSEL, fast back-to-back,
     * interrupt pin A, min-grant 8.
     */
    pci_set_word(c + PCI_STATUS,
                 PCI_STATUS_FAST_BACK | PCI_STATUS_DEVSEL_MEDIUM);
    c[PCI_INTERRUPT_PIN] = 1;
    c[PCI_MIN_GNT] = 0x08;
    pci_set_long(c + 0x40, 0x0000000c);

    if (s->vram_mb != 2 && s->vram_mb != 4 && s->vram_mb != 6 &&
        s->vram_mb != 8) {
        error_setg(errp, "vram-mb must be 2, 4, 6 or 8");
        return;
    }
    s->vram_size = s->vram_mb * MiB;
    if (!memory_region_init_ram(&s->vram, OBJECT(s), "ati-rage-pro.vram",
                                s->vram_size, errp)) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);

    memory_region_init(&s->bar0, OBJECT(s), "ati-rage-pro.aperture",
                       2 * RP_HALF);
    memory_region_init_io(&s->bar0_bg, OBJECT(s), &rp_bg_ops, s,
                          "ati-rage-pro.unfitted", 2 * RP_HALF);
    memory_region_add_subregion_overlap(&s->bar0, 0, &s->bar0_bg, 0);
    for (int i = 0; i < 2; i++) {
        hwaddr base = i * RP_HALF;

        memory_region_init_alias(&s->half_ram[i], OBJECT(s),
                                 i ? "ati-rage-pro.big" : "ati-rage-pro.little",
                                 &s->vram, 0, s->vram_size);
        memory_region_add_subregion_overlap(&s->bar0, base, &s->half_ram[i], 1);
        memory_region_init_io(&s->half_swap[i], OBJECT(s), &rp_swap_ops[i], s,
                              i ? "ati-rage-pro.big-swap" :
                                  "ati-rage-pro.little-swap", s->vram_size);
        memory_region_add_subregion_overlap(&s->bar0, base, &s->half_swap[i],
                                            1);
        memory_region_set_enabled(&s->half_swap[i], false);
        memory_region_init_io(&s->half_regs[i], OBJECT(s), &rp_window_ops[i], s,
                              i ? "ati-rage-pro.big-regs" :
                                  "ati-rage-pro.little-regs", 0x800);
        for (int block = 0; block < 2; block++) {
            hwaddr at = block ? 0 : 0x400;

            memory_region_init_alias(&s->half_block[i][block], OBJECT(s),
                                     block ? "ati-rage-pro.block1" :
                                             "ati-rage-pro.block0",
                                     &s->half_regs[i], at, 0x400);
            memory_region_add_subregion_overlap(&s->bar0,
                                                base + RP_HALF - 0x800 + at,
                                                &s->half_block[i][block], 2);
        }
    }
    memory_region_init_io(&s->io, OBJECT(s), &rp_io_ops, s,
                          "ati-rage-pro.io", 0x100);
    memory_region_init_io(&s->mmregs, OBJECT(s), &rp_mm_ops, s,
                          "ati-rage-pro.mmregs", 0x1000);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_IO, &s->io);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmregs);

    s->crtc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rp_crtc_timer, s);
    s->dirty_lo = UINT64_MAX;
    s->dirty_hi = 0;
    s->con = qemu_graphic_console_create(dev, 0, &rp_gfx_ops, s);
}

static void rp_exit(PCIDevice *pdev)
{
    RageProState *s = ATI_RAGE_PRO(pdev);

    timer_free(s->crtc_timer);
    qemu_graphic_console_close(s->con);
}

static int rp_post_load(void *opaque, int version_id)
{
    RageProState *s = opaque;

    rp_update_apertures(s);
    rp_schedule_interrupt(s);
    s->full_update = true;
    return 0;
}

static const VMStateDescription vmstate_rp = {
    .name = "ati-rage-pro",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, RageProState),
        VMSTATE_UINT32_ARRAY(regs, RageProState, 512),
        VMSTATE_UINT8_ARRAY(pll, RageProState, 64),
        VMSTATE_UINT8_2DARRAY(palette, RageProState, 256, 3),
        VMSTATE_UINT8(dac_windex, RageProState),
        VMSTATE_UINT8(dac_rindex, RageProState),
        VMSTATE_UINT8(dac_wphase, RageProState),
        VMSTATE_UINT8(dac_rphase, RageProState),
        VMSTATE_UINT8(dac_mask, RageProState),
        VMSTATE_UINT8_ARRAY(dac_latch, RageProState, 3),
        VMSTATE_INT64(latched_at, RageProState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property rp_properties[] = {
    DEFINE_PROP_UINT32("vram-mb", RageProState, vram_mb, 4),
};

static void rp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = rp_realize;
    k->exit = rp_exit;
    k->vendor_id = RP_VENDOR_ATI;
    k->device_id = RP_DEVICE_GP;
    k->revision = 0x5c;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    /* the FCode that brings the chip up and gives OpenBoot its console */
    k->romfile = "QEMU,m64B.bin";
    dc->desc = "ATI 3D Rage Pro (Sun PGX24, Ultra 5/10 on-board graphics)";
    dc->vmsd = &vmstate_rp;
    device_class_set_props(dc, rp_properties);
    device_class_set_legacy_reset(dc, rp_reset);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo rp_info = {
    .name = TYPE_ATI_RAGE_PRO,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(RageProState),
    .class_init = rp_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void rp_register_types(void)
{
    type_register_static(&rp_info);
}

type_init(rp_register_types)
