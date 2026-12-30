/*
 * NeXTdimension colour graphics board
 *
 * Based on the Previous emulator's dimension folder: dimension.cpp,
 * nd_mem.cpp, nd_devs.cpp, nd_nbic.cpp, nd_rom.cpp and nd_vio.cpp
 * (GPL-2.0-or-later). The i860 is not Previous's: see i860/i860.c.
 *
 * The NeXTdimension is a NeXTbus board for the cubes: an Intel i860 at
 * 33 MHz with up to 64 MB of its own memory and 4 MB of VRAM, for a screen
 * of 1120x832 in 32-bit colour. Both processors see all of it:
 *
 *   0x08000000  memory, four banks of up to 16 MB
 *   0x0e000000  VRAM, repeating through 16 MB
 *   0x0f000000  512 bytes of dither memory, and the data path at 0x300
 *   0x0f200000  Bt463 RAMDAC
 *   0x0f400000  registers of the stepping 1 memory controller, unknown
 *   0x0f800000  memory controller: interrupts, video timing, video DMA
 *   0x0ff00000  the i860's boot ROM, 128 kB of flash, a byte in each long
 *
 * To the i860, that is at 0xf0000000, but the top four bits do not matter;
 * to the 68040, it is at the slot's number times 256 MB, and the last
 * 16 MB are also in the slot's space, with the NBIC, the NeXTbus interface
 * chip, in the last 24 bytes.
 *
 * The i860 starts from its ROM, tests the board, and waits for the 68040
 * to load a program and interrupt it. NeXTSTEP loads a small kernel with
 * the drawing part of its window server.
 *
 * The i860 runs in a thread of its own, at the board's speed by the host's
 * clock, or without a limit (clock-mhz=0). It never takes the BQL: the
 * board's registers have their own lock, and what goes to the rest of the
 * machine goes through a bottom half. While the machine is stopped, so is
 * the thread.
 *
 * Not emulated: the video input and output (its chips take what they are
 * told), JPEG, and the i860 as master of the NeXTbus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/datadir.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/display/bt463.h"
#include "hw/display/next-dimension.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "ui/console.h"
#include "i860/i860.h"
#include "trace.h"

/* the i860 looks up from its work after so many clocks, 0.2 ms at 33 MHz */
#define ND_SLICE_CLOCKS     6600
/* and does not catch up on more than this */
#define ND_MAX_LAG_NS       (10 * SCALE_MS)
/* in a loop that waits for something, it looks again after this */
#define ND_SPIN_US          100

#define ND_WIDTH            1120
#define ND_HEIGHT           832
#define ND_STRIDE           ((ND_WIDTH + 32) * 4)

#define ND_BANKS            4
#define ND_BANK_WINDOW      (16 * MiB)
#define ND_MAX_RAM          (64 * MiB)
#define ND_VRAM_SIZE        (4 * MiB)
#define ND_ROM_SIZE         (128 * KiB)
#define ND_DMEM_SIZE        512

/* Offsets in the board's space */
#define ND_BOARD_SIZE       0x10000000
#define ND_RAM              0x08000000
#define ND_RAM_END          0x0c000000
#define ND_VRAM             0x0e000000
#define ND_SLOT             0x0f000000
#define ND_DMEM             0x0f000000
#define ND_RAMDAC           0x0f200000
#define ND_CSR              0x0f400000
#define ND_MC               0x0f800000
#define ND_ROM              0x0ff00000

/* The NBIC's place in the slot's space */
#define ND_NBIC             0x00ffffe8
#define ND_NBIC_SIZE        24
#define ND_NBIC_ID          0xc0000001
#define ND_NBIC_INTR        0x80

/* The memory controller's stepping, in its ID register over the slot */
#define ND_STEP             1

/* CSR0; each interrupt bit has its mask bit one below */
#define CSR0_RESET          0x00000001
#define CSR0_CS8            0x00000002
#define CSR0_I860_INT       0x00000008
#define CSR0_BE_INT         0x00000020
#define CSR0_VBL_INT        0x00000080
#define CSR0_VBLANK         0x00000100
#define CSR0_VIOVBL_INT     0x00000400
#define CSR0_VIOBLANK       0x00000800
#define CSR0_INTS           (CSR0_I860_INT | CSR0_BE_INT | CSR0_VBL_INT | \
                             CSR0_VIOVBL_INT)
/* CSR1 */
#define CSR1_CPU_INT        0x00000001
/* VRAM timing */
#define VRAM_UNBLANK        0x00000001

/* The memory controller's registers: 0x000, 0x1000 and so on, 16 apart */
enum {
    MC_CSR0,
    MC_CSR1,
    MC_CSR2,
    MC_SID,
    MC_DMA_FIRST,
    MC_DMA_LAST = MC_DMA_FIRST + 15,
    MC_VRAM,
    MC_DRAM,
    MC_NUM_REGS
};

/* The data path's registers, 0x340 to 0x35c, and the I2C bus */
#define DP_NUM_REGS         8
#define DP_IIC_BUSY         0x80000000

/* flash commands (Intel 28F010) */
#define ROM_CMD_READ        0x00
#define ROM_CMD_ERASE       0x20
#define ROM_CMD_WRITE       0x40
#define ROM_CMD_VERIFY      0x80
#define ROM_CMD_READ_ID     0x90

struct NeXTDimensionState {
    SysBusDevice parent_obj;

    MemoryRegion board;
    MemoryRegion io;
    MemoryRegion ram;
    MemoryRegion ram_alias[ND_MAX_RAM / MiB];
    MemoryRegion vram;
    MemoryRegion vram_alias[4];
    MemoryRegion slot;
    MemoryRegion slot_alias;
    MemoryRegion nbic;
    BT463State ramdac;
    QemuConsole *con;
    qemu_irq irq;
    QEMUBH *irq_bh;
    QEMUTimer *vbl_timer;
    QEMUTimer *video_timer;

    /* configuration */
    uint8_t slot_nr;
    uint32_t ram_mb;
    uint32_t clock_mhz;     /* 0: as fast as the host can */
    char *romfile;

    uint32_t bank_size[ND_BANKS];
    uint32_t bank_offset[ND_BANKS];
    uint8_t *ram_ptr;
    uint8_t *vram_ptr;
    /* pages that the i860 has written, for the dirty bitmaps */
    uint8_t *ram_dirty;
    uint8_t *vram_dirty;
    uint8_t *vram_redraw;
    bool full_update;
    bool blank;

    /* registers, under the lock */
    QemuMutex lock;
    uint32_t mc[MC_NUM_REGS];
    uint32_t dp[DP_NUM_REGS];
    uint32_t dp_offset;
    uint32_t iic_status;
    uint8_t iic_busy;
    uint8_t dmem[ND_DMEM_SIZE];
    uint8_t *rom;
    uint8_t rom_command;
    uint32_t rom_last_addr;
    uint8_t nbic_status;
    uint8_t nbic_mask;

    /* the thread, under the lock as well */
    QemuThread thread;
    QemuCond cond;
    bool quit;
    bool pause;
    bool paused;
    bool reset_request;
    int64_t epoch;
    I860State i860;
};

/* ---- interrupts ---- */

static void nd_update_i860_irq(NeXTDimensionState *s)
{
    uint32_t csr0 = s->mc[MC_CSR0];

    i860_set_irq(&s->i860, csr0 & (csr0 << 1) & CSR0_INTS);
}

/*
 * Take the board's interrupt to the machine, with the BQL: a bottom half
 * for what the i860 does, but at once for the 68040, which must not see an
 * interrupt that it has just cleared.
 */
static void nd_update_irq(void *opaque)
{
    NeXTDimensionState *s = opaque;
    bool level;

    qemu_mutex_lock(&s->lock);
    level = s->nbic_status & s->nbic_mask & ND_NBIC_INTR;
    qemu_mutex_unlock(&s->lock);
    qemu_set_irq(s->irq, level);
}

/* ---- the i860's thread ---- */

static void nd_i860_reset_now(NeXTDimensionState *s)
{
    i860_reset(&s->i860, s->mc[MC_CSR0] & CSR0_CS8);
    s->reset_request = false;
}

/* Reset the i860, from either processor or the machine; needs the lock */
static void nd_i860_reset(NeXTDimensionState *s)
{
    s->reset_request = true;
    i860_kick(&s->i860);
    if (qemu_thread_is_self(&s->thread)) {
        return;
    }
    qemu_cond_broadcast(&s->cond);
    /* what the i860 did before the reset must not mix with what follows */
    while (s->reset_request) {
        if (s->paused) {
            nd_i860_reset_now(s);
        } else {
            qemu_cond_wait(&s->cond, &s->lock);
        }
    }
}

static void *nd_thread(void *opaque)
{
    NeXTDimensionState *s = opaque;

    qemu_mutex_lock(&s->lock);
    s->epoch = get_clock();
    while (!s->quit) {
        int clocks;
        int64_t ahead;
        bool spinning;

        i860_unkick(&s->i860);
        if (s->pause) {
            if (!s->paused) {
                s->paused = true;
                qemu_cond_broadcast(&s->cond);
            }
            qemu_cond_wait(&s->cond, &s->lock);
            s->epoch = get_clock();
            continue;
        }
        s->paused = false;
        if (s->reset_request) {
            nd_i860_reset_now(s);
            qemu_cond_broadcast(&s->cond);
        }

        qemu_mutex_unlock(&s->lock);
        clocks = i860_run(&s->i860, ND_SLICE_CLOCKS);
        spinning = s->i860.spinning;
        if (s->clock_mhz) {
            s->epoch += (int64_t)clocks * 1000 / s->clock_mhz;
            ahead = s->epoch - get_clock();
        } else {
            ahead = 0;
        }
        if (spinning) {
            g_usleep(ND_SPIN_US);
        } else if (ahead > 0) {
            g_usleep(ahead / SCALE_US + 1);
        }
        if (spinning || ahead < -ND_MAX_LAG_NS) {
            s->epoch = get_clock();
        }
        qemu_mutex_lock(&s->lock);
    }
    qemu_mutex_unlock(&s->lock);
    return NULL;
}

/* Tell the dirty bitmaps what the i860 wrote; the thread may be running */
static void nd_sync_dirty(MemoryRegion *mr, uint8_t *dirty, uint8_t *redraw)
{
    unsigned pages = memory_region_size(mr) / I860_PAGE_SIZE;

    for (unsigned i = 0; i < pages; i++) {
        bool written = qatomic_read(&dirty[i]) && qatomic_xchg(&dirty[i], 0);

        /*
         * The i860 marks a page just before it writes there, so what is on
         * the screen may be from in between: draw it once more next time.
         */
        if (written || (redraw && redraw[i])) {
            memory_region_set_dirty(mr, (hwaddr)i * I860_PAGE_SIZE,
                                    I860_PAGE_SIZE);
        }
        if (redraw) {
            redraw[i] = written;
        }
    }
}

static void nd_vm_state_change(void *opaque, bool running, RunState state)
{
    NeXTDimensionState *s = opaque;

    qemu_mutex_lock(&s->lock);
    s->pause = !running;
    if (running) {
        qemu_cond_broadcast(&s->cond);
    } else {
        i860_kick(&s->i860);
        while (!s->paused) {
            qemu_cond_wait(&s->cond, &s->lock);
        }
    }
    qemu_mutex_unlock(&s->lock);

    if (!running) {
        nd_sync_dirty(&s->ram, s->ram_dirty, NULL);
        nd_sync_dirty(&s->vram, s->vram_dirty, s->vram_redraw);
    }
}

/* ---- registers, all under the lock ---- */

static int nd_mc_index(uint32_t addr)
{
    addr &= 0x3fff;
    if (addr & 0xf) {
        return -1;
    }
    if (addr <= 0x30) {
        return MC_CSR0 + addr / 16;
    }
    if (addr >= 0x1000 && addr <= 0x10f0) {
        return MC_DMA_FIRST + (addr - 0x1000) / 16;
    }
    return addr == 0x2000 ? MC_VRAM : addr == 0x3000 ? MC_DRAM : -1;
}

static uint32_t nd_mc_read(NeXTDimensionState *s, uint32_t addr)
{
    int n = nd_mc_index(addr);

    if (n < 0) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "next-dimension: read of register %08x\n", addr);
        return 0;
    }
    trace_next_dimension_mc_read(n, s->mc[n]);
    return s->mc[n];
}

static void nd_mc_write(NeXTDimensionState *s, uint32_t addr, uint32_t val)
{
    int n = nd_mc_index(addr);

    if (n < 0) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "next-dimension: write of register %08x\n", addr);
        return;
    }
    trace_next_dimension_mc_write(n, val);
    s->mc[n] = val;
    switch (n) {
    case MC_CSR0:
        if (val & CSR0_RESET) {
            /*
             * As at power-on, the i860 starts from the ROM: NeXT's server
             * writes just this bit and waits for CS8, and for the ROM to
             * set IMASK.
             */
            s->mc[n] = CSR0_CS8;
        }
        nd_update_i860_irq(s);
        if (val & CSR0_RESET) {
            nd_i860_reset(s);
        }
        break;
    case MC_CSR1:
        s->nbic_status = val & CSR1_CPU_INT ? ND_NBIC_INTR : 0;
        qemu_bh_schedule(s->irq_bh);
        break;
    }
}

static uint32_t nd_dp_read(NeXTDimensionState *s, uint32_t addr)
{
    addr &= 0xfff;
    switch (addr) {
    case 0x300 ... 0x33f:
        return s->dp_offset;
    case 0x340 ... 0x35f:
        return s->dp[(addr - 0x340) / 4];
    case 0x360:
        /* the I2C bus takes a while for each byte */
        if (s->iic_busy) {
            s->iic_busy--;
        } else {
            s->iic_status &= ~DP_IIC_BUSY;
        }
        return s->iic_status;
    default:
        return 0;
    }
}

static void nd_dp_write(NeXTDimensionState *s, uint32_t addr, uint32_t val)
{
    addr &= 0xfff;
    switch (addr) {
    case 0x300 ... 0x33f:
        s->dp_offset = val;
        break;
    case 0x340 ... 0x35f:
        s->dp[(addr - 0x340) / 4] = val;
        break;
    case 0x360: /* a device and its first byte */
    case 0x364: /* the bytes after it */
        trace_next_dimension_iic(addr == 0x360, val);
        s->iic_status |= DP_IIC_BUSY;
        s->iic_busy = 10;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "next-dimension: write of data path %03x\n", addr);
        break;
    }
}

static uint8_t nd_rom_read(NeXTDimensionState *s, uint32_t addr)
{
    switch (s->rom_command) {
    case ROM_CMD_READ:
        return s->rom[addr];
    case ROM_CMD_READ_ID:
        return addr == 0 ? 0x89 : 0xb4;
    case ROM_CMD_ERASE | ROM_CMD_VERIFY:
        s->rom_command = ROM_CMD_READ;
        return s->rom[addr];
    case ROM_CMD_WRITE | ROM_CMD_VERIFY:
        s->rom_command = ROM_CMD_READ;
        return s->rom[s->rom_last_addr];
    default:
        return 0;
    }
}

/* The guest can program its ROM; the file keeps what it has */
static void nd_rom_write(NeXTDimensionState *s, uint32_t addr, uint8_t val)
{
    if (s->rom_command == ROM_CMD_WRITE) {
        s->rom[addr] = val;
        s->rom_last_addr = addr;
        s->rom_command = ROM_CMD_READ;
    } else if (s->rom_command == ROM_CMD_ERASE && val == ROM_CMD_ERASE) {
        memset(s->rom, 0xff, ND_ROM_SIZE);
    } else {
        s->rom_command = val;
    }
}

/* Everything in the board's space but the memory and the VRAM */
static uint32_t nd_io_read(NeXTDimensionState *s, uint32_t addr,
                           unsigned size)
{
    unsigned msb = 8 * (size - 1);
    uint32_t val = 0;

    addr &= ND_BOARD_SIZE - 1;
    qemu_mutex_lock(&s->lock);
    switch (addr >> 16) {
    case ND_DMEM >> 16:
        if ((addr & 0xfff) < ND_DMEM_SIZE) {
            val = ldn_be_p(s->dmem + (addr & (ND_DMEM_SIZE - 1)), size);
        } else {
            val = nd_dp_read(s, addr);
        }
        break;
    case ND_RAMDAC >> 16:
        val = bt463_reg_read(&s->ramdac, (addr >> 2) & 3) << msb;
        break;
    case ND_MC >> 16:
        val = size == 4 ? nd_mc_read(s, addr) : 0;
        break;
    case ND_ROM >> 16 ... 0x0fff:
        val = nd_rom_read(s, (addr >> 2) & (ND_ROM_SIZE - 1)) << msb;
        break;
    case ND_CSR >> 16:
    case ND_RAM >> 16 ... (ND_RAM_END >> 16) - 1:
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "next-dimension: read at %08x\n", addr);
        break;
    }
    qemu_mutex_unlock(&s->lock);
    return val;
}

static void nd_io_write(NeXTDimensionState *s, uint32_t addr, uint32_t val,
                        unsigned size)
{
    unsigned msb = 8 * (size - 1);

    addr &= ND_BOARD_SIZE - 1;
    qemu_mutex_lock(&s->lock);
    switch (addr >> 16) {
    case ND_DMEM >> 16:
        if ((addr & 0xfff) < ND_DMEM_SIZE) {
            stn_be_p(s->dmem + (addr & (ND_DMEM_SIZE - 1)), size, val);
        } else {
            nd_dp_write(s, addr, val);
        }
        break;
    case ND_RAMDAC >> 16:
        bt463_reg_write(&s->ramdac, (addr >> 2) & 3, val >> msb);
        break;
    case ND_MC >> 16:
        if (size == 4) {
            nd_mc_write(s, addr, val);
        }
        break;
    case ND_ROM >> 16 ... 0x0fff:
        nd_rom_write(s, (addr >> 2) & (ND_ROM_SIZE - 1), val >> msb);
        break;
    case ND_CSR >> 16:
    case ND_RAM >> 16 ... (ND_RAM_END >> 16) - 1:
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "next-dimension: write at %08x\n", addr);
        break;
    }
    qemu_mutex_unlock(&s->lock);
}

/* ---- the i860's bus ---- */

static uint8_t *nd_i860_map(void *opaque, uint32_t addr, uint8_t **dirty)
{
    NeXTDimensionState *s = opaque;
    uint32_t offset;

    addr &= ND_BOARD_SIZE - 1;
    if (addr >= ND_RAM && addr < ND_RAM_END) {
        int bank = (addr - ND_RAM) / ND_BANK_WINDOW;

        if (!s->bank_size[bank]) {
            return NULL;
        }
        offset = s->bank_offset[bank] + (addr & (s->bank_size[bank] - 1));
        *dirty = &s->ram_dirty[offset / I860_PAGE_SIZE];
        return s->ram_ptr + offset;
    }
    if (addr >= ND_VRAM && addr < ND_VRAM + 16 * MiB) {
        offset = addr & (ND_VRAM_SIZE - 1);
        *dirty = &s->vram_dirty[offset / I860_PAGE_SIZE];
        return s->vram_ptr + offset;
    }
    return NULL;
}

static uint32_t nd_i860_read(void *opaque, uint32_t addr, unsigned size)
{
    return nd_io_read(opaque, addr, size);
}

static void nd_i860_write(void *opaque, uint32_t addr, uint32_t val,
                          unsigned size)
{
    nd_io_write(opaque, addr, val, size);
}

static uint8_t nd_i860_fetch8(void *opaque, uint32_t addr)
{
    NeXTDimensionState *s = opaque;

    return s->rom[addr & (ND_ROM_SIZE - 1)];
}

static const I860BusOps nd_i860_ops = {
    .map = nd_i860_map,
    .read = nd_i860_read,
    .write = nd_i860_write,
    .fetch8 = nd_i860_fetch8,
};

/* ---- the 68040's side ---- */

static uint64_t nd_cpu_read(void *opaque, hwaddr addr, unsigned size)
{
    return nd_io_read(opaque, addr, size);
}

static void nd_cpu_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    nd_io_write(opaque, addr, val, size);
    nd_update_irq(opaque);
}

static const MemoryRegionOps nd_cpu_ops = {
    .read = nd_cpu_read,
    .write = nd_cpu_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .endianness = DEVICE_BIG_ENDIAN,
};

static MemTxResult nd_nbic_read(void *opaque, hwaddr addr, uint64_t *data,
                                unsigned size, MemTxAttrs attrs)
{
    NeXTDimensionState *s = opaque;

    switch (addr) {
    case 0x00:
        *data = s->nbic_status;
        break;
    case 0x04:
        *data = s->nbic_mask;
        break;
    case 0x08:
    case 0x0c:
    case 0x10:
    case 0x14:
        *data = extract32(ND_NBIC_ID, 24 - (addr - 8) / 4 * 8, 8);
        break;
    default:
        *data = 0;
        break;
    }
    return MEMTX_OK;
}

static MemTxResult nd_nbic_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size, MemTxAttrs attrs)
{
    NeXTDimensionState *s = opaque;

    if (addr < 4 || addr > 7) {
        return MEMTX_DECODE_ERROR;
    }
    if (addr == 4) {
        qemu_mutex_lock(&s->lock);
        s->nbic_mask = val;
        qemu_mutex_unlock(&s->lock);
        nd_update_irq(s);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps nd_nbic_ops = {
    .read_with_attrs = nd_nbic_read,
    .write_with_attrs = nd_nbic_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* ---- video ---- */

/* 68 Hz for the screen and 60 Hz for the video, half of it blanking */
static void nd_vbl(void *opaque)
{
    NeXTDimensionState *s = opaque;

    qemu_mutex_lock(&s->lock);
    s->mc[MC_CSR0] ^= CSR0_VBLANK;
    if (s->mc[MC_CSR0] & CSR0_VBLANK) {
        s->mc[MC_CSR0] |= CSR0_VBL_INT;
    }
    nd_update_i860_irq(s);
    qemu_mutex_unlock(&s->lock);
    timer_mod(s->vbl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              NANOSECONDS_PER_SECOND / 136);
}

static void nd_video_vbl(void *opaque)
{
    NeXTDimensionState *s = opaque;

    qemu_mutex_lock(&s->lock);
    s->mc[MC_CSR0] ^= CSR0_VIOBLANK;
    if (s->mc[MC_CSR0] & CSR0_VIOBLANK) {
        s->mc[MC_CSR0] |= CSR0_VIOVBL_INT;
    }
    nd_update_i860_irq(s);
    qemu_mutex_unlock(&s->lock);
    timer_mod(s->video_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              NANOSECONDS_PER_SECOND / 120);
}

static bool nd_gfx_update(void *opaque)
{
    NeXTDimensionState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    g_autofree DirtyBitmapSnapshot *snap = NULL;
    bool blank = !(qatomic_read(&s->mc[MC_VRAM]) & VRAM_UNBLANK);
    int first = -1, last = -1;

    nd_sync_dirty(&s->vram, s->vram_dirty, s->vram_redraw);
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0,
                                                  ND_STRIDE * ND_HEIGHT,
                                                  DIRTY_MEMORY_VGA);
    if (blank != s->blank) {
        s->blank = blank;
        s->full_update = true;
    }
    for (int y = 0; y < ND_HEIGHT; y++) {
        const uint8_t *src = s->vram_ptr + y * ND_STRIDE;
        uint32_t *dst = surface_data(surface) + y * surface_stride(surface);

        if (!s->full_update &&
            (blank ||
             !memory_region_snapshot_get_dirty(&s->vram, snap, y * ND_STRIDE,
                                               ND_WIDTH * 4))) {
            continue;
        }
        if (blank) {
            memset(dst, 0, ND_WIDTH * 4);
        } else {
            /* red, green, blue, and alpha that is not shown */
            for (int x = 0; x < ND_WIDTH; x++) {
                dst[x] = (uint32_t)ldl_be_p(src + x * 4) >> 8;
            }
        }
        first = first < 0 ? y : first;
        last = y;
    }
    s->full_update = false;
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, ND_WIDTH, last - first + 1);
    }
    return true;
}

static void nd_gfx_invalidate(void *opaque)
{
    NeXTDimensionState *s = opaque;

    s->full_update = true;
}

static const GraphicHwOps nd_gfx_ops = {
    .invalidate = nd_gfx_invalidate,
    .gfx_update = nd_gfx_update,
};

/* ---- device ---- */

static void nd_reset_hold(Object *obj, ResetType type)
{
    NeXTDimensionState *s = NEXT_DIMENSION(obj);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    qemu_mutex_lock(&s->lock);
    memset(s->mc, 0, sizeof(s->mc));
    s->mc[MC_CSR0] = CSR0_CS8;
    s->mc[MC_SID] = s->slot_nr | (ND_STEP << 4);
    memset(s->dp, 0, sizeof(s->dp));
    s->dp[4] = 0xc;
    s->dp[5] = 0xc;
    s->dp[6] = 0xd;
    s->dp[7] = 0xd;
    s->dp_offset = 0;
    s->iic_status = 0;
    s->iic_busy = 0;
    s->rom_command = ROM_CMD_READ;
    s->rom_last_addr = 0;
    s->nbic_status = 0;
    s->nbic_mask = 0;
    nd_update_i860_irq(s);
    /* the NeXT's ROM looks for what the i860's has left in the memory */
    memset(s->ram_ptr, 0, 4 * KiB);
    qatomic_set(&s->ram_dirty[0], 1);
    nd_i860_reset(s);
    qemu_mutex_unlock(&s->lock);

    timer_mod(s->vbl_timer, now + NANOSECONDS_PER_SECOND / 136);
    timer_mod(s->video_timer, now + NANOSECONDS_PER_SECOND / 120);
}

static void nd_reset_exit(Object *obj, ResetType type)
{
    NeXTDimensionState *s = NEXT_DIMENSION(obj);

    qemu_set_irq(s->irq, 0);
}

static bool nd_load_rom(NeXTDimensionState *s, Error **errp)
{
    ERRP_GUARD();
    const char *name = s->romfile ?: "ND_step1_v43.BIN";
    g_autofree char *path = NULL;
    g_autofree char *image = NULL;
    gsize size = 0;

    s->rom = g_malloc0(ND_ROM_SIZE);
    /* none at all, for tests that program it */
    if (!*name) {
        return true;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    if (!path || !g_file_get_contents(path, &image, &size, NULL)) {
        error_setg(errp, "Cannot load the NeXTdimension ROM '%s'", name);
        error_append_hint(errp, "Give its 128 kB image with "
                          "-global next-dimension.romfile=FILE.\n");
        return false;
    }
    if (size != ND_ROM_SIZE) {
        error_setg(errp, "The NeXTdimension ROM '%s' is not 128 kB", name);
        return false;
    }
    memcpy(s->rom, image, size);
    return true;
}

/* The memory: up to 16 MB in banks of 4 MB, more in banks of 16 MB */
static bool nd_init_ram(NeXTDimensionState *s, Error **errp)
{
    uint32_t bank = s->ram_mb <= 16 ? 4 : 16;
    uint32_t offset = 0;
    int n = 0;

    if (s->ram_mb == 0 || s->ram_mb > 64 || s->ram_mb % bank) {
        error_setg(errp, "The NeXTdimension's memory can be 4, 8, 12, 16, "
                   "32, 48 or 64 MB");
        return false;
    }
    if (!memory_region_init_ram(&s->ram, OBJECT(s), "next-dimension.ram",
                                s->ram_mb * MiB, errp)) {
        return false;
    }
    s->ram_ptr = memory_region_get_ram_ptr(&s->ram);
    s->ram_dirty = g_malloc0(s->ram_mb * MiB / I860_PAGE_SIZE);
    for (int i = 0; i < ND_BANKS && offset < s->ram_mb * MiB; i++) {
        s->bank_size[i] = bank * MiB;
        s->bank_offset[i] = offset;
        /* a bank repeats through its 16 MB */
        for (uint32_t a = 0; a < ND_BANK_WINDOW; a += s->bank_size[i]) {
            memory_region_init_alias(&s->ram_alias[n], OBJECT(s),
                                     "next-dimension.ram-bank", &s->ram,
                                     offset, s->bank_size[i]);
            memory_region_add_subregion(&s->board,
                                        ND_RAM + i * ND_BANK_WINDOW + a,
                                        &s->ram_alias[n++]);
        }
        offset += s->bank_size[i];
    }
    return true;
}

static void nd_realize(DeviceState *dev, Error **errp)
{
    NeXTDimensionState *s = NEXT_DIMENSION(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (s->slot_nr != 2 && s->slot_nr != 4 && s->slot_nr != 6) {
        error_setg(errp, "The NeXTdimension can be in slot 2, 4 or 6");
        return;
    }
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->ramdac), errp) ||
        !nd_load_rom(s, errp)) {
        return;
    }

    memory_region_init(&s->board, OBJECT(s), "next-dimension.board",
                       ND_BOARD_SIZE);
    memory_region_init_io(&s->io, OBJECT(s), &nd_cpu_ops, s,
                          "next-dimension.io", ND_BOARD_SIZE);
    memory_region_add_subregion_overlap(&s->board, 0, &s->io, -1);
    if (!nd_init_ram(s, errp) ||
        !memory_region_init_ram(&s->vram, OBJECT(s), "next-dimension.vram",
                                ND_VRAM_SIZE, errp)) {
        return;
    }
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);
    s->vram_dirty = g_malloc0(ND_VRAM_SIZE / I860_PAGE_SIZE);
    s->vram_redraw = g_malloc0(ND_VRAM_SIZE / I860_PAGE_SIZE);
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    for (int i = 0; i < ARRAY_SIZE(s->vram_alias); i++) {
        memory_region_init_alias(&s->vram_alias[i], OBJECT(s),
                                 "next-dimension.vram-alias", &s->vram, 0,
                                 ND_VRAM_SIZE);
        memory_region_add_subregion(&s->board, ND_VRAM + i * ND_VRAM_SIZE,
                                    &s->vram_alias[i]);
    }
    sysbus_init_mmio(sbd, &s->board);

    memory_region_init(&s->slot, OBJECT(s), "next-dimension.slot", 16 * MiB);
    memory_region_init_alias(&s->slot_alias, OBJECT(s),
                             "next-dimension.slot-io", &s->io, ND_SLOT,
                             16 * MiB);
    memory_region_add_subregion(&s->slot, 0, &s->slot_alias);
    memory_region_init_io(&s->nbic, OBJECT(s), &nd_nbic_ops, s,
                          "next-dimension.nbic", ND_NBIC_SIZE);
    memory_region_add_subregion_overlap(&s->slot, ND_NBIC, &s->nbic, 1);
    sysbus_init_mmio(sbd, &s->slot);
    sysbus_init_irq(sbd, &s->irq);

    s->irq_bh = qemu_bh_new_guarded(nd_update_irq, s,
                                    &dev->mem_reentrancy_guard);
    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, nd_vbl, s);
    s->video_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, nd_video_vbl, s);

    s->full_update = true;
    s->con = qemu_graphic_console_create(dev, 0, &nd_gfx_ops, s);
    qemu_console_resize(s->con, ND_WIDTH, ND_HEIGHT);

    qemu_mutex_init(&s->lock);
    qemu_cond_init(&s->cond);
    i860_init(&s->i860, &nd_i860_ops, s);
    s->pause = true;
    qemu_thread_create(&s->thread, "i860", nd_thread, s,
                       QEMU_THREAD_JOINABLE);
    qdev_add_vm_change_state_handler(dev, nd_vm_state_change, NULL, s);
}

static void nd_init(Object *obj)
{
    NeXTDimensionState *s = NEXT_DIMENSION(obj);

    object_initialize_child(obj, "ramdac", &s->ramdac, TYPE_BT463);
}

static int nd_post_load(void *opaque, int version_id)
{
    NeXTDimensionState *s = opaque;

    /* the thread is stopped: the machine is */
    i860_post_load(&s->i860);
    nd_update_i860_irq(s);
    s->full_update = true;
    return 0;
}

static const VMStateDescription vmstate_i860_stage = {
    .name = "i860-stage",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(val, I860Stage),
        VMSTATE_UINT8(prec, I860Stage),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_i860 = {
    .name = "i860",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(r, I860State, 32),
        VMSTATE_UINT32_ARRAY(f, I860State, 32),
        VMSTATE_UINT32_ARRAY(cr, I860State, I860_NUM_CR),
        VMSTATE_UINT32(pc, I860State),
        VMSTATE_UINT32(cs8_line, I860State),
        VMSTATE_UINT64(kr, I860State),
        VMSTATE_UINT64(ki, I860State),
        VMSTATE_UINT64(t, I860State),
        VMSTATE_UINT64(merge, I860State),
        VMSTATE_STRUCT_ARRAY(a, I860State, 3, 1, vmstate_i860_stage,
                             I860Stage),
        VMSTATE_STRUCT_ARRAY(m, I860State, 3, 1, vmstate_i860_stage,
                             I860Stage),
        VMSTATE_STRUCT_ARRAY(l, I860State, 3, 1, vmstate_i860_stage,
                             I860Stage),
        VMSTATE_STRUCT(g, I860State, 1, vmstate_i860_stage, I860Stage),
        VMSTATE_BOOL(dim, I860State),
        VMSTATE_BOOL(ds, I860State),
        VMSTATE_BOOL(delay, I860State),
        VMSTATE_UINT32(delay_target, I860State),
        VMSTATE_BOOL(delay_bla, I860State),
        VMSTATE_BOOL(delay_lcc, I860State),
        VMSTATE_BOOL(delay_rte, I860State),
        VMSTATE_BOOL(fir_trap, I860State),
        VMSTATE_BOOL(locked, I860State),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_nd = {
    .name = "next-dimension",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = nd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(mc, NeXTDimensionState, MC_NUM_REGS),
        VMSTATE_UINT32_ARRAY(dp, NeXTDimensionState, DP_NUM_REGS),
        VMSTATE_UINT32(dp_offset, NeXTDimensionState),
        VMSTATE_UINT32(iic_status, NeXTDimensionState),
        VMSTATE_UINT8(iic_busy, NeXTDimensionState),
        VMSTATE_UINT8_ARRAY(dmem, NeXTDimensionState, ND_DMEM_SIZE),
        VMSTATE_UINT8(rom_command, NeXTDimensionState),
        VMSTATE_UINT32(rom_last_addr, NeXTDimensionState),
        VMSTATE_UINT8(nbic_status, NeXTDimensionState),
        VMSTATE_UINT8(nbic_mask, NeXTDimensionState),
        VMSTATE_TIMER_PTR(vbl_timer, NeXTDimensionState),
        VMSTATE_TIMER_PTR(video_timer, NeXTDimensionState),
        VMSTATE_STRUCT(i860, NeXTDimensionState, 1, vmstate_i860, I860State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property nd_properties[] = {
    DEFINE_PROP_UINT8("slot", NeXTDimensionState, slot_nr, 2),
    DEFINE_PROP_UINT32("ram-mb", NeXTDimensionState, ram_mb, 32),
    DEFINE_PROP_UINT32("clock-mhz", NeXTDimensionState, clock_mhz, 33),
    DEFINE_PROP_STRING("romfile", NeXTDimensionState, romfile),
};

static void nd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "NeXTdimension colour graphics board";
    dc->realize = nd_realize;
    dc->vmsd = &vmstate_nd;
    /* part of a cube, whose -M nextdimension=on makes it */
    dc->user_creatable = false;
    rc->phases.hold = nd_reset_hold;
    rc->phases.exit = nd_reset_exit;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, nd_properties);
}

static const TypeInfo nd_info = {
    .name = TYPE_NEXT_DIMENSION,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NeXTDimensionState),
    .instance_init = nd_init,
    .class_init = nd_class_init,
};

static void nd_register_types(void)
{
    type_register_static(&nd_info);
}

type_init(nd_register_types)
