/*
 * Sony WSC-FIFO (CXD8442Q): four FIFOs between slow devices and the APbus
 *
 * MMIO region 0: the registers, 64 KiB per channel; region 1: the RAM, which
 * repeats all over it. Interrupt 0: that of all channels. Property "nr": the
 * number of the chip on its board, for the name of the RAM.
 *
 * It is also an IsaDma, for LEMU's floppy controller: its "dma-channel" is
 * the channel here.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_NEWS_FIFO_H
#define HW_DMA_NEWS_FIFO_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEWS_FIFO "news-fifo"
OBJECT_DECLARE_SIMPLE_TYPE(NewsFIFOState, NEWS_FIFO)

#define NEWS_FIFO_CHANNELS  4
#define NEWS_FIFO_REGS_SIZE 0x40000
#define NEWS_FIFO_RAM_SIZE  0x80000

/*
 * A device of bytes. The FIFO calls these while the device's request is on:
 * that is the GPIO input with the channel's number.
 */
typedef uint8_t (*NewsFIFORead)(void *opaque);
typedef void (*NewsFIFOWrite)(void *opaque, uint8_t val);

void news_fifo_set_device(NewsFIFOState *s, int channel, NewsFIFORead read,
                          NewsFIFOWrite write, void *opaque);

#endif
