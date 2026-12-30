/*
 * Sun type 5 keyboard and Sun mouse on a serial line (chardev/sunkbd.c)
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef CHARDEV_SUNKBD_H
#define CHARDEV_SUNKBD_H

#define TYPE_CHARDEV_SUNKBD   "chardev-sunkbd"
#define TYPE_CHARDEV_SUNMOUSE "chardev-sunmouse"

/* The rate of the Sun keyboard and mouse: 1200 baud, 8 data bits, no parity */
#define SUN_SERIAL_BAUD       1200

/* In what sun_serial_rx() gives: a break, not a character */
#define SUN_SERIAL_RX_BREAK   0x100

/*
 * What a UART receives at @baud, with @data_bits and @parity ('N', 'E' or
 * 'O'), when a Sun mouse sends the @len bytes of @buf back to back at its
 * own 1200 baud, 8N1: the characters it assembles and SUN_SERIAL_RX_BREAK
 * for each break, at most @max of them in @out. Returns how many.
 */
int sun_serial_rx(const uint8_t *buf, int len, int baud, int data_bits,
                  int parity, uint16_t *out, int max);

#endif
