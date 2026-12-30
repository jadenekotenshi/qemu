/*
 * Sony NEWS DMA controller (WSC-ICKDMAC, 0266), one channel, for SCSI
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_NEWS_DMAC_0266_H
#define HW_DMA_NEWS_DMAC_0266_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

/* MMIO region 0: six registers. GPIO input 0: the device's interrupt */
#define TYPE_NEWS_DMAC_0266 "news-dmac-0266"
OBJECT_DECLARE_SIMPLE_TYPE(NewsDMAC0266State, NEWS_DMAC_0266)

/* called when software has turned the channel on */
void news_dmac_0266_set_kick(NewsDMAC0266State *s, void (*kick)(void *),
                             void *opaque);
/*
 * Move len bytes between buf and memory, to memory when to_mem is set.
 * Returns how many the channel took: none when it is off, else all of them.
 * Past the count it gives zeros, and drops what the device sends.
 */
int news_dmac_0266_transfer(NewsDMAC0266State *s, uint8_t *buf, int len,
                            bool to_mem);

#endif
