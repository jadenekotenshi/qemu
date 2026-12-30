/*
 * LR4710: the DMA controller of the Sony NWS-4000 for its floppy and sound
 *
 * MMIO region 0: control and interrupts; regions 1 to 3: the channels. GPIO
 * input 0: the interrupt of the floppy controller. Interrupt 0: the chip's.
 * Property "dma-mr": the memory region that DMA goes to.
 *
 * It is an IsaDma, for LEMU's floppy controller on channel 0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_NEWS_LR4710_H
#define HW_DMA_NEWS_LR4710_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEWS_LR4710 "news-lr4710"
OBJECT_DECLARE_SIMPLE_TYPE(NewsLR4710State, NEWS_LR4710)

/* Where the regions are, from the start of the chip */
#define NEWS_LR4710_CTRL        0x9000
#define NEWS_LR4710_CHANNEL(n)  (0x28000 + (n) * 0x10000)
#define NEWS_LR4710_CHANNELS    3

#endif
