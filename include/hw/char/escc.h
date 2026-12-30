/*
 * QEMU ESCC (Z8030/Z8530/Z85C30/SCC/ESCC) serial port emulation
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 */

#ifndef HW_ESCC_H
#define HW_ESCC_H

#include "chardev/char-fe.h"
#include "chardev/char-serial.h"
#include "hw/core/sysbus.h"
#include "qemu/bitmap.h"
#include "qemu/timer.h"
#include "ui/input.h"
#include "qom/object.h"

/* escc.c */
#define TYPE_ESCC "escc"
#define ESCC_SIZE 4

OBJECT_DECLARE_SIMPLE_TYPE(ESCCState, ESCC)

typedef enum {
    escc_chn_a, escc_chn_b,
} ESCCChnID;

typedef enum {
    escc_serial, escc_kbd, escc_mouse,
} ESCCChnType;

#define ESCC_SERIO_QUEUE_SIZE 256

typedef struct {
    uint8_t data[ESCC_SERIO_QUEUE_SIZE];
    int rptr, wptr, count;
} ESCCSERIOQueue;

#define ESCC_SERIAL_REGS 16
#define ESCC_SUNMOUSE_LINE 64
#define ESCC_SUNKBD_KEYS 0x300
typedef struct ESCCChannelState {
    qemu_irq irq;
    qemu_irq rx_dreq, tx_dreq;
    uint32_t rxint, txint, rxint_under_svc, txint_under_svc;
    bool txint_seen;            /* the guest read RR3 or the vector with it */
    bool txint_unseen;          /* and another character has gone out since */
    struct ESCCChannelState *otherchn;
    uint32_t reg;
    uint8_t wregs[ESCC_SERIAL_REGS], rregs[ESCC_SERIAL_REGS];
    ESCCSERIOQueue queue;
    CharFrontend chr;
    int e0_mode, led_mode;
    /* host keys that are down, by Linux key code, and how many per Sun key */
    DECLARE_BITMAP(sunkbd_down, ESCC_SUNKBD_KEYS);
    uint8_t sunkbd_count[128];
    int disabled;
    bool vector_readback;   /* WR2 shared, read back as on a real SCC */
    bool lines_on;          /* DCD, SYNC and CTS are on */
    int clock;
    uint32_t vmstate_dummy;
    ESCCChnID chn; /* this channel, A (base+4) or B (base+0) */
    ESCCChnType type;
    uint8_t rx, tx;
    QemuInputHandlerState *hs;
    char *sunkbd_layout;
    int sunmouse_dx;
    int sunmouse_dy;
    int sunmouse_buttons;
    int sunmouse_dz;
    bool sunmouse_wheel;    /* tell the guest about it (sunmouse-wheel) */
    /* a mouse packet as the receiver takes it, at its rate: bytes, breaks */
    uint16_t sunmouse_line[ESCC_SUNMOUSE_LINE];
    int sunmouse_line_len, sunmouse_line_pos;
    /* a break on the line, and the latched external/status interrupt */
    bool brk;
    bool brk_wait;
    uint32_t brk_ms;        /* how long a break lasts, 0: one character */
    bool ext_ip;
    QEMUTimer *brk_timer;
    QEMUTimer *kbd_timer;
    uint64_t kbd_reply_delay_ns; /* 0: answer at once */
    uint8_t kbd_resp[4];
    int kbd_resp_len;
    /* the Tx buffer empties when it fires (tx-pace-ns) */
    QEMUTimer *tx_timer;
    /* the baud rate generator's zero count (brg-zero-count), 0: none */
    uint32_t brg_hz;
    QEMUTimer *brg_timer;
    bool honor_mie;     /* no interrupt while WR9 MIE is off (honor-mie) */
} ESCCChannelState;

struct ESCCState {
    SysBusDevice parent_obj;

    struct ESCCChannelState chn[2];
    uint32_t it_shift;
    bool bit_swap;
    bool vector_readback;
    MemoryRegion mmio;
    uint32_t disabled;
    bool modem_lines;
    uint32_t frequency;
    uint32_t break_ms;
    bool txint_follows_ie;      /* clearing WR1 Tx IE drops a pending one */
    bool master_ie;             /* no interrupts without WR9's MIE */
    bool mie;                   /* that bit, the same for both channels */
    uint64_t tx_pace_ns;        /* serial Tx buffer busy this long, 0: never */
    bool brg_zero_count;        /* the BRG counts down and interrupts at 0 */
    bool honor_mie;             /* WR9 MIE gates the interrupt line */
    bool iack_wr2;              /* an ack returns WR2 of the pending channel */
};

/*
 * An interrupt acknowledge cycle: the vector in WR2 with the status of the
 * interrupt that goes first, as a chip with VIS set in WR9 puts it on the
 * bus (it needs the property vector-readback).  With the property iack-wr2
 * it is plain WR2 of the first channel with an interrupt pending instead,
 * for a board whose pseudo IACK port reads WR2 without status bits.
 */
uint8_t escc_iack(ESCCState *s);

/*
 * DMA. The chip asks for it on two outputs per channel, when software has
 * set them up for that: W/REQ, a character has come in, and DTR/REQ, the Tx
 * buffer is empty. They are the named GPIO outputs below, active high,
 * numbered by ESCCChnID. The DMA controller then calls these functions.
 */
#define ESCC_RX_DREQ "rx-dreq"
#define ESCC_TX_DREQ "tx-dreq"

uint8_t escc_dma_read(ESCCState *s, ESCCChnID chn);
void escc_dma_write(ESCCState *s, ESCCChnID chn, uint8_t val);

#endif
