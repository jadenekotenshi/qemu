/*
 * Sony NEWS workstations with an R4000 and an APbus: the NWS-5000X and the
 * NWS-4000
 *
 * NWS-5000X:
 *
 * An R4400SC at 75 (150) MHz with a 1 MiB secondary cache, 64 MiB of RAM,
 * two SCSI buses, Ethernet, a 3.5 inch floppy drive and two serial ports.
 *
 *   00000000  RAM, 256 MiB at most, and again at 100000000
 *   14400000  memory controller
 *   10000000  memory of the display card, 14800000 its ROM, 14900000 its
 *             registers
 *   14c00000  APbus controller, 14c20000 its 128 KiB of DMA map
 *   18000000  the other slots: empty, a bus error
 *   1e200000  SCSI bus 0: DMAC3, 1e280000 SPIFI3. Bus 1 is at 1e300000
 *   1e500000  SONIC3 Ethernet DMA, 1e600000 ID ROM with the MAC address,
 *             1e610000 SONIC, 1e620000 its 32 KiB of RAM
 *   1e900000  serial ports, WSC-ESCC1
 *   1ed00000  WSC-FIFO for the floppy, sound and printer; 1ed60000 floppy
 *   1f3c0000  ID ROM, 1f3d0000 DIP switches, 1f3f0000 LEDs
 *   1f4c0000  power switch, 1f4c0004 0 resets the APbus
 *   1f4e0000  interrupt clear, 1fa00000 enable, 1fa00020 status: six words
 *             each, for the CPU's INT0 to INT5
 *   1f520000  system controller: write buffer, clock write key
 *   1f800000  100 Hz timer, 1f840000 1 MHz counter
 *   1f880000  M48T02 clock and NVRAM, a byte per word
 *   1f900000  keyboard and mouse
 *   1fc00000  monitor ROM, 256 KiB
 *   1fe00000  16 KiB of RAM for the monitor, again and again
 *
 * The monitor ROM is that of MAME's nws5000x set, found in the -L
 * directories under the name it has there; -bios gives another one. The ID
 * ROMs are made up here, with the MAC address of the -nic option.
 *
 * NWS-4000:
 *
 * An R4600, 64 MiB of RAM. Nobody seems to have saved its monitor ROM, so
 * it gets one of our own, from machines/news/monitor. NEWS-OS finds the
 * devices in the tables of the monitor, and has drivers for those of the
 * NWS-5000X too: they are here, at addresses of our choice.
 *
 *   00000000  RAM, 256 MiB at most
 *   14000000  memory controller, "crayon" in NEWS-OS
 *   15000200  queue of writes to the display
 *   16000000  APbus controller, "pastel"
 *   18000000  display: Power 9100, 1f009100 its configuration
 *   1e200000  SCSI, Ethernet and serial ports as on the NWS-5000X (*)
 *   1ed00000  LR4710, DMA for the floppy at 1ed20000 and sound (*)
 *   1f3d0000  DIP switches, +4 size of the RAM (*)
 *   1f4c0000  power switch (*)
 *   1f880000  write buffer, +18 ID ROM status, +1c ID ROM data
 *   1f900000  100 Hz timer, +20 1 MHz counter
 *   1fa00000  keyboard and mouse (*)
 *   1fb10000  M48T08 clock and NVRAM, a byte per word
 *   1fb20000  temperature, 1fb30000 LEDs and power supply
 *   1fba8000  some RAM for the kernel's cache errors
 *   1fc00000  monitor ROM, 64 KiB
 *
 *   (*) our choice, not Sony's
 *
 * Written from MAME's news_r4k.cpp, which is Copyright (c) Brice Onken,
 * BSD-3-Clause, NetBSD's newsmips and what the drivers of NEWS-OS 4.2.1 and
 * 6.1.2 do.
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
#include "qapi/visitor.h"
#include "hw/block/fdc.h"
#include "hw/char/news_escc1.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/core/or-irq.h"
#include "hw/display/news_dsc32.h"
#include "hw/display/news_p9100.h"
#include "hw/dma/news_dmac3.h"
#include "hw/dma/news_fifo.h"
#include "hw/dma/news_lr4710.h"
#include "hw/input/news_hid.h"
#include "hw/misc/news_apbus.h"
#include "hw/misc/news_idrom.h"
#include "hw/misc/news_pastel.h"
#include "hw/net/news_sonic3.h"
#include "hw/scsi/scsi.h"
#include "hw/scsi/spifi3.h"
#include "net/net.h"
#include "net/util.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/mips/cpu.h"
#include "trace.h"

#define TYPE_NEWS_R4K_MACHINE MACHINE_TYPE_NAME("news-r4k")
OBJECT_DECLARE_SIMPLE_TYPE(NewsR4KState, NEWS_R4K_MACHINE)

#define NEWS_RAM        (64 * MiB)
#define NEWS_BANK       (32 * MiB)
#define NEWS_BANKS      8

#define MROM_SIZE       (256 * KiB)
#define MONRAM_SIZE     (16 * KiB)

#define CPU_HZ          150000000
#define NWS4000_CPU_HZ  133000000
#define NWS4000_MROM_SIZE (64 * KiB)
#define TIMER0_HZ       100
#define FREERUN_HZ      1000000

/*
 * Config of the R4400SC here: 64-byte lines in the secondary cache, which
 * has ECC; the system interface at half the speed of the CPU
 */
#define NEWS_CONFIG     0x1081e4b2
#define SCACHE_SIZE     (1 * MiB)
#define SCACHE_LINE     64

/* interrupts: the CPU's line and the bit in that line's registers */
#define NIRQ(line, bit) ((line) * 32 + ctz32(bit))
#define NIRQ_LINES      6
#define NIRQ_DMAC       NIRQ(0, 0x01)
#define NIRQ_SONIC      NIRQ(0, 0x02)
#define NIRQ_FIFO1      NIRQ(0, 0x04)
#define NIRQ_FDC        NIRQ(0, 0x10)
#define NIRQ_HID        NIRQ(1, 0x01)
#define NIRQ_ESCC       NIRQ(1, 0x02)
#define NIRQ_VSYNC      NIRQ(1, 0x80)
#define NIRQ_TIMER0     NIRQ(2, 0x01)

/* DIP switches */
#define SW_CONSOLE_BM   0x01    /* the console is the screen */
#define SW_AUTOBOOT     0x10
#define SW_DIAG         0x20

enum {
    LED_POWER, LED_DISK, LED_FLOPPY, LED_SECURITY, LED_NET, LED_CD, LED_COUNT
};

struct NewsR4KState {
    MachineState parent_obj;

    MIPSCPU *cpu;
    qemu_irq cpu_irq[NIRQ_LINES];
    DeviceState *escc1, *fdc, *floppy, *hid, *rtc;
    MemoryRegion *dma_mr;           /* the memory for the DMA of the devices */
    qemu_irq fdc_irq;
    bool fdc_level;
    bool fdc_4k;
    MemoryRegion *fdc_mr, *rtc_mr;

    MemoryRegion unmapped, ram_window, ram_high, no_ram,
                 ram_bank[NEWS_BANKS], memc, no_slot, mrom, idrom, macrom,
                 dip_mr, slots, leds, power, bus_reset, intclr, sysc, timer,
                 freerun, nvram, intc, fdc_io, fdc_aux, monram, monram_mr,
                 monram_alias[2 * MiB / MONRAM_SIZE];
    uint8_t id_data[NEWS_IDROM_SIZE];
    uint8_t mac_data[NEWS_IDROM_SIZE];

    uint64_t ram_module;            /* size of what is in a slot */
    uint32_t memc_reg[16];
    uint32_t level[NIRQ_LINES];     /* what the devices say */
    uint32_t latch[NIRQ_LINES];     /* until software clears it */
    uint32_t inten[NIRQ_LINES];
    QEMUTimer *timer0;
    int64_t timer0_next;
    int64_t freerun_zero;
    uint32_t led[LED_COUNT];
    uint32_t dip;

    /* NWS-4000 */
    MemoryRegion crayon, queue, timer4k, env, temperature, sram;
    qemu_irq timer_irq;
    bool timer_on;
    uint32_t crayon_reg[0x200 / 4];
    uint32_t queue_reg[0x200 / 4];
    uint32_t env_reg[4];
    uint32_t idrom_port;

    uint32_t machine_id;
    bool autoboot, diag, serial_console, news_idle;
};

/* ---- interrupts and timers --------------------------------------------- */

static uint32_t news_intst(NewsR4KState *s, int line)
{
    return s->level[line] | s->latch[line];
}

static void news_int_check(NewsR4KState *s, int line)
{
    qemu_set_irq(s->cpu_irq[line], !!(news_intst(s, line) & s->inten[line]));
}

static void news_set_irq(void *opaque, int n, int level)
{
    NewsR4KState *s = opaque;
    int line = n / 32;

    s->level[line] = deposit32(s->level[line], n % 32, 1, !!level);
    trace_news_r4k_irq(line, n % 32, level, s->inten[line]);
    news_int_check(s, line);
}

static qemu_irq news_irq(NewsR4KState *s, int n)
{
    return qemu_allocate_irq(news_set_irq, s, n);
}

static uint64_t news_intc_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    int line = extract32(addr, 2, 3);
    uint32_t val = 0;

    if (line < NIRQ_LINES) {
        val = addr & 0x20 ? news_intst(s, line) : s->inten[line];
    }
    return news_apbus_lane(val, addr, size);
}

static void news_intc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NewsR4KState *s = opaque;
    int line = extract32(addr, 2, 3);

    if (line < NIRQ_LINES && !(addr & 0x20)) {
        trace_news_r4k_inten(line, val);
        s->inten[line] = val;
        news_int_check(s, line);
    }
}

static void news_intclr_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    NewsR4KState *s = opaque;
    int line = addr >> 2;

    if (line < NIRQ_LINES) {
        s->latch[line] &= ~val;
        news_int_check(s, line);
    }
}

static void news_timer0(void *opaque)
{
    NewsR4KState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const int64_t period = NANOSECONDS_PER_SECOND / TIMER0_HZ;
    int line = NIRQ_TIMER0 / 32;

    s->latch[line] |= BIT(NIRQ_TIMER0 % 32);
    news_int_check(s, line);
    s->timer0_next += period;
    if (s->timer0_next < now) {
        /* the host was away: ticks are lost, not sent in a burst */
        s->timer0_next = now + period;
    }
    timer_mod(s->timer0, s->timer0_next);
}

static void news_timer_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NewsR4KState *s = opaque;
    int line = NIRQ_TIMER0 / 32;

    if (addr < 4) {
        s->latch[line] &= ~BIT(NIRQ_TIMER0 % 32);
        news_int_check(s, line);
    }
}

static int64_t news_freerun_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
           (NANOSECONDS_PER_SECOND / FREERUN_HZ);
}

static uint64_t news_freerun_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;

    return news_apbus_lane(news_freerun_now() - s->freerun_zero, addr, size);
}

static void news_freerun_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    NewsR4KState *s = opaque;

    s->freerun_zero = news_freerun_now() - (uint32_t)val;
}

/* ---- small registers --------------------------------------------------- */

static uint64_t news_zero_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static uint64_t news_ff_read(void *opaque, hwaddr addr, unsigned size)
{
    return UINT32_MAX;
}

static void news_ignore_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

/* nothing there: reads are zero */
static uint64_t news_unmapped_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "news: read of 0x%08" HWADDR_PRIx "\n", addr);
    return 0;
}

static void news_unmapped_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "news: write of 0x%08" HWADDR_PRIx " = 0x%"
                  PRIx64 "\n", addr, val);
}

/* an empty slot: a bus error, by which the monitor ROM knows it */
static bool news_no_slot_accepts(void *opaque, hwaddr addr, unsigned size,
                                 bool is_write, MemTxAttrs attrs)
{
    return false;
}

static const MemoryRegionOps news_no_slot_ops = {
    .read = news_zero_read,
    .write = news_ignore_write,
    .valid.accepts = news_no_slot_accepts,
    .endianness = DEVICE_BIG_ENDIAN,
};

/*
 * The memory controller. Eight half words, from MC_MAP on, say what is in
 * each 32 MiB from address 0 on: 0x10 the slot, 0x0e the 32 MiB of its
 * module, 0x01 nothing. The monitor ROM maps the whole of a slot to find the
 * size of the module in it. A module of 64 MiB has its second half at 8.
 */
#define MC_VERSION      0x04
#define MC_MODE         0x24
#define MC_MAP          0x30

#define MC_MAP_OFF      0x01
#define MC_MAP_PART(v)  extract32(v, 1, 3)
#define MC_MAP_SLOT(v)  extract32(v, 4, 1)

static int64_t news_ram_offset(NewsR4KState *s, uint16_t map)
{
    uint64_t module = s->ram_module;
    int slot = MC_MAP_SLOT(map), part = MC_MAP_PART(map);

    if ((map & MC_MAP_OFF) ||
        slot * module >= MACHINE(s)->ram_size) {
        return -1;
    }
    if (module == 2 * NEWS_BANK) {
        /* parts 0 and 4 */
        if (part & 3) {
            return -1;
        }
        part >>= 2;
    }
    return part * NEWS_BANK < module ? slot * module + part * NEWS_BANK : -1;
}

static void news_ram_map(NewsR4KState *s)
{
    int i;

    memory_region_transaction_begin();
    for (i = 0; i < NEWS_BANKS; i++) {
        uint32_t map = s->memc_reg[MC_MAP / 4 + i / 2] >> (i & 1 ? 0 : 16);
        int64_t offset = news_ram_offset(s, map);

        memory_region_set_enabled(&s->ram_bank[i], offset >= 0);
        if (offset >= 0) {
            memory_region_set_alias_offset(&s->ram_bank[i], offset);
        }
    }
    memory_region_transaction_commit();
}

static uint64_t news_memc_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;

    return news_apbus_lane(s->memc_reg[addr >> 2], addr, size);
}

static void news_memc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NewsR4KState *s = opaque;

    trace_news_r4k_memc(addr, val);
    if (addr != MC_VERSION && size == 4) {
        s->memc_reg[addr >> 2] = val;
        if (addr >= MC_MAP) {
            news_ram_map(s);
        }
    }
}

/*
 * +4 w  "BOMB" lets one write to the clock and NVRAM through; a read makes
 *       sure that the writes before it have arrived
 * +8 r  01 the board is ready
 * +c r  from this the monitor ROM computes its delays
 */
static uint64_t news_sysc_read(void *opaque, hwaddr addr, unsigned size)
{
    static const uint32_t regs[] = { 0, 1, 1, 200, 50, 0 };

    return news_apbus_lane(regs[addr >> 2], addr, size);
}

static uint64_t news_slots_read(void *opaque, hwaddr addr, unsigned size)
{
    return news_apbus_lane(0x6fe0, addr, size);
}

static uint64_t news_dip_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;

    return news_apbus_lane(s->dip | 0xff00, addr, size);
}

/*
 * The monitor writes 1 at the start, and 0 for its command "off". Our own
 * monitor writes 2 to reset the machine.
 */
static void news_power_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    if (!val) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    } else if (val == 2) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

/*
 * The monitor resets the APbus and all that is on it each time it starts.
 * After a reboot the Ethernet chip would go on with its packets if not.
 */
static void news_bus_reset_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    if (!val) {
        bus_cold_reset(sysbus_get_default());
    }
}

static void news_led_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NewsR4KState *s = opaque;
    int n = addr >> 2;

    if (n < LED_COUNT && s->led[n] != val) {
        trace_news_r4k_led(n, val);
        s->led[n] = val;
    }
}

/* four bits of the ROM in the lowest lane of each word */
static uint64_t news_idrom_read(void *opaque, hwaddr addr, unsigned size)
{
    const uint8_t *data = opaque;

    return news_apbus_lane(0xffffff00 | data[(addr >> 2) &
                                             (NEWS_IDROM_SIZE - 1)],
                           addr, size);
}

static uint64_t news_nvram_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    uint64_t val = 0;

    memory_region_dispatch_read(s->rtc_mr, addr >> 2, &val, MO_8,
                                MEMTXATTRS_UNSPECIFIED);
    return news_apbus_lane(val, addr, size);
}

static void news_nvram_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NewsR4KState *s = opaque;

    if ((addr & 3) + size == 4) {
        memory_region_dispatch_write(s->rtc_mr, addr >> 2, val & 0xff, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
    }
}

/*
 * Floppy: the 82077's registers, a byte per word. Its DRV2 line says that
 * there is a disk in the drive.
 */
#define FDC_SRA         0
#define SRA_NO_DISK     0x40
#define FDC_DOR         2
#define DOR_NOT_RESET   0x04

static void news_fdc_set_irq(void *opaque, int n, int level)
{
    NewsR4KState *s = opaque;

    s->fdc_level = level;
    qemu_set_irq(s->fdc_irq, level);
}

static uint64_t news_fdc_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    BlockBackend *blk = blk_by_dev(s->floppy);
    uint64_t val = 0;

    memory_region_dispatch_read(s->fdc_mr, addr >> 2, &val, MO_8,
                                MEMTXATTRS_UNSPECIFIED);
    if (addr >> 2 == FDC_SRA) {
        val = blk && blk_is_inserted(blk) ? val & ~SRA_NO_DISK
                                          : val | SRA_NO_DISK;
    }
    trace_news_r4k_fdc_read(addr >> 2, val);
    return news_apbus_lane(val, addr, size);
}

static void news_fdc_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NewsR4KState *s = opaque;

    trace_news_r4k_fdc_write(addr >> 2, val);
    if ((addr & 3) + size == 4) {
        memory_region_dispatch_write(s->fdc_mr, addr >> 2, val & 0xff, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
        if (addr >> 2 == FDC_DOR && !(val & DOR_NOT_RESET)) {
            /* its reset takes the interrupt back; LEMU's 82077 keeps it */
            news_fdc_set_irq(s, 0, 0);
        }
    }
}

/*
 * 200 r the kind of disk: 0 1 MB, 1 2 MB, 2 4 MB; w 1 ejects it. On the
 *       NWS-4000 3 1 MB, 2 2 MB, 1 4 MB, 0 none; there the motor line of
 *       drive 3 ejects it
 * 204 w index pulses on
 * 208 w the eject button may interrupt
 * 20c r interrupts: 1 the eject button, 2 the 82077; w 1 clears the button
 */
static uint64_t news_fdc_aux_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    BlockBackend *blk = blk_by_dev(s->floppy);
    uint32_t val = 0;

    switch (addr & ~3) {
    case 0x0:
        if (blk && blk_is_inserted(blk)) {
            int64_t len = blk_getlength(blk);

            val = len > 2 * MiB ? 2 : len > 1 * MiB ? 1 : 0;
            if (s->fdc_4k) {
                val = 3 - val;
            }
        }
        break;
    case 0xc:
        val = s->fdc_level ? 2 : 0;
        break;
    }
    return news_apbus_lane(val, addr, size);
}

/* ---- NWS-4000 ----------------------------------------------------------- */

/*
 * The memory controller. It fills and copies lines of 32 bytes: 6c w the
 * number of the line to write, with bit 31 to fill it with zeros; 68 w before
 * that the number of the line to copy. A read of 0 waits for the end.
 *
 * 180-197 are a FIFO, in the RAM, for the writes to the display: +c how many
 * are in it, 10000000 none, 40000000 it was full. Here they do not wait.
 */
#define CRAYON_REV      0x00
#define CRAYON_REVISION 2
#define CRAYON_COPY     0x68
#define CRAYON_LINE     0x6c
#define CRAYON_FIFO     0x18c
#define FIFO_EMPTY      0x10000000

#define LINE_SIZE       32
#define LINE_ZERO       0x80000000

static void news_crayon_line(NewsR4KState *s, uint32_t val)
{
    hwaddr dst = (hwaddr)(val & ~LINE_ZERO) * LINE_SIZE;
    uint8_t line[LINE_SIZE] = { 0 };

    if (!(val & LINE_ZERO)) {
        address_space_read(&address_space_memory,
                           (hwaddr)s->crayon_reg[CRAYON_COPY / 4] * LINE_SIZE,
                           MEMTXATTRS_UNSPECIFIED, line, LINE_SIZE);
    }
    address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED,
                        line, LINE_SIZE);
}

static uint64_t news_crayon_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    uint32_t val;

    switch (addr & ~3) {
    case CRAYON_REV:
        val = CRAYON_REVISION << 4;
        break;
    case CRAYON_FIFO:
        val = FIFO_EMPTY;
        break;
    default:
        val = s->crayon_reg[addr >> 2];
        break;
    }
    return news_apbus_lane(val, addr, size);
}

static void news_crayon_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    NewsR4KState *s = opaque;

    switch (addr) {
    case CRAYON_LINE:
        news_crayon_line(s, val);
        break;
    case 0x50 ... 0x67:         /* errors, which do not happen here */
        break;
    default:
        s->crayon_reg[addr >> 2] = val;
        break;
    }
}

/*
 * Writes to the display go through a queue in RAM, here they are done at
 * once. A write of a mask to 0-ff waits in the queue until these bits of the
 * display's register are 0, or not 0 (register 10c). For a Power 9100 this
 * read of its register is also what starts to draw.
 */
#define QUEUE_WAITS     0x100
#define QUEUE_BASE      0x108
#define QUEUE_CRAYON    0x180           /* crayon's registers of the queue */

static uint64_t news_queue_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;

    if (addr >= QUEUE_CRAYON) {
        return news_crayon_read(s, addr, size);
    }
    return news_apbus_lane(s->queue_reg[addr >> 2], addr, size);
}

static void news_queue_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NewsR4KState *s = opaque;
    hwaddr reg = s->queue_reg[QUEUE_BASE / 4] + (addr & ~3);

    s->queue_reg[addr >> 2] = val;
    if (addr < QUEUE_WAITS) {
        address_space_ldl_be(&address_space_memory, reg & 0x1fffffff,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    }
}

/*
 * +00 r  makes sure that the writes before it have arrived
 * +0c r  the machine's serial number, the same as in the ID ROM
 * +18 r  01 the ID ROM is ready
 * +1c w  an address in the ID ROM, r  the byte there
 * +48 w  "BOMB" lets one write to the clock and NVRAM through
 */
static uint64_t news_sysc4k_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    uint32_t val = 0;
    int n;

    switch (addr & ~3) {
    case 0x0c:
        val = s->machine_id;
        break;
    case 0x18:
        val = 1;
        break;
    case 0x1c:
        n = s->idrom_port % (NEWS_IDROM_SIZE / 2) * 2;
        val = (s->id_data[n] & 0xf) << 4 | (s->id_data[n + 1] & 0xf);
        break;
    }
    return news_apbus_lane(val, addr, size);
}

static void news_sysc4k_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    NewsR4KState *s = opaque;

    if (addr == 0x1c) {
        s->idrom_port = val;
    }
}

/*
 * +04 w  interrupts on, +0c w 1 the timer runs
 * +10 r  interrupts: 01 the timer, +14 w 1 clears it
 * +20 r  the 1 MHz counter
 */
static void news_timer4k_update(NewsR4KState *s)
{
    qemu_set_irq(s->timer_irq, s->latch[2] && s->timer_on);
}

static void news_timer4k(void *opaque)
{
    NewsR4KState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const int64_t period = NANOSECONDS_PER_SECOND / TIMER0_HZ;

    s->latch[2] = 1;
    news_timer4k_update(s);
    /* if the host was away, ticks are lost, not sent in a burst */
    s->timer0_next = MAX(s->timer0_next + period, now);
    timer_mod(s->timer0, s->timer0_next);
}

static uint64_t news_timer4k_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    uint32_t val = 0;

    switch (addr & ~3) {
    case 0x10:
        val = s->latch[2];
        break;
    case 0x20:
        val = news_freerun_now() - s->freerun_zero;
        break;
    }
    return news_apbus_lane(val, addr, size);
}

static void news_timer4k_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    NewsR4KState *s = opaque;

    switch (addr) {
    case 0x0c:
        s->timer_on = val & 1;
        break;
    case 0x14:
        s->latch[2] = 0;
        break;
    }
    news_timer4k_update(s);
}

/*
 * +0 r   f0 the display mode, set with a wheel: 10 is 1280x1024
 * +4 rw  LEDs: 01 power, 02 network, 04 floppy, 08 disk, 80 heartbeat
 * +8 r   40, 10 the batteries are good, 20 the eject button is not pressed
 */
static uint64_t news_env_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;
    uint32_t val = s->env_reg[addr >> 2];

    switch (addr & ~3) {
    case 0:
        val = 0x10;
        break;
    case 8:
        val = 0x70;
        break;
    }
    return news_apbus_lane(val, addr, size);
}

static void news_env_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NewsR4KState *s = opaque;

    s->env_reg[addr >> 2] = val;
}

static uint64_t news_temperature_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    return news_apbus_lane(30, addr, size);
}

/* What our monitor has to know */
static uint64_t news_info_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR4KState *s = opaque;

    return news_apbus_lane(addr < 4 ? s->dip : MACHINE(s)->ram_size, addr,
                           size);
}

/* Registers of words: the handlers get the smaller accesses as they are */
#define NEWS_WORD_OPS(name, rd, wr)                 \
    static const MemoryRegionOps name = {           \
        .read = rd,                                 \
        .write = wr,                                \
        .endianness = DEVICE_BIG_ENDIAN,            \
        .valid.min_access_size = 1,                 \
        .valid.max_access_size = 8,                 \
        .impl.min_access_size = 1,                  \
        .impl.max_access_size = 4,                  \
    }

NEWS_WORD_OPS(news_unmapped_ops, news_unmapped_read, news_unmapped_write);
NEWS_WORD_OPS(news_ff_ops, news_ff_read, news_ignore_write);
NEWS_WORD_OPS(news_intc_ops, news_intc_read, news_intc_write);
NEWS_WORD_OPS(news_intclr_ops, news_zero_read, news_intclr_write);
NEWS_WORD_OPS(news_timer_ops, news_zero_read, news_timer_write);
NEWS_WORD_OPS(news_freerun_ops, news_freerun_read, news_freerun_write);
NEWS_WORD_OPS(news_memc_ops, news_memc_read, news_memc_write);
NEWS_WORD_OPS(news_sysc_ops, news_sysc_read, news_ignore_write);
NEWS_WORD_OPS(news_slots_ops, news_slots_read, news_ignore_write);
NEWS_WORD_OPS(news_dip_ops, news_dip_read, news_ignore_write);
NEWS_WORD_OPS(news_led_ops, news_zero_read, news_led_write);
NEWS_WORD_OPS(news_power_ops, news_zero_read, news_power_write);
NEWS_WORD_OPS(news_bus_reset_ops, news_zero_read, news_bus_reset_write);
NEWS_WORD_OPS(news_idrom_ops, news_idrom_read, news_ignore_write);
NEWS_WORD_OPS(news_nvram_ops, news_nvram_read, news_nvram_write);
NEWS_WORD_OPS(news_fdc_ops, news_fdc_read, news_fdc_write);
NEWS_WORD_OPS(news_fdc_aux_ops, news_fdc_aux_read, news_ignore_write);
NEWS_WORD_OPS(news_crayon_ops, news_crayon_read, news_crayon_write);
NEWS_WORD_OPS(news_sysc4k_ops, news_sysc4k_read, news_sysc4k_write);
NEWS_WORD_OPS(news_timer4k_ops, news_timer4k_read, news_timer4k_write);
NEWS_WORD_OPS(news_queue_ops, news_queue_read, news_queue_write);
NEWS_WORD_OPS(news_env_ops, news_env_read, news_env_write);
NEWS_WORD_OPS(news_temperature_ops, news_temperature_read, news_ignore_write);
NEWS_WORD_OPS(news_info_ops, news_info_read, news_ignore_write);

/* ---- machine ----------------------------------------------------------- */

static void news_machine_reset(void *opaque)
{
    NewsR4KState *s = opaque;
    CPUMIPSState *env = &s->cpu->env;
    int i;

    cpu_reset(CPU(s->cpu));
    env->CP0_Config0 = NEWS_CONFIG;

    for (i = 0; i < NIRQ_LINES; i++) {
        s->latch[i] = s->inten[i] = 0;
        news_int_check(s, i);
    }
    memset(s->led, 0, sizeof(s->led));
    memset(s->memc_reg, 0, sizeof(s->memc_reg));
    s->memc_reg[MC_VERSION / 4] = 0x3ff17;
    s->memc_reg[MC_MODE / 4] = 0x600a4;
    news_ram_map(s);
    s->freerun_zero = news_freerun_now();
    s->timer0_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     NANOSECONDS_PER_SECOND / TIMER0_HZ;
    timer_mod(s->timer0, s->timer0_next);
}

static void news_io(NewsR4KState *s, MemoryRegion *mr,
                    const MemoryRegionOps *ops, void *opaque,
                    const char *name, hwaddr base, uint64_t size)
{
    memory_region_init_io(mr, OBJECT(s), ops, opaque, name, size);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

static void news_load_mrom(NewsR4KState *s, const char *name, uint64_t size)
{
    MachineState *machine = MACHINE(s);
    g_autofree char *path = NULL;

    name = machine->firmware ?: name;
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    memory_region_init_rom(&s->mrom, NULL, "news.mrom", size, &error_fatal);
    memory_region_add_subregion(get_system_memory(), 0x1fc00000, &s->mrom);
    if ((!path || load_image_size(path, memory_region_get_ram_ptr(&s->mrom),
                                  size) != size) &&
        !qtest_enabled()) {
        error_report("could not load the monitor ROM '%s': give its folder "
                     "with -L, or the file with -bios", name);
        exit(1);
    }
}

static void news_cpu(NewsR4KState *s, uint32_t hz)
{
    MachineState *machine = MACHINE(s);
    Clock *clock = clock_new(OBJECT(machine), "cpu-refclk");

    clock_set_hz(clock, hz);
    s->cpu = mips_cpu_create_with_clock(machine->cpu_type, clock, true);
    /* NEWS-OS times its delay loop at boot: too fast is a division by zero */
    s->cpu->delay_loop_hz = hz / 2;
    s->cpu->news_idle = s->news_idle;
    cpu_mips_irq_init_cpu(s->cpu);
    cpu_mips_clock_init(s->cpu);
}

static void news_unmapped(NewsR4KState *s)
{
    memory_region_init_io(&s->unmapped, OBJECT(s), &news_unmapped_ops, s,
                          "news.unmapped", 4 * GiB);
    memory_region_add_subregion_overlap(get_system_memory(), 0, &s->unmapped,
                                        -1000);
}

static void news_dip_switches(NewsR4KState *s, const MemoryRegionOps *ops)
{
    s->dip = (MACHINE(s)->enable_graphics && !s->serial_console
              ? SW_CONSOLE_BM : 0) |
             (s->autoboot ? SW_AUTOBOOT : 0) | (s->diag ? SW_DIAG : 0);
    news_io(s, &s->dip_mr, ops, s, "news.dip", 0x1f3d0000, 8);
}

/* A clock chip of size bytes, each in a word */
static void news_clock(NewsR4KState *s, const char *type, hwaddr base,
                       uint64_t size)
{
    SysBusDevice *sbd;

    s->rtc = qdev_new(type);
    qdev_prop_set_int32(s->rtc, "base-year", 1900);
    sbd = SYS_BUS_DEVICE(s->rtc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->rtc_mr = sysbus_mmio_get_region(sbd, 0);
    news_io(s, &s->nvram, &news_nvram_ops, s, "news.nvram", base, size * 4);
}

static void news_serial(NewsR4KState *s, qemu_irq irq, qemu_irq fifo_irq)
{
    SysBusDevice *sbd;

    s->escc1 = qdev_new(TYPE_NEWS_ESCC1);
    qdev_prop_set_chr(s->escc1, "chrA", serial_hd(0));
    qdev_prop_set_chr(s->escc1, "chrB", serial_hd(1));
    sbd = SYS_BUS_DEVICE(s->escc1);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1e900000);
    sysbus_connect_irq(sbd, 0, irq);
    sysbus_connect_irq(sbd, 1, fifo_irq);
}

/* An interrupt that several devices have together: its inputs */
static DeviceState *news_shared_irq(qemu_irq irq, int inputs)
{
    DeviceState *orgate = qdev_new(TYPE_OR_IRQ);

    qdev_prop_set_uint16(orgate, "num-lines", inputs);
    qdev_realize_and_unref(orgate, NULL, &error_fatal);
    qdev_connect_gpio_out(orgate, 0, irq);
    return orgate;
}

static int news_scsi_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    return news_dmac3_transfer(opaque, buf, len, to_mem);
}

static void news_scsi_kick(void *opaque)
{
    spifi3_dma_kick(opaque);
}

static void news_scsi(NewsR4KState *s, int n, hwaddr base, qemu_irq irq)
{
    DeviceState *dmac = qdev_new(TYPE_NEWS_DMAC3);
    DeviceState *scsi = qdev_new(TYPE_SPIFI3);

    object_property_set_link(OBJECT(dmac), "dma-mr",
                             OBJECT(s->dma_mr), &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dmac), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dmac), 0, base);
    sysbus_connect_irq(SYS_BUS_DEVICE(dmac), 0, irq);

    qdev_prop_set_uint32(scsi, "bus-nr", n);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(scsi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(scsi), 0, base + 0x80000);
    sysbus_connect_irq(SYS_BUS_DEVICE(scsi), 0, qdev_get_gpio_in(dmac, 0));

    spifi3_set_dma(SPIFI3(scsi), news_scsi_dma, dmac);
    news_dmac3_set_kick(NEWS_DMAC3(dmac), news_scsi_kick, scsi);
    scsi_bus_legacy_handle_cmdline(&SPIFI3(scsi)->bus);
}

static void news_scsi_buses(NewsR4KState *s, qemu_irq irq)
{
    DeviceState *shared = news_shared_irq(irq, 2);

    /* the last one is where -device puts a disk without a bus= */
    news_scsi(s, 1, 0x1e300000, qdev_get_gpio_in(shared, 1));
    news_scsi(s, 0, 0x1e200000, qdev_get_gpio_in(shared, 0));
}

static void news_keyboard(NewsR4KState *s, hwaddr base, qemu_irq irq)
{
    DeviceState *shared = news_shared_irq(irq, 2);
    SysBusDevice *sbd;

    s->hid = qdev_new(TYPE_NEWS_HID);
    qdev_prop_set_bit(s->hid, "apbus", true);
    sbd = SYS_BUS_DEVICE(s->hid);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, base);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(shared, 0));
    sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(shared, 1));
}

/* The Ethernet chip has its registers in the low halves of 64-bit words */
#define SONIC_SHIFT     3
#define SONIC_TX_NS     50000

static void news_ethernet(NewsR4KState *s, MACAddr *mac, qemu_irq irq)
{
    DeviceState *dma = qdev_new(TYPE_NEWS_SONIC3);
    DeviceState *chip = qdev_new("dp8393x");
    SysBusDevice *sbd = SYS_BUS_DEVICE(dma);
    g_autofree char *addr = NULL;

    object_property_set_link(OBJECT(dma), "dma-mr",
                             OBJECT(s->dma_mr), &error_abort);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1e500000);
    sysbus_mmio_map(sbd, 1, 0x1e620000);
    sysbus_connect_irq(sbd, 0, irq);

    news_configure_nic(chip, "dp83932");
    qdev_prop_set_uint8(chip, "it_shift", SONIC_SHIFT);
    qdev_prop_set_bit(chip, "big_endian", true);
    qdev_prop_set_uint32(chip, "tx-delay", SONIC_TX_NS);
    object_property_set_link(OBJECT(chip), "dma_mr",
                             OBJECT(news_sonic3_chip_mr(NEWS_SONIC3(dma))),
                             &error_abort);
    sbd = SYS_BUS_DEVICE(chip);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1e610000);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dma, 0));

    addr = object_property_get_str(OBJECT(chip), "mac", &error_abort);
    net_parse_macaddr(mac->a, addr);
}

static void news_floppy(NewsR4KState *s, hwaddr base, DeviceState *dma,
                        int channel, qemu_irq irq)
{
    DriveInfo *fd = drive_get(IF_FLOPPY, 0, 0);
    SysBusDevice *sbd;

    s->fdc = qdev_new("sysbus-fdc");
    object_property_set_link(OBJECT(s->fdc), "dma-controller", OBJECT(dma),
                             &error_abort);
    qdev_prop_set_int32(s->fdc, "dma-channel", channel);
    qdev_prop_set_enum(s->fdc, "fallback", FLOPPY_DRIVE_TYPE_144);
    qdev_prop_set_bit(s->fdc, "dor-ejects", s->fdc_4k);
    sbd = SYS_BUS_DEVICE(s->fdc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->fdc_irq = irq;
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(news_fdc_set_irq, s, 0));
    s->fdc_mr = sysbus_mmio_get_region(sbd, 0);
    news_io(s, &s->fdc_io, &news_fdc_ops, s, "news.fdc", base, 0x20);
    news_io(s, &s->fdc_aux, &news_fdc_aux_ops, s, "news.fdc-aux", base + 0x200,
            0x10);

    s->floppy = qdev_new("floppy");
    qdev_prop_set_uint32(s->floppy, "unit", 0);
    qdev_prop_set_enum(s->floppy, "drive-type", FLOPPY_DRIVE_TYPE_144);
    if (fd) {
        qdev_prop_set_drive_err(s->floppy, "drive", blk_by_legacy_dinfo(fd),
                                &error_fatal);
    }
    qdev_realize_and_unref(s->floppy, QLIST_FIRST(&s->fdc->child_bus),
                           &error_fatal);
}

#define FIFO0_FDC       2

static DeviceState *news_fifo0(void)
{
    DeviceState *fifo = qdev_new(TYPE_NEWS_FIFO);
    SysBusDevice *sbd = SYS_BUS_DEVICE(fifo);

    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1ed00000);
    sysbus_mmio_map(sbd, 1, 0x1ed80000);
    return fifo;
}

static void nws5000x_init(MachineState *machine)
{
    NewsR4KState *s = NEWS_R4K_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MACAddr mac;
    SysBusDevice *sbd;
    int i;

    switch (machine->ram_size) {
    case 32 * MiB:
        s->ram_module = machine->ram_size;
        break;
    case 64 * MiB:
    case 128 * MiB:
    case 256 * MiB:
        s->ram_module = machine->ram_size / 2;
        break;
    default:
        error_report("nws5000x: RAM must be 32, 64, 128 or 256 MiB");
        exit(1);
    }

    news_cpu(s, CPU_HZ);
    mips_cpu_set_scache(s->cpu, SCACHE_SIZE, SCACHE_LINE);
    for (i = 0; i < NIRQ_LINES; i++) {
        s->cpu_irq[i] = s->cpu->env.irq[2 + i];
    }
    /* the CPU's own timer has no interrupt here: INT5 is for bus errors */
    s->cpu->env.irq[7] = NULL;
    s->timer0 = timer_new_ns(QEMU_CLOCK_VIRTUAL, news_timer0, s);

    /* memory */
    news_unmapped(s);
    memory_region_init_io(&s->no_ram, OBJECT(s), &news_ff_ops, s,
                          "news.no-ram", NEWS_BANKS * NEWS_BANK);
    memory_region_init(&s->ram_window, OBJECT(s), "news.ram-window",
                       NEWS_BANKS * NEWS_BANK);
    memory_region_add_subregion_overlap(&s->ram_window, 0, &s->no_ram, -1);
    for (i = 0; i < NEWS_BANKS; i++) {
        memory_region_init_alias(&s->ram_bank[i], OBJECT(s), "news.bank",
                                 machine->ram, 0, NEWS_BANK);
        memory_region_add_subregion(&s->ram_window, i * NEWS_BANK,
                                    &s->ram_bank[i]);
    }
    memory_region_add_subregion(sysmem, 0, &s->ram_window);
    /* the monitor ROM uses its last MiB through here */
    memory_region_init_alias(&s->ram_high, OBJECT(s), "news.ram-high",
                             &s->ram_window, 0, NEWS_BANKS * NEWS_BANK);
    memory_region_add_subregion(sysmem, 4 * GiB, &s->ram_high);

    news_load_mrom(s, "mpu-33__ver3.201__1994_sony.rom", MROM_SIZE);

    memory_region_init_ram(&s->monram, NULL, "news.monitor-ram", MONRAM_SIZE,
                           &error_fatal);
    memory_region_init(&s->monram_mr, OBJECT(s), "news.monitor-ram-window",
                       2 * MiB);
    for (i = 0; i < ARRAY_SIZE(s->monram_alias); i++) {
        memory_region_init_alias(&s->monram_alias[i], OBJECT(s),
                                 "news.monitor-ram-mirror", &s->monram, 0,
                                 MONRAM_SIZE);
        memory_region_add_subregion(&s->monram_mr, i * MONRAM_SIZE,
                                    &s->monram_alias[i]);
    }
    memory_region_add_subregion(sysmem, 0x1fe00000, &s->monram_mr);

    /* controllers of the memory and the APbus */
    news_io(s, &s->memc, &news_memc_ops, s, "news.memc", 0x14400000,
            sizeof(s->memc_reg));
    news_io(s, &s->no_slot, &news_no_slot_ops, s, "news.no-slot", 0x18000000,
            64 * MiB);
    news_io(s, &s->sysc, &news_sysc_ops, s, "news.sysc", 0x1f520000,
            0x18);
    sbd = SYS_BUS_DEVICE(qdev_new(TYPE_NEWS_APBUS));
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->dma_mr = news_apbus_dma_mr(NEWS_APBUS(sbd));
    sysbus_mmio_map(sbd, 0, 0x14c00000);
    sysbus_mmio_map(sbd, 1, 0x14c20000);
    news_io(s, &s->slots, &news_slots_ops, s, "news.slots", 0x1f3e0000,
            64 * KiB);

    /* interrupts, timers, ports */
    news_io(s, &s->intc, &news_intc_ops, s, "news.intc", 0x1fa00000, 0x40);
    news_io(s, &s->power, &news_power_ops, s, "news.power", 0x1f4c0000, 4);
    news_io(s, &s->bus_reset, &news_bus_reset_ops, s, "news.bus-reset",
            0x1f4c0004, 4);
    news_io(s, &s->intclr, &news_intclr_ops, s, "news.intclr", 0x1f4e0000,
            0x18);
    news_io(s, &s->timer, &news_timer_ops, s, "news.timer", 0x1f800000, 8);
    news_io(s, &s->freerun, &news_freerun_ops, s, "news.freerun", 0x1f840000,
            4);
    news_io(s, &s->leds, &news_led_ops, s, "news.leds", 0x1f3f0000, 0x18);

    news_clock(s, "sysbus-m48t02", 0x1f880000, 2 * KiB);
    news_serial(s, news_irq(s, NIRQ_ESCC), news_irq(s, NIRQ_FIFO1));
    news_floppy(s, 0x1ed60000, news_fifo0(), FIFO0_FDC, news_irq(s, NIRQ_FDC));

    /* display */
    sbd = SYS_BUS_DEVICE(qdev_new(TYPE_NEWS_DSC32));
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x10000000);
    sysbus_mmio_map(sbd, 1, 0x14800000);
    sysbus_mmio_map(sbd, 2, 0x14800000 + NEWS_DSC32_REGS_OFFSET);
    sysbus_connect_irq(sbd, 0, news_irq(s, NIRQ_VSYNC));

    news_keyboard(s, 0x1f900000, news_irq(s, NIRQ_HID));
    news_scsi_buses(s, news_irq(s, NIRQ_DMAC));
    news_ethernet(s, &mac, news_irq(s, NIRQ_SONIC));

    /* the board has one ID ROM and the Ethernet port another */
    news_idrom_make_apbus(s->id_data, s->mac_data, mac.a, 33, 7,
                          s->machine_id, "MPU-33", "NWS-5000", "news5000",
                          "r4000");
    news_io(s, &s->idrom, &news_idrom_ops, s->id_data, "news.idrom",
            0x1f3c0000, 0x400);
    news_io(s, &s->macrom, &news_idrom_ops, s->mac_data, "news.macrom",
            0x1e600000, 0x400);

    news_dip_switches(s, &news_dip_ops);

    qemu_register_reset(news_machine_reset, s);
}

/*
 * Interrupts of the NWS-4000: which bits is our choice, but for the display.
 * Ethernet is where a card in slot 1 is: the driver takes one on the board for
 * another circuit.
 */
#define PIRQ_DMAC       NEWS_PASTEL_IRQ(0, 0x100)
#define PIRQ_FIFO1      NEWS_PASTEL_IRQ(0, 0x200)
#define PIRQ_FDC        NEWS_PASTEL_IRQ(0, 0x400)
#define PIRQ_SONIC      NEWS_PASTEL_IRQ(0, 0x001)
#define PIRQ_HID        NEWS_PASTEL_IRQ(1, 0x040)
#define PIRQ_DISPLAY    NEWS_PASTEL_IRQ(1, 0x080)
#define PIRQ_ESCC       NEWS_PASTEL_IRQ(1, 0x100)

static void nws4000_reset(void *opaque)
{
    NewsR4KState *s = opaque;

    cpu_reset(CPU(s->cpu));
    memset(s->crayon_reg, 0, sizeof(s->crayon_reg));
    memset(s->queue_reg, 0, sizeof(s->queue_reg));
    memset(s->env_reg, 0, sizeof(s->env_reg));
    s->idrom_port = 0;
    s->latch[2] = 0;
    s->timer_on = false;
    news_timer4k_update(s);
    s->freerun_zero = news_freerun_now();
    s->timer0_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     NANOSECONDS_PER_SECOND / TIMER0_HZ;
    timer_mod(s->timer0, s->timer0_next);
}

static DeviceState *news_lr4710(NewsR4KState *s, hwaddr base, qemu_irq irq)
{
    DeviceState *dma = qdev_new(TYPE_NEWS_LR4710);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dma);
    int i;

    object_property_set_link(OBJECT(dma), "dma-mr", OBJECT(s->dma_mr),
                             &error_abort);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, base + NEWS_LR4710_CTRL);
    for (i = 0; i < NEWS_LR4710_CHANNELS; i++) {
        sysbus_mmio_map(sbd, 1 + i, base + NEWS_LR4710_CHANNEL(i));
    }
    sysbus_connect_irq(sbd, 0, irq);
    return dma;
}

static void nws4000_init(MachineState *machine)
{
    NewsR4KState *s = NEWS_R4K_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *pastel, *dev;
    SysBusDevice *sbd;
    MACAddr mac;

    if (machine->ram_size < 16 * MiB || machine->ram_size > 256 * MiB ||
        machine->ram_size % (4 * MiB)) {
        error_report("nws4000: RAM must be 16 to 256 MiB, in steps of 4 MiB");
        exit(1);
    }

    news_cpu(s, NWS4000_CPU_HZ);
    s->timer_irq = s->cpu->env.irq[4];
    /* the CPU's own timer has no interrupt here: INT5 is for bus errors */
    s->cpu->env.irq[7] = NULL;
    s->timer0 = timer_new_ns(QEMU_CLOCK_VIRTUAL, news_timer4k, s);

    news_unmapped(s);
    memory_region_add_subregion(sysmem, 0, machine->ram);
    news_load_mrom(s, "nws4000-monitor.bin", NWS4000_MROM_SIZE);
    memory_region_init_ram(&s->sram, NULL, "news.sram", 4 * KiB,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0x1fba8000, &s->sram);

    news_io(s, &s->crayon, &news_crayon_ops, s, "news.crayon", 0x14000000,
            sizeof(s->crayon_reg));
    news_io(s, &s->queue, &news_queue_ops, s, "news.queue", 0x15000200,
            sizeof(s->queue_reg));
    pastel = qdev_new(TYPE_NEWS_PASTEL);
    sbd = SYS_BUS_DEVICE(pastel);
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->dma_mr = news_pastel_dma_mr(NEWS_PASTEL(pastel));
    sysbus_mmio_map(sbd, 0, 0x16000000);
    sysbus_connect_irq(sbd, 0, s->cpu->env.irq[2]);
    sysbus_connect_irq(sbd, 1, s->cpu->env.irq[3]);

    news_dip_switches(s, &news_info_ops);
    news_io(s, &s->power, &news_power_ops, s, "news.power", 0x1f4c0000, 4);
    news_io(s, &s->sysc, &news_sysc4k_ops, s, "news.sysc", 0x1f880000, 0x50);
    news_io(s, &s->timer4k, &news_timer4k_ops, s, "news.timer", 0x1f900000,
            0x24);
    news_io(s, &s->temperature, &news_temperature_ops, s, "news.temperature",
            0x1fb20000, 4);
    news_io(s, &s->env, &news_env_ops, s, "news.env", 0x1fb30000,
            sizeof(s->env_reg));
    news_clock(s, "sysbus-m48t08", 0x1fb10000, 8 * KiB);

    dev = qdev_new(TYPE_NEWS_P9100);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x18000000);
    sysbus_mmio_map(sbd, 1, 0x1f009100);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(pastel, PIRQ_DISPLAY));

    news_serial(s, qdev_get_gpio_in(pastel, PIRQ_ESCC),
                qdev_get_gpio_in(pastel, PIRQ_FIFO1));
    s->fdc_4k = true;
    dev = news_lr4710(s, 0x1ed00000, qdev_get_gpio_in(pastel, PIRQ_FDC));
    news_floppy(s, 0x1ed20000, dev, 0, qdev_get_gpio_in(dev, 0));
    news_keyboard(s, 0x1fa00000, qdev_get_gpio_in(pastel, PIRQ_HID));
    news_scsi_buses(s, qdev_get_gpio_in(pastel, PIRQ_DMAC));
    news_ethernet(s, &mac, qdev_get_gpio_in(pastel, PIRQ_SONIC));

    news_idrom_make_apbus(s->id_data, s->mac_data, mac.a, 40, 7,
                          s->machine_id, "MPU-40", "NWS-4000", "news4000",
                          "r4600");
    news_io(s, &s->macrom, &news_idrom_ops, s->mac_data, "news.macrom",
            0x1e600000, 0x400);

    qemu_register_reset(nws4000_reset, s);
}

static bool news_get_autoboot(Object *obj, Error **errp)
{
    return NEWS_R4K_MACHINE(obj)->autoboot;
}

static void news_set_autoboot(Object *obj, bool on, Error **errp)
{
    NEWS_R4K_MACHINE(obj)->autoboot = on;
}

static bool news_get_diag(Object *obj, Error **errp)
{
    return NEWS_R4K_MACHINE(obj)->diag;
}

static void news_set_diag(Object *obj, bool on, Error **errp)
{
    NEWS_R4K_MACHINE(obj)->diag = on;
}

static bool news_get_serial_console(Object *obj, Error **errp)
{
    return NEWS_R4K_MACHINE(obj)->serial_console;
}

static void news_set_serial_console(Object *obj, bool on, Error **errp)
{
    NEWS_R4K_MACHINE(obj)->serial_console = on;
}

static bool news_get_idle(Object *obj, Error **errp)
{
    return NEWS_R4K_MACHINE(obj)->news_idle;
}

static void news_set_idle(Object *obj, bool on, Error **errp)
{
    NEWS_R4K_MACHINE(obj)->news_idle = on;
}

static void news_get_machine_id(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &NEWS_R4K_MACHINE(obj)->machine_id, errp);
}

static void news_set_machine_id(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &NEWS_R4K_MACHINE(obj)->machine_id, errp);
}

static void news_r4k_instance_init(Object *obj)
{
    NEWS_R4K_MACHINE(obj)->news_idle = true;
    NEWS_R4K_MACHINE(obj)->machine_id = 12345;
}

static GlobalProperty news_disk_props[] = {
    { "scsi-hd", "quirk_mode_select_ignore", "on" },
    /*
     * The ROM takes a drive for a CD drive if its name begins with CD-ROM,
     * and for a tape otherwise. It reads a CD in blocks of 512 bytes.
     */
    { "scsi-cd", "vendor", "SONY" },
    { "scsi-cd", "product", "CD-ROM CDU-541" },
    { "scsi-cd", "quirk_mode_page_set_block_size", "on" },
};

static void news_r4k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->default_ram_size = NEWS_RAM;
    mc->default_ram_id = "news.ram";
    mc->block_default_type = IF_SCSI;
    mc->no_parallel = 1;

    object_class_property_add_bool(oc, "autoboot", news_get_autoboot,
                                   news_set_autoboot);
    object_class_property_set_description(oc, "autoboot",
        "DIP switch 5: the monitor ROM boots the disk by itself");
    object_class_property_add_bool(oc, "serial-console",
                                   news_get_serial_console,
                                   news_set_serial_console);
    object_class_property_set_description(oc, "serial-console",
        "DIP switch 1: the console is the first serial port, as with "
        "-nographic, not the screen");
    object_class_property_add(oc, "machine-id", "uint32", NULL,
                              news_get_machine_id, news_set_machine_id, NULL,
                              NULL);
    object_class_property_set_description(oc, "machine-id",
        "The serial number in the ID ROM, which licences name");
    object_class_property_add_bool(oc, "news-idle", news_get_idle,
                                   news_set_idle);
    object_class_property_set_description(oc, "news-idle",
        "Halt the CPU in the idle loop of NEWS-OS, so that it does not use "
        "the host's CPU");
}

static void nws5000x_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, news_disk_props,
                     G_N_ELEMENTS(news_disk_props));
    mc->desc = "Sony NEWS NWS-5000X workstation (R4400)";
    mc->init = nws5000x_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("R4400SC");

    object_class_property_add_bool(oc, "diag", news_get_diag, news_set_diag);
    object_class_property_set_description(oc, "diag",
        "DIP switch 6: the monitor ROM runs its long tests");
}

static void nws4000_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, news_disk_props,
                     G_N_ELEMENTS(news_disk_props));
    mc->desc = "Sony NEWS NWS-4000 workstation (R4600)";
    mc->init = nws4000_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("R4600");
}

static const TypeInfo news_r4k_types[] = {
    {
        .name = TYPE_NEWS_R4K_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(NewsR4KState),
        .instance_init = news_r4k_instance_init,
        .class_init = news_r4k_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("nws5000x"),
        .parent = TYPE_NEWS_R4K_MACHINE,
        .class_init = nws5000x_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("nws4000"),
        .parent = TYPE_NEWS_R4K_MACHINE,
        .class_init = nws4000_class_init,
    },
};

DEFINE_TYPES(news_r4k_types)
