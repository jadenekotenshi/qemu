/*
 * QEMU Sun FFB (Creator, Creator3D) UPA framebuffer
 *
 * A 24 bit UPA graphics card: the Brooktree "Pacifica 2" DAC (window
 * lookup tables, colour tables, 64x64 cursor), the FBC rendering engine and
 * one buffer of 2048x2048 32 bit pixels (X, blue, green, red) seen through
 * the dumb (direct) and smart (through the pixel processor) frame buffer
 * views, with the card's FCode PROM at the start of its UPA space.
 *
 * Only what the OpenBoot console (drawn by the FCode), the NetBSD, OpenBSD
 * and Linux consoles, Solaris's driver and X server and Sun's OpenGL
 * (its Creator pipeline) use is modelled: the FBC fills and inverts
 * rectangles (also through the area pattern and with FASTFILL), scrolls
 * (VSCROLL, done as a general copy), draws lines, dots, polygons and glyphs
 * (the FONT register), blends through the smart 32 bit view with alpha, and
 * draws Gouraud shaded triangles (strips and fans) and lines (DDLINE) with
 * a Z test into the three buffers of a Creator3D: A and B (colour, double
 * buffered) and C (28 bits of Z and 4 of Y). AALINE and AADOT apply
 * subpixel coverage. The 3D primitives support depth cueing and FFB2+'s
 * stencil test and operations on buffer C's Y bits. Line patterns are not
 * modelled.
 * Triangles support additive blending with source-alpha factors.
 * A pixel's window ID (the X byte, buffer B's when the FBC's window mode is
 * separate) picks the active window lookup table entry: true
 * colour, or pseudo colour through one of the four colour tables from one
 * of the bytes, and the buffer shown, A or B. At reset every entry is true
 * colour from buffer A. With window mode separate buffer A's X byte is a
 * pixel of the overlay, shown over that where one of four more lookups,
 * picked by the top bits of the window ID, says so. Not modelled: an
 * overlay in window modes separate 4 and combined (so none at high
 * resolution).
 *
 * The board is a Creator3D Series 3 (501-4788: FFB2+, three 3D-RAM buffers
 * of 5 MB sized for 1280x1024). Its video modes are the ones Sun lists for
 * it: the standard ones up to 1280x1024 keep buffers A, B and C (double
 * buffering and Z), the high resolution ones above 1280x1024 (to 1920x1200
 * at 75 Hz) join A and B into one buffer and leave C out (the FBC's FBCFG0
 * resolution field 3; single buffered, no Z): there a write to buffer B goes
 * to A, the Z buffer is neither tested nor written, window IDs are written
 * through the X plane mask alone (not the WID plane mask) and the window
 * lookup's buffer B bit shows A. The hires-3d property lets the emulated
 * board use the standard-resolution FBC buffer layout with these timings.
 * The start mode (properties width, height
 * and refresh) is set up at reset as the card's PROM sets it: the DAC's PLL,
 * pixel format, user control and timing generator, and FBCFG0; the FCode
 * gives the size and refresh as the node's width, height and v_freq. The
 * size shown then follows the timing generator, as on the card: (HBS - HBE)
 * times the pixels per clock of the pixel format (2, or 4 with 8/2:1), by
 * VBS - VBE, so a driver that sets a mode (Solaris's ffbconfig, NetBSD's ffb
 * from EDID) resizes the screen. Stereo and interlaced modes are not
 * modelled.
 *
 * The vertical retrace interrupt: kernel register 0x900's bit 3 enables
 * it, a retrace sets bit 2 (cleared by writing it 1), each frame at the
 * mode's refresh on the virtual clock; while both are set the card's
 * interrupt line is up (on sun4u the Sabre's graphics ino 0x33).
 *
 * The register layout is the one the open drivers use: NetBSD's ffbreg.h,
 * OpenBSD's creatorreg.h, Linux's ffb.c and XFree86's sunffb.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/datadir.h"
#include "qemu/bitops.h"
#include "qemu/bitmap.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_SUN_FFB "sun-ffb"
OBJECT_DECLARE_SIMPLE_TYPE(FFBState, SUN_FFB)

#define FFB_ROM_FILE        "QEMU,ffb.bin"

/* The card's UPA space: offsets of its parts */
#define FFB_SLOT_SIZE       0x10000000ULL
#define FFB_PROM            0x00000000
#define FFB_PROM_SIZE       0x00200000
#define FFB_EXP             0x00200000      /* board strapping bits */
#define FFB_DAC             0x00400000
#define FFB_FBC             0x00600000      /* user registers */
#define FFB_KREG            0x00610000      /* kernel registers */
#define FFB_REGS_SIZE       0x2000
#define FFB_DFB8            0x01000000      /* dfb8r, g, b, x */
#define FFB_DFB24           0x02000000
#define FFB_DFB32           0x03000000
#define FFB_SFB8            0x04000000      /* sfb8r, g, b, x */
#define FFB_SFB32           0x05000000
#define FFB_SFB64           0x06000000
#define FFB_SFB64_SIZE      0x02000000
#define FFB_VIEW_SIZE       0x01000000
#define FFB_LANE_SIZE       0x00400000      /* one byte lane of an 8 bit view */

/* Every view has lines of 2048 pixels; the buffer has 2048 of them */
#define FFB_STRIDE          2048
#define FFB_LINES           2048
#define FFB_VRAM_SIZE       (FFB_STRIDE * FFB_LINES * 4)

/* Pixels, as stored (big endian words, so dfb32 can be plain RAM) */
#define PIX_R(p)            ((p) & 0xff)
#define PIX_G(p)            (((p) >> 8) & 0xff)
#define PIX_B(p)            (((p) >> 16) & 0xff)
#define PIX_X(p)            ((p) >> 24)

/* Strapping: FFB2+ vertical, double buffered, Z buffer (a Creator3D) */
#define FFB_STRAP_CREATOR3D 0x33

/* DAC: indirect registers through an address and a data port, twice */
#define DAC_TYPE            0x0
#define DAC_VALUE           0x4
#define DAC_TYPE2           0x8
#define DAC_VALUE2          0xc

#define DAC_PPLL            0x0000
#define DAC_GPLL            0x0001
#define DAC_PFCTRL          0x1000
#define DAC_UCTRL           0x1001
#define DAC_CLUT            0x2000          /* 4 tables of 256 */
#define DAC_CLUT_END        0x2400
#define DAC_SOVWLUT         0x3100          /* 4 shadow overlay lookups */
#define DAC_WTCTRL          0x3150
#define DAC_TMCTRL          0x3151
#define DAC_TCOLORKEY       0x3152
#define DAC_WAMASK          0x3153
#define DAC_SPWLUT          0x3200          /* 64 shadow window lookups */
#define DAC_AOVWLUT         0x3210          /* 4 active overlay lookups */
#define DAC_APWLUT          0x3240          /* 64 active window lookups */
#define DAC_SANAL           0x5000
#define DAC_DACCTRL         0x5001
#define DAC_TGEN            0x6000          /* to 0x6010, timing */
#define DAC_TIMING_END      0x6011
#define DAC_DID             0x8000
#define DAC_MPDATA          0x8001
#define DAC_MPSENSE         0x8002

/* the JTAG ID of an FFB2+'s FBC, as a 501-4788's PROM has it: revision 3 */
#define FBC_DEVID_FFB2P     0x3241906d
#define DAC_DID_PAC2        0xa236e1ad      /* rev 10, part 0x236e, Brooktree */
#define DAC_UCTRL_MANREV    0x00000300      /* manufacturing revision 3 */
#define DAC_UCTRL_ABLANK    0x02            /* the picture is blanked */
#define DAC_UCTRL_DOUBLE    0x04            /* double buffering */
#define DAC_UCTRL_OVERLAY   0x08
#define DAC_UCTRL_WMODE     0x30
#define DAC_UCTRL_WMODE_S8  0x20            /* window mode separate 8 */
#define DAC_PFC_421         0x02            /* pixel format 4/2:1 */
#define DAC_PFC_821         0x03            /* 8/2:1: high resolution */
#define DAC_PFC_MASK        0x03
#define DAC_WTCTRL_TCMD     0x2
#define DAC_TGEN_VIDE       0x1
#define DAC_TGEN_TGE        0x2

/* The timing generator's registers, after its control (DAC_TGEN) */
#define TG_VBE              1               /* vertical blank end */
#define TG_VBS              2               /* vertical blank start */
#define TG_VSE              3
#define TG_VSS              4               /* vertical sync start */
#define TG_HRE              5
#define TG_HBE              6               /* horizontal blank end */
#define TG_HBS              7               /* horizontal blank start */
#define TG_HSE              8
#define TG_HSS              9               /* horizontal sync start */
#define TG_HCE              10
#define TG_HCS              11
#define TG_TVC              15              /* the counters, read only */
#define TG_THC              16

/* The PLL: 13.5 MHz times M (bits 0-6), divided by D (7-10) and P (11-13) */
#define FFB_PLL_REF         13500000
/* how long a window that is being moved may wait for its colours */
#define FFB_HOLD_NS         (100 * SCALE_MS)
#define FFB_PLL_ENABLE      0x4000

#define WLUT_PTBL(e)        (((e) >> 4) & 3)
#define WLUT_PCS(e)         (((e) >> 12) & 3)
#define WLUT_TRUECOLOR      0x4000
#define WLUT_BUFFER_B       0x8000
#define OVWLUT_TYPE         0x0c00          /* overlay lookups: 0 no overlay */
#define OVWLUT_TRANSPARENT  0x0400          /* the colour key shows through */
#define OVWLUT_OPAQUE       0x0800

/* The cursor's registers, through the second port */
#define DAC_CUR_BITS        0x000           /* 2 planes of 64x64, 0x80 each */
#define DAC_CUR_CTRL        0x100           /* a set bit hides that plane */
#define DAC_CUR_COLOR       0x101           /* colours 1 to 3 */
#define DAC_CUR_POS         0x104
#define CUR_SIZE            64

/* FBC registers (byte offsets) */
#define FBC_ALPHA           0x00c           /* a vertex: colour, depth */
#define FBC_RED             0x010
#define FBC_GREEN           0x014
#define FBC_BLUE            0x018
#define FBC_Z               0x01c
#define FBC_Y               0x020           /* and its position */
#define FBC_X               0x024
#define FBC_RYF             0x030
#define FBC_RXF             0x034
#define FBC_DMYF            0x040
#define FBC_DMXF            0x044
#define FBC_EBY             0x050
#define FBC_EBX             0x054
#define FBC_BY              0x060
#define FBC_BX              0x064
#define FBC_DY              0x068
#define FBC_DX              0x06c
#define FBC_BH              0x070
#define FBC_BW              0x074
#define FBC_PPC             0x200
#define FBC_WID             0x204
#define FBC_FG              0x208
#define FBC_BG              0x20c
#define FBC_CONSTY          0x210
#define FBC_CONSTZ          0x214
#define FBC_DCSS            0x21c
#define FBC_VCLIPMIN        0x220
#define FBC_VCLIPMAX        0x224
#define FBC_AUXCLIP         0x2a0           /* four min/max pairs */
#define FBC_DCSF            0x230
#define FBC_DCSB            0x234
#define FBC_DCZF            0x238
#define FBC_DCZB            0x23c
#define FBC_BLENDC          0x244
#define FBC_BLENDC1         0x248
#define FBC_BLENDC2         0x24c
#define FBC_FBC             0x254
#define FBC_ROP             0x258
#define FBC_CMP             0x25c
#define FBC_MATCHAB         0x260
#define FBC_MATCHC          0x264
#define FBC_MAGNAB          0x268
#define FBC_MAGNC           0x26c
#define FBC_FBCFG0          0x270
#define FBC_PMASK           0x290
#define FBC_XPMASK          0x294
#define FBC_YPMASK          0x298
#define FBC_ZPMASK          0x29c
#define FBC_RAWSTENCILCTL   0x2cc
#define FBC_FBRAMID         0x2fc
#define FBC_DRAWOP          0x300
#define FBC_LPAT            0x30c
#define FBC_FONTXY          0x314
#define FBC_FONTW           0x318
#define FBC_FONTINC         0x31c
#define FBC_FONT            0x320
#define FBC_STENCIL         0x338
#define FBC_DCSS1           0x350          /* three more slopes on FFB2+ */
#define FBC_WIDPMASK        0x35c
#define FBC_DCS2            0x360          /* three more scale bounds */
#define FBC_DCD2            0x370          /* three more Z bounds */
#define FBC_PATTERN         0x380           /* 32 lines of 32 bits */
#define FBC_DEVID           0x800
#define FBC_UCSR            0x900
#define FBC_AFB_FEM         0x1540
#define FBC_NREGS           (FFB_REGS_SIZE / 4)

#define PPC_ACE_MASK        0x0c0000
#define PPC_ACE_ENA         0x0c0000
#define PPC_VCE_MASK        0x003000
#define PPC_VCE_DIS         0x001000
#define PPC_ABE_MASK        0x00c000
#define PPC_ABE_ENA         0x00c000
#define PPC_DCE_MASK        0x030000
#define PPC_DCE_ENA         0x030000
#define PPC_APE_MASK        0x000c00
#define PPC_APE_ENA         0x000c00
#define PPC_TBE_MASK        0x000300
#define PPC_TBE_TRANSPARENT 0x000300
#define PPC_ZS_MASK         0x0000c0
#define PPC_ZS_CONST        0x0000c0
#define PPC_YS_MASK         0x000030
#define PPC_YS_VAR          0x000020
#define PPC_YS_CONST        0x000030
#define PPC_XS_MASK         0x00000c
#define PPC_XS_WID          0x000004
#define PPC_XS_CONST        0x00000c
#define PPC_CS_MASK         0x000003
#define PPC_CS_CONST        0x000003

#define FBCR_WB_MASK        0xe0000000
#define FBCR_WB_A           0x20000000
#define FBCR_WB_B           0x40000000
#define FBCR_WB_C           0x80000000
#define FBCR_RB_SHIFT       14              /* read buffer: 1 A, 2 B, 3 C */
#define FBCR_ZE_SHIFT       10              /* 2 bit enables: 01 off */
#define FBCR_YE_SHIFT       8
#define FBCR_YE_STENCIL     (3u << FBCR_YE_SHIFT)
#define FFB_STENCIL_LOAD    (1u << 19)
#define FBCR_WM_MASK        0x000c0000      /* 10 combined, 11 separate */
#define FBCR_WM_SEPARATE    0x000c0000
#define FBCR_XE_MASK        0x000000c0
#define FBCR_XE_OFF         0x00000040
#define FBCR_XE_WIDPMASK    0x000000c0

#define ROP_EDIT            0x80
#define BLENDC_ALPHA        0x10
#define BLENDC_COVERAGE     0x1b            /* coverage, one minus coverage */

#define DRAWOP_DOT          0x00
#define DRAWOP_AADOT        0x01
#define DRAWOP_BRLINECAP    0x02
#define DRAWOP_BRLINEOPEN   0x03
#define DRAWOP_DDLINE       0x04
#define DRAWOP_AALINE       0x05
#define DRAWOP_TRIANGLE     0x06
#define DRAWOP_POLYGON      0x07
#define DRAWOP_RECTANGLE    0x08
#define DRAWOP_FASTFILL     0x09
#define DRAWOP_BCOPY        0x0a
#define DRAWOP_VSCROLL      0x0b

/* FASTFILL's operations, in BY */
#define FASTFILL_PAGE       0x01
#define FASTFILL_BLOCK      0x02
#define FASTFILL_COLOR_BLK  0x03
#define FASTFILL_BLOCK_X    0x04

#define UCSR_FIFO_FREE      0x00000100      /* always room, never busy */
#define UCSR_ERRORS         0xc0000000

#define FBCFG0_RES_MASK     0x00000030
#define FBCFG0_RES_STD      0x00000020
#define FBCFG0_RES_HIGH     0x00000030

/*
 * The video modes of a Creator3D Series 3, as Sun lists them (Solaris
 * Handbook for Sun Frame Buffers, ffbconfig -res): the size, refresh and
 * the blanking around the picture (front porch, sync, back porch). The
 * timings are VESA's where the mode is a VESA one and otherwise of the
 * same kind; only the size and the refresh they give matter here. Above
 * 1280x1024 the modes are high resolution (single buffered, no Z).
 */
typedef struct FFBMode {
    uint16_t w, h, hz;
    uint16_t hfp, hsync, hbp;
    uint16_t vfp, vsync, vbp;
} FFBMode;

static const FFBMode ffb_modes[] = {
    {  640,  480, 60,  16,  96,  48,  10, 2, 33 },
    { 1024,  768, 60,  24, 136, 160,   3, 6, 29 },
    { 1024,  768, 70,  24, 136, 144,   3, 6, 29 },
    { 1024,  768, 75,  16,  96, 176,   1, 3, 28 },
    { 1024,  768, 77,  32, 128, 144,   2, 4, 31 },
    { 1024,  800, 84,  32, 128, 160,   2, 4, 31 },
    { 1152,  900, 66,  40, 128, 208,   2, 4, 31 },
    { 1152,  900, 76,  32, 128, 192,   2, 4, 31 },
    { 1280,  800, 76,  48, 128, 224,   3, 6, 24 },
    { 1280, 1024, 60,  48, 112, 248,   1, 3, 38 },
    { 1280, 1024, 67,  32, 128, 224,   3, 3, 33 },
    { 1280, 1024, 76,  32, 128, 224,   2, 8, 32 },
    { 1280, 1024, 85,  64, 160, 224,   1, 3, 44 },
    { 1440,  900, 76,  64, 152, 248,   3, 6, 26 },
    { 1600, 1000, 66,  64, 192, 288,   3, 6, 26 },
    { 1600, 1000, 76,  64, 192, 288,   3, 6, 26 },
    { 1600, 1200, 60,  64, 192, 304,   1, 3, 46 },
    { 1600, 1200, 75,  64, 192, 304,   1, 3, 46 },
    { 1600, 1280, 76,  64, 192, 288,   3, 6, 31 },
    { 1920, 1080, 72,  64, 224, 352,   3, 5, 32 },
    { 1920, 1200, 70,  64, 224, 352,   3, 6, 33 },
    { 1920, 1200, 75,  64, 224, 352,   3, 6, 33 },
};

static bool ffb_mode_high(const FFBMode *m)
{
    return m->w > 1280 || m->h > 1024;
}

/*
 * A mode by its size and refresh; with no refresh (0), 66 Hz at 1152x900
 * (the PROM's default without a monitor's EDID) and otherwise the size's
 * highest rate
 */
static const FFBMode *ffb_find_mode(unsigned w, unsigned h, unsigned hz)
{
    const FFBMode *found = NULL;
    int i;

    for (i = 0; i < ARRAY_SIZE(ffb_modes); i++) {
        const FFBMode *m = &ffb_modes[i];

        if (m->w != w || m->h != h) {
            continue;
        }
        if (hz ? m->hz == hz : (w == 1152 && h == 900 ? m->hz == 66 : true)) {
            found = m;
            if (hz || (w == 1152 && h == 900)) {
                break;
            }
        }
    }
    return found;
}

/* The most vertices one POLYGON takes here */
#define FFB_POLY_MAX        32

/*
 * Buffer C: Z in the low 28 bits, Y (the stencil planes) in the top 4. A
 * vertex's Z and colours are fixed point with 30 bits of fraction (1.0 is
 * 0x40000000), its X and Y have 16.
 */
#define FFB_Z_MASK          0x0fffffff
#define FFB_Y_SHIFT         28
#define FFB_ONE             0x40000000

struct FFBState {
    SysBusDevice parent_obj;

    QemuConsole *con;
    MemoryRegion slot;
    MemoryRegion unimp;
    MemoryRegion prom, exp, dac, fbc, kreg;
    MemoryRegion dfb8, dfb24, dfb32, sfb8, sfb32, sfb64;
    MemoryRegion vram, vram_b, vram_c;
    uint8_t *v;                 /* buffer A's colours, the window IDs */
    uint8_t *vb;                /* buffer B's colours, the overlay (~) */
    uint8_t *vc;                /* buffer C: Z and Y */
    uint8_t *rom;
    uint32_t rom_len;

    /* the start mode (properties), and the size the screen has now */
    uint16_t cfg_width, cfg_height, cfg_refresh;
    bool cfg_hires_3d;
    uint8_t card_no;            /* 1: a second card */
    bool hires_3d;
    const FFBMode *mode;
    uint16_t width, height;

    /* DAC */
    uint32_t dac_addr, dac_addr2;
    uint32_t dac_ppll, dac_gpll, dac_pfctrl, dac_uctrl;
    uint32_t dac_clut[4 * 256];
    uint32_t dac_sovwlut[4], dac_aovwlut[4];
    uint32_t dac_spwlut[64], dac_apwlut[64];
    uint32_t dac_wtctrl, dac_tmctrl, dac_tcolorkey, dac_wamask;
    uint32_t dac_sanal, dac_dacctrl, dac_mpdata;
    uint32_t dac_timing[DAC_TIMING_END - DAC_TGEN];
    uint32_t cur_bits[2][128];
    uint32_t cur_ctrl;
    uint32_t cur_color[3];
    uint32_t cur_pos;

    /* FBC */
    uint32_t fbc_regs[FBC_NREGS];
    uint32_t stencilctl_c;
    uint32_t kregs[FBC_NREGS];
    /* the vertical retrace interrupt (kernel register 0x900) */
    QEMUTimer *vbl_timer;
    qemu_irq vbl_irq;
    bool vbl_seen;          /* a retrace came since the guest cleared it */
    bool vbl_line;          /* the interrupt line to the Sabre */
    int16_t poly_x[FFB_POLY_MAX], poly_y[FFB_POLY_MAX];
    uint32_t poly_n;
    /* the triangle's vertices: oldest first; how many since the restart */
    int32_t tri_x[3], tri_y[3];
    uint32_t tri_z[3], tri_r[3], tri_g[3], tri_b[3], tri_a[3];
    uint32_t tri_n;

    /* display */
    bool truecolor;             /* every active window lookup is true colour */
    bool buffer_b;              /* and some show buffer B */
    bool overlay;               /* the picture drawn last could have one */
    bool redraw;
    int cur_y_drawn;            /* top line of the cursor last drawn */
    /* a window that is being moved: see ffb_drawn() */
    DECLARE_BITMAP(held, FFB_LINES);    /* new window IDs, no colours yet */
    DECLARE_BITMAP(rendered, FFB_LINES);
    uint32_t n_held;
    int64_t held_until;
    bool new_wid;               /* what the drawing since ffb_drawn() did */
    bool new_color;
};

/* High resolution: buffers A and B are one buffer, there is no buffer C */
static inline bool ffb_res_high(FFBState *s)
{
    return (s->fbc_regs[FBC_FBCFG0 / 4] & FBCFG0_RES_MASK) == FBCFG0_RES_HIGH;
}

/* One FBCFG0 is visible through the user and kernel register sets. */
static void ffb_write_fbcfg0(FFBState *s, uint32_t val)
{
    if (s->hires_3d && (val & FBCFG0_RES_MASK) == FBCFG0_RES_HIGH) {
        val = (val & ~FBCFG0_RES_MASK) | FBCFG0_RES_STD;
    }
    s->fbc_regs[FBC_FBCFG0 / 4] = s->kregs[FBC_FBCFG0 / 4] = val;
    s->redraw = true;
}

/* ---- pixels ------------------------------------------------------------ */

static inline uint32_t *ffb_pix(FFBState *s, uint32_t idx)
{
    return (uint32_t *)(s->v + (idx & (FFB_STRIDE * FFB_LINES - 1)) * 4);
}

static inline uint32_t ffb_get(FFBState *s, uint32_t idx)
{
    return ldl_be_p(ffb_pix(s, idx));
}

static inline void ffb_put(FFBState *s, uint32_t idx, uint32_t val)
{
    stl_be_p(ffb_pix(s, idx), val);
}

static void ffb_render(FFBState *s);

/*
 * A pixel of buffer A with what the pixel processor, a copy or a view made
 * of it. COLOR says that the write had colour planes or went to buffer A;
 * one that had neither and changes the pixel is a new window ID. Before the
 * first of those the picture is brought up to date: it is what stays on the
 * screen while the window moves.
 */
static inline void ffb_store(FFBState *s, uint32_t idx, uint32_t old,
                             uint32_t val, bool color)
{
    if (color) {
        s->new_color = true;
    } else if (val != old && !s->new_wid &&
               (s->dac_uctrl & DAC_UCTRL_WMODE) == DAC_UCTRL_WMODE_S8) {
        s->new_wid = true;
        if (!s->n_held) {
            ffb_render(s);
        }
    }
    if (val != old) {
        ffb_put(s, idx, val);
    }
}

/*
 * After drawing. To move a window, Solaris writes the window IDs of all of
 * it, and then the colours. The CPU does that, which takes a card a moment
 * and us a few refreshes: what was there before would show in the wrong
 * colours, such as the index of an 8-bit pixel as a shade of red, and lines
 * of the old and the new place side by side. So the picture as it was before
 * the window IDs stays on the screen until each line with a new one has got
 * colours, or until none did for FFB_HOLD_NS. The guest sees none of this.
 */
static void ffb_drawn(FFBState *s, uint32_t y, uint32_t end)
{
    if (s->new_color && s->n_held) {
        for (uint32_t i = y; i < end; i++) {
            if (test_and_clear_bit(i, s->held)) {
                s->n_held--;
                s->held_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                FFB_HOLD_NS;
            }
        }
    } else if (s->new_wid && !s->new_color) {
        if (!s->n_held) {
            s->held_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            FFB_HOLD_NS;
        }
        for (uint32_t i = y; i < end; i++) {
            s->n_held += !test_and_set_bit(i, s->held);
        }
    }
    s->new_wid = s->new_color = false;
}

static void ffb_unhold(FFBState *s)
{
    bitmap_zero(s->held, FFB_LINES);
    s->n_held = 0;
}

/*
 * Pixels the device changed, in the buffers named by FBC's write buffer
 * bits: for the display (A and B) and for migration, which sends a page
 * again only when it is marked. The window IDs are in A's memory; the
 * overlay is in B's, and its writers name A too, whose marks the display
 * looks at.
 */
static void ffb_dirty(FFBState *s, uint32_t bufs, uint32_t idx, uint32_t n)
{
    hwaddr off, len;

    idx &= FFB_STRIDE * FFB_LINES - 1;
    n = MIN(n, FFB_STRIDE * FFB_LINES - idx);
    off = (hwaddr)idx * 4;
    len = (hwaddr)n * 4;
    if (bufs & FBCR_WB_A) {
        memory_region_set_dirty(&s->vram, off, len);
    }
    if (bufs & FBCR_WB_B) {
        memory_region_set_dirty(&s->vram_b, off, len);
    }
    /* nothing shows C, and a migration sends every page once first */
    if ((bufs & FBCR_WB_C) && (memory_region_get_dirty_log_mask(&s->vram_c) &
                               (1 << DIRTY_MEMORY_MIGRATION))) {
        memory_region_set_dirty(&s->vram_c, off, len);
    }
    if ((s->new_wid || s->new_color) && n) {
        ffb_drawn(s, idx / FFB_STRIDE, (idx + n - 1) / FFB_STRIDE + 1);
    }
}

static void ffb_dirty_lines(FFBState *s, uint32_t bufs, int y, int h)
{
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (h > 0 && y < FFB_LINES) {
        ffb_dirty(s, bufs, y * FFB_STRIDE,
                  MIN(h, FFB_LINES - y) * FFB_STRIDE);
    }
}

/* An X11 style raster operation of 4 bits, per bit */
static inline uint32_t ffb_rop4(unsigned rop, uint32_t src, uint32_t dst)
{
    switch (rop & 0xf) {
    case 0x0: return 0;
    case 0x1: return src & dst;
    case 0x2: return src & ~dst;
    case 0x3: return src;
    case 0x4: return ~src & dst;
    case 0x5: return dst;
    case 0x6: return src ^ dst;
    case 0x7: return src | dst;
    case 0x8: return ~(src | dst);
    case 0x9: return ~(src ^ dst);
    case 0xa: return ~dst;
    case 0xb: return src | ~dst;
    case 0xc: return ~src;
    case 0xd: return ~src | dst;
    case 0xe: return ~(src & dst);
    default:  return ~0;
    }
}

static inline uint32_t *ffb_pix_b(FFBState *s, uint32_t idx)
{
    return (uint32_t *)(s->vb + (idx & (FFB_STRIDE * FFB_LINES - 1)) * 4);
}

/* The overlay's pixel, in the top byte */
static inline uint32_t ffb_get_overlay(FFBState *s, uint32_t idx)
{
    return ~ldl_be_p(ffb_pix_b(s, idx)) & 0xff000000;
}

static inline void ffb_put_overlay(FFBState *s, uint32_t idx, uint32_t val,
                                   uint32_t mask)
{
    uint32_t *pb = ffb_pix_b(s, idx);
    uint32_t old = ldl_be_p(pb);

    stl_be_p(pb, (old & ~mask) | (~val & mask));
}

static inline uint32_t *ffb_pix_c(FFBState *s, uint32_t idx)
{
    return (uint32_t *)(s->vc + (idx & (FFB_STRIDE * FFB_LINES - 1)) * 4);
}

/* A 2 bit enable of the FBC register: 01 is off, 10 (and 11) on */
static inline bool ffb_fbc_on(FFBState *s, int shift)
{
    return ((s->fbc_regs[FBC_FBC / 4] >> shift) & 3) >= 2;
}

/* The buffers written; none named is buffer A */
static inline uint32_t ffb_write_buffers(FFBState *s)
{
    uint32_t wb = s->fbc_regs[FBC_FBC / 4] & FBCR_WB_MASK;

    return wb ? wb : FBCR_WB_A;
}

/*
 * Each RGB enable is independent. Xsun uses 11 with a plane mask.
 * Direct rendering clients also use 10, enabling the whole channel
 * even in a fresh context with PMASK zero. Keep the reset behaviour
 * for a field that has never been written.
 */
static inline uint32_t ffb_rgb_mask(FFBState *s)
{
    uint32_t fbc = s->fbc_regs[FBC_FBC / 4];
    uint32_t pmask = s->fbc_regs[FBC_PMASK / 4];
    uint32_t m = 0;

    for (int i = 0; i < 3; i++) {
        unsigned enable = (fbc >> (2 * i)) & 3;
        uint32_t channel = 0xffu << (8 * i);

        if (enable == 2) {
            m |= channel;
        } else if (enable != 1) {
            m |= channel & pmask;
        }
    }
    return m;
}

/*
 * With separate window mode the X planes of the two buffers are two things:
 * the window IDs are in B's, and A's are the pixels of the overlay. With
 * combined window mode, and at high resolution, where A and B are one
 * buffer, there are only window IDs.
 *
 * The memory is laid out otherwise: a window ID is the X byte of vram,
 * whichever buffer the guest wrote it to, and the overlay is that of
 * vram_b, inverted. There it is out of the way of a machine without this
 * (a migration to one loses the overlay, no more), and the zeroes of a
 * migration from one are 0xff, which Solaris uses as the transparent pixel.
 */
static inline bool ffb_x_separate(FFBState *s)
{
    return (s->fbc_regs[FBC_FBC / 4] & FBCR_WM_MASK) == FBCR_WM_SEPARATE &&
           !ffb_res_high(s);
}

/*
 * The X channel as window IDs: its plane mask,
 * with 11 the WID plane mask instead, but at high resolution, where A and
 * B are one buffer, the X plane mask: Solaris's X server writes window IDs
 * there with XE 11, the WID plane mask 0 and the X plane mask 0xff. At
 * standard resolution it writes them in two passes, the WID plane mask
 * 0xc0 then 0x3f; the X plane mask is then 0xff for its fills, but 0 when
 * it repaints a moved window's IDs through sfb8's X lane.
 */
static inline uint32_t ffb_x_mask(FFBState *s)
{
    uint32_t fbc = s->fbc_regs[FBC_FBC / 4];
    uint32_t xm = 0;

    if (ffb_x_separate(s) && !(ffb_write_buffers(s) & FBCR_WB_B)) {
        return 0;
    }
    if ((fbc & FBCR_XE_MASK) == FBCR_XE_WIDPMASK && !ffb_res_high(s)) {
        xm = s->fbc_regs[FBC_WIDPMASK / 4] & 0xff;
    } else if ((fbc & FBCR_XE_MASK) && (fbc & FBCR_XE_MASK) != FBCR_XE_OFF) {
        xm = s->fbc_regs[FBC_XPMASK / 4] & 0xff;
    }
    return xm << 24;
}

/*
 * The X channel as the overlay's pixels: they go through the X plane mask
 * with XE 11 too, for which Solaris sets it to 0xff while the WID plane
 * mask still is what the last window IDs wanted.
 */
static inline uint32_t ffb_overlay_mask(FFBState *s)
{
    uint32_t xe = s->fbc_regs[FBC_FBC / 4] & FBCR_XE_MASK;

    if (!ffb_x_separate(s) || !(ffb_write_buffers(s) & FBCR_WB_A) ||
        !xe || xe == FBCR_XE_OFF) {
        return 0;
    }
    return s->fbc_regs[FBC_XPMASK / 4] << 24;
}

/*
 * What a write through the pixel processor changes in buffer A (the X byte
 * included): the dfb views and the copies use it as it is.
 */
static inline uint32_t ffb_write_mask(FFBState *s)
{
    return ((ffb_write_buffers(s) & FBCR_WB_A) ? ffb_rgb_mask(s) : 0) |
           ffb_x_mask(s);
}

/*
 * A magnitude test of the CMP register (an 8 bit field; without its edit
 * bit, or 0x80, the pixel passes): the new value against the old one.
 */
static bool ffb_magn(unsigned f, uint32_t new, uint32_t old)
{
    if (!(f & 0x80)) {
        return true;
    }
    switch (f & 7) {
    case 1:  return new > old;
    case 2:  return new == old;
    case 3:  return new >= old;
    case 4:  return false;
    case 5:  return new <= old;
    case 6:  return new != old;
    case 7:  return new < old;
    default: return true;
    }
}

typedef struct FFBDepthCue {
    uint32_t depth[5];
    unsigned scale[5];
    double slope[4];
    int color1[3], color2[3];
    int last;
} FFBDepthCue;

/*
 * The pixel processor's state for one primitive (a rectangle, a line, a
 * triangle, a glyph's line, an sfb32 write), decoded once from the
 * registers, which don't change while the FBC draws it.
 */
typedef struct FFBPP {
    uint32_t rop, wb, rgbm, xm, om, y, cmp, magnc, matchc, cmask;
    uint32_t xs, wid, fgx, constz, blendc;
    uint32_t stencilctl, stencil_mask;
    uint32_t bufs;              /* the buffers it can change, for ffb_dirty() */
    bool zconst, yvar, test, b_on;
    const FFBDepthCue *cue;
} FFBPP;

static void ffb_pp_prepare(FFBState *s, FFBPP *p)
{
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    unsigned ab;

    p->rop = s->fbc_regs[FBC_ROP / 4];
    p->blendc = 0;
    p->cue = NULL;
    p->wb = ffb_write_buffers(s);
    p->rgbm = ffb_rgb_mask(s);
    p->xm = ffb_x_mask(s);
    p->om = ((p->rop >> 8) & ROP_EDIT) ? ffb_overlay_mask(s) : 0;
    p->y = s->fbc_regs[FBC_CONSTY / 4] & 0xf;
    p->cmp = s->fbc_regs[FBC_CMP / 4];
    p->magnc = s->fbc_regs[FBC_MAGNC / 4];
    p->matchc = s->fbc_regs[FBC_MATCHC / 4];
    p->zconst = (ppc & PPC_ZS_MASK) == PPC_ZS_CONST;
    p->constz = s->fbc_regs[FBC_CONSTZ / 4];
    p->yvar = (ppc & PPC_YS_MASK) == PPC_YS_VAR;
    p->stencilctl = 0;
    p->stencil_mask = extract32(s->fbc_regs[FBC_STENCIL / 4], 20, 4);
    p->xs = ppc & PPC_XS_MASK;
    p->wid = s->fbc_regs[FBC_WID / 4];
    p->fgx = s->fbc_regs[FBC_FG / 4] & 0xff000000;
    p->test = true;
    if (ffb_res_high(s)) {
        /* one buffer of A and B, no C: nothing to test, B is A */
        if (p->wb & FBCR_WB_B) {
            p->wb = (p->wb & ~FBCR_WB_B) | FBCR_WB_A;
        }
        p->wb &= ~FBCR_WB_C;
        p->test = false;
    }
    if (p->test && (s->fbc_regs[FBC_FBC / 4] & FBCR_YE_STENCIL) ==
                   FBCR_YE_STENCIL) {
        p->stencilctl = s->stencilctl_c;
    }
    p->b_on = (p->wb & FBCR_WB_B) && (p->rop & ROP_EDIT) && p->rgbm;
    p->cmask = 0;
    if (p->wb & FBCR_WB_C) {
        if (ffb_fbc_on(s, FBCR_ZE_SHIFT)) {
            p->cmask |= s->fbc_regs[FBC_ZPMASK / 4] & FFB_Z_MASK;
        }
        if (ffb_fbc_on(s, FBCR_YE_SHIFT)) {
            p->cmask |= (s->fbc_regs[FBC_YPMASK / 4] & 0xf) << FFB_Y_SHIFT;
        }
    }
    p->bufs = (p->b_on ? FBCR_WB_B : 0) | (p->cmask ? FBCR_WB_C : 0);
    if (((p->wb & FBCR_WB_A) && (p->rop & ROP_EDIT) && p->rgbm) ||
        (((p->rop >> 8) & ROP_EDIT) && p->xm)) {
        p->bufs |= FBCR_WB_A;
    }
    if (p->om) {
        p->bufs |= FBCR_WB_A | FBCR_WB_B;
    }
    for (ab = p->cmp & 0xffff; p->test && ab; ab >>= 8) {
        if ((ab & 0x80) && (ab & 0x0f)) {
            qemu_log_mask(LOG_UNIMP, "ffb: buffer A/B compare 0x%x not "
                          "implemented\n", p->cmp & 0xffff);
            break;
        }
    }
}

/*
 * Decode the four FFB2+ intervals once per primitive. Sun OpenGL writes
 * scales in units of 1/256 and the breakpoints in buffer C's 28-bit Z units.
 * The slope words put the signed mantissa at the top and the power of two
 * at the bottom. Comparing the programmed scales and breakpoints gives
 * a mantissa scaled by 2^(exponent - 28) per unit of Z.
 */
static void ffb_pp_prepare_3d(FFBState *s, FFBPP *p, FFBDepthCue *cue)
{
    const uint32_t *regs = s->fbc_regs;

    ffb_pp_prepare(s, p);
    if ((regs[FBC_PPC / 4] & PPC_DCE_MASK) != PPC_DCE_ENA) {
        return;
    }
    p->cue = cue;
    cue->depth[0] = regs[FBC_DCZF / 4] & FFB_Z_MASK;
    cue->depth[1] = regs[FBC_DCZB / 4] & FFB_Z_MASK;
    cue->scale[0] = regs[FBC_DCSF / 4] & 0x1ff;
    cue->scale[1] = regs[FBC_DCSB / 4] & 0x1ff;
    cue->last = 1;
    for (int i = 2; i < ARRAY_SIZE(cue->depth); i++) {
        uint32_t depth = regs[FBC_DCD2 / 4 + i - 2] & FFB_Z_MASK;

        if (depth <= cue->depth[i - 1]) {
            break;
        }
        cue->depth[i] = depth;
        cue->scale[i] = regs[FBC_DCS2 / 4 + i - 2] & 0x1ff;
        cue->last = i;
    }
    for (int i = 0; i < cue->last; i++) {
        uint32_t word = regs[i ? FBC_DCSS1 / 4 + i - 1 : FBC_DCSS / 4];

        cue->slope[i] = (double)sextract32(word, 22, 10) /
                        (1u << (28 - (word & 0xf)));
    }
    for (int i = 0; i < 3; i++) {
        cue->color1[i] = sextract32(regs[FBC_BLENDC1 / 4], 9 * i, 9);
        cue->color2[i] = sextract32(regs[FBC_BLENDC2 / 4], 9 * i, 9);
    }
}

static uint32_t ffb_depth_cue(const FFBDepthCue *cue, uint32_t src, uint32_t z)
{
    double scale = cue->scale[0];
    uint32_t color = src & 0xff000000;

    if (z > cue->depth[0]) {
        int i = 1;

        while (i < cue->last && z > cue->depth[i]) {
            i++;
        }
        scale = cue->scale[i];
        if (z < cue->depth[i]) {
            scale += cue->slope[i - 1] * (cue->depth[i] - z);
        }
    }
    scale = MIN(MAX(scale, 0), 256) / 256;

    /*
     * BLENDC1 and BLENDC2 supply signed 1:8 RGB offsets. With -fog
     * and +fog respectively this is src * scale + fog * (1 - scale).
     */
    for (int i = 0; i < 3; i++) {
        unsigned channel = extract32(src, 8 * i, 8);
        int value = ((int)channel + cue->color1[i]) * scale +
                    cue->color2[i] + 0.5;

        color |= (uint32_t)MIN(MAX(value, 0), 255) << (8 * i);
    }
    return color;
}

/*
 * The tests of the CMP register on buffer C, before anything is written:
 * the magnitude of Z (the depth test) and the match of Y, each through its
 * mask register. The A and B tests are not modelled (always passes).
 */
static inline bool ffb_cmp_pass(const FFBPP *p, uint32_t cnew, uint32_t cold)
{
    unsigned mc = p->cmp >> 24;

    if (!ffb_magn((p->cmp >> 16) & 0xff, cnew & p->magnc, cold & p->magnc)) {
        return false;
    }
    if ((mc & 0x80) && (mc & 3)) {
        bool eq = (cnew & p->matchc) == (cold & p->matchc);

        switch (mc & 3) {
        case 1: return false;
        case 2:
            if (!eq) {
                return false;
            }
            break;
        case 3:
            if (eq) {
                return false;
            }
            break;
        }
    }
    return true;
}

/* The 3DRAM-III stencil unit operates on the four Y bits of buffer C. */
static unsigned ffb_stencil_op(unsigned op, unsigned y, unsigned ref)
{
    switch (op) {
    case 0: /* zero */
        return 0;
    case 2: /* invert */
        return y ^ 0xf;
    case 3: /* replace */
        return ref;
    case 4: /* increment, saturating */
        return MIN(y + 1, 15);
    case 5: /* decrement, saturating */
        return y ? y - 1 : 0;
    default: /* keep, including reserved encodings */
        return y;
    }
}

/*
 * BLENDC selects separate source and destination factors: zero, one,
 * one minus source alpha, or source alpha. The RGB sum saturates.
 */
static uint32_t ffb_blend(uint32_t control, uint32_t src, uint32_t dst,
                          unsigned alpha)
{
    unsigned factors[] = { 0, 255, 255 - alpha, alpha };
    unsigned sf = factors[control & 3];
    unsigned df = factors[(control >> 2) & 3];
    uint32_t color = 0;
    int shift;

    for (shift = 0; shift < 24; shift += 8) {
        unsigned s = (src >> shift) & 0xff, d = (dst >> shift) & 0xff;

        color |= MIN((s * sf + d * df + 127) / 255, 255u) << shift;
    }
    return color;
}

static inline uint32_t ffb_pp_color(const FFBPP *p, uint32_t src,
                                    uint32_t dst, unsigned alpha,
                                    unsigned coverage)
{
    uint32_t color = p->blendc ? ffb_blend(p->blendc, src, dst, alpha) :
                                ffb_rop4(p->rop, src, dst);

    return coverage < 255 ? ffb_blend(BLENDC_COVERAGE, color, dst, coverage) :
                            color;
}

/*
 * One pixel through the pixel processor, with the Z the source has (the
 * interpolated one of a triangle, the data written through sfb32): the
 * tests on buffer C, then the raster operations (the X byte has its own),
 * the plane masks and the enabled channels into each buffer written. A
 * write to buffer B changes B's colours and the shared X byte.
 */
static inline void ffb_pp_put_coverage(FFBState *s, const FFBPP *p,
                                       uint32_t idx, uint32_t src,
                                       uint32_t z, unsigned coverage)
{
    uint32_t *pc = ffb_pix_c(s, idx);
    uint32_t cold = ldl_be_p(pc);
    uint32_t cnew, old, res, mask;
    unsigned alpha = PIX_X(src);
    unsigned y = p->yvar ? z >> FFB_Y_SHIFT : p->y;

    if (p->zconst) {
        z = p->constz;
    }
    cnew = ((uint32_t)y << FFB_Y_SHIFT) | (z & FFB_Z_MASK);
    if (p->stencilctl) {
        unsigned stored = cold >> FFB_Y_SHIFT;
        unsigned func = extract32(p->stencilctl, 16, 3);
        bool stencil_pass = ffb_magn(0x80 | func, p->y & p->stencil_mask,
                                     stored & p->stencil_mask);
        bool pass = stencil_pass && ffb_cmp_pass(p, cnew, cold);
        unsigned shift = !stencil_pass ? 28 : pass ? 20 : 24;
        unsigned op = extract32(p->stencilctl, shift, 4);

        y = ffb_stencil_op(op, stored, p->y);
        cnew = ((uint32_t)y << FFB_Y_SHIFT) | (cnew & FFB_Z_MASK);
        if (!pass) {
            /* A rejected fragment can change Y, preserving Z and RGB. */
            mask = p->cmask & ~FFB_Z_MASK;
            if (mask) {
                stl_be_p(pc, (cold & ~mask) | (cnew & mask));
            }
            return;
        }
    } else if (p->test && !ffb_cmp_pass(p, cnew, cold)) {
        return;
    }

    if (p->cue) {
        src = ffb_depth_cue(p->cue, src, z & FFB_Z_MASK);
    }
    if (p->xs == PPC_XS_WID) {
        src = (src & 0x00ffffff) | (p->wid << 24);
    } else if (p->xs == PPC_XS_CONST) {
        src = (src & 0x00ffffff) | p->fgx;
    }

    /* buffer A, and the window ID whichever buffer is written */
    old = ffb_get(s, idx);
    res = old;
    if ((p->wb & FBCR_WB_A) && (p->rop & ROP_EDIT)) {
        uint32_t color = ffb_pp_color(p, src, old, alpha, coverage);

        res = (res & 0xff000000) | (color & 0x00ffffff);
    }
    if ((p->rop >> 8) & ROP_EDIT) {
        res = (res & 0x00ffffff) |
              (ffb_rop4(p->rop >> 8, src, old) & 0xff000000);
    }
    mask = ((p->wb & FBCR_WB_A) ? p->rgbm : 0) | p->xm;
    res = (old & ~mask) | (res & mask);
    ffb_store(s, idx, old, res, (p->wb & FBCR_WB_A) || p->b_on);

    if (p->om) {
        ffb_put_overlay(s, idx, ffb_rop4(p->rop >> 8, src,
                                         ffb_get_overlay(s, idx)), p->om);
    }

    if (p->b_on) {
        uint32_t *pb = ffb_pix_b(s, idx);

        old = ldl_be_p(pb);
        res = ffb_pp_color(p, src, old, alpha, coverage);
        stl_be_p(pb, (old & ~p->rgbm) | (res & p->rgbm));
    }

    if (p->cmask) {
        stl_be_p(pc, (cold & ~p->cmask) | (cnew & p->cmask));
    }
}

static inline void ffb_pp_put(FFBState *s, const FFBPP *p, uint32_t idx,
                              uint32_t src, uint32_t z)
{
    ffb_pp_put_coverage(s, p, idx, src, z, 255);
}

/* One pixel by itself; returns the buffers for the caller to mark dirty */
static uint32_t ffb_pp_write_z(FFBState *s, uint32_t idx, uint32_t src,
                               uint32_t z)
{
    FFBPP p;

    ffb_pp_prepare(s, &p);
    ffb_pp_put(s, &p, idx, src, z);
    return p.bufs;
}

static uint32_t ffb_pp_write(FFBState *s, uint32_t idx, uint32_t src)
{
    return ffb_pp_write_z(s, idx, src, s->fbc_regs[FBC_CONSTZ / 4]);
}

static bool ffb_aux_enabled(FFBState *s)
{
    return (s->fbc_regs[FBC_PPC / 4] & PPC_ACE_MASK) == PPC_ACE_ENA;
}

static bool ffb_in_clip(FFBState *s, int reg, int x, int y)
{
    uint32_t lo = s->fbc_regs[reg / 4];
    uint32_t hi = s->fbc_regs[reg / 4 + 1];

    return x >= (int)(lo & 0xfff) && y >= (int)((lo >> 16) & 0xfff) &&
           x <= (int)(hi & 0xfff) && y <= (int)((hi >> 16) & 0xfff);
}

/*
 * Xsun partitions an exposure into groups of up to five inclusive boxes.
 * Take their union so that even an invert touches each pixel only once.
 * Unused auxiliary boxes have a minimum greater than their maximum.
 */
static bool ffb_clipped(FFBState *s, int x, int y)
{
    uint32_t vce = s->fbc_regs[FBC_PPC / 4] & PPC_VCE_MASK;

    if (x < 0 || y < 0 || x >= FFB_STRIDE || y >= FFB_LINES) {
        return true;
    }
    if (!vce || vce == PPC_VCE_DIS || ffb_in_clip(s, FBC_VCLIPMIN, x, y)) {
        return false;
    }
    if (ffb_aux_enabled(s)) {
        for (int i = 0; i < 4; i++) {
            if (ffb_in_clip(s, FBC_AUXCLIP + i * 8, x, y)) {
                return false;
            }
        }
    }
    return true;
}

/*
 * Bound the raster loop. With auxiliary clips the caller must still
 * test individual pixels, as the visible area can be disjoint.
 */
static bool ffb_clip_box(FFBState *s, int *x0, int *y0, int *x1, int *y1)
{
    uint32_t vce = s->fbc_regs[FBC_PPC / 4] & PPC_VCE_MASK;

    *x0 = MAX(*x0, 0);
    *y0 = MAX(*y0, 0);
    *x1 = MIN(*x1, FFB_STRIDE - 1);
    *y1 = MIN(*y1, FFB_LINES - 1);
    if (vce && vce != PPC_VCE_DIS && !ffb_aux_enabled(s)) {
        uint32_t lo = s->fbc_regs[FBC_VCLIPMIN / 4];
        uint32_t hi = s->fbc_regs[FBC_VCLIPMAX / 4];

        *x0 = MAX(*x0, (int)(lo & 0xfff));
        *y0 = MAX(*y0, (int)((lo >> 16) & 0xfff));
        *x1 = MIN(*x1, (int)(hi & 0xfff));
        *y1 = MIN(*y1, (int)((hi >> 16) & 0xfff));
    }
    return *x0 <= *x1 && *y0 <= *y1;
}

/* ---- FBC operations ---------------------------------------------------- */

/*
 * A rectangle in the foreground colour; with the area pattern on, the
 * pattern's set bits (32x32, from the screen's origin) are the foreground
 * and its clear ones the background, or left alone when transparent.
 */
static void ffb_fill_rect(FFBState *s, int x0, int y0, int w, int h)
{
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    uint32_t fg = s->fbc_regs[FBC_FG / 4];
    uint32_t bg = s->fbc_regs[FBC_BG / 4];
    bool aux = ffb_aux_enabled(s);
    bool pattern = (ppc & PPC_APE_MASK) == PPC_APE_ENA;
    bool opaque = (ppc & PPC_TBE_MASK) != PPC_TBE_TRANSPARENT;
    int x, y, cx0 = x0, cy0 = y0, cx1 = x0 + w - 1, cy1 = y0 + h - 1;
    FFBPP pp;

    if (w > 0 && h > 0 && ffb_clip_box(s, &cx0, &cy0, &cx1, &cy1)) {
        ffb_pp_prepare(s, &pp);
        for (y = cy0; y <= cy1; y++) {
            uint32_t bits = s->fbc_regs[FBC_PATTERN / 4 + (y & 31)];

            for (x = cx0; x <= cx1; x++) {
                bool on = !pattern || (bits & (0x80000000u >> (x & 31)));

                if ((on || opaque) && (!aux || !ffb_clipped(s, x, y))) {
                    ffb_pp_put(s, &pp, y * FFB_STRIDE + x, on ? fg : bg,
                               pp.constz);
                }
            }
        }
        ffb_dirty_lines(s, pp.bufs, cy0, cy1 - cy0 + 1);
    }
}

static void ffb_fill(FFBState *s)
{
    ffb_fill_rect(s, (int16_t)s->fbc_regs[FBC_BX / 4],
                  (int16_t)s->fbc_regs[FBC_BY / 4],
                  s->fbc_regs[FBC_BW / 4] & 0xfff,
                  s->fbc_regs[FBC_BH / 4] & 0xfff);
}

/*
 * FASTFILL: the operation is in BY. COLOR_BLK loads the foreground into the
 * 3D-RAM's block fill colour (a 4x32 block, BH and BW) and draws nothing;
 * PAGE, BLOCK and BLOCK_X start with BX, BLOCK also with BW (Sun's
 * OpenGL). For BLOCK the extents in BX or BW and BH count from the 8 by 4
 * aligned origin, but the first pixel written is (DX, DY). E.g. Xsun
 * clears a 15 by 245 strip at (1479, 477) with BX = 22 and BH = 246, and
 * OpenGL clears the 70 by 60 right edge of a window at (720, 570) with
 * BW = 70 and BH = 62, and its left edge at (180, 600) up to a page fill
 * at x = 240 with BW = 64.
 */
static void ffb_fastfill(FFBState *s, uint32_t wreg)
{
    int x = (int16_t)s->fbc_regs[FBC_DX / 4];
    int y = (int16_t)s->fbc_regs[FBC_DY / 4];
    int w = s->fbc_regs[wreg / 4] & 0xfff;
    int h = s->fbc_regs[FBC_BH / 4] & 0xfff;

    switch (s->fbc_regs[FBC_BY / 4]) {
    case FASTFILL_BLOCK:
        w -= x & 7;
        h -= y & 3;
        /* fall through */
    case FASTFILL_PAGE:
    case FASTFILL_BLOCK_X:
        ffb_fill_rect(s, x, y, w, h);
        break;
    default:
        break;
    }
}

/*
 * The source is (BX, BY), the destination (DX, DY); they may overlap. The
 * pixels are copied as they are (drivers set the raster op to OLD for it),
 * through the plane masks and the enabled channels.
 */
static void ffb_copy(FFBState *s)
{
    int sy = (int16_t)s->fbc_regs[FBC_BY / 4];
    int sx = (int16_t)s->fbc_regs[FBC_BX / 4];
    int dy = (int16_t)s->fbc_regs[FBC_DY / 4];
    int dx = (int16_t)s->fbc_regs[FBC_DX / 4];
    int h = s->fbc_regs[FBC_BH / 4] & 0xfff;
    int w = s->fbc_regs[FBC_BW / 4] & 0xfff;
    uint32_t mask = ffb_write_mask(s);
    uint32_t om = ffb_overlay_mask(s);
    uint32_t d, from, old;
    int i, j, ystep, xstep, ys, xs;

    if (h <= 0 || w <= 0 || !(mask | om)) {
        return;
    }
    ystep = dy > sy ? -1 : 1;
    xstep = dx > sx ? -1 : 1;
    for (i = 0; i < h; i++) {
        ys = ystep > 0 ? i : h - 1 - i;
        for (j = 0; j < w; j++) {
            xs = xstep > 0 ? j : w - 1 - j;
            if (ffb_clipped(s, sx + xs, sy + ys) ||
                ffb_clipped(s, dx + xs, dy + ys)) {
                continue;
            }
            d = (dy + ys) * FFB_STRIDE + dx + xs;
            from = (sy + ys) * FFB_STRIDE + sx + xs;
            old = ffb_get(s, d);
            ffb_store(s, d, old, (old & ~mask) | (ffb_get(s, from) & mask),
                      mask & 0x00ffffff);
            if (om) {
                ffb_put_overlay(s, d, ffb_get_overlay(s, from), om);
            }
        }
    }
    ffb_dirty_lines(s, FBCR_WB_A | (om ? FBCR_WB_B : 0), dy, h);
}

/*
 * One pixel in the foreground colour, through the clip; returns the buffers
 * for the caller to mark dirty
 */
static uint32_t ffb_dot(FFBState *s, int x, int y)
{
    if (ffb_clipped(s, x, y)) {
        return 0;
    }
    return ffb_pp_write(s, y * FFB_STRIDE + x, s->fbc_regs[FBC_FG / 4]);
}

/*
 * BRLINECAP and BRLINEOPEN: a Bresenham line from (BX, BY) to (BW, BH), the
 * write of BW drawing it; the end then becomes the start of the next one,
 * so a polyline writes only its next points. OPEN leaves the last pixel
 * out (the joints of a polyline are drawn once), CAP draws it. The line
 * pattern (LPAT) is not modelled: the lines are solid.
 */
static void ffb_line(FFBState *s, bool cap)
{
    int x0 = (int16_t)s->fbc_regs[FBC_BX / 4];
    int y0 = (int16_t)s->fbc_regs[FBC_BY / 4];
    int x1 = (int16_t)s->fbc_regs[FBC_BW / 4];
    int y1 = (int16_t)s->fbc_regs[FBC_BH / 4];
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int sx = x1 < x0 ? -1 : 1, sy = y1 < y0 ? -1 : 1;
    int n = MAX(dx, dy) + (cap ? 1 : 0);
    int err, i, x = x0, y = y0;
    uint32_t bufs = 0;

    if (s->fbc_regs[FBC_LPAT / 4]) {
        qemu_log_mask(LOG_UNIMP, "ffb: line pattern 0x%x not implemented\n",
                      s->fbc_regs[FBC_LPAT / 4]);
    }
    if (dx >= dy) {
        err = 2 * dy - dx;
        for (i = 0; i < n; i++) {
            bufs |= ffb_dot(s, x, y);
            if (err > 0 || (err == 0 && sx > 0)) {
                y += sy;
                err -= 2 * dx;
            }
            err += 2 * dy;
            x += sx;
        }
    } else {
        err = 2 * dx - dy;
        for (i = 0; i < n; i++) {
            bufs |= ffb_dot(s, x, y);
            if (err > 0 || (err == 0 && sy > 0)) {
                x += sx;
                err -= 2 * dy;
            }
            err += 2 * dx;
            y += sy;
        }
    }
    ffb_dirty_lines(s, bufs, MIN(y0, y1), dy + 1);
    s->fbc_regs[FBC_BX / 4] = s->fbc_regs[FBC_BW / 4];
    s->fbc_regs[FBC_BY / 4] = s->fbc_regs[FBC_BH / 4];
}

/*
 * POLYGON: the vertices in order around it, each a Y then an X written to
 * BY and BX, BH and BW or EBY and EBX; the X adds the vertex, and the one
 * in EBX is the last and draws the polygon, filled as X11 fills one: a
 * vertex is the centre of its pixel, and the pixels on the left and top
 * edges are in it, those on the right and bottom edges are not.
 */
static void ffb_poly_vertex(FFBState *s, uint32_t yreg, uint32_t x)
{
    if (s->poly_n < FFB_POLY_MAX) {
        s->poly_x[s->poly_n] = (int16_t)x;
        s->poly_y[s->poly_n] = (int16_t)s->fbc_regs[yreg / 4];
        s->poly_n++;
    } else {
        qemu_log_mask(LOG_UNIMP, "ffb: polygon of more than %d vertices\n",
                      FFB_POLY_MAX);
    }
}

static int ffb_cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

static void ffb_polygon(FFBState *s)
{
    int n = s->poly_n, ymin = INT_MAX, ymax = INT_MIN, i, j, y, x;
    int xs[FFB_POLY_MAX];
    uint32_t bufs = 0;

    s->poly_n = 0;
    if (n < 3) {
        return;
    }
    for (i = 0; i < n; i++) {
        ymin = MIN(ymin, s->poly_y[i]);
        ymax = MAX(ymax, s->poly_y[i]);
    }
    /* only the lines and columns of the buffer */
    ymin = MAX(ymin, 0);
    ymax = MIN(ymax, FFB_LINES);
    for (y = ymin; y < ymax; y++) {
        int k = 0;

        /* where each edge crosses the line */
        for (i = 0, j = n - 1; i < n; j = i++) {
            int ya = s->poly_y[j], yb = s->poly_y[i];
            int xa = s->poly_x[j], xb = s->poly_x[i];

            if ((ya <= y && yb > y) || (yb <= y && ya > y)) {
                /* the first pixel at or after the edge on this line */
                int64_t den = yb - ya;
                int64_t num = (int64_t)(xb - xa) * (y - ya);

                if (den < 0) {
                    num = -num;
                    den = -den;
                }
                xs[k++] = xa + (int)(num >= 0 ? (num + den - 1) / den
                                              : -((-num) / den));
            }
        }
        qsort(xs, k, sizeof(int), ffb_cmp_int);
        for (i = 0; i + 1 < k; i += 2) {
            for (x = MAX(xs[i], 0); x < MIN(xs[i + 1], FFB_STRIDE); x++) {
                bufs |= ffb_dot(s, x, y);
            }
        }
    }
    if (ymax > ymin) {
        ffb_dirty_lines(s, bufs, ymin, ymax - ymin);
    }
}

/*
 * TRIANGLE: each vertex is its colour (RED, GREEN, BLUE) and Z, written
 * first, then its Y and X (16.16 fixed point, the screen's pixels), the X
 * adding it. RYF, RXF starts a new strip or fan with this vertex; Y, X
 * (DOYF, DOXF) replaces the oldest of the three, DMYF, DMXF the middle one
 * (a fan, or the fourth vertex of a quadrilateral). Each vertex from the
 * third on draws the triangle of the three.
 */
static void ffb_tri_vertex(FFBState *s, uint32_t yreg, uint32_t x, bool mid)
{
    int i = s->tri_n < 3 ? s->tri_n : 2;

    if (s->tri_n >= 3) {
        /* the strip drops its oldest vertex, the fan its middle one */
        int from = mid ? 1 : 0;

        memmove(&s->tri_x[from], &s->tri_x[from + 1],
                (2 - from) * sizeof(s->tri_x[0]));
        memmove(&s->tri_y[from], &s->tri_y[from + 1],
                (2 - from) * sizeof(s->tri_y[0]));
        memmove(&s->tri_z[from], &s->tri_z[from + 1],
                (2 - from) * sizeof(s->tri_z[0]));
        memmove(&s->tri_r[from], &s->tri_r[from + 1],
                (2 - from) * sizeof(s->tri_r[0]));
        memmove(&s->tri_g[from], &s->tri_g[from + 1],
                (2 - from) * sizeof(s->tri_g[0]));
        memmove(&s->tri_b[from], &s->tri_b[from + 1],
                (2 - from) * sizeof(s->tri_b[0]));
        memmove(&s->tri_a[from], &s->tri_a[from + 1],
                (2 - from) * sizeof(s->tri_a[0]));
    }
    s->tri_x[i] = x;
    s->tri_y[i] = s->fbc_regs[yreg / 4];
    s->tri_z[i] = s->fbc_regs[FBC_Z / 4];
    s->tri_r[i] = s->fbc_regs[FBC_RED / 4];
    s->tri_g[i] = s->fbc_regs[FBC_GREEN / 4];
    s->tri_b[i] = s->fbc_regs[FBC_BLUE / 4];
    s->tri_a[i] = s->fbc_regs[FBC_ALPHA / 4];
    if (s->tri_n < 3) {
        s->tri_n++;
    }
}

/* A colour of 30 bits of fraction as a byte (1.0 and above are 255) */
static inline uint32_t ffb_color_byte(double c)
{
    if (c <= 0) {
        return 0;
    }
    return c >= (double)FFB_ONE ? 255 : (uint32_t)(c / (1 << 22)) & 0xff;
}

/*
 * The edge function of a to b at p: positive on its left in screen
 * coordinates (Y down), in 16.16 units squared.
 */
static inline int64_t ffb_edge(int64_t ax, int64_t ay, int64_t bx, int64_t by,
                               int64_t px, int64_t py)
{
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

/*
 * A pixel is drawn when its sample point is inside: (x, y + 1/8), as Mesa's
 * ffb driver has it (it puts the centres of OpenGL's pixels there), with
 * the top and left edges included. Colours (with PPC's colour source
 * variable) and Z (Z source variable) are interpolated linearly across it;
 * Z goes to buffer C's 28 bits.
 */
static void ffb_triangle(FFBState *s)
{
    int64_t x[3], y[3], area, e[3], ex[3], ey[3], step[3];
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    uint32_t fg = s->fbc_regs[FBC_FG / 4];
    bool cvar = (ppc & PPC_CS_MASK) != PPC_CS_CONST;
    bool aux = ffb_aux_enabled(s);
    bool tie[3];
    int i, px, py, xmin, xmax, ymin, ymax;
    int o[3] = { 0, 1, 2 };
    FFBPP pp;
    FFBDepthCue cue;

    for (i = 0; i < 3; i++) {
        x[i] = s->tri_x[i];
        y[i] = s->tri_y[i];
    }
    area = ffb_edge(x[0], y[0], x[1], y[1], x[2], y[2]);
    if (area == 0) {
        return;
    }
    if (area < 0) {
        /* wound the other way: the same triangle with two vertices swapped */
        o[1] = 2;
        o[2] = 1;
        area = -area;
    }
    trace_ffb_triangle(x[0] >> 16, y[0] >> 16, x[1] >> 16, y[1] >> 16,
                       x[2] >> 16, y[2] >> 16, s->fbc_regs[FBC_FBC / 4],
                       s->fbc_regs[FBC_CMP / 4]);
    if ((ppc & PPC_DCE_MASK) == PPC_DCE_ENA) {
        qemu_log_mask(LOG_UNIMP, "ffb: triangle depth cueing "
                      "(ppc 0x%x) not implemented\n", ppc);
    }

    /* edge i is the one opposite vertex o[i] */
    for (i = 0; i < 3; i++) {
        int a = o[(i + 1) % 3], b = o[(i + 2) % 3];

        ex[i] = x[b] - x[a];
        ey[i] = y[b] - y[a];
    }

    xmin = (int)(MIN(MIN(x[0], x[1]), x[2]) >> 16);
    xmax = (int)(MAX(MAX(x[0], x[1]), x[2]) >> 16) + 1;
    ymin = (int)(MIN(MIN(y[0], y[1]), y[2]) >> 16) - 1;
    ymax = (int)(MAX(MAX(y[0], y[1]), y[2]) >> 16) + 1;
    if (!ffb_clip_box(s, &xmin, &ymin, &xmax, &ymax)) {
        return;
    }
    ffb_pp_prepare_3d(s, &pp, &cue);
    if ((ppc & PPC_ABE_MASK) == PPC_ABE_ENA) {
        uint32_t blendc = s->fbc_regs[FBC_BLENDC / 4];

        if (blendc & BLENDC_ALPHA) {
            pp.blendc = blendc;
        }
    }

    /*
     * e > 0 inside; on the edge, the top edge (going right) and the left
     * ones (going up) are inside. Along a row each edge function falls by
     * ey * 65536 per pixel. Without auxiliary clips there is at most
     * one span per row, so we can stop at its end.
     */
    for (i = 0; i < 3; i++) {
        step[i] = ey[i] * 65536;
        tie[i] = ey[i] < 0 || (ey[i] == 0 && ex[i] > 0);
    }
    for (py = ymin; py <= ymax; py++) {
        int64_t sy = ((int64_t)py << 16) + 0x2000;
        int64_t sx = (int64_t)xmin << 16;
        bool seen = false;

        for (i = 0; i < 3; i++) {
            int a = o[(i + 1) % 3];

            e[i] = ex[i] * (sy - y[a]) - ey[i] * (sx - x[a]);
        }
        for (px = xmin; px <= xmax; px++) {
            if ((e[0] > 0 || (e[0] == 0 && tie[0])) &&
                (e[1] > 0 || (e[1] == 0 && tie[1])) &&
                (e[2] > 0 || (e[2] == 0 && tie[2])) &&
                (!aux || !ffb_clipped(s, px, py))) {
                double l[3], z = 0, r = 0, g = 0, b = 0;
                uint32_t src;

                seen = true;
                for (i = 0; i < 3; i++) {
                    int v = o[i];

                    l[i] = (double)e[i] / (double)area;
                    z += l[i] * s->tri_z[v];
                    r += l[i] * (int32_t)s->tri_r[v];
                    g += l[i] * (int32_t)s->tri_g[v];
                    b += l[i] * (int32_t)s->tri_b[v];
                }
                src = cvar ? ffb_color_byte(r) | ffb_color_byte(g) << 8 |
                             ffb_color_byte(b) << 16
                           : fg;
                if (pp.blendc) {
                    uint32_t alpha = fg & 0xff000000;

                    if (pp.xs != PPC_XS_CONST) {
                        double a = l[0] * (int32_t)s->tri_a[o[0]] +
                                   l[1] * (int32_t)s->tri_a[o[1]] +
                                   l[2] * (int32_t)s->tri_a[o[2]];

                        alpha = ffb_color_byte(a) << 24;
                    }
                    src = (src & 0x00ffffff) | alpha;
                }
                ffb_pp_put(s, &pp, py * FFB_STRIDE + px, src,
                           z <= 0 ? 0 : MIN((uint64_t)z >> 2, FFB_Z_MASK));
            } else if (seen && !aux) {
                break;
            }
            e[0] -= step[0];
            e[1] -= step[1];
            e[2] -= step[2];
        }
    }
    ffb_dirty_lines(s, pp.bufs, ymin, ymax - ymin + 1);
}

/*
 * The open drivers specify the AA drawops and vertex formats, but do not
 * expose the coverage table. Use linear weights across a line's minor
 * axis and separable weights for a one-pixel dot.
 */
static void ffb_aa_pixel(FFBState *s, const FFBPP *pp, int x, int y,
                         uint32_t src, uint32_t z, unsigned weight)
{
    unsigned coverage = (weight * 255 + 0x8000) >> 16;

    if (coverage && !ffb_clipped(s, x, y)) {
        ffb_pp_put_coverage(s, pp, y * FFB_STRIDE + x, src, z, coverage);
    }
}

static void ffb_aadot(FFBState *s, int32_t x, int32_t y)
{
    int64_t adjusted_y = (int64_t)y - 0x2000;
    int px = x >> 16, py = adjusted_y >> 16;
    unsigned fx = x & 0xffff, fy = adjusted_y & 0xffff;
    uint32_t src = s->fbc_regs[FBC_FG / 4];
    uint32_t z = MIN(s->fbc_regs[FBC_Z / 4] >> 2, FFB_Z_MASK);
    FFBPP pp;
    FFBDepthCue cue;

    ffb_pp_prepare_3d(s, &pp, &cue);
    for (int row = 0; row < 2; row++) {
        unsigned wy = row ? fy : 0x10000 - fy;

        ffb_aa_pixel(s, &pp, px, py + row, src, z,
                     ((uint64_t)(0x10000 - fx) * wy) >> 16);
        ffb_aa_pixel(s, &pp, px + 1, py + row, src, z,
                     ((uint64_t)fx * wy) >> 16);
    }
    ffb_dirty_lines(s, pp.bufs, py, 2);
}

/*
 * DDLINE: a line of a pixel's width between two vertices given as for a
 * triangle (16.16 X and Y, colours and Z), RYF, RXF starting a line and
 * Y, X drawing one from the last vertex (a strip goes on with Y, X). One
 * pixel for each column (or row, when steeper) the line crosses, nearest
 * to it at the sample point; the last one is left out, as OpenGL leaves
 * it, so a strip draws each joint once. Colours and Z are interpolated
 * along it and the Z test applies as for triangles. Line patterns (LPAT)
 * are not modelled. AALINE uses the same vertex stream and sample
 * positions, and distributes coverage across the minor axis.
 */
static void ffb_3dline(FFBState *s, bool aa)
{
    /* Y less 1/8: the rows' sample points are then whole numbers */
    int64_t x0 = s->tri_x[0], y0 = (int64_t)s->tri_y[0] - 0x2000;
    int64_t x1 = s->tri_x[1], y1 = (int64_t)s->tri_y[1] - 0x2000;
    int64_t dx, dy;
    bool cvar = (s->fbc_regs[FBC_PPC / 4] & PPC_CS_MASK) != PPC_CS_CONST;
    bool xmajor;
    int64_t a, b, step, i;
    int ylo = FFB_LINES, yhi = -1;
    FFBPP pp;
    FFBDepthCue cue;

    dx = x1 - x0;
    dy = y1 - y0;
    xmajor = llabs(dx) >= llabs(dy);
    if (dx == 0 && dy == 0) {
        return;
    }
    if (s->fbc_regs[FBC_LPAT / 4]) {
        qemu_log_mask(LOG_UNIMP, "ffb: line pattern 0x%x not implemented\n",
                      s->fbc_regs[FBC_LPAT / 4]);
    }
    trace_ffb_triangle(x0 >> 16, y0 >> 16, x1 >> 16, y1 >> 16, -1, -1,
                       s->fbc_regs[FBC_FBC / 4], s->fbc_regs[FBC_CMP / 4]);
    ffb_pp_prepare_3d(s, &pp, &cue);
    /*
     * the whole numbers along the major axis from the start (in) to the end
     * (out): a pixel's sample point is on its whole number
     */
    if (xmajor) {
        a = x0;
        b = x1;
    } else {
        a = y0;
        b = y1;
    }
    if (b > a) {
        step = 1;
        a = (a + 0xffff) >> 16;
        b = (b + 0xffff) >> 16;
    } else {
        step = -1;
        a >>= 16;
        b >>= 16;
    }
    for (i = a; i != b; i += step) {
        double t = xmajor ? (i * 65536.0 - x0) / dx
                          : (i * 65536.0 - y0) / dy;
        double z, r, g, bl;
        int64_t minor;
        int px, py;
        uint32_t src, depth;

        t = MIN(MAX(t, 0.0), 1.0);
        minor = xmajor ? y0 + (int64_t)(t * dy) : x0 + (int64_t)(t * dx);
        minor += aa ? 0 : 0x8000;
        px = xmajor ? i : minor >> 16;
        py = xmajor ? minor >> 16 : i;
        if (!aa && ffb_clipped(s, px, py)) {
            continue;
        }
        z = s->tri_z[0] + t * ((double)s->tri_z[1] - s->tri_z[0]);
        r = (int32_t)s->tri_r[0] +
            t * ((double)(int32_t)s->tri_r[1] - (int32_t)s->tri_r[0]);
        g = (int32_t)s->tri_g[0] +
            t * ((double)(int32_t)s->tri_g[1] - (int32_t)s->tri_g[0]);
        bl = (int32_t)s->tri_b[0] +
             t * ((double)(int32_t)s->tri_b[1] - (int32_t)s->tri_b[0]);
        src = cvar ? ffb_color_byte(r) | ffb_color_byte(g) << 8 |
                     ffb_color_byte(bl) << 16
                   : s->fbc_regs[FBC_FG / 4];
        depth = z <= 0 ? 0 : MIN((uint64_t)z >> 2, FFB_Z_MASK);
        if (aa) {
            unsigned fraction = minor & 0xffff;

            ffb_aa_pixel(s, &pp, px, py, src, depth, 0x10000 - fraction);
            ffb_aa_pixel(s, &pp, px + !xmajor, py + xmajor, src, depth,
                         fraction);
        } else {
            ffb_pp_put(s, &pp, py * FFB_STRIDE + px, src, depth);
        }
        ylo = MIN(ylo, py);
        yhi = MAX(yhi, py + (aa && xmajor));
    }
    if (yhi >= ylo) {
        ffb_dirty_lines(s, pp.bufs, ylo, yhi - ylo + 1);
    }
}

/* One line of a glyph: FONTW pixels from the top bits of val */
static void ffb_font(FFBState *s, uint32_t val)
{
    uint32_t xy = s->fbc_regs[FBC_FONTXY / 4];
    uint32_t inc = s->fbc_regs[FBC_FONTINC / 4];
    int y = (int16_t)(xy >> 16);
    int x = (int16_t)xy;
    int w = s->fbc_regs[FBC_FONTW / 4] & 0x3f;
    bool opaque = (s->fbc_regs[FBC_PPC / 4] & PPC_TBE_MASK) !=
                  PPC_TBE_TRANSPARENT;
    int i;
    FFBPP pp;

    if (w > 32) {
        w = 32;
    }
    ffb_pp_prepare(s, &pp);
    for (i = 0; i < w; i++) {
        bool on = val & (0x80000000u >> i);

        if ((on || opaque) && !ffb_clipped(s, x + i, y)) {
            ffb_pp_put(s, &pp, y * FFB_STRIDE + x + i,
                       s->fbc_regs[(on ? FBC_FG : FBC_BG) / 4], pp.constz);
        }
    }
    ffb_dirty_lines(s, pp.bufs, y, 1);
    y += (int16_t)(inc >> 16);
    x += (int16_t)inc;
    s->fbc_regs[FBC_FONTXY / 4] = ((uint32_t)(y & 0xffff) << 16) | (x & 0xffff);
}

static void ffb_vint_write(FFBState *s, uint32_t val);
static uint32_t ffb_vint_read(FFBState *s);

static uint64_t ffb_fbc_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val;

    switch (addr) {
    case FBC_UCSR:
        val = UCSR_FIFO_FREE | (s->fbc_regs[FBC_UCSR / 4] & UCSR_ERRORS) |
              ffb_vint_read(s);
        break;
    case FBC_AFB_FEM:
        val = 0;
        break;
    case FBC_DEVID:
        val = FBC_DEVID_FFB2P;
        break;
    default:
        val = s->fbc_regs[(addr & (FFB_REGS_SIZE - 1)) / 4];
        break;
    }
    trace_ffb_fbc_read(addr, val);
    return val;
}

/*
 * PPC and FBC are fields of two bits (FBC's write buffers three, in the top
 * nibble) where 00 leaves the field as it was: a driver writes only the
 * fields it changes.
 */
static uint32_t ffb_merge_fields(uint32_t old, uint32_t val, int top)
{
    int sh;

    for (sh = 0; sh < top; sh += 2) {
        if (val & (3u << sh)) {
            old = (old & ~(3u << sh)) | (val & (3u << sh));
        }
    }
    if (top < 32 && (val >> top)) {
        old = (old & ((1u << top) - 1)) | (val & ~((1u << top) - 1));
    }
    return old;
}

static void ffb_fbc_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    FFBState *s = opaque;
    unsigned drawop;

    trace_ffb_fbc_write(addr, val);
    switch (addr) {
    case FBC_UCSR:
        /* writing an error bit clears it */
        s->fbc_regs[FBC_UCSR / 4] &= ~(val & UCSR_ERRORS);
        ffb_vint_write(s, val);
        return;
    case FBC_FONT:
        ffb_font(s, val);
        return;
    case FBC_DEVID:
    case FBC_AFB_FEM:
        return;
    case FBC_PPC:
        s->fbc_regs[FBC_PPC / 4] = ffb_merge_fields(s->fbc_regs[FBC_PPC / 4],
                                                    val, 24);
        return;
    case FBC_FBC:
        s->fbc_regs[FBC_FBC / 4] = ffb_merge_fields(s->fbc_regs[FBC_FBC / 4],
                                                    val, 28);
        return;
    case FBC_RAWSTENCILCTL:
        /*
         * On FFB2+ a regular STENCILCTL write fails to reach buffer C.
         * Drivers select C and send the 3DRAM-III load bit through this
         * register to program the control word.
         */
        if ((val & FFB_STENCIL_LOAD) && !ffb_res_high(s) &&
            (ffb_write_buffers(s) & FBCR_WB_C)) {
            s->stencilctl_c = val;
        }
        break;
    case FBC_DRAWOP:
        s->poly_n = 0;
        break;
    case FBC_FBCFG0:
        ffb_write_fbcfg0(s, val);
        return;
    }
    s->fbc_regs[(addr & (FFB_REGS_SIZE - 1)) / 4] = val;
    drawop = s->fbc_regs[FBC_DRAWOP / 4] & 0xff;
    if (drawop == DRAWOP_TRIANGLE) {
        switch (addr) {
        case FBC_RXF:
            s->tri_n = 0;
            ffb_tri_vertex(s, FBC_RYF, val, false);
            break;
        case FBC_X:
        case FBC_DMXF:
            ffb_tri_vertex(s, addr == FBC_X ? FBC_Y : FBC_DMYF, val,
                           addr == FBC_DMXF);
            if (s->tri_n == 3) {
                ffb_triangle(s);
            }
            break;
        }
        return;
    }
    if (drawop == DRAWOP_DDLINE || drawop == DRAWOP_AALINE) {
        switch (addr) {
        case FBC_RXF:
            s->tri_n = 0;
            ffb_tri_vertex(s, FBC_RYF, val, false);
            break;
        case FBC_X:
        case FBC_DMXF:
            if (s->tri_n == 2) {
                /* a strip: the end of the last line starts this one */
                s->tri_n = 1;
                s->tri_x[0] = s->tri_x[1];
                s->tri_y[0] = s->tri_y[1];
                s->tri_z[0] = s->tri_z[1];
                s->tri_r[0] = s->tri_r[1];
                s->tri_g[0] = s->tri_g[1];
                s->tri_b[0] = s->tri_b[1];
            }
            ffb_tri_vertex(s, addr == FBC_X ? FBC_Y : FBC_DMYF, val, false);
            if (s->tri_n == 2) {
                ffb_3dline(s, drawop == DRAWOP_AALINE);
            }
            break;
        }
        return;
    }
    if (drawop == DRAWOP_AADOT && addr == FBC_X) {
        ffb_aadot(s, val, s->fbc_regs[FBC_Y / 4]);
        return;
    }
    if (addr == FBC_RXF || addr == FBC_X || addr == FBC_DMXF) {
        qemu_log_mask(LOG_UNIMP, "ffb: drawop 0x%x not implemented\n",
                      s->fbc_regs[FBC_DRAWOP / 4]);
        return;
    }
    if ((s->fbc_regs[FBC_DRAWOP / 4] & 0xff) == DRAWOP_POLYGON) {
        switch (addr) {
        case FBC_BX:
            ffb_poly_vertex(s, FBC_BY, val);
            break;
        case FBC_BW:
            ffb_poly_vertex(s, FBC_BH, val);
            break;
        case FBC_EBX:
            ffb_poly_vertex(s, FBC_EBY, val);
            trace_ffb_draw(DRAWOP_POLYGON, s->poly_x[0], s->poly_y[0],
                           s->poly_n, 0, s->fbc_regs[FBC_PPC / 4],
                           s->fbc_regs[FBC_FBC / 4], s->fbc_regs[FBC_ROP / 4]);
            ffb_polygon(s);
            break;
        }
        return;
    }
    if (addr == FBC_BX &&
        (s->fbc_regs[FBC_DRAWOP / 4] & 0xff) == DRAWOP_FASTFILL) {
        trace_ffb_draw(DRAWOP_FASTFILL, (int16_t)s->fbc_regs[FBC_DX / 4],
                       (int16_t)s->fbc_regs[FBC_DY / 4], val,
                       s->fbc_regs[FBC_BH / 4], s->fbc_regs[FBC_PPC / 4],
                       s->fbc_regs[FBC_FBC / 4], s->fbc_regs[FBC_ROP / 4]);
        ffb_fastfill(s, FBC_BX);
        return;
    }
    if (addr == FBC_BW) {
        trace_ffb_draw(s->fbc_regs[FBC_DRAWOP / 4],
                       (int16_t)s->fbc_regs[FBC_BX / 4],
                       (int16_t)s->fbc_regs[FBC_BY / 4],
                       s->fbc_regs[FBC_BW / 4], s->fbc_regs[FBC_BH / 4],
                       s->fbc_regs[FBC_PPC / 4], s->fbc_regs[FBC_FBC / 4],
                       s->fbc_regs[FBC_ROP / 4]);
        switch (s->fbc_regs[FBC_DRAWOP / 4] & 0xff) {
        case DRAWOP_DOT:
            ffb_dirty_lines(s, ffb_dot(s, (int16_t)val,
                                       (int16_t)s->fbc_regs[FBC_BH / 4]),
                            (int16_t)s->fbc_regs[FBC_BH / 4], 1);
            break;
        case DRAWOP_BRLINECAP:
        case DRAWOP_BRLINEOPEN:
            ffb_line(s, (s->fbc_regs[FBC_DRAWOP / 4] & 0xff) ==
                        DRAWOP_BRLINECAP);
            break;
        case DRAWOP_RECTANGLE:
            ffb_fill(s);
            break;
        case DRAWOP_FASTFILL:
            /* started by BX, BLOCK also by BW */
            if (s->fbc_regs[FBC_BY / 4] == FASTFILL_BLOCK) {
                ffb_fastfill(s, FBC_BW);
            }
            break;
        case DRAWOP_BCOPY:
        case DRAWOP_VSCROLL:
            ffb_copy(s);
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "ffb: drawop 0x%x not implemented\n",
                          s->fbc_regs[FBC_DRAWOP / 4]);
            break;
        }
    }
}

static const MemoryRegionOps ffb_fbc_ops = {
    .read = ffb_fbc_read,
    .write = ffb_fbc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * The vertical retrace interrupt, the kernel set's register 0x900 (found by
 * tracing Solaris's ffb driver; the open drivers don't use it): bit 3
 * enables the interrupt, bit 2 says a retrace came since it was cleared
 * (by writing it 1). While both are on, the card's interrupt line to the
 * Sabre (the UPA64S graphics ino, 0x33) is up. Solaris waits for it in
 * FBIOVERTICAL (100 ms at a time, ten times) before each of Sun OpenGL's
 * buffer swaps: without it every swap took a second.
 */
#define KREG_VINT           0x900
#define KREG_VINT_SEEN      0x4
#define KREG_VINT_ENABLE    0x8
#define KREG_VINT_MASK      (KREG_VINT_SEEN | KREG_VINT_ENABLE)

static uint32_t ffb_pll_hz(uint32_t pll);
static int ffb_pixels_per_clock(FFBState *s);

/*
 * A frame's time from the timing generator and the pixel clock (the mode's
 * refresh), or 66 Hz's while they make no picture
 */
static int64_t ffb_frame_ns(FFBState *s)
{
    uint64_t ht = ((uint64_t)s->dac_timing[TG_HSS] + 1) *
                  ffb_pixels_per_clock(s);
    uint64_t vt = (uint64_t)s->dac_timing[TG_VSS] + 1;
    uint64_t hz = ffb_pll_hz(s->dac_ppll);
    int64_t ns = 0;

    /* Bound the product of the guest-writable timing values. */
    if ((s->dac_timing[0] & DAC_TGEN_TGE) && hz &&
        ht <= UINT16_MAX && vt <= UINT16_MAX) {
        ns = ht * vt * NANOSECONDS_PER_SECOND / hz;
    }

    /* between 30 and 200 Hz, else the generator is being set up */
    if (ns < NANOSECONDS_PER_SECOND / 200 || ns > NANOSECONDS_PER_SECOND / 30) {
        ns = NANOSECONDS_PER_SECOND / 66;
    }
    return ns;
}

static void ffb_vbl_update(FFBState *s)
{
    bool en = s->kregs[KREG_VINT / 4] & KREG_VINT_ENABLE;
    bool line = en && s->vbl_seen;

    if (line != s->vbl_line) {
        s->vbl_line = line;
        qemu_set_irq(s->vbl_irq, line);
    }
    /* waiting for the next retrace: the timer at its time */
    if (!en || s->vbl_seen) {
        timer_del(s->vbl_timer);
    } else if (!timer_pending(s->vbl_timer)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        int64_t frame = ffb_frame_ns(s);

        timer_mod(s->vbl_timer, now - now % frame + frame);
    }
}

static void ffb_vbl_tick(void *opaque)
{
    FFBState *s = opaque;

    s->vbl_seen = true;
    ffb_vbl_update(s);
}

/*
 * The two bits as the guest writes them, through the kernel set or through
 * the user set's UCSR:
 *   10  on (Solaris 2.6 and 7, when the X server waits for a retrace)
 *   01  off, and a retrace that came is forgotten (their handler)
 *   11  on, and a retrace that came is forgotten (Solaris 8 and later)
 *   00  with bit 0: off. Without it, a write for the register's other bits,
 *       which leaves the interrupt as it is.
 */
static void ffb_vint_write(FFBState *s, uint32_t val)
{
    if (!(val & (KREG_VINT_MASK | 1))) {
        return;
    }
    s->kregs[KREG_VINT / 4] &= ~KREG_VINT_MASK;
    s->kregs[KREG_VINT / 4] |= val & KREG_VINT_ENABLE;
    if (val & KREG_VINT_SEEN) {
        s->vbl_seen = false;
    }
    ffb_vbl_update(s);
}

static uint32_t ffb_vint_read(FFBState *s)
{
    return (s->kregs[KREG_VINT / 4] & KREG_VINT_ENABLE) |
           (s->vbl_seen ? KREG_VINT_SEEN : 0);
}

/* The kernel registers: kept, the configuration ones read back */
static uint64_t ffb_kreg_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val = s->kregs[(addr & (FFB_REGS_SIZE - 1)) / 4];

    if ((addr & (FFB_REGS_SIZE - 1)) == KREG_VINT) {
        val = (val & ~KREG_VINT_MASK) | ffb_vint_read(s);
    }
    trace_ffb_kreg_read(addr, val);
    return val;
}

static void ffb_kreg_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    FFBState *s = opaque;

    trace_ffb_kreg_write(addr, val);
    if ((addr & (FFB_REGS_SIZE - 1)) == KREG_VINT) {
        s->kregs[KREG_VINT / 4] = (val & ~KREG_VINT_MASK) |
                                  (s->kregs[KREG_VINT / 4] & KREG_VINT_ENABLE);
        ffb_vint_write(s, val);
        return;
    }
    s->kregs[(addr & (FFB_REGS_SIZE - 1)) / 4] = val;
    if (addr == FBC_FBCFG0) {
        ffb_write_fbcfg0(s, val);
    }
}

static const MemoryRegionOps ffb_kreg_ops = {
    .read = ffb_kreg_read,
    .write = ffb_kreg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- DAC --------------------------------------------------------------- */

static void ffb_dac_check_truecolor(FFBState *s)
{
    int i;

    s->truecolor = true;
    s->buffer_b = false;
    for (i = 0; i < 64; i++) {
        if (!(s->dac_apwlut[i] & WLUT_TRUECOLOR)) {
            s->truecolor = false;
        }
        if (s->dac_apwlut[i] & WLUT_BUFFER_B) {
            s->buffer_b = true;
        }
    }
    s->redraw = true;
}

static uint32_t *ffb_dac_reg(FFBState *s, uint32_t a)
{
    if (a >= DAC_CLUT && a < DAC_CLUT_END) {
        return &s->dac_clut[a - DAC_CLUT];
    }
    if (a >= DAC_SOVWLUT && a < DAC_SOVWLUT + 4) {
        return &s->dac_sovwlut[a - DAC_SOVWLUT];
    }
    /* the active overlay lookups (0x3210) sit among these, unreachable */
    if (a >= DAC_SPWLUT && a < DAC_SPWLUT + 64) {
        return &s->dac_spwlut[a - DAC_SPWLUT];
    }
    if (a >= DAC_APWLUT && a < DAC_APWLUT + 64) {
        return &s->dac_apwlut[a - DAC_APWLUT];
    }
    if (a >= DAC_TGEN && a < DAC_TIMING_END) {
        return &s->dac_timing[a - DAC_TGEN];
    }
    switch (a) {
    case DAC_PPLL:      return &s->dac_ppll;
    case DAC_GPLL:      return &s->dac_gpll;
    case DAC_PFCTRL:    return &s->dac_pfctrl;
    case DAC_UCTRL:     return &s->dac_uctrl;
    case DAC_WTCTRL:    return &s->dac_wtctrl;
    case DAC_TMCTRL:    return &s->dac_tmctrl;
    case DAC_TCOLORKEY: return &s->dac_tcolorkey;
    case DAC_WAMASK:    return &s->dac_wamask;
    case DAC_SANAL:     return &s->dac_sanal;
    case DAC_DACCTRL:   return &s->dac_dacctrl;
    case DAC_MPDATA:    return &s->dac_mpdata;
    }
    return NULL;
}

static uint32_t *ffb_cur_reg(FFBState *s, uint32_t a)
{
    if (a < DAC_CUR_CTRL) {
        return &s->cur_bits[a >> 7][a & 0x7f];
    }
    if (a == DAC_CUR_CTRL) {
        return &s->cur_ctrl;
    }
    if (a >= DAC_CUR_COLOR && a < DAC_CUR_COLOR + 3) {
        return &s->cur_color[a - DAC_CUR_COLOR];
    }
    if (a == DAC_CUR_POS) {
        return &s->cur_pos;
    }
    return NULL;
}

static uint64_t ffb_dac_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t *r, val = 0;

    switch (addr) {
    case DAC_TYPE:
        return s->dac_addr;
    case DAC_TYPE2:
        return s->dac_addr2;
    case DAC_VALUE:
        r = ffb_dac_reg(s, s->dac_addr);
        if (s->dac_addr == DAC_DID) {
            val = DAC_DID_PAC2;
        } else if (s->dac_addr == DAC_MPSENSE) {
            /* nothing on the monitor's DDC lines but our own levels */
            val = s->dac_mpdata & 3;
        } else if (s->dac_addr == DAC_TGEN + TG_TVC) {
            /* the line, for who waits for the vertical blank */
            int64_t frame = ffb_frame_ns(s);
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % frame;

            val = now * ((uint64_t)s->dac_timing[TG_VSS] + 1) / frame;
        } else if (r) {
            val = *r;
            if (s->dac_addr == DAC_UCTRL) {
                val |= DAC_UCTRL_MANREV;
            }
        }
        trace_ffb_dac_read(s->dac_addr, val);
        s->dac_addr = (s->dac_addr + 1) & 0xffff;
        return val;
    case DAC_VALUE2:
        r = ffb_cur_reg(s, s->dac_addr2);
        if (r) {
            val = *r;
        }
        trace_ffb_cursor_read(s->dac_addr2, val);
        s->dac_addr2 = (s->dac_addr2 + 1) & 0xfff;
        return val;
    }
    return 0;
}

static void ffb_dac_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    FFBState *s = opaque;
    uint32_t *r;

    switch (addr) {
    case DAC_TYPE:
        s->dac_addr = val & 0xffff;
        return;
    case DAC_TYPE2:
        s->dac_addr2 = val & 0xfff;
        return;
    case DAC_VALUE:
        trace_ffb_dac_write(s->dac_addr, val);
        r = ffb_dac_reg(s, s->dac_addr);
        if (s->dac_addr == DAC_WTCTRL) {
            if (val & DAC_WTCTRL_TCMD) {
                /* the shadow window lookups become the active ones */
                memcpy(s->dac_apwlut, s->dac_spwlut, sizeof(s->dac_apwlut));
                memcpy(s->dac_aovwlut, s->dac_sovwlut,
                       sizeof(s->dac_aovwlut));
                ffb_dac_check_truecolor(s);
            }
            s->dac_wtctrl = val & ~(DAC_WTCTRL_TCMD | 1);
        } else if (r) {
            *r = val;
            if (timer_pending(s->vbl_timer) &&
                (r == &s->dac_ppll || r == &s->dac_pfctrl ||
                 r == &s->dac_timing[0] || r == &s->dac_timing[TG_HSS] ||
                 r == &s->dac_timing[TG_VSS])) {
                timer_del(s->vbl_timer);
                ffb_vbl_update(s);
            }
            if (s->dac_addr >= DAC_APWLUT && s->dac_addr < DAC_APWLUT + 64) {
                ffb_dac_check_truecolor(s);
            } else if (s->dac_addr < DAC_SOVWLUT ||
                       (s->dac_addr >= DAC_TMCTRL &&
                        s->dac_addr <= DAC_WAMASK) ||
                       s->dac_addr == DAC_TGEN) {
                s->redraw = true;
            }
        }
        s->dac_addr = (s->dac_addr + 1) & 0xffff;
        return;
    case DAC_VALUE2:
        trace_ffb_cursor_write(s->dac_addr2, val);
        r = ffb_cur_reg(s, s->dac_addr2);
        if (r) {
            *r = val;
        }
        s->dac_addr2 = (s->dac_addr2 + 1) & 0xfff;
        return;
    }
}

static const MemoryRegionOps ffb_dac_ops = {
    .read = ffb_dac_read,
    .write = ffb_dac_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- PROM and strapping ------------------------------------------------ */

static uint64_t ffb_prom_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint64_t val = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        val = (val << 8) | (addr + i < s->rom_len ? s->rom[addr + i] : 0);
    }
    return val;
}

static void ffb_prom_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "ffb: write to the PROM at 0x%" HWADDR_PRIx
                  "\n", addr);
}

static const MemoryRegionOps ffb_prom_ops = {
    .read = ffb_prom_read,
    .write = ffb_prom_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static uint64_t ffb_exp_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t val = addr == 0 ? FFB_STRAP_CREATOR3D : 0;

    trace_ffb_exp_read(addr, val);
    return val;
}

static void ffb_exp_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
}

static const MemoryRegionOps ffb_exp_ops = {
    .read = ffb_exp_read,
    .write = ffb_exp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- the frame buffer views -------------------------------------------- */

/*
 * dfb8 and sfb8: one byte per pixel; which byte is the lane. The X lane of
 * sfb8 is the overlay where FBC's window mode and buffer say so; that of
 * dfb8, the dumb view, is always the window IDs here.
 */
static const int ffb_lane_shift[4] = { 0, 8, 16, 24 };   /* r, g, b, x */

/* Reads through the smart views see the overlay, not the window IDs */
static bool ffb_reads_overlay(FFBState *s)
{
    unsigned rb = (s->fbc_regs[FBC_FBC / 4] >> FBCR_RB_SHIFT) & 3;

    return rb <= 1 && ffb_x_separate(s);
}

static uint64_t ffb_fb8_read_common(FFBState *s, hwaddr addr, unsigned size,
                                    bool smart)
{
    int shift = ffb_lane_shift[addr / FFB_LANE_SIZE];
    uint32_t idx = addr % FFB_LANE_SIZE;
    bool overlay = smart && shift == 24 && ffb_reads_overlay(s);
    uint64_t val = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        uint32_t p = overlay ? ffb_get_overlay(s, idx + i)
                             : ffb_get(s, idx + i);

        val = (val << 8) | ((p >> shift) & 0xff);
    }
    trace_ffb_view_read(smart ? "sfb8" : "dfb8", addr, size, val);
    return val;
}

static uint64_t ffb_dfb8_read(void *opaque, hwaddr addr, unsigned size)
{
    return ffb_fb8_read_common(opaque, addr, size, false);
}

static uint64_t ffb_sfb8_read(void *opaque, hwaddr addr, unsigned size)
{
    return ffb_fb8_read_common(opaque, addr, size, true);
}

static void ffb_fb8_write_common(FFBState *s, hwaddr addr, uint64_t val,
                                 unsigned size, bool smart)
{
    int shift = ffb_lane_shift[addr / FFB_LANE_SIZE];
    uint32_t idx = addr % FFB_LANE_SIZE;
    uint32_t mask = 0xffu << shift;
    uint32_t om = 0;
    unsigned i;

    trace_ffb_view_write(smart ? "sfb8" : "dfb8", addr, size, val);
    if (smart) {
        uint32_t xm = s->fbc_regs[FBC_XPMASK / 4] << 24;

        /* with XE 11 the window IDs go through the WID plane mask */
        if ((s->fbc_regs[FBC_FBC / 4] & FBCR_XE_MASK) == FBCR_XE_WIDPMASK) {
            xm = ffb_x_mask(s);
        }
        if (shift == 24 && ffb_x_separate(s)) {
            if (ffb_write_buffers(s) & FBCR_WB_A) {
                om = s->fbc_regs[FBC_XPMASK / 4] << 24;
            }
            if (!(ffb_write_buffers(s) & FBCR_WB_B)) {
                xm = 0;
            }
        }
        mask &= (s->fbc_regs[FBC_PMASK / 4] & 0x00ffffff) | xm;
    }
    for (i = 0; i < size; i++) {
        uint32_t b = (val >> ((size - 1 - i) * 8)) & 0xff;
        uint32_t old = ffb_get(s, idx + i);
        uint32_t new = (old & ~mask) | ((b << shift) & mask);

        if (smart) {
            ffb_store(s, idx + i, old, new, mask & 0x00ffffff);
        } else if (new != old) {
            /* the dumb view: no server moves a window with it */
            ffb_put(s, idx + i, new);
        }
        if (om) {
            ffb_put_overlay(s, idx + i, b << 24, om);
        }
    }
    ffb_dirty(s, FBCR_WB_A | (om ? FBCR_WB_B : 0), idx, size);
}

static void ffb_dfb8_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    ffb_fb8_write_common(opaque, addr, val, size, false);
}

static void ffb_sfb8_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    ffb_fb8_write_common(opaque, addr, val, size, true);
}

static const MemoryRegionOps ffb_dfb8_ops = {
    .read = ffb_dfb8_read,
    .write = ffb_dfb8_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps ffb_sfb8_ops = {
    .read = ffb_sfb8_read,
    .write = ffb_sfb8_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * dfb24: the colour bytes of 32 bit pixels; the X byte is left alone. A
 * byte or halfword reaches only the bytes of the pixel it addresses, as
 * the UPA bus's byte mask does: Linux's ffb driver goes through this view
 * a byte at a time in read() and write() on /dev/fb0 (fb_io_write() and
 * sbus_memcpy_toio()).
 */
static uint64_t ffb_dfb24_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    int shift = (4 - (addr & 3) - size) * 8;
    uint32_t val = ((ffb_get(s, addr / 4) & 0x00ffffff) >> shift) &
                   MAKE_64BIT_MASK(0, size * 8);

    trace_ffb_view_read("dfb24", addr, size, val);
    return val;
}

static void ffb_dfb24_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    FFBState *s = opaque;
    int shift = (4 - (addr & 3) - size) * 8;
    uint32_t mask = MAKE_64BIT_MASK(shift, size * 8) & 0x00ffffff;
    uint32_t old = ffb_get(s, addr / 4);
    uint32_t new = (old & ~mask) | ((val << shift) & mask);

    trace_ffb_view_write("dfb24", addr, size, val);
    if (new != old) {
        ffb_put(s, addr / 4, new);
        ffb_dirty(s, FBCR_WB_A, addr / 4, 1);
    }
}

static const MemoryRegionOps ffb_dfb24_ops = {
    .read = ffb_dfb24_read,
    .write = ffb_dfb24_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * sfb32 and sfb64: whole pixels through the pixel processor. With alpha
 * blending on and a constant colour, the top byte written is the alpha
 * of the foreground over what is there (what NetBSD's anti-aliased
 * console font uses).
 */
static void ffb_sfb_write(FFBState *s, uint32_t idx, uint32_t val)
{
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    uint32_t bufs;

    if ((ppc & PPC_ABE_MASK) == PPC_ABE_ENA &&
        (ppc & PPC_CS_MASK) == PPC_CS_CONST) {
        uint32_t fg = s->fbc_regs[FBC_FG / 4];
        uint32_t old = ffb_get(s, idx);
        uint32_t a = (val >> 24) & 0xff, res = 0;
        int sh;

        for (sh = 0; sh < 24; sh += 8) {
            uint32_t f = (fg >> sh) & 0xff, d = (old >> sh) & 0xff;

            res |= ((f * a + d * (255 - a) + 127) / 255) << sh;
        }
        bufs = ffb_pp_write(s, idx, res | (old & 0xff000000));
    } else {
        if ((ppc & PPC_CS_MASK) == PPC_CS_CONST) {
            val = (val & 0xff000000) |
                  (s->fbc_regs[FBC_FG / 4] & 0x00ffffff);
        }
        /* the data is also the Z written to buffer C, Z source variable */
        bufs = ffb_pp_write_z(s, idx, val, val);
    }
    ffb_dirty(s, bufs, idx, 1);
}

static void ffb_sfb32_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    trace_ffb_view_write("sfb32", addr, size, val);
    ffb_sfb_write(opaque, addr / 4, val);
}

/* Reads through the smart views come from the read buffer FBC picks */
static uint32_t ffb_sfb_read(FFBState *s, uint32_t idx)
{
    uint32_t val;
    unsigned rb = (s->fbc_regs[FBC_FBC / 4] >> FBCR_RB_SHIFT) & 3;

    if (ffb_res_high(s) && rb >= 2) {
        /* B is part of A; there is no buffer C */
        rb = rb == 2 ? 1 : 4;
    }
    switch (rb) {
    case 4:
        val = 0;
        break;
    case 2:
        val = (ffb_get(s, idx) & 0xff000000) |
              (ldl_be_p(ffb_pix_b(s, idx)) & 0x00ffffff);
        break;
    case 3:
        val = ldl_be_p(ffb_pix_c(s, idx));
        break;
    default:
        val = ffb_get(s, idx);
        if (ffb_reads_overlay(s)) {
            val = (val & 0x00ffffff) | ffb_get_overlay(s, idx);
        }
        break;
    }
    return val;
}

static uint64_t ffb_sfb32_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t val = ffb_sfb_read(opaque, addr / 4);

    trace_ffb_view_read("sfb32", addr, size, val);
    return val;
}

static const MemoryRegionOps ffb_sfb32_ops = {
    .read = ffb_sfb32_read,
    .write = ffb_sfb32_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * sfb64: one pixel in each 64 bit word, so lines of 16 KiB (the view is
 * twice sfb32's size). Sun OpenGL's Creator pipeline draws pixels
 * through it as a word whose low half is the colour, as written through
 * sfb32, and whose high half is 0. What the card does with the high
 * half is not modelled: it is ignored, and reads as 0.
 */
static void ffb_sfb64_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    trace_ffb_view_write("sfb64", addr, size, val);
    if (size == 8 || (addr & 4)) {
        ffb_sfb_write(opaque, addr / 8, val);
    }
}

static uint64_t ffb_sfb64_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = 0;

    if (size == 8 || (addr & 4)) {
        val = ffb_sfb_read(opaque, addr / 8);
    }
    trace_ffb_view_read("sfb64", addr, size, val);
    return val;
}

static const MemoryRegionOps ffb_sfb64_ops = {
    .read = ffb_sfb64_read,
    .write = ffb_sfb64_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static uint64_t ffb_unimp_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "ffb: read of 0x%" HWADDR_PRIx " (%u)\n",
                  addr, size);
    return 0;
}

static void ffb_unimp_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "ffb: write of 0x%" HWADDR_PRIx " (%u) = 0x%"
                  PRIx64 "\n", addr, size, val);
}

static const MemoryRegionOps ffb_unimp_ops = {
    .read = ffb_unimp_read,
    .write = ffb_unimp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- display ----------------------------------------------------------- */

/*
 * A pixel of buffer A (idx) as shown: its window lookup entry, from the X
 * byte's bits that the window address mask lets through, picks the buffer
 * whose colours are shown and how. Solaris's X server sets the mask to 0x1f
 * in window mode combined (its high resolution modes), where the X byte's
 * top bits are the overlay's; the PROM leaves it 0x3f, which XFree86's
 * sunffb relies on.
 */
static uint32_t ffb_color(FFBState *s, uint32_t p, uint32_t idx)
{
    uint32_t e, c;

    if (s->overlay) {
        uint32_t x = PIX_X(ffb_get_overlay(s, idx));

        e = s->dac_aovwlut[(PIX_X(p) >> 6) & (s->dac_wamask >> 8) & 3];
        if ((e & OVWLUT_TYPE) == OVWLUT_OPAQUE ||
            ((e & OVWLUT_TYPE) == OVWLUT_TRANSPARENT &&
             ((x ^ s->dac_tcolorkey) & s->dac_tmctrl & 0xff))) {
            c = s->dac_clut[WLUT_PTBL(e) * 256 + x];
            return rgb_to_pixel32(PIX_R(c), PIX_G(c), PIX_B(c));
        }
    }
    if (!s->truecolor || s->buffer_b) {
        e = s->dac_apwlut[PIX_X(p) & s->dac_wamask & 0x3f];
        if ((e & WLUT_BUFFER_B) && !ffb_res_high(s)) {
            p = (p & 0xff000000) | (ldl_be_p(ffb_pix_b(s, idx)) & 0x00ffffff);
        }
        if (!(e & WLUT_TRUECOLOR)) {
            uint8_t ci;

            switch (WLUT_PCS(e)) {
            case 0:
                ci = PIX_X(p);
                break;
            case 1:
                ci = PIX_R(p);
                break;
            case 2:
                ci = PIX_G(p);
                break;
            default:
                ci = PIX_B(p);
                break;
            }
            c = s->dac_clut[WLUT_PTBL(e) * 256 + ci];
            return rgb_to_pixel32(PIX_R(c), PIX_G(c), PIX_B(c));
        }
    }
    return rgb_to_pixel32(PIX_R(p), PIX_G(p), PIX_B(p));
}

/*
 * The DAC takes the top left of the image in sign-magnitude coordinates.
 * Xsun already subtracts the hotspot (e.g. 0x80018001 at the origin
 * with a hotspot of (1, 1)).
 */
static int ffb_cursor_coord(uint16_t pos)
{
    int magnitude = pos & 0xfff;

    return pos & 0x8000 ? -magnitude : magnitude;
}

static void ffb_draw_cursor(FFBState *s, uint8_t *d, int stride)
{
    int cx = ffb_cursor_coord(s->cur_pos);
    int cy = ffb_cursor_coord(s->cur_pos >> 16);
    int x, y;

    if ((s->cur_ctrl & 3) == 3) {
        return;
    }
    for (y = 0; y < CUR_SIZE; y++) {
        if (cy + y < 0 || cy + y >= s->height) {
            continue;
        }
        for (x = 0; x < CUR_SIZE; x++) {
            int w = y * 2 + x / 32, bit = 31 - (x % 32);
            int p0 = (s->cur_ctrl & 1) ? 0 : (s->cur_bits[0][w] >> bit) & 1;
            int p1 = (s->cur_ctrl & 2) ? 0 : (s->cur_bits[1][w] >> bit) & 1;
            int c = p0 | (p1 << 1);
            uint32_t col;

            if (!c || cx + x < 0 || cx + x >= s->width) {
                continue;
            }
            col = s->cur_color[c - 1];
            *(uint32_t *)(d + (cy + y) * stride + (cx + x) * 4) =
                rgb_to_pixel32(PIX_R(col), PIX_G(col), PIX_B(col));
        }
    }
}

/* ---- video modes ------------------------------------------------------- */

/* The PLL's frequency for a value of its control register */
static uint32_t ffb_pll_hz(uint32_t pll)
{
    static const uint8_t post[8] = { 1, 2, 4, 1, 8, 1, 1, 1 };
    uint32_t m = pll & 0x7f, d = (pll >> 7) & 0xf;

    return d ? (uint64_t)FFB_PLL_REF * m / d / post[(pll >> 11) & 7] : 0;
}

/*
 * The PLL control value nearest to a frequency, from the multipliers and
 * divisors the card's PROM uses (M 32 to 80, D 4 to 11, P 1, 2, 4 or 8)
 */
static uint32_t ffb_pll_value(uint32_t hz)
{
    static const uint32_t pbits[4] = { 0x0000, 0x0800, 0x1000, 0x2000 };
    uint32_t best = 0, bestdiff = UINT32_MAX;
    unsigned m, d, p;

    for (m = 32; m <= 80; m++) {
        for (d = 4; d <= 11; d++) {
            for (p = 0; p < 4; p++) {
                uint32_t v = FFB_PLL_ENABLE | pbits[p] | (d << 7) | m;
                uint32_t f = ffb_pll_hz(v);
                uint32_t diff = f > hz ? f - hz : hz - f;

                if (diff < bestdiff) {
                    bestdiff = diff;
                    best = v;
                }
            }
        }
    }
    return best;
}

/* Pixels per clock of the timing generator's horizontal counts */
static int ffb_pixels_per_clock(FFBState *s)
{
    return (s->dac_pfctrl & DAC_PFC_MASK) == DAC_PFC_821 ? 4 : 2;
}

/*
 * The mode the PROM leaves the card in: the DAC's PLL, pixel format, user
 * control and timing generator (as NetBSD's ffb_set_vmode converts a mode
 * to them: the blank and sync ends and starts counted from the start of
 * the sync pulse, horizontally in clocks), and FBCFG0's resolution.
 */
static void ffb_set_mode(FFBState *s, const FFBMode *m)
{
    bool high = ffb_mode_high(m);
    int x = high ? 4 : 2;
    uint32_t htotal = m->w + m->hfp + m->hsync + m->hbp;
    uint32_t vtotal = m->h + m->vfp + m->vsync + m->vbp;
    uint32_t *t = s->dac_timing;

    s->dac_ppll = ffb_pll_value(m->hz * htotal * vtotal);
    s->dac_pfctrl = high ? DAC_PFC_821 : DAC_PFC_421;
    s->dac_uctrl = DAC_UCTRL_OVERLAY | (high ? 0 : DAC_UCTRL_WMODE_S8);
    if (!high || s->hires_3d) {
        s->dac_uctrl |= DAC_UCTRL_DOUBLE;
    }
    t[TG_VBE] = m->vsync - 1 + m->vbp;
    t[TG_VBS] = t[TG_VBE] + m->h;
    t[TG_VSE] = m->vsync - 1;
    t[TG_VSS] = vtotal - 1;
    t[TG_HBE] = (m->hsync + m->hbp) / x - 1;
    t[TG_HBS] = (m->hsync + m->hbp + m->w) / x - 1;
    t[TG_HSE] = m->hsync / x - 1;
    t[TG_HSS] = htotal / x - 1;
    t[TG_HRE] = t[TG_HSS] - t[TG_HSE] - 1;
    t[TG_HCE] = t[TG_HBS] - 4;
    t[TG_HCS] = t[TG_HBE] - 4;
    ffb_write_fbcfg0(s, high ? FBCFG0_RES_HIGH : FBCFG0_RES_STD);
}

/*
 * The size of the picture the timing generator makes: from the end of the
 * blank to its start, horizontally in clocks of 2 or 4 pixels. A size the
 * buffer can't hold (the generator being set up, or off) is no size.
 */
static bool ffb_timing_size(FFBState *s, int *w, int *h)
{
    uint32_t *t = s->dac_timing;
    int hw = ((int)t[TG_HBS] - (int)t[TG_HBE]) * ffb_pixels_per_clock(s);
    int vh = (int)t[TG_VBS] - (int)t[TG_VBE];

    if (!(t[0] & DAC_TGEN_TGE) || hw < 64 || vh < 64 ||
        hw > FFB_STRIDE || vh > FFB_LINES) {
        return false;
    }
    *w = hw;
    *h = vh;
    return true;
}

/* The console takes the size the timing generator gives */
static void ffb_follow_timing(FFBState *s)
{
    int w, h;

    if (ffb_timing_size(s, &w, &h) && (w != s->width || h != s->height)) {
        trace_ffb_resize(w, h, ffb_pll_hz(s->dac_ppll));
        s->width = w;
        s->height = h;
        qemu_console_resize(s->con, w, h);
        s->redraw = true;
        ffb_unhold(s);
    }
}

/*
 * Whether some window can have an overlay: the DAC has it on, in window
 * mode separate 8, and one of its four lookups, which the top two bits of
 * the window ID choose, shows it
 */
static bool ffb_overlay_on(FFBState *s)
{
    bool on = false;

    for (int i = 0; i < ARRAY_SIZE(s->dac_aovwlut); i++) {
        on |= s->dac_aovwlut[i] & OVWLUT_TYPE;
    }
    return on && (s->dac_uctrl & DAC_UCTRL_OVERLAY) &&
           (s->dac_uctrl & DAC_UCTRL_WMODE) == DAC_UCTRL_WMODE_S8 &&
           !ffb_res_high(s);
}

/* Bring the surface up to date; ffb_update_display() tells the console */
static void ffb_render(FFBState *s)
{
    DisplaySurface *surface = qemu_console_surface(s->con);
    uint8_t *d = surface_data(surface);
    int stride = surface_stride(surface);
    bool video = (s->dac_timing[0] & DAC_TGEN_VIDE) &&
                 !(s->dac_uctrl & DAC_UCTRL_ABLANK);
    bool cursor = (s->cur_ctrl & 3) != 3;
    int cur_y = ffb_cursor_coord(s->cur_pos >> 16);
    bool shows_b = s->buffer_b && !ffb_res_high(s);
    g_autofree DirtyBitmapSnapshot *snap = NULL;
    g_autofree DirtyBitmapSnapshot *snap_b = NULL;
    int y;

    if (surface_bits_per_pixel(surface) != 32 ||
        surface_width(surface) != s->width ||
        surface_height(surface) != s->height) {
        return;
    }
    s->overlay = ffb_overlay_on(s);
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0,
               (hwaddr)FFB_STRIDE * 4 * s->height, DIRTY_MEMORY_VGA);
    if (shows_b) {
        snap_b = memory_region_snapshot_and_clear_dirty(&s->vram_b, 0,
                     (hwaddr)FFB_STRIDE * 4 * s->height, DIRTY_MEMORY_VGA);
    }
    for (y = 0; y < s->height; y++) {
        hwaddr off = (hwaddr)y * FFB_STRIDE * 4;
        bool dirty = s->redraw ||
            (cursor && y >= cur_y && y < cur_y + CUR_SIZE) ||
            (y >= s->cur_y_drawn && y < s->cur_y_drawn + CUR_SIZE) ||
            memory_region_snapshot_get_dirty(&s->vram, snap, off,
                                             s->width * 4) ||
            (shows_b &&
             memory_region_snapshot_get_dirty(&s->vram_b, snap_b, off,
                                              s->width * 4));

        if (dirty) {
            uint32_t *p = (uint32_t *)(d + y * stride);
            const uint8_t *src = s->v + off;
            int x;

            if (!video) {
                memset(p, 0, s->width * 4);
            } else {
                for (x = 0; x < s->width; x++) {
                    p[x] = ffb_color(s, ldl_be_p(src + x * 4),
                                     y * FFB_STRIDE + x);
                }
            }
            set_bit(y, s->rendered);
        }
    }
    if (video) {
        ffb_draw_cursor(s, d, stride);
    }
    s->redraw = false;
    s->cur_y_drawn = cursor ? cur_y : INT_MIN / 2;
}

static bool ffb_update_display(void *opaque)
{
    FFBState *s = opaque;
    int y, end;

    ffb_follow_timing(s);
    if (s->n_held &&
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->held_until) {
        ffb_unhold(s);
    }
    if (!s->n_held) {
        ffb_render(s);
    }
    for (y = find_first_bit(s->rendered, s->height); y < s->height;
         y = find_next_bit(s->rendered, s->height, end)) {
        end = find_next_zero_bit(s->rendered, s->height, y);
        qemu_console_update(s->con, 0, y, s->width, end - y);
    }
    bitmap_zero(s->rendered, FFB_LINES);
    return true;
}

static void ffb_invalidate_display(void *opaque)
{
    FFBState *s = opaque;

    s->redraw = true;
    /* the surface has the picture, if it waits for colours */
    bitmap_fill(s->rendered, FFB_LINES);
}

static const GraphicHwOps ffb_gfx_ops = {
    .invalidate = ffb_invalidate_display,
    .gfx_update = ffb_update_display,
};

/* ---- device ------------------------------------------------------------ */

/*
 * The FCode carries placeholders for the start mode (b(lit) 0x5a5a5a01
 * for the width, 0x5a5a5a02 for the height, 0x5a5a5a03 for the refresh),
 * filled in here; the FCode header's checksum (a 16 bit sum of everything
 * after the header) is fixed up afterwards.
 */
static void ffb_patch_fcode(uint8_t *rom, uint32_t len, const FFBMode *m)
{
    static const uint8_t ph[] = { 0x10, 0x5a, 0x5a, 0x5a };
    uint16_t sum = 0;
    uint32_t i;

    for (i = 0; i + sizeof(ph) + 1 <= len; i++) {
        if (!memcmp(rom + i, ph, sizeof(ph))) {
            switch (rom[i + 4]) {
            case 1:
                stl_be_p(rom + i + 1, m->w);
                break;
            case 2:
                stl_be_p(rom + i + 1, m->h);
                break;
            case 3:
                stl_be_p(rom + i + 1, m->hz);
                break;
            }
        }
    }
    for (i = 8; i < len; i++) {
        sum += rom[i];
    }
    if (len > 8) {
        stw_be_p(rom + 2, sum);
    }
}

static void ffb_realize(DeviceState *dev, Error **errp)
{
    FFBState *s = SUN_FFB(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Object *obj = OBJECT(dev);
    g_autofree char *fcode = NULL;

    s->mode = ffb_find_mode(s->cfg_width, s->cfg_height, s->cfg_refresh);
    if (!s->mode) {
        g_autoptr(GString) list = g_string_new(NULL);
        g_autofree char *rate = s->cfg_refresh ?
            g_strdup_printf("%u Hz", s->cfg_refresh) : g_strdup("any refresh");
        int i;

        for (i = 0; i < ARRAY_SIZE(ffb_modes); i++) {
            g_string_append_printf(list, "%s%ux%ux%u", i ? ", " : "",
                                   ffb_modes[i].w, ffb_modes[i].h,
                                   ffb_modes[i].hz);
        }
        error_setg(errp, "ffb: no video mode %ux%u at %s on a Creator3D; "
                   "it has %s", s->cfg_width, s->cfg_height, rate, list->str);
        return;
    }
    s->width = s->mode->w;
    s->height = s->mode->h;

    memory_region_init_io(&s->slot, obj, &ffb_unimp_ops, s, "ffb",
                          FFB_SLOT_SIZE);

    fcode = qemu_find_file(QEMU_FILE_TYPE_BIOS, FFB_ROM_FILE);
    if (fcode) {
        gchar *buf;
        gsize len;

        if (!g_file_get_contents(fcode, &buf, &len, NULL) ||
            len > FFB_PROM_SIZE) {
            warn_report("ffb: could not load prom '%s'", FFB_ROM_FILE);
        } else {
            s->rom = (uint8_t *)buf;
            s->rom_len = len;
            ffb_patch_fcode(s->rom, len, s->mode);
        }
    } else {
        warn_report("ffb: prom '%s' not found, the OpenBoot console will "
                    "not be on this card", FFB_ROM_FILE);
    }

    memory_region_init_io(&s->prom, obj, &ffb_prom_ops, s, "ffb.prom",
                          FFB_PROM_SIZE);
    memory_region_add_subregion(&s->slot, FFB_PROM, &s->prom);
    memory_region_init_io(&s->exp, obj, &ffb_exp_ops, s, "ffb.exp",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_EXP, &s->exp);
    memory_region_init_io(&s->dac, obj, &ffb_dac_ops, s, "ffb.dac",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_DAC, &s->dac);
    memory_region_init_io(&s->fbc, obj, &ffb_fbc_ops, s, "ffb.fbc",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_FBC, &s->fbc);
    memory_region_init_io(&s->kreg, obj, &ffb_kreg_ops, s, "ffb.kregs",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_KREG, &s->kreg);

    memory_region_init_ram(&s->vram, obj,
                           s->card_no ? "ffb1.vram" : "ffb.vram",
                           FFB_VRAM_SIZE, errp);
    if (*errp) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->v = memory_region_get_ram_ptr(&s->vram);
    /* buffers B and C are reached only through the pixel processor */
    memory_region_init_ram(&s->vram_b, obj,
                           s->card_no ? "ffb1.vram-b" : "ffb.vram-b",
                           FFB_VRAM_SIZE, errp);
    if (*errp) {
        return;
    }
    /* what is drawn in it shows when a window lookup picks it */
    memory_region_set_log(&s->vram_b, true, DIRTY_MEMORY_VGA);
    s->vb = memory_region_get_ram_ptr(&s->vram_b);
    memory_region_init_ram(&s->vram_c, obj,
                           s->card_no ? "ffb1.vram-c" : "ffb.vram-c",
                           FFB_VRAM_SIZE, errp);
    if (*errp) {
        return;
    }
    s->vc = memory_region_get_ram_ptr(&s->vram_c);
    /* dfb32 is the buffer itself */
    memory_region_add_subregion(&s->slot, FFB_DFB32, &s->vram);

    memory_region_init_io(&s->dfb8, obj, &ffb_dfb8_ops, s, "ffb.dfb8",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_DFB8, &s->dfb8);
    memory_region_init_io(&s->dfb24, obj, &ffb_dfb24_ops, s, "ffb.dfb24",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_DFB24, &s->dfb24);
    memory_region_init_io(&s->sfb8, obj, &ffb_sfb8_ops, s, "ffb.sfb8",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_SFB8, &s->sfb8);
    memory_region_init_io(&s->sfb32, obj, &ffb_sfb32_ops, s, "ffb.sfb32",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_SFB32, &s->sfb32);
    memory_region_init_io(&s->sfb64, obj, &ffb_sfb64_ops, s, "ffb.sfb64",
                          FFB_SFB64_SIZE);
    memory_region_add_subregion(&s->slot, FFB_SFB64, &s->sfb64);

    sysbus_init_mmio(sbd, &s->slot);
    sysbus_init_irq(sbd, &s->vbl_irq);
    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ffb_vbl_tick, s);

    s->con = qemu_graphic_console_create(dev, 0, &ffb_gfx_ops, s);
    qemu_console_resize(s->con, s->width, s->height);
}

static void ffb_unrealize(DeviceState *dev)
{
    FFBState *s = SUN_FFB(dev);

    g_free(s->rom);
    s->rom = NULL;
    timer_free(s->vbl_timer);
}

static void ffb_reset(DeviceState *dev)
{
    FFBState *s = SUN_FFB(dev);
    int i;

    s->dac_addr = s->dac_addr2 = 0;
    s->dac_ppll = s->dac_gpll = s->dac_pfctrl = s->dac_uctrl = 0;
    s->dac_wtctrl = s->dac_tmctrl = s->dac_tcolorkey = 0;
    s->dac_wamask = 0x3f;
    s->dac_sanal = s->dac_dacctrl = s->dac_mpdata = 0;
    memset(s->dac_timing, 0, sizeof(s->dac_timing));
    s->dac_timing[0] = DAC_TGEN_VIDE | DAC_TGEN_TGE;
    for (i = 0; i < 256; i++) {
        /* a grey ramp in every table */
        s->dac_clut[i] = s->dac_clut[256 + i] = s->dac_clut[512 + i] =
            s->dac_clut[768 + i] = i | (i << 8) | (i << 16);
    }
    memset(s->dac_sovwlut, 0, sizeof(s->dac_sovwlut));
    memset(s->dac_aovwlut, 0, sizeof(s->dac_aovwlut));
    for (i = 0; i < 64; i++) {
        s->dac_spwlut[i] = s->dac_apwlut[i] = WLUT_TRUECOLOR;
    }
    memset(s->cur_bits, 0, sizeof(s->cur_bits));
    s->cur_ctrl = 3;
    memset(s->cur_color, 0, sizeof(s->cur_color));
    s->cur_pos = 0;

    s->stencilctl_c = 0;
    memset(s->fbc_regs, 0, sizeof(s->fbc_regs));
    s->fbc_regs[FBC_PMASK / 4] = ~0;
    s->fbc_regs[FBC_XPMASK / 4] = ~0;
    s->fbc_regs[FBC_WIDPMASK / 4] = ~0;
    s->fbc_regs[FBC_ROP / 4] = 0x83 | (0x85 << 8);
    s->fbc_regs[FBC_FONTINC / 4] = 0x10000;
    memset(s->kregs, 0, sizeof(s->kregs));
    timer_del(s->vbl_timer);
    s->vbl_seen = false;
    s->vbl_line = false;
    qemu_irq_lower(s->vbl_irq);
    s->poly_n = 0;
    s->tri_n = 0;
    s->hires_3d = s->cfg_hires_3d;
    /* the start mode, as the PROM sets it up */
    ffb_set_mode(s, s->mode);
    ffb_follow_timing(s);

    s->truecolor = true;
    s->buffer_b = false;
    s->redraw = true;
    s->cur_y_drawn = INT_MIN / 2;
    ffb_unhold(s);
    s->new_wid = s->new_color = false;
}

static int ffb_pre_load(void *opaque)
{
    FFBState *s = opaque;

    timer_del(s->vbl_timer);
    s->vbl_seen = false;
    memset(s->tri_a, 0, sizeof(s->tri_a));
    s->stencilctl_c = 0;
    /* Streams from before hires-3d used the physical buffer layout. */
    s->hires_3d = false;
    return 0;
}

static int ffb_post_load(void *opaque, int version_id)
{
    FFBState *s = opaque;

    if (s->dac_addr > 0xffff || s->dac_addr2 > 0xfff ||
        s->poly_n > FFB_POLY_MAX || s->tri_n > 3) {
        return -EINVAL;
    }
    ffb_dac_check_truecolor(s);
    s->cur_y_drawn = INT_MIN / 2;
    ffb_follow_timing(s);

    /* Sabre restores any edge it already latched. Do not raise it again. */
    s->vbl_line = s->vbl_seen && (s->kregs[KREG_VINT / 4] & KREG_VINT_ENABLE);
    ffb_vbl_update(s);
    return 0;
}

static bool ffb_vblank_needed(void *opaque)
{
    FFBState *s = opaque;

    return s->vbl_seen || timer_pending(s->vbl_timer);
}

static const VMStateDescription vmstate_ffb_vblank = {
    .name = "sun-ffb/vblank",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = ffb_vblank_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(vbl_seen, FFBState),
        VMSTATE_TIMER_PTR(vbl_timer, FFBState),
        VMSTATE_END_OF_LIST()
    }
};

static bool ffb_hires_3d_needed(void *opaque)
{
    FFBState *s = opaque;

    return s->hires_3d;
}

static const VMStateDescription vmstate_ffb_hires_3d = {
    .name = "sun-ffb/hires-3d",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = ffb_hires_3d_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(hires_3d, FFBState),
        VMSTATE_END_OF_LIST()
    }
};

static bool ffb_tri_alpha_needed(void *opaque)
{
    FFBState *s = opaque;

    return s->tri_n && (s->tri_a[0] || s->tri_a[1] || s->tri_a[2]);
}

static const VMStateDescription vmstate_ffb_tri_alpha = {
    .name = "sun-ffb/tri-alpha",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = ffb_tri_alpha_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(tri_a, FFBState, 3),
        VMSTATE_END_OF_LIST()
    }
};

static bool ffb_stencil_needed(void *opaque)
{
    FFBState *s = opaque;

    return s->stencilctl_c != 0;
}

static const VMStateDescription vmstate_ffb_stencil = {
    .name = "sun-ffb/stencil",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = ffb_stencil_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(stencilctl_c, FFBState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ffb = {
    .name = "sun-ffb",
    .version_id = 3,
    .minimum_version_id = 1,
    .pre_load = ffb_pre_load,
    .post_load = ffb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(dac_addr, FFBState),
        VMSTATE_UINT32(dac_addr2, FFBState),
        VMSTATE_UINT32(dac_ppll, FFBState),
        VMSTATE_UINT32(dac_gpll, FFBState),
        VMSTATE_UINT32(dac_pfctrl, FFBState),
        VMSTATE_UINT32(dac_uctrl, FFBState),
        VMSTATE_UINT32_ARRAY(dac_clut, FFBState, 4 * 256),
        VMSTATE_UINT32_ARRAY(dac_sovwlut, FFBState, 4),
        VMSTATE_UINT32_ARRAY(dac_aovwlut, FFBState, 4),
        VMSTATE_UINT32_ARRAY(dac_spwlut, FFBState, 64),
        VMSTATE_UINT32_ARRAY(dac_apwlut, FFBState, 64),
        VMSTATE_UINT32(dac_wtctrl, FFBState),
        VMSTATE_UINT32(dac_tmctrl, FFBState),
        VMSTATE_UINT32(dac_tcolorkey, FFBState),
        VMSTATE_UINT32(dac_wamask, FFBState),
        VMSTATE_UINT32(dac_sanal, FFBState),
        VMSTATE_UINT32(dac_dacctrl, FFBState),
        VMSTATE_UINT32(dac_mpdata, FFBState),
        VMSTATE_UINT32_ARRAY(dac_timing, FFBState, DAC_TIMING_END - DAC_TGEN),
        VMSTATE_UINT32_2DARRAY(cur_bits, FFBState, 2, 128),
        VMSTATE_UINT32(cur_ctrl, FFBState),
        VMSTATE_UINT32_ARRAY(cur_color, FFBState, 3),
        VMSTATE_UINT32(cur_pos, FFBState),
        VMSTATE_UINT32_ARRAY(fbc_regs, FFBState, FBC_NREGS),
        VMSTATE_UINT32_ARRAY(kregs, FFBState, FBC_NREGS),
        VMSTATE_INT16_ARRAY_V(poly_x, FFBState, FFB_POLY_MAX, 2),
        VMSTATE_INT16_ARRAY_V(poly_y, FFBState, FFB_POLY_MAX, 2),
        VMSTATE_UINT32_V(poly_n, FFBState, 2),
        VMSTATE_INT32_ARRAY_V(tri_x, FFBState, 3, 3),
        VMSTATE_INT32_ARRAY_V(tri_y, FFBState, 3, 3),
        VMSTATE_UINT32_ARRAY_V(tri_z, FFBState, 3, 3),
        VMSTATE_UINT32_ARRAY_V(tri_r, FFBState, 3, 3),
        VMSTATE_UINT32_ARRAY_V(tri_g, FFBState, 3, 3),
        VMSTATE_UINT32_ARRAY_V(tri_b, FFBState, 3, 3),
        VMSTATE_UINT32_V(tri_n, FFBState, 3),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_ffb_vblank,
        &vmstate_ffb_hires_3d,
        &vmstate_ffb_tri_alpha,
        &vmstate_ffb_stencil,
        NULL
    }
};

static const Property ffb_properties[] = {
    DEFINE_PROP_UINT16("width", FFBState, cfg_width, 1152),
    DEFINE_PROP_UINT16("height", FFBState, cfg_height, 900),
    /* 0: 66 Hz at 1152x900 (Sun's default), else the size's highest rate */
    DEFINE_PROP_UINT16("refresh", FFBState, cfg_refresh, 0),
    DEFINE_PROP_BOOL("hires-3d", FFBState, cfg_hires_3d, false),
    /* 1 for a second card, to tell its memory from the first one's */
    DEFINE_PROP_UINT8("card", FFBState, card_no, 0),
};

static void ffb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sun FFB (Creator3D) UPA framebuffer";
    dc->realize = ffb_realize;
    dc->unrealize = ffb_unrealize;
    device_class_set_legacy_reset(dc, ffb_reset);
    dc->vmsd = &vmstate_ffb;
    device_class_set_props(dc, ffb_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo ffb_info = {
    .name          = TYPE_SUN_FFB,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(FFBState),
    .class_init    = ffb_class_init,
};

static void ffb_register_types(void)
{
    type_register_static(&ffb_info);
}

type_init(ffb_register_types)
