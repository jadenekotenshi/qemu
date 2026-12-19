/*
 * Acorn Archimedes chip set: MEMC, IOC, VIDC and the keyboard link.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_ACORN_H
#define HW_ARM_ACORN_H

#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "qemu/audio.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/scsi/scsi.h"
#include "chardev/char-fe.h"

/* The 26-bit address map that the MEMC decodes. */
#define ACORN_LOGICAL_SIZE   0x02000000  /* translated through the CAM */
#define ACORN_PHYS_RAM_BASE  0x02000000  /* 16 MB of physical RAM */
#define ACORN_PHYS_RAM_SIZE  0x01000000
#define ACORN_MIN_RAM        (512 * KiB)    /* the smallest RAM fitted */
#define ACORN_IO_BASE        0x03000000  /* IOC and expansion cards */
#define ACORN_IO_SIZE        0x00400000
#define ACORN_HIGH_BASE      0x03400000  /* ROM reads; VIDC/MEMC/CAM writes */
#define ACORN_HIGH_SIZE      0x00c00000
#define ACORN_VIDC_BASE      0x03400000
#define ACORN_MEMC_REG_BASE  0x03600000
#define ACORN_ROM_HIGH_BASE  0x03800000
/* Outside the 26-bit space: where writes to the latched boot ROM go. */
#define ACORN_SINK_BASE      0x04000000
#define ACORN_SINK_SIZE      0x00800000

/* ------------------------------------------------------------------ */
/* MEMC: memory controller, MMU and DMA address generators            */

#define TYPE_ACORN_MEMC "acorn-memc"
OBJECT_DECLARE_SIMPLE_TYPE(AcornMEMCState, ACORN_MEMC)

#define ACORN_MEMC_PAGES 0x2000  /* logical pages of 4 KB */

struct AcornMEMCState {
    SysBusDevice parent_obj;

    MemoryRegion high;       /* ROM device: ROM reads, register writes */
    MemoryRegion sink;       /* swallows writes to the latched ROM */
    uint32_t memc_count;     /* 1, or 4 on the A540 */

    DeviceState *vidc;

    /* CAM: physical page of each logical page, or -1 */
    int16_t pages[ACORN_MEMC_PAGES];
    uint8_t ppl[ACORN_MEMC_PAGES];

    uint32_t control;
    bool latchrom;
    bool os_mode;
    uint32_t page_shift;     /* 12..15 */

    /* DMA address generators, byte addresses in physical RAM */
    uint32_t vinit, vstart, vend, cinit;
    uint32_t sstart, send;        /* the next sound buffer, as written */
    uint32_t spos, scur_start, scur_end;  /* the buffer being played */
    uint32_t snext;               /* 2: Sstart and Send both written */
    qemu_irq sirq;           /* sound buffer swapped: IOC IRQ B bit 1 */
};

void acorn_memc_set_rom(AcornMEMCState *s, const uint8_t *data, uint32_t size);
bool acorn_memc_video_dma(AcornMEMCState *s);
bool acorn_memc_sound_dma(AcornMEMCState *s);
/*
 * Sound DMA: the physical RAM offset of the next 16 bytes to play, then
 * step to the following ones (swapping buffers at the end of one).
 */
uint32_t acorn_memc_sound_next(AcornMEMCState *s);

/* ------------------------------------------------------------------ */
/* IOC: interrupts, timers, keyboard serial link, control port        */

#define TYPE_ACORN_IOC "acorn-ioc"
OBJECT_DECLARE_SIMPLE_TYPE(AcornIOCState, ACORN_IOC)

/* IRQ A */
#define IOC_IRQA_PRINTER_BUSY   0x01
#define IOC_IRQA_SERIAL_RING    0x02
#define IOC_IRQA_PRINTER_ACK    0x04
#define IOC_IRQA_VFLYBACK       0x08
#define IOC_IRQA_POR            0x10
#define IOC_IRQA_TIMER0         0x20
#define IOC_IRQA_TIMER1         0x40
#define IOC_IRQA_FORCE          0x80
/* IRQ B */
#define IOC_IRQB_PODULE_FIQ     0x01
#define IOC_IRQB_SOUND          0x02
#define IOC_IRQB_SERIAL         0x04
#define IOC_IRQB_HDD            0x08
#define IOC_IRQB_DISC           0x10
#define IOC_IRQB_PODULE_IRQ     0x20
#define IOC_IRQB_KART_TX        0x40
#define IOC_IRQB_KART_RX        0x80
/* FIQ */
#define IOC_FIQ_DISC_DATA       0x01
#define IOC_FIQ_DISC_IRQ        0x02
#define IOC_FIQ_ECONET          0x04
#define IOC_FIQ_PODULE          0x40
#define IOC_FIQ_FORCE           0x80

/*
 * GPIO inputs of the IOC device, in order: 8 for IRQ A bits, 8 for
 * IRQ B bits, 8 for FIQ bits.  Level sensitive, except IRQ A bit 3
 * (flyback, rising edge) and bit 2 (falling edge).
 */
#define IOC_GPIO_IRQA(n)  (n)
#define IOC_GPIO_IRQB(n)  (8 + (n))
#define IOC_GPIO_FIQ(n)   (16 + (n))

typedef struct AcornKbdState AcornKbdState;

struct AcornIOCState {
    SysBusDevice parent_obj;

    MemoryRegion regs;
    qemu_irq irq, fiq;

    uint8_t irqa, irqb, fiqs;      /* latched/level status */
    uint8_t irqa_in, irqb_in, fiq_in;
    uint8_t mska, mskb, mskf;

    uint16_t latch[4];
    uint16_t out[4];
    int64_t  t_start[4];           /* virtual time of the last reload */
    QEMUTimer *timer[4];

    uint8_t ctrl;                  /* control port outputs C0..C5 */
    /* control port inputs, ORed with the I2C lines */
    uint8_t ctrl_in;
    bool flyback;

    /* KART */
    uint8_t kart_rx;
    QEMUTimer *kart_tx_timer;
    AcornKbdState *kbd;

    bitbang_i2c_interface bitbang;
    I2CBus *i2c;
    int sda_out;
};

uint8_t acorn_ioc_read(AcornIOCState *s, hwaddr addr);
void acorn_ioc_write(AcornIOCState *s, hwaddr addr, uint8_t val);
void acorn_ioc_kart_receive(AcornIOCState *s, uint8_t val);
void acorn_ioc_set_flyback(AcornIOCState *s, bool level);

/* ------------------------------------------------------------------ */
/* Keyboard (high-level model of the keyboard micro on the KART link) */

AcornKbdState *acorn_kbd_new(AcornIOCState *ioc);
void acorn_kbd_reset(AcornKbdState *k);
void acorn_kbd_host_write(AcornKbdState *k, uint8_t val);

/* ------------------------------------------------------------------ */
/* VIDC1a: video and sound                                            */

#define TYPE_ACORN_VIDC "acorn-vidc"
OBJECT_DECLARE_SIMPLE_TYPE(AcornVIDCState, ACORN_VIDC)

struct AcornVIDCState {
    SysBusDevice parent_obj;

    AcornMEMCState *memc;
    MemoryRegion *ram;            /* physical RAM, for video/cursor DMA */
    uint32_t ram_size;
    QemuConsole *con;
    qemu_irq flyback;             /* to IOC IRQ A bit 3 and control bit 7 */
    QEMUTimer *vsync_timer;
    bool in_flyback;

    uint32_t palette[16];
    uint32_t border, cursor_pal[3];
    uint32_t regs[64];            /* raw register values, by address >> 2 */
    uint32_t control;
    uint32_t clock;               /* the pixel clock source, Hz */
    uint8_t stereo[8];
    uint8_t sfr;

    /* screen */
    int width, height;
    bool invalidate;
    uint32_t pal_rgb[256];

    /* sound */
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    int32_t ulaw[256];
    uint32_t snd_frac;            /* 16.16 VIDC samples per host frame */
    uint8_t snd_buf[16];          /* the 16 bytes of the last sound DMA */
    unsigned snd_idx;
    unsigned snd_chan;
    int16_t snd_l, snd_r;
};

void acorn_vidc_write(AcornVIDCState *s, uint32_t val);
/* The IOEB picks the clock VIDC divides: 24, 25.175 or 36 MHz */
void acorn_vidc_set_clock(AcornVIDCState *s, uint32_t hz);

/* ------------------------------------------------------------------ */
/* Expansion cards (podules)                                          */

/*
 * A card is a sysbus device with two 16 KB windows: MMIO 0 is its IOC
 * space (bank 4, slot n at n * &4000, in all four timing ranges), MMIO 1
 * its MEMC space (&3000000 + n * &4000).  IRQ 0 is its interrupt.
 */
#define ACORN_PODULE_SPACE   0x4000

#define TYPE_ACORN_ETHER1 "acorn-ether1"
#define TYPE_ACORN_ETHER3 "acorn-ether3"
#define TYPE_ACORN_AKA31 "acorn-aka31"

/* The SCSI bus of an AKA31 card, for its disks */
SCSIBus *acorn_aka31_scsi_bus(DeviceState *dev);

#define TYPE_ACORN_ICS_IDE "acorn-ics-ide"
OBJECT_DECLARE_SIMPLE_TYPE(AcornICSIDEState, ACORN_ICS_IDE)

struct AcornICSIDEState {
    SysBusDevice parent_obj;

    MemoryRegion ioc, memc, data;
    DeviceState *ide;
    qemu_irq irq;
    char *romfile;
    uint8_t *rom;
    uint32_t rom_size;
    uint8_t latch[2];
    bool ide_irq;
    uint8_t rd_hi, wr_hi;     /* the data register's high byte latches */
};

void acorn_ics_ide_attach(AcornICSIDEState *s, DriveInfo *hd0,
                          DriveInfo *hd1);

/* ------------------------------------------------------------------ */
/* Chips and Technologies 82C710 on the A5000                         */

/*
 * The 82C710 holds a floppy controller, an IDE interface, a 16450 serial
 * port and a printer port at their PC ports, which the A5000 puts at
 * &3010000 + port * 4.  IRQs: 0 floppy, 1 floppy DRQ, 2 IDE, 3 serial,
 * 4 printer, 5 the floppy index pulse.
 */
#define TYPE_ACORN_82C710 "acorn-82c710"
OBJECT_DECLARE_SIMPLE_TYPE(Acorn82C710State, ACORN_82C710)

struct Acorn82C710State {
    SysBusDevice parent_obj;

    DeviceState *fdc, *ide, *serial;
    qemu_irq out[6];
    CharFrontend lpt;
    QEMUTimer *lpt_timer;
    uint8_t lpt_data, lpt_ctrl;
    uint8_t cfg_mode, cfg711, cfg_index, cfg_addr;
    uint8_t cfg[16];
    uint8_t device_id;          /* config register &0D: &65 on a 37C665 */
};

uint32_t acorn_82c710_read(Acorn82C710State *s, unsigned port, unsigned size);
void acorn_82c710_write(Acorn82C710State *s, unsigned port, uint32_t val,
                        unsigned size);
uint8_t acorn_82c710_dack_read(Acorn82C710State *s, bool tc);
void acorn_82c710_dack_write(Acorn82C710State *s, uint8_t val, bool tc);
/* IDE discs; floppies are its properties fdd0 and fdd1 */
void acorn_82c710_attach(Acorn82C710State *s, DriveInfo *hd0,
                         DriveInfo *hd1);

#endif
