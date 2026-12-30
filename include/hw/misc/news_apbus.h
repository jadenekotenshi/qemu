/*
 * APbus of the Sony NEWS workstations with an R4000: what its chips share
 *
 * Their registers are 32-bit words, and small ones have their byte in the
 * lowest lane. Software reads and writes them as words, or as that byte.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_NEWS_APBUS_H
#define HW_MISC_NEWS_APBUS_H

#include "qemu/bitops.h"

/* What a read of size bytes at addr sees of the word there */
static inline uint32_t news_apbus_lane(uint32_t word, hwaddr addr,
                                       unsigned size)
{
    return extract32(word, (4 - size - (addr & 3)) * 8, size * 8);
}

#endif
