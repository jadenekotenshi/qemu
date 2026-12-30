/*
 * Sony WSC-SONIC3: the DMA controller of the Ethernet port on the APbus
 *
 * MMIO region 0: the registers; region 1: the RAM of the Ethernet chip.
 * Interrupt 0. GPIO input 0: the interrupt of the Ethernet chip. Property
 * "dma-mr": the memory region that DMA goes to.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_NEWS_SONIC3_H
#define HW_NET_NEWS_SONIC3_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEWS_SONIC3 "news-sonic3"
OBJECT_DECLARE_SIMPLE_TYPE(NewsSONIC3State, NEWS_SONIC3)

/* The memory as the Ethernet chip addresses it */
MemoryRegion *news_sonic3_chip_mr(NewsSONIC3State *s);

#endif
