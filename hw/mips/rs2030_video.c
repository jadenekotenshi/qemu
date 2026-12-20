/*
 * MIPS RS2030 graphics board ("Jupiter" video)
 *
 * 1280x1024 pixels, 8 bits each, no acceleration: the R2000 draws every
 * pixel. The frame buffer takes 2 MiB of R2000 address space at 0x01000000;
 * each line starts 2048 bytes after the last one, and the first 1280 bytes
 * of a line are shown. A Bt458 (IDT75C458) RAMDAC turns pixel values into
 * colours.
 *
 * Registers at 0x01ff0000 (RISC/os uts/mips/io/teDev_r2030.c):
 *   0000  write: clear the vertical retrace interrupt
 *   0080  write: blank the video
 *   1000  write: unblank the video
 *   fe03  plane write mask
 *   fe83  cursor generator (RISC/os does not use it)
 *   ff03  Bt458 address
 *   ff07  Bt458 colour palette
 *   ff0b  Bt458 control registers
 *   ff0f  Bt458 overlay palette
 *   ff83  ID PROM
 * A write to 0x01800000 (IOP_VRTCLEAR in RISC/os sys/iop.h) also clears
 * the retrace interrupt.
 *
 * The retrace interrupt is R2000 interrupt 5. It latches at each vertical
 * retrace, 60 times a second, and stays on until the R2000 clears it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "trace.h"

#include "rs2030_video.h"

#define VID_WIDTH       1280
#define VID_HEIGHT      1024
#define VID_LINE        2048
#define VID_VRAM_SIZE   (2 * MiB)
#define VID_REG_SIZE    (64 * KiB)
#define VID_HZ          60

OBJECT_DECLARE_SIMPLE_TYPE(RS2030VideoState, RS2030_VIDEO)

struct RS2030VideoState {
    SysBusDevice parent_obj;

    MemoryRegion fb;            /* holds the next two */
    MemoryRegion vram;          /* the frame buffer, plain RAM */
    MemoryRegion vram_masked;   /* in front of it while the write mask is on */
    MemoryRegion regs;
    MemoryRegion vrtclear;
    QemuConsole *con;
    qemu_irq irq;
    QEMUTimer *timer;

    uint8_t wmask;
    bool blanked;
    bool retrace;               /* the retrace interrupt latch */
    bool full_update;

    /* Bt458 */
    uint8_t bt_addr;
    uint8_t bt_sub;             /* red, green or blue next */
    uint8_t bt_rgb[3];          /* the colour being written */
    uint8_t bt_ctrl[4];         /* read mask, blink mask, command, test */
    uint8_t palette[256][3];
    uint8_t overlay[4][3];
};

enum { BT_READ_MASK, BT_BLINK_MASK, BT_COMMAND, BT_TEST };

static void vid_set_retrace(RS2030VideoState *s, bool on)
{
    s->retrace = on;
    qemu_set_irq(s->irq, on);
}

static void vid_tick(void *opaque)
{
    RS2030VideoState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    vid_set_retrace(s, true);
    timer_mod(s->timer, now + NANOSECONDS_PER_SECOND / VID_HZ);
}

/* ---- Bt458 ------------------------------------------------------------- */

static uint8_t bt_read_colour(RS2030VideoState *s, uint8_t (*table)[3],
                              unsigned n)
{
    uint8_t val = table[s->bt_addr % n][s->bt_sub];

    if (++s->bt_sub == 3) {
        s->bt_sub = 0;
        s->bt_addr++;
    }
    return val;
}

static void bt_write_colour(RS2030VideoState *s, uint8_t (*table)[3],
                            unsigned n, uint8_t val)
{
    s->bt_rgb[s->bt_sub] = val;
    if (++s->bt_sub == 3) {
        memcpy(table[s->bt_addr % n], s->bt_rgb, 3);
        s->bt_sub = 0;
        s->bt_addr++;
        s->full_update = true;
    }
}

static uint8_t bt_read(RS2030VideoState *s, unsigned reg)
{
    switch (reg) {
    case 0:
        return s->bt_addr;
    case 1:
        return bt_read_colour(s, s->palette, 256);
    case 2:
        if (s->bt_addr >= 4 && s->bt_addr <= 7) {
            return s->bt_ctrl[s->bt_addr - 4];
        }
        return 0;
    default:
        return bt_read_colour(s, s->overlay, 4);
    }
}

static void bt_write(RS2030VideoState *s, unsigned reg, uint8_t val)
{
    switch (reg) {
    case 0:
        s->bt_addr = val;
        s->bt_sub = 0;
        break;
    case 1:
        bt_write_colour(s, s->palette, 256, val);
        break;
    case 2:
        if (s->bt_addr >= 4 && s->bt_addr <= 7) {
            s->bt_ctrl[s->bt_addr - 4] = val;
            s->full_update = true;
        }
        break;
    default:
        bt_write_colour(s, s->overlay, 4, val);
        break;
    }
}

/* ---- registers --------------------------------------------------------- */

static void vid_set_wmask(RS2030VideoState *s, uint8_t val)
{
    s->wmask = val;
    memory_region_set_enabled(&s->vram_masked, val != 0xff);
}

static uint64_t vid_reg_read(void *opaque, hwaddr addr, unsigned size)
{
    RS2030VideoState *s = opaque;
    hwaddr reg = addr | 3;
    uint8_t val = 0;

    switch (reg) {
    case 0xfe03:
        val = s->wmask;
        break;
    case 0xff03:
    case 0xff07:
    case 0xff0b:
    case 0xff0f:
        val = bt_read(s, (reg >> 2) & 3);
        break;
    case 0xff83:
        /* ID PROM: what it holds is not known */
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "rs2030-video: read of register 0x%04"
                      HWADDR_PRIx "\n", addr);
        break;
    }
    trace_rs2030_video_reg_read(addr, val);
    return val;
}

static void vid_reg_write(void *opaque, hwaddr addr, uint64_t data,
                          unsigned size)
{
    RS2030VideoState *s = opaque;
    hwaddr reg = addr | 3;
    uint8_t val = data;

    trace_rs2030_video_reg_write(addr, data);
    switch (reg) {
    case 0x0003:
        vid_set_retrace(s, false);
        break;
    case 0x0083:
        s->blanked = true;
        s->full_update = true;
        break;
    case 0x1003:
        s->blanked = false;
        s->full_update = true;
        break;
    case 0xfe03:
        vid_set_wmask(s, val);
        break;
    case 0xff03:
    case 0xff07:
    case 0xff0b:
    case 0xff0f:
        bt_write(s, (reg >> 2) & 3, val);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "rs2030-video: write of register 0x%04"
                      HWADDR_PRIx " = 0x%" PRIx64 "\n", addr, data);
        break;
    }
}

static const MemoryRegionOps vid_reg_ops = {
    .read = vid_reg_read,
    .write = vid_reg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t vid_vrtclear_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void vid_vrtclear_write(void *opaque, hwaddr addr, uint64_t data,
                               unsigned size)
{
    vid_set_retrace(opaque, false);
}

static const MemoryRegionOps vid_vrtclear_ops = {
    .read = vid_vrtclear_read,
    .write = vid_vrtclear_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * While the plane write mask is not 0xff, this region sits in front of the
 * frame buffer and writes only the planes the mask lets through.
 */
static uint64_t vid_masked_read(void *opaque, hwaddr addr, unsigned size)
{
    RS2030VideoState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->vram) + addr;

    return ldn_be_p(p, size);
}

static void vid_masked_write(void *opaque, hwaddr addr, uint64_t data,
                             unsigned size)
{
    RS2030VideoState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->vram) + addr;
    unsigned i;

    for (i = 0; i < size; i++) {
        uint8_t val = data >> (8 * (size - 1 - i));

        p[i] = (p[i] & ~s->wmask) | (val & s->wmask);
    }
    memory_region_set_dirty(&s->vram, addr, size);
}

static const MemoryRegionOps vid_masked_ops = {
    .read = vid_masked_read,
    .write = vid_masked_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ---- display ----------------------------------------------------------- */

static void vid_invalidate(void *opaque)
{
    RS2030VideoState *s = opaque;

    s->full_update = true;
}

static bool vid_update(void *opaque)
{
    RS2030VideoState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    DirtyBitmapSnapshot *snap;
    uint8_t *vram = memory_region_get_ram_ptr(&s->vram);
    uint8_t mask = s->bt_ctrl[BT_READ_MASK];
    uint32_t pen[256];
    uint8_t *dst;
    bool full;
    int y, x, ymin = -1, ymax = -1;

    if (surface_width(surface) != VID_WIDTH ||
        surface_height(surface) != VID_HEIGHT) {
        qemu_console_resize(s->con, VID_WIDTH, VID_HEIGHT);
        surface = qemu_console_surface(s->con);
        s->full_update = true;
    }
    full = s->full_update;
    s->full_update = false;
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, VID_VRAM_SIZE,
                                                  DIRTY_MEMORY_VGA);
    for (x = 0; x < 256; x++) {
        uint8_t *c = s->palette[x & mask];

        pen[x] = s->blanked ? 0 : rgb_to_pixel32(c[0], c[1], c[2]);
    }
    dst = surface_data(surface);
    for (y = 0; y < VID_HEIGHT; y++, dst += surface_stride(surface)) {
        uint32_t *d = (uint32_t *)dst;
        uint8_t *src = vram + y * VID_LINE;

        if (!full && !memory_region_snapshot_get_dirty(&s->vram, snap,
                                                       y * VID_LINE,
                                                       VID_WIDTH)) {
            continue;
        }
        for (x = 0; x < VID_WIDTH; x++) {
            d[x] = pen[src[x]];
        }
        if (ymin < 0) {
            ymin = y;
        }
        ymax = y;
    }
    g_free(snap);
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, VID_WIDTH, ymax - ymin + 1);
    }
    return true;
}

static const GraphicHwOps vid_ops = {
    .invalidate = vid_invalidate,
    .gfx_update = vid_update,
};

/* ---- device ------------------------------------------------------------ */

static void rs2030_video_reset_hold(Object *obj, ResetType type)
{
    RS2030VideoState *s = RS2030_VIDEO(obj);

    vid_set_wmask(s, 0xff);
    s->blanked = false;
    s->bt_addr = s->bt_sub = 0;
    memset(s->bt_ctrl, 0, sizeof(s->bt_ctrl));
    s->bt_ctrl[BT_READ_MASK] = 0xff;
    s->full_update = true;
    vid_set_retrace(s, false);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              NANOSECONDS_PER_SECOND / VID_HZ);
}

static void rs2030_video_realize(DeviceState *dev, Error **errp)
{
    RS2030VideoState *s = RS2030_VIDEO(dev);

    if (!memory_region_init_ram(&s->vram, OBJECT(dev), "rs2030-video.vram",
                                VID_VRAM_SIZE, errp)) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    memory_region_add_subregion(&s->fb, 0, &s->vram);
    memory_region_set_enabled(&s->vram_masked, false);
    memory_region_add_subregion_overlap(&s->fb, 0, &s->vram_masked, 1);
    s->con = qemu_graphic_console_create(dev, 0, &vid_ops, s);
    qemu_console_resize(s->con, VID_WIDTH, VID_HEIGHT);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vid_tick, s);
}

static void rs2030_video_init(Object *obj)
{
    RS2030VideoState *s = RS2030_VIDEO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init(&s->fb, obj, "rs2030-video.fb", VID_VRAM_SIZE);
    memory_region_init_io(&s->vram_masked, obj, &vid_masked_ops, s,
                          "rs2030-video.vram-masked", VID_VRAM_SIZE);
    memory_region_init_io(&s->regs, obj, &vid_reg_ops, s,
                          "rs2030-video.regs", VID_REG_SIZE);
    memory_region_init_io(&s->vrtclear, obj, &vid_vrtclear_ops, s,
                          "rs2030-video.vrtclear", 4);
    sysbus_init_mmio(sbd, &s->fb);
    sysbus_init_mmio(sbd, &s->regs);
    sysbus_init_mmio(sbd, &s->vrtclear);
    sysbus_init_irq(sbd, &s->irq);
}

static int rs2030_video_post_load(void *opaque, int version_id)
{
    RS2030VideoState *s = opaque;

    vid_set_wmask(s, s->wmask);
    s->full_update = true;
    return 0;
}

static const VMStateDescription vmstate_rs2030_video = {
    .name = TYPE_RS2030_VIDEO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rs2030_video_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(wmask, RS2030VideoState),
        VMSTATE_BOOL(blanked, RS2030VideoState),
        VMSTATE_BOOL(retrace, RS2030VideoState),
        VMSTATE_UINT8(bt_addr, RS2030VideoState),
        VMSTATE_UINT8(bt_sub, RS2030VideoState),
        VMSTATE_UINT8_ARRAY(bt_rgb, RS2030VideoState, 3),
        VMSTATE_UINT8_ARRAY(bt_ctrl, RS2030VideoState, 4),
        VMSTATE_UINT8_2DARRAY(palette, RS2030VideoState, 256, 3),
        VMSTATE_UINT8_2DARRAY(overlay, RS2030VideoState, 4, 3),
        VMSTATE_TIMER_PTR(timer, RS2030VideoState),
        VMSTATE_END_OF_LIST()
    },
};

static void rs2030_video_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "MIPS RS2030 graphics board";
    dc->realize = rs2030_video_realize;
    dc->vmsd = &vmstate_rs2030_video;
    rc->phases.hold = rs2030_video_reset_hold;
}

static const TypeInfo rs2030_video_types[] = {
    {
        .name = TYPE_RS2030_VIDEO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RS2030VideoState),
        .instance_init = rs2030_video_init,
        .class_init = rs2030_video_class_init,
    },
};

DEFINE_TYPES(rs2030_video_types)
