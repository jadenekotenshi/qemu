/*
 * LEMU NuBus frame buffer
 *
 * A virtual NuBus video card for the Macintosh (q800) with screens larger
 * than the built-in video knows. The card makes its own Declaration ROM
 * for the size it is given, with one video sResource and a mode for each
 * depth: 1, 2, 4 and 8 bits with a colour table, 16 and 32 bits direct.
 * The ROM carries a small Mac OS driver (nubus-lemufb-drvr.S) that passes
 * each Control and Status call to the card; the card does the call here,
 * reading and writing the guest's parameter block through the CPU's MMU.
 *
 * Slot space: VRAM at offset 0, registers at 0xF00000, a gamma table at
 * 0xF01000, the Declaration ROM at the top.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "hw/nubus/nubus.h"
#include "hw/core/qdev-properties.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "migration/vmstate.h"
#include "trace.h"

#include "nubus-lemufb-drvr.h"

#define TYPE_NUBUS_LEMUFB "nubus-lemufb"
OBJECT_DECLARE_SIMPLE_TYPE(NubusLemuFbState, NUBUS_LEMUFB)

#define LFB_REGS_OFS    0x00F00000
#define LFB_GAMMA_OFS   0x00F01000
#define LFB_VRAM_MAX    LFB_REGS_OFS
/*
 * VRAM past the end of the screen. QuickDraw reads and writes back the long
 * after the right edge of a row, also on the last row.
 */
#define LFB_VRAM_SPARE  (64 * KiB)
#define LFB_NUM_DEPTHS  6

#define LFB_ID          0x00
#define LFB_PB          0x04
#define LFB_CALL        0x08
#define LFB_RESULT      0x0c
#define LFB_ISR         0x10
#define LFB_IER         0x14
#define LFB_MODE        0x18

#define LFB_CALL_OPEN     1
#define LFB_CALL_CONTROL  2
#define LFB_CALL_STATUS   3
#define LFB_CALL_CLOSE    4

#define LFB_FIRST_MODE  128
#define LFB_VIDEO_SRSRC 128
#define LFB_BOARD_ID    0x4c46

#define noErr       0
#define controlErr  (-17)
#define statusErr   (-18)
#define paramErr    (-50)

#define LFB_VBL_PERIOD_NS 16625800

static const uint8_t lfb_bpp[LFB_NUM_DEPTHS] = { 1, 2, 4, 8, 16, 32 };

struct NubusLemuFbState {
    NubusDevice parent_obj;

    MemoryRegion vram;
    MemoryRegion regs;
    MemoryRegion gamma;
    MemoryRegion rom;
    QemuConsole *con;
    QEMUTimer *vbl_timer;
    uint8_t *vram_ptr;

    uint32_t width;
    uint32_t height;
    uint32_t vram_size;
    uint32_t num_depths;

    uint32_t pb;
    int32_t result;
    uint32_t isr;
    uint32_t ier;
    uint32_t depth;
    uint8_t gray;
    uint8_t default_mode;
    uint32_t palette[256];
};

static uint32_t lfb_rowbytes(NubusLemuFbState *s, int depth)
{
    return ROUND_UP(s->width * lfb_bpp[depth], 32) / 8;
}

static uint32_t lfb_base(NubusLemuFbState *s)
{
    return 0xf0000000 | ((uint32_t)NUBUS_DEVICE(s)->slot << 24);
}

/* Guest memory, at virtual addresses, as the driver sees it */

static uint32_t lfb_rd(uint32_t addr, int size)
{
    uint8_t b[4] = { 0 };

    if (!current_cpu ||
        cpu_memory_rw_debug(current_cpu, addr, b, size, false) < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "nubus-lemufb: read at 0x%x\n", addr);
        return 0;
    }
    return size == 1 ? b[0] : size == 2 ? lduw_be_p(b) : ldl_be_p(b);
}

static void lfb_wr(uint32_t addr, uint32_t val, int size)
{
    uint8_t b[4];

    if (size == 1) {
        b[0] = val;
    } else if (size == 2) {
        stw_be_p(b, val);
    } else {
        stl_be_p(b, val);
    }
    if (!current_cpu ||
        cpu_memory_rw_debug(current_cpu, addr, b, size, true) < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "nubus-lemufb: write at 0x%x\n", addr);
    }
}

static void lfb_update_irq(NubusLemuFbState *s)
{
    nubus_set_irq(NUBUS_DEVICE(s), !!(s->isr & s->ier));
}

static void lfb_vbl(void *opaque)
{
    NubusLemuFbState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->ier) {
        s->isr |= 1;
        lfb_update_irq(s);
    }
    timer_mod(s->vbl_timer,
              (now + LFB_VBL_PERIOD_NS) / LFB_VBL_PERIOD_NS * LFB_VBL_PERIOD_NS);
}

static void lfb_invalidate(void *opaque)
{
    NubusLemuFbState *s = opaque;

    memory_region_set_dirty(&s->vram, 0, s->vram_size);
}

static void lfb_gray_palette(NubusLemuFbState *s)
{
    int i, n = 1 << lfb_bpp[MIN(s->depth, 3)];

    for (i = 0; i < 256; i++) {
        uint8_t v = i < n ? 255 - (i * 255) / (n - 1) : 0;
        s->palette[i] = rgb_to_pixel32(v, v, v);
    }
}

static void lfb_set_depth(NubusLemuFbState *s, uint32_t depth)
{
    s->depth = depth;
    lfb_invalidate(s);
}

static void lfb_gray_page(NubusLemuFbState *s)
{
    static const uint32_t pat[LFB_NUM_DEPTHS][2] = {
        { 0xaaaaaaaa, 0x55555555 },
        { 0xcccccccc, 0x33333333 },
        { 0xf0f0f0f0, 0x0f0f0f0f },
        { 0xff00ff00, 0x00ff00ff },
        { 0x7fff0000, 0x00007fff },
        { 0x00ffffff, 0x00000000 },
    };
    uint32_t rb = lfb_rowbytes(s, s->depth);
    uint32_t x, y;

    for (y = 0; y < s->height; y++) {
        uint32_t p = pat[s->depth][y & 1];
        for (x = 0; x < rb; x += 4) {
            stl_be_p(s->vram_ptr + y * rb + x, p);
        }
        if (s->depth == 5 && (y & 1)) {
            for (x = 0; x < rb; x += 8) {
                stl_be_p(s->vram_ptr + y * rb + x, 0x00ffffff);
            }
        } else if (s->depth == 5) {
            for (x = 4; x < rb; x += 8) {
                stl_be_p(s->vram_ptr + y * rb + x, 0x00ffffff);
            }
        }
    }
    lfb_invalidate(s);
}

/* VDSetEntryRecord: csTable, csStart, csCount (count - 1) */
static int32_t lfb_set_entries(NubusLemuFbState *s, uint32_t p)
{
    uint32_t table = lfb_rd(p, 4);
    int16_t start = lfb_rd(p + 4, 2);
    int count = (int16_t)lfb_rd(p + 6, 2) + 1;
    int i;

    if (s->depth > 3) {
        return controlErr;
    }
    for (i = 0; i < count; i++) {
        uint32_t cs = table + i * 8;
        int idx = start == -1 ? lfb_rd(cs, 2) : start + i;
        uint8_t r = lfb_rd(cs + 2, 2) >> 8;
        uint8_t g = lfb_rd(cs + 4, 2) >> 8;
        uint8_t b = lfb_rd(cs + 6, 2) >> 8;

        if (idx < 0 || idx > 255) {
            continue;
        }
        if (s->gray) {
            r = g = b = (r * 30 + g * 59 + b * 11) / 100;
        }
        s->palette[idx] = rgb_to_pixel32(r, g, b);
    }
    lfb_invalidate(s);
    return noErr;
}

static int32_t lfb_get_entries(NubusLemuFbState *s, uint32_t p)
{
    uint32_t table = lfb_rd(p, 4);
    int16_t start = lfb_rd(p + 4, 2);
    int count = (int16_t)lfb_rd(p + 6, 2) + 1;
    int i;

    if (s->depth > 3) {
        return statusErr;
    }
    for (i = 0; i < count; i++) {
        uint32_t cs = table + i * 8;
        int idx = start == -1 ? lfb_rd(cs, 2) : start + i;
        uint32_t c;

        if (idx < 0 || idx > 255) {
            continue;
        }
        c = s->palette[idx];
        if (start != -1) {
            lfb_wr(cs, idx, 2);
        }
        lfb_wr(cs + 2, ((c >> 16) & 0xff) * 0x101, 2);
        lfb_wr(cs + 4, ((c >> 8) & 0xff) * 0x101, 2);
        lfb_wr(cs + 6, (c & 0xff) * 0x101, 2);
    }
    return noErr;
}

static int32_t lfb_control(NubusLemuFbState *s, uint32_t pb)
{
    int code = lfb_rd(pb + 26, 2);
    uint32_t p = lfb_rd(pb + 28, 4);
    int mode;

    switch (code) {
    case 0: /* cscReset */
        lfb_set_depth(s, 0);
        lfb_gray_palette(s);
        lfb_wr(p, LFB_FIRST_MODE, 2);
        lfb_wr(p + 6, 0, 2);
        lfb_wr(p + 8, lfb_base(s), 4);
        return noErr;
    case 1: /* cscKillIO */
        return noErr;
    case 2: /* cscSetMode: VDPageInfo csMode, csData, csPage, csBaseAddr */
        mode = lfb_rd(p, 2) - LFB_FIRST_MODE;
        if (mode < 0 || mode >= s->num_depths || lfb_rd(p + 6, 2) != 0) {
            return paramErr;
        }
        lfb_set_depth(s, mode);
        lfb_wr(p + 8, lfb_base(s), 4);
        return noErr;
    case 3: /* cscSetEntries */
        return lfb_set_entries(s, p);
    case 4: /* cscSetGamma */
        return noErr;
    case 5: /* cscGrayPage */
        if (lfb_rd(p + 6, 2) != 0) {
            return paramErr;
        }
        lfb_gray_page(s);
        return noErr;
    case 6: /* cscSetGray */
        s->gray = lfb_rd(p, 1);
        return noErr;
    case 7: /* cscSetInterrupt: 0 enables the VBL interrupt */
        s->ier = lfb_rd(p, 1) == 0;
        if (!s->ier) {
            s->isr = 0;
        }
        lfb_update_irq(s);
        return noErr;
    case 8: /* cscDirectSetEntries */
        return s->depth > 3 ? noErr : controlErr;
    case 9: /* cscSetDefaultMode */
        s->default_mode = lfb_rd(p, 1);
        return noErr;
    }
    qemu_log_mask(LOG_UNIMP, "nubus-lemufb: control %d\n", code);
    return controlErr;
}

static int32_t lfb_status(NubusLemuFbState *s, uint32_t pb)
{
    int code = lfb_rd(pb + 26, 2);
    uint32_t p = lfb_rd(pb + 28, 4);

    switch (code) {
    case 2: /* cscGetMode */
        lfb_wr(p, LFB_FIRST_MODE + s->depth, 2);
        lfb_wr(p + 6, 0, 2);
        lfb_wr(p + 8, lfb_base(s), 4);
        return noErr;
    case 3: /* cscGetEntries */
        return lfb_get_entries(s, p);
    case 4: /* cscGetPages */
        lfb_wr(p + 6, 1, 2);
        return noErr;
    case 5: /* cscGetBaseAddr */
        if (lfb_rd(p + 6, 2) != 0) {
            return paramErr;
        }
        lfb_wr(p + 8, lfb_base(s), 4);
        return noErr;
    case 6: /* cscGetGray */
        lfb_wr(p, s->gray, 1);
        return noErr;
    case 7: /* cscGetInterrupt */
        lfb_wr(p, s->ier ? 0 : 1, 1);
        return noErr;
    case 8: /* cscGetGamma */
        lfb_wr(p, lfb_base(s) + LFB_GAMMA_OFS, 4);
        return noErr;
    case 9: /* cscGetDefaultMode */
        lfb_wr(p, s->default_mode, 1);
        return noErr;
    }
    qemu_log_mask(LOG_UNIMP, "nubus-lemufb: status %d\n", code);
    return statusErr;
}

static uint64_t lfb_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    NubusLemuFbState *s = opaque;

    switch (addr) {
    case LFB_ID:
        return 0x4c4d4642; /* LMFB */
    case LFB_PB:
        return s->pb;
    case LFB_RESULT:
        return (uint32_t)s->result;
    case LFB_ISR:
        return s->isr;
    case LFB_IER:
        return s->ier;
    case LFB_MODE:
        return LFB_FIRST_MODE + s->depth;
    }
    return 0;
}

static void lfb_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NubusLemuFbState *s = opaque;

    switch (addr) {
    case LFB_PB:
        s->pb = val;
        break;
    case LFB_CALL:
        switch (val) {
        case LFB_CALL_OPEN:
            lfb_gray_palette(s);
            s->ier = 1;
            s->result = noErr;
            break;
        case LFB_CALL_CONTROL:
            s->result = lfb_control(s, s->pb);
            break;
        case LFB_CALL_STATUS:
            s->result = lfb_status(s, s->pb);
            break;
        case LFB_CALL_CLOSE:
            s->ier = 0;
            s->isr = 0;
            s->result = noErr;
            break;
        default:
            s->result = paramErr;
        }
        trace_nubus_lemufb_call(val, val == LFB_CALL_CONTROL ||
                                val == LFB_CALL_STATUS ?
                                (int16_t)lfb_rd(s->pb + 26, 2) : -1,
                                s->pb, lfb_rd(s->pb + 6, 2), s->result);
        lfb_update_irq(s);
        break;
    case LFB_ISR:
        s->isr &= ~val;
        lfb_update_irq(s);
        break;
    case LFB_IER:
        s->ier = val & 1;
        lfb_update_irq(s);
        break;
    }
}

static const MemoryRegionOps lfb_regs_ops = {
    .read = lfb_regs_read,
    .write = lfb_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

/* Display */

static bool lfb_update_display(void *opaque)
{
    NubusLemuFbState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    DirtyBitmapSnapshot *snap;
    uint32_t rb = lfb_rowbytes(s, s->depth);
    int bpp = lfb_bpp[s->depth];
    int y, ymin = -1;

    if (surface_width(surface) != s->width ||
        surface_height(surface) != s->height) {
        qemu_console_resize(s->con, s->width, s->height);
        surface = qemu_console_surface(s->con);
        lfb_invalidate(s);
    }

    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, s->vram_size,
                                                  DIRTY_MEMORY_VGA);
    for (y = 0; y < s->height; y++) {
        const uint8_t *src = s->vram_ptr + y * rb;
        uint32_t *d;
        int x;

        if (!memory_region_snapshot_get_dirty(&s->vram, snap, y * rb, rb)) {
            if (ymin >= 0) {
                qemu_console_update(s->con, 0, ymin, s->width, y - ymin);
                ymin = -1;
            }
            continue;
        }
        if (ymin < 0) {
            ymin = y;
        }
        d = (uint32_t *)(surface_data(surface) + y * surface_stride(surface));
        switch (bpp) {
        case 16:
            for (x = 0; x < s->width; x++) {
                uint16_t v = lduw_be_p(src + x * 2);
                uint8_t r = (v >> 10) & 0x1f, g = (v >> 5) & 0x1f, b = v & 0x1f;
                d[x] = rgb_to_pixel32((r << 3) | (r >> 2), (g << 3) | (g >> 2),
                                      (b << 3) | (b >> 2));
            }
            break;
        case 32:
            for (x = 0; x < s->width; x++) {
                d[x] = rgb_to_pixel32(src[x * 4 + 1], src[x * 4 + 2],
                                      src[x * 4 + 3]);
            }
            break;
        default:
            for (x = 0; x < s->width; x++) {
                int bit = x * bpp;
                int idx = (src[bit >> 3] >> (8 - bpp - (bit & 7))) &
                          ((1 << bpp) - 1);
                d[x] = s->palette[idx];
            }
        }
    }
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, s->width, s->height - ymin);
    }
    g_free(snap);
    return true;
}

static const GraphicHwOps lfb_gfx_ops = {
    .invalidate = lfb_invalidate,
    .gfx_update = lfb_update_display,
};

/* Declaration ROM */

typedef struct {
    GByteArray *b;
} RomBuf;

static uint32_t rb_pos(RomBuf *r)
{
    return r->b->len;
}

static void rb_u8(RomBuf *r, uint8_t v)
{
    g_byte_array_append(r->b, &v, 1);
}

static void rb_u16(RomBuf *r, uint16_t v)
{
    rb_u8(r, v >> 8);
    rb_u8(r, v);
}

static void rb_u32(RomBuf *r, uint32_t v)
{
    rb_u16(r, v >> 16);
    rb_u16(r, v);
}

static void rb_align(RomBuf *r)
{
    while (r->b->len & 3) {
        rb_u8(r, 0);
    }
}

static uint32_t rb_cstr(RomBuf *r, const char *str)
{
    uint32_t at;

    rb_align(r);
    at = rb_pos(r);
    g_byte_array_append(r->b, (const guint8 *)str, strlen(str) + 1);
    return at;
}

/* An entry pointing to an offset in the ROM, relative to the entry */
static void rb_ofs(RomBuf *r, uint8_t id, uint32_t target)
{
    rb_u32(r, (id << 24) | ((target - rb_pos(r)) & 0xffffff));
}

/* An entry holding its value */
static void rb_dat(RomBuf *r, uint8_t id, uint32_t val)
{
    rb_u32(r, (id << 24) | (val & 0xffffff));
}

static void rb_end(RomBuf *r)
{
    rb_u32(r, 0xff000000);
}

static GByteArray *lfb_make_rom(NubusLemuFbState *s)
{
    RomBuf rr = { g_byte_array_new() }, *r = &rr;
    uint32_t drvr, board_name, video_name, vendor, rev, part;
    uint32_t board_type, video_type, minor_base, minor_len;
    uint32_t vp[LFB_NUM_DEPTHS], modes[LFB_NUM_DEPTHS];
    uint32_t drvr_dir, vendor_info, board, video, dir, hdr, crc;
    uint32_t i;

    /* The driver, as an sBlock: its length, then the DRVR */
    drvr = rb_pos(r);
    rb_u32(r, sizeof(lemufb_drvr) + 4);
    g_byte_array_append(r->b, lemufb_drvr, sizeof(lemufb_drvr));

    board_name = rb_cstr(r, "LEMU Frame Buffer");
    video_name = rb_cstr(r, "Display_Video_LEMU_FB");
    vendor = rb_cstr(r, "LEMU");
    rev = rb_cstr(r, "1.0");
    part = rb_cstr(r, "LEMUFB");

    rb_align(r);
    board_type = rb_pos(r);
    rb_u16(r, 0x0001);              /* catBoard */
    rb_u16(r, 0x0000);              /* typeBoard */
    rb_u16(r, 0);
    rb_u16(r, 0);
    video_type = rb_pos(r);
    rb_u16(r, 0x0003);              /* catDisplay */
    rb_u16(r, 0x0001);              /* typeVideo */
    rb_u16(r, 0x0001);              /* drSwApple */
    rb_u16(r, LFB_BOARD_ID);        /* drHw */
    minor_base = rb_pos(r);
    rb_u32(r, 0);
    minor_len = rb_pos(r);
    rb_u32(r, s->vram_size);

    /* Video parameters for each depth */
    for (i = 0; i < s->num_depths; i++) {
        bool direct = lfb_bpp[i] > 8;

        vp[i] = rb_pos(r);
        rb_u32(r, 46);              /* block length */
        rb_u32(r, 0);               /* vpBaseOffset */
        rb_u16(r, lfb_rowbytes(s, i));
        rb_u16(r, 0);               /* vpBounds: top, left, bottom, right */
        rb_u16(r, 0);
        rb_u16(r, s->height);
        rb_u16(r, s->width);
        rb_u16(r, 0);               /* vpVersion */
        rb_u16(r, 0);               /* vpPackType */
        rb_u32(r, 0);               /* vpPackSize */
        rb_u32(r, 0x00480000);      /* vpHRes, 72 dpi */
        rb_u32(r, 0x00480000);      /* vpVRes */
        rb_u16(r, direct ? 16 : 0); /* vpPixelType: chunky direct, indexed */
        rb_u16(r, lfb_bpp[i]);      /* vpPixelSize */
        rb_u16(r, direct ? 3 : 1);  /* vpCmpCount */
        rb_u16(r, lfb_bpp[i] == 16 ? 5 : lfb_bpp[i] == 32 ? 8 : lfb_bpp[i]);
        rb_u32(r, 0);               /* vpPlaneBytes */
    }
    for (i = 0; i < s->num_depths; i++) {
        modes[i] = rb_pos(r);
        rb_ofs(r, 1, vp[i]);        /* mVidParams */
        rb_dat(r, 3, 1);            /* mPageCnt */
        rb_dat(r, 4, lfb_bpp[i] > 8 ? 2 : 0); /* mDevType: direct, clut */
        rb_end(r);
    }

    drvr_dir = rb_pos(r);
    rb_ofs(r, 2, drvr);             /* sMacOS68020 */
    rb_end(r);

    vendor_info = rb_pos(r);
    rb_ofs(r, 1, vendor);           /* vendorId */
    rb_ofs(r, 3, rev);              /* revLevel */
    rb_ofs(r, 4, part);             /* partNum */
    rb_end(r);

    board = rb_pos(r);
    rb_ofs(r, 1, board_type);       /* sRsrcType */
    rb_ofs(r, 2, board_name);       /* sRsrcName */
    rb_dat(r, 32, LFB_BOARD_ID);    /* boardId */
    rb_ofs(r, 36, vendor_info);     /* vendorInfo */
    rb_end(r);

    video = rb_pos(r);
    rb_ofs(r, 1, video_type);       /* sRsrcType */
    rb_ofs(r, 2, video_name);       /* sRsrcName */
    rb_ofs(r, 4, drvr_dir);         /* sRsrcDrvrDir */
    rb_dat(r, 7, 6);                /* sRsrcFlags: fOpenAtStart, f32BitMode */
    rb_dat(r, 8, 1);                /* sRsrcHWDevId */
    rb_ofs(r, 10, minor_base);      /* minorBaseOS */
    rb_ofs(r, 11, minor_len);       /* minorLength */
    for (i = 0; i < s->num_depths; i++) {
        rb_ofs(r, LFB_FIRST_MODE + i, modes[i]);
    }
    rb_end(r);

    dir = rb_pos(r);
    rb_ofs(r, 1, board);
    rb_ofs(r, LFB_VIDEO_SRSRC, video);
    rb_end(r);

    /* Format block, at the top of the slot */
    hdr = rb_pos(r);
    rb_ofs(r, 0, dir);              /* fhDirOffset */
    rb_u32(r, 0);                   /* fhLength, below */
    rb_u32(r, 0);                   /* fhCRC, below */
    rb_u8(r, 1);                    /* fhROMRev */
    rb_u8(r, 1);                    /* fhFormat: appleFormat */
    rb_u32(r, 0x5a932bc7);          /* fhTstPat */
    rb_u8(r, 0);                    /* fhReserved */
    rb_u8(r, 0x0f);                 /* fhByteLanes: all four */

    stl_be_p(r->b->data + hdr + 4, r->b->len);
    crc = 0;
    for (i = 0; i < r->b->len; i++) {
        crc = (crc << 1) | (crc >> 31);
        if (i < hdr + 8 || i >= hdr + 12) {
            crc += r->b->data[i];
        }
    }
    stl_be_p(r->b->data + hdr + 8, crc);
    return r->b;
}

static DeviceRealize lfb_parent_realize;

static void lfb_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    NubusLemuFbState *s = NUBUS_LEMUFB(dev);
    NubusDevice *nd = NUBUS_DEVICE(dev);
    GByteArray *rom;
    uint32_t rom_size;
    uint8_t *g;
    int i;

    if (s->width < 64 || s->height < 64 || s->width > 4096 ||
        s->height > 4096 || (s->width & 7)) {
        error_setg(errp, "nubus-lemufb: width and height must be 64 to 4096,"
                   " the width a multiple of 8");
        return;
    }
    /* Depths whose screen fits the VRAM and QuickDraw's row limit */
    for (i = 0; i < LFB_NUM_DEPTHS; i++) {
        if (lfb_rowbytes(s, i) >= 0x4000 ||
            (uint64_t)lfb_rowbytes(s, i) * s->height + LFB_VRAM_SPARE >
            LFB_VRAM_MAX) {
            break;
        }
    }
    s->num_depths = i;
    if (s->num_depths < 4) {
        error_setg(errp, "nubus-lemufb: %ux%u is too large", s->width,
                   s->height);
        return;
    }
    s->vram_size = ROUND_UP(lfb_rowbytes(s, s->num_depths - 1) * s->height,
                            64 * KiB) + LFB_VRAM_SPARE;
    s->default_mode = LFB_VIDEO_SRSRC;

    lfb_parent_realize(dev, errp);
    if (*errp) {
        return;
    }

    memory_region_init_ram(&s->vram, OBJECT(dev), "nubus-lemufb-vram",
                           s->vram_size, errp);
    if (*errp) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);
    memory_region_add_subregion(&nd->slot_mem, 0, &s->vram);

    memory_region_init_io(&s->regs, OBJECT(dev), &lfb_regs_ops, s,
                          "nubus-lemufb-regs", 0x1000);
    memory_region_add_subregion(&nd->slot_mem, LFB_REGS_OFS, &s->regs);

    memory_region_init_ram(&s->gamma, OBJECT(dev), "nubus-lemufb-gamma",
                           0x1000, errp);
    if (*errp) {
        return;
    }
    g = memory_region_get_ram_ptr(&s->gamma);
    stw_be_p(g + 0, 0);         /* gVersion */
    stw_be_p(g + 2, 0);         /* gType */
    stw_be_p(g + 4, 0);         /* gFormulaSize */
    stw_be_p(g + 6, 1);         /* gChanCnt */
    stw_be_p(g + 8, 256);       /* gDataCnt */
    stw_be_p(g + 10, 8);        /* gDataWidth */
    for (i = 0; i < 256; i++) {
        g[12 + i] = i;
    }
    memory_region_add_subregion(&nd->slot_mem, LFB_GAMMA_OFS, &s->gamma);

    rom = lfb_make_rom(s);
    rom_size = ROUND_UP(rom->len, 4 * KiB);
    memory_region_init_rom(&s->rom, OBJECT(dev), "nubus-lemufb-rom", rom_size,
                           errp);
    if (*errp) {
        g_byte_array_free(rom, true);
        return;
    }
    memcpy((uint8_t *)memory_region_get_ram_ptr(&s->rom) + rom_size - rom->len,
           rom->data, rom->len);
    g_byte_array_free(rom, true);
    memory_region_add_subregion(&nd->slot_mem, NUBUS_SLOT_SIZE - rom_size,
                                &s->rom);

    s->con = qemu_graphic_console_create(dev, 0, &lfb_gfx_ops, s);
    qemu_console_resize(s->con, s->width, s->height);

    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lfb_vbl, s);
    timer_mod(s->vbl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              LFB_VBL_PERIOD_NS);
}

static void lfb_reset(DeviceState *dev)
{
    NubusLemuFbState *s = NUBUS_LEMUFB(dev);

    s->depth = 0;
    s->ier = 0;
    s->isr = 0;
    s->gray = 0;
    lfb_gray_palette(s);
    if (s->vram_ptr) {
        memset(s->vram_ptr, 0, s->vram_size);
        lfb_invalidate(s);
    }
    lfb_update_irq(s);
}

static const VMStateDescription vmstate_lfb = {
    .name = "nubus-lemufb",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(pb, NubusLemuFbState),
        VMSTATE_INT32(result, NubusLemuFbState),
        VMSTATE_UINT32(isr, NubusLemuFbState),
        VMSTATE_UINT32(ier, NubusLemuFbState),
        VMSTATE_UINT32(depth, NubusLemuFbState),
        VMSTATE_UINT8(gray, NubusLemuFbState),
        VMSTATE_UINT8(default_mode, NubusLemuFbState),
        VMSTATE_UINT32_ARRAY(palette, NubusLemuFbState, 256),
        VMSTATE_TIMER_PTR(vbl_timer, NubusLemuFbState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lfb_properties[] = {
    DEFINE_PROP_UINT32("width", NubusLemuFbState, width, 1600),
    DEFINE_PROP_UINT32("height", NubusLemuFbState, height, 1200),
};

static void lfb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    lfb_parent_realize = dc->realize;
    dc->realize = lfb_realize;
    dc->desc = "LEMU NuBus frame buffer";
    device_class_set_legacy_reset(dc, lfb_reset);
    dc->vmsd = &vmstate_lfb;
    device_class_set_props(dc, lfb_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo lfb_type_info = {
    .name = TYPE_NUBUS_LEMUFB,
    .parent = TYPE_NUBUS_DEVICE,
    .instance_size = sizeof(NubusLemuFbState),
    .class_init = lfb_class_init,
};

static void lfb_register_types(void)
{
    type_register_static(&lfb_type_info);
}

type_init(lfb_register_types)
