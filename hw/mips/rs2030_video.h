/*
 * MIPS RS2030 graphics board
 *
 * MMIO regions: 0 frame buffer (2 MiB at R2000 0x01000000), 1 registers
 * (64 KiB at 0x01ff0000), 2 retrace interrupt clear (at 0x01800000).
 * IRQ 0: vertical retrace, R2000 interrupt 5.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MIPS_RS2030_VIDEO_H
#define HW_MIPS_RS2030_VIDEO_H

#define TYPE_RS2030_VIDEO "rs2030-video"

#endif
