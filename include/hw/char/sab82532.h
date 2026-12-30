/*
 * Siemens SAB 82532 ESCC2 (enhanced serial communication controller),
 * asynchronous mode: the "se" serial ports (ttya, ttyb) of Sun's Ultra
 * 5/10 and other sun4u machines.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_SAB82532_H
#define HW_CHAR_SAB82532_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_SAB82532 "sab82532"
OBJECT_DECLARE_SIMPLE_TYPE(SAB82532State, SAB82532)

#define SAB82532_FIFO_SIZE 32

typedef struct SAB82532Channel {
    CharFrontend chr;
    uint8_t xfifo[SAB82532_FIFO_SIZE];
    uint8_t xcount;
    uint8_t rfifo[SAB82532_FIFO_SIZE];
    uint8_t rcount;
    uint8_t rbcl;
    uint8_t rblock;             /* bytes handed to the CPU, until RMC */
    uint8_t rread;              /* bytes of them the CPU has read */
    bool rtime;                 /* TIME given for the bytes in the pool */
    uint8_t isr0, isr1;
    uint8_t imr0, imr1;
    uint8_t reg[0x40];          /* written values, by offset */
    QEMUTimer *rx_timer;        /* pending: a character is on the line */
} SAB82532Channel;

struct SAB82532State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    SAB82532Channel chn[2];     /* A at 0x00, B at 0x40 */
    uint8_t pvr, pis, pim, pcr, ipc;
};

#endif
