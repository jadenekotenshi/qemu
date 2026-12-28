/*
 * SGI Newport graphics: what the parts of the device share.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr.  The licence notice is in
 * sgi_newport.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 */

#ifndef HW_DISPLAY_SGI_NEWPORT_INT_H
#define HW_DISPLAY_SGI_NEWPORT_INT_H

#define NEWPORT_FB_STRIDE   2048    /* words */
#define NEWPORT_FB_WIDTH    1344    /* the columns the REX3 can draw in */
#define NEWPORT_FB_HEIGHT   1024
#define NEWPORT_FB_WORDS    (NEWPORT_FB_STRIDE * NEWPORT_FB_HEIGHT)

/* REX3 registers. Offset bit 11 (GO) starts a primitive after the access. */
#define REX3_WINDOW         0x2000
#define REX3_GO             0x0800

#define REX3_DRAWMODE1      0x0000
#define REX3_DRAWMODE0      0x0004
#define REX3_LSMODE         0x0008
#define REX3_LSPATTERN      0x000c
#define REX3_LSPATSAVE      0x0010
#define REX3_ZPATTERN       0x0014
#define REX3_COLORBACK      0x0018
#define REX3_COLORVRAM      0x001c
#define REX3_ALPHAREF       0x0020
#define REX3_STALL0         0x0024
#define REX3_SMASK0X        0x0028
#define REX3_SMASK0Y        0x002c
#define REX3_SETUP          0x0030
#define REX3_STEPZ          0x0034
#define REX3_LSRESTORE      0x0038
#define REX3_LSSAVE         0x003c
#define REX3_XSTART         0x0100
#define REX3_YSTART         0x0104
#define REX3_XEND           0x0108
#define REX3_YEND           0x010c
#define REX3_XSAVE          0x0110
#define REX3_XYMOVE         0x0114
#define REX3_BRESD          0x0118
#define REX3_BRESS1         0x011c
#define REX3_BRESOCTINC1    0x0120
#define REX3_BRESRNDINC2    0x0124
#define REX3_BRESE1         0x0128
#define REX3_BRESS2         0x012c
#define REX3_AWEIGHT0       0x0130
#define REX3_AWEIGHT1       0x0134
#define REX3_XSTARTF        0x0138
#define REX3_YSTARTF        0x013c
#define REX3_XENDF          0x0140
#define REX3_YENDF          0x0144
#define REX3_XSTARTI        0x0148
#define REX3_XENDF1         0x014c
#define REX3_XYSTARTI       0x0150
#define REX3_XYENDI         0x0154
#define REX3_XSTARTENDI     0x0158
#define REX3_COLORRED       0x0200
#define REX3_COLORALPHA     0x0204
#define REX3_COLORGRN       0x0208
#define REX3_COLORBLUE      0x020c
#define REX3_SLOPERED       0x0210
#define REX3_SLOPEALPHA     0x0214
#define REX3_SLOPEGRN       0x0218
#define REX3_SLOPEBLUE      0x021c
#define REX3_WRMASK         0x0220
#define REX3_COLORI         0x0224
#define REX3_COLORX         0x0228
#define REX3_SLOPERED1      0x022c
#define REX3_HOSTRW0        0x0230
#define REX3_HOSTRW1        0x0234
#define REX3_DCBMODE        0x0238
#define REX3_DCBDATA0       0x0240
#define REX3_DCBDATA1       0x0244
#define REX3_SMASK1X        0x1300
#define REX3_SMASK1Y        0x1304
#define REX3_SMASK2X        0x1308
#define REX3_SMASK2Y        0x130c
#define REX3_SMASK3X        0x1310
#define REX3_SMASK3Y        0x1314
#define REX3_SMASK4X        0x1318
#define REX3_SMASK4Y        0x131c
#define REX3_TOPSCAN        0x1320
#define REX3_XYWIN          0x1324
#define REX3_CLIPMODE       0x1328
#define REX3_STALL1         0x132c
#define REX3_CONFIG         0x1330
#define REX3_STATUS         0x1338
#define REX3_USER_STATUS    0x133c
#define REX3_DCBRESET       0x1340

#define STATUS_VERSION      3
#define STATUS_GFXBUSY      BIT(3)
#define STATUS_BACKBUSY     BIT(4)
#define STATUS_VRINT        BIT(5)
#define STATUS_GFIFO_INT    BIT(19)

/* DRAWMODE0, DRAWMODE1 and CLIPMODE, without the bits that don't matter */
typedef struct Rex3Mode {
    uint8_t opcode;
    uint8_t adrmode;
    bool colorhost;
    bool alphahost;
    bool stoponx;
    bool stopony;
    bool skipfirst;
    bool skiplast;
    bool enzpattern;
    bool enlspattern;
    bool lsadvlast;
    bool length32;
    bool zpopaque;
    bool lsopaque;
    bool shade;
    bool lronly;
    bool xyoffset;
    bool ciclamp;
    bool endptfilter;
    bool ystride;

    uint8_t planes;
    uint8_t depth;
    bool dblsrc;
    bool yflip;
    bool rwpacked;
    uint8_t hostdepth;
    bool rwdouble;
    bool swapendian;
    uint8_t compare;
    bool rgb;
    bool dither;
    bool fastclear;
    bool blend;
    uint8_t sfactor;
    uint8_t dfactor;
    bool backblend;
    bool blendalpha;
    uint8_t logicop;

    uint8_t ensmask;
    bool cidtest;
    uint8_t cid_mask;
} Rex3Mode;

/*
 * The raster engine. Coordinates are 21.11 fixed point, colours are kept
 * as the registers hold them. All fields up to the frame buffers are plain
 * data, so two engines can be compared with memcmp().
 */
typedef struct NewportRex3 {
    uint32_t drawmode0;
    uint32_t drawmode1;
    uint32_t lsmode;
    uint32_t lspattern;
    uint32_t lspatsave;
    uint32_t lssave;
    uint32_t lsrestore;
    uint32_t zpattern;
    uint32_t colorback;
    uint32_t colorvram;
    uint32_t alpharef;
    uint32_t stepz;
    uint32_t stall0;
    uint32_t stall1;
    uint32_t smaskx[5];
    uint32_t smasky[5];

    int32_t xstart;
    int32_t ystart;
    int32_t xend;
    int32_t yend;
    int32_t xsave;
    uint32_t xymove;
    uint32_t bresd;
    uint32_t bress1;
    uint32_t bresoctinc1;
    uint32_t bresrndinc2;
    uint32_t brese1;
    uint32_t bress2;
    uint32_t aweight0;
    uint32_t aweight1;

    uint32_t colorred;
    uint32_t coloralpha;
    uint32_t colorgrn;
    uint32_t colorblue;
    uint32_t colorx;
    int32_t slopered;
    int32_t slopealpha;
    int32_t slopegrn;
    int32_t slopeblue;
    uint32_t wrmask;

    uint32_t topscan;
    uint32_t xywin;
    uint32_t clipmode;

    /* not registers: where the patterns and the host port are */
    uint32_t pat_bit;
    uint32_t zpat_bit;
    uint32_t hostcnt;           /* pixels left in host_shifter */
    uint32_t host_used;         /* this GO has taken or sent a host word */
    uint32_t pad;
    uint64_t hostrw;
    uint64_t host_shifter;

    /*
     * The frame buffers: the colour planes (0x00BBGGRR at 24 bits), and the
     * overlay, pop-up and window ID planes.
     */
    uint32_t *rgb;
    uint32_t *aux;
    uint8_t *dirty;             /* one byte for each line */
    bool generic_only;          /* don't take the fast paths */

    /* DRAWMODE0, DRAWMODE1 and CLIPMODE decoded, and what they were then */
    Rex3Mode mode;
    uint32_t mode_key[3];
    bool mode_valid;
} NewportRex3;

#define NEWPORT_REX3_REGS_SIZE  offsetof(NewportRex3, rgb)

/* Pixels of 4 bits (1-2-1 BGR), 8 bits (2-3-3) and 12 bits (4-4-4) */
static inline uint32_t newport_expand4(uint32_t v)
{
    return (v & 8 ? 0xff0000 : 0) | ((v >> 1) & 3) * 0x5500 |
           (v & 1 ? 0xff : 0);
}

static inline uint32_t newport_expand8(uint32_t v)
{
    uint32_t r = v & 7, g = (v >> 3) & 7, b = (v >> 6) & 3;

    return b * 0x55 << 16 | (g << 5 | g << 2 | g >> 1) << 8 |
           (r << 5 | r << 2 | r >> 1);
}

static inline uint32_t newport_expand12(uint32_t v)
{
    return ((v >> 8) & 0xf) * 0x110000 | ((v >> 4) & 0xf) * 0x1100 |
           (v & 0xf) * 0x11;
}

void newport_rex3_reset(NewportRex3 *s);
/* reg: a register offset without the GO bit */
void newport_rex3_write(NewportRex3 *s, uint32_t reg, uint32_t val);
void newport_rex3_write_hostrw64(NewportRex3 *s, uint64_t val);
uint32_t newport_rex3_read(NewportRex3 *s, uint32_t reg);
/* start a primitive, as an access to @reg with the GO bit does */
void newport_rex3_go(NewportRex3 *s, uint32_t reg);

/* VC2: timing, cursor and display IDs, all from tables in its RAM */
#define VC2_RAM_WORDS       32768

#define VC2_VIDEO_ENTRY_PTR     0x00
#define VC2_CURSOR_ENTRY_PTR    0x01
#define VC2_CURSOR_X            0x02
#define VC2_CURSOR_Y            0x03
#define VC2_CURRENT_CURSOR_X    0x04
#define VC2_DID_ENTRY_PTR       0x05
#define VC2_SCANLINE_LEN        0x06
#define VC2_RAM_ADDR            0x07
#define VC2_WORKING_CURSOR_Y    0x0d
#define VC2_DISPLAY_CONTROL     0x10
#define VC2_CONFIG              0x1f

#define VC2_CTRL_VINTR_EN       BIT(0)
#define VC2_CTRL_DISPLAY_EN     BIT(1)      /* "blackout", active low */
#define VC2_CTRL_TIMING_EN      BIT(2)
#define VC2_CTRL_DID_EN         BIT(3)
#define VC2_CTRL_CURSOR_EN      BIT(7)
#define VC2_CTRL_CURSOR_64      BIT(9)

typedef struct NewportVC2 {
    uint8_t index;
    uint16_t regs[32];
    uint16_t ram[VC2_RAM_WORDS];
} NewportVC2;

typedef struct NewportXMAP9 {
    uint8_t config;
    uint8_t cursor_cmap;
    uint8_t popup_cmap;
    uint8_t mode_addr;
    uint32_t mode[32];
} NewportXMAP9;

#define CMAP_ENTRIES        8192

typedef struct NewportCMAP {
    uint8_t addr_lo;
    uint8_t addr_hi;
    uint8_t rgb_counter;
    uint8_t red;
    uint8_t green;
    uint8_t command;
    uint8_t revision;
    uint32_t palette[CMAP_ENTRIES];         /* 0x00BBGGRR */
} NewportCMAP;

typedef struct NewportBt445 {
    uint8_t addr;
    uint8_t rgb_counter;
    uint8_t read_enable;
    uint8_t blink_enable;
    uint8_t cmd0;
    uint8_t rgb_ctrl[0x28];
    uint8_t setup[0x10];
    uint8_t palette[256 * 3];               /* R, G, B: the gamma ramps */
    uint8_t overlay[16 * 3];
    uint8_t cursor[4 * 3];
} NewportBt445;

/* What the VC2's video timing table adds up to */
typedef struct NewportTiming {
    uint32_t h_total;
    uint32_t v_total;
    uint32_t visible_lines;
    uint32_t fields;
} NewportTiming;

/* The back end: everything behind the display control bus */
typedef struct NewportDisplay {
    uint32_t dcbmode;
    uint32_t dcbdata;
    NewportVC2 vc2;
    NewportXMAP9 xmap[2];
    NewportCMAP cmap[2];
    NewportBt445 dac;

    /*
     * The picture's size and the display ID of each pixel, from the VC2's
     * tables. They keep their values while the display is off.
     */
    int width;
    int height;
    int cursor_x_adjust;
    uint8_t *did;

    /* The rest is derived from the above. */
    bool timing_changed;        /* for the vertical retrace timer */
    bool tables_changed;
    bool colors_changed;
    bool cursor_changed;
    bool all_changed;
    bool on;                    /* the picture is not switched off */
    uint32_t topscan;           /* as of the last picture */
    int cursor_y0;              /* lines of the cursor in the picture */
    int cursor_y1;
    /* 0x00RRGGBB, gamma corrected */
    uint32_t lut_cmap[CMAP_ENTRIES];
    uint32_t lut_rgb4[16];
    uint32_t lut_rgb8[256];
    uint32_t lut_rgb12[4096];
    uint32_t lut_red[256];
    uint32_t lut_green[256];
    uint32_t lut_blue[256];
} NewportDisplay;

/* @d->did must point to NEWPORT_FB_WORDS bytes */
void newport_display_reset(NewportDisplay *d);
/* The XMAP9's mode for a pixel of the screen */
uint32_t newport_display_mode(const NewportDisplay *d, int x, int y);
/* the next picture is made from scratch (after a reset or a migration) */
void newport_display_invalidate(NewportDisplay *d);

void newport_dcb_reset(NewportDisplay *d);
/* DCB accesses; @backbusy is set for one that leaves the bus busy */
void newport_dcb_write(NewportDisplay *d, uint32_t val, bool *backbusy);
uint32_t newport_dcb_read(NewportDisplay *d, bool *backbusy);

/* The VC2 takes over the cursor's Y position at the vertical retrace */
void newport_display_retrace(NewportDisplay *d);
bool newport_display_timing(const NewportDisplay *d, NewportTiming *t);
uint64_t newport_display_pixel_clock(const NewportDisplay *d);

/*
 * Bring the derived state up to date and set @lines (NEWPORT_FB_HEIGHT of
 * them) for the screen lines that must be drawn again. @fb_dirty has the
 * frame buffer lines that changed, and is cleared. The size of the picture
 * may change.
 */
void newport_display_update(NewportDisplay *d, uint32_t topscan,
                            uint8_t *fb_dirty, uint8_t *lines);
/* Compose screen line @y as 0x00RRGGBB */
void newport_display_line(const NewportDisplay *d, const uint32_t *rgb,
                          const uint32_t *aux, int y, uint32_t *out);
/*
 * The cursor's top left corner. With @live, where the guest wants it, else
 * where the VC2 draws it until the next retrace.
 */
void newport_display_cursor(const NewportDisplay *d, bool live,
                            int *x, int *y, int *size);

#endif
