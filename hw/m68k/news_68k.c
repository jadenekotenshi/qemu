/*
 * Sony NEWS workstations with one 68030: the NWS-1250 laptop and the
 * NWS-1580 desktop
 *
 * Both have a 68030 with a 68882 at 25 MHz, SCSI, a 3.5 inch floppy drive,
 * Ethernet and two serial ports, much the same but at other addresses.
 *
 * The NWS-1250, with up to 12 MiB of RAM and a 1120x780 one-bit LCD:
 *
 *   00000000  RAM; after a reset the monitor ROM, until a write to e1040000.
 *             RAM shows up again at 40000000, 80000000 and c0000000
 *   e0000000  monitor ROM, 128 KiB
 *   e1000000  power: 0 turns it off
 *   e1080000  memory controller: the monitor ROM sets it up
 *   e10c0000  software interrupt, level 2; e1100000 the same, level 1
 *   e1140000  timer: 0 on, 1 clear its interrupt (level 6), 2 rate
 *   e1200000  interrupt status
 *   e1240000  keyboard, e1280000 mouse (level 5)
 *   e12c0000  printer port, e1600000 its data
 *   e1400000  ID PROM, e1420000 M48T02 clock and NVRAM
 *   e1480000  LCD timing controller, e1500001 LEDs, e1500002 LCD on
 *   e1580000  82077 floppy, e15c0000 its data
 *   e1640000  1 while the floppy is in use
 *   e1680000  DIP switches
 *   e1780000  Z85C30 SCC: channel B at 0, channel A at 2 (level 5, vectors
 *             of its own)
 *   e1900000  CXD1185 SCSI, e1c00000 its DMA, DMAC 0266
 *   e1a00000  16 KiB of RAM of the Am7990 LANCE, e1a40000 its registers
 *   e2000000  font ROM, 1 MiB
 *   e4000000  LCD video RAM
 *   f0000000  expansion bus: a bus error when nothing is there
 *
 * The NWS-1580, with up to 16 MiB of RAM and a 1024x768 colour screen:
 *
 *   00000000  RAM, as above; the write is to e1200000
 *   e0000000  monitor ROM, 64 KiB
 *   e0c40000  printer port; its status is at e0f40000 and e1c00300
 *   e0c80000  uPD72067 floppy, e0c80100 its data
 *   e0cc0000  CXD1180 SCSI, a 5380; e0e80000 its DMA, DMAC 0266
 *   e0d00000  keyboard and mouse
 *   e0d40000  Z85C30 SCC, as above
 *   e0d80000  M48T02 clock and NVRAM
 *   e0dc0000  LEDs
 *   e0e00000  16 KiB of RAM of the Am7990 LANCE, e0f00000 its registers
 *   e1000000  timer, 100 Hz: 1 on, 0 clear its interrupt (level 6)
 *   e1180000  software interrupt, level 2; e1280000 the same, level 1
 *   e1380000  power: 0 turns it off
 *   e1c00000  ID PROM, e1c00100 DIP switches, e1c00200 interrupt status
 *   f0000000  expansion bus; f0fc0000 POP-COLOR frame buffer (level 3)
 *
 * The floppy controllers have no DMA: each byte is a level 7 interrupt.
 *
 * The monitor ROMs and the fonts are those of MAME's sets nws1250 and
 * nws1580, found in the -L directories under the names they have there;
 * -bios gives another monitor ROM. The ID PROM is made up here, with the
 * MAC address of the -nic option.
 *
 * Written from MAME's news_68k.cpp, which is Copyright (c) Patrick
 * Mackinlay and Brice Onken, BSD-3-Clause, and NetBSD's sys/arch/news68k.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/block/fdc.h"
#include "hw/char/escc.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/display/news_lcd.h"
#include "hw/display/news_popc.h"
#include "hw/dma/news_dmac_0266.h"
#include "hw/input/news_hid.h"
#include "hw/misc/news_idrom.h"
#include "hw/net/news_lance.h"
#include "hw/scsi/cxd1185.h"
#include "hw/scsi/ncr5380.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/m68k/cpu.h"
#include "trace.h"

#define TYPE_NEWS_68K_MACHINE MACHINE_TYPE_NAME("news-68k")
OBJECT_DECLARE_TYPE(News68kState, News68kClass, NEWS_68K_MACHINE)

#define KROM_SIZE       (1 * MiB)
#define RAM_MIRROR      0x40000000

/* Where the parts that both boards have are */
typedef struct News68kBoard {
    const char *eprom_file;
    uint32_t eprom_size;
    uint32_t max_ram;
    uint32_t scc_hz;
    hwaddr power, ram_on, soft, ast, intst, sw1, idrom;
    hwaddr fdc_data, scc, rtc, dmac, lance, lance_ram;
    /* the rest of the board, before the interrupts can come */
    void (*init)(News68kState *s, qemu_irq *irq);
} News68kBoard;

struct News68kClass {
    MachineClass parent_class;

    const News68kBoard *board;
};

/* interrupts: the first eight are the bits of the status register */
enum {
    NIRQ_IPI1, NIRQ_IPI3, NIRQ_LANCE, NIRQ_AUDIO, NIRQ_VME2, NIRQ_FDC,
    NIRQ_PRINTER, NIRQ_SCSI,
    NIRQ_AST, NIRQ_SOFT, NIRQ_KBD, NIRQ_MOUSE, NIRQ_SCC, NIRQ_TIMER,
    NIRQ_FDC_DATA, NIRQ_COUNT
};

/* DIP switches, SW1: a switch that is on reads as 0 */
#define SW1_CONSOLE     0x07
#define SW1_CONSOLE_SERIAL 0x07
#define SW1_CONSOLE_SCREEN 0x05  /* the LCD, or the POP-COLOR */
#define SW1_BOOT_SCSI   0x08
#define SW1_NO_AUTOBOOT 0x10
#define SW1_NO_DIAG     0x20
#define SW1_UNUSED      0xc0

/*
 * What the timer counts is not known. NEWS-OS, which runs at 100 Hz, sets
 * the rate to 976.
 */
#define TIMER_PERIOD_NS(rate)   (9760000000ULL / (rate))
#define TIMER_RATE_100HZ        976

/* 82077 */
#define FDC_SRA         0
#define FDC_DOR         2
#define FDC_MSR         4
#define FDC_FIFO        5
#define SRA_NDRV2       0x40
#define DOR_NRESET      0x04
#define MSR_RQM         0x80
#define MSR_NONDMA      0x20

/*
 * The 1500 series has one monitor ROM for all its models. The ID PROM says
 * which one it is; the numbers are from the table in the ROM.
 */
typedef struct News68kModel {
    const char *name;
    uint8_t id;
} News68kModel;

static const News68kModel nws1500_models[] = {
    { "nws1580", 0x4d },        /* the default */
    { "nws1510", 0x4e },
    { "nws1530", 0x4c },
    { "pws1520", 0x4a },
    { "pws1550", 0x49 },
    { "pws1560", 0x4b },
};

struct News68kState {
    MachineState parent_obj;

    M68kCPU *cpu;
    DeviceState *hid, *dmac, *scsi, *fdc, *escc, *rtc, *lance;
    DeviceState *lcd;           /* NWS-1250 */
    DeviceState *popc;          /* NWS-1580 */
    MemoryRegion *fdc_mr;
    BlockBackend *fdc_blk;

    MemoryRegion unmapped, berr, eprom, eprom_low, ram_alias[3], krom, power,
                 ram_on, soft, ast, timer_io, intst_io, printer,
                 printer_data, idrom, lctc, led, fdc_io, fdc_data, fdc_use,
                 memctl, sw1, printer_status[2], hid_alias[3], ignore[5];
    uint8_t idrom_data[NEWS_IDROM_SIZE];

    QEMUTimer *timer;
    int64_t timer_next;
    uint16_t timer_rate;
    bool timer_ien;
    uint32_t irqs;
    uint8_t dip;
    bool printer_ien;
    bool fdc_irq;
    bool fdc_on;
    bool fdc_busy;              /* in an access to the chip */
    bool fdc_drq;
    bool fdc_result;            /* an auxiliary command left a status byte */
    QEMUTimer *fdc_timer;

    bool autoboot, diag, serial_console;
    const News68kModel *model;  /* NWS-1580 */
};

/* ---- interrupts -------------------------------------------------------- */

static void news_int_check(News68kState *s)
{
    static const uint8_t levels[NIRQ_COUNT] = {
        [NIRQ_IPI1] = 3, [NIRQ_IPI3] = 4, [NIRQ_LANCE] = 4,
        [NIRQ_AUDIO] = 4, [NIRQ_VME2] = 3, [NIRQ_FDC] = 3,
        [NIRQ_PRINTER] = 3, [NIRQ_SCSI] = 4, [NIRQ_AST] = 1,
        [NIRQ_SOFT] = 2, [NIRQ_KBD] = 5, [NIRQ_MOUSE] = 5, [NIRQ_SCC] = 5,
        [NIRQ_TIMER] = 6, [NIRQ_FDC_DATA] = 7,
    };
    uint32_t on = s->irqs & ~(s->printer_ien ? 0 : 1U << NIRQ_PRINTER);
    int level = 0;

    while (on) {
        level = MAX(level, levels[ctz32(on)]);
        on &= on - 1;
    }
    m68k_set_irq_level(s->cpu, level, level ? 24 + level : 0);
}

static void news_set_irq(void *opaque, int n, int level)
{
    News68kState *s = opaque;
    uint32_t irqs = deposit32(s->irqs, n, 1, !!level);

    if (irqs != s->irqs) {
        s->irqs = irqs;
        trace_news_68k_irq(n, level, irqs);
        news_int_check(s);
    }
}

static int news_iack(void *opaque, int level)
{
    News68kState *s = opaque;

    if (level == 5 && (s->irqs & (1U << NIRQ_SCC))) {
        return escc_iack(ESCC(s->escc));
    }
    return 24 + level;
}

/* ---- timer ------------------------------------------------------------- */

static void news_timer(void *opaque)
{
    News68kState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t period = TIMER_PERIOD_NS(MAX(s->timer_rate, 1));

    if (s->timer_ien) {
        news_set_irq(s, NIRQ_TIMER, 1);
    }
    s->timer_next += period;
    if (s->timer_next < now) {
        /* the host was away: ticks are lost, not sent in a burst */
        s->timer_next = now + period;
    }
    timer_mod(s->timer, s->timer_next);
}

static void news_timer_start(News68kState *s)
{
    s->timer_ien = true;
    s->timer_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                    TIMER_PERIOD_NS(MAX(s->timer_rate, 1));
    timer_mod(s->timer, s->timer_next);
}

static void news_timer_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    News68kState *s = opaque;

    trace_news_68k_timer(addr, val);
    switch (addr) {
    case 0:
        if (val) {
            news_timer_start(s);
        } else {
            timer_del(s->timer);
            news_set_irq(s, NIRQ_TIMER, 0);
        }
        break;
    case 1:
        if (val) {
            news_set_irq(s, NIRQ_TIMER, 0);
        }
        break;
    case 2:
        s->timer_rate = deposit32(s->timer_rate, 8, 8, val);
        break;
    case 3:
        s->timer_rate = deposit32(s->timer_rate, 0, 8, val);
        break;
    }
}

/*
 * NWS-1580: the interrupt handler writes 0 and 1. The time between two ticks
 * does not depend on when it does so.
 */
static void news_timer100_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    News68kState *s = opaque;

    trace_news_68k_timer(addr, val);
    if (addr) {
        return;
    }
    s->timer_ien = val != 0;
    if (!val) {
        news_set_irq(s, NIRQ_TIMER, 0);
    } else if (!timer_pending(s->timer)) {
        s->timer_rate = TIMER_RATE_100HZ;
        news_timer_start(s);
    }
}

/* ---- ports ------------------------------------------------------------- */

static uint64_t news_unmapped_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "news: read of 0x%08" HWADDR_PRIx "\n", addr);
    return 0;
}

static void news_unmapped_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "news: write of 0x%08" HWADDR_PRIx " = 0x%02"
                  PRIx64 "\n", addr, val);
}

static uint64_t news_zero_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void news_ignore_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

/* Registers of bytes: the memory core splits the wider accesses */
#define NEWS_BYTE_OPS(name, rd, wr)                 \
    static const MemoryRegionOps name = {           \
        .read = rd,                                 \
        .write = wr,                                \
        .endianness = DEVICE_BIG_ENDIAN,            \
        .valid.min_access_size = 1,                 \
        .valid.max_access_size = 4,                 \
        .impl.min_access_size = 1,                  \
        .impl.max_access_size = 1,                  \
    }

NEWS_BYTE_OPS(news_unmapped_ops, news_unmapped_read, news_unmapped_write);
NEWS_BYTE_OPS(news_zero_ops, news_zero_read, news_ignore_write);
NEWS_BYTE_OPS(news_timer_ops, news_zero_read, news_timer_write);
NEWS_BYTE_OPS(news_timer100_ops, news_zero_read, news_timer100_write);

static MemTxResult news_berr_read(void *opaque, hwaddr addr, uint64_t *data,
                                  unsigned size, MemTxAttrs attrs)
{
    *data = 0;
    return MEMTX_DECODE_ERROR;
}

static MemTxResult news_berr_write(void *opaque, hwaddr addr, uint64_t data,
                                   unsigned size, MemTxAttrs attrs)
{
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps news_berr_ops = {
    .read_with_attrs = news_berr_read,
    .write_with_attrs = news_berr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void news_power_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    trace_news_68k_power(val);
    if (addr == 0 && !val) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

NEWS_BYTE_OPS(news_power_ops, news_zero_read, news_power_write);

static void news_ram_on_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    News68kState *s = opaque;

    memory_region_set_enabled(&s->eprom_low, false);
}

NEWS_BYTE_OPS(news_ram_on_ops, news_zero_read, news_ram_on_write);

static void news_soft_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    if (addr == 0) {
        news_set_irq(opaque, NIRQ_SOFT, val != 0);
    }
}

NEWS_BYTE_OPS(news_soft_ops, news_zero_read, news_soft_write);

static void news_ast_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    if (addr == 0) {
        news_set_irq(opaque, NIRQ_AST, val != 0);
    }
}

NEWS_BYTE_OPS(news_ast_ops, news_zero_read, news_ast_write);

static uint64_t news_intst_read(void *opaque, hwaddr addr, unsigned size)
{
    News68kState *s = opaque;

    return addr == 0 ? s->irqs & 0xff : 0;
}

NEWS_BYTE_OPS(news_intst_ops, news_intst_read, news_ignore_write);

/* No printer: fault and busy */
static uint64_t news_printer_read(void *opaque, hwaddr addr, unsigned size)
{
    News68kState *s = opaque;

    return addr == 0 ? 0x06 | extract32(s->irqs, NIRQ_PRINTER, 1) : 0;
}

static void news_printer_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    News68kState *s = opaque;

    if (addr == 2) {
        s->printer_ien = val != 0;
        news_int_check(s);
    } else if (addr == 3) {
        news_set_irq(s, NIRQ_PRINTER, 0);
    }
}

NEWS_BYTE_OPS(news_printer_ops, news_printer_read, news_printer_write);

/* NWS-1580: data, strobe, interrupt clear, interrupt on */
static void news_printer1580_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
    if (addr == 2) {
        news_printer_write(opaque, 3, val, size);
    } else if (addr == 3) {
        news_printer_write(opaque, 2, val, size);
    }
}

NEWS_BYTE_OPS(news_printer1580_ops, news_zero_read, news_printer1580_write);

static uint64_t news_printer_busy_read(void *opaque, hwaddr addr,
                                       unsigned size)
{
    News68kState *s = opaque;

    return addr == 0 ? 0x10 | extract32(s->irqs, NIRQ_PRINTER, 1) << 3 : 0;
}

static uint64_t news_printer_fault_read(void *opaque, hwaddr addr,
                                        unsigned size)
{
    return addr == 0 ? 0x40 : 0;
}

NEWS_BYTE_OPS(news_printer_busy_ops, news_printer_busy_read,
              news_ignore_write);
NEWS_BYTE_OPS(news_printer_fault_ops, news_printer_fault_read,
              news_ignore_write);

static uint64_t news_idrom_read(void *opaque, hwaddr addr, unsigned size)
{
    News68kState *s = opaque;

    return s->idrom_data[addr % NEWS_IDROM_SIZE];
}

NEWS_BYTE_OPS(news_idrom_ops, news_idrom_read, news_ignore_write);

static void news_led_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    News68kState *s = opaque;

    if (addr == 1) {
        trace_news_68k_leds(val);
    } else if (addr == 2) {
        news_lcd_set_enable(s->lcd, val != 0);
    }
}

NEWS_BYTE_OPS(news_led_ops, news_zero_read, news_led_write);

static void news_led1580_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    if (addr == 0) {
        trace_news_68k_leds(val);
    }
}

NEWS_BYTE_OPS(news_led1580_ops, news_zero_read, news_led1580_write);

/* the monitor ROM and NEWS-OS read different bytes */
static uint64_t news_sw1_read(void *opaque, hwaddr addr, unsigned size)
{
    return ((News68kState *)opaque)->dip;
}

NEWS_BYTE_OPS(news_sw1_ops, news_sw1_read, news_ignore_write);

/* ---- floppy ------------------------------------------------------------ */

/*
 * The controller runs in its DMA mode here and has nobody who does the DMA: its
 * request is the level 7 interrupt, and software moves a byte at a port.
 * LEMU's controller moves the data through its FIFO. That mode looks other
 * than the DMA mode in the status and interrupts at the start.
 *
 * On the board a byte comes every 16 us, long after the handler of the last
 * one has ended. Level 7 can't be masked, so a request that comes before that
 * would interrupt the handler itself. Here the next byte waits for its RTE.
 */
#define FDC_FIRST_NS    50000

static uint8_t news_fdc_get(News68kState *s, int reg)
{
    uint64_t val = 0xff;

    memory_region_dispatch_read(s->fdc_mr, reg, &val, MO_8,
                                MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void news_fdc_put(News68kState *s, int reg, uint8_t val)
{
    memory_region_dispatch_write(s->fdc_mr, reg, val, MO_8,
                                 MEMTXATTRS_UNSPECIFIED);
}

/* The chip has or wants a byte, and no handler is at work on the last one */
static void news_fdc_request(void *opaque)
{
    News68kState *s = opaque;

    if (s->fdc_drq && !s->cpu->env.nmi_frame) {
        news_set_irq(s, NIRQ_FDC_DATA, 1);
    }
}

static void news_fdc_set_drq(News68kState *s, bool on)
{
    if (on && !s->fdc_drq) {
        timer_mod(s->fdc_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                FDC_FIRST_NS);
    } else if (!on) {
        timer_del(s->fdc_timer);
        news_set_irq(s, NIRQ_FDC_DATA, 0);
    }
    s->fdc_drq = on;
}

static void news_fdc_update(News68kState *s)
{
    uint8_t msr = s->fdc_on ? news_fdc_get(s, FDC_MSR) : 0;
    bool data = msr & MSR_NONDMA;

    news_fdc_set_drq(s, data && (msr & MSR_RQM));
    news_set_irq(s, NIRQ_FDC, s->fdc_irq && !data);
}

static void news_fdc_set_irq(void *opaque, int n, int level)
{
    News68kState *s = opaque;

    s->fdc_irq = level;
    if (!s->fdc_busy) {
        news_fdc_update(s);
    }
}

static uint64_t news_fdc_read(void *opaque, hwaddr addr, unsigned size)
{
    News68kState *s = opaque;
    uint8_t val;

    s->fdc_busy = true;
    val = news_fdc_get(s, addr);
    s->fdc_busy = false;
    if (addr == FDC_MSR && (val & MSR_NONDMA)) {
        val &= ~(MSR_NONDMA | MSR_RQM);
    } else if (addr == FDC_SRA) {
        /* there is no second drive: the pin says that no disk is in */
        val = blk_is_inserted(s->fdc_blk) ? val & ~SRA_NDRV2
                                          : val | SRA_NDRV2;
    }
    news_fdc_update(s);
    trace_news_68k_fdc_read(addr, val);
    return val;
}

static void news_fdc_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    News68kState *s = opaque;

    trace_news_68k_fdc_write(addr, val);
    if (addr == FDC_DOR) {
        s->fdc_on = val & DOR_NRESET;
    }
    s->fdc_busy = true;
    news_fdc_put(s, addr, val);
    s->fdc_busy = false;
    news_fdc_update(s);
}

NEWS_BYTE_OPS(news_fdc_ops, news_fdc_read, news_fdc_write);

/*
 * NWS-1580: the uPD72067 has its status at 0 and its data at 1. A write to 0
 * is an auxiliary command, and some of them leave a status byte to read.
 */
static uint64_t news_fdc1580_read(void *opaque, hwaddr addr, unsigned size)
{
    News68kState *s = opaque;

    if (addr > 1) {
        return 0xff;
    }
    if (s->fdc_result) {
        s->fdc_result = addr == 0;
        return addr == 0 ? 0xd0 : 0x80;     /* ready, to the host, busy */
    }
    return news_fdc_read(s, addr ? FDC_FIFO : FDC_MSR, size);
}

static void news_fdc1580_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    News68kState *s = opaque;

    if (addr == 1) {
        news_fdc_write(s, FDC_FIFO, val, size);
    } else if (addr == 0) {
        switch (val & 0x0f) {
        case 0x03:              /* external mode */
        case 0x0b:              /* internal mode */
        case 0x0e:              /* motors */
        case 0x0f:              /* format */
            s->fdc_result = true;
            break;
        case 0x06:
            if (val == 0x36) {  /* reset */
                s->fdc_result = false;
                news_fdc_write(s, FDC_MSR, 0x80, size);
            }
            break;
        }
    }
}

NEWS_BYTE_OPS(news_fdc1580_ops, news_fdc1580_read, news_fdc1580_write);

static uint64_t news_fdc_data_read(void *opaque, hwaddr addr, unsigned size)
{
    News68kState *s = opaque;
    uint8_t val = 0xff;

    if (addr == 0 && s->fdc_drq) {
        s->fdc_busy = true;
        val = news_fdc_get(s, FDC_FIFO);
        s->fdc_busy = false;
        news_set_irq(s, NIRQ_FDC_DATA, 0);
        news_fdc_update(s);
        news_fdc_request(s);
    }
    return val;
}

static void news_fdc_data_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    News68kState *s = opaque;

    if (addr == 0 && s->fdc_drq) {
        s->fdc_busy = true;
        news_fdc_put(s, FDC_FIFO, val);
        s->fdc_busy = false;
        news_set_irq(s, NIRQ_FDC_DATA, 0);
        news_fdc_update(s);
        news_fdc_request(s);
    }
}

NEWS_BYTE_OPS(news_fdc_data_ops, news_fdc_data_read, news_fdc_data_write);

/* ---- SCSI -------------------------------------------------------------- */

static int news_scsi_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    return news_dmac_0266_transfer(opaque, buf, len, to_mem);
}

static void news_cxd1185_kick(void *opaque)
{
    cxd1185_dma_kick(opaque);
}

static void news_cxd1180_kick(void *opaque)
{
    ncr5380_dma_kick(opaque);
}

static void news_scsi_set_irq(void *opaque, int n, int level)
{
    News68kState *s = opaque;

    qemu_set_irq(qdev_get_gpio_in(s->dmac, 0), level);
    news_set_irq(s, NIRQ_SCSI, level);
}

static void news_scsi_port(void *opaque, uint8_t val)
{
    news_lcd_set_dim(((News68kState *)opaque)->lcd, val & 1);
}

/* ---- machine ----------------------------------------------------------- */

static void news_io_reset(News68kState *s)
{
    timer_del(s->timer);
    timer_del(s->fdc_timer);
    s->fdc_drq = false;
    s->timer_rate = 0;
    s->timer_ien = false;
    s->printer_ien = false;
    s->fdc_irq = s->fdc_result = false;
    s->fdc_on = !s->lcd;        /* the uPD72067 has no reset bit */
    s->irqs = 0;
    news_int_check(s);
}

static void news_machine_reset(void *opaque)
{
    News68kState *s = opaque;
    const uint8_t *rom = memory_region_get_ram_ptr(&s->eprom);

    news_io_reset(s);
    memory_region_set_enabled(&s->eprom_low, true);
    cpu_reset(CPU(s->cpu));
    s->cpu->env.aregs[7] = ldl_be_p(rom);
    s->cpu->env.pc = ldl_be_p(rom + 4);
}

/* The CPU's RESET instruction */
static void news_reset_insn(void *opaque, int n, int level)
{
    News68kState *s = opaque;
    DeviceState *dev[] = {
        s->hid, s->dmac, s->scsi, s->fdc, s->escc, s->lance,
    };
    int i;

    if (level) {
        for (i = 0; i < ARRAY_SIZE(dev); i++) {
            device_cold_reset(dev[i]);
        }
        news_io_reset(s);
    }
}

static bool news_load_rom(const char *name, uint8_t *buf, size_t size)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);

    return path && load_image_size(path, buf, size) == size;
}

static void news_load_eprom(News68kState *s, const char *name, size_t size)
{
    uint8_t *rom = memory_region_get_ram_ptr(&s->eprom);
    int i;

    if (!news_load_rom(name, rom, size)) {
        if (!qtest_enabled()) {
            error_report("could not load the monitor ROM '%s': give its "
                         "folder with -L, or the file with -bios", name);
            exit(1);
        }
        return;
    }
    /* the dumps of the 16-bit chip have the low byte first */
    if (rom[4] != 0xe0) {
        for (i = 0; i < size; i += 2) {
            stw_be_p(rom + i, lduw_le_p(rom + i));
        }
    }
}

static void news_load_krom(News68kState *s)
{
    static const char * const names[2] = {
        "mb834200b_u44.bin", "mb834200b_u45.bin"
    };
    uint8_t *krom = memory_region_get_ram_ptr(&s->krom);
    int n;

    memset(krom, 0xff, KROM_SIZE);
    for (n = 0; n < 2; n++) {
        if (!news_load_rom(names[n], krom + n * KROM_SIZE / 2,
                           KROM_SIZE / 2) && !qtest_enabled()) {
            warn_report("news: no font ROM %s: no kanji on the console",
                        names[n]);
        }
    }
}

static DeviceState *news_sysbus(const char *type, hwaddr base)
{
    DeviceState *dev = qdev_new(type);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    return dev;
}

static void news_io(News68kState *s, MemoryRegion *mr,
                    const MemoryRegionOps *ops, const char *name, hwaddr base,
                    uint64_t size)
{
    memory_region_init_io(mr, OBJECT(s), ops, s, name, size);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

static void news_memory_init(News68kState *s, const News68kBoard *board)
{
    MemoryRegion *sysmem = get_system_memory();
    MachineState *machine = MACHINE(s);
    int i;

    memory_region_init_io(&s->unmapped, OBJECT(s), &news_unmapped_ops, s,
                          "news.unmapped", 4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, &s->unmapped, -1000);
    memory_region_add_subregion(sysmem, 0, machine->ram);
    for (i = 0; i < ARRAY_SIZE(s->ram_alias); i++) {
        memory_region_init_alias(&s->ram_alias[i], OBJECT(s),
                                 "news.ram-mirror", machine->ram, 0,
                                 machine->ram_size);
        memory_region_add_subregion(sysmem, (hwaddr)RAM_MIRROR * (i + 1),
                                    &s->ram_alias[i]);
    }
    memory_region_init_rom(&s->eprom, NULL, "news.eprom", board->eprom_size,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0xe0000000, &s->eprom);
    memory_region_init_alias(&s->eprom_low, OBJECT(s), "news.eprom-low",
                             &s->eprom, 0, board->eprom_size);
    memory_region_add_subregion_overlap(sysmem, 0, &s->eprom_low, 1);
    news_load_eprom(s, machine->firmware ?: board->eprom_file,
                    board->eprom_size);
    news_io(s, &s->berr, &news_berr_ops, "news.berr", 0xf0000000, 256 * MiB);
}

static void news_fdc_init(News68kState *s)
{
    DriveInfo *fd = drive_get(IF_FLOPPY, 0, 0);
    DeviceState *drv;
    SysBusDevice *sbd;

    s->fdc = qdev_new("sysbus-fdc");
    qdev_prop_set_enum(s->fdc, "fallback", FLOPPY_DRIVE_TYPE_144);
    qdev_prop_set_bit(s->fdc, "strict-pio", true);
    sbd = SYS_BUS_DEVICE(s->fdc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(news_fdc_set_irq, s, 0));
    s->fdc_mr = sysbus_mmio_get_region(sbd, 0);

    drv = qdev_new("floppy");
    qdev_prop_set_uint32(drv, "unit", 0);
    qdev_prop_set_enum(drv, "drive-type", FLOPPY_DRIVE_TYPE_144);
    if (fd) {
        qdev_prop_set_drive_err(drv, "drive", blk_by_legacy_dinfo(fd),
                                &error_fatal);
    }
    qdev_realize_and_unref(drv, QLIST_FIRST(&s->fdc->child_bus),
                           &error_fatal);
    s->fdc_blk = blk_by_dev(drv);
}

/* The second channel of the pair, A, is the first serial port */
static void news_scc_init(News68kState *s, const News68kBoard *board,
                          qemu_irq irq)
{
    DeviceState *orgate = qdev_new("or-irq");
    SysBusDevice *sbd;

    s->escc = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(s->escc, "frequency", board->scc_hz);
    qdev_prop_set_uint32(s->escc, "it_shift", 0);
    qdev_prop_set_chr(s->escc, "chrA", serial_hd(0));
    qdev_prop_set_chr(s->escc, "chrB", serial_hd(1));
    qdev_prop_set_uint32(s->escc, "chnAtype", escc_serial);
    qdev_prop_set_uint32(s->escc, "chnBtype", escc_serial);
    qdev_prop_set_bit(s->escc, "modem-lines", true);
    qdev_prop_set_bit(s->escc, "vector-readback", true);
    qdev_prop_set_bit(s->escc, "honor-mie", true);
    sbd = SYS_BUS_DEVICE(s->escc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, board->scc);

    qdev_prop_set_uint16(orgate, "num-lines", 2);
    qdev_realize_and_unref(orgate, NULL, &error_fatal);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(orgate, 0));
    sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(orgate, 1));
    qdev_connect_gpio_out(orgate, 0, irq);
}

/* Returns the two register blocks: keyboard, mouse */
static SysBusDevice *news_hid_init(News68kState *s, qemu_irq *irq)
{
    SysBusDevice *sbd;

    s->hid = qdev_new(TYPE_NEWS_HID);
    qdev_prop_set_bit(s->hid, "m68k", true);
    sbd = SYS_BUS_DEVICE(s->hid);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, irq[NIRQ_KBD]);
    sysbus_connect_irq(sbd, 1, irq[NIRQ_MOUSE]);
    return sbd;
}

static void nws1250_board_init(News68kState *s, qemu_irq *irq)
{
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd;

    memory_region_init_rom(&s->krom, NULL, "news.krom", KROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0xe2000000, &s->krom);
    news_load_krom(s);

    news_io(s, &s->memctl, &news_zero_ops, "news.memctl", 0xe1080000, 4);
    news_io(s, &s->timer_io, &news_timer_ops, "news.timer", 0xe1140000, 4);
    news_io(s, &s->printer, &news_printer_ops, "news.printer", 0xe12c0000, 4);
    news_io(s, &s->printer_data, &news_zero_ops, "news.printer-data",
            0xe1600000, 4);
    news_io(s, &s->led, &news_led_ops, "news.led", 0xe1500000, 4);
    news_io(s, &s->lctc, &news_zero_ops, "news.lctc", 0xe1480000, 0x20);
    s->lcd = news_sysbus(TYPE_NEWS_LCD, 0xe4000000);

    sbd = news_hid_init(s, irq);
    sysbus_mmio_map(sbd, 0, 0xe1240000);
    sysbus_mmio_map(sbd, 1, 0xe1280000);

    news_io(s, &s->fdc_io, &news_fdc_ops, "news.fdc", 0xe1580000, 8);
    news_io(s, &s->fdc_use, &news_zero_ops, "news.fdc-use", 0xe1640000, 4);

    s->scsi = news_sysbus(TYPE_CXD1185, 0xe1900000);
    cxd1185_set_dma(CXD1185(s->scsi), news_scsi_dma, s->dmac);
    cxd1185_set_port(CXD1185(s->scsi), news_scsi_port, s);
    news_dmac_0266_set_kick(NEWS_DMAC_0266(s->dmac), news_cxd1185_kick,
                            s->scsi);
    scsi_bus_legacy_handle_cmdline(&CXD1185(s->scsi)->bus);

    news_idrom_make(s->idrom_data, news_lance_mac(NEWS_LANCE(s->lance)), 13,
                    "MPU-13", "NWS-1250", "news1200", "mc68030");
}

static void nws1580_board_init(News68kState *s, qemu_irq *irq)
{
    /* parity, cache, cache clear, parity interrupt clear, floppy VFO */
    static const hwaddr ignore[] = {
        0xe1080000, 0xe1300000, 0xe1900000, 0xe1a00000, 0xe1b00000,
    };
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd;
    int i;

    for (i = 0; i < ARRAY_SIZE(ignore); i++) {
        news_io(s, &s->ignore[i], &news_zero_ops, "news.ignore", ignore[i],
                4);
    }
    news_io(s, &s->timer_io, &news_timer100_ops, "news.timer", 0xe1000000, 4);
    news_io(s, &s->printer, &news_printer1580_ops, "news.printer", 0xe0c40000,
            4);
    news_io(s, &s->printer_status[0], &news_printer_busy_ops,
            "news.printer-busy", 0xe0f40000, 4);
    news_io(s, &s->printer_status[1], &news_printer_fault_ops,
            "news.printer-fault", 0xe1c00300, 4);
    news_io(s, &s->led, &news_led1580_ops, "news.led", 0xe0dc0000, 4);

    /* the frame buffer card, on the expansion bus */
    s->popc = qdev_new(TYPE_NEWS_POPC);
    sbd = SYS_BUS_DEVICE(s->popc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map_overlap(sbd, 0, 0xf0fc0000, 1);
    sysbus_connect_irq(sbd, 0, irq[NIRQ_IPI1]);

    /* the keyboard at 0 to 3; the mouse without a status register at 5 to 7 */
    sbd = news_hid_init(s, irq);
    for (i = 0; i < ARRAY_SIZE(s->hid_alias); i++) {
        static const struct {
            int region, offset, size, at;
        } parts[ARRAY_SIZE(s->hid_alias)] = {
            { 0, 0, 5, 0 }, { 1, 0, 1, 5 }, { 1, 2, 2, 6 },
        };

        memory_region_init_alias(&s->hid_alias[i], OBJECT(s), "news.hid",
                                 sysbus_mmio_get_region(sbd, parts[i].region),
                                 parts[i].offset, parts[i].size);
        memory_region_add_subregion(sysmem, 0xe0d00000 + parts[i].at,
                                    &s->hid_alias[i]);
    }

    news_io(s, &s->fdc_io, &news_fdc1580_ops, "news.fdc", 0xe0c80000, 4);

    s->scsi = news_sysbus(TYPE_NCR5380, 0xe0cc0000);
    ncr5380_set_dma(NCR5380(s->scsi), news_scsi_dma, s->dmac);
    news_dmac_0266_set_kick(NEWS_DMAC_0266(s->dmac), news_cxd1180_kick,
                            s->scsi);
    scsi_bus_legacy_handle_cmdline(ncr5380_bus(NCR5380(s->scsi)));

    news_idrom_make_old(s->idrom_data, news_lance_mac(NEWS_LANCE(s->lance)),
                        s->model->id);
}

static void news_68k_init(MachineState *machine)
{
    News68kState *s = NEWS_68K_MACHINE(machine);
    const News68kBoard *board = NEWS_68K_MACHINE_GET_CLASS(s)->board;
    qemu_irq *irq;
    SysBusDevice *sbd;

    if (machine->ram_size < 4 * MiB || machine->ram_size > board->max_ram ||
        machine->ram_size % (4 * MiB)) {
        error_report("%s: RAM must be 4 to %" PRIu64 " MiB, in steps of 4",
                     MACHINE_GET_CLASS(machine)->name, board->max_ram / MiB);
        exit(1);
    }

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    s->cpu->iack = news_iack;
    s->cpu->iack_opaque = s;
    /* NEWS-OS times its delay loop at boot: too fast is a division by zero */
    s->cpu->delay_loop_hz = 25000000;
    s->cpu->nmi_edge = true;
    s->cpu->nmi_done = news_fdc_request;
    s->cpu->nmi_done_opaque = s;
    qdev_connect_gpio_out_named(DEVICE(s->cpu), "reset-out", 0,
                                qemu_allocate_irq(news_reset_insn, s, 0));
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, news_timer, s);
    s->fdc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, news_fdc_request, s);
    irq = qemu_allocate_irqs(news_set_irq, s, NIRQ_COUNT);

    news_memory_init(s, board);
    news_io(s, &s->power, &news_power_ops, "news.power", board->power, 4);
    news_io(s, &s->ram_on, &news_ram_on_ops, "news.ram-on", board->ram_on, 4);
    news_io(s, &s->soft, &news_soft_ops, "news.soft", board->soft, 4);
    news_io(s, &s->ast, &news_ast_ops, "news.ast", board->ast, 4);
    news_io(s, &s->intst_io, &news_intst_ops, "news.intst", board->intst, 4);
    news_io(s, &s->sw1, &news_sw1_ops, "news.sw1", board->sw1, 4);
    news_io(s, &s->idrom, &news_idrom_ops, "news.idrom", board->idrom,
            NEWS_IDROM_SIZE);

    s->rtc = qdev_new("sysbus-m48t02");
    qdev_prop_set_int32(s->rtc, "base-year", 1900);
    sbd = SYS_BUS_DEVICE(s->rtc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, board->rtc);

    s->lance = qdev_new(TYPE_NEWS_LANCE);
    qemu_configure_nic_device(s->lance, true, "lance");
    sbd = SYS_BUS_DEVICE(s->lance);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, board->lance);
    sysbus_mmio_map(sbd, 1, board->lance_ram);
    sysbus_connect_irq(sbd, 0, irq[NIRQ_LANCE]);

    news_scc_init(s, board, irq[NIRQ_SCC]);
    news_fdc_init(s);
    news_io(s, &s->fdc_data, &news_fdc_data_ops, "news.fdc-data",
            board->fdc_data, 4);
    s->dmac = news_sysbus(TYPE_NEWS_DMAC_0266, board->dmac);

    board->init(s, irq);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->scsi), 0,
                       qemu_allocate_irq(news_scsi_set_irq, s, 0));

    s->dip = SW1_UNUSED | SW1_BOOT_SCSI |
             (machine->enable_graphics && !s->serial_console
              ? SW1_CONSOLE_SCREEN : SW1_CONSOLE_SERIAL) |
             (s->autoboot ? 0 : SW1_NO_AUTOBOOT) | (s->diag ? 0 : SW1_NO_DIAG);

    qemu_register_reset(news_machine_reset, s);
}

static bool news_get_autoboot(Object *obj, Error **errp)
{
    return NEWS_68K_MACHINE(obj)->autoboot;
}

static void news_set_autoboot(Object *obj, bool on, Error **errp)
{
    NEWS_68K_MACHINE(obj)->autoboot = on;
}

static bool news_get_diag(Object *obj, Error **errp)
{
    return NEWS_68K_MACHINE(obj)->diag;
}

static void news_set_diag(Object *obj, bool on, Error **errp)
{
    NEWS_68K_MACHINE(obj)->diag = on;
}

static bool news_get_serial_console(Object *obj, Error **errp)
{
    return NEWS_68K_MACHINE(obj)->serial_console;
}

static void news_set_serial_console(Object *obj, bool on, Error **errp)
{
    NEWS_68K_MACHINE(obj)->serial_console = on;
}

static char *nws1580_get_model(Object *obj, Error **errp)
{
    return g_strdup(NEWS_68K_MACHINE(obj)->model->name);
}

static void nws1580_set_model(Object *obj, const char *value, Error **errp)
{
    ERRP_GUARD();
    int i;

    for (i = 0; i < ARRAY_SIZE(nws1500_models); i++) {
        if (!strcmp(value, nws1500_models[i].name)) {
            NEWS_68K_MACHINE(obj)->model = &nws1500_models[i];
            return;
        }
    }
    error_setg(errp, "unknown model '%s'", value);
    error_append_hint(errp, "The models are");
    for (i = 0; i < ARRAY_SIZE(nws1500_models); i++) {
        error_append_hint(errp, " %s", nws1500_models[i].name);
    }
    error_append_hint(errp, ".\n");
}

static void nws1580_instance_init(Object *obj)
{
    NEWS_68K_MACHINE(obj)->model = &nws1500_models[0];
}

/* NEWS-OS does not use a disk that refuses its error recovery page */
static GlobalProperty news_disk_props[] = {
    { "scsi-hd", "quirk_mode_select_ignore", "on" },
};

static void news_68k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->init = news_68k_init;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68030");
    mc->default_ram_id = "news.ram";
    mc->block_default_type = IF_SCSI;
    mc->default_nic = TYPE_NEWS_LANCE;
    mc->no_parallel = 1;
    mc->no_cdrom = 1;

    object_class_property_add_bool(oc, "autoboot", news_get_autoboot,
                                   news_set_autoboot);
    object_class_property_set_description(oc, "autoboot",
        "DIP switch 5: the monitor ROM boots the disk by itself");
    object_class_property_add_bool(oc, "diag", news_get_diag, news_set_diag);
    object_class_property_set_description(oc, "diag",
        "DIP switch 6: the monitor ROM runs its long tests");
    object_class_property_add_bool(oc, "serial-console",
                                   news_get_serial_console,
                                   news_set_serial_console);
    object_class_property_set_description(oc, "serial-console",
        "DIP switches 1 to 3: the console is the first serial port, as "
        "with -nographic, not the screen");
}

static void news_board_class_init(ObjectClass *oc, const char *desc,
                                  const News68kBoard *board)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, news_disk_props,
                     G_N_ELEMENTS(news_disk_props));
    mc->desc = desc;
    mc->default_ram_size = board->max_ram;
    NEWS_68K_MACHINE_CLASS(oc)->board = board;
}

static void nws1250_class_init(ObjectClass *oc, const void *data)
{
    static const News68kBoard board = {
        .eprom_file = "nws1200_9006_am27c1024.bin",
        .eprom_size = 128 * KiB,
        .max_ram = 12 * MiB,
        .scc_hz = 4915200,
        .power = 0xe1000000,
        .ram_on = 0xe1040000,
        .soft = 0xe10c0000,
        .ast = 0xe1100000,
        .intst = 0xe1200000,
        .sw1 = 0xe1680000,
        .idrom = 0xe1400000,
        .fdc_data = 0xe15c0000,
        .scc = 0xe1780000,
        .rtc = 0xe1420000,
        .dmac = 0xe1c00000,
        .lance = 0xe1a40000,
        .lance_ram = 0xe1a00000,
        .init = nws1250_board_init,
    };

    news_board_class_init(oc, "Sony NEWS NWS-1250 laptop (68030)", &board);
}

static void nws1580_class_init(ObjectClass *oc, const void *data)
{
    static const News68kBoard board = {
        .eprom_file = "pws-1500__ver_1.3__8906.bin",
        .eprom_size = 64 * KiB,
        .max_ram = 16 * MiB,
        .scc_hz = 3993600,
        .power = 0xe1380000,
        .ram_on = 0xe1200000,
        .soft = 0xe1180000,
        .ast = 0xe1280000,
        .intst = 0xe1c00200,
        .sw1 = 0xe1c00100,
        .idrom = 0xe1c00000,
        .fdc_data = 0xe0c80100,
        .scc = 0xe0d40000,
        .rtc = 0xe0d80000,
        .dmac = 0xe0e80000,
        .lance = 0xe0f00000,
        .lance_ram = 0xe0e00000,
        .init = nws1580_board_init,
    };

    news_board_class_init(oc, "Sony NEWS NWS-1580 desktop (68030)", &board);

    object_class_property_add_str(oc, "model", nws1580_get_model,
                                  nws1580_set_model);
    object_class_property_set_description(oc, "model",
        "What the ID PROM says: nws1580, nws1510, nws1530, pws1520, pws1550 "
        "or pws1560. NEWS-OS 3.2 knows only the PWS models");
}

static const TypeInfo news_68k_types[] = {
    {
        .name = TYPE_NEWS_68K_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(News68kState),
        .class_size = sizeof(News68kClass),
        .class_init = news_68k_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("nws1250"),
        .parent = TYPE_NEWS_68K_MACHINE,
        .class_init = nws1250_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("nws1580"),
        .parent = TYPE_NEWS_68K_MACHINE,
        .instance_init = nws1580_instance_init,
        .class_init = nws1580_class_init,
    },
};

DEFINE_TYPES(news_68k_types)
