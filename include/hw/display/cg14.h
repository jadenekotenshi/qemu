/*
 * Sun CG14 ("SUNW,cgfourteen") frame buffer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_CG14_H
#define HW_DISPLAY_CG14_H

/*
 * Put a picture (rows of B, G, R, A bytes) on the screen at x, y, clipped to
 * its edges.  Only the pixels that show 24-bit colour take it: a pixel of an
 * 8-bit window stays as it is.  False if the board is not in its 32-bit mode
 * or the place shows no 24-bit colour.  @opaque is the device.  Any thread
 * may do this, without the BQL.
 */
bool sun_cg14_present(void *opaque, int x, int y, const uint8_t *bgra,
                      size_t stride, int width, int height);

#endif
