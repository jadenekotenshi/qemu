/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Weitek Power 9100 graphics controller: the chip, for the devices that have
 * one. p9100-pci.c has the PCI card.
 */

#ifndef HW_DISPLAY_P9100_H
#define HW_DISPLAY_P9100_H

#include "qemu/units.h"
#include "hw/core/irq.h"
#include "system/memory.h"
#include "ui/console.h"

#define P9100_BAR_SIZE          (16 * MiB)
#define P9100_FB_BASE           (8 * MiB)
#define P9100_FB_WINDOW         (8 * MiB)
#define P9100_REG_WINDOW        0x80000

#define RGB525_CURSOR_MAX       64
#define RGB525_CURSOR_BYTES     (RGB525_CURSOR_MAX * RGB525_CURSOR_MAX / 4)

/* what the chip reads from its pins at power-up */
#define PU_CONFIG_BUS_PCI       (0x1U << 30)
#define PU_CONFIG_MODESELECT    (1U << 26)     /* 1 = VGA, 0 = native */
#define PU_CONFIG_VGA_ABSENT    (1U << 25)
#define PU_CONFIG_DAC_RGB525    (0x8U << 12)
#define PU_CONFIG_CLOCK_50MHZ   (0x1U << 5)
#define PU_CONFIG_MEM_DEPTH     (1U << 4)
#define PU_CONFIG_SAM_HALF      (1U << 3)
#define PU_CONFIG_ADD_IN_BOARD  (1U << 0)

#define PU_CONFIG_DEFAULT       (PU_CONFIG_BUS_PCI | PU_CONFIG_DAC_RGB525 | \
                                 PU_CONFIG_CLOCK_50MHZ | PU_CONFIG_ADD_IN_BOARD)

typedef struct P9100State {
    QemuConsole *con;
    qemu_irq irq;

    MemoryRegion bar;
    MemoryRegion fb[P9100_FB_WINDOW / (1 * MiB)];
    MemoryRegion regs;
    MemoryRegion regs_be;
    MemoryRegion vram;

    uint32_t vram_size;
    uint32_t pu_config;
    uint8_t silicon_rev;
    /* the first byte of a pixel is the top one of the colour registers */
    bool msb_first;

    /* system control group */
    uint32_t sysconfig;
    uint32_t interrupt;
    uint32_t interrupt_en;
    uint32_t alt_read_bank;
    uint32_t alt_write_bank;

    /* video control group, indexed by (offset - 0x100) / 4 */
    uint32_t video[32];
    /* VRAM control group, indexed by (offset - 0x180) / 4 */
    uint32_t vram_ctl[32];
    /* parameter engine, indexed by (offset - 0x2000) / 4 */
    uint32_t pe[128];
    /* drawing engine, indexed by (offset - 0x2200) / 4 */
    uint32_t de[128];
    /* device coordinate registers */
    int32_t x[4], y[4];
    unsigned load_idx;

    /* IBM RGB525 RAMDAC */
    uint8_t dac_index_lo;
    uint8_t dac_index_hi;
    uint8_t dac_indexed[256];
    uint8_t dac_cursor[RGB525_CURSOR_BYTES];
    bool dac_index_inc;
    bool cursor_dirty;
    bool cursor_drawn;
    int cursor_drawn_x, cursor_drawn_y, cursor_drawn_dim;
    uint8_t dac_pal_addr;
    uint8_t dac_pal_hold[2];
    int32_t last_vx, last_vy;
    uint8_t dac_pal_seq;
    uint8_t dac_pixel_mask;
    uint8_t r[256], g[256], b[256];
    uint32_t width, height, depth, pitch;
    bool full_update;
} P9100State;

extern const VMStateDescription vmstate_p9100_chip;

/*
 * Set up the chip, whose vram_size, pu_config, silicon_rev and msb_first are
 * set.
 * s->bar then is all that it decodes. s->regs_be, which is not in there, are
 * the registers for a big-endian bus with swapped lanes.
 */
bool p9100_chip_realize(P9100State *s, DeviceState *dev, Error **errp);
void p9100_chip_unrealize(P9100State *s);
void p9100_chip_reset(P9100State *s);

#endif
