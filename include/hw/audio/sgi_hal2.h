/*
 * SGI HAL2 audio with its codecs, as in the Indy.
 *
 * Ported from IRIS, Copyright (c) 2026, Dominik Behr (BSD-3-Clause).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_AUDIO_SGI_HAL2_H
#define HW_AUDIO_SGI_HAL2_H

#include "qemu/typedefs.h"

/*
 * A sysbus device with an "audiodev" property.
 *
 * mmio 0: the HAL2's registers, HPC3 PBUS PIO channels 0 and 1 (0x58000 in
 *         the HPC3, 0x800 bytes), big-endian.
 * mmio 1: the output volume registers, PBUS PIO channel 2 (0x58800 in the
 *         HPC3, 0x400 bytes).
 */
#define TYPE_SGI_HAL2 "sgi-hal2"

/*
 * One sample through a PBUS DMA channel of the HPC3: from memory into *val,
 * or *val into memory when to_mem is set.  The value is what the HPC3 puts
 * on the PBUS: 16 bits, right-justified.  Returns false when the channel is
 * not running.  The HAL2 paces the calls at the codec's sample rate.
 */
typedef bool (*SGIHAL2DMAFunc)(void *opaque, int chan, uint32_t *val,
                               bool to_mem);

void sgi_hal2_set_dma(DeviceState *dev, SGIHAL2DMAFunc fn, void *opaque);

/*
 * PBUS DMA channel chan started or stopped.  Every start must be told: after
 * a stop, or after the function above has returned false, the HAL2 leaves
 * the channel alone until then.  Never calls that function itself, and may
 * be called from it.
 */
void sgi_hal2_dma_kick(DeviceState *dev, int chan, bool active);

/*
 * The guest reads the position (the buffer pointer) of PBUS DMA channel
 * chan: call this first, then return the register.  It moves the samples
 * that are due, so that the position is that of this moment and not of the
 * last timer tick, and it tells the HAL2 how closely the guest follows.
 */
void sgi_hal2_dma_sync(DeviceState *dev, int chan);

#endif
