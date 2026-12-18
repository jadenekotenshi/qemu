/*
 * nec_v50.h - NEC V50 (uPD70216): a V30 core plus on-chip peripherals.
 *
 *   ICU   interrupt controller   (8259A equivalent)
 *   TCU   timer/counter unit     (8254 subset)
 *   SCU   serial control unit    (8251 subset, async only)
 *   DMAU  DMA control unit       (uPD71071 equivalent; the board moves the data)
 *
 * The peripherals sit in a 256-byte window of I/O space chosen by OPHA and
 * the xULA registers; the control registers are fixed at 0xFFF0-0xFFFE.
 * Everything else is passed to the board through v50_board.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef NEC_V50_H
#define NEC_V50_H

#include <stdint.h>
#include "nec_v30.h"

typedef struct v50_board {
    void *opaque;
    uint8_t  (*mem_read8)(void *opaque, uint32_t addr);
    void     (*mem_write8)(void *opaque, uint32_t addr, uint8_t val);
    uint8_t  (*io_read8)(void *opaque, uint16_t port);
    void     (*io_write8)(void *opaque, uint16_t port, uint8_t val);
    uint16_t (*io_read16)(void *opaque, uint16_t port);
    void     (*io_write16)(void *opaque, uint16_t port, uint16_t val);
    void     (*scu_tx)(void *opaque, uint8_t byte);     /* may be NULL */
    void     (*log)(void *opaque, const char *msg);     /* may be NULL */
} v50_board;

typedef struct v50_icu {
    uint8_t irr, isr, imr;
    uint8_t lines;
    uint8_t icw2, icw3, icw4;
    int init;               /* 0 ready, 2/3/4: waiting for that ICW */
    int need_icw3, need_icw4;
    int level_mode, aeoi, read_isr, poll, special_mask;
    int lowest;             /* lowest-priority level (7 = IR0 highest) */
} v50_icu;

typedef struct v50_tcu_ctr {
    uint8_t mode, rw, bcd;
    uint16_t reload;
    uint32_t count;
    int write_hi, read_hi;
    int latched, latch_hi;
    uint16_t latch;
    int status_latched;
    uint8_t status;
    int out;
    int armed, load_pending, null_count;
    uint8_t lo_byte;
} v50_tcu_ctr;

typedef struct v50_scu {
    uint8_t mode, cmd, simk;
    uint8_t rx;
    int rx_full;
    int sint;
} v50_scu;

typedef struct v50_dmau_chan {
    uint16_t base_count, cur_count;
    uint32_t base_addr, cur_addr;
    uint8_t mode;
} v50_dmau_chan;

typedef struct v50_dmau {
    uint8_t chan_sel;       /* selected channel 0-3 */
    int base_only;
    uint8_t init, devctl_lo, devctl_hi, status, temp_lo, temp_hi, request, mask;
    v50_dmau_chan ch[4];
} v50_dmau;

typedef struct v50 {
    v30 cpu;
    v50_board board;

    uint8_t tcks, rfc, wmb, wcy1, wcy2;
    uint8_t sula, tula, iula, dula, opha, opsel, opcn;

    v50_icu icu;
    v50_tcu_ctr tcu[3];
    uint32_t tcu_phase;     /* CPU cycles toward the next TCU clock */
    v50_scu scu;
    v50_dmau dmau;

    uint8_t intp;           /* external INTP1-7 pin levels, bit n = INTPn */
    int tout1, tout2;
} v50;

void v50_init(v50 *v, const v50_board *board);
void v50_reset(v50 *v);
/* runs one instruction and advances the timers; returns the cycles used */
int  v50_step(v50 *v);
/* sets the level of the external interrupt pin INTPn, n = 1..7 */
void v50_set_intp(v50 *v, int n, int level);
void v50_scu_rx(v50 *v, uint8_t byte);

/*
 * DMA: the board moves the data, one bus cycle at a time, while a device
 * requests it. v50_dma_cycle() returns 0 if channel n does not run now
 * (masked, disabled, or never programmed). Otherwise it fills *addr with the
 * memory address of this cycle, steps the address and count, sets terminal
 * count at the end, and returns the cycle's kind: V50_DMA_TO_MEM or
 * V50_DMA_FROM_MEM, with V50_DMA_WORD for a 16-bit cycle.
 */
#define V50_DMA_TO_MEM      1       /* I/O to memory ("write" transfer) */
#define V50_DMA_FROM_MEM    2       /* memory to I/O ("read" transfer) */
#define V50_DMA_WORD        4
#define V50_DMA_TC          8       /* this was the last cycle */
int  v50_dma_cycle(v50 *v, int n, uint32_t *addr);

#endif
