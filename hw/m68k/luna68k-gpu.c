/*
 * DPU, the graphics board of the OMRON LUNA-68K
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A 68020 with a 68882 at 16.67 MHz runs the board: its firmware is the
 * terminal of the console, has the keyboard and the mouse, and draws for the
 * host's window systems.  The screen has 1280x1024 pixels of 8 planes and
 * 8 more, of which the topmost is an overlay for the console's text.
 *
 * As the host sees it:
 *
 *   e0000000  the frame buffer, a byte for each pixel, 2048 in a line, the
 *             top line first
 *   e1e00000  the registers, as below
 *   e1f00000  64 KiB of RAM that both CPUs have.  A longword of the first
 *             four that is 0 pulls a line of the 68020's MC68901 up; the one
 *             at f0 is the vector of an interrupt for the host, until it is
 *             0 again
 *
 * As the 68020 sees it:
 *
 *   00000000  ROM, 256 KiB
 *   50000000  the frame buffer: 32 pixels in a longword, one plane to read,
 *             any to write, the bottom line first
 *   70000000  the registers
 *   80000000  12 MiB of RAM
 *   b0004000  DIP switches
 *   b0080000  MC68901: timers, a serial port, the host's requests and the
 *             vertical blanking, which is the clock of the firmware (level 2)
 *   b0081000  MC68681: channel A is the keyboard (level 3)
 *   b0082000  another MC68681
 *   b0090000  256 bytes of NVRAM
 *   c0000000  the RAM for both
 *   f0000000  256 KiB of fast RAM
 *
 * The registers:
 *
 *   000       commands for the drawing pipeline, of which the firmware needs
 *             only the plane masks, the colour and the clearing of a box here
 *   108..1af  the box and the point of the hit test
 *   132       state: bit 13 is the vertical blanking
 *   300       Bt458: colours, in the low byte of each longword
 *   312       blank, 316 planes on display, 322 raster operation
 *
 * Written from MAME's luna_68k_gpu.cpp, which is Copyright (c) Patrick
 * Mackinlay and Olivier Galibert, BSD-3-Clause.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "chardev/char.h"
#include "hw/char/scn2681.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/m68k/atari.h"
#include "hw/m68k/luna68k.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "system/reset.h"
#include "system/system.h"
#include "trace.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"

#define IDLE_LED_WRITES     4       /* two rounds of the idle task */
#define GPU_ROM_SIZE        (256 * KiB)
#define GPU_RAM_SIZE        (12 * MiB)
#define GPU_SRAM_SIZE       (256 * KiB)
#define GPU_SHARED_SIZE     (64 * KiB)

#define SCREEN_WIDTH        1280
#define SCREEN_HEIGHT       1024
#define FB_WIDTH            2048
#define FB_LINES            4096
#define FB_PIXELS           (FB_WIDTH * FB_LINES)

/* 108 MHz, 1728 pixels and 1056 lines with the blanking */
#define FRAME_NS            (1728LL * 1056 * 1000 / 108)
#define DISPLAY_NS          (1728LL * 1024 * 1000 / 108)

#define DIP_NO_RAM_TEST     0x08000000

/* the shared RAM: requests for the MC68901, and the host's interrupt */
#define SHARED_REQUESTS     4
#define SHARED_VECTOR       0x3c
#define SHARED_IO_SIZE      0x100

#define MFP_GPIP_BLANKING   0
#define MFP_GPIP_REQUEST    3

#define ROP_CLEAR           0x30
#define ROP_INVERT          0x3a

#define OVERLAY_PLANE       0x8000
#define OVERLAY_PEN         (256 + 3)

#define CMD_MAX             16

struct Luna68kGPUState {
    SysBusDevice parent_obj;

    CPUClusterState cluster;
    M68kCPU *cpu;
    MemoryRegion cpu_mem;
    MemoryRegion open;
    MemoryRegion rom;
    MemoryRegion ram;
    MemoryRegion sram;
    MemoryRegion nvram;
    MemoryRegion vram;              /* fb: 16 planes, not on the bus */
    MemoryRegion fb_planes;
    MemoryRegion dips;
    MemoryRegion led_io;

    MemoryRegion fb_bytes;          /* the host's side */
    MemoryRegion regs;
    MemoryRegion regs_gpu;
    MemoryRegion shared;            /* RAM, and its first bytes over it */
    MemoryRegion shared_ram;
    MemoryRegion shared_io;
    MemoryRegion shared_gpu;

    DeviceState *mfp;
    SCN2681State duart[2];
    bool mfp_irq, duart_irq;
    qemu_irq host_irq;
    QEMUTimer *blanking;

    QemuConsole *con;
    uint16_t *fb;
    uint8_t dirty[FB_LINES];
    bool redraw;

    uint32_t cmd[CMD_MAX];
    uint32_t cmd_len, cmd_need;     /* need is UINT32_MAX: to the next one */
    uint16_t box[6];
    uint16_t blank, display, rop;
    uint16_t read_plane, write_planes, write_data;
    uint32_t pixel_mask;

    uint8_t led;
    int led_same;                   /* writes of this value in a row */

    uint8_t dac_addr, dac_rgb;
    uint8_t dac_control[4];
    uint8_t dac_color[256 + 4][3];
    uint32_t pen[256 + 4];
};

/* -------- interrupts -------- */

static void gpu_update(Luna68kGPUState *s)
{
    int level = s->duart_irq ? 3 : s->mfp_irq ? 2 : 0;

    trace_luna68k_gpu_irq(level);
    luna68k_cpu_irq(s->cpu, level);
}

static void gpu_mfp_irq(void *opaque, int n, int level)
{
    Luna68kGPUState *s = opaque;

    s->mfp_irq = level;
    gpu_update(s);
}

static void gpu_duart_irq(void *opaque, int n, int level)
{
    Luna68kGPUState *s = opaque;

    s->duart_irq = level;
    gpu_update(s);
}

static int gpu_iack(void *opaque, int level)
{
    Luna68kGPUState *s = opaque;
    int vector = -1;

    luna68k_cpu_wake(s->cpu);
    s->led_same = 0;
    if (level == 2) {
        vector = atari_mfp_iack(s->mfp);
    } else if (level == 3) {
        vector = scn2681_vector(&s->duart[0]);
    }
    return vector < 0 ? EXCP_INT_LEVEL_1 + level - 1 : vector;
}

static void gpu_blanking(void *opaque)
{
    Luna68kGPUState *s = opaque;
    qemu_irq irq = qdev_get_gpio_in(s->mfp, MFP_GPIP_BLANKING);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    timer_mod(s->blanking, now - now % FRAME_NS + DISPLAY_NS +
                           (now % FRAME_NS >= DISPLAY_NS ? FRAME_NS : 0));
    qemu_irq_pulse(irq);
}

/* A round of the idle task with work in it calls the firmware's kernel */
static bool gpu_exception(void *opaque, CPUM68KState *env, int excp)
{
    ((Luna68kGPUState *)opaque)->led_same = 0;
    return false;
}

/* -------- the shared RAM -------- */

static uint64_t gpu_shared_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kGPUState *s = opaque;

    return ldn_be_p(memory_region_get_ram_ptr(&s->shared_ram) + addr, size);
}

static void gpu_shared_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    Luna68kGPUState *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(&s->shared_ram);
    int n = addr >> 2;
    uint32_t data;

    stn_be_p(ram + addr, size, val);
    data = ldl_be_p(ram + 4 * n);
    if (n < SHARED_REQUESTS) {
        trace_luna68k_gpu_request(n, data);
        qemu_set_irq(qdev_get_gpio_in(s->mfp, MFP_GPIP_REQUEST + n), !data);
    } else if (n == SHARED_VECTOR) {
        trace_luna68k_gpu_host_irq(data);
        qemu_set_irq(s->host_irq, data & 0xff);
    }
}

static const MemoryRegionOps gpu_shared_ops = {
    .read = gpu_shared_read,
    .write = gpu_shared_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* -------- the frame buffer -------- */

static void gpu_put(Luna68kGPUState *s, uint32_t offset, uint16_t data,
                    uint16_t planes)
{
    s->fb[offset] = (s->fb[offset] & ~planes) | (data & planes);
}

/* The 68020's: a longword is 32 pixels of a plane */
static uint64_t gpu_planes_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kGPUState *s = opaque;
    const uint16_t *p = s->fb + ((addr & ~3) << 3);
    uint32_t val = 0;

    for (int x = 0; x < 32; x++) {
        val = val << 1 | ((p[x] >> (s->read_plane & 15)) & 1);
    }
    return luna68k_long_read(val, addr, size);
}

static void gpu_planes_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    Luna68kGPUState *s = opaque;
    uint32_t offset = (addr & ~3) << 3;
    uint32_t data = luna68k_long_write(0, addr, val, size);
    uint32_t mask = luna68k_long_write(0, addr, UINT32_MAX, size) &
                    s->pixel_mask;

    if (s->rop == ROP_CLEAR) {
        data = 0;
    } else if (s->rop == ROP_INVERT) {
        data = ~data;
    }
    for (int x = 0; x < 32; x++) {
        uint32_t bit = 0x80000000 >> x;

        if (mask & bit) {
            gpu_put(s, offset + x, data & bit ? s->write_data : 0,
                    s->write_planes);
        }
    }
    s->dirty[offset / FB_WIDTH] = true;
}

static const MemoryRegionOps gpu_planes_ops = {
    .read = gpu_planes_read,
    .write = gpu_planes_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* The host's: a byte is a pixel, and line 0 is at the top of the screen */
static uint64_t gpu_bytes_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kGPUState *s = opaque;
    const uint16_t *p = s->fb + (addr ^ (SCREEN_HEIGHT - 1) * FB_WIDTH);
    uint32_t val = 0;

    for (int i = 0; i < size; i++) {
        val = val << 8 | (p[i] & 0xff);
    }
    return val;
}

static void gpu_bytes_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    Luna68kGPUState *s = opaque;
    uint32_t offset = addr ^ (SCREEN_HEIGHT - 1) * FB_WIDTH;

    for (int i = 0; i < size; i++) {
        gpu_put(s, offset + i, val >> (8 * (size - 1 - i)),
                s->write_planes & 0xff);
    }
    s->dirty[offset / FB_WIDTH] = true;
}

static const MemoryRegionOps gpu_bytes_ops = {
    .read = gpu_bytes_read,
    .write = gpu_bytes_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
        .unaligned = false,
    },
};

/* -------- the drawing pipeline's commands -------- */

static void gpu_clear_box(Luna68kGPUState *s)
{
    uint32_t y0 = s->cmd[3], y1 = MIN(s->cmd[4], FB_LINES - 1);
    uint32_t x0 = s->cmd[5], x1 = MIN(s->cmd[7], FB_WIDTH - 1);

    for (uint32_t y = y0; y <= y1; y++) {
        for (uint32_t x = x0; x <= x1; x++) {
            gpu_put(s, y * FB_WIDTH + x, s->write_data, s->write_planes);
        }
        s->dirty[y] = true;
    }
}

static void gpu_long_command(Luna68kGPUState *s)
{
    s->cmd_need = 0;
    if (s->cmd[0] == 0x8e0f001c) {
        gpu_clear_box(s);
    } else {
        qemu_log_mask(LOG_UNIMP, "luna68k-gpu: command 0x%08x\n", s->cmd[0]);
    }
}

static void gpu_command(Luna68kGPUState *s, uint32_t data)
{
    uint16_t arg = data;

    trace_luna68k_gpu_command(data);
    if (s->cmd_need) {
        if (s->cmd_need != UINT32_MAX) {
            s->cmd[s->cmd_len++] = data;
            if (s->cmd_len == s->cmd_need) {
                gpu_long_command(s);
            }
            return;
        }
        /* a list of points and the like ends at the next command */
        if (!(data & 0x80000000)) {
            return;
        }
        gpu_long_command(s);
    }

    s->cmd[0] = data;
    s->cmd_len = 1;
    switch (data >> 16) {
    case 0x0100:
        s->write_data = arg;
        break;
    case 0x0102:
        s->write_planes = arg;
        break;
    case 0x0104:
        s->read_plane = arg;
        break;
    case 0x0202:
        s->pixel_mask = deposit32(s->pixel_mask, 16, 16, arg);
        break;
    case 0x0204:
        s->pixel_mask = deposit32(s->pixel_mask, 0, 16, arg);
        break;
    case 0x8e0f:
        if (arg == 0x1a || arg == 0x1c) {
            s->cmd_need = 9;
        } else if (arg == 0x00 || arg == 0x01 || arg == 0x0c) {
            s->cmd_need = UINT32_MAX;
        }
        break;
    case 0x8e1f:
        s->cmd_need = 9;
        break;
    case 0xc200:
    case 0xc201:
    case 0xc203:
    case 0xc210:
    case 0xc211:
    case 0xc213:
        s->cmd_need = 2;
        break;
    default:
        break;
    }
}

/* -------- the Bt458 -------- */

static void gpu_dac_pen(Luna68kGPUState *s, int n)
{
    const uint8_t *c = s->dac_color[n];

    s->pen[n] = rgb_to_pixel32(c[0], c[1], c[2]);
    s->redraw = true;
}

/* The colour that the address points to */
static int gpu_dac_index(Luna68kGPUState *s, int reg)
{
    return reg == 3 ? 256 + (s->dac_addr & 3) : s->dac_addr;
}

static void gpu_dac_next(Luna68kGPUState *s)
{
    if (++s->dac_rgb == 3) {
        s->dac_rgb = 0;
        s->dac_addr++;
    }
}

static uint8_t gpu_dac_read(Luna68kGPUState *s, int reg)
{
    uint8_t val;

    switch (reg) {
    case 0:
        return s->dac_addr;
    case 2:
        return s->dac_addr >= 4 && s->dac_addr < 8
               ? s->dac_control[s->dac_addr - 4] : 0;
    default:
        val = s->dac_color[gpu_dac_index(s, reg)][s->dac_rgb];
        gpu_dac_next(s);
        return val;
    }
}

static void gpu_dac_write(Luna68kGPUState *s, int reg, uint8_t val)
{
    int n;

    switch (reg) {
    case 0:
        s->dac_addr = val;
        s->dac_rgb = 0;
        break;
    case 2:
        if (s->dac_addr >= 4 && s->dac_addr < 8) {
            s->dac_control[s->dac_addr - 4] = val;
            s->redraw = true;
        }
        break;
    default:
        n = gpu_dac_index(s, reg);
        s->dac_color[n][s->dac_rgb] = val;
        gpu_dac_next(s);
        if (!s->dac_rgb) {
            gpu_dac_pen(s, n);
        }
        break;
    }
}

/* -------- the registers -------- */

static uint16_t gpu_state(void)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    return now % FRAME_NS >= DISPLAY_NS ? 0x2000 : 0;
}

/* 108, 118, 128, 188, 198 and 1a8, each 8 bytes long */
static uint16_t *gpu_box_reg(Luna68kGPUState *s, hwaddr addr)
{
    int n = extract32(addr, 4, 4);

    if (addr < 0x100 || addr >= 0x200 || !(addr & 8) || (n & 7) > 2) {
        return NULL;
    }
    return &s->box[(n & 7) + (n & 8 ? 3 : 0)];
}

static uint64_t gpu_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kGPUState *s = opaque;
    uint16_t *box = gpu_box_reg(s, addr);
    uint32_t val = 0;

    if (box) {
        val = *box;
    } else if (addr >= 0x300 && addr < 0x310) {
        if (((addr + size - 1) & 3) == 3) {
            val = gpu_dac_read(s, extract32(addr, 2, 2));
        }
    } else {
        /* 16-bit registers in the low half of a longword */
        switch (size == 4 ? addr + 2 : addr) {
        case 0x132:
            val = gpu_state();
            break;
        case 0x136:             /* the hit test is done */
            val = 0x8000;
            break;
        case 0x312:
            val = s->blank;
            break;
        case 0x316:
        case 0x318:
        case 0x31a:
            val = s->display;
            break;
        case 0x322:
            val = s->rop;
            break;
        }
    }
    trace_luna68k_gpu_read(addr, size, val);
    return val;
}

static void gpu_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Luna68kGPUState *s = opaque;
    uint16_t *box = gpu_box_reg(s, addr);

    if (addr == 0 && size == 4) {
        gpu_command(s, val);
        return;
    }
    trace_luna68k_gpu_write(addr, size, val);
    if (box) {
        *box = val;
    } else if (addr >= 0x300 && addr < 0x310) {
        if (((addr + size - 1) & 3) == 3) {
            gpu_dac_write(s, extract32(addr, 2, 2), val);
        }
    } else {
        switch (size == 4 ? addr + 2 : addr) {
        case 0x312:
            s->blank = val;
            break;
        case 0x316:
        case 0x318:
        case 0x31a:
            s->redraw |= s->display != (uint16_t)val;
            s->display = val;
            break;
        case 0x322:
            s->rop = val;
            break;
        }
    }
}

static const MemoryRegionOps gpu_regs_ops = {
    .read = gpu_regs_read,
    .write = gpu_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint64_t gpu_dips_read(void *opaque, hwaddr addr, unsigned size)
{
    return luna68k_long_read(DIP_NO_RAM_TEST, addr, size);
}

static void gpu_dips_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
}

/*
 * The LEDs.  The firmware's idle task turns two of them on and one off, and
 * looks at a variable that interrupts set, for ever.  The same value
 * again and again, with no interrupt in between, is that task: the CPU
 * sleeps until the next interrupt.
 */
static void gpu_led_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    Luna68kGPUState *s = opaque;

    if (addr || CPU(s->cpu) != current_cpu) {
        return;
    }
    if (val != s->led || s->cpu->env.sr & SR_S) {
        s->led = val;
        s->led_same = 0;
    } else if (++s->led_same >= IDLE_LED_WRITES) {
        s->led_same = 0;
        luna68k_cpu_sleep(s->cpu);
    }
}

static uint64_t gpu_led_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static const MemoryRegionOps gpu_led_ops = {
    .read = gpu_led_read,
    .write = gpu_led_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static const MemoryRegionOps gpu_dips_ops = {
    .read = gpu_dips_read,
    .write = gpu_dips_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* -------- the screen -------- */

static void gpu_invalidate(void *opaque)
{
    ((Luna68kGPUState *)opaque)->redraw = true;
}

static bool gpu_update_display(void *opaque)
{
    Luna68kGPUState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    bool overlay = s->display & 1;
    uint8_t mask = s->dac_control[0];
    int first = -1;

    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        int line = SCREEN_HEIGHT - 1 - y;
        const uint16_t *src = s->fb + line * FB_WIDTH;
        uint32_t *dest;

        if (!s->redraw && !s->dirty[line]) {
            if (first >= 0) {
                qemu_console_update(s->con, 0, first, SCREEN_WIDTH, y - first);
                first = -1;
            }
            continue;
        }
        s->dirty[line] = false;
        if (first < 0) {
            first = y;
        }
        dest = surface_data(surface) + y * surface_stride(surface);
        for (int x = 0; x < SCREEN_WIDTH; x++) {
            uint16_t c = src[x];

            dest[x] = s->pen[overlay && (c & OVERLAY_PLANE) ? OVERLAY_PEN
                                                            : c & mask];
        }
    }
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, SCREEN_WIDTH,
                            SCREEN_HEIGHT - first);
    }
    s->redraw = false;
    return true;
}

static const GraphicHwOps gpu_hw_ops = {
    .invalidate = gpu_invalidate,
    .gfx_update = gpu_update_display,
};

/* -------- the device -------- */

static void gpu_machine_reset(void *opaque)
{
    Luna68kGPUState *s = opaque;

    luna68k_cpu_start(s->cpu, memory_region_get_ram_ptr(&s->rom));
}

static void gpu_reset_hold(Object *obj, ResetType type)
{
    Luna68kGPUState *s = LUNA68K_GPU(obj);

    s->cmd_len = s->cmd_need = 0;
    memset(s->box, 0, sizeof(s->box));
    s->blank = s->display = s->rop = 0;
    s->read_plane = s->write_planes = s->write_data = 0;
    s->pixel_mask = 0;
    s->dac_addr = s->dac_rgb = 0;
    memset(s->dac_control, 0, sizeof(s->dac_control));
    s->dac_control[0] = 0xff;
    memset(memory_region_get_ram_ptr(&s->shared_ram), 0, SHARED_IO_SIZE);
    for (int i = 0; i < SHARED_REQUESTS; i++) {
        qemu_irq_raise(qdev_get_gpio_in(s->mfp, MFP_GPIP_REQUEST + i));
    }
    qemu_irq_lower(s->host_irq);
    gpu_blanking(s);
    s->redraw = true;
}

static bool gpu_load_rom(uint8_t *rom, Error **errp)
{
    return luna68k_load_rom("jaw-2500__rom0__v1.21.rom0", rom, 128 * KiB, 0,
                            1, errp) &&
           luna68k_load_rom("jaw-2500__rom1__v1.21.rom1", rom, 128 * KiB,
                            128 * KiB, 1, errp);
}

static void gpu_realize(DeviceState *dev, Error **errp)
{
    Luna68kGPUState *s = LUNA68K_GPU(dev);
    Object *obj = OBJECT(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Chardev *kbd;

    memory_region_init(&s->cpu_mem, obj, "luna68k-gpu.cpu", 4 * GiB);
    luna68k_open_bus(&s->open, obj, "luna68k-gpu.open", 4 * GiB);
    memory_region_add_subregion_overlap(&s->cpu_mem, 0, &s->open, -1);
    if (!memory_region_init_rom(&s->rom, obj, "luna68k-gpu.rom",
                                GPU_ROM_SIZE, errp) ||
        !gpu_load_rom(memory_region_get_ram_ptr(&s->rom), errp) ||
        !memory_region_init_ram(&s->ram, obj, "luna68k-gpu.ram",
                                GPU_RAM_SIZE, errp) ||
        !memory_region_init_ram(&s->sram, obj, "luna68k-gpu.sram",
                                GPU_SRAM_SIZE, errp) ||
        !memory_region_init_ram(&s->nvram, obj, "luna68k-gpu.nvram",
                                LUNA68K_GPU_NVRAM_SIZE, errp) ||
        !memory_region_init_ram(&s->shared_ram, obj, "luna68k-gpu.shared-ram",
                                GPU_SHARED_SIZE, errp) ||
        !memory_region_init_ram(&s->vram, obj, "luna68k-gpu.vram",
                                FB_PIXELS * sizeof(*s->fb), errp)) {
        return;
    }
    s->fb = memory_region_get_ram_ptr(&s->vram);

    /* both sides */
    memory_region_init_io(&s->regs, obj, &gpu_regs_ops, s,
                          "luna68k-gpu.regs", 0x400);
    memory_region_init(&s->shared, obj, "luna68k-gpu.shared",
                       GPU_SHARED_SIZE);
    memory_region_add_subregion(&s->shared, 0, &s->shared_ram);
    memory_region_init_io(&s->shared_io, obj, &gpu_shared_ops, s,
                          "luna68k-gpu.shared-io", SHARED_IO_SIZE);
    memory_region_add_subregion_overlap(&s->shared, 0, &s->shared_io, 1);

    /* the host's side */
    memory_region_init_io(&s->fb_bytes, obj, &gpu_bytes_ops, s,
                          "luna68k-gpu.fb", FB_PIXELS);
    sysbus_init_mmio(sbd, &s->fb_bytes);
    sysbus_init_mmio(sbd, &s->regs);
    sysbus_init_mmio(sbd, &s->shared);

    /* the 68020's side */
    memory_region_add_subregion(&s->cpu_mem, 0, &s->rom);
    memory_region_init_io(&s->fb_planes, obj, &gpu_planes_ops, s,
                          "luna68k-gpu.planes", FB_WIDTH * 1024 / 8);
    memory_region_add_subregion(&s->cpu_mem, 0x50000000, &s->fb_planes);
    memory_region_init_alias(&s->regs_gpu, obj, "luna68k-gpu.regs-gpu",
                             &s->regs, 0, 0x400);
    memory_region_add_subregion(&s->cpu_mem, 0x70000000, &s->regs_gpu);
    memory_region_add_subregion(&s->cpu_mem, 0x80000000, &s->ram);
    memory_region_init_io(&s->dips, obj, &gpu_dips_ops, s,
                          "luna68k-gpu.dips", 4);
    memory_region_add_subregion(&s->cpu_mem, 0xb0004000, &s->dips);
    memory_region_init_io(&s->led_io, obj, &gpu_led_ops, s,
                          "luna68k-gpu.led", 4);
    memory_region_add_subregion(&s->cpu_mem, 0xb0001000, &s->led_io);
    memory_region_add_subregion(&s->cpu_mem, 0xb0090000, &s->nvram);
    memory_region_init_alias(&s->shared_gpu, obj, "luna68k-gpu.shared-gpu",
                             &s->shared, 0, GPU_SHARED_SIZE);
    memory_region_add_subregion(&s->cpu_mem, 0xc0000000, &s->shared_gpu);
    memory_region_add_subregion(&s->cpu_mem, 0xf0000000, &s->sram);

    s->cpu = luna68k_cpu_new(obj, &s->cluster, 2,
                             M68K_CPU_TYPE_NAME("m68020"), &s->cpu_mem);
    s->cpu->iack = gpu_iack;
    s->cpu->exc_hook = gpu_exception;
    s->cpu->exc_hook_opaque = s;
    s->cpu->iack_opaque = s;

    s->mfp = qdev_new(TYPE_ATARI_MFP);
    object_property_add_child(obj, "mfp", OBJECT(s->mfp));
    qdev_prop_set_uint32(s->mfp, "xtal", 3686400);
    qdev_prop_set_bit(s->mfp, "every-byte", true);
    qdev_prop_set_uint8(s->mfp, "gpip-init", 0xf << MFP_GPIP_REQUEST);
    qdev_prop_set_chr(s->mfp, "chardev", serial_hd(2));
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->mfp), errp)) {
        return;
    }
    memory_region_add_subregion(&s->cpu_mem, 0xb0080000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->mfp), 0));
    qdev_connect_gpio_out_named(s->mfp, "irq", 0,
                                qemu_allocate_irq(gpu_mfp_irq, s, 0));

    kbd = qemu_chr_new("luna-kbd", "luna-kbd", NULL);
    if (kbd) {
        qdev_prop_set_chr(DEVICE(&s->duart[0]), "chrA", kbd);
    }
    for (int i = 0; i < 2; i++) {
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->duart[i]), errp)) {
            return;
        }
        memory_region_add_subregion(&s->cpu_mem, 0xb0081000 + 0x1000 * i,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->duart[i]), 0));
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->duart[0]), 0,
                       qemu_allocate_irq(gpu_duart_irq, s, 0));

    s->blanking = timer_new_ns(QEMU_CLOCK_VIRTUAL, gpu_blanking, s);
    s->con = qemu_graphic_console_create(dev, 0, &gpu_hw_ops, s);
    qemu_console_resize(s->con, SCREEN_WIDTH, SCREEN_HEIGHT);
    qemu_register_reset(gpu_machine_reset, s);
}

uint8_t *luna68k_gpu_nvram(Luna68kGPUState *s)
{
    return memory_region_get_ram_ptr(&s->nvram);
}

static void gpu_init(Object *obj)
{
    Luna68kGPUState *s = LUNA68K_GPU(obj);

    qdev_init_gpio_out_named(DEVICE(obj), &s->host_irq, "host-irq", 1);
    for (int i = 0; i < 2; i++) {
        object_initialize_child(obj, "duart[*]", &s->duart[i], TYPE_SCN2681);
    }
}

static int gpu_post_load(void *opaque, int version_id)
{
    Luna68kGPUState *s = opaque;

    if (s->cmd_len > CMD_MAX || s->dac_rgb > 2 ||
        (s->cmd_need != UINT32_MAX && s->cmd_need > CMD_MAX)) {
        return -EINVAL;
    }
    for (int i = 0; i < ARRAY_SIZE(s->pen); i++) {
        gpu_dac_pen(s, i);
    }
    return 0;
}

static const VMStateDescription vmstate_luna68k_gpu = {
    .name = TYPE_LUNA68K_GPU,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = gpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(mfp_irq, Luna68kGPUState),
        VMSTATE_BOOL(duart_irq, Luna68kGPUState),
        VMSTATE_TIMER_PTR(blanking, Luna68kGPUState),
        VMSTATE_UINT32_ARRAY(cmd, Luna68kGPUState, CMD_MAX),
        VMSTATE_UINT32(cmd_len, Luna68kGPUState),
        VMSTATE_UINT32(cmd_need, Luna68kGPUState),
        VMSTATE_UINT16_ARRAY(box, Luna68kGPUState, 6),
        VMSTATE_UINT16(blank, Luna68kGPUState),
        VMSTATE_UINT16(display, Luna68kGPUState),
        VMSTATE_UINT16(rop, Luna68kGPUState),
        VMSTATE_UINT16(read_plane, Luna68kGPUState),
        VMSTATE_UINT16(write_planes, Luna68kGPUState),
        VMSTATE_UINT16(write_data, Luna68kGPUState),
        VMSTATE_UINT32(pixel_mask, Luna68kGPUState),
        VMSTATE_UINT8(dac_addr, Luna68kGPUState),
        VMSTATE_UINT8(dac_rgb, Luna68kGPUState),
        VMSTATE_UINT8_ARRAY(dac_control, Luna68kGPUState, 4),
        VMSTATE_UINT8_2DARRAY(dac_color, Luna68kGPUState, 256 + 4, 3),
        VMSTATE_END_OF_LIST()
    },
};

static void gpu_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = gpu_realize;
    dc->vmsd = &vmstate_luna68k_gpu;
    dc->desc = "OMRON LUNA-68K graphics board";
    dc->user_creatable = false;
    rc->phases.hold = gpu_reset_hold;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo luna68k_gpu_types[] = {
    {
        .name = TYPE_LUNA68K_GPU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Luna68kGPUState),
        .instance_init = gpu_init,
        .class_init = gpu_class_init,
    },
};

DEFINE_TYPES(luna68k_gpu_types)
