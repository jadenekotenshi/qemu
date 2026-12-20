/*
 * Adaptec AIC-6250 SCSI protocol chip, as an initiator on a QEMU SCSI bus.
 *
 * The chip is a register-level model: the board reads and writes its
 * registers, moves DMA data with aic6250_dma_read16() and
 * aic6250_dma_write16() while aic6250_breq() is true, and gets the
 * interrupt line through set_irq. The SCSI targets are QEMU SCSI devices;
 * this file plays their side of the bus phases and handshakes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MIPS_AIC6250_H
#define HW_MIPS_AIC6250_H

#include "hw/scsi/scsi.h"

#define AIC6250_FIFO_SIZE 8

typedef struct AIC6250State {
    SCSIBus bus;
    void *opaque;
    void (*set_irq)(void *opaque, int level);
    /* called when aic6250_breq() may have become true */
    void (*kick_dma)(void *opaque);

    /* registers */
    uint8_t addr;
    uint32_t dma_count;
    uint8_t int_msk_reg_0, offset_cntrl, dma_cntrl, int_msk_reg_1;
    uint8_t status_reg_0, control_reg_0, status_reg_1, control_reg_1;
    uint8_t scsi_signal_reg, scsi_id_data, source_dest_id, memory_data;
    uint8_t port_a_latch, port_b_latch, scsi_latch_data;

    int state;
    uint8_t fifo[AIC6250_FIFO_SIZE];
    int fifo_head, fifo_len;
    uint32_t dma_fetch;         /* DMA out: bytes still to fetch from memory */
    bool irq;
    bool updating, update_again;

    /* the SCSI bus: what the target drives */
    bool bsy, req;
    uint8_t phase;              /* C/D, I/O and MSG, as in register 09 */
    uint8_t data;               /* the byte on the bus in an input phase */
    uint8_t last_ctrl;          /* the signals at the last check */
    /* what the initiator drives */
    bool atn, ack, rst;

    /* the target's state */
    int target, lun;
    bool cmd_done;
    SCSIRequest *sreq;
    uint32_t tag;
    uint8_t cdb[16];
    int cdb_len, cdb_pos;
    uint8_t msg_out[16];
    int msg_out_len;
    uint8_t msg_in[8];
    int msg_in_len, msg_in_pos;
    uint8_t *buf;
    uint32_t buf_len, buf_pos;
} AIC6250State;

void aic6250_init(AIC6250State *s, DeviceState *host);
void aic6250_reset(AIC6250State *s);
/* port 0 is the address register, port 1 the selected register */
uint8_t aic6250_read(AIC6250State *s, int port);
void aic6250_write(AIC6250State *s, int port, uint8_t val);

bool aic6250_breq(AIC6250State *s);
uint16_t aic6250_dma_read16(AIC6250State *s);
void aic6250_dma_write16(AIC6250State *s, uint16_t val);

#endif
