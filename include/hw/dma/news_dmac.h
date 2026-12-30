/*
 * Sony NEWS DMA controller (DMAC 0448), four channels
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_NEWS_DMAC_H
#define HW_DMA_NEWS_DMAC_H

#include "hw/core/sysbus.h"
#include "hw/isa/isa.h"
#include "qom/object.h"

#define TYPE_NEWS_DMAC "news-dmac-0448"
OBJECT_DECLARE_SIMPLE_TYPE(NewsDMACState, NEWS_DMAC)

#define NEWS_DMAC_CHANNELS  4

/* the channels, as the boards wire them */
#define NEWS_DMAC_SCSI      0
#define NEWS_DMAC_FDC       1
#define NEWS_DMAC_AUDIO     2
#define NEWS_DMAC_VIDEO     3

/* called when software has turned a channel on */
typedef void (*NewsDMACKick)(void *opaque);

typedef struct NewsDMACChannel {
    uint8_t cstat;
    uint8_t cctl;
    bool run;                   /* from a CCTL write until the count is zero */
    uint32_t ctrc;              /* bytes to go, 24 bits */
    uint8_t ctag;               /* entry of the map in use */
    uint8_t cwid;
    uint16_t cofs;              /* offset in the page */
    uint16_t cmap[256];         /* physical page numbers */

    NewsDMACKick kick;
    void *kick_opaque;

    /* for the floppy controller, which speaks ISA DMA */
    IsaDmaTransferHandler handler;
    void *handler_opaque;
    bool dreq;
} NewsDMACChannel;

struct NewsDMACState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    qemu_irq irq;
    QEMUBH *bh;

    uint8_t gsel;
    uint8_t gstat;
    NewsDMACChannel chan[NEWS_DMAC_CHANNELS];
};

void news_dmac_set_kick(NewsDMACState *s, int channel, NewsDMACKick kick,
                        void *opaque);
/* the DMA request line of a device, for software that looks at it */
void news_dmac_set_drq(NewsDMACState *s, int channel, bool on);
/*
 * Move up to len bytes between buf and memory, to memory when to_mem is
 * set. Returns how many the channel took: 0 when it is off or has counted
 * down to zero. With auto-pad on, it takes all of them: past the count it
 * gives zeros, and drops what the device sends.
 */
int news_dmac_transfer(NewsDMACState *s, int channel, uint8_t *buf, int len,
                       bool to_mem);

#endif
