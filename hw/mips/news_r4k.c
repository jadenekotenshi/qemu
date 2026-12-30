/*
 * Sony NEWS workstations with an R4000 and an APbus: the NWS-5000X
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
 *   1f4c0000  power switch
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
 * Written from MAME's news_r4k.cpp, which is Copyright (c) Brice Onken,
 * BSD-3-Clause, NetBSD's newsmips and what the drivers of NEWS-OS 4.2.1 do.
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
#include "hw/dma/news_dmac3.h"
#include "hw/dma/news_fifo.h"
#include "hw/input/news_hid.h"
#include "hw/misc/news_apbus.h"
#include "hw/misc/news_idrom.h"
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

#define TYPE_NWS5000X_MACHINE MACHINE_TYPE_NAME("nws5000x")
OBJECT_DECLARE_SIMPLE_TYPE(NewsR4KState, NWS5000X_MACHINE)

#define NEWS_RAM        (64 * MiB)
#define NEWS_BANK       (32 * MiB)
#define NEWS_BANKS      8

#define MROM_SIZE       (256 * KiB)
#define MONRAM_SIZE     (16 * KiB)

#define CPU_HZ          150000000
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
    DeviceState *apbus, *escc1, *fdc, *floppy, *hid, *rtc;
    MemoryRegion *fdc_mr, *rtc_mr;

    MemoryRegion unmapped, ram_window, ram_high, no_ram,
                 ram_bank[NEWS_BANKS], memc, no_slot, mrom, idrom, macrom,
                 dip_mr, slots, leds, power, intclr, sysc, timer, freerun, nvram,
                 intc, fdc_io, fdc_aux, monram, monram_mr,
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

/* The monitor writes 1 at the start, and 0 for its command "off" */
static void news_power_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    if (!val) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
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
            news_set_irq(s, NIRQ_FDC, 0);
        }
    }
}

/*
 * 200 r the kind of disk: 0 1 MB, 1 2 MB, 2 4 MB; w 1 ejects it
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
        }
        break;
    case 0xc:
        val = s->level[NIRQ_FDC / 32] & (1u << NIRQ_FDC % 32) ? 2 : 0;
        break;
    }
    return news_apbus_lane(val, addr, size);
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
NEWS_WORD_OPS(news_idrom_ops, news_idrom_read, news_ignore_write);
NEWS_WORD_OPS(news_nvram_ops, news_nvram_read, news_nvram_write);
NEWS_WORD_OPS(news_fdc_ops, news_fdc_read, news_fdc_write);
NEWS_WORD_OPS(news_fdc_aux_ops, news_fdc_aux_read, news_ignore_write);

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

static void news_load_mrom(NewsR4KState *s, const char *name)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);

    if ((!path || load_image_size(path, memory_region_get_ram_ptr(&s->mrom),
                                  MROM_SIZE) != MROM_SIZE) &&
        !qtest_enabled()) {
        error_report("could not load the monitor ROM '%s': give its folder "
                     "with -L, or the file with -bios", name);
        exit(1);
    }
}

/* An interrupt that several devices have together: its inputs */
static DeviceState *news_shared_irq(NewsR4KState *s, int n, int inputs)
{
    DeviceState *orgate = qdev_new(TYPE_OR_IRQ);

    qdev_prop_set_uint16(orgate, "num-lines", inputs);
    qdev_realize_and_unref(orgate, NULL, &error_fatal);
    qdev_connect_gpio_out(orgate, 0, news_irq(s, n));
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
                             OBJECT(news_apbus_dma_mr(NEWS_APBUS(s->apbus))),
                             &error_abort);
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

/* The Ethernet chip has its registers in the low halves of 64-bit words */
#define SONIC_SHIFT     3
#define SONIC_TX_NS     50000

static void news_ethernet(NewsR4KState *s, MACAddr *mac)
{
    DeviceState *dma = qdev_new(TYPE_NEWS_SONIC3);
    DeviceState *chip = qdev_new("dp8393x");
    SysBusDevice *sbd = SYS_BUS_DEVICE(dma);
    g_autofree char *addr = NULL;

    object_property_set_link(OBJECT(dma), "dma-mr",
                             OBJECT(news_apbus_dma_mr(NEWS_APBUS(s->apbus))),
                             &error_abort);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1e500000);
    sysbus_mmio_map(sbd, 1, 0x1e620000);
    sysbus_connect_irq(sbd, 0, news_irq(s, NIRQ_SONIC));

    qemu_configure_nic_device(chip, true, "dp83932");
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

#define FIFO0_FDC       2

static void news_floppy(NewsR4KState *s)
{
    DriveInfo *fd = drive_get(IF_FLOPPY, 0, 0);
    DeviceState *fifo = qdev_new(TYPE_NEWS_FIFO);
    SysBusDevice *sbd = SYS_BUS_DEVICE(fifo);

    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1ed00000);
    sysbus_mmio_map(sbd, 1, 0x1ed80000);

    s->fdc = qdev_new("sysbus-fdc");
    object_property_set_link(OBJECT(s->fdc), "dma-controller", OBJECT(fifo),
                             &error_abort);
    qdev_prop_set_int32(s->fdc, "dma-channel", FIFO0_FDC);
    qdev_prop_set_enum(s->fdc, "fallback", FLOPPY_DRIVE_TYPE_144);
    sbd = SYS_BUS_DEVICE(s->fdc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, news_irq(s, NIRQ_FDC));
    s->fdc_mr = sysbus_mmio_get_region(sbd, 0);
    news_io(s, &s->fdc_io, &news_fdc_ops, s, "news.fdc", 0x1ed60000, 0x20);
    news_io(s, &s->fdc_aux, &news_fdc_aux_ops, s, "news.fdc-aux", 0x1ed60200,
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

static void nws5000x_init(MachineState *machine)
{
    NewsR4KState *s = NWS5000X_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MACAddr mac;
    CPUMIPSState *env;
    DeviceState *irq;
    SysBusDevice *sbd;
    Clock *cpuclk;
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

    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, CPU_HZ);
    s->cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk, true);
    /* NEWS-OS times its delay loop at boot: too fast is a division by zero */
    s->cpu->delay_loop_hz = CPU_HZ / 2;
    s->cpu->news_idle = s->news_idle;
    mips_cpu_set_scache(s->cpu, SCACHE_SIZE, SCACHE_LINE);
    env = &s->cpu->env;
    cpu_mips_irq_init_cpu(s->cpu);
    cpu_mips_clock_init(s->cpu);
    for (i = 0; i < NIRQ_LINES; i++) {
        s->cpu_irq[i] = env->irq[2 + i];
    }
    /* the CPU's own timer has no interrupt here: INT5 is for bus errors */
    env->irq[7] = NULL;
    s->timer0 = timer_new_ns(QEMU_CLOCK_VIRTUAL, news_timer0, s);

    /* memory */
    memory_region_init_io(&s->unmapped, OBJECT(s), &news_unmapped_ops, s,
                          "news.unmapped", 4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, &s->unmapped, -1000);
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

    memory_region_init_rom(&s->mrom, NULL, "news.mrom", MROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0x1fc00000, &s->mrom);
    news_load_mrom(s, machine->firmware ?: "mpu-33__ver3.201__1994_sony.rom");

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
    s->apbus = qdev_new(TYPE_NEWS_APBUS);
    sbd = SYS_BUS_DEVICE(s->apbus);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x14c00000);
    sysbus_mmio_map(sbd, 1, 0x14c20000);
    news_io(s, &s->slots, &news_slots_ops, s, "news.slots", 0x1f3e0000,
            64 * KiB);

    /* interrupts, timers, ports */
    news_io(s, &s->intc, &news_intc_ops, s, "news.intc", 0x1fa00000, 0x40);
    news_io(s, &s->power, &news_power_ops, s, "news.power", 0x1f4c0000, 4);
    news_io(s, &s->intclr, &news_intclr_ops, s, "news.intclr", 0x1f4e0000,
            0x18);
    news_io(s, &s->timer, &news_timer_ops, s, "news.timer", 0x1f800000, 8);
    news_io(s, &s->freerun, &news_freerun_ops, s, "news.freerun", 0x1f840000,
            4);
    news_io(s, &s->leds, &news_led_ops, s, "news.leds", 0x1f3f0000, 0x18);

    s->rtc = qdev_new("sysbus-m48t02");
    qdev_prop_set_int32(s->rtc, "base-year", 1900);
    sbd = SYS_BUS_DEVICE(s->rtc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->rtc_mr = sysbus_mmio_get_region(sbd, 0);
    news_io(s, &s->nvram, &news_nvram_ops, s, "news.nvram", 0x1f880000,
            8 * KiB);

    /* serial ports */
    s->escc1 = qdev_new(TYPE_NEWS_ESCC1);
    qdev_prop_set_chr(s->escc1, "chrA", serial_hd(0));
    qdev_prop_set_chr(s->escc1, "chrB", serial_hd(1));
    sbd = SYS_BUS_DEVICE(s->escc1);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1e900000);
    sysbus_connect_irq(sbd, 0, news_irq(s, NIRQ_ESCC));
    sysbus_connect_irq(sbd, 1, news_irq(s, NIRQ_FIFO1));

    news_floppy(s);

    /* display */
    sbd = SYS_BUS_DEVICE(qdev_new(TYPE_NEWS_DSC32));
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x10000000);
    sysbus_mmio_map(sbd, 1, 0x14800000);
    sysbus_mmio_map(sbd, 2, 0x14800000 + NEWS_DSC32_REGS_OFFSET);
    sysbus_connect_irq(sbd, 0, news_irq(s, NIRQ_VSYNC));

    /* keyboard and mouse */
    irq = news_shared_irq(s, NIRQ_HID, 2);
    s->hid = qdev_new(TYPE_NEWS_HID);
    qdev_prop_set_bit(s->hid, "apbus", true);
    sbd = SYS_BUS_DEVICE(s->hid);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1f900000);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(irq, 0));
    sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(irq, 1));

    /* SCSI */
    irq = news_shared_irq(s, NIRQ_DMAC, 2);
    /* the last one is where -device puts a disk without a bus= */
    news_scsi(s, 1, 0x1e300000, qdev_get_gpio_in(irq, 1));
    news_scsi(s, 0, 0x1e200000, qdev_get_gpio_in(irq, 0));

    news_ethernet(s, &mac);

    /* the board has one ID ROM and the Ethernet port another */
    news_idrom_make_apbus(s->id_data, s->mac_data, mac.a, 33, 7, "MPU-33",
                          "NWS-5000", "news5000", "r4000");
    news_io(s, &s->idrom, &news_idrom_ops, s->id_data, "news.idrom",
            0x1f3c0000, 0x400);
    news_io(s, &s->macrom, &news_idrom_ops, s->mac_data, "news.macrom",
            0x1e600000, 0x400);

    s->dip = (machine->enable_graphics && !s->serial_console
              ? SW_CONSOLE_BM : 0) |
             (s->autoboot ? SW_AUTOBOOT : 0) | (s->diag ? SW_DIAG : 0);
    news_io(s, &s->dip_mr, &news_dip_ops, s, "news.dip", 0x1f3d0000, 8);

    qemu_register_reset(news_machine_reset, s);
}

static bool news_get_autoboot(Object *obj, Error **errp)
{
    return NWS5000X_MACHINE(obj)->autoboot;
}

static void news_set_autoboot(Object *obj, bool on, Error **errp)
{
    NWS5000X_MACHINE(obj)->autoboot = on;
}

static bool news_get_diag(Object *obj, Error **errp)
{
    return NWS5000X_MACHINE(obj)->diag;
}

static void news_set_diag(Object *obj, bool on, Error **errp)
{
    NWS5000X_MACHINE(obj)->diag = on;
}

static bool news_get_serial_console(Object *obj, Error **errp)
{
    return NWS5000X_MACHINE(obj)->serial_console;
}

static void news_set_serial_console(Object *obj, bool on, Error **errp)
{
    NWS5000X_MACHINE(obj)->serial_console = on;
}

static bool news_get_idle(Object *obj, Error **errp)
{
    return NWS5000X_MACHINE(obj)->news_idle;
}

static void news_set_idle(Object *obj, bool on, Error **errp)
{
    NWS5000X_MACHINE(obj)->news_idle = on;
}

static void nws5000x_instance_init(Object *obj)
{
    NWS5000X_MACHINE(obj)->news_idle = true;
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

static void nws5000x_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, news_disk_props,
                     G_N_ELEMENTS(news_disk_props));
    mc->desc = "Sony NEWS NWS-5000X workstation (R4400)";
    mc->init = nws5000x_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("R4400SC");
    mc->default_ram_size = NEWS_RAM;
    mc->default_ram_id = "news.ram";
    mc->block_default_type = IF_SCSI;
    mc->no_parallel = 1;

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
        "DIP switch 1: the console is the first serial port, as with "
        "-nographic, not the screen");
    object_class_property_add_bool(oc, "news-idle", news_get_idle,
                                   news_set_idle);
    object_class_property_set_description(oc, "news-idle",
        "Halt the CPU in the idle loop of NEWS-OS, so that it does not use "
        "the host's CPU");
}

static const TypeInfo nws5000x_info = {
    .name = TYPE_NWS5000X_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(NewsR4KState),
    .instance_init = nws5000x_instance_init,
    .class_init = nws5000x_class_init,
};

static void news_r4k_register_types(void)
{
    type_register_static(&nws5000x_info);
}

type_init(news_r4k_register_types)
