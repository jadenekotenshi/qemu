/*
 * Sony NEWS workstations with an R3000: the NWS-3260 laptop
 *
 * An R3000A with an R3010A FPU at 20 MHz, up to 48 MiB of RAM, a built-in
 * 1120x780 one-bit LCD, SCSI, a 3.5 inch floppy drive, Ethernet and two
 * serial ports.
 *
 *   00000000  RAM
 *   10000000  kanji font ROM; a write to 10000003 turns the LCD on, one
 *             to 10100003 dims it
 *   10200000  LCD video RAM
 *   18000000  nothing there: a read is a bus error, as an interrupt
 *   1fc00000  monitor ROM, 128 KiB
 *   1fc80000  interrupt enable, status and clear, interval timer
 *   1fcc0003  LEDs (write), 1fcc0007 SCC interrupt vector (read)
 *   1fd00000  keyboard and mouse
 *   1fe00000  DMAC 0448, 1fe00100 CXD1185 SCSI, 1fe00200 uPD72067 floppy
 *   1fe40000  DIP switches, 1fe80000 ID PROM
 *   1fec0000  Z85C30 SCC: channel B at 0, channel A at 2
 *   1ff40000  M48T02 clock and NVRAM
 *   1ff60000  LCD timing controller
 *   1ff80000  Am7990 LANCE, 1ffc0000 its 16 KiB of RAM
 *
 * The monitor ROM and the fonts are those of MAME's nws3260 set, found
 * in the -L directories under the names they have there; -bios gives
 * another monitor ROM. The ID PROM is made up here, with the MAC address
 * of the -nic option.
 *
 * Written from MAME's news_r3k.cpp, which is Copyright (c) Patrick
 * Mackinlay, BSD-3-Clause, and 4.4BSD's sys/news3400.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/block/fdc.h"
#include "hw/char/escc.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/display/news_lcd.h"
#include "hw/dma/news_dmac.h"
#include "hw/input/news_hid.h"
#include "hw/scsi/cxd1185.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/mips/cpu.h"
#include "trace.h"
#include "../net/pcnet.h"

/* ---- the LANCE and its RAM --------------------------------------------- */

#define TYPE_NEWS_LANCE "news-lance"
OBJECT_DECLARE_SIMPLE_TYPE(NewsLanceState, NEWS_LANCE)

#define LANCE_RAM_SIZE  (16 * KiB)

struct NewsLanceState {
    SysBusDevice parent_obj;

    PCNetState lance;
    MemoryRegion regs;
    MemoryRegion ram_mr;
    uint8_t *ram;
};

/*
 * With do_bswap the data is in memory order. Without it the words go
 * low byte first, and this RAM holds them high byte first.
 */
static bool news_lance_dma_read(void *opaque, hwaddr addr, uint8_t *buf,
                                int len, int do_bswap)
{
    NewsLanceState *s = opaque;
    int flip = do_bswap ? 0 : 1;
    int i;

    for (i = 0; i < len; i++) {
        buf[i] = s->ram[((addr + i) ^ flip) & (LANCE_RAM_SIZE - 1)];
    }
    return true;
}

static bool news_lance_dma_write(void *opaque, hwaddr addr, uint8_t *buf,
                                 int len, int do_bswap)
{
    NewsLanceState *s = opaque;
    int flip = do_bswap ? 0 : 1;
    int i;

    for (i = 0; i < len; i++) {
        s->ram[((addr + i) ^ flip) & (LANCE_RAM_SIZE - 1)] = buf[i];
    }
    return true;
}

static uint64_t news_lance_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsLanceState *s = opaque;

    return pcnet_ioport_readw(&s->lance, addr & 2);
}

static void news_lance_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NewsLanceState *s = opaque;

    pcnet_ioport_writew(&s->lance, addr & 2, val);
}

static const MemoryRegionOps news_lance_ops = {
    .read = news_lance_read,
    .write = news_lance_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
};

static NetClientInfo news_lance_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static void news_lance_reset(DeviceState *dev)
{
    pcnet_h_reset(&NEWS_LANCE(dev)->lance);
}

static void news_lance_realize(DeviceState *dev, Error **errp)
{
    NewsLanceState *s = NEWS_LANCE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->regs, OBJECT(dev), &news_lance_ops, s,
                          "news-lance", 4);
    sysbus_init_mmio(sbd, &s->regs);
    if (!memory_region_init_ram(&s->ram_mr, OBJECT(dev), "news-lance.ram",
                                LANCE_RAM_SIZE, errp)) {
        return;
    }
    s->ram = memory_region_get_ram_ptr(&s->ram_mr);
    sysbus_init_mmio(sbd, &s->ram_mr);
    sysbus_init_irq(sbd, &s->lance.irq);
    s->lance.phys_mem_read = news_lance_dma_read;
    s->lance.phys_mem_write = news_lance_dma_write;
    s->lance.dma_opaque = dev;
    s->lance.lance_compat = true;
    s->lance.lance_loop = true;
    s->lance.stop_clears_txon = true;
    pcnet_common_init(dev, &s->lance, &news_lance_net_info);
}

static const VMStateDescription vmstate_news_lance = {
    .name = TYPE_NEWS_LANCE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(lance, NewsLanceState, 0, vmstate_pcnet, PCNetState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property news_lance_properties[] = {
    DEFINE_NIC_PROPERTIES(NewsLanceState, lance.conf),
};

static void news_lance_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = news_lance_realize;
    dc->vmsd = &vmstate_news_lance;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_legacy_reset(dc, news_lance_reset);
    device_class_set_props(dc, news_lance_properties);
}

/* ---- machine ----------------------------------------------------------- */

#define TYPE_NEWS_R3K_MACHINE MACHINE_TYPE_NAME("news-r3k-common")
#define TYPE_NWS3260_MACHINE  MACHINE_TYPE_NAME("nws3260")
OBJECT_DECLARE_TYPE(NewsR3KState, NewsR3KClass, NEWS_R3K_MACHINE)

/* bits of the interrupt status and enable registers */
enum {
    NIRQ_EXT3, NIRQ_EXT1, NIRQ_SLOT3, NIRQ_SLOT1, NIRQ_DMA, NIRQ_LANCE,
    NIRQ_SCC, NIRQ_BEEP, NIRQ_CBSY, NIRQ_CFLT, NIRQ_MOUSE, NIRQ_KBD,
    NIRQ_TIMER, NIRQ_BERR, NIRQ_ABORT, NIRQ_PERR, NIRQ_COUNT
};

/* DIP switches, SW2 */
#define SW2_CONSOLE_LCD 0x02000000
#define SW2_NETBOOT     0x08000000
#define SW2_AUTOBOOT    0x10000000
#define SW2_DIAG        0x20000000

#define ITIMER_HZ       800
#define EPROM_SIZE      (128 * KiB)
#define KROM_SIZE       (2 * MiB)

struct NewsR3KClass {
    MachineClass parent_class;

    const char *eprom;          /* file name of the monitor ROM */
    const char *board;          /* for the ID PROM */
    const char *model;
    const char *family;
    uint16_t board_id;
    bool lcd;
};

/* INT3 of the CPU is the FPU, as BSD's trap.c and NEWS-OS have it */
#define NEWS_FPU_INT    3

struct NewsR3KState {
    MachineState parent_obj;

    MIPSCPU *cpu;
    DeviceState *hid, *dmac, *scsi, *fdc, *escc, *rtc, *lance, *lcd;
    MemoryRegion *fdc_mr;

    MemoryRegion unmapped, berr, eprom, krom, krom_regs, power, intc, port,
                 buzzer, fdc_io, sound, sw2, idrom, lctc, vram_alias[3];
    uint8_t idrom_data[256];

    QEMUTimer *itimer;
    int64_t itimer_next;
    int64_t itimer_period;
    uint16_t inten;
    uint16_t intst;
    uint8_t debug;
    uint32_t dip;
    bool fdc_result;            /* an auxiliary command left a status byte */

    bool autoboot, diag, serial_console, news_idle;
};

static void news_int_check(NewsR3KState *s)
{
    static const struct { uint16_t mask; int line; } map[] = {
        { 0x001f, 0 }, { 0x00e0, 1 }, { 0x1f00, 2 }, { 0xe000, 4 },
    };
    uint16_t on = s->intst & s->inten;
    int i;

    for (i = 0; i < ARRAY_SIZE(map); i++) {
        qemu_set_irq(s->cpu->env.irq[2 + map[i].line], !!(on & map[i].mask));
    }
}

static void news_set_irq(void *opaque, int n, int level)
{
    NewsR3KState *s = opaque;

    s->intst = deposit32(s->intst, n, 1, !!level);
    trace_news_r3k_irq(n, level, s->intst, s->inten);
    news_int_check(s);
}

static void news_itimer(void *opaque)
{
    NewsR3KState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    news_set_irq(s, NIRQ_TIMER, 1);
    s->itimer_next += s->itimer_period;
    if (s->itimer_next < now) {
        /* the host was away: ticks are lost, not sent in a burst */
        s->itimer_next = now + s->itimer_period;
    }
    timer_mod(s->itimer, s->itimer_next);
}

static uint64_t news_intc_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR3KState *s = opaque;

    switch (addr) {
    case 0:
        return s->inten >> 8;
    case 1:
        return s->inten & 0xff;
    case 2:
        return s->intst >> 8;
    case 3:
        return s->intst & 0xff;
    }
    return 0xff;
}

static void news_intc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NewsR3KState *s = opaque;

    switch (addr) {
    case 0:
        s->inten = deposit32(s->inten, 8, 8, val);
        break;
    case 1:
        s->inten = deposit32(s->inten, 0, 8, val);
        break;
    case 4:
        s->intst &= ~(val << 8);
        break;
    case 5:
        s->intst &= ~val;
        break;
    case 6:
        if ((val & 0xff) == 0xff) {
            timer_del(s->itimer);
            return;
        }
        s->itimer_period = ((val & 0xff) + 1) * NANOSECONDS_PER_SECOND /
                           ITIMER_HZ;
        s->itimer_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         s->itimer_period;
        timer_mod(s->itimer, s->itimer_next);
        return;
    default:
        return;
    }
    news_int_check(s);
}

/* Registers of bytes: the memory core splits the wider accesses */
#define NEWS_BYTE_OPS(name, rd, wr)                 \
    static const MemoryRegionOps name = {           \
        .read = rd,                                 \
        .write = wr,                                \
        .endianness = DEVICE_BIG_ENDIAN,            \
        .valid.min_access_size = 1,                 \
        .valid.max_access_size = 8,                 \
        .impl.min_access_size = 1,                  \
        .impl.max_access_size = 1,                  \
    }

NEWS_BYTE_OPS(news_intc_ops, news_intc_read, news_intc_write);

/* nothing there: the bus floats high */
static uint64_t news_unmapped_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "news: read of 0x%08" HWADDR_PRIx "\n", addr);
    return 0xff;
}

static void news_unmapped_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "news: write of 0x%08" HWADDR_PRIx " = 0x%02"
                  PRIx64 "\n", addr, val);
}

NEWS_BYTE_OPS(news_unmapped_ops, news_unmapped_read, news_unmapped_write);

/* Reset what is on the I/O bus: not the CPU, the memories or the screen */
static void news_io_reset(NewsR3KState *s)
{
    DeviceState *dev[] = {
        s->hid, s->dmac, s->scsi, s->fdc, s->escc, s->lance,
    };
    int i;

    timer_del(s->itimer);
    for (i = 0; i < ARRAY_SIZE(dev); i++) {
        device_cold_reset(dev[i]);
    }
    s->inten = s->intst = 0;
    s->fdc_result = false;
    news_int_check(s);
}

/*
 * The power and reset port. No document describes it: this is what the
 * monitor ROM does with it. 0 after "Good bye!", then an endless loop: power
 * off. Bit 1 before it sets the devices up, at power-on and when a kernel
 * comes back to it, from a routine that it copies to RAM first and that
 * waits a while: a reset pulse for the I/O bus, where the ROM is too.
 * NEWS-OS needs it: it leaves the interval timer on when it halts, and the
 * next kernel would get an interrupt too early.
 */
#define POWER_RESET 0x02

static uint64_t news_power_read(void *opaque, hwaddr addr, unsigned size)
{
    return news_unmapped_read(opaque, addr + 0x1fc40000, size);
}

static void news_power_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    if (addr != 7) {
        news_unmapped_write(opaque, addr + 0x1fc40000, val, size);
        return;
    }
    trace_news_r3k_power(val);
    if (val & POWER_RESET) {
        news_io_reset(opaque);
    } else if (!val) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

NEWS_BYTE_OPS(news_power_ops, news_power_read, news_power_write);

static uint64_t news_berr_read(void *opaque, hwaddr addr, unsigned size)
{
    news_set_irq(opaque, NIRQ_BERR, 1);
    return 0;
}

static void news_ignore_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

NEWS_BYTE_OPS(news_berr_ops, news_berr_read, news_ignore_write);

static uint64_t news_ff_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0xff;
}

static uint64_t news_zero_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

NEWS_BYTE_OPS(news_ff_ops, news_ff_read, news_ignore_write);
NEWS_BYTE_OPS(news_zero_ops, news_zero_read, news_ignore_write);

static uint64_t news_port_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR3KState *s = opaque;

    switch (addr) {
    case 3:
        return s->debug;
    case 7:
        return escc_iack(ESCC(s->escc));
    }
    return 0xff;
}

static void news_port_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NewsR3KState *s = opaque;

    if (addr == 3) {
        trace_news_r3k_leds(val);
        s->debug = val;
    }
}

NEWS_BYTE_OPS(news_port_ops, news_port_read, news_port_write);

static uint64_t news_sw2_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR3KState *s = opaque;

    return extract32(s->dip, (3 - addr) * 8, 8);
}

NEWS_BYTE_OPS(news_sw2_ops, news_sw2_read, news_ignore_write);

static uint64_t news_idrom_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR3KState *s = opaque;

    return s->idrom_data[addr & 0xff];
}

NEWS_BYTE_OPS(news_idrom_ops, news_idrom_read, news_ignore_write);

/* the LCD's two latches lie over the font ROM, for writes */
static void news_krom_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NewsR3KState *s = opaque;

    if (addr == 0x000003) {
        news_lcd_set_enable(s->lcd, val != 0);
    } else if (addr == 0x100003) {
        news_lcd_set_dim(s->lcd, val & 1);
    }
}

static const MemoryRegionOps news_krom_ops = {
    .write = news_krom_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/*
 * The uPD72067 as LEMU's floppy controller: status and data registers at
 * 0 and 1. A write to 0 is an auxiliary command, and those but reset and
 * standby leave a status byte to read.
 */
#define FDC_MSR     4
#define FDC_FIFO    5

static uint64_t news_fdc_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsR3KState *s = opaque;
    uint64_t val = 0xff;

    if (addr > 1) {
        return val;
    }
    if (s->fdc_result) {
        if (addr == 0) {
            return 0xd0;        /* ready, to the host, busy */
        }
        s->fdc_result = false;
        return 0x80;
    }
    memory_region_dispatch_read(s->fdc_mr, addr ? FDC_FIFO : FDC_MSR, &val,
                                MO_8, MEMTXATTRS_UNSPECIFIED);
    trace_news_r3k_fdc_read(addr, val);
    return val;
}

static void news_fdc_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NewsR3KState *s = opaque;

    trace_news_r3k_fdc_write(addr, val);
    if (addr == 1) {
        memory_region_dispatch_write(s->fdc_mr, FDC_FIFO, val, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
    } else if (addr == 0) {
        switch (val & 0x0f) {
        case 0x03:              /* external mode */
        case 0x0b:              /* internal mode */
        case 0x0e:              /* motors */
        case 0x0f:              /* format */
            s->fdc_result = true;
            break;
        case 0x06:
            if (val == 0x36) {
                s->fdc_result = false;
                memory_region_dispatch_write(s->fdc_mr, FDC_MSR, 0x80, MO_8,
                                             MEMTXATTRS_UNSPECIFIED);
            }
            break;
        }
    }
}

NEWS_BYTE_OPS(news_fdc_ops, news_fdc_read, news_fdc_write);

static int news_scsi_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    return news_dmac_transfer(opaque, NEWS_DMAC_SCSI, buf, len, to_mem);
}

static void news_scsi_kick(void *opaque)
{
    cxd1185_dma_kick(opaque);
}

static void news_machine_reset(void *opaque)
{
    NewsR3KState *s = opaque;

    timer_del(s->itimer);
    s->inten = s->intst = 0;
    s->debug = 0;
    s->fdc_result = false;
    cpu_reset(CPU(s->cpu));
    news_int_check(s);
    /* the floppy's density, it seems */
    cxd1185_port_in(CXD1185(s->scsi), 0x02);
}

/* 128 bytes, each in the low halves of two, high half first */
static void news_make_idrom(NewsR3KState *s, NewsR3KClass *nc)
{
    const MACAddr *mac = &NEWS_LANCE(s->lance)->lance.conf.macaddr;
    uint8_t rom[128] = { 0xff };
    uint32_t sum = 0;
    int i;

    memcpy(rom + 0x08, mac->a, 6);
    stw_be_p(rom + 0x10, nc->board_id);
    stw_be_p(rom + 0x12, 1);
    stl_be_p(rom + 0x14, 12345);        /* serial number */
    stw_be_p(rom + 0x18, 1990);
    stw_be_p(rom + 0x1a, 11);
    pstrcpy((char *)rom + 0x20, 16, nc->board);
    pstrcpy((char *)rom + 0x30, 16, nc->model);
    pstrcpy((char *)rom + 0x40, 16, nc->family);
    pstrcpy((char *)rom + 0x50, 16, "r3000");
    for (i = 0; i < 0x7c; i += 4) {
        sum += ldl_be_p(rom + i);
    }
    stl_be_p(rom + 0x7c, -sum);
    for (i = 0; i < sizeof(rom); i++) {
        s->idrom_data[2 * i] = 0xf0 | (rom[i] >> 4);
        s->idrom_data[2 * i + 1] = 0xf0 | (rom[i] & 0x0f);
    }
}

static bool news_load_rom(const char *name, uint8_t *buf, size_t size)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);

    return path && load_image_size(path, buf, size) == size;
}

static void news_load_krom(NewsR3KState *s)
{
    static const char * const names[2] = { "051_aa.ic109", "052_aa.ic110" };
    uint8_t *krom = memory_region_get_ram_ptr(&s->krom);
    g_autofree uint8_t *chip = g_malloc(KROM_SIZE / 4);
    int i, n;

    memset(krom, 0xff, KROM_SIZE);
    for (n = 0; n < 2; n++) {
        if (!news_load_rom(names[n], chip, KROM_SIZE / 4)) {
            if (!qtest_enabled()) {
                warn_report("news: no font ROM %s: no kanji on the console",
                            names[n]);
            }
            continue;
        }
        for (i = 0; i < KROM_SIZE / 8; i++) {
            memcpy(krom + i * 8 + n * 4, chip + i * 2, 2);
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

static void news_io(NewsR3KState *s, MemoryRegion *mr,
                    const MemoryRegionOps *ops, const char *name, hwaddr base,
                    uint64_t size)
{
    memory_region_init_io(mr, OBJECT(s), ops, s, name, size);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

static void news_floppy_port(void *opaque, uint8_t val)
{
    trace_news_r3k_floppy(val & 1);
}

static void news_r3k_init(MachineState *machine)
{
    NewsR3KState *s = NEWS_R3K_MACHINE(machine);
    NewsR3KClass *nc = NEWS_R3K_MACHINE_GET_CLASS(machine);
    MemoryRegion *sysmem = get_system_memory();
    const char *eprom = machine->firmware ?: nc->eprom;
    qemu_irq *irq;
    Clock *cpuclk;
    SysBusDevice *sbd;
    int i;

    if (machine->ram_size < 4 * MiB || machine->ram_size > 48 * MiB ||
        machine->ram_size % (4 * MiB)) {
        error_report("%s: RAM must be 4 to 48 MiB, in steps of 4 MiB",
                     MACHINE_GET_CLASS(machine)->name);
        exit(1);
    }

    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, 20000000);
    s->cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk, true);
    /* NEWS-OS times its delay loop at boot: too fast is a division by zero */
    s->cpu->delay_loop_hz = clock_get_hz(cpuclk);
    s->cpu->news_idle = s->news_idle;
    s->cpu->fpu_irq = 2 + NEWS_FPU_INT;
    /* no Count/Compare timer: the R3000 has none */
    cpu_mips_irq_init_cpu(s->cpu);
    s->itimer = timer_new_ns(QEMU_CLOCK_VIRTUAL, news_itimer, s);
    irq = qemu_allocate_irqs(news_set_irq, s, NIRQ_COUNT);

    /* memory */
    memory_region_init_io(&s->unmapped, OBJECT(s), &news_unmapped_ops, s,
                          "news.unmapped", 4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, &s->unmapped, -1000);
    memory_region_add_subregion(sysmem, 0, machine->ram);
    news_io(s, &s->berr, &news_berr_ops, "news.berr", 0x18000000, 16 * MiB);
    /* the bus drops writes to the ROM, without an error */
    memory_region_init_rom_device(&s->eprom, NULL, &news_ff_ops, s,
                                  "news.eprom", EPROM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, 0x1fc00000, &s->eprom);
    if (!news_load_rom(eprom, memory_region_get_ram_ptr(&s->eprom),
                       EPROM_SIZE) && !qtest_enabled()) {
        error_report("could not load the monitor ROM '%s': give its folder "
                     "with -L, or the file with -bios", eprom);
        exit(1);
    }

    /* interrupts, timer, ports */
    news_io(s, &s->power, &news_power_ops, "news.power", 0x1fc40000, 8);
    news_io(s, &s->intc, &news_intc_ops, "news.intc", 0x1fc80000, 8);
    news_io(s, &s->port, &news_port_ops, "news.port", 0x1fcc0000, 8);
    news_io(s, &s->buzzer, &news_zero_ops, "news.buzzer", 0x1fd40000, 4);
    news_io(s, &s->sound, &news_ff_ops, "news.sound", 0x1fe00300, 8);

    s->hid = news_sysbus(TYPE_NEWS_HID, 0x1fd00000);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->hid), 0, irq[NIRQ_KBD]);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->hid), 1, irq[NIRQ_MOUSE]);

    s->dmac = news_sysbus(TYPE_NEWS_DMAC, 0x1fe00000);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->dmac), 0, irq[NIRQ_DMA]);

    s->scsi = news_sysbus(TYPE_CXD1185, 0x1fe00100);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->scsi), 0,
                       qdev_get_gpio_in(s->dmac, NEWS_DMAC_SCSI));
    cxd1185_set_dma(CXD1185(s->scsi), news_scsi_dma, s->dmac);
    cxd1185_set_port(CXD1185(s->scsi), news_floppy_port, s);
    news_dmac_set_kick(NEWS_DMAC(s->dmac), NEWS_DMAC_SCSI, news_scsi_kick,
                       s->scsi);
    scsi_bus_legacy_handle_cmdline(&CXD1185(s->scsi)->bus);

    s->fdc = qdev_new("sysbus-fdc");
    object_property_set_link(OBJECT(s->fdc), "dma-controller",
                             OBJECT(s->dmac), &error_abort);
    qdev_prop_set_int32(s->fdc, "dma-channel", NEWS_DMAC_FDC);
    qdev_prop_set_enum(s->fdc, "fallback", FLOPPY_DRIVE_TYPE_144);
    sbd = SYS_BUS_DEVICE(s->fdc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(s->dmac, NEWS_DMAC_FDC));
    s->fdc_mr = sysbus_mmio_get_region(sbd, 0);
    news_io(s, &s->fdc_io, &news_fdc_ops, "news.fdc", 0x1fe00200, 4);
    {
        DriveInfo *fd = drive_get(IF_FLOPPY, 0, 0);
        DeviceState *drv = qdev_new("floppy");

        qdev_prop_set_uint32(drv, "unit", 0);
        qdev_prop_set_enum(drv, "drive-type", FLOPPY_DRIVE_TYPE_144);
        if (fd) {
            qdev_prop_set_drive_err(drv, "drive", blk_by_legacy_dinfo(fd),
                                    &error_fatal);
        }
        qdev_realize_and_unref(drv, QLIST_FIRST(&s->fdc->child_bus),
                               &error_fatal);
    }

    /* SCC: the second channel of the pair, A, is the first serial port */
    s->escc = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(s->escc, "frequency", 4915200);
    qdev_prop_set_uint32(s->escc, "it_shift", 0);
    qdev_prop_set_chr(s->escc, "chrA", serial_hd(0));
    qdev_prop_set_chr(s->escc, "chrB", serial_hd(1));
    qdev_prop_set_uint32(s->escc, "chnAtype", escc_serial);
    qdev_prop_set_uint32(s->escc, "chnBtype", escc_serial);
    /* SCCVECT gives the vector in WR2 with the status in it */
    qdev_prop_set_bit(s->escc, "vector-readback", true);
    /*
     * A terminal is there: NEWS-OS 5 waits for the carrier when a program
     * opens /dev/tty on a serial console without CLOCAL.
     */
    qdev_prop_set_bit(s->escc, "modem-lines", true);
    sbd = SYS_BUS_DEVICE(s->escc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1fec0000);
    {
        DeviceState *orgate = qdev_new("or-irq");

        qdev_prop_set_uint16(orgate, "num-lines", 2);
        qdev_realize_and_unref(orgate, NULL, &error_fatal);
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(orgate, 0));
        sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(orgate, 1));
        qdev_connect_gpio_out(orgate, 0, irq[NIRQ_SCC]);
    }

    s->rtc = qdev_new("sysbus-m48t02");
    qdev_prop_set_int32(s->rtc, "base-year", 1900);
    sbd = SYS_BUS_DEVICE(s->rtc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1ff40000);

    s->lance = qdev_new(TYPE_NEWS_LANCE);
    qemu_configure_nic_device(s->lance, true, "lance");
    qemu_macaddr_default_if_unset(&NEWS_LANCE(s->lance)->lance.conf.macaddr);
    sbd = SYS_BUS_DEVICE(s->lance);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x1ff80000);
    sysbus_mmio_map(sbd, 1, 0x1ffc0000);
    sysbus_connect_irq(sbd, 0, irq[NIRQ_LANCE]);

    news_make_idrom(s, nc);
    news_io(s, &s->idrom, &news_idrom_ops, "news.idrom", 0x1fe80000,
            256 * KiB);

    /* the LCD, the fonts */
    if (nc->lcd) {
        static const hwaddr mirror[] = { 0x30200000, 0x90200000, 0xb0200000 };

        s->lcd = news_sysbus(TYPE_NEWS_LCD, 0x10200000);
        for (i = 0; i < ARRAY_SIZE(mirror); i++) {
            memory_region_init_alias(&s->vram_alias[i], OBJECT(s),
                                     "news.vram-mirror",
                                     sysbus_mmio_get_region(
                                         SYS_BUS_DEVICE(s->lcd), 0),
                                     0, 128 * KiB);
            memory_region_add_subregion(sysmem, mirror[i],
                                        &s->vram_alias[i]);
        }
        memory_region_init_rom_device(&s->krom, NULL, &news_krom_ops, s,
                                      "news.krom", KROM_SIZE, &error_fatal);
        memory_region_add_subregion(sysmem, 0x10000000, &s->krom);
        news_load_krom(s);
        news_io(s, &s->lctc, &news_zero_ops, "news.lctc", 0x1ff60000, 0x1c);
    }

    s->dip = (nc->lcd && machine->enable_graphics && !s->serial_console
              ? SW2_CONSOLE_LCD : 0) |
             (s->autoboot ? SW2_AUTOBOOT : 0) | (s->diag ? SW2_DIAG : 0);
    news_io(s, &s->sw2, &news_sw2_ops, "news.sw2", 0x1fe40000, 4);

    qemu_register_reset(news_machine_reset, s);
}

static bool news_get_autoboot(Object *obj, Error **errp)
{
    return NEWS_R3K_MACHINE(obj)->autoboot;
}

static void news_set_autoboot(Object *obj, bool on, Error **errp)
{
    NEWS_R3K_MACHINE(obj)->autoboot = on;
}

static bool news_get_diag(Object *obj, Error **errp)
{
    return NEWS_R3K_MACHINE(obj)->diag;
}

static void news_set_diag(Object *obj, bool on, Error **errp)
{
    NEWS_R3K_MACHINE(obj)->diag = on;
}

static bool news_get_serial_console(Object *obj, Error **errp)
{
    return NEWS_R3K_MACHINE(obj)->serial_console;
}

static void news_set_serial_console(Object *obj, bool on, Error **errp)
{
    NEWS_R3K_MACHINE(obj)->serial_console = on;
}

static bool news_get_idle(Object *obj, Error **errp)
{
    return NEWS_R3K_MACHINE(obj)->news_idle;
}

static void news_set_idle(Object *obj, bool on, Error **errp)
{
    NEWS_R3K_MACHINE(obj)->news_idle = on;
}

static void news_r3k_instance_init(Object *obj)
{
    NEWS_R3K_MACHINE(obj)->news_idle = true;
}

static void news_r3k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->init = news_r3k_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("R3000");
    mc->default_ram_size = 16 * MiB;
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
    object_class_property_add_bool(oc, "news-idle", news_get_idle,
                                   news_set_idle);
    object_class_property_set_description(oc, "news-idle",
        "Halt the CPU in the idle loop of NEWS-OS, so that it does not use "
        "the host's CPU");
}

/*
 * NEWS-OS sets the error recovery page of a disk with MODE SELECT when it
 * finds the disk, and does not use a disk that refuses the values.
 */
static GlobalProperty news_disk_props[] = {
    { "scsi-hd", "quirk_mode_select_ignore", "on" },
};

static void nws3260_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    NewsR3KClass *nc = NEWS_R3K_MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, news_disk_props,
                     G_N_ELEMENTS(news_disk_props));
    mc->desc = "Sony NEWS NWS-3260 laptop (R3000A)";
    nc->eprom = "mpu-16__ver.2.0a__1990_sony.ic64";
    nc->board = "MPU-16";
    nc->board_id = 16;
    nc->model = "NWS-3260";
    nc->family = "news3200";
    nc->lcd = true;
}

static const TypeInfo news_r3k_types[] = {
    {
        .name = TYPE_NEWS_LANCE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NewsLanceState),
        .class_init = news_lance_class_init,
    }, {
        .name = TYPE_NEWS_R3K_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(NewsR3KState),
        .instance_init = news_r3k_instance_init,
        .class_size = sizeof(NewsR3KClass),
        .class_init = news_r3k_class_init,
    }, {
        .name = TYPE_NWS3260_MACHINE,
        .parent = TYPE_NEWS_R3K_MACHINE,
        .class_init = nws3260_class_init,
    },
};

DEFINE_TYPES(news_r3k_types)
