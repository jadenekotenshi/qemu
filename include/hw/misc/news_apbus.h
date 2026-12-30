/*
 * APbus of the Sony NEWS workstations with an R4000
 *
 * MMIO region 0: the controller's registers; region 1: its DMA map.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_NEWS_APBUS_H
#define HW_MISC_NEWS_APBUS_H

#include "hw/core/sysbus.h"
#include "qemu/bitops.h"
#include "qom/object.h"

#define TYPE_NEWS_APBUS "news-apbus"
OBJECT_DECLARE_SIMPLE_TYPE(NewsAPbusState, NEWS_APBUS)

/* The memory as the DMA of the chips on the APbus addresses it */
MemoryRegion *news_apbus_dma_mr(NewsAPbusState *s);

/*
 * The registers of the chips on the APbus are 32-bit words, and small ones
 * have their byte in the lowest lane. Software reads and writes them as
 * words, or as that byte. This is what a read of size bytes at addr sees of
 * the word there.
 */
static inline uint32_t news_apbus_lane(uint32_t word, hwaddr addr,
                                       unsigned size)
{
    return extract32(word, (4 - size - (addr & 3)) * 8, size * 8);
}

#endif
