/*
 * QEMU PCI S3 Trio (VGA compatible)
 *
 * Copyright (c) 2017 Hervé Poussineau
 * Copyright (c) 2026 Antoni Sawicki
 * Copyright (c) 2026 meowthink
 *
 * Register decoding, locking, raster operations, and
 * other accurancy-related fixes are derived from 86Box src/video/vid_s3.c:
 * Copyright 2008-2019 Sarah Walker.
 * Copyright 2016-2019 Miran Grca.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <http://www.gnu.org/licenses/>.
 */

/* S3 Trio is a very complex graphic card. Only some parts of them have
 * been implemented.
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/units.h"
#include "hw/core/loader.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_ids.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "vga_int.h"
#include "hw/display/vga.h"
#include "hw/display/vga_regs.h"
#include "hw/i2c/i2c.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/display/i2c-ddc.h"
#include "bt485.h"
#include "qom/object.h"
#include "trace.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "system/reset.h"
#include "system/memory.h"

#define TYPE_S3_TRIO "s3-trio"
#define TYPE_S3_V864 "s3-v864"
#define TYPE_S3_V964 "s3-v964"

enum {
    REG_DISP_STAT      = 0x00,
    REG_H_DISP         = 0x01,
    REG_H_SYNC_START   = 0x02,
    REG_H_SYNC_WID     = 0x03,
    REG_V_TOTAL        = 0x04,
    REG_V_DISP         = 0x05,
    REG_V_SYNC_STRT    = 0x06,
    REG_V_SYNC_WID     = 0x07,
    REG_DISP_CNTL      = 0x08,
    REG_H_TOTAL        = 0x09,
    REG_SUBSYS_STAT    = 0x10, /* read-only */
    REG_SUBSYS_CNTL    = 0x10, /* write-only */
    REG_ROM_PAGE_SEL   = 0x11,
    REG_ADVFUNC_CNTL   = 0x12,
    REG_CUR_Y          = 0x20,
    REG_CUR_X          = 0x21,
    REG_DESTY_AXSTP    = 0x22,
    REG_DESTX_DIASTP   = 0x23,
    REG_ERR_TERM       = 0x24,
    REG_MAJ_AXIS_PCNT  = 0x25,
    REG_GP_STAT        = 0x26, /* read-only */
    REG_CMD            = 0x26, /* write-only */
    REG_SHORT_STROKE   = 0x27,
    REG_BKGD_COLOR     = 0x28,
    REG_FRGD_COLOR     = 0x29,
    REG_WRT_MASK       = 0x2A,
    REG_RD_MASK        = 0x2B,
    REG_COLOR_CMP      = 0x2C,
    REG_BKGD_MIX       = 0x2D,
    REG_FRGD_MIX       = 0x2E,
    REG_MULTIFUNC_CNTL = 0x2F,
    REG_PIX_TRANS      = 0x38,
};

enum {
    DISP_STAT_SENSE = 0x0001,
};

enum {
    SUBSYS_STAT_VSYNC    = 0x01,
    SUBSYS_STAT_GE_BUSY  = 0x02,
    SUBSYS_STAT_FIFO_OVR = 0x04,
    SUBSYS_STAT_FIFO_EMP = 0x08,
    SUBSYS_STAT_IRQ_MASK = 0x0e,
};

enum {
    GP_STAT_BUSY = 0x0200,
    GP_STAT_DATA_AVAIL = 0x0100,
    GP_STAT_FIFO_EMPTY = 0x0400,
};

enum {
    CMD_WRTDATA  = 0x0001,
    CMD_PLANAR   = 0x0002,
    CMD_LASTPIX  = 0x0004,
    CMD_LINETYPE = 0x0008,
    CMD_DRAW     = 0x0010,
    CMD_INC_X    = 0x0020,
    CMD_YMAJAXIS = 0x0040,
    CMD_INC_Y    = 0x0080,
    CMD_PCDATA   = 0x0100,
    CMD_16BIT    = 0x0200,
    CMD_32BIT    = 0x0400,
    CMD_BYTSEQ   = 0x1000,
};

#define CMD_CMD_MASK 0xE000
enum {
    CMD_CMD_NOP    = 0x0000,
    CMD_CMD_LINE   = 0x2000,
    CMD_CMD_RECT   = 0x4000,
    CMD_CMD_RECTV1 = 0x6000,
    CMD_CMD_RECTV2 = 0x8000,
    CMD_CMD_LINEAF = 0xA000,
    CMD_CMD_BITBLT = 0xC000,
    CMD_CMD_PATBLT = 0xE000,
};

#define BKGD_MIX_BSS_MASK 0x0060
enum {
    BKGD_MIX_BSS_BKGD = 0x0000,
    BKGD_MIX_BSS_FRGD = 0x0020,
    BKGD_MIX_BSS_PIX  = 0x0040,
    BKGD_MIX_BSS_BMP  = 0x0060,
};

#define FRGD_MIX_FSS_MASK 0x0060
enum {
    FRGD_MIX_FSS_BKGD = 0x0000,
    FRGD_MIX_FSS_FRGD = 0x0020,
    FRGD_MIX_FSS_PIX  = 0x0040,
    FRGD_MIX_FSS_BMP  = 0x0060,
};

#define PIX_CNTL_MIXSEL_MASK 0x00C0
enum {
    PIX_CNTL_MIXSEL_FOREMIX = 0x0000,
    PIX_CNTL_MIXSEL_PATTERN = 0x0040,
    PIX_CNTL_MIXSEL_VAR     = 0x0080,
    PIX_CNTL_MIXSEL_TRANS   = 0x00C0,
};

typedef enum {
    S3_MODEL_TRIO,
    S3_MODEL_VISION864,
} S3Model;

typedef struct S3PolyEdge {
    int x;
    int y;
    int err;
    int dia;
    int ax;
    int sx;
    bool ymaj;
    int left;
    int end_x;
    int end_y;
} S3PolyEdge;

typedef struct S3TrioState {
    PCIDevice dev;
    VGACommonState vga;
    uint8_t model;
    MemoryRegion mmio_window;
    MemoryRegion linear_fb;
    bool lfb_mapped;
    uint16_t maj_axis, min_axis;
    PortioList portio;
    bool crtc_seq_shared;
    uint8_t dac_mask;
    Bt485State bt485; /* Vision964 only */
    bool bt485_lut_active;
    uint8_t bt485_lut[3][256];

    bitbang_i2c_interface bbi2c;
    I2CDDCState i2cddc;
    uint8_t ddc_reg;

    uint32_t dclk;
    uint32_t mclk;

    bool mmio_window_mapped;
    bool mmio_window_was_mapped; /* actual mapping before a state load */

    uint16_t disp_stat; /* 02e8 */
    uint16_t h_disp; /* 06e8 */
    uint16_t h_sync_strt; /* 0ae8 */
    uint16_t h_sync_wid; /* 0ee8 */
    uint16_t v_total; /* 12e8 */
    uint16_t v_disp; /* 16e8 */
    uint16_t v_sync_strt; /* 1ae8 */
    uint16_t v_sync_wid; /* 1ee8 */
    uint16_t disp_cntl; /* 22e8 */
    uint16_t h_total; /* 26e8 */
    uint16_t subsys_cntl; /* 42e8 (W) */
    uint16_t subsys_stat; /* 42e8 (R) */
    uint16_t rom_page_sel; /* 46e8 */
    uint16_t advfunc_cntl; /* 4ae8 */
    /* the generic line offset omits the S3 CR51 extension bits */
    void (*base_get_params)(VGACommonState *vga, VGADisplayParams *params);
    uint16_t cur_y; /* 82e8 */
    uint16_t cur_x; /* 86e8 */
    uint16_t desty_axstep; /* 8ae8 */
    uint16_t destx_diastp; /* 8ee8 */
    uint16_t err_term; /* 92e8 */
    uint16_t maj_axis_pcnt; /* 96e8 */
    uint16_t gp_stat; /* 9ae8 (R) */
    uint16_t cmd; /* 9ae8 (W) */
    uint16_t cur_y2; /* 82ea */
    uint16_t cur_x2; /* 86ea */
    uint16_t desty_axstep2; /* 8aea */
    uint16_t destx_distp2; /* 8eea */
    uint16_t err_term2; /* 92ea */
    uint16_t maj_axis_pcnt2; /* 96ea */
    uint16_t cmd2; /* 9aea */
    bool point_1_updated;
    bool point_2_updated;
    int poly_cx;
    int poly_cy;
    int poly_cx2;
    int poly_cy2;
    int poly_x;
    int poly_trapezoid;
    S3PolyEdge poly_edge[2];
    uint16_t short_stroke; /* 9ee8 */
    uint32_t bkgd_color; /* a2e8 */
    uint32_t frgd_color; /* a6e8 */
    uint32_t wrt_mask; /* aae8 */
    uint32_t rd_mask; /* aee8 */
    uint32_t color_cmp; /* b2e8 */
    uint16_t bkgd_mix; /* b6e8 */
    uint16_t frgd_mix; /* bae8 */
    uint16_t mfc[16]; /* bee8 */
    uint16_t multifunc_data; /* byte-write assembly of bee8 */
    bool read_sel_valid;
    uint16_t pix_trans; /* e2e8 */
    uint16_t pix_trans_ext; /* e2ea (image data extension, 32-bit transfers) */
    uint32_t xfer_pixel;    /* CPU pixel data received so far */
    int xfer_pixel_len;
    uint16_t xfer_lo;       /* low byte held for a pending 16-bit CPU transfer */
    bool xfer_lo_valid;

    /* S3 hardware graphics cursor */
    uint8_t cursor_fg[4];
    uint8_t cursor_bg[4];
    uint8_t cursor_fg_pos;
    uint8_t cursor_bg_pos;
    int last_cursor_x;
    int last_cursor_y;
    bool last_cursor_on;
    uint32_t last_cursor_hash;
    uint32_t last_cursor_addr;

    uint8_t origin_x;
    uint8_t origin_y;
    uint8_t unlock_pll;
    uint8_t unlock_compatibility_registers;
    uint8_t unlock_control_registers_1;
    uint8_t unlock_control_registers_2;
} S3TrioState;

typedef struct S3TrioClass {
    PCIDeviceClass parent_class;
    bool vision864;
    bool vision964;
} S3TrioClass;

OBJECT_DECLARE_TYPE(S3TrioState, S3TrioClass, S3_TRIO)

/* A Vision964 board has VRAM and a separate colour chip, here a Bt485. */
static inline bool s3_is_vision964(S3TrioState *s)
{
    return S3_TRIO_GET_CLASS(s)->vision964;
}

static inline bool s3_is_vision864(S3TrioState *s)
{
    return !s3_is_vision964(s) &&
           (s->model == S3_MODEL_VISION864 ||
            S3_TRIO_GET_CLASS(s)->vision864);
}

static inline bool s3_is_vision(S3TrioState *s)
{
    return s3_is_vision864(s) || s3_is_vision964(s);
}

/* FIXME: remove forward declarations */
static uint32_t get_color_from_mix(S3TrioState *s, uint16_t mix);
static uint32_t get_current_destination_bitmap(S3TrioState *s);
static uint32_t s3_mix_op(unsigned op, uint32_t src, uint32_t dst,
                          uint32_t mask);
static uint32_t s3_pixel_data_mix(S3TrioState *s, uint32_t cpu,
                                  uint32_t *src_out);
static void s3_pixel_data_write(S3TrioState *s, unsigned offset, uint64_t val,
                                unsigned size);
static void s3_pixel_data_write32(S3TrioState *s, uint32_t ext);
static uint32_t raster_op(S3TrioState *s, uint16_t mix, uint32_t *src_out);
static uint32_t get_color(S3TrioState *s, uint32_t *src_out);
static void s3_trio_update_irq(S3TrioState *s);
static bool s3_cursor_enabled(S3TrioState *s);
static uint32_t s3_cursor_addr(S3TrioState *s);
static int s3_pixel_bytes(S3TrioState *s);
static void s3_trio_update_cursor_shadow(S3TrioState *s);

#define min_axis_pcnt mfc[0]
#define scissors_t    mfc[1]
#define scissors_l    mfc[2]
#define scissors_b    mfc[3]
#define scissors_r    mfc[4]
#define mem_cntl      mfc[5]
#define pattern_l     mfc[8]
#define pattern_h     mfc[9]
#define pix_cntl      mfc[10]
#define color_compare mfc[14]

/*
 * CR58-5A map a linear framebuffer window at CR59:CR5A, with the size
 * selected by CR58. The 40p drivers map display memory this way.
 */
static void s3_trio_update_lfb(S3TrioState *s)
{
    static const uint32_t law_size[3] = { 64 * KiB, 1 * MiB, 2 * MiB };
    MemoryRegion *pcimem = pci_address_space(&s->dev);
    uint32_t base = (s->vga.cr[0x59] << 24) | (s->vga.cr[0x5a] << 16);
    unsigned code = s->vga.cr[0x58] & 0x03;
    uint64_t size = code < 3 ? law_size[code] :
                    (s3_is_vision(s) ? 8 * MiB : 4 * MiB);
    bool enable = (s->vga.cr[0x58] & 0x10) || (s->advfunc_cntl & 0x10);

    if (size > memory_region_size(&s->vga.vram)) {
        size = memory_region_size(&s->vga.vram);
    }
    base &= ~(uint32_t)(size - 1);

    memory_region_transaction_begin();
    if (s->lfb_mapped) {
        memory_region_del_subregion(pcimem, &s->linear_fb);
        s->lfb_mapped = false;
    }
    if (enable && base && base != 0xa0000 && size != 64 * KiB) {
        memory_region_set_size(&s->linear_fb, size);
        memory_region_add_subregion(pcimem, base, &s->linear_fb);
        s->lfb_mapped = true;
    }
    memory_region_transaction_commit();
}

/* S3 geometry engine and vertical retrace share one PCI interrupt line. */
static void s3_trio_update_irq(S3TrioState *s)
{
    pci_set_irq(&s->dev,
                !!(s->subsys_cntl & s->subsys_stat & SUBSYS_STAT_IRQ_MASK));
}

/* SUBSYS_CNTL bits 15-14 = 10b is a graphics engine software reset. */
static void s3_ge_reset(S3TrioState *s)
{
    s->cmd = 0;
    s->gp_stat = GP_STAT_FIFO_EMPTY;
    s->xfer_pixel = 0;
    s->xfer_pixel_len = 0;
    s->xfer_lo = 0;
    s->xfer_lo_valid = false;
    s->subsys_stat &= ~SUBSYS_STAT_GE_BUSY;
    s3_trio_update_irq(s);
}

#define MUL_TMISC_RSF 0x0010

/*
 * BKGD_COLOR, FRGD_COLOR, WRT_MASK, RD_MASK and COLOR_CMP are 32 bits wide.
 * A 32-bit access writes the whole register; RSF selects the half that a
 * 16-bit access sees (DB008-B 18-18, 86C928 10-12).
 */
static uint32_t *s3_trio_wide_register(S3TrioState *s, int reg)
{
    switch (reg) {
    case REG_BKGD_COLOR:
        return &s->bkgd_color;
    case REG_FRGD_COLOR:
        return &s->frgd_color;
    case REG_WRT_MASK:
        return &s->wrt_mask;
    case REG_RD_MASK:
        return &s->rd_mask;
    case REG_COLOR_CMP:
        return &s->color_cmp;
    default:
        return NULL;
    }
}

static uint16_t s3_trio_wide_read16(S3TrioState *s, uint32_t value)
{
    return (s->mfc[0xe] & MUL_TMISC_RSF) ? value >> 16 : value;
}

static void s3_trio_wide_write16(S3TrioState *s, uint32_t *reg, uint16_t value,
                                 bool word_access)
{
    bool toggle = word_access && s3_pixel_bytes(s) >= 3 &&
                  !(s->mfc[0xe] & 0x200);

    if (s->mfc[0xe] & MUL_TMISC_RSF) {
        *reg = (*reg & 0xffff) | ((uint32_t)value << 16);
    } else {
        *reg = (*reg & 0xffff0000) | value;
    }
    if (toggle) {
        s->mfc[0xe] ^= MUL_TMISC_RSF;
    }
}

static void s3_trio_wide_write32(S3TrioState *s, uint32_t *reg, uint32_t value)
{
    *reg = value;
    if (s3_pixel_bytes(s) >= 3 && !(s->mfc[0xe] & 0x200)) {
        s->mfc[0xe] ^= MUL_TMISC_RSF;
    }
}

/* CR50 bits 5-4 give 1, 2, 3 or 4 bytes per pixel (DB008-B table 9-3). */
static int s3_pixel_bytes(S3TrioState *s)
{
    switch ((s->vga.cr[0x50] >> 4) & 3) {
    case 1:
        return 2;
    case 2:
        return 3;
    case 3:
        return 4;
    default:
        return 1;
    }
}

/* 2-byte pixels are 5:6:5 or 5:5:5.
 *
 * CR67 bits 7-4 select the colour depth, as in 86Box vid_s3.c.  The
 * Vision864 and Trio32/64 use different encodings for the same field.
 */
static int s3_pixel_depth(S3TrioState *s)
{
    unsigned fmt = (s->vga.cr[0x67] >> 4) & 0xf;

    if (s3_is_vision964(s)) {
        /* Without the pixel port this is a plain VGA mode. */
        return bt485_pixel_port(&s->bt485) ? bt485_bpp(&s->bt485) : 0;
    }
    if (s3_is_vision864(s)) {
        switch (fmt) {
        case 2:
        case 3:
            return 15;
        case 4:
            return 24;
        case 5:
        case 6:
            return 16;
        case 7:
            return 32;
        default:
            return 8;
        }
    }
    switch (fmt) {
    case 3:
        return 15;
    case 5:
        return 16;
    case 7:
        return 24;
    case 13:
        return 32;
    default:
        return 8;
    }
}

/*
 * Packed pixels need CR3A bit 4, or enhanced mapping (CR31 bit 3) with
 * ADVFUNC_CNTL bit 0, as in 86Box vid_s3.c.
 */
static bool s3_enhanced_mode(S3TrioState *s)
{
    return (s->vga.cr[0x3a] & 0x10) ||
           ((s->vga.cr[0x31] & 0x08) && (s->advfunc_cntl & 0x01));
}

/* ADVFUNC_CNTL bit 0 without CR3A bit 4 always displays packed 8 bpp. */
static int s3_display_bpp(S3TrioState *s)
{
    if (!s3_is_vision964(s) && !(s->vga.cr[0x3a] & 0x10) &&
        (s->vga.cr[0x31] & 0x08) && (s->advfunc_cntl & 0x01)) {
        return 8;
    }
    return s3_pixel_depth(s);
}

static uint32_t s3_pixel_mask(S3TrioState *s)
{
    switch (s3_pixel_bytes(s)) {
    case 2:
        return 0xffff;
    case 3:
        return 0xffffff;
    case 4:
        return 0xffffffffu;
    default:
        return 0xff;
    }
}

/* Colour compare tests the source operand, before the ROP is applied. */
static bool s3_color_compare_reject(S3TrioState *s, uint32_t src)
{
    uint32_t cmp;

    if (!(s->color_compare & 0x100)) {
        return false;
    }
    cmp = s->color_cmp & s3_pixel_mask(s);
    src &= s3_pixel_mask(s);
    return (s->color_compare & 0x80) ? (src != cmp) : (src == cmp);
}

/* Display memory holds pixels in the byte order the CPU provides (LE). */
static uint32_t s3_read_pixel(S3TrioState *s, uint32_t offset)
{
    int bpp = s3_pixel_bytes(s);
    uint32_t value = 0;
    int i;

    for (i = 0; i < bpp; i++) {
        value |= (uint32_t)s->vga.vram_ptr[offset + i] << (8 * i);
    }
    return value;
}

/* All engine writes go through here: apply colour compare and WRT_MASK. */
static void s3_write_pixel(S3TrioState *s, uint32_t offset, uint32_t value,
                           uint32_t src)
{
    int bpp = s3_pixel_bytes(s);
    uint32_t mask = s->wrt_mask & s3_pixel_mask(s);
    uint32_t dst = s3_read_pixel(s, offset);
    int i;

    if (s3_color_compare_reject(s, src)) {
        return;
    }
    value = (value & mask) | (dst & ~mask);
    for (i = 0; i < bpp; i++) {
        s->vga.vram_ptr[offset + i] = (value >> (8 * i)) & 0xff;
    }
    memory_region_set_dirty(&s->vga.vram, offset, bpp);
}

/*
 * CR13/CR51 give the display pitch in 8-byte units. Bitmaps in display
 * memory use that stride, which is often wider than the visible width.
 */
static uint32_t s3_pitch(S3TrioState *s)
{
    uint32_t offset = s->vga.cr[0x13] | ((s->vga.cr[0x51] & 0x30) << 4);

    return offset ? offset * 8 : 1024;
}

static uint32_t s3_pixel_offset(S3TrioState *s, int x, int y, int *width)
{
    int w, h;

    s->vga.get_resolution(&s->vga, &w, &h);
    if (width) {
        *width = w;
    }
    return (uint32_t)y * s3_pitch(s) + (uint32_t)x * s3_pixel_bytes(s);
}

static inline int address_to_reg(uint32_t addr)
{
    assert((addr & 0x3ff) == 0x2e8);
    return addr >> 10;
}

/*
 * V864 specific feature:
 * shadowed extended CRTC registers into the sequencer registers
 * 0x1/0x7/0x12/0x42/0x5D/0x5E
 */
static bool s3_crtc_seq_shared(S3TrioState *s, unsigned int idx)
{
    if (s->crtc_seq_shared) {
        switch (idx) {
            case 0x01: /* CR1: horizontal display end */
            case 0x07: /* CR7: vertical overflow */
            case 0x12: /* CR12: vertical display end (low) */
            case 0x42: /* CR42: mode control */
            case 0x5d: /* CR5D: horizontal overflow */
            case 0x5e: /* CR5E: vertical overflow high */
                return true;
        }
    }
    return false;
}

static inline void do_cmd_done(S3TrioState *s)
{
    s->gp_stat = GP_STAT_FIFO_EMPTY;
    s->subsys_stat &= ~SUBSYS_STAT_GE_BUSY;
    s3_trio_update_irq(s);
}

static inline int s3_sext14(uint16_t value)
{
    return (int16_t)(value << 2) >> 2;
}

/*
 * Scissors: BEE8H indices 1-4, and index E bit 5 selects external clipping
 * (draw outside the box) instead of the box itself (DB008-B 10-6).
 */
static bool s3_clipped(S3TrioState *s, int x, int y)
{
    bool inside;

    x &= 0xfff;
    y &= 0xfff;
    inside = x >= (s->scissors_l & 0xfff) && x <= (s->scissors_r & 0xfff) &&
             y >= (s->scissors_t & 0xfff) && y <= (s->scissors_b & 0xfff);

    return (s->color_compare & 0x20) ? inside : !inside;
}

static uint32_t s3_mono_pixel(S3TrioState *s, bool fg, uint8_t cpu,
                              uint32_t *src_out)
{
    uint16_t mix = fg ? s->frgd_mix : s->bkgd_mix;
    uint32_t mask = s3_pixel_mask(s);
    uint32_t src;
    uint32_t dst = get_current_destination_bitmap(s);

    switch (mix & FRGD_MIX_FSS_MASK) {
    case FRGD_MIX_FSS_BKGD:
        src = s->bkgd_color;
        break;
    case FRGD_MIX_FSS_FRGD:
        src = s->frgd_color;
        break;
    case FRGD_MIX_FSS_PIX:
        src = cpu;
        break;
    default:
        src = 0;
        break;
    }
    if (src_out) {
        *src_out = src & mask;
    }
    return s3_mix_op(mix & 0x0f, src & mask, dst & mask, mask);
}

/* Eight-direction step used by radial lines and short strokes. */
static const int s3_step_x[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
static const int s3_step_y[8] = { 0, -1, -1, -1, 0, 1, 1, 1 };

static void move_to_next_pixel(S3TrioState *s)
{
    uint16_t line_len;
    int dx;
    int dy;

    switch (s->cmd & CMD_CMD_MASK) {
    case CMD_CMD_RECT:
        /* The rectangle is (MAJ_AXIS_PCNT+1) x (MIN_AXIS_PCNT+1) pixels. */
        line_len = s->maj_axis_pcnt + 1;
        dx = s->cmd & CMD_INC_X ? 1 : -1;
        dy = s->cmd & CMD_INC_Y ? 1 : -1;
        ++s->maj_axis;
        if (s->maj_axis < line_len) {
            s->cur_x += dx;
        } else {
            s->maj_axis = 0;
            s->cur_x -= (line_len - 1) * dx;
            s->cur_y += dy;
            s->min_axis++;
            if (s->min_axis == s->min_axis_pcnt + 1) {
                do_cmd_done(s);
            }
        }
        break;
    case CMD_CMD_LINE:
        if (s->cmd & CMD_LINETYPE) {
            int dir = (s->cmd >> 5) & 7;

            if (s->maj_axis >= (s->maj_axis_pcnt & 0xfff)) {
                do_cmd_done(s);
                break;
            }
            s->maj_axis++;
            s->cur_x = (s->cur_x + s3_step_x[dir]) & 0xfff;
            s->cur_y = (s->cur_y + s3_step_y[dir]) & 0xfff;
        } else {
            /* Bresenham: MAJ_AXIS_PCNT counts the steps, ERR_TERM carries the
             * error and DESTY_AXSTP/DESTX_DIASTP the axial/diagonal increments
             * (DB008-B 11-7). */
            int err = s3_sext14(s->err_term);
            int xs = (s->cmd & CMD_INC_X) ? 1 : -1;
            int ys = (s->cmd & CMD_INC_Y) ? 1 : -1;

            if (s->maj_axis >= (s->maj_axis_pcnt & 0xfff)) {
                do_cmd_done(s);
                break;
            }
            s->maj_axis++;
            if (s->cmd & CMD_YMAJAXIS) {
                s->cur_y += ys;
            } else {
                s->cur_x += xs;
            }
            if (err >= 0) {
                if (s->cmd & CMD_YMAJAXIS) {
                    s->cur_x += xs;
                } else {
                    s->cur_y += ys;
                }
                err += s3_sext14(s->destx_diastp);
            } else {
                err += s3_sext14(s->desty_axstep);
            }
            s->err_term = err & 0x3fff;
        }
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "s3_trio: invalid command 0x%x\n", s->cmd & CMD_CMD_MASK);
        do_cmd_done(s);
        break;
    }
}

static void s3_write_engine_pixel(S3TrioState *s, uint32_t value,
                                  uint32_t src)
{
    uint32_t offset;
    int bpp = s3_pixel_bytes(s);

    if (s3_clipped(s, s->cur_x, s->cur_y)) {
        return;
    }
    offset = s3_pixel_offset(s, s->cur_x, s->cur_y, NULL);
    trace_s3_vga_pixel(offset, value, s->cur_x, s->cur_y, s->maj_axis,
                       s->maj_axis_pcnt, s->min_axis, s->mfc[0],
                       s->gp_stat, s->cmd);
    if (s3_cursor_enabled(s) && offset < s->vga.vram_size) {
        uint32_t caddr = s3_cursor_addr(s);

        if (offset < caddr + 1024 && offset + bpp > caddr) {
            trace_s3_vga_cursor_pixel(offset, value, s->cur_x, s->cur_y);
        }
    }
    if (offset >= s->vga.vram_size ||
        offset + bpp > s->vga.vram_size) {
        return;
    }
    if (!(s->cmd & CMD_DRAW)) {
        return;
    }
    s3_write_pixel(s, offset, value, src);
}

static void do_cmd_write_one_pixel(S3TrioState *s, uint32_t value,
                                   uint32_t src)
{
    /* LASTPIX drops the last pixel of a line, not of every row (DB008-B 10-8). */
    if ((s->cmd & CMD_CMD_MASK) == CMD_CMD_LINE &&
        s->maj_axis == (s->maj_axis_pcnt & 0xfff) &&
        (s->cmd & CMD_LASTPIX)) {
        return;
    }
    s3_write_engine_pixel(s, value, src);
}

static void do_cmd_write_pixel(S3TrioState *s, uint32_t value, int data_bits)
{
    int bpp = s3_pixel_bytes(s);
    int i, size;
    uint32_t color, src;

    if (!(s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL))) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "s3_trio: %s called with no command expecting data\n",
                      __func__);
        return;
    }

    if (!(s->cmd & CMD_PCDATA)) {
        s->gp_stat |= GP_STAT_BUSY;
    }

    if (s->cmd & CMD_PLANAR) {
        trace_s3_vga_planar(value, s->cur_x, s->cur_y, s->maj_axis_pcnt,
                            s->min_axis_pcnt, s->cmd, s->frgd_mix,
                            s->bkgd_mix);
        /* Mask bits are consumed in the order written, MSB first
         * (DB008-B 10-9); bit 12 reverses the bytes. */
        size = data_bits;
        for (i = 0; i < size; i++) {
            int min_axis = s->min_axis;
            unsigned nbytes = size / 8;
            unsigned byteidx = (s->cmd & CMD_BYTSEQ) ?
                (i / 8) : (nbytes - 1 - i / 8);
            uint8_t byte = (value >> (8 * byteidx)) & 0xff;

            color = s3_mono_pixel(s, byte & (1u << (7 - (i % 8))),
                                  byte, &src);
            do_cmd_write_one_pixel(s, color, src);
            move_to_next_pixel(s);
            if (!(s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL))) {
                break;
            }
            if (s->min_axis != min_axis) {
                break;
            }
        }
    } else if ((s->pix_cntl & PIX_CNTL_MIXSEL_MASK) == PIX_CNTL_MIXSEL_VAR) {
        /* Monochrome mask bits select the foreground or background mix. */
        size = data_bits;
        for (i = 0; i < size; i++) {
            int min_axis = s->min_axis;
            unsigned nbytes = size / 8;
            unsigned byteidx = (s->cmd & CMD_BYTSEQ) ?
                (i / 8) : (nbytes - 1 - i / 8);
            uint8_t byte = (value >> (8 * byteidx)) & 0xff;

            color = s3_mono_pixel(s, byte & (1u << (7 - (i % 8))),
                                  byte, &src);
            do_cmd_write_one_pixel(s, color, src);
            move_to_next_pixel(s);
            if (!(s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL))) {
                break;
            }
            if (s->min_axis != min_axis) {
                break;
            }
        }
    } else {
        /* The engine deposits the transfer MSB first; bit 12 reverses a
         * unit's bytes, and one pixel may take several transfers. */
        size = data_bits / 8;
        for (i = 0; i < size; i++) {
            int lane = (s->cmd & CMD_BYTSEQ) ? (size - i - 1) : i;
            uint8_t byte = (value >> (8 * (size - lane - 1))) & 0xff;
            int min_axis = s->min_axis;

            s->xfer_pixel |= (uint32_t)byte << (8 * s->xfer_pixel_len);
            s->xfer_pixel_len++;
            if (s->xfer_pixel_len < bpp) {
                continue;
            }
            color = s3_pixel_data_mix(s, s->xfer_pixel, &src);
            do_cmd_write_one_pixel(s, color, src);
            s->xfer_pixel = 0;
            s->xfer_pixel_len = 0;
            move_to_next_pixel(s);
            if (!(s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL))) {
                break;
            }
            /* Line data is padded to a whole transfer unit; the leftover
             * pixels of that unit are dropped at the line end (DB008-B 10-9). */
            if (s->min_axis != min_axis) {
                break;
            }
        }
    }
}

/* Engine-generated pixels: the mix colour is already the memory value. */
static void do_cmd_write_engine_pixel(S3TrioState *s)
{
    uint32_t color, src = 0;

    if (!(s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL))) {
        return;
    }
    if (s->cmd & CMD_PCDATA) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "s3_trio: engine pixel with PC data command 0x%x\n",
                      s->cmd);
        do_cmd_done(s);
        return;
    }
    if (s->cmd & CMD_PLANAR) {
        /* across-the-plane fill with no CPU data: mask bits are all ones */
        color = raster_op(s, s->frgd_mix, &src);
    } else {
        color = get_color(s, &src);
    }
    do_cmd_write_one_pixel(s, color, src);
    move_to_next_pixel(s);
}

/*
 * Short Stroke Vectors: command 0 draws one or two strokes of up to four
 * pixels.  Each byte gives the length (bits 3-0), the draw enable (bit 4)
 * and the direction (bits 7-5), as in 86Box vid_s3.c.
 */
static void s3_do_short_stroke(S3TrioState *s, uint8_t ssv)
{
    int len = ssv & 0x0f;
    int dir = (ssv >> 5) & 7;
    int i;

    for (i = 0; i <= len; i++) {
        bool last = (i == len);

        if ((ssv & 0x10) && !(last && (s->cmd & CMD_LASTPIX))) {
            uint32_t src = 0;
            uint32_t color = raster_op(s, s->frgd_mix, &src);

            s3_write_engine_pixel(s, color, src);
        }
        if (!last) {
            s->cur_x = (s->cur_x + s3_step_x[dir]) & 0xfff;
            s->cur_y = (s->cur_y + s3_step_y[dir]) & 0xfff;
        }
    }
}

/*
 * Writing the high byte of SHORT_STROKE (9EE9H) starts both strokes;
 * BYTESEQ selects their order (DB008-B 10-8).
 */
static void do_short_stroke(S3TrioState *s)
{
    uint8_t lo = s->short_stroke & 0xff;
    uint8_t hi = s->short_stroke >> 8;

    if ((s->cmd & CMD_CMD_MASK) != CMD_CMD_NOP) {
        return;
    }
    if (s->cmd & CMD_PCDATA) {
        qemu_log_mask(LOG_UNIMP,
                      "s3_trio: short stroke with CPU data not implemented\n");
        return;
    }
    if (s->cmd & CMD_BYTSEQ) {
        s3_do_short_stroke(s, lo);
        s3_do_short_stroke(s, hi);
    } else {
        s3_do_short_stroke(s, hi);
        s3_do_short_stroke(s, lo);
    }
}

/* A 32-bit transfer arrives as E2E8 (low half) then E2EA (high half);
 * the extension write is what completes it (DB008-B 10-9). */
static void s3_pixel_data_write32(S3TrioState *s, uint32_t ext)
{
    s3_pixel_data_write(s, 0, ((uint32_t)ext << 16) | s->pix_trans, 4);
}

/* CPU pixel data for an "across the plane" (mask) command */
static void s3_pixel_data_write(S3TrioState *s, unsigned offset, uint64_t val,
                                unsigned size)
{
    unsigned i;

    if ((s->cmd & CMD_PLANAR) && (s->cmd & CMD_16BIT)) {
        for (i = 0; i < size; i++) {
            unsigned lane = (offset + i) & 1;
            uint8_t byte = (val >> (8 * i)) & 0xff;

            if (lane == 0) {
                s->xfer_lo = byte;
                s->xfer_lo_valid = true;
            } else {
                uint32_t unit = (s->xfer_lo_valid ? s->xfer_lo : 0) |
                                (byte << 8);

                do_cmd_write_pixel(s, unit, 16);
            }
        }
        return;
    }

    do_cmd_write_pixel(s, val, size * 8);
}

static uint32_t s3_mix_op(unsigned op, uint32_t src, uint32_t dst,
                          uint32_t mask)
{
    switch (op) {
    case 0x00: return ~dst & mask;
    case 0x01: return 0;
    case 0x02: return mask;
    case 0x03: return dst;
    case 0x04: return ~src & mask;
    case 0x05: return (src ^ dst) & mask;
    case 0x06: return ~(src ^ dst) & mask;
    case 0x07: return src;
    case 0x08: return ~(src & dst) & mask;
    case 0x09: return (~src | dst) & mask;
    case 0x0a: return (src | ~dst) & mask;
    case 0x0b: return (src | dst) & mask;
    case 0x0c: return (src & dst) & mask;
    case 0x0d: return (src & ~dst) & mask;
    case 0x0e: return (~src & dst) & mask;
    case 0x0f: return ~(src | dst) & mask;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "s3_trio: invalid MIX operation 0x%x\n",
                      op);
        return src;
    }
}

/* Select the source operand of a mix register before the ROP. */
static uint32_t s3_select_mix_source(S3TrioState *s, uint16_t mix,
                                     uint32_t src)
{
    uint32_t mask = s3_pixel_mask(s);

    switch (mix & FRGD_MIX_FSS_MASK) {
    case FRGD_MIX_FSS_BKGD:
        return s->bkgd_color & mask;
    case FRGD_MIX_FSS_FRGD:
        return s->frgd_color & mask;
    case FRGD_MIX_FSS_PIX:
        return s->pix_trans & mask;
    case FRGD_MIX_FSS_BMP:
        return src & mask;
    default:
        return src & mask;
    }
}

/* Apply a color mix (foreground or background) to an explicit src/dst pair. */
static uint32_t s3_mix_pixel(S3TrioState *s, uint16_t mix, uint32_t src,
                             uint32_t dst)
{
    uint32_t mask = s3_pixel_mask(s);
    uint32_t color = s3_select_mix_source(s, mix, src);

    return s3_mix_op(mix & 0x0f, color & mask, dst & mask, mask);
}


/* The MIXSEL register supplies the colour source for through-the-plane data
 * (DB008-B 10-13, 10-17). Return the source separately so colour compare can
 * test it before the ROP. */
static uint32_t s3_pixel_data_source(S3TrioState *s, uint32_t cpu,
                                     uint16_t *mix_out)
{
    uint32_t mask = s3_pixel_mask(s);
    uint16_t mix = s->frgd_mix;
    uint32_t dst;

    if ((s->pix_cntl & PIX_CNTL_MIXSEL_MASK) == PIX_CNTL_MIXSEL_TRANS) {
        /* The destination's read-enabled planes select the mix register. */
        uint32_t rd = s->rd_mask & mask;

        dst = get_current_destination_bitmap(s);
        if ((dst & rd) != rd) {
            mix = s->bkgd_mix;
        }
    } else if ((s->pix_cntl & PIX_CNTL_MIXSEL_MASK) != PIX_CNTL_MIXSEL_FOREMIX) {
        qemu_log_mask(LOG_UNIMP, "s3_trio: pixel transfer MIXSEL 0x%x\n",
                      (s->pix_cntl & PIX_CNTL_MIXSEL_MASK) >> 6);
    }

    *mix_out = mix;
    switch (mix & FRGD_MIX_FSS_MASK) {
    case FRGD_MIX_FSS_BKGD:
        return s->bkgd_color;
    case FRGD_MIX_FSS_FRGD:
        return s->frgd_color;
    case FRGD_MIX_FSS_PIX:
    default:
        return cpu;
    }
}

static uint32_t s3_pixel_data_mix(S3TrioState *s, uint32_t cpu,
                                  uint32_t *src_out)
{
    uint32_t mask = s3_pixel_mask(s);
    uint16_t mix;
    uint32_t src = s3_pixel_data_source(s, cpu, &mix);
    uint32_t dst = get_current_destination_bitmap(s);

    if (src_out) {
        *src_out = src;
    }
    return s3_mix_op(mix & 0x0f, src & mask, dst & mask, mask);
}

static void s3_do_cmd_patblt(S3TrioState *s)
{
    int bpp = s3_pixel_bytes(s);
    int width = s->maj_axis_pcnt + 1;
    int height = s->min_axis_pcnt + 1;
    int dx = (s->cmd & CMD_INC_X) ? 1 : -1;
    int dy = (s->cmd & CMD_INC_Y) ? 1 : -1;
    int src_x = s->cur_x;
    int src_y = s->cur_y;
    int dst_x = s->destx_diastp;
    int dst_y = s->desty_axstep;
    int res_width, res_height;
    int x, y;

    s->vga.get_resolution(&s->vga, &res_width, &res_height);

    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            int px = dst_x + dx * x;
            int py = dst_y + dy * y;
            int sx = src_x + ((dst_x + dx * x) & 7);
            int sy = src_y + ((dst_y + dy * y) & 7);
            uint32_t src_off, dst_off;
            uint32_t src, dst, out;
            int mixsel = s->pix_cntl & PIX_CNTL_MIXSEL_MASK;

            if (px < 0 || py < 0 || px >= res_width || py >= res_height) {
                continue;
            }
            if (s3_clipped(s, px, py)) {
                continue;
            }
            /* The pattern may be off-screen; only memory bounds apply. */
            src_off = s3_pixel_offset(s, sx, sy, NULL);
            dst_off = s3_pixel_offset(s, px, py, NULL);
            if (sx < 0 || sy < 0 ||
                src_off >= s->vga.vram_size ||
                src_off + bpp > s->vga.vram_size ||
                dst_off >= s->vga.vram_size ||
                dst_off + bpp > s->vga.vram_size) {
                continue;
            }
            src = s3_read_pixel(s, src_off);
            dst = s3_read_pixel(s, dst_off);

            if (mixsel == PIX_CNTL_MIXSEL_TRANS ||
                mixsel == PIX_CNTL_MIXSEL_PATTERN) {
                uint32_t rd = s->rd_mask & s3_pixel_mask(s);

                out = s3_mix_pixel(s,
                                   ((src & rd) == rd) ? s->frgd_mix
                                                      : s->bkgd_mix,
                                   src, dst);
            } else {
                out = s3_mix_pixel(s, s->frgd_mix, src, dst);
            }
            if (s->cmd & CMD_DRAW) {
                s3_write_pixel(s, dst_off, out, src);
            }
        }
    }
}

static uint32_t get_current_source_bitmap(S3TrioState *s)
{
    qemu_log_mask(LOG_UNIMP,
                  "s3_trio: unimplemented source operand BMP\n");
    return 0;
}

static uint32_t get_current_destination_bitmap(S3TrioState *s)
{
    int bpp = s3_pixel_bytes(s);
    uint32_t off = s3_pixel_offset(s, s->cur_x, s->cur_y, NULL);

    if (off >= s->vga.vram_size || off + bpp > s->vga.vram_size) {
        return 0;
    }
    return s3_read_pixel(s, off);
}

static uint32_t get_color_from_mix(S3TrioState *s, uint16_t mix)
{
    switch (mix & FRGD_MIX_FSS_MASK) {
    case FRGD_MIX_FSS_BKGD:
        return s->bkgd_color;
    case FRGD_MIX_FSS_FRGD:
        return s->frgd_color;
    case FRGD_MIX_FSS_PIX:
        return s->pix_trans;
    case FRGD_MIX_FSS_BMP:
        return get_current_source_bitmap(s);
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "s3_trio: invalid FSS 0x%x\n",
                      (s->frgd_mix & FRGD_MIX_FSS_MASK) >> 5);
        return 0;
    }
}

static uint32_t raster_op(S3TrioState *s, uint16_t mix, uint32_t *src_out)
{
    uint32_t src = get_color_from_mix(s, mix);
    uint32_t dst = get_current_destination_bitmap(s);
    uint32_t mask = s3_pixel_mask(s);

    if (src_out) {
        *src_out = src;
    }
    return s3_mix_op(mix & 0x0f, src & mask, dst & mask, mask);
}

static uint32_t get_foreground_color(S3TrioState *s, uint32_t *src_out)
{
    return raster_op(s, s->frgd_mix, src_out);
}

#if 0
static uint16_t get_background_color(S3TrioState *s)
{
    return raster_op(s, s->bkgd_mix);
}
#endif

static uint32_t get_color(S3TrioState *s, uint32_t *src_out)
{
    uint16_t mix;
    uint32_t src;
    uint32_t dst;
    uint32_t mask;

    *src_out = 0;

    if (s->cmd & CMD_PLANAR) {
        *src_out = 0xffff;
        return 0xffff;
    }

    switch (s->pix_cntl & PIX_CNTL_MIXSEL_MASK) {
    case PIX_CNTL_MIXSEL_FOREMIX:
        return get_foreground_color(s, src_out);
    case PIX_CNTL_MIXSEL_PATTERN:
        qemu_log_mask(LOG_UNIMP, "s3_trio: unimplemented mixel PATTERN\n");
        return get_foreground_color(s, src_out);
    case PIX_CNTL_MIXSEL_VAR:
        qemu_log_mask(LOG_UNIMP, "s3_trio: unimplemented mixel VAR\n");
        return get_foreground_color(s, src_out);
    case PIX_CNTL_MIXSEL_TRANS:
        /* Destination read-mask selects foreground or background mix. */
        mask = s3_pixel_mask(s);
        dst = get_current_destination_bitmap(s);
        mix = ((dst & (s->rd_mask & mask)) != (s->rd_mask & mask)) ?
              s->bkgd_mix : s->frgd_mix;
        src = get_color_from_mix(s, mix);
        *src_out = src;
        return s3_mix_op(mix & 0x0f, src & mask, dst & mask, mask);
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "s3_trio: invalid MIXSEL 0x%x\n",
                      (s->pix_cntl & PIX_CNTL_MIXSEL_MASK) >> 6);
        return 0;
    }
}


static void s3_polygon_edge_start(S3TrioState *s, int e, int x1, int y1,
                                  int x2, int y2)
{
    int adx = abs(x2 - x1);
    int ady = abs(y2 - y1);

    s->poly_edge[e].x = x1;
    s->poly_edge[e].y = y1;
    s->poly_edge[e].dia = 2 * (MIN(adx, ady) - MAX(adx, ady));
    s->poly_edge[e].ax = 2 * MIN(adx, ady);
    s->poly_edge[e].sx = (x2 < x1) ? -1 : 1;
    s->poly_edge[e].ymaj = (ady > adx);
    s->poly_edge[e].err = 2 * MIN(adx, ady) - MAX(adx, ady) - (x2 > x1);
    s->poly_edge[e].left = MAX(adx, ady);
    s->poly_edge[e].end_x = x2;
    s->poly_edge[e].end_y = y2;
}

static int s3_polygon_edge_row_end(S3TrioState *s, int e)
{
    S3PolyEdge *edge = &s->poly_edge[e];

    if (!edge->ymaj) {
        while (edge->left && edge->err < 0) {
            edge->x += edge->sx;
            edge->err += edge->ax;
            edge->left--;
        }
    }
    return edge->x;
}

static void s3_polygon_edge_down(S3TrioState *s, int e)
{
    S3PolyEdge *edge = &s->poly_edge[e];

    if (!edge->left) {
        return;
    }

    edge->y++;
    if (edge->ymaj) {
        if (edge->err >= 0) {
            edge->x += edge->sx;
            edge->err += edge->dia;
        } else {
            edge->err += edge->ax;
        }
    } else {
        edge->x += edge->sx;
        edge->err += edge->dia;
    }
    edge->left--;
}

static void s3_polygon_setup(S3TrioState *s)
{
    if (s->point_1_updated) {
        s3_polygon_edge_start(s, 0, s->poly_cx >> 20, s->poly_cy,
                              s->destx_diastp & 0xfff, s->desty_axstep & 0xfff);
        s->point_1_updated = false;
    }
    if (s->point_2_updated) {
        s3_polygon_edge_start(s, 1, s->poly_cx2 >> 20, s->poly_cy2,
                              s->destx_distp2 & 0xfff, s->desty_axstep2 & 0xfff);
        s->point_2_updated = false;
    }
    s->poly_trapezoid = 0;
}

static void s3_trapezoid_setup(S3TrioState *s)
{
    s3_polygon_edge_start(s, 0, s->poly_cx >> 20, s->poly_cy,
                          s->destx_diastp & 0xfff, s->desty_axstep & 0xfff);
    s3_polygon_edge_start(s, 1, s->poly_cx2 >> 20, s->poly_cy,
                          s->destx_distp2 & 0xfff, s->desty_axstep & 0xfff);
    s->point_1_updated = false;
    s->point_2_updated = false;
    s->poly_trapezoid = 1;
}

static void s3_trapezoid_bres_edge(S3TrioState *s, int e, int x, int y,
                                   int err, int dia, int ax, int maj,
                                   uint16_t dir)
{
    S3PolyEdge *edge = &s->poly_edge[e];

    edge->x = x;
    edge->y = y;
    edge->err = err;
    edge->dia = dia;
    edge->ax = ax;
    edge->sx = (dir & 0x20) ? 1 : -1;
    edge->ymaj = !!(dir & 0x40);
    edge->left = maj & 0xfff;
    edge->end_x = x;
    edge->end_y = 0x7fffffff;
}

static void s3_trapezoid_bres_setup(S3TrioState *s)
{
    s3_trapezoid_bres_edge(s, 0, s->poly_cx >> 20, s->poly_cy,
                           s->err_term, s3_sext14(s->destx_diastp),
                           s3_sext14(s->desty_axstep), s->maj_axis_pcnt, s->cmd);
    s3_trapezoid_bres_edge(s, 1, s->poly_cx2 >> 20, s->poly_cy2,
                           s->err_term2, s3_sext14(s->destx_distp2),
                           s3_sext14(s->desty_axstep2), s->maj_axis_pcnt2,
                           s->cmd2);
    s->point_1_updated = false;
    s->point_2_updated = false;
    s->poly_trapezoid = 2;
}

static bool s3_polygon_row(S3TrioState *s, int *width)
{
    int xl, xr;

    if (s->poly_edge[0].y >= s->poly_edge[0].end_y ||
        s->poly_edge[1].y >= s->poly_edge[1].end_y) {
        return false;
    }

    xl = s3_polygon_edge_row_end(s, 0);
    if (s->poly_trapezoid == 2 && !s->poly_edge[0].left) {
        return false;
    }
    xr = s3_polygon_edge_row_end(s, 1);
    if (s->poly_trapezoid && xl > xr) {
        int t = xl;
        xl = xr;
        xr = t;
    }
    s->poly_cy = s->poly_edge[0].y;
    s->poly_x = xl;
    *width = (xl < xr) ? (xr - xl + 1) : 0;
    return true;
}

static void s3_polygon_end(S3TrioState *s)
{
    for (int e = 0; e < 2; e++) {
        if (s->poly_edge[e].y >= s->poly_edge[e].end_y) {
            if (e) {
                s->poly_cx2 = s->poly_edge[e].end_x << 20;
                s->poly_cy2 = s->poly_edge[e].end_y;
            } else {
                s->poly_cx = s->poly_edge[e].end_x << 20;
                s->poly_cy = s->poly_edge[e].end_y;
            }
        }
    }
    s->cur_x = s->poly_edge[0].x & 0xfff;
    s->cur_y = s->poly_edge[0].y & 0xfff;
    s->cur_x2 = s->poly_edge[1].x & 0xfff;
    s->cur_y2 = s->poly_edge[1].y & 0xfff;
}

static void s3_do_cmd_polygon(S3TrioState *s, int cmd)
{
    int bpp = s3_pixel_bytes(s);
    int x_count;

    if (!s3_is_vision(s)) {
        qemu_log_mask(LOG_UNIMP,
                      "s3_trio: polygon/trapezoid only on Vision chips\n");
        do_cmd_done(s);
        return;
    }

    if (cmd == 4) {
        s3_trapezoid_setup(s);
    } else if (cmd == 5) {
        s3_trapezoid_bres_setup(s);
    } else {
        s3_polygon_setup(s);
    }

    if (s->cmd & CMD_PCDATA) {
        /* CPU-fed polygon/trapezoid source is not modeled yet. */
        qemu_log_mask(LOG_UNIMP,
                      "s3_trio: polygon/trapezoid CPU data not implemented\n");
    }

    while (s3_polygon_row(s, &x_count)) {
        int y = s->poly_cy & 0xfff;

        while (x_count-- > 0) {
            int x = s->poly_x & 0xfff;
            uint32_t dst_off = s3_pixel_offset(s, x, y, NULL);
            uint32_t dst;

            if (!s3_clipped(s, x, y) && dst_off + bpp <= s->vga.vram_size) {
                dst = s3_read_pixel(s, dst_off);
                if (s->cmd & CMD_DRAW) {
                    uint32_t src = get_color(s, NULL);
                    uint32_t mixed = s3_mix_pixel(s, s->frgd_mix, src, dst);

                    s3_write_pixel(s, dst_off, mixed, src);
                }
            }
            s->poly_x++;
        }

        s3_polygon_edge_down(s, 0);
        s3_polygon_edge_down(s, 1);
    }

    s3_polygon_end(s);
}
static void s3_do_cmd_bitblt(S3TrioState *s)
{
    int bpp = s3_pixel_bytes(s);
    int xs = (s->cmd & CMD_INC_X) ? 1 : -1;
    int ys = (s->cmd & CMD_INC_Y) ? 1 : -1;
    int x1 = s->cur_x;
    int y1 = s->cur_y;
    int x2 = s->destx_diastp;
    int y2 = s->desty_axstep;
    int width = s->maj_axis_pcnt + 1;
    int height = s->min_axis_pcnt + 1;
    uint32_t rd = s->rd_mask & s3_pixel_mask(s);
    int x, y;

    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            int sx = x1 + x * xs;
            int sy = y1 + y * ys;
            int dx = x2 + x * xs;
            int dy = y2 + y * ys;
            uint32_t src_off = s3_pixel_offset(s, sx, sy, NULL);
            uint32_t dst_off = s3_pixel_offset(s, dx, dy, NULL);
            uint16_t mix = s->frgd_mix;
            uint32_t src, dst;

            if (sx < 0 || sy < 0 || dx < 0 || dy < 0 ||
                src_off >= s->vga.vram_size ||
                dst_off >= s->vga.vram_size ||
                src_off + bpp > s->vga.vram_size ||
                dst_off + bpp > s->vga.vram_size) {
                continue;
            }
            if (s3_clipped(s, dx, dy)) {
                continue;
            }
            src = s3_read_pixel(s, src_off);
            dst = s3_read_pixel(s, dst_off);
            if (s->cmd & CMD_DRAW) {
                int mixsel = s->pix_cntl & PIX_CNTL_MIXSEL_MASK;
                uint32_t out;

                if (mixsel == PIX_CNTL_MIXSEL_TRANS ||
                    mixsel == PIX_CNTL_MIXSEL_PATTERN) {
                    mix = ((src & rd) == rd) ? s->frgd_mix : s->bkgd_mix;
                }
                out = s3_mix_pixel(s, mix, src, dst);
                s3_write_pixel(s, dst_off, out, src);
            }
        }
    }
}

static void do_cmd_init(S3TrioState *s)
{
    /* BUSY stays set while a CPU data command waits for its data; the
     * GP_STAT read hides it for PCDATA commands (see s3_gp_stat). */
    s->gp_stat = GP_STAT_FIFO_EMPTY | GP_STAT_BUSY;
    if (!(s->cmd & CMD_PCDATA)) {
        s->subsys_stat |= SUBSYS_STAT_GE_BUSY;
    }
    s->maj_axis = 0;
    s->min_axis = 0;
    s3_trio_update_irq(s);
}

static void do_cmd(S3TrioState *s)
{
    trace_s3_vga_cmd(s->cmd);
    trace_s3_vga_cmd_full(s->cmd, s->cur_x, s->cur_y, s->destx_diastp,
                          s->desty_axstep, s->maj_axis_pcnt, s->min_axis_pcnt,
                          s->pix_cntl);
    trace_s3_vga_mix_state(s->frgd_mix, s->bkgd_mix, s->rd_mask, s->wrt_mask,
                           s->frgd_color, s->bkgd_color, s->color_cmp,
                           s->color_compare);

    s->xfer_lo_valid = false;
    s->xfer_pixel = 0;
    s->xfer_pixel_len = 0;

    do_cmd_init(s);

    if (s->cmd & CMD_PCDATA) {
        s->gp_stat |= GP_STAT_DATA_AVAIL;
    }

    if ((s->cmd & CMD_WRTDATA) == 0) {
        qemu_log_mask(LOG_UNIMP,
                      "s3_trio: CMD_WRTDATA=0 not implemented (%04x)\n", s->cmd);
    }

    switch (s->cmd & CMD_CMD_MASK) {
    case CMD_CMD_NOP:
        /* Short stroke vectors are started by a SHORT_STROKE write. */
        do_cmd_done(s);
        break;
    case CMD_CMD_LINE:
        if ((s->cmd & CMD_LINETYPE) == 0) {
            trace_s3_vga_cmd_line_bresenham(s->cur_x, s->cur_y,
                                            s->cmd & CMD_INC_X ? 1 : -1,
                                            s->cmd & CMD_INC_Y ? 1 : -1,
                                            s->maj_axis_pcnt,
                                            s->cmd & CMD_YMAJAXIS ? 'Y' : 'X');
            if (!(s->cmd & CMD_PCDATA)) {
                while (s->gp_stat & GP_STAT_BUSY) {
                    do_cmd_write_engine_pixel(s);
                }
            }
        } else {
            trace_s3_vga_cmd_line_vector(s->cur_x, s->cur_y, (s->cmd >> 5) & 7,
                                         s->maj_axis_pcnt);
            if (!(s->cmd & CMD_PCDATA)) {
                while (s->gp_stat & GP_STAT_BUSY) {
                    do_cmd_write_engine_pixel(s);
                }
            }
        }
        break;
    case CMD_CMD_RECT:
        trace_s3_vga_cmd_rect(s->cur_x, s->cur_y, s->cmd & CMD_INC_X ? 1 : -1,
                              s->cmd & CMD_INC_Y ? 1 : -1, s->maj_axis_pcnt,
                              s->min_axis_pcnt);
        if (!(s->cmd & CMD_PCDATA)) {
            while (s->gp_stat & GP_STAT_BUSY) {
                do_cmd_write_engine_pixel(s);
            }
        }
        break;
    case CMD_CMD_RECTV1:
        s3_do_cmd_polygon(s, 3);
        do_cmd_done(s);
        break;
    case CMD_CMD_RECTV2:
        s3_do_cmd_polygon(s, 4);
        do_cmd_done(s);
        break;
    case CMD_CMD_LINEAF:
        s3_do_cmd_polygon(s, 5);
        do_cmd_done(s);
        break;
    case CMD_CMD_BITBLT:
        trace_s3_vga_cmd_bitblt(s->cur_x, s->cur_y, s->destx_diastp, s->desty_axstep,
                                s->maj_axis_pcnt, s->min_axis_pcnt);
        s3_do_cmd_bitblt(s);
        do_cmd_done(s);
        break;
    case CMD_CMD_PATBLT:
        s3_do_cmd_patblt(s);
        do_cmd_done(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "s3_trio: illegal command %04x\n",
                      s->cmd);
        do_cmd_done(s);
        break;
    }
}

static uint32_t s3_trio_enable_readb(void *opaque, uint32_t addr)
{
    uint32_t val;
    val = 0;
    trace_s3_vga_enable_readb(addr, val);
    return val;
}

static void s3_trio_enable_writeb(void *opaque, uint32_t addr, uint32_t val)
{
    trace_s3_vga_enable_writeb(addr, val);
}

/* CR55 bits 1-0 drive the Bt485's RS3 and RS2 pins (CR43 bit 1 is RS2). */
static unsigned s3_bt485_reg(S3TrioState *s, uint32_t addr)
{
    static const uint8_t rs[4] = {
        [VGA_PEL_MSK - VGA_PEL_MSK] = 2,
        [VGA_PEL_IR - VGA_PEL_MSK] = 3,
        [VGA_PEL_IW - VGA_PEL_MSK] = 0,
        [VGA_PEL_D - VGA_PEL_MSK] = 1,
    };
    unsigned high = s->vga.cr[0x55] & 3;

    if (!high) {
        high = (s->vga.cr[0x43] >> 1) & 1;
    }
    return high << 2 | rs[addr - VGA_PEL_MSK];
}

/*
 * The Bt485 looks up true-colour pixels in the palette too, one table for
 * each of red, green and blue. Drivers put a gamma curve there.
 */
static void s3_bt485_update(S3TrioState *s)
{
    bool active = false;
    int i, c;

    s->vga.dac_8bit = bt485_dac_8bit(&s->bt485);
    for (i = 0; i < 256; i++) {
        for (c = 0; c < 3; c++) {
            uint8_t val = s->vga.palette[(i & s->dac_mask) * 3 + c];

            s->bt485_lut[c][i] = s->vga.dac_8bit ? val : c6_to_8(val);
            active |= s->bt485_lut[c][i] != i;
        }
    }
    s->bt485_lut_active = active && bt485_palette_lookup(&s->bt485);
    s->vga.full_update_gfx = true;
    s3_trio_update_cursor_shadow(s);
}

/*
 * The RAMDAC has one address register for reads and writes.  A read-index
 * write points it at the following entry, as does the first byte of each
 * three-byte colour read.
 */
static uint32_t s3_dac_read(S3TrioState *s, uint32_t addr)
{
    uint32_t val;

    if (s3_is_vision964(s) && s3_bt485_reg(s, addr) >= 4) {
        return bt485_read(&s->bt485, s3_bt485_reg(s, addr));
    }
    if (addr == VGA_PEL_MSK) {
        return s->dac_mask;
    }
    val = vga_ioport_read(&s->vga, addr);

    if (addr == VGA_PEL_D && !s->vga.dac_sub_index) {
        s->vga.dac_write_index++;
    }
    return val;
}

static void s3_dac_write(S3TrioState *s, uint32_t addr, uint32_t val)
{
    if (s3_is_vision964(s)) {
        unsigned reg = s3_bt485_reg(s, addr);

        if (reg >= 4) {
            /* s3_cursor_invalidate() notices changes of the cursor. */
            if (bt485_write(&s->bt485, reg, val)) {
                s3_bt485_update(s);
            }
            return;
        }
        if (addr == VGA_PEL_IW || addr == VGA_PEL_IR) {
            bt485_set_addr(&s->bt485, val);
        }
    }
    if (addr == VGA_PEL_MSK) {
        s->dac_mask = val;
    } else {
        vga_ioport_write(&s->vga, addr, val);
    }
    if (s3_is_vision964(s) && (addr == VGA_PEL_MSK || addr == VGA_PEL_D)) {
        s3_bt485_update(s);
    }
    if (addr == VGA_PEL_IR) {
        s->vga.dac_write_index = val + 1;
    }
}

static uint32_t s3_trio_dac_ioport_readb(void *opaque, uint32_t addr)
{
    S3TrioState *s = opaque;
    uint32_t val;

    val = s3_dac_read(s, addr - 0x2ea + VGA_PEL_MSK);
    trace_s3_vga_dac_readb(addr, val);
    return val;
}

static void s3_trio_dac_ioport_writeb(void *opaque, uint32_t addr, uint32_t val)
{
    S3TrioState *s = opaque;
    trace_s3_vga_dac_writeb(addr, val);
    /*
     * V864's RAMDAC is 8 bits per channel, but VGA-compatible software
     * writes 6-bit palette values and expects the RAMDAC expands.  Take
     * the two conventions apart from the values themselves by 0x3f.
     * The Bt485 of a Vision964 has a register for it.
     */
    if (s3_is_vision964(s)) {
        /* set by s3_bt485_update() */
    } else if (addr == 0x2ec) {
        s->vga.dac_8bit = 0;
    } else if (addr == 0x2ed && val > 0x3f) {
        s->vga.dac_8bit = 1;
    }
    s3_dac_write(s, addr - 0x2ea + VGA_PEL_MSK, val);
}

static uint16_t *s3_trio_get_register2(S3TrioState *s, uint32_t addr, bool is_write)
{
    switch (addr) {
    case REG_CUR_Y:
        return &s->cur_y2;
    case REG_CUR_X:
        return &s->cur_x2;
    case REG_DESTY_AXSTP:
        return is_write ? &s->desty_axstep2 : NULL;
    case REG_DESTX_DIASTP:
        return is_write ? &s->destx_distp2 : NULL;
    case REG_ERR_TERM:
        return &s->err_term2;
    case REG_MAJ_AXIS_PCNT:
        return is_write ? &s->maj_axis_pcnt2 : NULL;
    case REG_CMD:
        return is_write ? &s->cmd2 : &s->gp_stat;
    default:
        return NULL;
    }
}

static uint16_t* s3_trio_get_register(S3TrioState *s, uint32_t addr, int is_write, uint32_t* val_if_write)
{
    uint16_t *p = NULL;

    switch (addr) {
    case REG_DISP_STAT:
        p = is_write ? &s->h_total : &s->disp_stat;
        break;
    case REG_H_DISP:
        p = is_write ? &s->h_disp : NULL;
        break;
    case REG_H_SYNC_START:
        p = is_write ? &s->h_sync_strt : NULL;
        break;
    case REG_H_SYNC_WID:
        p = is_write ? &s->h_sync_wid : NULL;
        break;
    case REG_V_TOTAL:
        p = is_write ? &s->v_total : NULL;
        break;
    case REG_V_DISP:
        p = is_write ? &s->v_disp : NULL;
        break;
    case REG_V_SYNC_STRT:
        p = is_write ? &s->v_sync_strt : NULL;
        break;
    case REG_V_SYNC_WID:
        p = is_write ? &s->v_sync_wid : NULL;
        break;
    case REG_DISP_CNTL:
        p = is_write ? &s->disp_cntl : NULL;
        break;
    case REG_H_TOTAL:
        p = is_write ? NULL: &s->h_total;
        break;
    case REG_SUBSYS_STAT: /* or REG_SUBSYS_CNTL */
        p = is_write ? &s->subsys_cntl : &s->subsys_stat;
        break;
    case REG_ROM_PAGE_SEL:
        p = is_write ? &s->rom_page_sel : NULL;
        break;
    case REG_ADVFUNC_CNTL:
        p = is_write ? &s->advfunc_cntl : NULL;
        break;
    case REG_CUR_Y:
        p = &s->cur_y;
        break;
    case REG_CUR_X:
        p = &s->cur_x;
        break;
    case REG_DESTY_AXSTP:
        p = is_write ? &s->desty_axstep : NULL;
        break;
    case REG_DESTX_DIASTP:
        p = is_write ? &s->destx_diastp : NULL;
        break;
    case REG_ERR_TERM:
        p = &s->err_term;
        break;
    case REG_MAJ_AXIS_PCNT:
        p = is_write ? &s->maj_axis_pcnt : NULL;
        break;
    case REG_GP_STAT: /* or REG_CMD */
        p = is_write ? &s->cmd : &s->gp_stat;
        break;
    case REG_SHORT_STROKE:
        p = is_write ? &s->short_stroke : NULL;
        break;
    case REG_BKGD_COLOR:
    case REG_FRGD_COLOR:
    case REG_WRT_MASK:
    case REG_RD_MASK:
    case REG_COLOR_CMP:
        /* 32-bit command registers, see s3_trio_wide_register() */
        p = NULL;
        break;
    case REG_BKGD_MIX:
        p = is_write ? &s->bkgd_mix : NULL;
        break;
    case REG_FRGD_MIX:
        p = is_write ? &s->frgd_mix : NULL;
        break;
    case REG_MULTIFUNC_CNTL:
        if (is_write) {
            unsigned int index = (*val_if_write >> 12) & 0xf;

            p = &s->mfc[index];
            if (index == 0xf) {
                s->read_sel_valid = true;
            }
            *val_if_write &= 0x0fff;
        } else {
            p = NULL;
        }
        break;
    case REG_PIX_TRANS:
        p = &s->pix_trans;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "s3_trio: invalid register 0x%04x\n",
                      addr);
        break;
    }

    return p;
}

/*
 * A read at BEE8 returns the register selected by READ_SEL, with its index
 * in bits 15-12, then advances READ_SEL.
 */
static uint16_t s3_read_register_data(S3TrioState *s)
{
    static const uint8_t index[] = { 0x0, 0x1, 0x2, 0x3, 0x4, 0xa, 0xe };
    unsigned int sel = s->mfc[0xf] & 0x7;

    s->mfc[0xf] = (s->mfc[0xf] & ~0x7) | ((sel + 1) & 0x7);
    if (sel >= ARRAY_SIZE(index)) {
        return 0xffff;
    }
    return (index[sel] << 12) | (s->mfc[index[sel]] & 0xfff);
}

/*
 * The engine reads as idle while it waits for CPU pixel data: the OS/2
 * 864 GRADD starts fully clipped transfers, sends nothing, then waits
 * for idle.  DATA_AVAIL is acknowledge-on-read.
 */
static uint16_t s3_gp_stat(S3TrioState *s)
{
    uint16_t stat = (s->gp_stat & ~GP_STAT_DATA_AVAIL) | GP_STAT_FIFO_EMPTY;

    if (s->cmd & CMD_PCDATA) {
        stat &= ~GP_STAT_BUSY;
    }
    return stat;
}

static uint32_t s3_trio_ioport_readb(void *opaque, uint32_t addr)
{
    S3TrioState *s = opaque;
    uint32_t val;
    uint16_t *p;
    uint32_t *w;

    if (address_to_reg(addr & ~0x1) == REG_GP_STAT) {
        uint16_t stat = s3_gp_stat(s);

        val = (stat >> ((addr & 1) * 8)) & 0xff;
        if (addr & 1) {
            s->gp_stat &= ~GP_STAT_DATA_AVAIL;
        }
        trace_s3_vga_io_readb(addr, val);
        return val;
    }

    if (address_to_reg(addr & ~0x1) == REG_MULTIFUNC_CNTL) {
        val = (s->multifunc_data >> ((addr & 1) * 8)) & 0xff;
        trace_s3_vga_io_readb(addr, val);
        return val;
    }
    if ((addr & 0x2) && s3_trio_get_register2(s, address_to_reg(addr & ~0x3), false)) {
        uint16_t *p2 = s3_trio_get_register2(s, address_to_reg(addr & ~0x3), false);
        val = (*p2 >> ((addr & 1) * 8)) & 0xff;
        trace_s3_vga_io_readb(addr, val);
        return val;
    }
    p = s3_trio_get_register(s, address_to_reg(addr & ~0x1), 0, NULL);
    w = s3_trio_wide_register(s, address_to_reg(addr & ~0x1));

    if (p) {
        val = (*p >> ((addr & 1) * 8)) & 0xff;
    } else if (w) {
        val = (s3_trio_wide_read16(s, *w) >> ((addr & 1) * 8)) & 0xff;
    } else {
        val = 0;
    }

    trace_s3_vga_io_readb(addr, val);
    return val;
}

static uint32_t s3_trio_ioport_readw(void *opaque, uint32_t addr)
{
    S3TrioState *s = opaque;
    uint32_t val;
    uint16_t *p;
    uint32_t *w;

    if (address_to_reg(addr) == REG_GP_STAT) {
        val = s3_gp_stat(s);
        s->gp_stat &= ~GP_STAT_DATA_AVAIL;
        trace_s3_vga_io_readw(addr, val);
        return val;
    }

    if (address_to_reg(addr) == REG_MULTIFUNC_CNTL &&
        s->read_sel_valid) {
        val = s3_read_register_data(s);
        trace_s3_vga_io_readw(addr, val);
        return val;
    }

    if ((addr & 0x2) && s3_trio_get_register2(s, address_to_reg(addr & ~0x2), false)) {
        val = *s3_trio_get_register2(s, address_to_reg(addr & ~0x2), false);
        trace_s3_vga_io_readw(addr, val);
        return val;
    }

    p = s3_trio_get_register(s, address_to_reg(addr), 0, NULL);
    w = s3_trio_wide_register(s, address_to_reg(addr));

    if (p) {
        val = *p;
    } else if (w) {
        val = s3_trio_wide_read16(s, *w);
    } else {
        val = 0;
    }

    trace_s3_vga_io_readw(addr, val);
    return val;
}

static void s3_trio_update_mmio_window(S3TrioState *s);

/*
 * The graphics engine starts when the high half of CMD is written.  A low
 * byte write only stages the command, as in 86Box s3_accel_out().
 */
static void s3_trio_post_write(S3TrioState *s, uint32_t addr, uint16_t val,
                               bool is_byte, bool byte_high)
{
    switch (address_to_reg(addr)) {
    case REG_H_DISP:
        qemu_log_mask(LOG_UNIMP, "s3_trio: unimplemented write to H_DISP\n");
        break;
    case REG_V_DISP:
        qemu_log_mask(LOG_UNIMP, "s3_trio: unimplemented write to V_DISP\n");
        break;
    case REG_SUBSYS_CNTL:
        /* Keep status bits intact here; clearing on low-byte writes was tried
         * and reverted. 86Box clears on 0x8504/word writes, but this path
         * currently models the control/reset side only. */
        if ((!is_byte || byte_high) &&
            (s->subsys_cntl & 0xc000) == 0x8000) {
            s3_ge_reset(s);
        }
        s3_trio_update_irq(s);
        break;
    case REG_CUR_Y:
        s->poly_cy = s->cur_y;
        break;
    case REG_CUR_X:
        s->poly_cx = s->cur_x << 20;
        break;
    case REG_CMD:
        if (!is_byte || byte_high) {
            do_cmd(s);
        }
        break;
    case REG_ADVFUNC_CNTL:
        s3_trio_update_lfb(s);
        break;
    default:
        break;
    }
    s3_trio_update_mmio_window(s);
}

static void s3_trio_ioport_writeb(void *opaque, uint32_t addr, uint32_t val)
{
    S3TrioState *s = opaque;
    uint16_t *p;
    uint8_t *c;
    uint32_t *w;
    uint32_t raw_val = val;

    trace_s3_vga_io_writeb(addr, val);
    /*
     * PIX_TRANS_EXT register
     */
    if ((addr & 0x3fe) == 0x2ea) {
        uint8_t *ec = (uint8_t *)&s->pix_trans_ext;

        ec[addr & 1] = val;
        if (s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL)) {
            if ((s->cmd & CMD_32BIT) && (addr & 1)) {
                /* the high byte closes the 32-bit transfer */
                s3_pixel_data_write32(s, s->pix_trans_ext);
            } else if (!(s->cmd & CMD_32BIT)) {
                qemu_log_mask(LOG_UNIMP, "s3_trio: pixel data extension "
                              "without 32-bit transfer\n");
            }
        }
        return;
    }
    if ((addr & 0x2) && s3_trio_get_register2(s, address_to_reg(addr & ~0x3), true)) {
        uint16_t *p2 = s3_trio_get_register2(s, address_to_reg(addr & ~0x3), true);
        uint8_t *c2 = (uint8_t *)p2;
        int reg = address_to_reg(addr & ~0x3);

        c2[addr & 1] = raw_val;
        if (reg == REG_DESTY_AXSTP || reg == REG_DESTX_DIASTP ||
            reg == REG_ERR_TERM || reg == REG_MAJ_AXIS_PCNT) {
            s->point_2_updated = true;
        }
        s3_trio_post_write(s, addr & ~0x3, raw_val, true, !!(addr & 1));
        return;
    }
    p = s3_trio_get_register(s, address_to_reg(addr & ~0x1), 1, &val);
    w = s3_trio_wide_register(s, address_to_reg(addr & ~0x1));

    /*
     * BEE8H carries the index in bits 15-12, so the byte write that lands in
     * the high half selects the bank; committing on the low byte would use the
     * index of the previous word (DB008-B 18-11, "Bits 15-12 INDEX").
     */
    if (address_to_reg(addr & ~0x1) == REG_MULTIFUNC_CNTL) {
        unsigned int index;

        ((uint8_t *)&s->multifunc_data)[addr & 1] = raw_val;
        if (addr & 1) {
            index = (s->multifunc_data >> 12) & 0xf;
            s->mfc[index] = s->multifunc_data & 0x0fff;
            if (index == 0xf) {
                s->read_sel_valid = true;
            }
        }
        s3_trio_post_write(s, addr & ~0x1, raw_val, true, !!(addr & 1));
        return;
    }
    if (p) {
        c = (uint8_t*)p;
        c[addr & 1] = val;
        switch (address_to_reg(addr & ~0x1)) {
        case REG_DESTY_AXSTP:
        case REG_DESTX_DIASTP:
        case REG_ERR_TERM:
        case REG_MAJ_AXIS_PCNT:
            s->point_1_updated = true;
            break;
        default:
            break;
        }
    } else if (w) {
        uint16_t half = s3_trio_wide_read16(s, *w);

        if (addr & 1) {
            half = (half & 0x00ff) | ((val & 0xff) << 8);
        } else {
            half = (half & 0xff00) | (val & 0xff);
        }
        s3_trio_wide_write16(s, w, half, false);
    }

    if (address_to_reg(addr & ~0x1) == REG_PIX_TRANS) {
        if (s->cmd & CMD_32BIT) {
            /* the low half waits for the extension port */
        } else if (s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL)) {
            s3_pixel_data_write(s, (addr - 0xe2e8) & 0xf, val & 0xff, 1);
        }
    }
    if (address_to_reg(addr & ~0x1) == REG_SHORT_STROKE && (addr & 1)) {
        do_short_stroke(s);
    }
    s3_trio_post_write(s, addr & ~0x1, val, true, !!(addr & 1));
}

static void s3_trio_ioport_writew(void *opaque, uint32_t addr, uint32_t val)
{
    S3TrioState *s = opaque;
    uint16_t *p;
    uint32_t *w;

    trace_s3_vga_io_writew(addr, val);
    if ((addr & 0x3ff) == 0x2ea) {
        if (!(s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL))) {
            return;
        }
        if (s->cmd & CMD_32BIT) {
            s3_pixel_data_write32(s, val & 0xffff);
        } else {
            qemu_log_mask(LOG_UNIMP,
                          "s3_trio: pixel data extension without 32-bit transfer\n");
        }
        return;
    }
    if ((addr & 0x2) && s3_trio_get_register2(s, address_to_reg(addr & ~0x2), true)) {
        uint16_t *p2 = s3_trio_get_register2(s, address_to_reg(addr & ~0x2), true);
        int reg = address_to_reg(addr & ~0x2);

        *p2 = val & 0xffff;
        if (reg == REG_CUR_Y) {
            s->poly_cy2 = s->cur_y2;
        } else if (reg == REG_CUR_X) {
            s->poly_cx2 = s->cur_x2 << 20;
        } else if (reg == REG_DESTY_AXSTP || reg == REG_DESTX_DIASTP ||
                   reg == REG_ERR_TERM || reg == REG_MAJ_AXIS_PCNT) {
            s->point_2_updated = true;
        }
        s3_trio_post_write(s, addr & ~0x2, val & 0xffff, false, true);
        return;
    }
    p = s3_trio_get_register(s, address_to_reg(addr), 1, &val);
    w = s3_trio_wide_register(s, address_to_reg(addr));

    if (p) {
        *p = val & 0xffff;
        switch (address_to_reg(addr)) {
        case REG_DESTY_AXSTP:
        case REG_DESTX_DIASTP:
        case REG_ERR_TERM:
        case REG_MAJ_AXIS_PCNT:
            s->point_1_updated = true;
            break;
        default:
            break;
        }
    } else if (w) {
        s3_trio_wide_write16(s, w, val, true);
    }

    if (address_to_reg(addr) == REG_PIX_TRANS) {
        if (s->cmd & CMD_32BIT) {
            /* Low half stays latched until the extension port supplies
             * the upper half. */
        } else if (s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL)) {
            s3_pixel_data_write(s, (addr - 0xe2e8) & 0xf, val & 0xffff, 2);
        }
    }
    if (address_to_reg(addr) == REG_SHORT_STROKE) {
        do_short_stroke(s);
    }
    s3_trio_post_write(s, addr & ~0x1, val, false, false);
}

static uint32_t s3_trio_ioport_readl(void *opaque, uint32_t addr)
{
    S3TrioState *s = opaque;
    uint32_t *w = s3_trio_wide_register(s, address_to_reg(addr));
    uint32_t val = 0;

    if (w) {
        val = *w;
        if (s3_pixel_bytes(s) == 4 && !(s->mfc[0xe] & 0x200)) {
            s->mfc[0xe] ^= MUL_TMISC_RSF;
        }
    }
    trace_s3_vga_io_readl(addr, val);
    return val;
}

static void s3_trio_ioport_writel(void *opaque, uint32_t addr, uint32_t val)
{
    S3TrioState *s = opaque;
    uint32_t *w = s3_trio_wide_register(s, address_to_reg(addr));

    trace_s3_vga_io_writel(addr, val);
    if (address_to_reg(addr) == REG_PIX_TRANS) {
        s->pix_trans = val & 0xffff;
        if (s->gp_stat & (GP_STAT_BUSY | GP_STAT_DATA_AVAIL)) {
            s3_pixel_data_write(s, 0, val, 4);
        }
        return;
    }
    if (w) {
        s3_trio_wide_write32(s, w, val);
    }
}

/*
 * MMIO mode enabled by CR53 bit 4 or 4AE8H bit 5.  It maps at A0000H
 * independently of the linear framebuffer setting (86Box s3_updatemapping).
 */
static bool s3_enhanced_window_enabled(S3TrioState *s)
{
    return (s->advfunc_cntl & 0x0020) || (s->vga.cr[0x53] & 0x10);
}

static bool s3_mmio_window_is_reg(hwaddr addr, bool is_write)
{
    if (addr < 0x82e8 || addr > 0xbee9 || (addr & 0x3fe) != 0x2e8) {
        return false;
    }
    return is_write || address_to_reg(addr & ~0x1) != REG_MULTIFUNC_CNTL;
}

static void s3_mmio_window_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    S3TrioState *s = opaque;
    unsigned i;

    if (s3_enhanced_window_enabled(s)) {
        if (addr < 0x8000) {
            unsigned off = 0;
            unsigned unit = (s->cmd & CMD_32BIT) ? 4 :
                            (s->cmd & CMD_16BIT) ? 2 : 1;

            /*
             * The image-data half feeds PIX_TRANS: the data is consumed in
             * units of the command's bus size (DB008-B 9.4.4, 10-9), so a
             * wider access must not be split at a fixed two bytes.
             */
            while (off < size) {
                unsigned piece = MIN(size - off, unit);
                uint64_t mask = piece == 4 ? 0xffffffffu :
                                piece == 2 ? 0xffffu : 0xffu;

                s3_pixel_data_write(s, addr + off,
                                    (val >> (8 * off)) & mask, piece);
                off += piece;
            }
            return;
        }
        if (s3_mmio_window_is_reg(addr, true)) {
            uint32_t *w = s3_trio_wide_register(s, address_to_reg(addr & ~0x1));

            if (size == 4 && w) {
                s3_trio_wide_write32(s, w, val);
            } else if (size == 1) {
                uint32_t byte = val & 0xff;
                uint16_t *p;

                p = s3_trio_get_register(s, address_to_reg(addr & ~0x1), 1,
                                         &byte);
                if (p) {
                    ((uint8_t *)p)[addr & 1] = byte;
                } else if (w) {
                    uint16_t half = s3_trio_wide_read16(s, *w);

                    if (addr & 1) {
                        half = (half & 0x00ff) | ((byte & 0xff) << 8);
                    } else {
                        half = (half & 0xff00) | (byte & 0xff);
                    }
                    s3_trio_wide_write16(s, w, half, false);
                }
                if (address_to_reg(addr & ~0x1) == REG_SHORT_STROKE &&
                    (addr & 1)) {
                    do_short_stroke(s);
                }
                s3_trio_post_write(s, addr & ~0x1, byte, true, !!(addr & 1));
            } else {
                s3_trio_ioport_writew(s, addr, val & 0xffff);
            }
            return;
        }
        /* No other location decodes in the MMIO window. */
        return;
    }

    /* MMIO off: the aperture is the normal planar/chain-4 VGA memory. */
    for (i = 0; i < size; i++) {
        vga_mem_writeb(&s->vga, addr + i, (val >> (8 * i)) & 0xff);
    }
}

static uint64_t s3_mmio_window_read(void *opaque, hwaddr addr, unsigned size)
{
    S3TrioState *s = opaque;
    uint64_t val = 0;
    unsigned i;

    if (s3_enhanced_window_enabled(s) && s3_mmio_window_is_reg(addr, false)) {
        if (address_to_reg(addr & ~0x1) == REG_MULTIFUNC_CNTL &&
            size == 2 && s->read_sel_valid) {
            return s3_read_register_data(s);
        }

        if (address_to_reg(addr & ~0x1) == REG_GP_STAT) {
            uint16_t stat = s3_gp_stat(s);

            if (size == 1) {
                val = (stat >> ((addr & 1) * 8)) & 0xff;
                if (addr & 1) {
                    s->gp_stat &= ~GP_STAT_DATA_AVAIL;
                }
            } else {
                val = stat;
                s->gp_stat &= ~GP_STAT_DATA_AVAIL;
            }
            return val;
        }

        uint16_t *p = s3_trio_get_register(s, address_to_reg(addr & ~0x1), 0,
                                           NULL);
        uint32_t *wp = s3_trio_wide_register(s, address_to_reg(addr & ~0x1));
        uint32_t w = wp ? *wp : (p ? *p : 0);

        if (size == 4) {
            if (wp && s3_pixel_bytes(s) == 4 && !(s->mfc[0xe] & 0x200)) {
                s->mfc[0xe] ^= MUL_TMISC_RSF;
            }
            val = w;
        } else if (size == 1) {
            val = (w >> (8 * (addr & 1))) & 0xff;
        } else {
            val = wp ? s3_trio_wide_read16(s, w) : w;
        }
        return val;
    }

    for (i = 0; i < size; i++) {
        val |= (uint64_t)vga_mem_readb(&s->vga, addr + i) << (8 * i);
    }
    return val;
}

static const MemoryRegionOps s3_mmio_window_ops = {
    .read = s3_mmio_window_read,
    .write = s3_mmio_window_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint32_t s3_trio_vga_ioport_read(void *opaque, uint32_t addr)
{
    S3TrioState *s = opaque;
    uint32_t val;

    if (vga_ioport_invalid(&s->vga, addr)) {
        val = 0xff;
        trace_s3_vga_io_readb(addr, val);
        return val;
    }

    switch (addr) {
    case VGA_CRT_DM:
    case VGA_CRT_DC:
        switch (s->vga.cr_index) {
        case 0x2d:
            val = 0x88;
            break;
        case 0x2e:
            val = s3_is_vision964(s) ? 0xd0 :
                  s3_is_vision864(s) ? 0xc1 : 0x10;
            break;
        case 0x30:
            val = s3_is_vision964(s) ? 0xd0 :
                  s3_is_vision864(s) ? 0xc1 : 0xe0;
            break;
        case 0x36:
        {
            static const uint8_t smem[] = { 7, 6, 4, 2, 0, 0, 5, 5, 3 };
            if (s->vga.vram_size_mb < sizeof(smem)) {
                val = smem[s->vga.vram_size_mb];
            } else {
                val = smem[sizeof(smem) - 1];
            }
            /* PCI bus type and bus width straps (86Box s3_init). */
            val = 0x1e | (val << 5);
            break;
        }
        case 0x55:
            val = s3_is_vision964(s) ? s->vga.cr[0x55] : s->ddc_reg;
            break;
        case 0x45:
            /* reading CR45 resets both cursor color stack pointers */
            s->cursor_fg_pos = 0;
            s->cursor_bg_pos = 0;
            val = vga_ioport_read(&s->vga, addr);
            break;
        case 0x47:
            val = s->origin_x;
            break;
        case 0x49:
            val = s->origin_y;
            break;
        default:
            val = vga_ioport_read(&s->vga, addr);
            break;
        }
        break;
    case VGA_SEQ_D:
        switch (s->vga.sr_index) {
        case 0x17: /* CLKSYN */
        {
            uint32_t *clk;
            if (!(s->vga.sr[0x14] & 0x01)) {
                s->dclk++;
            }
            if (!(s->vga.sr[0x14] & 0x03)) {
                s->mclk++;
            }
            if (s->vga.sr[0x14] & 0x04) {
                clk = &s->mclk;
            } else {
                clk = &s->dclk;
            }
            val = (*clk) & 0xff;
            break;
        }
        default:
            if (s3_crtc_seq_shared(s, s->vga.sr_index)) {
                val = s->vga.cr[s->vga.sr_index];
            } else {
                val = vga_ioport_read(&s->vga, addr);
            }
            break;
        }
        break;
    case VGA_PEL_MSK:
    case VGA_PEL_IR:
    case VGA_PEL_IW:
        if (s3_is_vision964(s)) {
            val = s3_dac_read(s, addr);
        } else if (addr == VGA_PEL_MSK) {
            val = s->dac_mask;
        } else {
            val = vga_ioport_read(&s->vga, addr);
        }
        break;
    case VGA_PEL_D:
        val = s3_dac_read(s, addr);
        break;
    default:
        val = vga_ioport_read(&s->vga, addr);
        break;
    }

    trace_s3_vga_io_readb(addr, val);
    return val;
}

static void s3_trio_update_bank_offset(S3TrioState *s)
{
    uint32_t bank = 0;
    uint32_t offset;

    if (s->vga.cr[0x31] & 0x01) {
        bank = s->vga.cr[0x6a] & 0x3f;
        if (!bank) {
            bank = (s->vga.cr[0x35] & 0x0f) |
                   ((s->vga.cr[0x51] & 0x0c) << 2);
        }
    }
    offset = bank << (s->vga.sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M ?
                      16 : 14);
    vga_set_bank_offset(&s->vga, offset & (s->vga.vram_size - 1));
}

static void s3_trio_update_mmio_window(S3TrioState *s)
{
    bool want = s3_enhanced_window_enabled(s);

    if (want == s->mmio_window_mapped) {
        return;
    }
    if (want) {
        memory_region_add_subregion_overlap(s->vga.legacy_address_space,
                                            0x000a0000, &s->mmio_window, 3);
    } else {
        memory_region_del_subregion(s->vga.legacy_address_space,
                                    &s->mmio_window);
    }
    s->mmio_window_mapped = want;
}

static void s3_trio_update_cursor_shadow(S3TrioState *s)
{
    s->vga.force_shadow = s3_cursor_enabled(s) || s->bt485_lut_active;
}

static void s3_trio_vga_ioport_write(void *opaque, uint32_t addr, uint32_t val)
{
    S3TrioState *s = opaque;

    trace_s3_vga_io_writeb(addr, val);
    if (vga_ioport_invalid(&s->vga, addr)) {
        return;
    }

    switch (addr) {
    case VGA_CRT_DM:
    case VGA_CRT_DC:
        trace_s3_vga_crtc_write(s->vga.cr_index, val);
        if (s->vga.cr_index >= 0x40 && s->vga.cr_index <= 0x4f &&
            !s->unlock_control_registers_2) {
            break;
        }
        switch (s->vga.cr_index) {
        case 0x08:
            s->unlock_pll = (val == 0x06);
            break;
        case 0x10: /* memory pll data */
        case 0x11: /* memory pll data */
        case 0x12: /* video pll data */
        case 0x13: /* video pll data */
        case 0x15:
        case 0x18:
            if (s->unlock_pll) {
                qemu_log_mask(LOG_UNIMP,
                              "s3_trio: unimplemented PLL change\n");
            } else {
                vga_ioport_write(&s->vga, addr, val);
            }
            break;
        case 0x3a:
            vga_ioport_write(&s->vga, addr, val);
            if (val & 0x10) {
                s->vga.ar_index |= 0x20;
            }
            break;
        case 0x55:
        {
            bool scl = val & 0x01;
            bool sda = val & 0x02;

            if (s3_is_vision964(s)) {
                /* Register select pins of the Bt485, not a DDC port */
                vga_ioport_write(&s->vga, addr, val);
                break;
            }
            scl = bitbang_i2c_set(&s->bbi2c, BITBANG_I2C_SCL, scl);
            sda = bitbang_i2c_set(&s->bbi2c, BITBANG_I2C_SDA, sda);
            s->ddc_reg = (val & 0x03) | (scl ? 0x04 : 0) | (sda ? 0x08 : 0);
            break;
        }
        case 0x58:
        case 0x59:
        case 0x5a:
            vga_ioport_write(&s->vga, addr, val);
            s3_trio_update_lfb(s);
            break;
        case 0x33:
            s->unlock_compatibility_registers = ((val & ~0xad) == 0);
            break;
        case 0x31:
        case 0x6a:
            vga_ioport_write(&s->vga, addr, val);
            s3_trio_update_bank_offset(s);
            break;
        case 0x35:
        case 0x51:
            vga_ioport_write(&s->vga, addr, val);
            s3_trio_update_bank_offset(s);
            break;
        case 0x38:
            s->unlock_control_registers_1 = (val == 0x48);
            break;
        case 0x39:
            s->unlock_control_registers_2 = ((val & 0xf0) == 0xa0);
            break;
        case 0x45:
            vga_ioport_write(&s->vga, addr, val);
            s3_trio_update_cursor_shadow(s);
            break;
        case 0x47:
            s->origin_x = val;
            break;
        case 0x4a:
        case 0x4b:
        {
            bool fg = s->vga.cr_index == 0x4a;
            uint8_t *stack = fg ? s->cursor_fg : s->cursor_bg;
            uint8_t *pos = fg ? &s->cursor_fg_pos : &s->cursor_bg_pos;

            stack[*pos] = val;
            *pos = (*pos + 1) % 3;
            vga_ioport_write(&s->vga, addr, val);
            break;
        }
        case 0x49:
            s->origin_y = val;
            break;
        default:
            vga_ioport_write(&s->vga, addr, val);
            break;
        }
        s3_trio_update_mmio_window(s);
        break;
    case VGA_SEQ_I:
        s->vga.sr_index = val;
        break;
    case VGA_SEQ_D:
        switch (s->vga.sr_index) {
        case 0x00 ... 0x07:
            /* hack: drop CR1/CR5D bit */
            if (s->crtc_seq_shared && s->vga.sr_index == 0x01) {
                val &= ~0x08;
            }
            vga_ioport_write(&s->vga, addr, val);
            s3_trio_update_bank_offset(s);
            break;
        case 0x08:
            s->vga.sr[s->vga.sr_index] = val;
            break;
        case 0x09 ... 0x1c:
            if ((s->vga.sr[0x08] & 0x0f) == 0x06) {
                s->vga.sr[s->vga.sr_index] = val;
            }
            break;
        default:
            /* SR >= 0x1d are plain R/W on the real chip; store so the
             * read-back answers like real. */
            s->vga.sr[s->vga.sr_index] = val;
            break;
        }
        break;
    case VGA_PEL_MSK:
        s3_dac_write(s, addr, val);
        break;
    case VGA_PEL_IR:
        s3_dac_write(s, addr, val);
        break;
    default:
        if (s3_is_vision964(s) &&
            (addr == VGA_PEL_IW || addr == VGA_PEL_D)) {
            s3_dac_write(s, addr, val);
            break;
        }
        if (addr == VGA_PEL_IW) {
            s->vga.dac_8bit = 0;
        } else if (addr == VGA_PEL_D && val > 0x3f) {
            s->vga.dac_8bit = 1;
        }
        vga_ioport_write(&s->vga, addr, val);
        break;
    }
}

/*
 * Input status 1 is read as a halfword at 3BA or 3DA.  Both bytes carry
 * the status, so the retrace bit is visible in the byte selected by the
 * bus endianness.
 */
static uint32_t s3_trio_vga_input_status_readw(void *opaque, uint32_t addr)
{
    uint32_t val = s3_trio_vga_ioport_read(opaque, addr) & 0xff;

    return val | (val << 8);
}

static const MemoryRegionPortio s3_trio_portio_list[] = {
    { 0x0102, 1, 1, .read = s3_trio_enable_readb, .write = s3_trio_enable_writeb, },
    { 0x02e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x02e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x02ea, 4, 1, .read = s3_trio_dac_ioport_readb, .write = s3_trio_dac_ioport_writeb, },
    { 0x03b4,  2, 1, .read = s3_trio_vga_ioport_read, .write = s3_trio_vga_ioport_write },
    { 0x03ba,  1, 2, .read = s3_trio_vga_input_status_readw },
    { 0x03ba,  1, 1, .read = s3_trio_vga_ioport_read, .write = s3_trio_vga_ioport_write },
    { 0x03c0, 16, 1, .read = s3_trio_vga_ioport_read, .write = s3_trio_vga_ioport_write },
    { 0x03d4,  2, 1, .read = s3_trio_vga_ioport_read, .write = s3_trio_vga_ioport_write },
    { 0x03da,  1, 2, .read = s3_trio_vga_input_status_readw },
    { 0x03da,  1, 1, .read = s3_trio_vga_ioport_read, .write = s3_trio_vga_ioport_write },
    { 0x06e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x06e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x0ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x0ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x0ee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x0ee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x16e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x1ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x1ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x1ee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x1ee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x22e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x22e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x26e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x26e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x2ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x2ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x2ee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x2ee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x32e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x32e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x36e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x36e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x3ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x3ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x3ee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x3ee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x42e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x42e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x46e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x46e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x4ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x4ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x82e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x82e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x86e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x86e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x8ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x8ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x8ee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x8ee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x92e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x92e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x96e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x96e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x9ae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x9ae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0x9ee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0x9ee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xa2e8, 1, 4, .read = s3_trio_ioport_readl, .write = s3_trio_ioport_writel, },
    { 0xa2e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xa2e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xa6e8, 1, 4, .read = s3_trio_ioport_readl, .write = s3_trio_ioport_writel, },
    { 0xa6e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xa6e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xaae8, 1, 4, .read = s3_trio_ioport_readl, .write = s3_trio_ioport_writel, },
    { 0xaae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xaae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xaee8, 1, 4, .read = s3_trio_ioport_readl, .write = s3_trio_ioport_writel, },
    { 0xaee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xaee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xb2e8, 1, 4, .read = s3_trio_ioport_readl, .write = s3_trio_ioport_writel, },
    { 0xb2e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xb2e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xb6e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xb6e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xbae8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xbae8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xbee8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xbee8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xe2e8, 1, 4, .write = s3_trio_ioport_writel, },
    { 0xe2e8, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xe2e8, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    { 0xe2ea, 1, 2, .read = s3_trio_ioport_readw, .write = s3_trio_ioport_writew, },
    { 0xe2ea, 2, 1, .read = s3_trio_ioport_readb, .write = s3_trio_ioport_writeb, },
    PORTIO_END_OF_LIST()
};

static int s3_trio_get_bpp(VGACommonState *s)
{
    S3TrioState *st = container_of(s, S3TrioState, vga);

    if (s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED) {
        return s->vbe_regs[VBE_DISPI_INDEX_BPP];
    }
    trace_s3_vga_bpp(s->cr[0x50], s->cr[0x67], s->cr[0x3a], st->advfunc_cntl,
                     s3_display_bpp(st), s3_enhanced_mode(st));
    return s3_display_bpp(st);
}

static bool s3_trio_native_mode(VGACommonState *s)
{
    S3TrioState *st = container_of(s, S3TrioState, vga);

    if (s3_is_vision964(st)) {
        return bt485_pixel_port(&st->bt485);
    }
    if (!s3_enhanced_mode(st)) {
        return false;
    }
    /* With 1-byte pixels 4AE8 bit 2 means 4-bit planes or packed 8 bpp,
     * so GR05 cannot be trusted for it. */
    return s3_pixel_bytes(st) > 1 || !(st->advfunc_cntl & 0x04);
}

/*
 * CR13 is the line offset in 8-byte units. CR51 bits 5-4 extend it to
 * 10 bits, else CR43 bit 2 adds bit 8. A zero offset scans 2048 bytes
 * per line, as in 86Box vid_s3.c.
 */
static uint32_t s3_trio_line_offset(S3TrioState *s)
{
    unsigned ofs = s->vga.cr[0x13];

    if (s->vga.cr[0x51] & 0x30) {
        ofs |= (s->vga.cr[0x51] & 0x30) << 4;
    } else if (s->vga.cr[0x43] & 0x04) {
        ofs |= 0x100;
    }
    if (!ofs) {
        ofs = 0x100;
    }
    return ofs << 3;
}

static void s3_trio_get_params(VGACommonState *s, VGADisplayParams *params)
{
    S3TrioState *st = container_of(s, S3TrioState, vga);
    uint32_t start_addr;

    st->base_get_params(s, params);
    if (s->vbe_regs[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED) {
        return;
    }
    params->line_offset = s3_trio_line_offset(st);

    start_addr = (s->cr[0x0d] | (s->cr[0x0c] << 8)) +
                 ((s->cr[0x08] & 0x60) >> 5);
    if (s->cr[0x69] & 0x1f) {
        start_addr |= (s->cr[0x69] & 0x1f) << 16;
    } else {
        start_addr |= ((s->cr[0x31] & 0x30) << 12) |
                      ((s->cr[0x51] & 0x03) << 18);
    }
    params->start_addr = start_addr;

    params->line_compare = s->cr[0x18] |
                           ((s->cr[0x07] & 0x10) << 4) |
                           ((s->cr[0x09] & 0x40) << 3) |
                           ((s->cr[0x5e] & 0x40) << 4);
    if (st->advfunc_cntl & 0x01) {
        params->line_compare = 65535;
    }
}

/* Enhanced-mode CRTC counts memory units, not pixels (DB008-B 9-3). */
static void s3_trio_get_resolution(VGACommonState *s, int *pwidth, int *pheight)
{
    S3TrioState *st = container_of(s, S3TrioState, vga);
    int w = (s->cr[0x01] + 1 + ((s->cr[0x5d] & 0x02) << 7)) * 8;
    int h = s->cr[0x12] | ((s->cr[0x07] & 0x02) << 7) |
            ((s->cr[0x07] & 0x40) << 3) | ((s->cr[0x5e] & 0x02) << 9);

    if (s->cr[0x43] & 0x80) {
        w <<= 1;
    }
    if (s3_is_vision964(st)) {
        /*
         * The Bt485 takes as many pixels per clock as its port is wide, and
         * its doubled clock shows twice as many as the CRTC counts.
         */
        if (bt485_pixel_port(&st->bt485) && bt485_clock_doubled(&st->bt485)) {
            w <<= 1;
        }
    } else if (s3_enhanced_mode(st)) {
        switch (s3_display_bpp(st)) {
        case 15:
        case 16:
            w >>= 1;
            break;
        case 24:
            /* Vision864 counts two thirds of the 24 bpp width. */
            if (s3_is_vision864(st)) {
                w = (w << 1) / 3;
            } else {
                w /= 3;
            }
            break;
        case 32:
            w >>= 2;
            break;
        default:
            break;
        }
        /* CR50 gives the bitmap width in pixels, which the CRTC count
         * can disagree with (DB008-B table 9-3). */
        switch (((s->cr[0x50] & 0x01) << 2) | ((s->cr[0x50] & 0x80) >> 6) |
                ((s->cr[0x50] & 0x40) >> 6)) {
        case 1:
            w = 640;
            break;
        case 2:
            w = (st->advfunc_cntl & 0x04) && !(s->cr[0x3a] & 0x10) ?
                1600 : 800;
            break;
        case 3:
            w = 1280;
            break;
        case 4:
            w = 1152;
            break;
        case 6:
            w = 1600;
            break;
        default:
            break;
        }
    }
    /* Interlaced modes count one field in CR12/CR7/CR5E (CR42 bit 5). */
    if (s->cr[0x42] & 0x20) {
        h = (h << 1) | 1;
    }
    *pwidth = w;
    *pheight = h + 1;
}

/*
 * Memory regions are not migrated, so remember the real mapping before the
 * saved flag overwrites it; post_load can then add or remove it once.
 */
static int s3_trio_pre_load(void *opaque)
{
    S3TrioState *s = S3_TRIO(opaque);

    s->mmio_window_was_mapped = s->mmio_window_mapped;
    return 0;
}

static int s3_trio_post_load(void *opaque, int version_id)
{
    S3TrioState *s = S3_TRIO(opaque);

    if (version_id < 4) {
        s->dac_mask = 0xff;
    }
    if (s->xfer_pixel_len < 0 || s->xfer_pixel_len > 3) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "s3_trio: invalid pixel transfer length %d\n",
                      s->xfer_pixel_len);
        return -EINVAL;
    }
    if (s->mmio_window_mapped != s->mmio_window_was_mapped) {
        if (s->mmio_window_mapped) {
            memory_region_add_subregion_overlap(s->vga.legacy_address_space,
                                                0x000a0000, &s->mmio_window, 3);
        } else {
            memory_region_del_subregion(s->vga.legacy_address_space,
                                        &s->mmio_window);
        }
    }
    if (s3_is_vision964(s)) {
        s3_bt485_update(s);
    }
    s3_trio_update_lfb(s);
    s3_trio_update_irq(s);
    return 0;
}

static bool s3_bt485_needed(void *opaque)
{
    return s3_is_vision964(opaque);
}

static const VMStateDescription vmstate_s3_bt485 = {
    .name = TYPE_S3_TRIO "/bt485",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = s3_bt485_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(bt485, S3TrioState, 1, vmstate_bt485, Bt485State),
        VMSTATE_END_OF_LIST()
    },
};

static VMStateDescription vmstate_s3_trio = {
    .name = TYPE_S3_TRIO,
    .version_id = 4,
    .minimum_version_id = 2,
    .pre_load = s3_trio_pre_load,
    .post_load = s3_trio_post_load,
    .fields = (VMStateField []) {
        VMSTATE_PCI_DEVICE(dev, S3TrioState),
        VMSTATE_STRUCT(vga, S3TrioState, 0, vmstate_vga_common, VGACommonState),
        VMSTATE_UINT16(maj_axis, S3TrioState),
        VMSTATE_UINT16(min_axis, S3TrioState),
        VMSTATE_UINT16(disp_stat, S3TrioState),
        VMSTATE_UINT16(h_disp, S3TrioState),
        VMSTATE_UINT16(h_sync_strt, S3TrioState),
        VMSTATE_UINT16(h_sync_wid, S3TrioState),
        VMSTATE_UINT16(v_total, S3TrioState),
        VMSTATE_UINT16(v_disp, S3TrioState),
        VMSTATE_UINT16(v_sync_strt, S3TrioState),
        VMSTATE_UINT16(v_sync_wid, S3TrioState),
        VMSTATE_UINT16(disp_cntl, S3TrioState),
        VMSTATE_UINT16(h_total, S3TrioState),
        VMSTATE_UINT16(subsys_cntl, S3TrioState),
        VMSTATE_UINT16(subsys_stat, S3TrioState),
        VMSTATE_UINT16(rom_page_sel, S3TrioState),
        VMSTATE_UINT16(advfunc_cntl, S3TrioState),
        VMSTATE_UINT16(cur_y, S3TrioState),
        VMSTATE_UINT16(cur_x, S3TrioState),
        VMSTATE_UINT16(desty_axstep, S3TrioState),
        VMSTATE_UINT16(destx_diastp, S3TrioState),
        VMSTATE_UINT16(err_term, S3TrioState),
        VMSTATE_UINT16(maj_axis_pcnt, S3TrioState),
        VMSTATE_UINT16(gp_stat, S3TrioState),
        VMSTATE_UINT16(cmd, S3TrioState),
        VMSTATE_UINT16_V(cur_y2, S3TrioState, 3),
        VMSTATE_UINT16_V(cur_x2, S3TrioState, 3),
        VMSTATE_UINT16_V(desty_axstep2, S3TrioState, 3),
        VMSTATE_UINT16_V(destx_distp2, S3TrioState, 3),
        VMSTATE_UINT16_V(err_term2, S3TrioState, 3),
        VMSTATE_UINT16_V(maj_axis_pcnt2, S3TrioState, 3),
        VMSTATE_UINT16_V(cmd2, S3TrioState, 3),
        VMSTATE_BOOL_V(point_1_updated, S3TrioState, 3),
        VMSTATE_BOOL_V(point_2_updated, S3TrioState, 3),
        VMSTATE_INT32_V(poly_cx, S3TrioState, 3),
        VMSTATE_INT32_V(poly_cy, S3TrioState, 3),
        VMSTATE_INT32_V(poly_cx2, S3TrioState, 3),
        VMSTATE_INT32_V(poly_cy2, S3TrioState, 3),
        VMSTATE_INT32_V(poly_x, S3TrioState, 3),
        VMSTATE_INT32_V(poly_trapezoid, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].x, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].y, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].err, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].dia, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].ax, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].sx, S3TrioState, 3),
        VMSTATE_BOOL_V(poly_edge[0].ymaj, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].left, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].end_x, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[0].end_y, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].x, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].y, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].err, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].dia, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].ax, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].sx, S3TrioState, 3),
        VMSTATE_BOOL_V(poly_edge[1].ymaj, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].left, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].end_x, S3TrioState, 3),
        VMSTATE_INT32_V(poly_edge[1].end_y, S3TrioState, 3),
        VMSTATE_UINT16(short_stroke, S3TrioState),
        VMSTATE_UINT32(bkgd_color, S3TrioState),
        VMSTATE_UINT32(frgd_color, S3TrioState),
        VMSTATE_UINT32(wrt_mask, S3TrioState),
        VMSTATE_UINT16(multifunc_data, S3TrioState),
        VMSTATE_UINT32(rd_mask, S3TrioState),
        VMSTATE_UINT32(color_cmp, S3TrioState),
        VMSTATE_UINT16(bkgd_mix, S3TrioState),
        VMSTATE_UINT16(frgd_mix, S3TrioState),
        VMSTATE_UINT16_ARRAY(mfc, S3TrioState, 16),
        VMSTATE_BOOL_V(read_sel_valid, S3TrioState, 2),
        VMSTATE_UINT16(pix_trans, S3TrioState),
        VMSTATE_UINT16_V(pix_trans_ext, S3TrioState, 3),
        VMSTATE_UINT32_V(xfer_pixel, S3TrioState, 3),
        VMSTATE_INT32_V(xfer_pixel_len, S3TrioState, 3),
        VMSTATE_UINT16_V(xfer_lo, S3TrioState, 3),
        VMSTATE_BOOL_V(xfer_lo_valid, S3TrioState, 3),
        VMSTATE_UINT8_V(origin_x, S3TrioState, 3),
        VMSTATE_UINT8_V(origin_y, S3TrioState, 3),
        VMSTATE_BOOL_V(mmio_window_mapped, S3TrioState, 3),
        VMSTATE_UINT8_V(dac_mask, S3TrioState, 4),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_s3_bt485,
        NULL
    },
};

static const Property s3_trio_properties[] = {
    DEFINE_PROP_UINT32("vram_size_mb", S3TrioState, vga.vram_size_mb, 0),
    /* 0 = Trio (default), 1 = Vision864 */
    DEFINE_PROP_UINT8("model", S3TrioState, model, S3_MODEL_TRIO),
};

static void s3_trio_reset(DeviceState *d)
{
    S3TrioState *s = S3_TRIO(d);

    if (s->mmio_window_mapped) {
        memory_region_del_subregion(s->vga.legacy_address_space,
                                    &s->mmio_window);
        s->mmio_window_mapped = false;
    }

    vga_common_reset(&s->vga);
    bt485_reset(&s->bt485);

    s->vga.force_shadow = false;
    s->bt485_lut_active = false;
    s->cursor_fg_pos = 0;
    s->cursor_bg_pos = 0;
    s->last_cursor_on = false;
    s->last_cursor_x = -1;
    s->last_cursor_y = -1;
    s->last_cursor_addr = 0;
    s->last_cursor_hash = 0;

    s->crtc_seq_shared = s3_is_vision864(s);
    s->dac_mask = 0xff;

    /* Power-on strap values, as in 86Box s3_init(). */
    s->vga.cr[0x37] = 0xe5; /* PCI configuration register 2 */
    if (s3_is_vision(s)) {
        s->vga.cr[0x5a] = 0x0a; /* Vision linear base low byte */
    }

    /*
     * No video BIOS sets the adapter type, and the 40p firmware drives
     * the card in colour mode, so answer at 3Dx.
     */
    s->vga.msr |= VGA_MIS_COLOR;

    static const uint8_t ar_reset[VGA_ATT_C] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07,
        0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
        [VGA_ATC_MODE]         = 0x0c,
        [VGA_ATC_OVERSCAN]     = 0x00,
        [VGA_ATC_PLANE_ENABLE] = 0x0f,
        [VGA_ATC_PEL]          = 0x08,
        [VGA_ATC_COLOR_PAGE]   = 0x00,
    };

    memcpy(s->vga.ar, ar_reset, sizeof(ar_reset));
    s->vga.ar_index |= 0x20;

    memset(s->cursor_fg, 0x00, sizeof(s->cursor_fg));
    memset(s->cursor_bg, 0x00, sizeof(s->cursor_bg));
    s->ddc_reg = 0x0f;
    s->xfer_pixel = 0;
    s->xfer_pixel_len = 0;

    s->disp_stat |= DISP_STAT_SENSE;
    s->gp_stat = GP_STAT_FIFO_EMPTY;
    s->read_sel_valid = false;
    s->xfer_lo = 0;
    s->xfer_lo_valid = false;

    s3_trio_update_lfb(s);
}

static bool s3_cursor_enabled(S3TrioState *s)
{
    if (s3_is_vision964(s)) {
        return bt485_cursor_enabled(&s->bt485);
    }
    return s->vga.cr[0x45] & 1;
}

static int s3_cursor_x(S3TrioState *s)
{
    return ((s->vga.cr[0x46] & 7) << 8) | s->origin_x;
}

static int s3_cursor_y(S3TrioState *s)
{
    return ((s->vga.cr[0x48] & 7) << 8) | s->origin_y;
}

static int s3_cursor_start_x(S3TrioState *s)
{
    return s->vga.cr[0x4e] & 0x3f;
}

static int s3_cursor_start_y(S3TrioState *s)
{
    return s->vga.cr[0x4f] & 0x3f;
}

static uint32_t s3_cursor_addr(S3TrioState *s)
{
    uint32_t addr = (((s->vga.cr[0x4c] & 0x0f) << 8) |
                     s->vga.cr[0x4d]) * 1024u;

    return addr % s->vga.vram_size;
}

/* The early chips pack enhanced 16-color pixels in VRAM (86Box vid_s3.c). */
static bool s3_accel_packed4(S3TrioState *s)
{
    return (s->vga.cr[0x31] & 0x08) && (s->advfunc_cntl & 0x01) &&
           !(s->vga.cr[0x3a] & 0x10);
}

/*
 * CR45 bit 4 moves the hardware cursor to a separate part of VRAM in
 * packed-pixel modes, as in 86Box s3_hwcursor_convert_addr().
 */
static uint32_t s3_cursor_addr_remap(S3TrioState *s, uint32_t addr)
{
    if (s3_display_bpp(s) >= 8 &&
        (((s->vga.gr[VGA_GFX_MODE] & 0x60) == 0x20) ||
         (s->vga.cr[0x3a] & 0x10) || s3_accel_packed4(s)) &&
        (s->vga.cr[0x45] & 0x10)) {
        if (s->vga.cr[0x3a] & 0x10) {
            return (addr & 0xfffff1ffu) | ((addr & 0x200u) << 2) | 0x600u;
        }
        if (((s->vga.gr[VGA_GFX_MODE] & 0x60) == 0x20) ||
            s3_accel_packed4(s)) {
            return (addr & 0xfffff0ffu) | ((addr & 0x300u) << 2) | 0x300u;
        }
    }
    return addr;
}

static void s3_cursor_bits(S3TrioState *s, int px, int py,
                           int *and_bit, int *xor_bit)
{
    uint32_t base = s3_cursor_addr_remap(s, s3_cursor_addr(s) + 16u * py);
    uint32_t idx;
    uint8_t mask = 1 << (7 - (px & 7));

    base %= s->vga.vram_size;
    idx = base + ((px >> 4) * 4) + ((px >> 3) & 1);
    if (idx + 2 >= s->vga.vram_size) {
        *and_bit = 0;
        *xor_bit = 0;
        return;
    }
    *and_bit = !!(s->vga.vram_ptr[idx] & mask);
    *xor_bit = !!(s->vga.vram_ptr[idx + 2] & mask);
}

/*
 * Cursor colours follow the pixel depth: 15/16 bpp use the two 16-bit
 * registers, 24/32 bpp use three bytes (blue, green, red), and 8 bpp
 * uses the first byte as a palette index (86Box s3_hwcursor_draw).
 */
static uint32_t s3_cursor_color(S3TrioState *s, bool fg)
{
    const uint8_t *c = fg ? s->cursor_fg : s->cursor_bg;
    int bpp = s3_display_bpp(s);
    unsigned r, g, b;

    switch (bpp) {
    case 15:
    case 16: {
        uint32_t v = c[0] | (c[1] << 8);

        if (bpp == 16) {
            r = ((v >> 11) & 0x1f) << 3;
            g = ((v >> 5) & 0x3f) << 2;
            b = (v & 0x1f) << 3;
        } else {
            r = ((v >> 10) & 0x1f) << 3;
            g = ((v >> 5) & 0x1f) << 3;
            b = (v & 0x1f) << 3;
        }
        break;
    }
    case 24:
    case 32:
        r = c[2];
        g = c[1];
        b = c[0];
        break;
    default: {
        uint8_t idx = c[0];

        r = s->vga.palette[idx * 3];
        g = s->vga.palette[idx * 3 + 1];
        b = s->vga.palette[idx * 3 + 2];
        if (!s->vga.dac_8bit) {
            r = c6_to_8(r);
            g = c6_to_8(g);
            b = c6_to_8(b);
        }
        break;
    }
    }
    return rgb_to_pixel32(r, g, b);
}

static uint32_t s3_cursor_hash(S3TrioState *s)
{
    uint32_t addr = s3_cursor_addr(s);
    uint32_t h = 2166136261u;
    int i;

    for (i = 0x45; i <= 0x4f; i++) {
        h ^= s->vga.cr[i];
        h *= 16777619u;
    }
    for (i = 0; i < ARRAY_SIZE(s->cursor_fg); i++) {
        h ^= s->cursor_fg[i];
        h *= 16777619u;
        h ^= s->cursor_bg[i];
        h *= 16777619u;
    }
    h ^= s3_pixel_bytes(s);
    h *= 16777619u;
    h ^= s3_display_bpp(s);
    h *= 16777619u;
    if (s3_display_bpp(s) <= 8) {
        unsigned int idx = s->cursor_fg[0];

        for (i = 0; i < 3; i++) {
            h ^= s->vga.palette[idx * 3 + i];
            h *= 16777619u;
        }
        idx = s->cursor_bg[0];
        for (i = 0; i < 3; i++) {
            h ^= s->vga.palette[idx * 3 + i];
            h *= 16777619u;
        }
    }
    for (i = 0; i < 1024; i++) {
        h ^= s->vga.vram_ptr[(addr + i) % s->vga.vram_size];
        h *= 16777619u;
    }
    return h;
}

static void s3_cursor_invalidate(VGACommonState *vga)
{
    S3TrioState *s = container_of(vga, S3TrioState, vga);
    bool on = s3_cursor_enabled(s);
    int x = s3_cursor_x(s);
    int y = s3_cursor_y(s);
    uint32_t addr = s3_cursor_addr(s);
    uint32_t hash;

    if (s3_is_vision964(s)) {
        QemuCursorState cs;

        bt485_cursor_state(&s->bt485, &cs);
        x = cs.x;
        y = cs.y;
        addr = 0;
        hash = qemu_cursor_shape(cs.shape, s->bt485.cursor_color,
                                 sizeof(s->bt485.cursor_color));
    } else {
        hash = on ? s3_cursor_hash(s) : 0;
    }

    if (s->last_cursor_on == on && s->last_cursor_x == x &&
        s->last_cursor_y == y && s->last_cursor_addr == addr &&
        s->last_cursor_hash == hash) {
        return;
    }

    if (s->last_cursor_on) {
        vga_invalidate_scanlines(vga, MAX(0, s->last_cursor_y),
                                 MAX(0, s->last_cursor_y + 64));
    }
    if (on) {
        vga_invalidate_scanlines(vga, MAX(0, y), MAX(0, y + 64));
    }
    s->last_cursor_on = on;
    s->last_cursor_x = x;
    s->last_cursor_y = y;
    s->last_cursor_addr = addr;
    s->last_cursor_hash = hash;
}

static void s3_cursor_draw_line(VGACommonState *vga, uint8_t *d, int scr_y)
{
    S3TrioState *s = container_of(vga, S3TrioState, vga);
    int start_x, start_y, origin_x, origin_y, pattern_y, px;
    int width = vga->last_scr_width;
    bool x11_mode;
    uint32_t fg, bg;
    uint32_t *dst = (uint32_t *)d;

    if (s->bt485_lut_active) {
        for (px = 0; px < width; px++) {
            uint32_t v = dst[px];

            dst[px] = rgb_to_pixel32(s->bt485_lut[0][(v >> 16) & 0xff],
                                     s->bt485_lut[1][(v >> 8) & 0xff],
                                     s->bt485_lut[2][v & 0xff]);
        }
    }
    if (!s3_cursor_enabled(s) || width <= 0) {
        return;
    }
    if (s3_is_vision964(s)) {
        bt485_cursor_draw_line(&s->bt485, dst, width, scr_y);
        return;
    }

    start_x = s3_cursor_start_x(s);
    start_y = s3_cursor_start_y(s);
    origin_x = s3_cursor_x(s);
    origin_y = s3_cursor_y(s);
    pattern_y = scr_y - origin_y + start_y;
    if (pattern_y < 0 || pattern_y >= 64) {
        return;
    }

    x11_mode = s->vga.cr[0x55] & 0x10;
    fg = s3_cursor_color(s, true);
    bg = s3_cursor_color(s, false);

    for (px = 0; px < 64; px++) {
        int sx = origin_x - start_x + px;
        int and_bit, xor_bit;

        if (sx < 0 || sx >= width) {
            continue;
        }
        s3_cursor_bits(s, px, pattern_y, &and_bit, &xor_bit);

        if (x11_mode) {
            if (and_bit && xor_bit) {
                dst[sx] = fg;
            } else if (and_bit && !xor_bit) {
                dst[sx] = bg;
            }
        } else {
            if (!and_bit && !xor_bit) {
                dst[sx] = bg;
            } else if (!and_bit && xor_bit) {
                dst[sx] = fg;
            } else if (and_bit && xor_bit) {
                dst[sx] ^= 0x00ffffff;
            }
        }
    }
}

static void s3_trio_init(Object *obj)
{
    S3TrioState *s = S3_TRIO(obj);

    object_initialize_child(obj, "edid", &s->i2cddc, TYPE_I2CDDC);
}

/* Where s3_cursor_draw_line() puts the cursor image */
static bool s3_cursor_state(VGACommonState *vga, QemuCursorState *cs)
{
    S3TrioState *s = container_of(vga, S3TrioState, vga);
    uint32_t addr = s3_cursor_addr(s);
    size_t len = MIN(1024, vga->vram_size - addr);

    if (s3_is_vision964(s)) {
        bt485_cursor_state(&s->bt485, cs);
        return true;
    }

    cs->visible = s3_cursor_enabled(s);
    cs->x = s3_cursor_x(s) - s3_cursor_start_x(s);
    cs->y = s3_cursor_y(s) - s3_cursor_start_y(s);
    cs->w = 64;
    cs->h = 64;
    if (len) {
        cs->shape = qemu_cursor_shape(0, vga->vram_ptr + addr, len);
    }
    return true;
}

/*
 * The video BIOS is optional.  Clear a missing ROM before the PCI layer
 * tries to load it, so an absent vgabios-s3.bin is not a fatal error.
 */
static void s3_trio_skip_missing_vgabios(PCIDevice *dev)
{
    PCIDeviceClass *pc = PCI_DEVICE_GET_CLASS(dev);
    const char *romfile = dev->romfile ? dev->romfile : pc->romfile;
    g_autofree char *path = NULL;

    if (!romfile || !*romfile) {
        return;
    }

    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, romfile);
    if (!path) {
        path = g_strdup(romfile);
    }
    if (get_image_size(path, NULL) < 0) {
        if (dev->romfile) {
            /* An explicit ROM must not fall back to the class default. */
            g_free(dev->romfile);
            dev->romfile = g_strdup("");
        } else {
            pc->romfile = NULL;
        }
    }
}

static void s3_trio_realize(PCIDevice *dev, Error **errp)

{
    S3TrioState *s = S3_TRIO(dev);
    Object *o = OBJECT(dev);
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion* vga_io_memory;
    I2CBus *i2cbus;

    if (s->model > S3_MODEL_VISION864) {
        error_setg(errp, "model must be 0 (Trio) or 1 (Vision864)");
        return;
    }
    if (s3_is_vision864(s)) {
        pci_config_set_device_id(dev->config, PCI_DEVICE_ID_S3_VISION864);
    }

    s3_trio_skip_missing_vgabios(dev);

    if (s->vga.vram_size_mb == 0) {
        /* Vision864 boards have at most 4 MB, and most Vision964 ones too. */
        s->vga.vram_size_mb = s3_is_vision(s) ? 4 : 8;
    }
    s->crtc_seq_shared = s3_is_vision864(s);

    /* setup VGA */
    if (!vga_common_init(&s->vga, OBJECT(dev), errp)) {
        return;
    }
    /* The S3 chip reports raster retrace from its CRTC timing. */
    vga_set_precise_retrace(&s->vga);
    s->vga.legacy_address_space = pci_address_space(dev);
    vga_io_memory = vga_init_io(&s->vga, o, &vga_ports, &vbe_ports);
    memory_region_add_subregion_overlap(s->vga.legacy_address_space,
                                        0x000a0000, vga_io_memory, 1);
    memory_region_set_coalescing(vga_io_memory);
    memory_region_set_coalescing(&s->vga.vram);

    memory_region_init_io(&s->mmio_window, o, &s3_mmio_window_ops, s,
                          "s3-mmio-window", 0x20000);

    s->vga.con = qemu_graphic_console_create(DEVICE(s), 0, s->vga.hw_ops, &s->vga);

    s->vga.get_bpp = s3_trio_get_bpp;
    s->base_get_params = s->vga.get_params;
    s->vga.get_params = s3_trio_get_params;
    s->vga.native_mode = s3_trio_native_mode;
    s->vga.get_resolution = s3_trio_get_resolution;
    s->vga.big_endian_fb = false;
    s->vga.default_endian_fb = false;
    s->vga.cursor_invalidate = s3_cursor_invalidate;
    s->vga.cursor_draw_line = s3_cursor_draw_line;
    s->vga.cursor_state = s3_cursor_state;

    isa_register_portio_list(NULL, &s->portio, 0, s3_trio_portio_list, s, "s3_trio");

    /* setup PCI */
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_MEM_PREFETCH, &s->vga.vram);
    pci_config_set_interrupt_pin(dev->config, 1);

    memory_region_init_alias(&s->linear_fb, o, "s3-trio.lfb", &s->vga.vram, 0,
                             memory_region_size(&s->vga.vram));
    s->lfb_mapped = false;

    i2cbus = i2c_init_bus(DEVICE(s), "s3-trio.ddc");
    bitbang_i2c_init(&s->bbi2c, i2cbus);
    i2c_slave_set_address(I2C_SLAVE(&s->i2cddc), 0x50);
    qdev_realize(DEVICE(&s->i2cddc), BUS(i2cbus), &error_abort);
    s->ddc_reg = 0x0f;
}

static void s3_trio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = s3_trio_realize;
    k->romfile = "vgabios-s3.bin";
    k->vendor_id = PCI_VENDOR_ID_S3;
    k->device_id = PCI_DEVICE_ID_S3_TRIO;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    device_class_set_legacy_reset(dc, s3_trio_reset);
    dc->desc = "S3 Trio 32 VGA";
    dc->vmsd  = &vmstate_s3_trio;
    device_class_set_props(dc, s3_trio_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static void s3_v864_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    S3TrioClass *sc = S3_TRIO_CLASS(klass);

    k->device_id = PCI_DEVICE_ID_S3_VISION864;
    dc->desc = "S3 Vision864 VGA";
    sc->vision864 = true;
}

static void s3_v964_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    S3TrioClass *sc = S3_TRIO_CLASS(klass);

    /*
     * Modelled on the Diamond Stealth 64 VRAM.  QEMU's own VGA BIOS is
     * enough for text and plain VGA modes, so no ROM of a real board is
     * needed by systems whose driver sets the other modes itself.
     */
    k->device_id = PCI_DEVICE_ID_S3_VISION964;
    k->romfile = "vgabios-stdvga.bin";
    dc->desc = "S3 Vision964 VGA with Bt485";
    sc->vision964 = true;
}

static const TypeInfo s3_trio_info = {
    .name          = TYPE_S3_TRIO,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(S3TrioState),
    .instance_init = s3_trio_init,
    .class_size    = sizeof(S3TrioClass),
    .class_init    = s3_trio_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static const TypeInfo s3_v864_info = {
    .name          = TYPE_S3_V864,
    .parent        = TYPE_S3_TRIO,
    .class_init    = s3_v864_class_init,
};

static const TypeInfo s3_v964_info = {
    .name          = TYPE_S3_V964,
    .parent        = TYPE_S3_TRIO,
    .class_init    = s3_v964_class_init,
};

static void s3_register_types(void)
{
    type_register_static(&s3_trio_info);
    type_register_static(&s3_v864_info);
    type_register_static(&s3_v964_info);
}

type_init(s3_register_types)
