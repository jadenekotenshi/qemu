/*
 * IOC2, the I/O controller board of the OMRON LUNA-68K
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A 68000 at 10 MHz with its firmware in ROM stands between the 68030 and
 * the slow devices: it talks to the host over 128 KiB of shared RAM and two
 * mailbox bytes that interrupt the other side.  On the same board, but for
 * the host itself, are two MB89352 SCSI controllers and two HD63450 DMA
 * controllers.
 *
 * As the host sees it:
 *
 *   20280000  the shared RAM
 *   30000834  read: the IOC's byte for the host; write: the host's for the
 *             IOC, which interrupts it
 *   30000838  write: clear the interrupt from the IOC
 *   30000900  HD63450 number 0; channel 2 is for the internal SCSI
 *   30000b80  direction of its data: bit 3 set is to memory
 *   30000d00  MB89352 of the internal SCSI bus, in the odd bytes
 *   30000d20  MB89352 of the external one
 *   30001200  HD63450 number 1
 *
 * The HD63450 only makes the addresses for the internal SCSI.  The board
 * packs four bytes for each of them, so the chip's 24 bit addresses and its
 * counts are in longwords.
 *
 * As the 68000 sees it:
 *
 *   000000    128 KiB of RAM; its first 4 KiB are ROM until the RESET
 *             instruction
 *   100000    the shared RAM
 *   f86001    write: clear the interrupt from the host
 *   f87000    write: a byte for the host; f87001 read: the host's
 *   fc0000    ROM, 64 KiB
 *   fec001    the board's status: 0 is fine
 *   fef300    MB8877 floppy controller, not here
 *   fef400    SCC8530, not here
 *   fef600    Z8536: ports C, B and A, and the control port, in odd bytes
 *
 * The firmware is an endless loop over the requests of the host, which wait
 * for the interrupts that bring them.  It runs from RAM, and UniOS loads a
 * newer one than the ROM has.  A trap in that loop puts the CPU to sleep
 * until the next interrupt when there is nothing to do.
 *
 * Written from MAME's luna_68k_ioc.cpp, which is Copyright (c) Patrick
 * Mackinlay and Olivier Galibert, BSD-3-Clause, and from the firmware.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/core/irq.h"
#include "hw/dma/hd63450.h"
#include "hw/m68k/luna68k.h"
#include "hw/scsi/mb89352.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "trace.h"

#define IOC_ROM_SIZE        (64 * KiB)
#define IOC_RAM_SIZE        (128 * KiB)
#define IOC_SHARED_SIZE     (128 * KiB)

#define SCSI_DMA_CHANNEL    2
#define DIRECTION_TO_MEMORY 0x0008

#define IDLE_TRAP           0x4afc      /* illegal */
/* look for the loop at each so many interrupts of the timer, about 0.1 s */
#define IDLE_LOOK           16

/* The Z8536, as far as the firmware needs it: registers and counter 3 */
#define CIO_MICR            0x00
#define   MICR_MIE          0x80
#define   MICR_RESET        0x01
#define CIO_CT_VECTOR       0x04
#define CIO_CT3_CS          0x0c
#define   CS_IUS            0x80
#define   CS_IE             0x40
#define   CS_IP             0x20
#define   CS_TRIGGER        0x02
#define CIO_PORT_A          0x0d
#define CIO_PORT_B          0x0e
#define CIO_CT3_TC          0x1a
#define CIO_CLOCK           5000000

struct Luna68kIOCState {
    SysBusDevice parent_obj;

    CPUClusterState cluster;
    M68kCPU *cpu;
    MemoryRegion cpu_mem;
    MemoryRegion open;
    MemoryRegion ram;
    MemoryRegion rom;
    MemoryRegion rom_low;
    MemoryRegion rom_high;
    MemoryRegion shared;
    MemoryRegion shared_ioc;
    MemoryRegion mailbox_ioc;
    MemoryRegion cio_io;

    MemoryRegion regs;              /* the host's side */
    MemoryRegion mailbox_host;
    MemoryRegion direction_io;
    MemoryRegion spc_io[2];

    HD63450State dma[2];
    MB89352State spc[2];
    qemu_irq irq[LUNA_IOC_IRQS];
    QEMUBH *dma_bh;

    uint8_t m2i, i2m;
    uint8_t quiet;                  /* mailbox writes without an interrupt */
    bool m2i_irq;

    uint16_t direction;
    bool scsi_dreq;
    uint8_t pack[4];
    uint32_t packed;

    uint8_t cio[64];
    uint8_t cio_reg;
    bool cio_data;
    bool cio_irq;
    QEMUTimer *cio_timer;

    uint32_t irqs, irqs_seen;       /* interrupts that the 68000 took */
    uint32_t idle_pc;               /* where the trap is, or 0 */
    uint32_t idle_look;
};

/* -------- interrupts of the 68000 -------- */

static void ioc_update(Luna68kIOCState *s)
{
    int level = s->cio_irq ? 2 : s->m2i_irq ? 1 : 0;

    luna68k_cpu_irq(s->cpu, level);
}

/* Put a trap in the place of the first instruction of the firmware's loop */
static void ioc_find_idle(Luna68kIOCState *s)
{
    static const uint8_t loop[] = {
        0x74, 0x00,             /* 1: moveq #0,d2 */
        0x60, 0x20,             /*    bra.s 3f */
        0x70, 0x02,             /* 2: moveq #2,d0 */
        0x2e, 0x80,             /*    move.l d0,(sp) */
        0x2f, 0x02,             /*    move.l d2,-(sp) */
        0x4e, 0xb9,             /*    jsr ... */
    };
    const uint8_t *ram = memory_region_get_ram_ptr(&s->ram);
    uint32_t a;

    if ((s->idle_pc && lduw_be_p(ram + s->idle_pc) == IDLE_TRAP) ||
        ++s->idle_look % IDLE_LOOK) {
        return;
    }
    s->idle_pc = 0;
    for (a = 0; a <= IOC_RAM_SIZE - sizeof(loop); a += 2) {
        if (!memcmp(ram + a, loop, sizeof(loop))) {
            s->idle_pc = a;
            break;
        }
    }
    if (s->idle_pc) {
        address_space_stw_be(cpu_get_address_space(CPU(s->cpu), 0),
                             s->idle_pc, IDLE_TRAP, MEMTXATTRS_UNSPECIFIED,
                             NULL);
    }
}

static int ioc_iack(void *opaque, int level)
{
    Luna68kIOCState *s = opaque;

    s->irqs++;
    if (level == 2) {
        ioc_find_idle(s);
        /* counter 3 has no bits of its own in the vector */
        s->cio[CIO_CT3_CS] = (s->cio[CIO_CT3_CS] & ~CS_IP) | CS_IUS;
        s->cio_irq = false;
        ioc_update(s);
        return s->cio[CIO_CT_VECTOR];
    }
    return EXCP_INT_LEVEL_1 + level - 1;
}

/* -------- the sleep of the 68000 -------- */

static bool ioc_exception(void *opaque, CPUM68KState *env, int excp)
{
    Luna68kIOCState *s = opaque;
    CPUState *cs = env_cpu(env);

    if (excp != EXCP_ILLEGAL || !s->idle_pc || env->pc != s->idle_pc) {
        return false;
    }
    /* do the instruction that was here */
    env->dregs[2] = 0;
    env->pc += 2;
    /* a whole turn since the last interrupt: nothing is left to do */
    if (s->irqs == s->irqs_seen) {
        cs->halted = 1;
        cpu_exit(cs);
    }
    s->irqs_seen = s->irqs;
    return true;
}

/* -------- mailboxes -------- */

uint8_t luna68k_ioc_iack(Luna68kIOCState *s)
{
    qemu_irq_lower(s->irq[LUNA_IOC_IRQ_MAILBOX]);
    return 0x50 | (s->i2m & 0x0f);
}

static uint64_t ioc_mailbox_host_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    Luna68kIOCState *s = opaque;

    return addr < 4 ? luna68k_long_read(s->i2m, addr, size) : 0;
}

static void ioc_mailbox_host_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
    Luna68kIOCState *s = opaque;

    trace_luna68k_ioc_host_write(addr, val);
    if (addr < 4) {
        s->m2i = luna68k_long_write(s->m2i, addr, val, size);
        s->m2i_irq = true;
        ioc_update(s);
    } else {
        qemu_irq_lower(s->irq[LUNA_IOC_IRQ_MAILBOX]);
    }
}

static const MemoryRegionOps ioc_mailbox_host_ops = {
    .read = ioc_mailbox_host_read,
    .write = ioc_mailbox_host_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* 0 is f86001, 1000 is f87000 */
static uint64_t ioc_mailbox_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kIOCState *s = opaque;

    return addr == 0x1001 ? s->m2i : 0;
}

static void ioc_mailbox_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Luna68kIOCState *s = opaque;

    if (addr == 0x0001) {
        s->m2i_irq = false;
        ioc_update(s);
    } else if (addr == 0x1000) {
        trace_luna68k_ioc_write(val);
        s->i2m = val;
        /* the firmware clears it twice as it starts: not a message */
        if (s->quiet) {
            s->quiet--;
            return;
        }
        qemu_irq_raise(s->irq[LUNA_IOC_IRQ_MAILBOX]);
    }
}

static const MemoryRegionOps ioc_mailbox_ops = {
    .read = ioc_mailbox_read,
    .write = ioc_mailbox_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the Z8536 -------- */

static void cio_update(Luna68kIOCState *s)
{
    uint8_t cs = s->cio[CIO_CT3_CS];

    s->cio_irq = (s->cio[CIO_MICR] & MICR_MIE) &&
                 (cs & (CS_IE | CS_IP | CS_IUS)) == (CS_IE | CS_IP);
    ioc_update(s);
}

static void cio_expired(void *opaque)
{
    Luna68kIOCState *s = opaque;

    s->cio[CIO_CT3_CS] |= CS_IP;
    cio_update(s);
}

static void cio_reset(Luna68kIOCState *s)
{
    memset(s->cio, 0, sizeof(s->cio));
    timer_del(s->cio_timer);
    cio_update(s);
}

static void cio_command(Luna68kIOCState *s, uint8_t val)
{
    uint8_t *cs = &s->cio[CIO_CT3_CS];

    switch (val >> 5) {
    case 1:
        *cs &= ~(CS_IP | CS_IUS);
        break;
    case 2:
        *cs |= CS_IUS;
        break;
    case 3:
        *cs &= ~CS_IUS;
        break;
    case 4:
        *cs |= CS_IP;
        break;
    case 5:
        *cs &= ~CS_IP;
        break;
    case 6:
        *cs |= CS_IE;
        break;
    case 7:
        *cs &= ~CS_IE;
        break;
    }
    if (val & CS_TRIGGER) {
        uint32_t count = lduw_be_p(&s->cio[CIO_CT3_TC]);

        timer_mod(s->cio_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  muldiv64(count ? count : 0x10000, NANOSECONDS_PER_SECOND,
                           CIO_CLOCK));
    }
}

static uint64_t cio_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kIOCState *s = opaque;

    /* the ports have nothing on them, and read as 0 */
    if (addr != 7) {
        return 0;
    }
    s->cio_data = false;
    return s->cio_reg == CIO_PORT_A || s->cio_reg == CIO_PORT_B
           ? 0 : s->cio[s->cio_reg];
}

static void cio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Luna68kIOCState *s = opaque;

    if (addr != 7) {
        return;
    }
    if (s->cio[CIO_MICR] & MICR_RESET) {
        /* in reset only this bit can be written */
        s->cio[CIO_MICR] = val & MICR_RESET;
        s->cio_data = false;
        return;
    }
    if (!s->cio_data) {
        s->cio_reg = val & 0x3f;
        s->cio_data = true;
        return;
    }
    s->cio_data = false;
    if (s->cio_reg == CIO_CT3_CS) {
        cio_command(s, val);
    } else if (s->cio_reg == CIO_MICR && (val & MICR_RESET)) {
        cio_reset(s);
        s->cio[CIO_MICR] = MICR_RESET;
    } else {
        s->cio[s->cio_reg] = val;
    }
    cio_update(s);
}

static const MemoryRegionOps cio_ops = {
    .read = cio_read,
    .write = cio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- DMA for the internal SCSI -------- */

static bool ioc_dma_to_memory(Luna68kIOCState *s, hwaddr addr, uint32_t n)
{
    g_autofree uint8_t *buf = g_malloc(4 * n);
    uint32_t len = s->packed;

    memcpy(buf, s->pack, len);
    len += mb89352_dma_read(&s->spc[0], buf + len, 4 * n - len);
    s->packed = len % 4;
    memcpy(s->pack, buf + len - s->packed, s->packed);
    if (len < 4) {
        return false;
    }
    trace_luna68k_ioc_dma(1, addr, len & ~3);
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        buf, len & ~3);
    hd63450_done(&s->dma[0], SCSI_DMA_CHANNEL, len / 4);
    return true;
}

static bool ioc_dma_from_memory(Luna68kIOCState *s, hwaddr addr, uint32_t n)
{
    g_autofree uint8_t *buf = g_malloc(4 * n);
    uint32_t len, left;

    address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                       buf, 4 * n);
    len = mb89352_dma_write(&s->spc[0], buf, 4 * n);
    if (!len) {
        return false;
    }
    trace_luna68k_ioc_dma(0, addr, len);
    /* the board keeps what it has of the last longword */
    left = -len & 3;
    memcpy(s->pack, buf + len, left);
    s->packed = left;
    hd63450_done(&s->dma[0], SCSI_DMA_CHANNEL, DIV_ROUND_UP(len, 4));
    return true;
}

static void ioc_dma_run(void *opaque)
{
    Luna68kIOCState *s = opaque;
    bool more = true;

    while (s->scsi_dreq && more) {
        bool in = s->direction & DIRECTION_TO_MEMORY;
        uint32_t mar, n;
        bool to_memory;

        if (!in && s->packed) {
            uint32_t len = mb89352_dma_write(&s->spc[0], s->pack, s->packed);

            s->packed -= len;
            memmove(s->pack, s->pack + len, s->packed);
            more = len;
            continue;
        }
        n = hd63450_next(&s->dma[0], SCSI_DMA_CHANNEL, &mar, &to_memory);
        if (!n) {
            break;
        }
        n = MIN(n, 16 * KiB);
        more = in ? ioc_dma_to_memory(s, (hwaddr)(mar & 0xffffff) << 2, n)
                  : ioc_dma_from_memory(s, (hwaddr)(mar & 0xffffff) << 2, n);
    }
}

static void ioc_scsi_dreq(void *opaque, int n, int level)
{
    Luna68kIOCState *s = opaque;

    s->scsi_dreq = level;
    if (level) {
        qemu_bh_schedule(s->dma_bh);
    }
}

static void ioc_dma_kick(void *opaque, int channel)
{
    Luna68kIOCState *s = opaque;

    if (channel == SCSI_DMA_CHANNEL) {
        qemu_bh_schedule(s->dma_bh);
    } else {
        qemu_log_mask(LOG_UNIMP, "luna68k-ioc: DMA channel %d\n", channel);
    }
}

static uint64_t ioc_direction_read(void *opaque, hwaddr addr, unsigned size)
{
    return ((Luna68kIOCState *)opaque)->direction;
}

static void ioc_direction_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    Luna68kIOCState *s = opaque;

    s->direction = val;
    s->packed = 0;
}

static const MemoryRegionOps ioc_direction_ops = {
    .read = ioc_direction_read,
    .write = ioc_direction_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 2,
        .max_access_size = 2,
    },
};

/* -------- the device -------- */

/* The chips interrupt the host, not the 68000 */
static void ioc_chip_irq(void *opaque, int n, int level)
{
    qemu_set_irq(((Luna68kIOCState *)opaque)->irq[n], level);
}

/* The RESET instruction takes the ROM away from address 0 */
static void ioc_reset_insn(void *opaque, int n, int level)
{
    Luna68kIOCState *s = opaque;

    if (level) {
        memory_region_set_enabled(&s->rom_low, false);
    }
}

static void ioc_machine_reset(void *opaque)
{
    Luna68kIOCState *s = opaque;

    memory_region_set_enabled(&s->rom_low, true);
    luna68k_cpu_start(s->cpu, memory_region_get_ram_ptr(&s->rom));
}

static void ioc_reset_hold(Object *obj, ResetType type)
{
    Luna68kIOCState *s = LUNA68K_IOC(obj);

    s->m2i = s->i2m = 0;
    s->quiet = 2;
    s->m2i_irq = false;
    s->direction = 0;
    s->packed = 0;
    s->cio_reg = 0;
    s->cio_data = false;
    s->irqs = s->irqs_seen = 0;
    s->idle_pc = s->idle_look = 0;
    qemu_irq_lower(s->irq[LUNA_IOC_IRQ_MAILBOX]);
    cio_reset(s);
}

static bool ioc_load_rom(uint8_t *rom, Error **errp)
{
    if (!luna68k_load_rom("8145__h__3.24.ic108", rom, 32 * KiB, 0, 2, errp) ||
        !luna68k_load_rom("8145__l__3.24.ic100", rom, 32 * KiB, 1, 2, errp)) {
        return false;
    }
    return true;
}

/* A SCSI controller has the odd bytes: the host writes words to it */
static uint64_t ioc_spc_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = 0;

    if (addr & 1) {
        memory_region_dispatch_read(opaque, addr >> 1, &val, MO_8,
                                    MEMTXATTRS_UNSPECIFIED);
    }
    return val;
}

static void ioc_spc_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    if (addr & 1) {
        memory_region_dispatch_write(opaque, addr >> 1, val, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
    }
}

static const MemoryRegionOps ioc_spc_ops = {
    .read = ioc_spc_read,
    .write = ioc_spc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void ioc_realize(DeviceState *dev, Error **errp)
{
    Luna68kIOCState *s = LUNA68K_IOC(dev);
    Object *obj = OBJECT(dev);
    qemu_irq *chips = qemu_allocate_irqs(ioc_chip_irq, s, LUNA_IOC_IRQS);

    /* the 68000's side */
    memory_region_init(&s->cpu_mem, obj, "luna68k-ioc.cpu", 16 * MiB);
    luna68k_open_bus(&s->open, obj, "luna68k-ioc.open", 16 * MiB);
    memory_region_add_subregion_overlap(&s->cpu_mem, 0, &s->open, -1);
    if (!memory_region_init_ram(&s->ram, obj, "luna68k-ioc.ram",
                                IOC_RAM_SIZE, errp) ||
        !memory_region_init_ram(&s->shared, obj, "luna68k-ioc.shared",
                                IOC_SHARED_SIZE, errp) ||
        !memory_region_init_rom(&s->rom, obj, "luna68k-ioc.rom",
                                IOC_ROM_SIZE, errp) ||
        !ioc_load_rom(memory_region_get_ram_ptr(&s->rom), errp)) {
        return;
    }
    memory_region_add_subregion(&s->cpu_mem, 0, &s->ram);
    memory_region_init_alias(&s->rom_low, obj, "luna68k-ioc.rom-low",
                             &s->rom, 0, 4 * KiB);
    memory_region_add_subregion_overlap(&s->cpu_mem, 0, &s->rom_low, 1);
    memory_region_init_alias(&s->shared_ioc, obj, "luna68k-ioc.shared-ioc",
                             &s->shared, 0, IOC_SHARED_SIZE);
    memory_region_add_subregion(&s->cpu_mem, 0x100000, &s->shared_ioc);
    memory_region_init_io(&s->mailbox_ioc, obj, &ioc_mailbox_ops, s,
                          "luna68k-ioc.mailbox", 0x1002);
    memory_region_add_subregion(&s->cpu_mem, 0xf86000, &s->mailbox_ioc);
    memory_region_add_subregion(&s->cpu_mem, 0xfc0000, &s->rom);
    memory_region_init_alias(&s->rom_high, obj, "luna68k-ioc.rom-high",
                             &s->rom, 0, 0x1000);
    memory_region_add_subregion(&s->cpu_mem, 0xfe0000, &s->rom_high);
    memory_region_init_io(&s->cio_io, obj, &cio_ops, s, "luna68k-ioc.cio", 8);
    memory_region_add_subregion(&s->cpu_mem, 0xfef600, &s->cio_io);

    s->cpu = luna68k_cpu_new(obj, &s->cluster, 1,
                             M68K_CPU_TYPE_NAME("m68000"), &s->cpu_mem);
    s->cpu->iack = ioc_iack;
    s->cpu->iack_opaque = s;
    s->cpu->exc_hook = ioc_exception;
    s->cpu->exc_hook_opaque = s;
    qdev_connect_gpio_out_named(DEVICE(s->cpu), "reset-out", 0,
                                qemu_allocate_irq(ioc_reset_insn, s, 0));
    s->cio_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cio_expired, s);
    s->dma_bh = qemu_bh_new(ioc_dma_run, s);

    /* the host's side, from 30000000 on */
    memory_region_init(&s->regs, obj, "luna68k-ioc.regs", 0x2000);
    memory_region_init_io(&s->mailbox_host, obj, &ioc_mailbox_host_ops, s,
                          "luna68k-ioc.host-mailbox", 8);
    memory_region_add_subregion(&s->regs, 0x834, &s->mailbox_host);
    memory_region_init_io(&s->direction_io, obj, &ioc_direction_ops, s,
                          "luna68k-ioc.direction", 2);
    memory_region_add_subregion(&s->regs, 0xb80, &s->direction_io);
    for (int i = 0; i < 2; i++) {
        SysBusDevice *dma = SYS_BUS_DEVICE(&s->dma[i]);
        SysBusDevice *spc = SYS_BUS_DEVICE(&s->spc[i]);

        if (!sysbus_realize(dma, errp) || !sysbus_realize(spc, errp)) {
            return;
        }
        memory_region_add_subregion(&s->regs, i ? 0x1200 : 0x900,
                                    sysbus_mmio_get_region(dma, 0));
        memory_region_init_io(&s->spc_io[i], obj, &ioc_spc_ops,
                              sysbus_mmio_get_region(spc, 0),
                              "luna68k-ioc.spc", 0x20);
        memory_region_add_subregion(&s->regs, 0xd00 + 0x20 * i,
                                    &s->spc_io[i]);
        sysbus_connect_irq(spc, 0, chips[LUNA_IOC_IRQ_SCSI0 + i]);
        sysbus_connect_irq(dma, 0, chips[LUNA_IOC_IRQ_DMA0 + i]);
    }
    hd63450_set_kick(&s->dma[0], ioc_dma_kick, s);
    qdev_connect_gpio_out(DEVICE(&s->spc[0]), 0,
                          qemu_allocate_irq(ioc_scsi_dreq, s, 0));
    scsi_bus_legacy_handle_cmdline(&s->spc[0].bus);
    scsi_bus_legacy_handle_cmdline(&s->spc[1].bus);

    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->shared);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->regs);
    qemu_register_reset(ioc_machine_reset, s);
}

static void ioc_init(Object *obj)
{
    Luna68kIOCState *s = LUNA68K_IOC(obj);

    for (int i = 0; i < LUNA_IOC_IRQS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    for (int i = 0; i < 2; i++) {
        object_initialize_child(obj, "dma[*]", &s->dma[i], TYPE_HD63450);
        object_initialize_child(obj, "spc[*]", &s->spc[i], TYPE_MB89352);
    }
}

static int ioc_post_load(void *opaque, int version_id)
{
    Luna68kIOCState *s = opaque;

    return s->packed < 4 && s->cio_reg < sizeof(s->cio) ? 0 : -EINVAL;
}

static const VMStateDescription vmstate_luna68k_ioc = {
    .name = TYPE_LUNA68K_IOC,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ioc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(m2i, Luna68kIOCState),
        VMSTATE_UINT8(i2m, Luna68kIOCState),
        VMSTATE_UINT8(quiet, Luna68kIOCState),
        VMSTATE_BOOL(m2i_irq, Luna68kIOCState),
        VMSTATE_UINT16(direction, Luna68kIOCState),
        VMSTATE_BOOL(scsi_dreq, Luna68kIOCState),
        VMSTATE_UINT8_ARRAY(pack, Luna68kIOCState, 4),
        VMSTATE_UINT32(packed, Luna68kIOCState),
        VMSTATE_UINT8_ARRAY(cio, Luna68kIOCState, 64),
        VMSTATE_UINT8(cio_reg, Luna68kIOCState),
        VMSTATE_BOOL(cio_data, Luna68kIOCState),
        VMSTATE_BOOL(cio_irq, Luna68kIOCState),
        VMSTATE_TIMER_PTR(cio_timer, Luna68kIOCState),
        VMSTATE_UINT32(irqs, Luna68kIOCState),
        VMSTATE_UINT32(irqs_seen, Luna68kIOCState),
        VMSTATE_UINT32(idle_pc, Luna68kIOCState),
        VMSTATE_UINT32(idle_look, Luna68kIOCState),
        VMSTATE_END_OF_LIST()
    },
};

static void ioc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = ioc_realize;
    dc->vmsd = &vmstate_luna68k_ioc;
    dc->desc = "OMRON LUNA-68K I/O controller board";
    dc->user_creatable = false;
    rc->phases.hold = ioc_reset_hold;
}

static const TypeInfo luna68k_ioc_types[] = {
    {
        .name = TYPE_LUNA68K_IOC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Luna68kIOCState),
        .instance_init = ioc_init,
        .class_init = ioc_class_init,
    },
};

DEFINE_TYPES(luna68k_ioc_types)
