/*
 * Atari TT030
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * A 68030 with MMU and a 68882, after the Atari TT030 Hardware Reference
 * Manual and Hatari (GPLv2+), whose TT runs Atari System V. The board's
 * devices are ported from Hatari to qdev; Hatari's own CPU core is not.
 *
 *   0x00000000  ST-RAM, up to 10 MB; reads of 0-7 come from the ROM
 *   0x00e00000  TOS ROM (512 KB, in a 1 MB window)
 *   0x00fa0000  cartridge port (empty, or the EtherNEC)
 *   0x00ff8000  I/O, see atari_glue_byte() for what answers
 *   0x01000000  TT-RAM (-m)
 *   0xfe000000  VME A24 (the Riebl card, the Crazy Dots II), 0xfeff0000 VME A16
 *   0xff000000  the low 16 MB again
 *
 * What is not there gives a bus error, as TOS and Unix probe for
 * hardware that way.
 *
 * hostfs=DIR: a host folder as a GEMDOS drive (hostfs-drive, H: by default),
 * as Hatari's GEMDOS drive (atari-hostfs.c). Its stub is in the ROM window
 * at 0xeff000, past the 512 KB of TOS.
 *
 * vme-video=crazydots2: the TKR Crazy Dots II, a Tseng ET4000 with 1 MB
 * and a HiColor/TrueColor DAC on the VME bus. The card puts the ISA I/O
 * ports of the ET4000 at VME 0xbf0000 (0xfebf03c0 is port 3C0h) and its
 * ISA memory (1 MB) at 0xc00000: the VGA window at 0xfeca0000, all of the
 * memory at 0xfec00000 once CRTC 36h bit 4 is on. Drivers: NVDI's
 * XVGA*.SYS (NVDI ET4000), NetBSD's et at vme. Its screen is the first
 * display, the TT's own the second.
 *
 * vme-video-mb=2: a card with 2 MB, more than the real one has (the
 * ET4000AX addresses 1 MB), with the ET4000/W32's segment bits (port 3CBh)
 * and a 2 MB memory window: 1280x1024 and 1600x1200 in 256 colours,
 * 1024x768 in 32K. The CRTC still counts at most 2048 bytes a line, so
 * 16M colours stay at 640x480 and more memory gives no more.
 *
 * Interrupts go through the SCU: VBL (4), HBL (2) and the SCU's own
 * level 1 through its system mask, the MFPs (6), the SCC and the VME
 * cards (5) through its VME mask. Levels 5 and 6 are vectored: the CPU's
 * IACK hook asks the TT MFP first, then the ST MFP; the SCC first, then
 * the Riebl card.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/ctype.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "cpu.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/char/escc.h"
#include "hw/isa/isa.h"
#include "hw/net/atari-ethernec.h"
#include "hw/m68k/atari.h"
#include "hw/scsi/scsi.h"
#include "net/net.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/qtest.h"
#include "migration/vmstate.h"

#define TT_ROM_BASE         0x00e00000
#define TT_ROM_WINDOW       (1 * MiB)
#define TT_ROM_SIZE         (512 * KiB)
#define TT_HOSTFS_STUB      0x00eff000  /* in the ROM window, past TOS */
#define TT_CART_BASE        0x00fa0000
#define TT_CART_SIZE        (128 * KiB)
#define TT_IO_BASE          0x00ff8000
#define TT_IO_SIZE          0x8000
#define TT_TTRAM_BASE       0x01000000
#define TT_VME_BASE         0xfe000000
#define TT_CD_IO            0xbf0000    /* Crazy Dots: ISA I/O, VME A24 */
#define TT_CD_MEM           0xc00000    /* Crazy Dots: ISA memory, 1 MB */
#define TT_MIRROR_BASE      0xff000000

#define TT_HBL_NS           64000

/* SCU levels */
#define SCU_SOFT            0x02
#define SCU_HBL             0x04
#define SCU_VBL             0x10
#define SCU_SCC             0x20
#define SCU_MFP             0x40

#define TYPE_ATARI_TT_MACHINE MACHINE_TYPE_NAME("ataritt")
OBJECT_DECLARE_SIMPLE_TYPE(AtariTTState, ATARI_TT_MACHINE)

enum {
    IRQ_MFP, IRQ_TTMFP, IRQ_SCC_B, IRQ_SCC_A, IRQ_RIEBL, IRQ_VBL, IRQ_MAX
};

struct AtariTTState {
    MachineState parent_obj;

    M68kCPU *cpu;
    MemoryRegion st_space;      /* the 24-bit space, also at 0xff000000 */
    MemoryRegion st_mirror;
    MemoryRegion stram;
    MemoryRegion rom;
    MemoryRegion cart;
    MemoryRegion low8;
    MemoryRegion void4m;
    MemoryRegion glue;
    MemoryRegion scc_a, scc_b;
    MemoryRegion cd_io, cd_mem, cd_io_open, cd_mem_open;
    qemu_irq *irqs;
    QEMUTimer *hbl_timer;

    DeviceState *mfp, *ttmfp, *video, *ikbd, *rtc, *fdc, *scsi, *scc;
    DeviceState *riebl;
    DeviceState *ethernec;
    DeviceState *vme_video;
    AtariLineA cd_linea;        /* TOS's pointer on the Crazy Dots */
    QemuConsole *cd_con, *tt_con;

    /* properties */
    uint32_t stram_mb;
    char *nvram;
    char *monitor;
    char *rez;
    char *vme_video_type;
    uint32_t vme_video_mb;
    uint32_t riebl_addr;
    bool fastboot;
    bool seamless;
    bool rtc_utc;
    char *hostfs_dir;
    char *hostfs_drive;
    AtariHostFS *hostfs;

    /* glue state */
    uint8_t mmu_cfg;
    uint8_t psg_sel;
    uint8_t psg[16];
    uint8_t snd[0x40];
    uint8_t sccdma[0x20];
    uint8_t lines;              /* interrupt inputs, 1 << IRQ_x */
    /* SCU */
    uint8_t sys_mask, sys_state, sys_intr;
    uint8_t vme_mask, vme_intr;
    uint8_t gpr1, gpr2;
};

/* ---- interrupts ---- */

static uint8_t atari_vme_lines(AtariTTState *s)
{
    uint8_t v = 0;

    if (s->lines & ((1 << IRQ_MFP) | (1 << IRQ_TTMFP))) {
        v |= SCU_MFP;
    }
    if (s->lines & ((1 << IRQ_SCC_A) | (1 << IRQ_SCC_B) | (1 << IRQ_RIEBL))) {
        v |= SCU_SCC;
    }
    return v;
}

static void atari_update_ipl(AtariTTState *s)
{
    uint8_t sys = s->sys_state | ((s->sys_intr & 1) ? SCU_SOFT : 0);
    uint8_t pend = (sys & s->sys_mask & 0x9e) |
                   (atari_vme_lines(s) & s->vme_mask & 0x60);
    int ipl = pend ? 31 - clz32(pend) : 0;

    m68k_set_irq_level(s->cpu, ipl, ipl ? 24 + ipl : 0);
}

static void atari_hbl_rearm(AtariTTState *s)
{
    if ((s->sys_mask & SCU_HBL) && !(s->sys_state & SCU_HBL) &&
        !timer_pending(s->hbl_timer)) {
        timer_mod(s->hbl_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TT_HBL_NS);
    }
}

static void atari_hbl_cb(void *opaque)
{
    AtariTTState *s = opaque;

    if (s->sys_mask & SCU_HBL) {
        s->sys_state |= SCU_HBL;
        atari_update_ipl(s);
    }
}

static void atari_irq_in(void *opaque, int n, int level)
{
    AtariTTState *s = opaque;

    if (n == IRQ_VBL) {
        if (level) {
            s->sys_state |= SCU_VBL;
            atari_update_ipl(s);
        }
        return;
    }
    if (level) {
        s->lines |= 1 << n;
    } else {
        s->lines &= ~(1 << n);
    }
    atari_update_ipl(s);
}

/* the vector the SCC gives in an IACK cycle */
static int atari_scc_vector(AtariTTState *s)
{
    ESCCState *e = ESCC(s->scc);
    uint8_t wr9 = e->chn[0].wregs[9] | e->chn[1].wregs[9];
    uint8_t base = e->chn[1].wregs[2] ? e->chn[1].wregs[2] :
                   e->chn[0].wregs[2];
    uint8_t st = e->chn[0].rregs[2];

    if (wr9 & 0x02) {
        return 24 + 5;      /* no vector: autovector */
    }
    if (!(wr9 & 0x01)) {
        return base;
    }
    if (wr9 & 0x10) {
        return (base & 0x8f) | (st & 0x70);
    }
    return (base & 0xf1) | (st & 0x0e);
}

static int atari_iack(void *opaque, int level)
{
    AtariTTState *s = opaque;
    int v = -1;

    switch (level) {
    case 6:
        if (atari_mfp_irq_pending(s->ttmfp)) {
            v = atari_mfp_iack(s->ttmfp);
        }
        if (v < 0) {
            v = atari_mfp_iack(s->mfp);
        }
        if (v < 0) {
            v = 24;     /* spurious */
        }
        break;
    case 5:
        if (s->lines & ((1 << IRQ_SCC_A) | (1 << IRQ_SCC_B))) {
            v = atari_scc_vector(s);
        } else if (s->lines & (1 << IRQ_RIEBL)) {
            v = atari_riebl_vector(s->riebl);
        } else {
            v = 24;
        }
        break;
    case 4:
        s->sys_state &= ~SCU_VBL;
        v = 24 + 4;
        break;
    case 2:
        s->sys_state &= ~SCU_HBL;
        atari_hbl_rearm(s);
        v = 24 + 2;
        break;
    default:
        v = 24 + level;
        break;
    }
    atari_update_ipl(s);
    return v;
}

/* ---- the I/O glue: registers without a device, and the empty places ---- */

/* does one byte of the I/O area that no device took answer? */
static bool atari_glue_ok(hwaddr a)
{
    if (a >= 0x0900 && a < 0x0940) {
        return a < 0x0914 || a >= 0x0920;
    }
    if (a >= 0x0c00 && a < 0x0c20) {
        return true;
    }
    switch (a) {
    case 0x0000: case 0x0001:
    case 0x0800: case 0x0802:
    case 0x0c88 ... 0x0c8f:
    case 0x0e01: case 0x0e03: case 0x0e05: case 0x0e07:
    case 0x0e09: case 0x0e0b: case 0x0e0d: case 0x0e0f:
    case 0x1000: case 0x1001:
    case 0x1200: case 0x1201:
    case 0x7c08: case 0x7c0a: case 0x7c0c: case 0x7c0e:
        return true;
    }
    return false;
}

static uint8_t atari_glue_read_byte(AtariTTState *s, hwaddr a)
{
    if (a >= 0x0900 && a < 0x0940) {
        a -= 0x0900;
        switch (a) {
        case 0x09: case 0x0b: case 0x0d:
            /* the frame counter: no sound plays, so the start */
            return s->snd[a - 6];
        case 0x22: case 0x23:
            return 0;       /* microwire: shifted out at once */
        case 0x02: case 0x04: case 0x06: case 0x08: case 0x0a: case 0x0c:
        case 0x0e: case 0x10: case 0x12:
            return 0xff;
        }
        return a >= 0x26 ? 0xff : s->snd[a];
    }
    if (a >= 0x0c00 && a < 0x0c20) {
        a -= 0x0c00;
        if (a < 0x10) {
            return (a & 1) ? s->sccdma[a] : 0;
        }
        return a < 0x14 ? s->sccdma[a] : 0;
    }
    switch (a) {
    case 0x0001:
        return s->mmu_cfg;
    case 0x0800:
        return s->psg_sel < 16 ? s->psg[s->psg_sel] : 0xff;
    case 0x0c88 ... 0x0c8f:
        return 0;
    case 0x0e01:
        /* reading the mask ends the pending requests */
        s->sys_state = 0;
        atari_hbl_rearm(s);
        atari_update_ipl(s);
        return s->sys_mask;
    case 0x0e03:
        return s->sys_state | ((s->sys_intr & 1) ? SCU_SOFT : 0);
    case 0x0e05:
        return s->sys_intr;
    case 0x0e07:
        return s->vme_intr;
    case 0x0e09:
        return s->gpr1;
    case 0x0e0b:
        return s->gpr2;
    case 0x0e0d:
        return s->vme_mask;
    case 0x0e0f:
        return atari_vme_lines(s);
    case 0x1200:
        /* DIP switches: 7 on (HD floppy), the others off */
        return 0xbf;
    case 0x1201:
        return 0;
    }
    return 0xff;
}

/*
 * The sound chip's port A drives RTS (bit 3) and DTR (bit 4) of Modem 1,
 * active low, while the port is an output (mixer bit 6)
 */
static void atari_psg_modem(AtariTTState *s)
{
    bool out = s->psg[7] & 0x40;

    if (!s->mfp) {
        return;
    }
    qemu_set_irq(qdev_get_gpio_in_named(s->mfp, "modem-out", 0),
                 out && !(s->psg[14] & 0x08));
    qemu_set_irq(qdev_get_gpio_in_named(s->mfp, "modem-out", 1),
                 out && !(s->psg[14] & 0x10));
}

static void atari_glue_write_byte(AtariTTState *s, hwaddr a, uint8_t v)
{
    if (a >= 0x0900 && a < 0x0940) {
        s->snd[a - 0x0900] = v;
        return;
    }
    if (a >= 0x0c00 && a < 0x0c20) {
        s->sccdma[a - 0x0c00] = v;
        return;
    }
    switch (a) {
    case 0x0001:
        s->mmu_cfg = v;
        break;
    case 0x0800:
        s->psg_sel = v;
        break;
    case 0x0802:
        if (s->psg_sel < 16) {
            s->psg[s->psg_sel] = v;
            if (s->psg_sel == 7 || s->psg_sel == 14) {
                atari_psg_modem(s);
            }
        }
        break;
    case 0x0e01:
        s->sys_mask = v;
        s->sys_state = 0;
        atari_hbl_rearm(s);
        atari_update_ipl(s);
        break;
    case 0x0e05:
        s->sys_intr = v;
        atari_update_ipl(s);
        break;
    case 0x0e07:
        s->vme_intr = v;
        break;
    case 0x0e09:
        s->gpr1 = v;
        break;
    case 0x0e0b:
        s->gpr2 = v;
        break;
    case 0x0e0d:
        s->vme_mask = v;
        atari_update_ipl(s);
        break;
    }
}

/*
 * A word or long access is a bus error only when no byte of it answers,
 * as in Hatari.
 */
static MemTxResult atari_glue_read(void *opaque, hwaddr addr, uint64_t *data,
                                   unsigned size, MemTxAttrs attrs)
{
    AtariTTState *s = opaque;
    uint64_t v = 0;
    bool any = false;

    for (unsigned i = 0; i < size; i++) {
        any |= atari_glue_ok(addr + i);
    }
    if (any) {
        for (unsigned i = 0; i < size; i++) {
            uint8_t b = atari_glue_ok(addr + i) ?
                        atari_glue_read_byte(s, addr + i) : 0xff;

            v = (v << 8) | b;
        }
    }
    if (!any) {
        qemu_log_mask(LOG_GUEST_ERROR, "atari-tt: bus error reading 0x%"
                      HWADDR_PRIx "\n", TT_IO_BASE + addr);
        return MEMTX_DECODE_ERROR;
    }
    *data = v;
    return MEMTX_OK;
}

static MemTxResult atari_glue_write(void *opaque, hwaddr addr, uint64_t data,
                                    unsigned size, MemTxAttrs attrs)
{
    AtariTTState *s = opaque;
    bool any = false;

    for (unsigned i = 0; i < size; i++) {
        if (atari_glue_ok(addr + i)) {
            atari_glue_write_byte(s, addr + i, data >> (8 * (size - 1 - i)));
            any = true;
        }
    }
    if (!any) {
        qemu_log_mask(LOG_GUEST_ERROR, "atari-tt: bus error writing 0x%"
                      HWADDR_PRIx "\n", TT_IO_BASE + addr);
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps atari_glue_ops = {
    .read_with_attrs = atari_glue_read,
    .write_with_attrs = atari_glue_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* reads of 0-7 come from the ROM, writes give a bus error */
static MemTxResult atari_low8_read(void *opaque, hwaddr addr, uint64_t *data,
                                   unsigned size, MemTxAttrs attrs)
{
    AtariTTState *s = opaque;
    uint8_t *rom = memory_region_get_ram_ptr(&s->rom);

    *data = ldn_be_p(rom + addr, size);
    return MEMTX_OK;
}

static MemTxResult atari_low8_write(void *opaque, hwaddr addr, uint64_t data,
                                    unsigned size, MemTxAttrs attrs)
{
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps atari_low8_ops = {
    .read_with_attrs = atari_low8_read,
    .write_with_attrs = atari_low8_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .impl.unaligned = true,
};

/* below 4 MB, the space past the end of a small ST-RAM reads as 0 */
static uint64_t atari_void_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void atari_void_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
}

static const MemoryRegionOps atari_void_ops = {
    .read = atari_void_read,
    .write = atari_void_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* the Crazy Dots' ISA space where the ET4000 does not answer: all ones */
static uint64_t atari_isa_open_read(void *opaque, hwaddr addr, unsigned size)
{
    return MAKE_64BIT_MASK(0, size * 8);
}

static void atari_isa_open_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
}

static const MemoryRegionOps atari_isa_open_ops = {
    .read = atari_isa_open_read,
    .write = atari_isa_open_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ---- reset ---- */

static void atari_cpu_reset(void *opaque)
{
    AtariTTState *s = opaque;
    CPUState *cs = CPU(s->cpu);
    uint8_t *rom = memory_region_get_ram_ptr(&s->rom);

    cpu_reset(cs);
    s->cpu->env.aregs[7] = ldl_be_p(rom);
    s->cpu->env.pc = ldl_be_p(rom + 4);
    if (s->hostfs) {
        atari_hostfs_reset(s->hostfs);
    }
}

static bool atari_exc_hook(void *opaque, CPUM68KState *env, int excp)
{
    AtariTTState *s = opaque;

    return atari_hostfs_exception(s->hostfs, env, excp);
}

static void atari_glue_reset(AtariTTState *s, bool cold)
{
    s->psg_sel = 0;
    memset(s->psg, 0, sizeof(s->psg));
    atari_psg_modem(s);
    memset(s->snd, 0, sizeof(s->snd));
    memset(s->sccdma, 0, sizeof(s->sccdma));
    s->sys_mask = s->sys_state = s->sys_intr = 0;
    s->vme_mask = s->vme_intr = 0;
    if (cold) {
        s->gpr2 = 0;
        s->mmu_cfg = 0;
    }
    /* TOS 2 and 3 crash on the Mega STE and TT unless bit 0 is set */
    s->gpr1 = 0x01;
    timer_del(s->hbl_timer);
    atari_update_ipl(s);
}

/*
 * Hatari's fast boot: the system variables of a warm start, so that TOS 3
 * skips its memory test, and its wait until the machine has run 80 s.
 */
static void atari_fast_boot(AtariTTState *s)
{
    uint8_t *ram = memory_region_get_ram_ptr(&s->stram);
    uint32_t stram = s->stram_mb * MiB;
    uint64_t ttram = MACHINE(s)->ram_size;

    stl_be_p(ram + 0x420, 0x752019f3);              /* memvalid */
    stl_be_p(ram + 0x43a, 0x237698aa);              /* memval2 */
    stl_be_p(ram + 0x51a, 0x5555aaaa);              /* memval3 */
    stl_be_p(ram + 0x5a4, ttram ? TT_TTRAM_BASE + ttram : 0); /* ramtop */
    stl_be_p(ram + 0x5a8, 0x1357bd13);              /* ramvalid */
    stl_be_p(ram + 0x436, stram - 32 * KiB);        /* _memtop */
    stl_be_p(ram + 0x42e, stram);                   /* phystop */
    stl_be_p(ram + 0x4ba, 80 * 200);                /* _hz_200 */
}

static void atari_machine_reset(MachineState *machine, ResetType type)
{
    AtariTTState *s = ATARI_TT_MACHINE(machine);

    qemu_devices_reset(type);
    atari_glue_reset(s, true);
    atari_linea_reset(&s->cd_linea);
    if (s->fastboot) {
        atari_fast_boot(s);
    }
}

/* the RESET instruction resets the I/O chips, not the video or the IKBD */
static void atari_reset_insn(void *opaque, int n, int level)
{
    AtariTTState *s = opaque;
    DeviceState *devs[] = { s->mfp, s->ttmfp, s->fdc, s->scsi, s->scc,
                            s->riebl };

    if (!level) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(devs); i++) {
        if (devs[i]) {
            device_cold_reset(devs[i]);
        }
    }
    atari_glue_reset(s, false);
}

/* ---- init ---- */

/*
 * The ET4000 has no hardware cursor: GEM on the card (NVDI) draws the
 * pointer itself, and keeps TOS's Line-A variables, so lemu's mouse tools
 * take the pointer from them, as on the TT's own screen.
 */
static bool atari_crazydots_cursor(void *opaque, QemuConsole *con,
                                   QemuCursorState *cs)
{
    AtariTTState *s = opaque;

    return atari_linea_cursor(&s->cd_linea, qemu_console_get_width(con, 0),
                              qemu_console_get_height(con, 0), 0, 1, 1, cs);
}

/* the seamless mouse: GEM on the card, else on the TT's screen */
static bool atari_gem_pointer(void *opaque, QemuConsole **con,
                              QemuCursorState *cs)
{
    AtariTTState *s = opaque;
    QemuConsole *cons[] = { s->cd_con, s->tt_con };

    for (int i = 0; i < ARRAY_SIZE(cons); i++) {
        if (cons[i] && qemu_console_hw_cursor_state(cons[i], cs) &&
            cs->exact) {
            *con = cons[i];
            return true;
        }
    }
    return false;
}

/*
 * Crazy Dots II on the VME bus: an ISA bus of its own, whose I/O and memory
 * spaces are VME A24 windows. Created before the TT video, so that its
 * screen is the first console.
 */
/* the end of the Crazy Dots' memory window in VME A24 */
static uint32_t atari_cd_end(AtariTTState *s)
{
    return TT_CD_MEM + s->vme_video_mb * MiB;
}

static void atari_crazydots_init(AtariTTState *s)
{
    MemoryRegion *sysmem = get_system_memory();
    ISABus *bus;
    ISADevice *isa;

    memory_region_init(&s->cd_io, NULL, "crazydots.io", TT_CD_MEM - TT_CD_IO);
    memory_region_init_io(&s->cd_io_open, NULL, &atari_isa_open_ops, s,
                          "crazydots.io-open", TT_CD_MEM - TT_CD_IO);
    memory_region_add_subregion_overlap(&s->cd_io, 0, &s->cd_io_open, -1);
    memory_region_init(&s->cd_mem, NULL, "crazydots.mem",
                       atari_cd_end(s) - TT_CD_MEM);
    memory_region_init_io(&s->cd_mem_open, NULL, &atari_isa_open_ops, s,
                          "crazydots.mem-open", atari_cd_end(s) - TT_CD_MEM);
    memory_region_add_subregion_overlap(&s->cd_mem, 0, &s->cd_mem_open, -1);
    bus = isa_bus_new(NULL, &s->cd_mem, &s->cd_io, &error_fatal);

    isa = isa_new("et4000");
    s->vme_video = DEVICE(isa);
    qdev_prop_set_bit(DEVICE(isa), "linear", true);
    qdev_prop_set_uint32(DEVICE(isa), "vgamem_mb", s->vme_video_mb);
    qdev_prop_set_string(DEVICE(isa), "dac", "crazydots2");
    qdev_prop_set_bit(DEVICE(isa), "dac-8bit", true);
    qdev_prop_set_string(DEVICE(isa), "romfile", "");
    isa_realize_and_unref(isa, bus, &error_fatal);
    s->cd_con = qemu_console_lookup_by_device(s->vme_video, 0);
    qemu_console_set_cursor_source(s->cd_con, atari_crazydots_cursor, s);

    memory_region_add_subregion(sysmem, TT_VME_BASE + TT_CD_IO, &s->cd_io);
    memory_region_add_subregion(sysmem, TT_VME_BASE + TT_CD_MEM, &s->cd_mem);
}

static void atari_map(AtariTTState *s, DeviceState *dev, int n, hwaddr addr)
{
    memory_region_add_subregion_overlap(&s->st_space, addr,
                                        sysbus_mmio_get_region(
                                            SYS_BUS_DEVICE(dev), n), 1);
}

static DeviceState *atari_mfp_new(AtariTTState *s, uint8_t gpip_init,
                                  Chardev *chr, int irq, hwaddr addr,
                                  bool modem)
{
    DeviceState *dev = qdev_new(TYPE_ATARI_MFP);

    qdev_prop_set_uint8(dev, "gpip-init", gpip_init);
    if (chr) {
        qdev_prop_set_chr(dev, "chardev", chr);
    }
    if (modem) {
        /* Modem 1: DCD on GPIP1, CTS on GPIP2, RI on GPIP6 */
        qdev_prop_set_int32(dev, "dcd-pin", 1);
        qdev_prop_set_int32(dev, "cts-pin", 2);
        qdev_prop_set_int32(dev, "ri-pin", 6);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    qdev_connect_gpio_out_named(dev, "irq", 0, s->irqs[irq]);
    atari_map(s, dev, 0, addr);
    return dev;
}

static void atari_tt_init(MachineState *machine)
{
    AtariTTState *s = ATARI_TT_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    const char *bios = machine->firmware ?: "tos306us.img";
    g_autofree char *path = NULL;
    uint64_t stram_size = (uint64_t)s->stram_mb * MiB;
    /* rez=: TT low 7, medium 4, high 6, as the shifter mode register */
    uint8_t rez = !s->rez ? 0 : !strcmp(s->rez, "low") ? 7 :
                  !strcmp(s->rez, "mid") ? 4 : 6;
    bool mono = s->monitor ? strcmp(s->monitor, "color") != 0 :
                rez != 7 && rez != 4;
    DeviceState *dev;
    int size;

    if (rez && mono != (rez == 6)) {
        error_report("ataritt: rez=%s needs monitor=%s", s->rez,
                     rez == 6 ? "mono" : "color");
        exit(1);
    }

    if (s->stram_mb < 1 || s->stram_mb > 14) {
        error_report("ataritt: stram must be 1 to 14 (MB)");
        exit(1);
    }
    if (machine->ram_size > 2047 * MiB) {
        error_report("ataritt: at most 2047 MB of TT-RAM");
        exit(1);
    }

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    s->cpu->iack = atari_iack;
    s->cpu->iack_opaque = s;
    qemu_register_reset(atari_cpu_reset, s);
    qdev_connect_gpio_out_named(DEVICE(s->cpu), "reset-out", 0,
                                qemu_allocate_irq(atari_reset_insn, s, 0));
    s->irqs = qemu_allocate_irqs(atari_irq_in, s, IRQ_MAX);
    s->hbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, atari_hbl_cb, s);

    /* the 24-bit space, and its mirror at the top */
    memory_region_init(&s->st_space, NULL, "atari.st-space", 16 * MiB);
    memory_region_add_subregion(sysmem, 0, &s->st_space);
    memory_region_init_alias(&s->st_mirror, NULL, "atari.st-mirror",
                             &s->st_space, 0, 16 * MiB);
    memory_region_add_subregion(sysmem, TT_MIRROR_BASE, &s->st_mirror);

    memory_region_init_ram(&s->stram, NULL, "atari.stram", stram_size,
                           &error_fatal);
    memory_region_add_subregion(&s->st_space, 0, &s->stram);
    if (stram_size < 4 * MiB) {
        memory_region_init_io(&s->void4m, NULL, &atari_void_ops, s,
                              "atari.void", 4 * MiB - stram_size);
        memory_region_add_subregion(&s->st_space, stram_size, &s->void4m);
    }

    /* TT-RAM */
    memory_region_add_subregion(sysmem, TT_TTRAM_BASE, machine->ram);

    /* TOS */
    memory_region_init_rom(&s->rom, NULL, "atari.rom", TT_ROM_WINDOW,
                           &error_fatal);
    memory_region_add_subregion(&s->st_space, TT_ROM_BASE, &s->rom);
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios);
    size = path ? load_image_size(path, memory_region_get_ram_ptr(&s->rom),
                                  TT_ROM_SIZE) : -1;
    if (size != TT_ROM_SIZE && !qtest_enabled()) {
        error_report("ataritt: cannot load the TOS ROM %s (512 KB, TOS 3)",
                     bios);
        exit(1);
    }
    if (s->hostfs_dir) {
        const char *d = s->hostfs_drive ?: "H";
        int drive = qemu_toupper((unsigned char)d[0]) - 'A';

        if (d[1] && strcmp(d + 1, ":")) {
            drive = -1;
        }
        if (drive < 2 || drive > 25) {
            error_report("ataritt: hostfs-drive must be a letter from C to Z");
            exit(1);
        }
        s->hostfs = atari_hostfs_new(CPU(s->cpu), s->hostfs_dir, drive,
                                     memory_region_get_ram_ptr(&s->rom) +
                                     TT_HOSTFS_STUB - TT_ROM_BASE,
                                     TT_HOSTFS_STUB, &error_fatal);
        s->cpu->exc_hook = atari_exc_hook;
        s->cpu->exc_hook_opaque = s;
    }
    memory_region_init_io(&s->low8, NULL, &atari_low8_ops, s, "atari.low8",
                          8);
    memory_region_add_subregion_overlap(&s->st_space, 0, &s->low8, 1);
    memory_region_init_rom(&s->cart, NULL, "atari.cartridge", TT_CART_SIZE,
                           &error_fatal);
    memory_region_add_subregion(&s->st_space, TT_CART_BASE, &s->cart);

    /* I/O */
    memory_region_init_io(&s->glue, NULL, &atari_glue_ops, s, "atari.glue",
                          TT_IO_SIZE);
    memory_region_add_subregion_overlap(&s->st_space, TT_IO_BASE, &s->glue,
                                        0);

    /* ST MFP: Modem 1 on its USART. GPIP: DCD and CTS on, RI off,
     * no blitter, the ACIAs and the FDC quiet, bit 7 the monitor */
    s->mfp = atari_mfp_new(s, 0x78 | (mono ? 0 : 0x80), serial_hd(0),
                           IRQ_MFP, 0xfffa00, true);
    /* TT MFP: Serial 1 on its USART (the fourth -serial). GPIP: no disk in
     * drive A (GPIP4), SCSI DMA, RTC and 5380 quiet */
    s->ttmfp = atari_mfp_new(s, 0x7f, serial_hd(3), IRQ_TTMFP, 0xfffa80, false);

    /* video: a VME card's screen first */
    if (s->vme_video_type && !strcmp(s->vme_video_type, "crazydots2")) {
        atari_crazydots_init(s);
    }
    dev = qdev_new(TYPE_ATARI_TTVIDEO);
    s->video = dev;
    qdev_prop_set_bit(dev, "mono", mono);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    atari_map(s, dev, 0, 0xff8200);
    atari_map(s, dev, 1, 0xff8400);
    qdev_connect_gpio_out_named(dev, "vbl", 0, s->irqs[IRQ_VBL]);
    s->tt_con = qemu_console_lookup_by_device(dev, 0);

    /* keyboard and MIDI ACIAs: MFP GPIP4, active low */
    dev = qdev_new(TYPE_ATARI_IKBD);
    s->ikbd = dev;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    atari_map(s, dev, 0, 0xfffc00);
    qdev_connect_gpio_out_named(dev, "irq", 0,
                                qemu_irq_invert(qdev_get_gpio_in(s->mfp, 4)));
    if (s->seamless) {
        atari_ikbd_set_seamless(dev, atari_gem_pointer, s);
    }

    /* RTC and NVRAM: TT MFP GPIP6, active low */
    dev = qdev_new(TYPE_ATARI_RTC);
    s->rtc = dev;
    if (s->nvram) {
        qdev_prop_set_string(dev, "nvram", s->nvram);
    }
    qdev_prop_set_uint8(dev, "boot-rez", rez);
    qdev_prop_set_bit(dev, "utc", s->rtc_utc);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    atari_map(s, dev, 0, 0xff8960);
    qdev_connect_gpio_out_named(dev, "irq", 0,
                                qemu_irq_invert(qdev_get_gpio_in(s->ttmfp,
                                                                 6)));

    /* floppy and ACSI: MFP GPIP5, active low */
    dev = qdev_new(TYPE_ATARI_FDC);
    s->fdc = dev;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    atari_map(s, dev, 0, 0xff8600);
    qdev_connect_gpio_out_named(dev, "irq", 0,
                                qemu_irq_invert(qdev_get_gpio_in(s->mfp, 5)));

    /* SCSI: the 5380 on TT MFP GPIP7, its DMA on GPIP5 (active low) */
    if (object_class_by_name(TYPE_ATARI_TTSCSI)) {
        dev = qdev_new(TYPE_ATARI_TTSCSI);
        s->scsi = dev;
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        atari_map(s, dev, 0, 0xff8780);
        atari_map(s, dev, 1, 0xff8700);
        qdev_connect_gpio_out_named(dev, "irq", 0,
                                    qdev_get_gpio_in(s->ttmfp, 7));
        qdev_connect_gpio_out_named(dev, "dma-irq", 0,
                                    qemu_irq_invert(qdev_get_gpio_in(s->ttmfp,
                                                                     5)));
        scsi_bus_legacy_handle_cmdline(SCSI_BUS(qdev_get_child_bus(dev,
                                                                   "scsi.0")));
    }

    /* SCC: Serial 2 on channel A (the second -serial), Modem 2 on channel B
     * (the third). Channel A is at the lower address on the TT, channel B
     * on QEMU's ESCC */
    dev = qdev_new(TYPE_ESCC);
    s->scc = dev;
    qdev_prop_set_uint32(dev, "disabled", 0);
    qdev_prop_set_uint32(dev, "frequency", 8000000);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    /* FreeMiNT's scc.xdd times the BRG's zero count to find PCLK */
    qdev_prop_set_bit(dev, "brg-zero-count", true);
    qdev_prop_set_bit(dev, "honor-mie", true);
    qdev_prop_set_bit(dev, "bit_swap", false);
    qdev_prop_set_chr(dev, "chrA", serial_hd(1));
    qdev_prop_set_chr(dev, "chrB", serial_hd(2));
    qdev_prop_set_uint32(dev, "chnBtype", escc_serial);
    qdev_prop_set_uint32(dev, "chnAtype", escc_serial);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irqs[IRQ_SCC_B]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, s->irqs[IRQ_SCC_A]);
    memory_region_init_alias(&s->scc_a, NULL, "atari.scc-a",
                             sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0),
                             4, 4);
    memory_region_add_subregion_overlap(&s->st_space, 0xff8c80, &s->scc_a, 1);
    memory_region_init_alias(&s->scc_b, NULL, "atari.scc-b",
                             sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0),
                             0, 4);
    memory_region_add_subregion_overlap(&s->st_space, 0xff8c84, &s->scc_b, 1);

    /* EtherNEC on the cartridge port, with -nic model=atari-ethernec */
    if (object_class_by_name(TYPE_ATARI_ETHERNEC)) {
        NICInfo *nd = qemu_find_nic_info(TYPE_ATARI_ETHERNEC, false,
                                         "ethernec");

        if (nd) {
            dev = qdev_new(TYPE_ATARI_ETHERNEC);
            s->ethernec = dev;
            qdev_set_nic_properties(dev, nd);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            memory_region_add_subregion_overlap(&s->st_space, TT_CART_BASE,
                                                sysbus_mmio_get_region(
                                                    SYS_BUS_DEVICE(dev), 0),
                                                1);
        }
    }

    /* Riebl Ethernet card on the VME bus, with -nic (the default model) */
    if (object_class_by_name(TYPE_ATARI_RIEBL)) {
        NICInfo *nd = qemu_find_nic_info(TYPE_ATARI_RIEBL, true, "riebl");

        if (nd && s->vme_video && s->riebl_addr + 0x10000 > TT_CD_IO &&
            s->riebl_addr - 0x10 < atari_cd_end(s)) {
            error_report("ataritt: riebl-addr 0x%x is in the Crazy Dots II "
                         "window (0x%x-0x%x)", s->riebl_addr, TT_CD_IO,
                         atari_cd_end(s) - 1);
            exit(1);
        }
        if (nd) {
            dev = qdev_new(TYPE_ATARI_RIEBL);
            s->riebl = dev;
            qdev_set_nic_properties(dev, nd);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            /* registers at base - 16, the card's RAM at base */
            memory_region_add_subregion(sysmem,
                                        TT_VME_BASE + s->riebl_addr - 0x10,
                                        sysbus_mmio_get_region(
                                            SYS_BUS_DEVICE(dev), 0));
            qdev_connect_gpio_out_named(dev, "irq", 0, s->irqs[IRQ_RIEBL]);
        }
    }
}

/* ---- machine ---- */

static void atari_get_stram(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &ATARI_TT_MACHINE(obj)->stram_mb, errp);
}

static void atari_set_stram(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &ATARI_TT_MACHINE(obj)->stram_mb, errp);
}

static void atari_get_riebl_addr(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &ATARI_TT_MACHINE(obj)->riebl_addr, errp);
}

static void atari_set_riebl_addr(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &ATARI_TT_MACHINE(obj)->riebl_addr, errp);
}

static void atari_get_vme_video_mb(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    visit_type_uint32(v, name, &ATARI_TT_MACHINE(obj)->vme_video_mb, errp);
}

static void atari_set_vme_video_mb(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    uint32_t mb;

    if (!visit_type_uint32(v, name, &mb, errp)) {
        return;
    }
    if (mb != 1 && mb != 2) {
        error_setg(errp, "vme-video-mb must be 1 or 2");
        return;
    }
    ATARI_TT_MACHINE(obj)->vme_video_mb = mb;
}

static char *atari_get_nvram(Object *obj, Error **errp)
{
    return g_strdup(ATARI_TT_MACHINE(obj)->nvram);
}

static void atari_set_nvram(Object *obj, const char *value, Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    g_free(s->nvram);
    s->nvram = g_strdup(value);
}

static char *atari_get_monitor(Object *obj, Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    if (!s->monitor && s->rez && strcmp(s->rez, "high")) {
        return g_strdup("color");
    }
    return g_strdup(s->monitor ?: "mono");
}

static void atari_set_monitor(Object *obj, const char *value, Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    if (strcmp(value, "mono") && strcmp(value, "color")) {
        error_setg(errp, "monitor must be mono or color");
        return;
    }
    g_free(s->monitor);
    s->monitor = g_strdup(value);
}

static char *atari_get_rez(Object *obj, Error **errp)
{
    return g_strdup(ATARI_TT_MACHINE(obj)->rez ?: "");
}

static void atari_set_rez(Object *obj, const char *value, Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    if (strcmp(value, "low") && strcmp(value, "mid") && strcmp(value, "high")) {
        error_setg(errp, "rez must be low, mid or high");
        return;
    }
    g_free(s->rez);
    s->rez = g_strdup(value);
}

static char *atari_get_vme_video(Object *obj, Error **errp)
{
    return g_strdup(ATARI_TT_MACHINE(obj)->vme_video_type ?: "none");
}

static void atari_set_vme_video(Object *obj, const char *value, Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    if (strcmp(value, "none") && strcmp(value, "crazydots2")) {
        error_setg(errp, "vme-video must be none or crazydots2");
        return;
    }
    g_free(s->vme_video_type);
    s->vme_video_type = g_strdup(value);
}

static void atari_tt_instance_init(Object *obj)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    s->stram_mb = 10;
    s->riebl_addr = 0x010000;
    s->vme_video_mb = 1;
    s->fastboot = true;
    s->seamless = true;
}

static char *atari_get_hostfs(Object *obj, Error **errp)
{
    return g_strdup(ATARI_TT_MACHINE(obj)->hostfs_dir);
}

static void atari_set_hostfs(Object *obj, const char *value, Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    g_free(s->hostfs_dir);
    s->hostfs_dir = *value ? g_strdup(value) : NULL;
}

static char *atari_get_hostfs_drive(Object *obj, Error **errp)
{
    return g_strdup(ATARI_TT_MACHINE(obj)->hostfs_drive ?: "H");
}

static void atari_set_hostfs_drive(Object *obj, const char *value,
                                   Error **errp)
{
    AtariTTState *s = ATARI_TT_MACHINE(obj);

    g_free(s->hostfs_drive);
    s->hostfs_drive = g_strdup(value);
}

static bool atari_get_fastboot(Object *obj, Error **errp)
{
    return ATARI_TT_MACHINE(obj)->fastboot;
}

static void atari_set_fastboot(Object *obj, bool value, Error **errp)
{
    ATARI_TT_MACHINE(obj)->fastboot = value;
}

static bool atari_get_seamless(Object *obj, Error **errp)
{
    return ATARI_TT_MACHINE(obj)->seamless;
}

static void atari_set_seamless(Object *obj, bool value, Error **errp)
{
    ATARI_TT_MACHINE(obj)->seamless = value;
}

static bool atari_get_rtc_utc(Object *obj, Error **errp)
{
    return ATARI_TT_MACHINE(obj)->rtc_utc;
}

static void atari_set_rtc_utc(Object *obj, bool value, Error **errp)
{
    ATARI_TT_MACHINE(obj)->rtc_utc = value;
}

static void atari_tt_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Atari TT030 (68030)";
    mc->init = atari_tt_init;
    mc->reset = atari_machine_reset;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68030");
    mc->block_default_type = IF_SCSI;
    mc->no_cdrom = true;
    mc->default_ram_id = "atari.ttram";
    mc->default_ram_size = 32 * MiB;

    object_class_property_add(oc, "stram", "uint32", NULL, atari_get_stram,
                              atari_set_stram, NULL, NULL);
    object_class_property_set_description(oc, "stram",
        "ST-RAM in MB, 1 to 14 (10 on a real TT); -m is the TT-RAM");
    object_class_property_add_str(oc, "nvram", atari_get_nvram,
                                  atari_set_nvram);
    object_class_property_set_description(oc, "nvram",
        "file for the 50 bytes of NVRAM (Hatari's hatari.nvram)");
    object_class_property_add_str(oc, "monitor", atari_get_monitor,
                                  atari_set_monitor);
    object_class_property_set_description(oc, "monitor",
        "mono (the default) or color");
    object_class_property_add_str(oc, "rez", atari_get_rez, atari_set_rez);
    object_class_property_set_description(oc, "rez",
        "low, mid or high: the TT resolution to start in (TT low and medium "
        "imply monitor=color). TOS starts in TT medium or high by the "
        "monitor; this puts the choice in NVRAM bytes 14-15 for a boot "
        "program (machines/ataritt/tos/cd2check.S)");
    object_class_property_add_str(oc, "vme-video", atari_get_vme_video,
                                  atari_set_vme_video);
    object_class_property_set_description(oc, "vme-video",
        "none (the default) or crazydots2: a Tseng ET4000 VME graphics card "
        "(256 colours to 24-bit) as the first display, the TT's own screen "
        "the second");
    object_class_property_add(oc, "vme-video-mb", "uint32", NULL,
                              atari_get_vme_video_mb, atari_set_vme_video_mb,
                              NULL, NULL);
    object_class_property_set_description(oc, "vme-video-mb",
        "1 (the default, as the real card) or 2: the memory of the "
        "vme-video card; 2 MB gives 1280x1024 and 1600x1200 in 256 colours "
        "and 1024x768 in 32K (NVDI's ET4000 drivers need patches for it)");
    object_class_property_add(oc, "riebl-addr", "uint32", NULL,
                              atari_get_riebl_addr, atari_set_riebl_addr,
                              NULL, NULL);
    object_class_property_set_description(oc, "riebl-addr",
        "VME A24 address of the Riebl card's RAM (0x10000; the stock "
        "Atari System V driver wants 0xc10000)");
    object_class_property_add_bool(oc, "fastboot", atari_get_fastboot,
                                   atari_set_fastboot);
    object_class_property_set_description(oc, "fastboot",
        "start TOS as after a warm reset: no memory test and no 80 s wait "
        "(on by default, as Hatari's --fast-boot)");
    object_class_property_add_bool(oc, "rtc-utc", atari_get_rtc_utc,
                                   atari_set_rtc_utc);
    object_class_property_set_description(oc, "rtc-utc",
        "on: the clock holds UTC, for NetBSD; off (the default): the host's "
        "local time, for TOS");
    object_class_property_add_bool(oc, "seamless", atari_get_seamless,
                                   atari_set_seamless);
    object_class_property_set_description(oc, "seamless",
        "on (the default): while TOS runs GEM the mouse is absolute, so the "
        "host pointer goes in and out of the window with no grab and GEM's "
        "pointer follows it; off: the mouse is always relative (click in "
        "the window to grab it)");
    object_class_property_add_str(oc, "hostfs", atari_get_hostfs,
                                  atari_set_hostfs);
    object_class_property_set_description(oc, "hostfs",
        "a host folder to show as a GEMDOS drive (hostfs-drive), as "
        "Hatari's GEMDOS drive: files, folders and programs");
    object_class_property_add_str(oc, "hostfs-drive", atari_get_hostfs_drive,
                                  atari_set_hostfs_drive);
    object_class_property_set_description(oc, "hostfs-drive",
        "the drive letter of hostfs, C to Z (H by default)");
}

static const TypeInfo atari_tt_info = {
    .name = TYPE_ATARI_TT_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(AtariTTState),
    .instance_init = atari_tt_instance_init,
    .class_init = atari_tt_class_init,
};

static void atari_tt_register_types(void)
{
    type_register_static(&atari_tt_info);
}

type_init(atari_tt_register_types)
