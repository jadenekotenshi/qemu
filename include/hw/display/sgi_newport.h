/*
 * SGI Newport (XL) graphics for the Indy: REX3, VC2, XMAP9, CMAP, RB2/RO1.
 *
 * Ported from IRIS, Copyright (c) 2026, Dominik Behr (BSD-3-Clause).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_SGI_NEWPORT_H
#define HW_DISPLAY_SGI_NEWPORT_H

#include "exec/memattrs.h"

/*
 * A sysbus device.
 *
 * mmio 0: the 4 MiB GIO graphics slot (0x1f000000 on the Indy); the REX3
 *         registers are at offset 0x0f0000.  8, 16, 32 and 64-bit accesses,
 *         big-endian.  The board decodes only the low 13 address bits, so
 *         the registers repeat in the whole slot.  8 and 16-bit accesses
 *         are only possible to DCBDATA; others end in a bus error.
 *         The MC's GIO DMA reaches the board through this region too, as
 *         64-bit (or 32-bit) accesses with SGI_NEWPORT_DMA_ATTRS.
 * irq 0:  vertical retrace, a level: up at the start of the retrace, down
 *         when the guest reads the REX3's STATUS (GIO_INT_2, IOC L1 bit 7).
 * irq 1:  graphics FIFO above its threshold (GIO_INT_0, IOC L0 bit 0).
 *         Drawing is finished when the register write returns, so the FIFO
 *         is always empty and this stays down.
 */
#define TYPE_SGI_NEWPORT "sgi-newport"

/*
 * Attributes for the MC's DMA.  A CPU read of HOSTRW with the GO bit gets
 * the word that is there and then starts the next one, so drivers throw the
 * first word away.  The DMA engine doesn't: its read starts the primitive
 * first and gets the word that this makes.  The board tells the two apart
 * by the requester ID.  Writes are the same for both.
 */
#define SGI_NEWPORT_DMA_ATTRS ((MemTxAttrs) { .requester_id = 1 })

/*
 * The top left corner of the hardware cursor's glyph on the screen, and
 * whether the cursor is on.
 */
void sgi_newport_cursor_pos(DeviceState *dev, int *x, int *y, bool *visible);

/*
 * Put a picture (rows of B, G, R, A bytes) on the screen at x, y, clipped to
 * its edges.  False if the board shows anything but 24-bit colour there.
 * @opaque is the device.  Any thread may do this, without the BQL.
 */
bool sgi_newport_present(void *opaque, int x, int y, const uint8_t *bgra,
                         size_t stride, int width, int height);

#endif
