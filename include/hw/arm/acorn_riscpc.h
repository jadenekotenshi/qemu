/*
 * Acorn Risc PC: IOMD and VIDC20.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_ACORN_RISCPC_H
#define HW_ARM_ACORN_RISCPC_H

#include "hw/core/sysbus.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/input/ps2.h"
#include "qemu/audio.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "ui/console.h"
#include "ui/input.h"

/* ------------------------------------------------------------------ */
/* IOMD                                                               */

#define TYPE_ACORN_IOMD "acorn-iomd"
OBJECT_DECLARE_SIMPLE_TYPE(AcornIOMDState, ACORN_IOMD)

/*
 * GPIO inputs, in order: 8 each for IRQ A, IRQ B, FIQ, IRQ D and the DMA
 * interrupts.
 */
#define IOMD_GPIO_IRQA(n)  (n)
#define IOMD_GPIO_IRQB(n)  (8 + (n))
#define IOMD_GPIO_FIQ(n)   (16 + (n))
#define IOMD_GPIO_IRQD(n)  (24 + (n))
#define IOMD_GPIO_DMA(n)   (32 + (n))

#define IOMD_IRQA_PRINTER  0x01
#define IOMD_IRQA_INDEX    0x04
#define IOMD_IRQA_FLYBACK  0x08
#define IOMD_IRQA_POR      0x10
#define IOMD_IRQA_TIMER0   0x20
#define IOMD_IRQA_TIMER1   0x40
#define IOMD_IRQA_FORCE    0x80
#define IOMD_IRQB_KBD_TX   0x40
#define IOMD_IRQB_KBD_RX   0x80
#define IOMD_DMA_SOUND0    0x10

struct AcornIOMDState {
    SysBusDevice parent_obj;

    qemu_irq irq, fiq;

    uint8_t irqa, irqb, fiqs, irqd, dma;   /* status */
    uint8_t irqa_in, irqb_in, fiq_in, irqd_in, dma_in;
    uint8_t mska, mskb, mskf, mskd, mskdma;

    /* timers 0 and 1 at 2 MHz */
    uint16_t latch[2], out[2];
    int64_t t_start[2];
    QEMUTimer *timer[2];

    /* IOCR: bits 0 and 1 drive the I2C bus to the PCF8583 */
    uint8_t ctrl;
    bool flyback;
    bitbang_i2c_interface bitbang;
    I2CBus *i2c;
    int sda_out;

    /* PS/2 keyboard */
    PS2KbdState *kbd;
    bool kbd_enable, kbd_rx, kbd_irq;
    uint8_t kbd_data;           /* the byte received, held for reading */
    QEMUTimer *kbd_bat_timer;   /* when the keyboard's next byte is in */

    /* quadrature mouse */
    uint16_t mousex, mousey;
    uint8_t buttons;
    QemuInputHandlerState *mouse;

    uint32_t romcr[2], refcr, iotcr, ectcr, dmaext;

    /* video and cursor DMA, which VIDC20 follows */
    uint32_t vidcur, vidend, vidstart, vidinit, vidcr;
    uint32_t curinit;

    /* sound DMA channel 0: buffers A and B */
    uint32_t sndcur[2], sndend[2];
    uint8_t sndcr, sndstat;
    uint8_t snd_ready;          /* bit n: buffer n set up since it played */
    QEMUTimer *snd_timer;
    void *vidc;                 /* the VIDC20, for its sample rate */
};

uint32_t acorn_iomd_read(AcornIOMDState *s, hwaddr addr);
void acorn_iomd_write(AcornIOMDState *s, hwaddr addr, uint32_t val);
void acorn_iomd_set_flyback(AcornIOMDState *s, bool level);
/* The mouse buttons at &3310000, low when pressed: left 6, middle 5, right 4 */
uint8_t acorn_iomd_buttons(AcornIOMDState *s);

/* ------------------------------------------------------------------ */
/* VIDC20                                                             */

#define TYPE_ACORN_VIDC20 "acorn-vidc20"
OBJECT_DECLARE_SIMPLE_TYPE(AcornVIDC20State, ACORN_VIDC20)

struct AcornVIDC20State {
    SysBusDevice parent_obj;

    AcornIOMDState *iomd;
    MemoryRegion *vram, *dram;
    uint64_t dram_base;           /* physical address of dram */
    QemuConsole *con;
    QEMUTimer *vsync_timer;
    bool in_flyback;

    uint32_t palette[256];
    uint8_t palindex;
    uint32_t border, cursor_pal[3];
    uint32_t hcr, hdsr, hder, hcsr, vcr, vdsr, vder, vcsr, vcer;
    uint32_t control, sfr, sctl, fsyn, ereg, dctl;

    int width, height;
    bool invalidate;

    /* sound: 16-bit stereo from IOMD sound DMA */
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    void *ring;                   /* samples on their way to the host */
    uint8_t stereo[8];            /* 8-bit sound: each channel's position */
    int32_t ulaw[256];
    uint32_t snd_chan;
    int32_t snd_l, snd_r;
};

void acorn_vidc20_write(AcornVIDC20State *s, uint32_t val);
/* Sound DMA: play len bytes from guest physical address addr */
void acorn_vidc20_play(AcornVIDC20State *s, hwaddr addr, uint32_t len);
/* How long VIDC20 takes to play len bytes of sound */
int64_t acorn_vidc20_sound_ns(AcornVIDC20State *s, uint32_t len);

#endif
