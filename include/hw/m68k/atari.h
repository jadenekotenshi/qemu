/*
 * Atari TT030 devices
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M68K_ATARI_H
#define HW_M68K_ATARI_H

#include "hw/core/sysbus.h"
#include "ui/console.h"

/*
 * MC68901 MFP. Registers at the odd bytes, register n at 2n + 1.
 * GPIO in 0-7: the GPIP lines (level). GPIO out "irq": the IRQ line,
 * active high. atari_mfp_iack() is the IACK cycle: it returns the
 * vector, or -1 when the MFP has no request.
 */
#define TYPE_ATARI_MFP "atari-mfp"
int atari_mfp_iack(DeviceState *dev);
bool atari_mfp_irq_pending(DeviceState *dev);

/*
 * The two MC6850 ACIAs at 0xfffc00 (keyboard, with the IKBD behind it,
 * and MIDI). GPIO out "irq": the two IRQ lines ORed, active high (the
 * board inverts it for MFP GPIP4).
 */
#define TYPE_ATARI_IKBD "atari-ikbd"

/*
 * Seamless mouse: @fn says which console GEM runs on and where TOS's
 * pointer is there (exact, in the console's pixels), or false while GEM
 * does not run. While it answers, the IKBD takes the host pointer as an
 * absolute position, so the UI does not grab the mouse, and moves TOS's
 * pointer there with relative packets.
 */
typedef bool (*AtariGemPointerFn)(void *opaque, QemuConsole **con,
                                  QemuCursorState *cs);
void atari_ikbd_set_seamless(DeviceState *dev, AtariGemPointerFn fn,
                             void *opaque);

/*
 * TT video: the shifter registers at 0xff8200 (region 0) and the TT
 * palette at 0xff8400 (region 1). GPIO out "vbl" and "hbl" pulse at the
 * start of each frame and line. GPIO out "mono" is the monitor type
 * line for MFP GPIP7 (0: monochrome).
 */
#define TYPE_ATARI_TTVIDEO "atari-ttvideo"

/*
 * MC146818 RTC and NVRAM at 0xff8960. GPIO out "irq" active high (the
 * board inverts it for TT MFP GPIP6).
 */
#define TYPE_ATARI_RTC "atari-rtc"

/*
 * NCR 5380 SCSI (region 0 at 0xff8780) and the TT SCSI DMA (region 1 at
 * 0xff8700). GPIO out "irq" (5380, active high, TT MFP GPIP7) and
 * "dma-irq" (active high, inverted to TT MFP GPIP5).
 */
#define TYPE_ATARI_TTSCSI "atari-ttscsi"

/*
 * ST DMA, WD1772 floppy controller and ACSI at 0xff8600. GPIO out "irq"
 * active high (inverted to MFP GPIP5).
 */
#define TYPE_ATARI_FDC "atari-fdc"

/*
 * Riebl Ethernet card on the VME bus: an Am7990 LANCE with 64 KB of
 * RAM on the card. Region 0: the registers (RDP at 0, RAP at 2) and,
 * from 0x10, the card's 64 KB of RAM. GPIO out "irq": VME IRQ 5. The
 * driver writes the vector to the last byte of the RAM.
 */
#define TYPE_ATARI_RIEBL "atari-riebl"
uint8_t atari_riebl_vector(DeviceState *dev);

/*
 * TOS's mouse pointer from its Line-A variables (atari-linea.c), as the
 * cursor of a screen of @width x @height pixels with @planes bits per
 * pixel (0: any), each shown as @xs x @ys host pixels.  False while TOS
 * does not run GEM on that screen.
 */
typedef struct AtariLineA {
    uint32_t base;              /* where the variables are, or 0 */
    int64_t next_ms;            /* look for them again from then */
} AtariLineA;

void atari_linea_reset(AtariLineA *la);
bool atari_linea_cursor(AtariLineA *la, int width, int height, int planes,
                        int xs, int ys, QemuCursorState *cs);

/*
 * A host folder as GEMDOS drive @drive (2 = C:), atari-hostfs.c. @stub is
 * where its 64-byte stub goes, in the ROM window's RAM; the CPU runs it
 * at @stub_addr. The board passes its CPU exceptions to
 * atari_hostfs_exception() and its resets to atari_hostfs_reset().
 */
typedef struct AtariHostFS AtariHostFS;

AtariHostFS *atari_hostfs_new(CPUState *cs, const char *dir, int drive,
                              uint8_t *stub, uint32_t stub_addr, Error **errp);
bool atari_hostfs_exception(AtariHostFS *h, CPUArchState *env, int excp);
void atari_hostfs_reset(AtariHostFS *h);

#endif
