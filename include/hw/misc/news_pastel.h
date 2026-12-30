/*
 * APbus controller of the Sony NWS-4000, "pastel" in NEWS-OS
 *
 * MMIO region 0: the registers. GPIO inputs: NEWS_PASTEL_IRQ(level, bit),
 * the interrupts of the devices. IRQ outputs 0 and 1: the CPU's INT0 and
 * INT1.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_NEWS_PASTEL_H
#define HW_MISC_NEWS_PASTEL_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEWS_PASTEL "news-pastel"
OBJECT_DECLARE_SIMPLE_TYPE(NewsPastelState, NEWS_PASTEL)

#define NEWS_PASTEL_LEVELS 2
#define NEWS_PASTEL_IRQ(level, bit) ((level) * 32 + ctz32(bit))

/* The memory as the DMA of the chips on the APbus addresses it */
MemoryRegion *news_pastel_dma_mr(NewsPastelState *s);

#endif
