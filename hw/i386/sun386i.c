/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i ("Roadrunner"), models 150 and 250, for SunOS 4.0.x.
 *
 * Sun's only workstation with an Intel processor, from 1988: a 386, an
 * Intel 82380, and the devices of a Sun, with an AT bus for cards.
 *
 *   0x00000000  RAM
 *   0xa0000000  frame buffer registers; the SCC of the keyboard and the
 *               mouse at 0x20
 *   0xa0200000  monochrome frame buffer (128 KB)
 *   0xa0400000  colour frame buffer (1 MB)
 *   0xb0000000  82380: DMA, interrupts, timers
 *   0xc0000000  Weitek 1167 (not there)
 *   0xd0000000  Ethernet control (82586)
 *   0xe0000000  AT bus memory
 *   0xf0000000  memory slots: registers, one slot every 32 MB
 *   0xf6000000  frame buffer type (slot 4)
 *   0xf8000000  system control
 *   0xf9000000  diagnostic register A (LEDs)
 *   0xfa000000  diagnostic register B
 *   0xfb000000  SCSI (WD33C93)
 *   0xfc000000  serial ports (Z8530)
 *   0xfd000000  NVRAM and clock (MK48T02)
 *   0xfe000000  ID PROM
 *   0xfffe0000  boot PROM (128 KB)
 *
 * AT bus I/O is the processor's I/O space.  An address where nothing
 * answers gives a bus timeout: a bit in the system control register and,
 * if the guest wants it, an NMI.  SunOS looks for its devices that way.
 *
 * pc-bios/sun386i-prom.bin is our own boot PROM (machines/sun386i/prom); it
 * loads Sun's boot blocks.  -bios runs a dump of Sun's: revision 4.4 passes
 * its self-tests, also the long ones of the diagnostic mode.
 *
 * References: Sun's headers in the SunOS 4.0.1 Developer's Toolkit
 * (sun386/cpu.h, i386/380.h, mon/sunromvec.h, mon/eeprom.h, sundev/),
 * the SunOS 4.0.1 kernel, and the hardware notes and MAME driver of
 * https://github.com/ajfa/sun386i-mame.
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/block/fdc.h"
#include "hw/char/escc.h"
#include "hw/char/parallel.h"
#include "hw/core/boards.h"
#include "hw/core/hotplug.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/dma/i82380.h"
#include "hw/i386/x86.h"
#include "hw/isa/isa.h"
#include "hw/net/i82586.h"
#include "hw/rtc/m48t59.h"
#include "hw/scsi/scsi.h"
#include "hw/scsi/wd33c93.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/i386/cpu.h"
#include "trace.h"

#define TYPE_SUN386I_MACHINE MACHINE_TYPE_NAME("sun386i")
OBJECT_DECLARE_SIMPLE_TYPE(Sun386iMachineState, SUN386I_MACHINE)

#define TYPE_SUN386I_ETHER "sun386i-ether"
OBJECT_DECLARE_SIMPLE_TYPE(Sun386iEtherState, SUN386I_ETHER)

#define PROM_FILE       "sun386i-prom.bin"
#define PROM_SIZE       (128 * KiB)

#define FB_REGS_BASE    0xa0000000
#define KBD_SCC_BASE    0xa0000020
#define MONO_BASE       0xa0200000
#define COLOR_BASE      0xa0400000
#define ETHER_BASE      0xd0000000
#define ATMEM_BASE      0xe0000000
#define SLOT_SIZE       0x02000000
#define SLOT_BASE(n)    (0xf0000000 + (n) * SLOT_SIZE)
#define SYSCTRL_BASE    0xf8000000
#define DIAGA_BASE      0xf9000000
#define DIAGB_BASE      0xfa000000
#define SCSI_BASE       0xfb000000
#define SCC_BASE        0xfc000000
#define NVRAM_BASE      0xfd000000
#define IDPROM_BASE     0xfe000000
#define PROM_BASE       0xfffe0000

#define SLOTS           4
#define SLOT_REGS       0x200

#define IRQ_SCC         9
#define IRQ_AT(n)       (8 + (n))
#define IRQ_SCSI        16
#define IRQ_ETHER       21
#define DMA_SCSI        7

/* system control */
#define SCR_SCSI_RUN    0x0010          /* 0 resets the SCSI bus */
#define SCR_TIMEOUT_EN  0x0040
#define SCR_NMI_EN      0x0080
#define SCR_SOFT        0x3f00          /* flags of the boot PROM */
#define SCR_IO_ERROR    0x4000
#define SCR_TIMEOUT     0x8000

/* diagnostic register A */
#define DIAGA_JUMPERS   0x0700          /* none is set: the NVRAM decides */

/* Ethernet control */
#define ETH_HIGH_ADDR   0x000000ff      /* address bits 31-24 of its DMA */
#define ETH_CA          0x00000100
#define ETH_NORESET     0x00000800

/* what the PROM keeps in the NVRAM: mon/eeprom.h */
#define EE_CHECKSUM     0x00c           /* three times */
#define EE_CHECKED      0x010
#define EE_MEMSIZE      0x014
#define EE_MEMTEST      0x015
#define EE_SCRSIZE      0x016
#define EE_WATCHDOG     0x017
#define EE_DEFBOOT      0x018
#define EE_BOOTDEV      0x019
#define EE_CONSOLE      0x01f
#define EE_DIAGDEV      0x022
#define EE_TEST         0x0b8
#define EE_CONFIG       0x100
#define EE_BOARD        0x110
#define EE_ARTWORK      0x111
#define EE_PROMMODE     0x492
#define EE_MSGLEVEL     0x494
#define EE_CHECKED_END  0x500
#define CONSOLE_MONO    0x00
#define CONSOLE_TTYA    0x10
#define CONSOLE_TTYB    0x11
#define CONSOLE_COLOR   0x12
#define ARTWORK_FDCHG   3               /* the diskette change line works */

#define MACHINE_ID      0x31            /* Sun386i */

struct Sun386iMachineState {
    X86MachineState parent;

    MemoryRegion bus, atmem, atopen, slot[SLOTS], fbid, sysctrl, diag, scsi;
    MemoryRegion idprom, prom, eprom, nvram2;
    I82380State *chip;
    WD33C93State *wd;
    Nvram *nvram;
    uint16_t scr;
    uint16_t diagreg[2];
    uint8_t slotreg[SLOTS][SLOT_REGS / 4];
    uint32_t scc_irq;
    bool mono;
    bool sunos_idle;
    char *console;
};

/* ---- bus timeouts ---- */

/*
 * Nothing answers here.  Only the processor gets the NMI, and it comes
 * after the instruction, which is what the kernel's peek() waits for.
 */
static void bus_timeout(Sun386iMachineState *m, hwaddr addr, bool write,
                        MemTxAttrs attrs)
{
    if (attrs.unspecified || !(m->scr & SCR_TIMEOUT_EN)) {
        return;
    }
    trace_sun386i_timeout(addr, write);
    m->scr |= SCR_TIMEOUT;
    if (m->scr & SCR_NMI_EN) {
        cpu_interrupt(first_cpu, CPU_INTERRUPT_NMI);
    }
}

static MemTxResult bus_read(void *opaque, hwaddr addr, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    *data = UINT64_MAX;
    bus_timeout(opaque, addr, false, attrs);
    return MEMTX_OK;
}

static MemTxResult bus_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size, MemTxAttrs attrs)
{
    bus_timeout(opaque, addr, true, attrs);
    return MEMTX_OK;
}

static const MemoryRegionOps bus_ops = {
    .read_with_attrs = bus_read,
    .write_with_attrs = bus_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* The AT bus has no timeout: the data lines just float high */
static uint64_t open_read(void *opaque, hwaddr addr, unsigned size)
{
    return UINT64_MAX;
}

static void open_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps open_ops = {
    .read = open_read,
    .write = open_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ---- small registers ---- */

static uint64_t sysctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun386iMachineState *m = opaque;

    return addr < 2 ? m->scr >> (addr * 8) : 0;
}

static void sysctrl_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    Sun386iMachineState *m = opaque;
    uint16_t old = m->scr;

    if (addr == 0) {
        m->scr = (m->scr & 0xff00) | (val & 0xff);
        if (!(val & SCR_TIMEOUT_EN)) {
            m->scr &= ~SCR_TIMEOUT;
        }
    } else if (addr == 1) {
        /* the software's own bits, and two that it can only clear */
        m->scr = (m->scr & ~SCR_SOFT) | ((val << 8) & SCR_SOFT);
        if (!(val & (SCR_IO_ERROR >> 8))) {
            m->scr &= ~SCR_IO_ERROR;
        }
    }
    if ((old ^ m->scr) & SCR_SCSI_RUN) {
        wd33c93_set_reset(m->wd, !(m->scr & SCR_SCSI_RUN));
    }
    if (old != m->scr) {
        trace_sun386i_sysctrl(old, m->scr);
    }
}

static const MemoryRegionOps sysctrl_ops = {
    .read = sysctrl_read,
    .write = sysctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* Register A at 0, register B at 0x01000000 */
static uint64_t diag_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun386iMachineState *m = opaque;

    uint16_t v = m->diagreg[(addr >> 24) & 1];

    if (!(addr >> 24)) {
        v |= DIAGA_JUMPERS;
    }
    return v >> ((addr & 1) * 8);
}

static void diag_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sun386iMachineState *m = opaque;
    uint16_t *r = &m->diagreg[(addr >> 24) & 1];

    *r = deposit32(*r, (addr & 1) * 8, 8, val);
    trace_sun386i_diag(addr >> 24 ? 'B' : 'A', *r);
}

static const MemoryRegionOps diag_ops = {
    .read = diag_read,
    .write = diag_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* The registers of a memory board: they only keep what is written */
static uint64_t slot_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr & 3 ? 0 : ((uint8_t *)opaque)[addr >> 2];
}

static void slot_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (!(addr & 3) && addr) {
        ((uint8_t *)opaque)[addr >> 2] = val;
    }
}

static const MemoryRegionOps slot_ops = {
    .read = slot_read,
    .write = slot_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/*
 * The frame buffer is the board in slot 4, and tells only its type.  The
 * PROM reads it at 0xf6000000, like any board's; SunOS at 0xf7000000.
 */
static uint64_t fbid_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun386iMachineState *m = opaque;

    /* 1152 x 900 */
    return addr & 3 ? 0 : m->mono ? 0x82 : 0x80;
}

static const MemoryRegionOps fbid_ops = {
    .read = fbid_read,
    .write = open_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/*
 * Sun's PROM runs from an 8-bit EPROM, and its self-tests count loops for
 * their time limits.  TCG runs code from an I/O region one instruction at a
 * time and does not keep it: 1 to 3 us each, about as slow as the real one.
 */
static uint64_t eprom_read(void *opaque, hwaddr addr, unsigned size)
{
    return ldn_le_p((uint8_t *)opaque + addr, size);
}

static const MemoryRegionOps eprom_ops = {
    .read = eprom_read,
    .write = open_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.unaligned = true,
    .impl.unaligned = true,
};

/* ---- SCSI ---- */

static uint64_t scsi_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun386iMachineState *m = opaque;

    return addr & 3 ? 0xff : wd33c93_read(m->wd, addr >> 2);
}

static void scsi_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sun386iMachineState *m = opaque;

    if (!(addr & 3)) {
        wd33c93_write(m->wd, addr >> 2, val);
    }
}

static const MemoryRegionOps scsi_ops = {
    .read = scsi_read,
    .write = scsi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static int scsi_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    Sun386iMachineState *m = opaque;

    return i82380_dma_rw(m->chip, DMA_SCSI, buf, len, to_mem);
}

static void scsi_dma_kick(void *opaque)
{
    wd33c93_dma_kick(opaque);
}

/* The four channels of the two SCCs are on one interrupt line */
static void scc_set_irq(void *opaque, int n, int level)
{
    Sun386iMachineState *m = opaque;

    m->scc_irq = deposit32(m->scc_irq, n, 1, !!level);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(m->chip), IRQ_SCC), !!m->scc_irq);
}

/* ---- Ethernet ---- */

/*
 * The 82586 has 24 address lines; the low byte of the control register
 * gives the other eight.  After a reset the chip reads its first pointers
 * at 0xfffff6.  With 0xff in the register that is the end of the boot
 * PROM, whose pointers put the SCB at address 0x100.
 */
struct Sun386iEtherState {
    SysBusDevice parent_obj;

    MemoryRegion regs, bus, window;
    AddressSpace as;
    I82586State *chip;
    qemu_irq irq;
    uint32_t ctrl;
    bool level;
};

static void ether_chip_irq(void *opaque, int n, int level)
{
    Sun386iEtherState *s = opaque;

    s->level = level;
    qemu_set_irq(s->irq, level);
}

static uint64_t ether_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun386iEtherState *s = opaque;

    return s->ctrl >> ((addr & 3) * 8);
}

static void ether_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sun386iEtherState *s = opaque;
    uint32_t old = s->ctrl;

    s->ctrl = deposit32(old, (addr & 3) * 8, 8, val);
    if ((old ^ s->ctrl) & ETH_HIGH_ADDR) {
        memory_region_set_alias_offset(&s->window,
            (hwaddr)(s->ctrl & ETH_HIGH_ADDR) << 24);
    }
    if ((old ^ s->ctrl) & ~(ETH_CA | ETH_HIGH_ADDR)) {
        trace_sun386i_ether(s->ctrl);
    }
    if ((old ^ s->ctrl) & ETH_NORESET) {
        i82586_set_reset(s->chip, !(s->ctrl & ETH_NORESET));
    }
    /* the chip sees CA when it goes down; Sun's PROM leaves it up */
    if (old & ~s->ctrl & ETH_CA && s->ctrl & ETH_NORESET) {
        i82586_ca(s->chip);
        /*
         * The interrupt controller wants an edge.  The chip takes its
         * interrupt back for a moment when the guest acknowledges, also
         * when it has the next one already.
         */
        qemu_set_irq(s->irq, 0);
        qemu_set_irq(s->irq, s->level);
    }
}

static const MemoryRegionOps ether_ops = {
    .read = ether_read,
    .write = ether_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void ether_reset(DeviceState *dev)
{
    Sun386iEtherState *s = SUN386I_ETHER(dev);

    s->ctrl = 0;
    memory_region_set_alias_offset(&s->window, 0);
    i82586_set_reset(s->chip, true);
}

static void ether_init(Object *obj)
{
    Sun386iEtherState *s = SUN386I_ETHER(obj);

    s->chip = I82586(object_new(TYPE_I82586));
    object_property_add_child(obj, "i82586", OBJECT(s->chip));
    object_unref(OBJECT(s->chip));
    object_property_add_alias(obj, "mac", OBJECT(s->chip), "mac");
    object_property_add_alias(obj, "netdev", OBJECT(s->chip), "netdev");
}

static void ether_realize(DeviceState *dev, Error **errp)
{
    Sun386iEtherState *s = SUN386I_ETHER(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->regs, OBJECT(dev), &ether_ops, s,
                          "sun386i-ether", 4);
    memory_region_init(&s->bus, OBJECT(dev), "sun386i-ether.bus", 16 * MiB);
    memory_region_init_alias(&s->window, OBJECT(dev), "sun386i-ether.window",
                             get_system_memory(), 0, 16 * MiB);
    memory_region_add_subregion(&s->bus, 0, &s->window);
    address_space_init(&s->as, &s->bus, "sun386i-ether");
    sysbus_init_mmio(sbd, &s->regs);
    sysbus_init_irq(sbd, &s->irq);

    s->chip->as = &s->as;
    qdev_prop_set_uint32(DEVICE(s->chip), "addr-mask", 0xffffff);
    if (!qdev_realize(DEVICE(s->chip), NULL, errp)) {
        return;
    }
    qdev_connect_gpio_out(DEVICE(s->chip), 0,
                          qemu_allocate_irq(ether_chip_irq, s, 0));
}

static bool ether_post_load(void *opaque, int version_id, Error **errp)
{
    Sun386iEtherState *s = opaque;

    memory_region_set_alias_offset(&s->window,
        (hwaddr)(s->ctrl & ETH_HIGH_ADDR) << 24);
    return true;
}

static const VMStateDescription vmstate_ether = {
    .name = TYPE_SUN386I_ETHER,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = ether_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, Sun386iEtherState),
        VMSTATE_BOOL(level, Sun386iEtherState),
        VMSTATE_END_OF_LIST()
    }
};

static void ether_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ether_realize;
    device_class_set_legacy_reset(dc, ether_reset);
    dc->vmsd = &vmstate_ether;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

/* ---- the machine ---- */

static const uint8_t no_nic_mac[6] = { 0x08, 0x00, 0x20, 0x38, 0x60, 0x01 };

static void nvram_checksum(Sun386iMachineState *m)
{
    NvramClass *k = NVRAM_GET_CLASS(m->nvram);
    uint8_t sum = 1;

    for (int i = EE_CHECKED; i < EE_CHECKED_END; i++) {
        sum += k->read(m->nvram, i);
    }
    for (int i = 0; i < 3; i++) {
        k->write(m->nvram, EE_CHECKSUM + i, sum);
    }
}

/* What the NVRAM of a 386i/150 holds, when it has no contents yet */
static void sun386i_nvram_defaults(Sun386iMachineState *m)
{
    static const struct {
        uint16_t addr;
        uint8_t val;
    } defaults[] = {
        { EE_SCRSIZE, 0x00 },                   /* 1152 x 900 */
        { EE_WATCHDOG, 0x12 },                  /* like power-on */
        { EE_DEFBOOT, 0x00 },                   /* look for a disk */
        { EE_BOOTDEV, ' ' }, { EE_BOOTDEV + 1, ' ' },
        { EE_DIAGDEV, 's' }, { EE_DIAGDEV + 1, 'd' }, { EE_DIAGDEV + 3, 2 },
        { EE_TEST, 0x55 }, { EE_TEST + 1, 0xaa },
        { EE_CONFIG, 1 },                       /* a processor */
        { EE_CONFIG + 3, 1 },                   /* a diskette drive */
        { EE_CONFIG + 4, 0x80 },                /* the display's type */
        { EE_BOARD, 0x10 },
        { EE_ARTWORK, ARTWORK_FDCHG },
        { EE_PROMMODE, 7 },                     /* normal, not diagnostic */
        { EE_MSGLEVEL, 2 },                     /* tell all */
    };
    NvramClass *k = NVRAM_GET_CLASS(m->nvram);
    uint8_t console = m->mono ? CONSOLE_MONO : CONSOLE_COLOR;
    int mb = MACHINE(m)->ram_size / MiB;
    uint8_t sum = 1;

    if (m->console) {
        if (!strcmp(m->console, "ttya")) {
            console = CONSOLE_TTYA;
        } else if (!strcmp(m->console, "ttyb")) {
            console = CONSOLE_TTYB;
        }
    }
    if (!m48t59_nvram_restored(m->nvram)) {
        for (int i = 0; i < ARRAY_SIZE(defaults); i++) {
            k->write(m->nvram, defaults[i].addr, defaults[i].val);
        }
        k->write(m->nvram, EE_MEMSIZE, mb);
        k->write(m->nvram, EE_MEMTEST, mb);
        k->write(m->nvram, EE_CONFIG + 1, mb);
        for (int i = 0; i < 7; i++) {
            sum += k->read(m->nvram, EE_CONFIG + i);
        }
        k->write(m->nvram, EE_CONFIG + 7, sum);
    } else if (!m->console) {
        return;
    }
    k->write(m->nvram, EE_CONSOLE, console);
    nvram_checksum(m);
}

static void sun386i_make_idprom(Sun386iMachineState *m, const uint8_t *mac)
{
    uint8_t *p = memory_region_get_ram_ptr(&m->idprom);
    uint8_t x = 0;

    p[0] = 1;                           /* format */
    p[1] = MACHINE_ID;
    memcpy(p + 2, mac, 6);
    stl_le_p(p + 8, 0x23456789);        /* when it was made: Oct 1988 */
    memcpy(p + 12, mac + 3, 3);         /* the serial number */
    for (int i = 0; i < 15; i++) {
        x ^= p[i];
    }
    p[15] = x;
}

static void sun386i_reset(MachineState *ms, ResetType type)
{
    Sun386iMachineState *m = SUN386I_MACHINE(ms);
    CPUState *cs;

    if (type != RESET_TYPE_SNAPSHOT_LOAD) {
        m->scr = 0;
        m->diagreg[0] = m->diagreg[1] = 0;
        memset(m->slotreg, 0, sizeof(m->slotreg));
    }
    qemu_devices_reset(type);
    CPU_FOREACH(cs) {
        x86_cpu_after_reset(X86_CPU(cs));
    }
}

static int sun386i_intack(CPUState *cs)
{
    return i82380_intack(SUN386I_MACHINE(qdev_get_machine())->chip);
}

static const VMStateDescription vmstate_sun386i = {
    .name = "sun386i",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(scr, Sun386iMachineState),
        VMSTATE_UINT16_ARRAY(diagreg, Sun386iMachineState, 2),
        VMSTATE_UINT8_2DARRAY(slotreg, Sun386iMachineState, SLOTS,
                              SLOT_REGS / 4),
        VMSTATE_UINT32(scc_irq, Sun386iMachineState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun386i_scc(Sun386iMachineState *m, hwaddr base, bool keyboard)
{
    DeviceState *dev = qdev_new(TYPE_ESCC);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint32(dev, "frequency", 4915200);
    qdev_prop_set_uint32(dev, "it_shift", 2);
    qdev_prop_set_bit(dev, "modem-lines", true);
    if (keyboard) {
        qdev_prop_set_uint32(dev, "chnBtype", escc_mouse);
        qdev_prop_set_uint32(dev, "chnAtype", escc_kbd);
        /* a Type 4 keyboard, US layout: SunOS has no tables for a Type 5 */
        qdev_prop_set_string(dev, "chnA-sunkbd-layout", "0");
        /* the driver waits for carrier on these two as well */
        ESCC(dev)->chn[0].lines_on = ESCC(dev)->chn[1].lines_on = true;
    } else {
        qdev_prop_set_uint32(dev, "chnBtype", escc_serial);
        qdev_prop_set_uint32(dev, "chnAtype", escc_serial);
        qdev_prop_set_chr(dev, "chrA", serial_hd(0));
        qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    }
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, base);
    for (int i = 0; i < 2; i++) {
        sysbus_connect_irq(sbd, i,
                           qemu_allocate_irq(scc_set_irq, m, i + 2 * keyboard));
    }
}

static void sun386i_atbus(Sun386iMachineState *m)
{
    qemu_irq *irqs = g_new0(qemu_irq, ISA_NUM_IRQS);
    DriveInfo *fd[2];
    ISADevice *fdc;
    ISABus *bus;

    memory_region_init(&m->atmem, OBJECT(m), "sun386i.atmem", 256 * MiB);
    memory_region_init_io(&m->atopen, OBJECT(m), &open_ops, m,
                          "sun386i.atbus", 256 * MiB);
    memory_region_add_subregion_overlap(&m->atmem, 0, &m->atopen, -1);
    memory_region_add_subregion(get_system_memory(), ATMEM_BASE, &m->atmem);

    bus = isa_bus_new(NULL, &m->atmem, get_system_io(), &error_abort);
    for (int i = 0; i < ISA_NUM_IRQS; i++) {
        irqs[i] = qdev_get_gpio_in(DEVICE(m->chip), IRQ_AT(i));
    }
    isa_bus_register_input_irqs(bus, irqs);
    isa_bus_dma(bus, ISADMA(m->chip), ISADMA(m->chip));

    fdc = isa_new("isa-fdc");
    /* after a diskette change SunOS seeks twice and senses only the second */
    qdev_prop_set_bit(DEVICE(fdc), "cmd-drops-irq", true);
    isa_realize_and_unref(fdc, bus, &error_fatal);
    fd[0] = drive_get(IF_FLOPPY, 0, 0);
    fd[1] = drive_get(IF_FLOPPY, 0, 1);
    isa_fdc_init_drives(fdc, fd);
    parallel_hds_isa_init(bus, 1);
}

static void sun386i_init(MachineState *machine)
{
    Sun386iMachineState *m = SUN386I_MACHINE(machine);
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    g_autofree char *prom = NULL;
    SysBusDevice *sbd;
    DeviceState *dev, *ether;
    DriveInfo *dinfo;

    if (machine->ram_size < 4 * MiB || machine->ram_size > 64 * MiB ||
        machine->ram_size % MiB) {
        error_report("sun386i: the memory must be 4 MB to 64 MB");
        exit(1);
    }
    if (m->console && strcmp(m->console, "screen") &&
        strcmp(m->console, "ttya") && strcmp(m->console, "ttyb")) {
        error_report("sun386i: the console is screen, ttya or ttyb");
        exit(1);
    }
    x86ms->above_4g_mem_size = 0;
    x86ms->below_4g_mem_size = machine->ram_size;
    x86_cpus_init(x86ms, CPU_VERSION_LATEST);
    X86_CPU(first_cpu)->env.sunos_idle = m->sunos_idle;
    x86_cpu_set_intack(sun386i_intack);

    memory_region_init_io(&m->bus, OBJECT(m), &bus_ops, m, "sun386i.timeout",
                          4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, &m->bus, -10);
    memory_region_add_subregion(sysmem, 0, machine->ram);

    dev = qdev_new(TYPE_I82380);
    m->chip = I82380(dev);
    /* 20 MHz and an 8-bit EPROM: Sun's PROM calls that a 386i/150 */
    qdev_prop_set_uint32(dev, "poll-ns", 15000);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, x86_allocate_cpu_irq());

    dev = qdev_new("sun386i-fb");
    sbd = SYS_BUS_DEVICE(dev);
    qdev_prop_set_uint32(dev, "depth", m->mono ? 1 : 8);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FB_REGS_BASE);
    sysbus_mmio_map(sbd, 1, m->mono ? MONO_BASE : COLOR_BASE);
    memory_region_init_io(&m->fbid, OBJECT(m), &fbid_ops, m, "sun386i.fbid",
                          SLOT_SIZE);
    memory_region_add_subregion(sysmem, SLOT_BASE(3), &m->fbid);

    sun386i_scc(m, SCC_BASE, false);
    sun386i_scc(m, KBD_SCC_BASE, true);

    dev = qdev_new(TYPE_WD33C93);
    m->wd = WD33C93(dev);
    wd33c93_set_dma(m->wd, scsi_dma, m);
    /*
     * DMA to main memory needs no disc's pace.  /boot polls for the end of a
     * command, and the pace's timer then gets the BQL only now and then.
     */
    qdev_prop_set_uint64(dev, "dma-burst-ns", 0);
    qdev_prop_set_uint64(dev, "disconnect-ns", 0);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in(DEVICE(m->chip), IRQ_SCSI));
    i82380_dma_set_kick(m->chip, DMA_SCSI, scsi_dma_kick, m->wd);
    memory_region_init_io(&m->scsi, OBJECT(m), &scsi_ops, m, "sun386i.scsi",
                          8);
    memory_region_add_subregion(sysmem, SCSI_BASE, &m->scsi);
    scsi_bus_legacy_handle_cmdline(&m->wd->bus);

    /* it is on the main board, also with no network */
    ether = qemu_create_nic_device(TYPE_SUN386I_ETHER, true, "ie");
    if (!ether) {
        ether = qdev_new(TYPE_SUN386I_ETHER);
        qdev_prop_set_macaddr(ether, "mac", no_nic_mac);
    }
    sbd = SYS_BUS_DEVICE(ether);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, ETHER_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(DEVICE(m->chip), IRQ_ETHER));

    sun386i_atbus(m);

    /* one memory board; the other slots do not answer */
    memory_region_init_io(&m->slot[0], OBJECT(m), &slot_ops, m->slotreg[0],
                          "sun386i.slot", SLOT_REGS);
    memory_region_add_subregion(sysmem, SLOT_BASE(0), &m->slot[0]);

    memory_region_init_io(&m->sysctrl, OBJECT(m), &sysctrl_ops, m,
                          "sun386i.sysctrl", 4);
    memory_region_add_subregion(sysmem, SYSCTRL_BASE, &m->sysctrl);
    memory_region_init_io(&m->diag, OBJECT(m), &diag_ops, m, "sun386i.diag",
                          DIAGB_BASE - DIAGA_BASE + 4);
    memory_region_add_subregion(sysmem, DIAGA_BASE, &m->diag);

    dev = qdev_new("sysbus-m48t02");
    qdev_prop_set_int32(dev, "base-year", 1900);
    qdev_prop_set_bit(dev, "year-overflow", true);
    dinfo = drive_get(IF_MTD, 0, 0);
    if (dinfo) {
        qdev_prop_set_drive(dev, "drive", blk_by_legacy_dinfo(dinfo));
    }
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, NVRAM_BASE);
    /* the PROM also reads it 2 KB higher, where the chip answers again */
    memory_region_init_alias(&m->nvram2, OBJECT(m), "sun386i.nvram2",
                             sysbus_mmio_get_region(sbd, 0), 0, 2 * KiB);
    memory_region_add_subregion(sysmem, NVRAM_BASE + 2 * KiB, &m->nvram2);
    m->nvram = NVRAM(dev);
    sun386i_nvram_defaults(m);

    memory_region_init_rom(&m->idprom, NULL, "sun386i.idprom", 4 * KiB,
                           &error_fatal);
    memory_region_add_subregion(sysmem, IDPROM_BASE, &m->idprom);
    sun386i_make_idprom(m, SUN386I_ETHER(ether)->chip->conf.macaddr.a);

    memory_region_init_rom(&m->prom, NULL, "sun386i.prom", PROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, PROM_BASE, &m->prom);
    prom = qemu_find_file(QEMU_FILE_TYPE_BIOS, machine->firmware ?: PROM_FILE);
    if (!prom || load_image_mr(prom, &m->prom) != PROM_SIZE) {
        error_report("sun386i: cannot load the boot PROM '%s' (128 KB)",
                     machine->firmware ?: PROM_FILE);
        exit(1);
    }
    if (machine->firmware) {
        memory_region_init_io(&m->eprom, OBJECT(m), &eprom_ops,
                              memory_region_get_ram_ptr(&m->prom),
                              "sun386i.eprom", PROM_SIZE);
        memory_region_enable_lockless_io(&m->eprom);
        memory_region_add_subregion_overlap(sysmem, PROM_BASE, &m->eprom, 1);
    }

    vmstate_register(NULL, 0, &vmstate_sun386i, m);
}

/* The processor is made at the start only, but by way of the plug hooks */
static void sun386i_pre_plug(const HotplugHandler *hotplug_dev,
                             DeviceState *dev, Error **errp)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_CPU)) {
        x86_cpu_pre_plug(hotplug_dev, dev, errp);
    }
}

static void sun386i_plug(const HotplugHandler *hotplug_dev, DeviceState *dev,
                         Error **errp)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_CPU)) {
        x86_cpu_plug(hotplug_dev, dev, errp);
    }
}

static const HotplugHandler *sun386i_hotplug_handler(MachineState *machine,
                                                     DeviceState *dev)
{
    return object_dynamic_cast(OBJECT(dev), TYPE_CPU) ?
           HOTPLUG_HANDLER(machine) : NULL;
}

static bool sun386i_get_mono(Object *obj, Error **errp)
{
    return SUN386I_MACHINE(obj)->mono;
}

static void sun386i_set_mono(Object *obj, bool value, Error **errp)
{
    SUN386I_MACHINE(obj)->mono = value;
}

static bool sun386i_get_sunos_idle(Object *obj, Error **errp)
{
    return SUN386I_MACHINE(obj)->sunos_idle;
}

static void sun386i_set_sunos_idle(Object *obj, bool value, Error **errp)
{
    SUN386I_MACHINE(obj)->sunos_idle = value;
}

static char *sun386i_get_console(Object *obj, Error **errp)
{
    return g_strdup(SUN386I_MACHINE(obj)->console);
}

static void sun386i_set_console(Object *obj, const char *value, Error **errp)
{
    Sun386iMachineState *m = SUN386I_MACHINE(obj);

    g_free(m->console);
    m->console = g_strdup(value);
}

static void sun386i_instance_init(Object *obj)
{
    SUN386I_MACHINE(obj)->sunos_idle = true;
}

static void sun386i_finalize(Object *obj)
{
    g_free(SUN386I_MACHINE(obj)->console);
}

static void sun386i_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        X86_CPU_TYPE_NAME("486"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(oc);

    mc->desc = "Sun386i (SunOS 4.0)";
    mc->init = sun386i_init;
    mc->reset = sun386i_reset;
    mc->max_cpus = 1;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("486");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 16 * MiB;
    mc->default_ram_id = "sun386i.ram";
    mc->block_default_type = IF_SCSI;
    mc->default_nic = TYPE_SUN386I_ETHER;
    mc->no_cdrom = 1;
    mc->get_hotplug_handler = sun386i_hotplug_handler;
    hc->pre_plug = sun386i_pre_plug;
    hc->plug = sun386i_plug;

    object_class_property_add_bool(oc, "mono", sun386i_get_mono,
                                   sun386i_set_mono);
    object_class_property_set_description(oc, "mono",
        "The monochrome frame buffer in place of the colour one");
    object_class_property_add_bool(oc, "sunos-idle", sun386i_get_sunos_idle,
                                   sun386i_set_sunos_idle);
    object_class_property_set_description(oc, "sunos-idle",
        "Halt the CPU in the idle loop of SunOS 4.0 (default on)");
    object_class_property_add_str(oc, "console", sun386i_get_console,
                                  sun386i_set_console);
    object_class_property_set_description(oc, "console",
        "Put this console in the NVRAM: screen, ttya or ttyb");
}

static const TypeInfo sun386i_types[] = {
    {
        .name = TYPE_SUN386I_ETHER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sun386iEtherState),
        .instance_init = ether_init,
        .class_init = ether_class_init,
    }, {
        .name = TYPE_SUN386I_MACHINE,
        .parent = TYPE_X86_MACHINE,
        .instance_size = sizeof(Sun386iMachineState),
        .instance_init = sun386i_instance_init,
        .instance_finalize = sun386i_finalize,
        .class_init = sun386i_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_HOTPLUG_HANDLER },
            { }
        },
    },
};

DEFINE_TYPES(sun386i_types)
