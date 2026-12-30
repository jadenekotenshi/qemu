/*
 * Sony DSC-32, the colour frame buffer of the NEWS NWS-5000 series
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_NEWS_DSC32_H
#define HW_DISPLAY_NEWS_DSC32_H

/*
 * MMIO region 0: display memory, NEWS_DSC32_VRAM_SIZE bytes
 * MMIO region 1: the card's ROM
 * MMIO region 2: registers
 * Interrupt 0: vertical retrace
 */
#define TYPE_NEWS_DSC32 "news-dsc32"

#define NEWS_DSC32_VRAM_SIZE    (4 * MiB)

/* The ROM says that the registers are this far from it */
#define NEWS_DSC32_REGS_OFFSET  0x100000

#endif
