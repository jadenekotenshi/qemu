/*
 * LEMU NuBus frame buffer
 *
 * A virtual NuBus video card for the Macintosh (q800) with screens larger
 * than the built-in video knows. The card makes its own Declaration ROM
 * with a video sResource for each screen size (resolution) it offers, and
 * in each a mode for each depth that fits: 1, 2, 4 and 8 bits with a colour
 * table, 16 and 32 bits direct. The start size (width, height) is sResource
 * 128; the list (modes) gives the others, as on a multiple-scan display.
 *
 * The ROM carries a small Mac OS driver (nubus-lemufb-drvr.S) that passes
 * each Control and Status call to the card; the card does the call here,
 * reading and writing the guest's parameter block through the CPU's MMU.
 * It answers the Display Manager's calls too (cscGetNextResolution,
 * cscGetVideoParameters, cscSwitchMode...), so the Monitors control panel
 * lists the sizes and switches between them while Mac OS runs.
 *
 * The size for the next start is in the slot's PRAM, byte vendorUse2 (the
 * sResource id) with vendorUse3 (the id of the list it is from): the driver
 * writes them on cscSavePreferredConfiguration, and the ROM's PrimaryInit
 * (nubus-lemufb-pinit.S) reads them and removes the other video sResources,
 * so Mac OS sees one screen. The driver's Open tells the card which one is
 * left. On cscSwitchMode the driver puts the new one in the slot resource
 * table in place of the old.
 *
 * With resize=on the screen follows the host window. QEMU gives the card
 * the window's size (ui_info), and the host window can be resized. The ROM
 * has two more video sResources, whose size the card changes: the window
 * modes. A program in the guest's Extensions folder (machines/q800/
 * lemuresize) asks the card twice a second with a Status call
 * (LFB_CSC_RESIZE). If the window has another size than the screen, the
 * card gives the window mode that is not in use that size, makes the ROM
 * again (same layout, new checksum) and answers with its id; the program
 * switches to it with the Display Manager. Two modes, so that the switch
 * is always to another sResource. Monitors lists a window mode only while
 * it is in use or offered. A switch made in Monitors sets the size the
 * window should have, so the window follows it and stays.
 *
 * Without the Display Manager (A/UX's Toolbox is System 7.0.1) the program
 * reads the size the screen should have from a register (LFB_WANT). If it
 * differs from the screen's (LFB_SIZE), a write to LFB_INPLACE gives the
 * mode in use that size in place, in the ROM too, and the program sets the
 * depth again (SetDepth), which reads the size from the ROM. The depth in
 * use stays; deeper ones that don't fit the new size leave the mode until
 * it is smaller again. The sizes come back at reset. Registers, not driver
 * calls: A/UX's kernel passes only the Control and Status calls it knows
 * to the driver, and its Toolbox has the whole slot mapped.
 *
 * Slot space: VRAM at offset 0, registers at 0xF00000, the Declaration ROM
 * at the top. The driver keeps the gamma table in RAM.
 *
 * With addr24=on (the default on the Macintosh II machines) the screen is
 * at $FsS00000 (s = S = the slot), the same bytes as at $Fs000000. A Mac
 * without 32-Bit QuickDraw draws in 24-bit mode, where the top byte of an
 * address does not count and a slot has 1 MB, at $S00000: there a screen
 * at $Fs000000 is low memory. So the screens are of 1 MB at most, and of 8
 * bits at most: direct pixels need 32-Bit QuickDraw.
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
#define LFB_VRAM_MAX    LFB_REGS_OFS
/*
 * VRAM past the end of the screen. QuickDraw reads and writes back the long
 * after the right edge of a row, also on the last row.
 */
#define LFB_VRAM_SPARE  (64 * KiB)
#define LFB_24BIT_MAX   (1 * MiB)   /* a slot in 24-bit mode */
#define LFB_24BIT_DEPTHS 4          /* 1 to 8 bits */
#define LFB_NUM_DEPTHS  6
#define LFB_MAX_RES     32

#define LFB_ID          0x00
#define LFB_PB          0x04
#define LFB_CALL        0x08
#define LFB_RESULT      0x0c
#define LFB_ISR         0x10
#define LFB_IER         0x14
#define LFB_MODE        0x18
#define LFB_SIZE        0x1c        /* width << 16 | height, read only */
#define LFB_WANT        0x20        /* ... the size it should have, read */
#define LFB_INPLACE     0x24        /* write: the mode in use takes it */

#define LFB_CALL_OPEN     1
#define LFB_CALL_CONTROL  2
#define LFB_CALL_STATUS   3
#define LFB_CALL_CLOSE    4
#define LFB_CALL_24BIT    0x100     /* the caller is in 24-bit mode */
#define LFB_CALL_ARG(v)   (((v) >> 16) & 0xff) /* Open: the sResource id */

#define LFB_FIRST_MODE  128
#define LFB_CSC_RESIZE  0x4c52      /* 'LR': Status, the window size */
#define LFB_MIN_W       512         /* the smallest window mode */
#define LFB_MIN_H       342
#define LFB_MAX_WH      4096
#define LFB_RESIZE_TRIES 3          /* offers of one size before giving up */
#define LFB_VIDEO_SRSRC 128
#define LFB_BOARD_ID    0x4c46

#define noErr       0
#define controlErr  (-17)
#define statusErr   (-18)
#define paramErr    (-50)

/* Display Manager values (Video.h) */
#define kDisplayModeIDCurrent               0
#define kDisplayModeIDFindFirstResolution   0xfffffffe
#define kDisplayModeIDNoMoreResolutions     0xfffffffd
#define kMultiModeCRT3Connect               6
#define kAllModesValid                      (1 << 0)
#define kAllModesSafe                       (1 << 1)
#define kDeclROMtables                      0x6465636c /* 'decl' */
#define kModeValid                          (1 << 0)
#define kModeSafe                           (1 << 1)
#define kModeDefault                        (1 << 2)

#define LFB_VBL_PERIOD_NS 16625800

static const uint8_t lfb_bpp[LFB_NUM_DEPTHS] = { 1, 2, 4, 8, 16, 32 };

/* A screen size, with the Display Manager's timing for it if it has one */
typedef struct LfbStdRes {
    uint16_t w, h;
    uint16_t hz;
    uint16_t timing;
} LfbStdRes;

/*
 * The standard list. The sizes get their sResource ids in this order, and
 * the PRAM keeps the id of the one chosen: add new sizes at the end only.
 * The list id is made of the first LFB_STD_LIST_ID sizes, so that a size
 * saved before the later ones came still comes back. Timing 0 is
 * timingInvalid: no Display Manager timing has this size.
 */
#define LFB_STD_LIST_ID 10

static const LfbStdRes lfb_std_res[] = {
    { 640, 480, 60, 150 },      /* timingVESA_640x480_60hz */
    { 800, 600, 60, 182 },      /* timingVESA_800x600_60hz */
    { 832, 624, 75, 170 },      /* timingApple_832x624_75hz */
    { 1024, 768, 60, 190 },     /* timingVESA_1024x768_60hz */
    { 1152, 870, 75, 220 },     /* timingApple_1152x870_75hz */
    { 1280, 960, 60, 252 },     /* timingVESA_1280x960_60hz */
    { 1280, 1024, 60, 260 },    /* timingVESA_1280x1024_60hz */
    { 1600, 1200, 60, 280 },    /* timingVESA_1600x1200_60hz */
    { 1920, 1080, 60, 510 },    /* timingSony_1920x1080_60hz */
    { 2560, 1440, 60, 0 },
    /* added later: not in the list id */
    { 512, 342, 60, 0 },        /* compact Macs */
    { 512, 384, 60, 130 },      /* timingApple_512x384_60hz: 12" RGB */
    { 640, 870, 75, 160 },      /* timingApple_640x870_75hz: Portrait */
    { 1152, 864, 75, 0 },
    { 1280, 720, 60, 0 },
    { 1280, 800, 60, 0 },
    { 1360, 768, 60, 0 },       /* for 1366x768: widths are 8n */
    { 1440, 900, 60, 0 },
    { 1600, 900, 60, 0 },
    { 1680, 1050, 60, 0 },
    { 1920, 1200, 76, 540 },    /* timingSony_1920x1200_76hz */
    { 2048, 1152, 60, 0 },
    { 2560, 1080, 60, 0 },
    { 2560, 1600, 60, 0 },      /* thousands of colours at most */
    { 3440, 1440, 60, 0 },      /* thousands */
    { 3840, 2160, 60, 0 },      /* 256 colours */
};

typedef struct LfbRes {
    uint16_t w, h;
    uint8_t num_depths;
    uint8_t id;                 /* its sResource: the Display Manager's mode */
    bool win;                   /* a window mode: its size changes */
    uint16_t orig_w, orig_h;    /* its size at the start */
} LfbRes;

struct NubusLemuFbState {
    NubusDevice parent_obj;

    MemoryRegion vram;
    MemoryRegion vram24;        /* its first MB again, with addr24 */
    MemoryRegion regs;
    MemoryRegion rom;
    QemuConsole *con;
    QEMUTimer *vbl_timer;
    uint8_t *vram_ptr;

    uint32_t width;             /* the start size */
    uint32_t height;
    char *modes;
    uint32_t vram_size;
    LfbRes res[LFB_MAX_RES];    /* narrowest first */
    uint32_t num_res;
    uint32_t num_list_id;       /* the list id: of the first this many */

    uint32_t pb;
    uint32_t addr_mask;
    int32_t result;
    uint32_t isr;
    uint32_t ier;
    uint32_t depth;
    uint8_t gray;
    uint8_t default_mode;
    uint32_t cur;               /* index in res[] */
    uint8_t pref;               /* the sResource for the next start */
    uint32_t palette[256];

    bool addr24;                /* the screen is at $FsS00000 */
    bool resize;                /* the screen follows the host window */
    uint32_t req_w, req_h;      /* the size the screen should have */
    uint32_t req_seq;           /* window sizes from QEMU */
    int32_t win[2];             /* res[] of the window modes */
    int32_t offer;              /* res[] of the window mode offered, or -1 */
    uint32_t offer_seq, offer_tries;
    uint16_t win_w[2], win_h[2]; /* their sizes, for the migration stream */
    uint16_t cur_w, cur_h;      /* ... and the mode in use's */
    uint32_t rom_len;
};

static uint32_t lfb_res_rowbytes(uint32_t w, int depth)
{
    return ROUND_UP(w * lfb_bpp[depth], 32) / 8;
}

static LfbRes *lfb_cur(NubusLemuFbState *s)
{
    return &s->res[s->cur];
}

static uint32_t lfb_rowbytes(NubusLemuFbState *s, int depth)
{
    return lfb_res_rowbytes(lfb_cur(s)->w, depth);
}

/* The index of the resolution with this sResource id, or -1 */
static int lfb_find_res(NubusLemuFbState *s, uint32_t id)
{
    uint32_t i;

    if (id == kDisplayModeIDCurrent) {
        return s->cur;
    }
    for (i = 0; i < s->num_res; i++) {
        if (s->res[i].id == id) {
            return i;
        }
    }
    return -1;
}

static const LfbStdRes *lfb_std(const LfbRes *r)
{
    int i;

    for (i = 0; i < ARRAY_SIZE(lfb_std_res); i++) {
        if (lfb_std_res[i].w == r->w && lfb_std_res[i].h == r->h) {
            return &lfb_std_res[i];
        }
    }
    return NULL;
}

/* A VPBlock, as in the ROM and for cscGetVideoParameters: 42 bytes */
#define LFB_VPBLOCK_SIZE 42

static void lfb_vpblock(uint8_t *b, const LfbRes *r, int depth)
{
    bool direct = lfb_bpp[depth] > 8;

    memset(b, 0, LFB_VPBLOCK_SIZE);
    /* vpBaseOffset 0 */
    stw_be_p(b + 4, lfb_res_rowbytes(r->w, depth)); /* vpRowBytes */
    stw_be_p(b + 10, r->h);                 /* vpBounds: 0, 0, bottom, right */
    stw_be_p(b + 12, r->w);
    /* vpVersion, vpPackType, vpPackSize 0 */
    stl_be_p(b + 22, 0x00480000);           /* vpHRes, 72 dpi */
    stl_be_p(b + 26, 0x00480000);           /* vpVRes */
    stw_be_p(b + 30, direct ? 16 : 0);      /* vpPixelType: chunky direct */
    stw_be_p(b + 32, lfb_bpp[depth]);       /* vpPixelSize */
    stw_be_p(b + 34, direct ? 3 : 1);       /* vpCmpCount */
    stw_be_p(b + 36, lfb_bpp[depth] == 16 ? 5 : lfb_bpp[depth] == 32 ? 8 :
             lfb_bpp[depth]);               /* vpCmpSize */
    /* vpPlaneBytes 0 */
}

/* Where the screen is in the slot */
static uint32_t lfb_minor_base(NubusLemuFbState *s)
{
    return s->addr24 ? (uint32_t)NUBUS_DEVICE(s)->slot << 20 : 0;
}

static uint32_t lfb_base(NubusLemuFbState *s)
{
    return 0xf0000000 | ((uint32_t)NUBUS_DEVICE(s)->slot << 24) |
           lfb_minor_base(s);
}

/*
 * Guest memory, at virtual addresses, as the driver sees it. The driver
 * calls the card in 32-bit mode; a caller in 24-bit mode gave 24-bit
 * pointers, which may have flags in their top byte: strip them, as
 * StripAddress does. Without a CPU at work (qtest), the first CPU's view.
 */

static CPUState *lfb_cpu(void)
{
    return current_cpu ? current_cpu : first_cpu;
}

static uint32_t lfb_rd(NubusLemuFbState *s, uint32_t addr, int size)
{
    uint8_t b[4] = { 0 };

    addr &= s->addr_mask;
    if (!lfb_cpu() ||
        cpu_memory_rw_debug(lfb_cpu(), addr, b, size, false) < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "nubus-lemufb: read at 0x%x\n", addr);
        return 0;
    }
    return size == 1 ? b[0] : size == 2 ? lduw_be_p(b) : ldl_be_p(b);
}

static void lfb_wr(NubusLemuFbState *s, uint32_t addr, uint32_t val,
                   int size)
{
    uint8_t b[4];

    addr &= s->addr_mask;
    if (size == 1) {
        b[0] = val;
    } else if (size == 2) {
        stw_be_p(b, val);
    } else {
        stl_be_p(b, val);
    }
    if (!lfb_cpu() ||
        cpu_memory_rw_debug(lfb_cpu(), addr, b, size, true) < 0) {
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

    for (y = 0; y < lfb_cur(s)->h; y++) {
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
    uint32_t table = lfb_rd(s, p, 4);
    int16_t start = lfb_rd(s, p + 4, 2);
    int count = (int16_t)lfb_rd(s, p + 6, 2) + 1;
    int i;

    if (s->depth > 3) {
        return controlErr;
    }
    for (i = 0; i < count; i++) {
        uint32_t cs = table + i * 8;
        int idx = start == -1 ? lfb_rd(s, cs, 2) : start + i;
        uint8_t r = lfb_rd(s, cs + 2, 2) >> 8;
        uint8_t g = lfb_rd(s, cs + 4, 2) >> 8;
        uint8_t b = lfb_rd(s, cs + 6, 2) >> 8;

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
    uint32_t table = lfb_rd(s, p, 4);
    int16_t start = lfb_rd(s, p + 4, 2);
    int count = (int16_t)lfb_rd(s, p + 6, 2) + 1;
    int i;

    if (s->depth > 3) {
        return statusErr;
    }
    for (i = 0; i < count; i++) {
        uint32_t cs = table + i * 8;
        int idx = start == -1 ? lfb_rd(s, cs, 2) : start + i;
        uint32_t c;

        if (idx < 0 || idx > 255) {
            continue;
        }
        c = s->palette[idx];
        if (start != -1) {
            lfb_wr(s, cs, idx, 2);
        }
        lfb_wr(s, cs + 2, ((c >> 16) & 0xff) * 0x101, 2);
        lfb_wr(s, cs + 4, ((c >> 8) & 0xff) * 0x101, 2);
        lfb_wr(s, cs + 6, (c & 0xff) * 0x101, 2);
    }
    return noErr;
}

/* The Display Manager's VDSwitchInfoRec: csMode, csData, csPage, csBaseAddr */
static void lfb_put_switch_info(NubusLemuFbState *s, uint32_t p, int mode,
                                uint32_t id)
{
    lfb_wr(s, p, LFB_FIRST_MODE + mode, 2);
    lfb_wr(s, p + 2, id, 4);
    lfb_wr(s, p + 6, 0, 2);
    lfb_wr(s, p + 8, lfb_base(s), 4);
}

static void lfb_update_rom(NubusLemuFbState *s);

/* cscSwitchMode: another resolution and depth */
static int32_t lfb_switch_mode(NubusLemuFbState *s, uint32_t p)
{
    int mode = lfb_rd(s, p, 2) - LFB_FIRST_MODE;
    int r = lfb_find_res(s, lfb_rd(s, p + 2, 4));

    if (r < 0 || mode < 0 || mode >= s->res[r].num_depths ||
        lfb_rd(s, p + 6, 2) != 0) {
        return paramErr;
    }
    s->cur = r;
    lfb_set_depth(s, mode);
    lfb_update_rom(s);              /* the size in the board's name */
    lfb_wr(s, p + 8, lfb_base(s), 4);
    /*
     * The window mode offered: Monitors marks it as the one in use (it
     * shows the preferred mode), so its OK keeps it. The PRAM, written
     * only by cscSavePreferredConfiguration, keeps the start mode.
     */
    if (r == s->offer) {
        s->pref = s->res[r].id;
    } else {
        /* A size chosen in Monitors stays: the window follows it */
        s->req_w = lfb_cur(s)->w;
        s->req_h = lfb_cur(s)->h;
    }
    return noErr;
}

static uint32_t lfb_inplace(NubusLemuFbState *s, bool set);

static int32_t lfb_control(NubusLemuFbState *s, uint32_t pb)
{
    int code = lfb_rd(s, pb + 26, 2);
    uint32_t p = lfb_rd(s, pb + 28, 4);
    int mode;

    switch (code) {
    case 0: /* cscReset */
        lfb_set_depth(s, 0);
        lfb_gray_palette(s);
        lfb_wr(s, p, LFB_FIRST_MODE, 2);
        lfb_wr(s, p + 6, 0, 2);
        lfb_wr(s, p + 8, lfb_base(s), 4);
        return noErr;
    case 1: /* cscKillIO */
        return noErr;
    case 2: /* cscSetMode: VDPageInfo csMode, csData, csPage, csBaseAddr */
        mode = lfb_rd(s, p, 2) - LFB_FIRST_MODE;
        if (mode < 0 || mode >= lfb_cur(s)->num_depths ||
            lfb_rd(s, p + 6, 2) != 0) {
            return paramErr;
        }
        lfb_set_depth(s, mode);
        lfb_wr(s, p + 8, lfb_base(s), 4);
        return noErr;
    case 3: /* cscSetEntries */
        return lfb_set_entries(s, p);
    case 4: /* cscSetGamma */
        return noErr;
    case 5: /* cscGrayPage */
        if (lfb_rd(s, p + 6, 2) != 0) {
            return paramErr;
        }
        lfb_gray_page(s);
        return noErr;
    case 6: /* cscSetGray */
        s->gray = lfb_rd(s, p, 1);
        return noErr;
    case 7: /* cscSetInterrupt: 0 enables the VBL interrupt */
        s->ier = lfb_rd(s, p, 1) == 0;
        if (!s->ier) {
            s->isr = 0;
        }
        lfb_update_irq(s);
        return noErr;
    case 8: /* cscDirectSetEntries */
        return s->depth > 3 ? noErr : controlErr;
    case 9: /* cscSetDefaultMode */
        s->default_mode = lfb_rd(s, p, 1);
        return noErr;
    case 10: /* cscSwitchMode */
        return lfb_switch_mode(s, p);
    case 16: /* cscSavePreferredConfiguration: the driver writes the PRAM */
        mode = lfb_find_res(s, lfb_rd(s, p + 2, 4));
        if (mode < 0) {
            return paramErr;
        }
        s->pref = s->res[mode].id;
        return noErr;
    }
    qemu_log_mask(LOG_UNIMP, "nubus-lemufb: control %d\n", code);
    return controlErr;
}

/* Monitors lists a window mode only while it is in use or offered */
static bool lfb_res_listed(NubusLemuFbState *s, int i)
{
    return !s->res[i].win || i == s->cur || i == s->offer;
}

/* cscGetNextResolution: VDResolutionInfoRec, narrowest first */
static int32_t lfb_next_res(NubusLemuFbState *s, uint32_t p)
{
    uint32_t prev = lfb_rd(s, p, 4);
    const LfbStdRes *std;
    LfbRes *r;
    int i;

    if (prev == kDisplayModeIDFindFirstResolution) {
        i = 0;
    } else if (prev == kDisplayModeIDCurrent) {
        i = s->cur;
    } else {
        i = lfb_find_res(s, prev);
        if (i < 0) {
            return paramErr;
        }
        i++;
    }
    while (i < s->num_res && !lfb_res_listed(s, i)) {
        i++;
    }
    if (i == s->num_res) {
        lfb_wr(s, p + 4, kDisplayModeIDNoMoreResolutions, 4);
        return noErr;
    }
    r = &s->res[i];
    std = lfb_std(r);
    lfb_wr(s, p + 4, r->id, 4);                 /* csDisplayModeID */
    lfb_wr(s, p + 8, r->w, 4);                  /* csHorizontalPixels */
    lfb_wr(s, p + 12, r->h, 4);                 /* csVerticalLines */
    lfb_wr(s, p + 16, (std ? std->hz : 60) << 16, 4); /* csRefreshRate */
    lfb_wr(s, p + 20, LFB_FIRST_MODE + r->num_depths - 1, 2); /* max depth */
    lfb_wr(s, p + 22, 0, 4);
    lfb_wr(s, p + 26, 0, 4);
    return noErr;
}

/*
 * cscGetVideoParameters: VDVideoParametersInfoRec csDisplayModeID,
 * csDepthMode, csVPBlockPtr, csPageCount, csDeviceType
 */
static int32_t lfb_video_params(NubusLemuFbState *s, uint32_t p)
{
    int r = lfb_find_res(s, lfb_rd(s, p, 4));
    int mode = lfb_rd(s, p + 4, 2) - LFB_FIRST_MODE;
    uint32_t vp = lfb_rd(s, p + 6, 4);
    uint8_t b[LFB_VPBLOCK_SIZE];
    int i;

    if (r < 0 || mode < 0 || mode >= s->res[r].num_depths) {
        return paramErr;
    }
    lfb_vpblock(b, &s->res[r], mode);
    for (i = 0; i < LFB_VPBLOCK_SIZE; i += 2) {
        lfb_wr(s, vp + i, lduw_be_p(b + i), 2);
    }
    lfb_wr(s, p + 10, 1, 4);                    /* csPageCount */
    lfb_wr(s, p + 14, lfb_bpp[mode] > 8 ? 2 : 0, 4); /* directType, clutType */
    return noErr;
}

/* cscGetModeTiming: VDTimingInfoRec */
static int32_t lfb_mode_timing(NubusLemuFbState *s, uint32_t p)
{
    int r = lfb_find_res(s, lfb_rd(s, p, 4));
    const LfbStdRes *std;

    if (r < 0) {
        return paramErr;
    }
    std = lfb_std(&s->res[r]);
    lfb_wr(s, p + 8, kDeclROMtables, 4);       /* csTimingFormat */
    lfb_wr(s, p + 12, std ? std->timing : 0, 4); /* csTimingData */
    lfb_wr(s, p + 16, kModeValid | kModeSafe |
           (s->res[r].id == s->pref ? kModeDefault : 0), 4);
    return noErr;
}

static int32_t lfb_resize_status(NubusLemuFbState *s, uint32_t p);

static int32_t lfb_status(NubusLemuFbState *s, uint32_t pb)
{
    int code = lfb_rd(s, pb + 26, 2);
    uint32_t p = lfb_rd(s, pb + 28, 4);
    int r;

    switch (code) {
    case 2: /* cscGetMode */
        lfb_wr(s, p, LFB_FIRST_MODE + s->depth, 2);
        lfb_wr(s, p + 6, 0, 2);
        lfb_wr(s, p + 8, lfb_base(s), 4);
        return noErr;
    case 3: /* cscGetEntries */
        return lfb_get_entries(s, p);
    case 4: /* cscGetPages */
        lfb_wr(s, p + 6, 1, 2);
        return noErr;
    case 5: /* cscGetBaseAddr */
        if (lfb_rd(s, p + 6, 2) != 0) {
            return paramErr;
        }
        lfb_wr(s, p + 8, lfb_base(s), 4);
        return noErr;
    case 6: /* cscGetGray */
        lfb_wr(s, p, s->gray, 1);
        return noErr;
    case 7: /* cscGetInterrupt */
        lfb_wr(s, p, s->ier ? 0 : 1, 1);
        return noErr;
    case 9: /* cscGetDefaultMode */
        lfb_wr(s, p, s->default_mode, 1);
        return noErr;
    case 10: /* cscGetCurMode */
        lfb_put_switch_info(s, p, s->depth, lfb_cur(s)->id);
        return noErr;
    case 12: /* cscGetConnection: VDDisplayConnectInfoRec */
        lfb_wr(s, p, kMultiModeCRT3Connect, 2);
        lfb_wr(s, p + 2, 0, 2);
        lfb_wr(s, p + 4, kAllModesValid | kAllModesSafe, 4);
        lfb_wr(s, p + 8, 0, 4);
        lfb_wr(s, p + 12, 0, 4);
        return noErr;
    case 13: /* cscGetModeTiming */
        return lfb_mode_timing(s, p);
    case 16: /* cscGetPreferredConfiguration */
        r = lfb_find_res(s, s->pref);
        lfb_put_switch_info(s, p, MIN(s->depth, s->res[r].num_depths - 1),
                            s->pref);
        return noErr;
    case 17: /* cscGetNextResolution */
        return lfb_next_res(s, p);
    case 18: /* cscGetVideoParameters */
        return lfb_video_params(s, p);
    case LFB_CSC_RESIZE:
        return lfb_resize_status(s, p);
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
    case LFB_SIZE:
        return lfb_cur(s)->w << 16 | lfb_cur(s)->h;
    case LFB_WANT:
        return lfb_inplace(s, false);
    }
    return 0;
}

static void lfb_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NubusLemuFbState *s = opaque;
    uint32_t arg;
    int r;

    switch (addr) {
    case LFB_PB:
        s->pb = val;
        break;
    case LFB_CALL:
        s->addr_mask = val & LFB_CALL_24BIT ? 0x00ffffff : 0xffffffff;
        arg = LFB_CALL_ARG(val);
        val &= 0xff;
        switch (val) {
        case LFB_CALL_OPEN:
            /* The video sResource that PrimaryInit left: the start size */
            r = arg ? lfb_find_res(s, arg) : -1;
            if (r >= 0) {
                s->cur = r;
                s->pref = arg;
                s->default_mode = arg;
                if (s->depth >= lfb_cur(s)->num_depths) {
                    lfb_set_depth(s, 0);
                }
                lfb_update_rom(s);  /* the size in the board's name */
            }
            s->req_w = lfb_cur(s)->w;
            s->req_h = lfb_cur(s)->h;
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
                                (int16_t)lfb_rd(s, s->pb + 26, 2) : -1,
                                s->pb, lfb_rd(s, s->pb + 6, 2), s->result);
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
    case LFB_INPLACE:
        lfb_inplace(s, true);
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
    int width = lfb_cur(s)->w, height = lfb_cur(s)->h;
    int y, ymin = -1;

    /* The host window follows the guest's resolution */
    if (surface_width(surface) != width ||
        surface_height(surface) != height) {
        qemu_console_resize(s->con, width, height);
        surface = qemu_console_surface(s->con);
        lfb_invalidate(s);
    }

    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, s->vram_size,
                                                  DIRTY_MEMORY_VGA);
    for (y = 0; y < height; y++) {
        const uint8_t *src = s->vram_ptr + y * rb;
        uint32_t *d;
        int x;

        if (!memory_region_snapshot_get_dirty(&s->vram, snap, y * rb, rb)) {
            if (ymin >= 0) {
                qemu_console_update(s->con, 0, ymin, width, y - ymin);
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
            for (x = 0; x < width; x++) {
                uint16_t v = lduw_be_p(src + x * 2);
                uint8_t r = (v >> 10) & 0x1f, g = (v >> 5) & 0x1f, b = v & 0x1f;
                d[x] = rgb_to_pixel32((r << 3) | (r >> 2), (g << 3) | (g >> 2),
                                      (b << 3) | (b >> 2));
            }
            break;
        case 32:
            for (x = 0; x < width; x++) {
                d[x] = rgb_to_pixel32(src[x * 4 + 1], src[x * 4 + 2],
                                      src[x * 4 + 3]);
            }
            break;
        default:
            for (x = 0; x < width; x++) {
                int bit = x * bpp;
                int idx = (src[bit >> 3] >> (8 - bpp - (bit & 7))) &
                          ((1 << bpp) - 1);
                d[x] = s->palette[idx];
            }
        }
    }
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, width, height - ymin);
    }
    g_free(snap);
    return true;
}

static void lfb_ui_info(void *opaque, uint32_t head, QemuUIInfo *info);

static const GraphicHwOps lfb_gfx_ops = {
    .invalidate = lfb_invalidate,
    .gfx_update = lfb_update_display,
};

/* resize=on: the host window can be resized, and QEMU says to what size */
static const GraphicHwOps lfb_gfx_ops_resize = {
    .invalidate = lfb_invalidate,
    .gfx_update = lfb_update_display,
    .ui_info = lfb_ui_info,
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

/*
 * The board's name, which Monitors shows (Options), with the size in use.
 * Always as long as the longest: the ROM keeps its layout.
 */
#define LFB_NAME "LEMU Frame Buffer"
static uint32_t rb_board_name(RomBuf *r, NubusLemuFbState *s)
{
    char name[sizeof(LFB_NAME " 4096x4096")] = "";
    uint32_t at;

    snprintf(name, sizeof(name), LFB_NAME " %dx%d",
             MIN(lfb_cur(s)->w, 4096), MIN(lfb_cur(s)->h, 4096));
    rb_align(r);
    at = rb_pos(r);
    g_byte_array_append(r->b, (const guint8 *)name, sizeof(name));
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

/*
 * The id of the list of resolutions, 1 to 255, kept in the PRAM with the
 * sResource id of the one chosen: a choice made with another list (another
 * start size, or modes) is not used. Sizes added at the end of the standard
 * list are not in it: their ids follow the others, which keep their sizes.
 */
static uint8_t lfb_list_id(NubusLemuFbState *s)
{
    uint32_t h = s->num_list_id, i, id;

    for (id = 0; id < s->num_list_id; id++) {
        for (i = 0; s->res[i].id != LFB_VIDEO_SRSRC + id; i++) {
        }
        h = h * 31 + s->res[i].w;
        h = h * 31 + s->res[i].h;
    }
    h ^= h >> 16;
    h ^= h >> 8;
    return (h & 0xff) ? h & 0xff : 1;
}

static GByteArray *lfb_make_rom(NubusLemuFbState *s)
{
    RomBuf rr = { g_byte_array_new() }, *r = &rr;
    uint32_t drvr, pinit, board_name, video_name, vendor, rev, part;
    uint32_t board_type, video_type, minor_base, minor_len;
    uint32_t vp[LFB_NUM_DEPTHS], modes[LFB_NUM_DEPTHS];
    uint32_t video[LFB_MAX_RES];
    uint32_t drvr_dir, vendor_info, board, dir, hdr, crc;
    uint8_t b[LFB_VPBLOCK_SIZE];
    uint32_t i, m, id;

    /* The driver, as an sBlock: its length, then the DRVR; the list id */
    drvr = rb_pos(r);
    rb_u32(r, sizeof(lemufb_drvr) + 4);
    g_byte_array_append(r->b, lemufb_drvr, sizeof(lemufb_drvr));
    stw_be_p(r->b->data + rb_pos(r) - 2, lfb_list_id(s));

    /*
     * PrimaryInit, as an sExecBlock: its length, revision 2, sCPU68020,
     * the offset to the code, the code. The code ends with the count of
     * video sResources and the list id.
     */
    rb_align(r);
    pinit = rb_pos(r);
    rb_u32(r, sizeof(lemufb_pinit) + 12);
    rb_u8(r, 2);
    rb_u8(r, 2);
    rb_u16(r, 0);
    rb_u32(r, 4);
    g_byte_array_append(r->b, lemufb_pinit, sizeof(lemufb_pinit));
    stw_be_p(r->b->data + rb_pos(r) - 4, s->num_res);
    stw_be_p(r->b->data + rb_pos(r) - 2, lfb_list_id(s));

    board_name = rb_board_name(r, s);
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
    rb_u32(r, lfb_minor_base(s));
    minor_len = rb_pos(r);
    rb_u32(r, s->addr24 ? MIN(s->vram_size, LFB_24BIT_MAX) : s->vram_size);

    drvr_dir = rb_pos(r);
    rb_ofs(r, 2, drvr);             /* sMacOS68020 */
    rb_end(r);

    /* A video sResource for each resolution, its modes for each depth */
    for (m = 0; m < s->num_res; m++) {
        LfbRes *res = &s->res[m];
        /*
         * Room for all depths where the size can change (a window mode,
         * or any mode with resize=on, see LFB_INPLACE): the layout stays
         */
        uint32_t nd = res->win || s->resize ? LFB_NUM_DEPTHS
                                             : res->num_depths;

        for (i = 0; i < nd; i++) {
            vp[i] = rb_pos(r);
            rb_u32(r, LFB_VPBLOCK_SIZE + 4); /* block length */
            lfb_vpblock(b, res, i);
            g_byte_array_append(r->b, b, sizeof(b));
        }
        for (i = 0; i < nd; i++) {
            modes[i] = rb_pos(r);
            rb_ofs(r, 1, vp[i]);    /* mVidParams */
            rb_dat(r, 3, 1);        /* mPageCnt */
            rb_dat(r, 4, lfb_bpp[i] > 8 ? 2 : 0); /* mDevType: direct, clut */
            rb_end(r);
        }
        video[res->id - LFB_VIDEO_SRSRC] = rb_pos(r);
        rb_ofs(r, 1, video_type);   /* sRsrcType */
        rb_ofs(r, 2, video_name);   /* sRsrcName */
        rb_ofs(r, 4, drvr_dir);     /* sRsrcDrvrDir */
        rb_dat(r, 7, 6);            /* sRsrcFlags: fOpenAtStart, f32BitMode */
        rb_dat(r, 8, 1);            /* sRsrcHWDevId */
        rb_ofs(r, 10, minor_base);  /* minorBaseOS */
        rb_ofs(r, 11, minor_len);   /* minorLength */
        for (i = 0; i < res->num_depths; i++) {
            rb_ofs(r, LFB_FIRST_MODE + i, modes[i]);
        }
        rb_end(r);
        for (i = res->num_depths; i < nd; i++) {
            rb_u32(r, 0);
        }
    }

    vendor_info = rb_pos(r);
    rb_ofs(r, 1, vendor);           /* vendorId */
    rb_ofs(r, 3, rev);              /* revLevel */
    rb_ofs(r, 4, part);             /* partNum */
    rb_end(r);

    board = rb_pos(r);
    rb_ofs(r, 1, board_type);       /* sRsrcType */
    rb_ofs(r, 2, board_name);       /* sRsrcName */
    rb_dat(r, 32, LFB_BOARD_ID);    /* boardId */
    rb_ofs(r, 34, pinit);           /* primaryInit */
    rb_ofs(r, 36, vendor_info);     /* vendorInfo */
    rb_end(r);

    /* The sResource directory, in order of id */
    dir = rb_pos(r);
    rb_ofs(r, 1, board);
    for (id = 0; id < s->num_res; id++) {
        rb_ofs(r, LFB_VIDEO_SRSRC + id, video[id]);
    }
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

/*
 * window: the size the screen should have, "WxH". Setting it does what a
 * host window of that size does: for scripts and tests without a window.
 */
static char *lfb_get_window(Object *obj, Error **errp)
{
    NubusLemuFbState *s = NUBUS_LEMUFB(obj);

    return g_strdup_printf("%ux%u", s->req_w, s->req_h);
}

static void lfb_set_window(Object *obj, const char *str, Error **errp)
{
    NubusLemuFbState *s = NUBUS_LEMUFB(obj);
    QemuUIInfo info = { 0 };
    char end;

    if (sscanf(str, "%ux%u%c", &info.width, &info.height, &end) != 2 ||
        !info.width || !info.height) {
        error_setg(errp, "nubus-lemufb: window: '%s' is not WxH", str);
        return;
    }
    lfb_ui_info(s, 0, &info);
}

/* Depths whose screen fits the VRAM and QuickDraw's row limit */
static int lfb_res_depths(NubusLemuFbState *s, uint32_t w, uint32_t h)
{
    int i;

    for (i = 0; i < LFB_NUM_DEPTHS; i++) {
        /* QuickDraw also reads the long after the last row */
        if (s->addr24 &&
            (i == LFB_24BIT_DEPTHS ||
             (uint64_t)lfb_res_rowbytes(w, i) * h + 4 > LFB_24BIT_MAX)) {
            break;
        }
        if (lfb_res_rowbytes(w, i) >= 0x4000 ||
            (uint64_t)lfb_res_rowbytes(w, i) * h + LFB_VRAM_SPARE >
            LFB_VRAM_MAX) {
            break;
        }
    }
    return i;
}

/* Add a resolution, unless it is in the list; it gets the next sResource */
static bool lfb_add_res(NubusLemuFbState *s, uint32_t w, uint32_t h,
                        Error **errp)
{
    uint32_t i;

    if (w < 64 || h < 64 || w > 4096 || h > 4096 || (w & 7)) {
        error_setg(errp, "nubus-lemufb: width and height must be 64 to 4096,"
                   " the width a multiple of 8, not %ux%u", w, h);
        return false;
    }
    if (lfb_res_depths(s, w, h) < 4) {
        error_setg(errp, "nubus-lemufb: %ux%u is too large", w, h);
        return false;
    }
    for (i = 0; i < s->num_res; i++) {
        if (s->res[i].w == w && s->res[i].h == h) {
            return true;
        }
    }
    if (s->num_res == LFB_MAX_RES) {
        error_setg(errp, "nubus-lemufb: at most %d resolutions", LFB_MAX_RES);
        return false;
    }
    s->res[s->num_res] = (LfbRes) {
        .w = w, .h = h, .num_depths = lfb_res_depths(s, w, h),
        .id = LFB_VIDEO_SRSRC + s->num_res,
    };
    s->num_res++;
    return true;
}

/* By width, then height: a long list is easier to read so */
static int lfb_res_cmp(const void *a, const void *b)
{
    const LfbRes *ra = a, *rb = b;

    return ra->w != rb->w ? (int)ra->w - (int)rb->w :
                            (int)ra->h - (int)rb->h;
}

/*
 * The resolutions: the start size first (sResource 128), then the list in
 * modes ("WxH:WxH...", empty for none) or the standard one. Sorted, the
 * narrowest first, as Monitors shows them.
 */
static bool lfb_make_res_list(NubusLemuFbState *s, Error **errp)
{
    uint32_t i, w, h;
    char end;

    s->num_res = 0;
    if (!lfb_add_res(s, s->width, s->height, errp)) {
        return false;
    }
    if (s->modes) {
        g_auto(GStrv) list = g_strsplit_set(s->modes, ":,", -1);

        for (i = 0; list[i]; i++) {
            g_strstrip(list[i]);
            if (!*list[i]) {
                continue;
            }
            if (sscanf(list[i], "%ux%u%c", &w, &h, &end) != 2) {
                error_setg(errp, "nubus-lemufb: modes: '%s' is not WxH",
                           list[i]);
                return false;
            }
            if (!lfb_add_res(s, w, h, errp)) {
                return false;
            }
        }
    }
    s->num_list_id = s->num_res;
    if (!s->modes) {
        for (i = 0; i < ARRAY_SIZE(lfb_std_res); i++) {
            w = lfb_std_res[i].w;
            h = lfb_std_res[i].h;
            if (lfb_res_depths(s, w, h) >= 4 && !lfb_add_res(s, w, h, errp)) {
                return false;
            }
            if (i == LFB_STD_LIST_ID - 1) {
                s->num_list_id = s->num_res;
            }
        }
    }
    qsort(s->res, s->num_res, sizeof(s->res[0]), lfb_res_cmp);

    /* The window modes, last, at the start size until the window changes */
    s->offer = -1;
    for (i = 0; s->resize && i < 2; i++) {
        if (s->num_res == LFB_MAX_RES) {
            error_setg(errp, "nubus-lemufb: at most %d resolutions with resize",
                       LFB_MAX_RES - 2);
            return false;
        }
        s->win[i] = s->num_res;
        s->res[s->num_res] = (LfbRes) {
            .w = s->width, .h = s->height,
            .num_depths = lfb_res_depths(s, s->width, s->height),
            .id = LFB_VIDEO_SRSRC + s->num_res, .win = true,
        };
        s->num_res++;
    }
    return true;
}

/* The ROM again, after a window mode changed its size: same layout */
static void lfb_update_rom(NubusLemuFbState *s)
{
    GByteArray *rom = lfb_make_rom(s);
    uint64_t size = memory_region_size(&s->rom);

    assert(rom->len == s->rom_len);
    memcpy((uint8_t *)memory_region_get_ram_ptr(&s->rom) + size - rom->len,
           rom->data, rom->len);
    g_byte_array_free(rom, true);
}

/* QEMU: the host window has this size now */
static void lfb_ui_info(void *opaque, uint32_t head, QemuUIInfo *info)
{
    NubusLemuFbState *s = opaque;
    uint32_t w = info->width & ~7, h = info->height;

    if (!info->width || !info->height) {
        return;
    }
    w = MIN(MAX(w, LFB_MIN_W), LFB_MAX_WH);
    h = MIN(MAX(h, LFB_MIN_H), LFB_MAX_WH);
    trace_nubus_lemufb_ui_info(info->width, info->height, w, h);
    if (w == s->req_w && h == s->req_h) {
        return;
    }
    s->req_w = w;
    s->req_h = h;
    s->req_seq++;
}

/*
 * The guest's program asks: LemuResizeRec seq, mode, depth (32 bits each),
 * width, height (16 bits). mode 0: the screen has the size it should.
 * Else the window mode not in use has that size now: switch to it.
 */
static int32_t lfb_resize_status(NubusLemuFbState *s, uint32_t p)
{
    uint32_t w = s->req_w, h = s->req_h;
    LfbRes *r;
    int t;

    if (!s->resize) {
        return statusErr;
    }
    /*
     * The depth stays: a window too large for it gets the largest screen
     * of its shape that fits, and the host window follows the screen.
     */
    while (w && lfb_res_depths(s, w, h) <= s->depth && w > LFB_MIN_W) {
        w -= 8;
        h = MAX(s->req_h * w / s->req_w, LFB_MIN_H);
    }
    lfb_wr(s, p, s->req_seq, 4);
    lfb_wr(s, p + 4, 0, 4);
    lfb_wr(s, p + 8, 0, 4);
    lfb_wr(s, p + 12, w, 2);
    lfb_wr(s, p + 14, h, 2);
    if (!w || (lfb_cur(s)->w == w && lfb_cur(s)->h == h)) {
        return noErr;
    }
    /* The Display Manager did not take it: wait for another size */
    if (s->offer_seq == s->req_seq && s->offer_tries >= LFB_RESIZE_TRIES) {
        return noErr;
    }
    if (s->offer_seq != s->req_seq) {
        s->offer_seq = s->req_seq;
        s->offer_tries = 0;
    }
    s->offer_tries++;
    t = s->cur == s->win[0] ? s->win[1] : s->win[0];
    r = &s->res[t];
    r->w = w;
    r->h = h;
    r->num_depths = lfb_res_depths(s, w, h);
    s->offer = t;
    lfb_update_rom(s);
    lfb_wr(s, p + 4, r->id, 4);
    lfb_wr(s, p + 8, LFB_FIRST_MODE + s->depth, 4);
    trace_nubus_lemufb_resize(r->id, w, h, s->depth);
    return noErr;
}

/*
 * The size the screen should have without the Display Manager: the
 * window's, made to fit the depth in use. @set: the mode in use takes it
 * (LFB_INPLACE), with the depths that fit. 0 without resize=on.
 */
static uint32_t lfb_inplace(NubusLemuFbState *s, bool set)
{
    LfbRes *r = lfb_cur(s);
    uint32_t w = s->req_w, h = s->req_h;
    int need = s->depth + 1;

    if (!s->resize || !w || !h) {
        return 0;
    }
    while (lfb_res_depths(s, w, h) < need && w > LFB_MIN_W) {
        w -= 8;
        h = MAX(s->req_h * w / s->req_w, LFB_MIN_H);
    }
    if (lfb_res_depths(s, w, h) < need) {
        return 0;
    }
    if (set && (w != r->w || h != r->h)) {
        r->w = w;
        r->h = h;
        r->num_depths = lfb_res_depths(s, w, h);
        lfb_update_rom(s);
        trace_nubus_lemufb_inplace(r->id, w, h, s->depth);
    }
    return w << 16 | h;
}

static void lfb_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    NubusLemuFbState *s = NUBUS_LEMUFB(dev);
    NubusDevice *nd = NUBUS_DEVICE(dev);
    GByteArray *rom;
    uint32_t rom_size, vram = 0;
    uint32_t i;

    if (!lfb_make_res_list(s, errp)) {
        return;
    }
    for (i = 0; i < s->num_res; i++) {
        s->res[i].orig_w = s->res[i].w;
        s->res[i].orig_h = s->res[i].h;
    }
    /* VRAM for the largest screen at its deepest */
    for (i = 0; i < s->num_res; i++) {
        LfbRes *r = &s->res[i];

        vram = MAX(vram, lfb_res_rowbytes(r->w, r->num_depths - 1) * r->h);
        if (r->id == LFB_VIDEO_SRSRC) {
            s->cur = i;
        }
    }
    s->vram_size = ROUND_UP(vram, 64 * KiB) + LFB_VRAM_SPARE;
    if (s->resize) {
        s->vram_size = LFB_VRAM_MAX;    /* any window that fits */
    }
    s->default_mode = LFB_VIDEO_SRSRC;
    s->pref = LFB_VIDEO_SRSRC;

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
    if (s->addr24) {
        memory_region_init_alias(&s->vram24, OBJECT(dev),
                                 "nubus-lemufb-vram24", &s->vram, 0,
                                 MIN(s->vram_size, LFB_24BIT_MAX));
        memory_region_add_subregion_overlap(&nd->slot_mem, lfb_minor_base(s),
                                            &s->vram24, 1);
    }

    memory_region_init_io(&s->regs, OBJECT(dev), &lfb_regs_ops, s,
                          "nubus-lemufb-regs", 0x1000);
    memory_region_add_subregion(&nd->slot_mem, LFB_REGS_OFS, &s->regs);

    rom = lfb_make_rom(s);
    s->rom_len = rom->len;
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

    s->con = qemu_graphic_console_create(dev, 0, s->resize ?
                                         &lfb_gfx_ops_resize : &lfb_gfx_ops, s);
    qemu_console_resize(s->con, lfb_cur(s)->w, lfb_cur(s)->h);

    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lfb_vbl, s);
    timer_mod(s->vbl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              LFB_VBL_PERIOD_NS);
}

static void lfb_reset(DeviceState *dev)
{
    NubusLemuFbState *s = NUBUS_LEMUFB(dev);

    s->depth = 0;
    s->addr_mask = 0xffffffff;
    s->ier = 0;
    s->isr = 0;
    s->gray = 0;
    lfb_gray_palette(s);
    if (s->rom_len) {
        uint32_t i;

        /* A size changed in place (LFB_INPLACE) */
        for (i = 0; s->resize && i < s->num_res; i++) {
            LfbRes *r = &s->res[i];

            if (!r->win && (r->w != r->orig_w || r->h != r->orig_h)) {
                r->w = r->orig_w;
                r->h = r->orig_h;
                r->num_depths = lfb_res_depths(s, r->w, r->h);
            }
        }
        lfb_update_rom(s);
    }
    if (s->vram_ptr) {
        memset(s->vram_ptr, 0, s->vram_size);
        lfb_invalidate(s);
    }
    lfb_update_irq(s);
}

static int lfb_pre_save(void *opaque)
{
    NubusLemuFbState *s = opaque;
    int i;

    for (i = 0; s->resize && i < 2; i++) {
        s->win_w[i] = s->res[s->win[i]].w;
        s->win_h[i] = s->res[s->win[i]].h;
    }
    s->cur_w = lfb_cur(s)->w;
    s->cur_h = lfb_cur(s)->h;
    return 0;
}

static int lfb_post_load(void *opaque, int version_id)
{
    NubusLemuFbState *s = opaque;
    int i;

    for (i = 0; s->resize && i < 2 && s->win_w[i]; i++) {
        LfbRes *r = &s->res[s->win[i]];

        if ((s->win_w[i] & 7) || !s->win_h[i] ||
            s->win_w[i] > LFB_MAX_WH || s->win_h[i] > LFB_MAX_WH ||
            !lfb_res_depths(s, s->win_w[i], s->win_h[i])) {
            return -EINVAL;
        }
        r->w = s->win_w[i];
        r->h = s->win_h[i];
        r->num_depths = lfb_res_depths(s, r->w, r->h);
    }
    if (s->cur >= s->num_res) {
        return -EINVAL;
    }
    if (s->resize && s->cur_w && !lfb_cur(s)->win) {
        /* a size changed in place, with the depths that fit it */
        if ((s->cur_w & 7) || !s->cur_h || s->cur_w > LFB_MAX_WH ||
            s->cur_h > LFB_MAX_WH) {
            return -EINVAL;
        }
        lfb_cur(s)->w = s->cur_w;
        lfb_cur(s)->h = s->cur_h;
        lfb_cur(s)->num_depths = lfb_res_depths(s, s->cur_w, s->cur_h);
    }
    if (s->resize && s->offer >= s->num_res) {
        s->offer = -1;
    }
    lfb_update_rom(s);
    if (s->depth >= lfb_cur(s)->num_depths) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_lfb = {
    .name = "nubus-lemufb",
    .version_id = 4,
    .minimum_version_id = 1,
    .pre_save = lfb_pre_save,
    .post_load = lfb_post_load,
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
        VMSTATE_UINT32_V(cur, NubusLemuFbState, 2),
        VMSTATE_UINT8_V(pref, NubusLemuFbState, 2),
        VMSTATE_UINT32_V(req_w, NubusLemuFbState, 3),
        VMSTATE_UINT32_V(req_h, NubusLemuFbState, 3),
        VMSTATE_UINT32_V(req_seq, NubusLemuFbState, 3),
        VMSTATE_INT32_V(offer, NubusLemuFbState, 3),
        VMSTATE_UINT16_ARRAY_V(win_w, NubusLemuFbState, 2, 3),
        VMSTATE_UINT16_ARRAY_V(win_h, NubusLemuFbState, 2, 3),
        VMSTATE_UINT16_V(cur_w, NubusLemuFbState, 4),
        VMSTATE_UINT16_V(cur_h, NubusLemuFbState, 4),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lfb_properties[] = {
    DEFINE_PROP_UINT32("width", NubusLemuFbState, width, 1600),
    DEFINE_PROP_UINT32("height", NubusLemuFbState, height, 1200),
    DEFINE_PROP_STRING("modes", NubusLemuFbState, modes),
    DEFINE_PROP_BOOL("resize", NubusLemuFbState, resize, false),
    /* the screen at $FsS00000, for Macs that draw in 24-bit mode */
    DEFINE_PROP_BOOL("addr24", NubusLemuFbState, addr24, false),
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
    object_class_property_add_str(klass, "window", lfb_get_window,
                                  lfb_set_window);
    object_class_property_set_description(klass, "window",
        "with resize=on: the size of the host window, WxH");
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
