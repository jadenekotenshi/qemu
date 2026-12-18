/*
 * MIPS RS2030 / RC2030 I/O processor (NEC V50)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MIPS_RX2030_IOP_H
#define HW_MIPS_RX2030_IOP_H

#define TYPE_RX2030_IOP "rx2030-iop"

/*
 * Properties:
 *   romfile  256 KiB EPROM image (the four 27C512 chips, interleaved)
 *   nvram    file for the 64 bytes of DS1287 clock and NVRAM
 *   video    RS2030: graphics board present, and a mouse on SCC channel A
 *            (it takes QEMU's relative mouse events; chrA is not used)
 *   chrA     SCC channel A (tty0; the console on the RC2030)
 *   chrB     SCC channel B (tty1)
 *
 * MMIO region 0: the IOP command and status register, 4 bytes; the R2000
 * uses the byte at offset 3.
 *
 * GPIO outputs:
 *   "r2000-irq" 0-3   R2000 interrupt inputs 0, 1, 2 and 4
 *   "r2000-reset" 0   high while the R2000 is held in reset
 */

#endif
