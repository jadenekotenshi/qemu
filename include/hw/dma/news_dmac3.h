/*
 * Sony DMAC3: the DMA controller of a SCSI bus on the APbus
 *
 * MMIO region 0: the registers. Interrupt 0. GPIO input 0: the interrupt of
 * the SCSI chip. Property "dma-mr": the memory region that DMA goes to.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_NEWS_DMAC3_H
#define HW_DMA_NEWS_DMAC3_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEWS_DMAC3 "news-dmac3"
OBJECT_DECLARE_SIMPLE_TYPE(NewsDMAC3State, NEWS_DMAC3)

/* Called when software has turned the DMA on */
typedef void (*NewsDMAC3Kick)(void *opaque);

void news_dmac3_set_kick(NewsDMAC3State *s, NewsDMAC3Kick kick, void *opaque);

/* Move up to len bytes. Returns how many, 0 while the DMA is off */
int news_dmac3_transfer(NewsDMAC3State *s, uint8_t *buf, int len, bool to_mem);

#endif
