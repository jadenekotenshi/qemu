/*
 * Winchester and tape interface of the Stride 400 series
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The disk part has no processor.  It moves a whole track, from the index
 * hole on, between an ST-506 drive and a 10 KB buffer, with a CRC at the
 * end.  The CPU steps the heads, fills and empties the buffer through one
 * address, and knows what is where in a track.  So the image is a list of
 * tracks, cylinder by cylinder and head by head, each STRIDE_WD_TRACK bytes:
 * what was in the buffer when the track was written, then one sector with
 * the length.  A track that was never written gives a CRC error.  The number
 * of cylinders and heads comes from the size of the image.
 *
 * The tape part is the cable to a QIC-02 drive.  A 1 on this cable is a low
 * level.  The software inverts the commands and the status bytes for that,
 * but not the data, so a cartridge has the inverse of what the CPU wrote.
 * The tape image here has the data as the CPU sees it.
 *
 * References: Stride 400 Series Owner's Manual, volume 1; the circuit
 * diagrams of the Stride 440 Winchester board by Tony Duell.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/block/stride_wd.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "trace.h"

/* The registers, from 0xffc400 */
#define REG_PRESET      0x000
#define REG_COUNT       0x040
#define REG_DATA        0x081
#define REG_STATUS      0x0c1
#define REG_SELECT      0x101
#define REG_CONTROL     0x141
#define REG_TAPE        0x181
#define REGS_SIZE       0x1c0

/* The tape registers, from 0xffc780 */
#define TAPE_DATA_OUT   0x1
#define TAPE_LATCH_OUT  0x3
#define TAPE_DATA_IN    0x5
#define TAPE_LATCH_IN   0x7
#define TAPE_PORT       0x9
#define TAPE_CLEAR      0xb
#define TAPE_SIZE       0x40

#define STATUS_SEEKING      0x01
#define STATUS_NOT_TRACK0   0x02
#define STATUS_NO_FAULT     0x04
#define STATUS_NOT_READY    0x08
#define STATUS_CRC_BAD      0x10
#define STATUS_DONE         0x20
#define STATUS_NO_INDEX     0x40

#define CONTROL_OUTWARD     0x01
#define CONTROL_NO_DONE_IRQ 0x02
#define CONTROL_NO_SEEK_IRQ 0x04
#define CONTROL_VERIFY      0x08
#define CONTROL_START       0x10
#define CONTROL_TRANSFER    0x20    /* else step */
#define CONTROL_WRITE       0x40
#define CONTROL_CPU         0x80    /* the buffer is the CPU's */

#define TAPE_NOT_ONLINE     0x04
#define TAPE_NOT_REQUEST    0x08
#define TAPE_NOT_RESET      0x10
#define TAPE_EXCEPTION_IE   0x20
#define TAPE_READY_IE       0x40

#define PORT_NO_EXCEPTION   0x01
#define PORT_NOT_READY      0x02
#define PORT_NO_ACK         0x04
#define PORT_READY_LATCH    0x08
#define PORT_NO_TIMEOUT     0x10
#define PORT_NOT_TO_HOST    0x20
#define PORT_NO_XFER        0x40

#define COUNT_END           0xffff
/* the byte counter starts when the buffer address gets this bit */
#define ADDRESS_COUNTS      0x2000

#define WRITE_DELAY         2
#define SHIP_CYLINDERS      16

#define TRACK_MAGIC         0x53545244  /* "STRD" */

/* Times in microseconds; a turn is 16.7 ms on the real thing */
#define TURN_TIME           16667
#define INDEX_TIME          200
#define TRANSFER_TIME       400
#define SEEK_TIME           300

static StrideWDDrive *stride_wd_drive(StrideWDState *s)
{
    for (int i = 0; i < STRIDE_WD_DRIVES; i++) {
        if (!(s->select & (0x10 << i))) {
            return s->drive[i].heads ? &s->drive[i] : NULL;
        }
    }
    return NULL;
}

static void stride_wd_update_irq(StrideWDState *s)
{
    qemu_set_irq(s->irq[STRIDE_WD_IRQ_DONE],
                 s->count == COUNT_END && !(s->control & CONTROL_NO_DONE_IRQ));
    qemu_set_irq(s->irq[STRIDE_WD_IRQ_SEEK],
                 stride_wd_drive(s) && !s->seeking &&
                 !(s->control & CONTROL_NO_SEEK_IRQ));
}

/* The buffer: five 2 KB chips; the last one has a second address */
static int stride_wd_place(uint16_t address)
{
    address &= 0x3fff;
    if (address >= 0x3800) {
        return address - 0x3800 + 0x2000;
    }
    return address < STRIDE_WD_BUFFER ? address : -1;
}

/* -------- the drive -------- */

static void stride_wd_step(StrideWDState *s)
{
    StrideWDDrive *d = stride_wd_drive(s);
    int steps = 0x10000 - s->count;

    if (d) {
        int cyl = d->cylinder;

        cyl += s->control & CONTROL_OUTWARD ? -steps : steps;
        /* the heads can go past the last cylinder: that is to ship them */
        d->cylinder = MAX(0, MIN(cyl, d->cylinders + SHIP_CYLINDERS));
        trace_stride_wd_seek(d - s->drive, steps,
                             s->control & CONTROL_OUTWARD ? "out" : "in",
                             d->cylinder);
    }
    s->count = COUNT_END;
    s->seeking = true;
    timer_mod(s->seek_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) +
                             SEEK_TIME);
}

static void stride_wd_seek_done(void *opaque)
{
    StrideWDState *s = opaque;

    s->seeking = false;
    stride_wd_update_irq(s);
}

/*
 * The bytes of a transfer have buffer addresses from the preset one until
 * the counter is at its end.  The track has those from 0 on; before them
 * is the preamble.  A write needs WRITE_DELAY counts more: that many bytes
 * are in the shift register and the CRC generator when the counter stops.
 */
static void stride_wd_transfer(void *opaque)
{
    StrideWDState *s = opaque;
    StrideWDDrive *d = stride_wd_drive(s);
    int head = ~s->select & 15;
    int length = ADDRESS_COUNTS + 0x10000 - s->count;
    bool write = s->control & CONTROL_WRITE;
    g_autofree uint8_t *track = g_malloc0(STRIDE_WD_TRACK);
    int64_t offset;
    bool good = false;
    int start = s->address & 0x3fff;
    int end = write ? length - WRITE_DELAY : length;

    if (d && d->cylinder < d->cylinders && head < d->heads &&
        length <= STRIDE_WD_BUFFER) {
        offset = (int64_t)(d->cylinder * d->heads + head) * STRIDE_WD_TRACK;
        if (write) {
            for (int a = start; a != end; a = (a + 1) & 0x3fff) {
                int place = stride_wd_place(a);

                if (place >= 0) {
                    track[place] = s->buffer[place];
                }
            }
            stl_be_p(track + STRIDE_WD_BUFFER, TRACK_MAGIC);
            stl_be_p(track + STRIDE_WD_BUFFER + 4, end);
            good = blk_pwrite(d->conf.blk, offset, STRIDE_WD_TRACK, track,
                              0) >= 0;
        } else {
            good = blk_pread(d->conf.blk, offset, STRIDE_WD_TRACK, track,
                             0) >= 0 &&
                   ldl_be_p(track + STRIDE_WD_BUFFER) == TRACK_MAGIC &&
                   ldl_be_p(track + STRIDE_WD_BUFFER + 4) == end;
            if (!(s->control & CONTROL_VERIFY)) {
                for (int a = start; a != end; a = (a + 1) & 0x3fff) {
                    int place = stride_wd_place(a);

                    if (place >= 0) {
                        s->buffer[place] = track[place];
                    }
                }
            }
        }
    }
    trace_stride_wd_transfer(write ? "write" :
                             s->control & CONTROL_VERIFY ? "verify" : "read",
                             d ? (int)(d - s->drive) : -1,
                             d ? d->cylinder : -1, head, s->address, length,
                             good ? "good" : "bad");
    s->address = length;
    s->crc_bad = !good;
    s->count = COUNT_END;
    stride_wd_update_irq(s);
}

static void stride_wd_control(StrideWDState *s, uint8_t val)
{
    uint8_t old = s->control;

    s->control = val;
    if ((old & CONTROL_TRANSFER) && !(val & CONTROL_TRANSFER)) {
        stride_wd_step(s);
    }
    if (!(old & CONTROL_START) && (val & CONTROL_START) &&
        (val & CONTROL_TRANSFER) && !(val & CONTROL_CPU)) {
        timer_mod(s->timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) +
                            TRANSFER_TIME);
    }
    stride_wd_update_irq(s);
}

static uint8_t stride_wd_status(StrideWDState *s)
{
    StrideWDDrive *d = stride_wd_drive(s);
    uint8_t val = 0x80 | STATUS_NO_FAULT | STATUS_NO_INDEX;

    if (!d) {
        val |= STATUS_SEEKING | STATUS_NOT_TRACK0 | STATUS_NOT_READY;
    } else {
        if (s->seeking) {
            val |= STATUS_SEEKING;
        }
        if (d->cylinder) {
            val |= STATUS_NOT_TRACK0;
        }
        if (qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) % TURN_TIME < INDEX_TIME) {
            val &= ~STATUS_NO_INDEX;
        }
    }
    if (s->crc_bad) {
        val |= STATUS_CRC_BAD;
    }
    if (s->count == COUNT_END) {
        val |= STATUS_DONE;
    }
    return val;
}

/* -------- the tape -------- */

static void stride_wd_update_tape(StrideWDState *s)
{
    if (!(s->tape_control & TAPE_EXCEPTION_IE)) {
        s->tape_exception_latch = false;
    }
    qemu_set_irq(s->irq[STRIDE_WD_IRQ_TAPE_READY],
                 s->tape_ready_latch && (s->tape_control & TAPE_READY_IE));
    qemu_set_irq(s->irq[STRIDE_WD_IRQ_TAPE_EXCEPTION],
                 s->tape_exception_latch);
}

/* The latches take the start of READY and of EXCEPTION */
static void stride_wd_tape_changed(void *opaque)
{
    StrideWDState *s = opaque;

    if (s->tape.ready && !s->tape_was_ready) {
        s->tape_ready_latch = true;
    }
    if (s->tape.exception && !s->tape_was_exception) {
        s->tape_exception_latch = true;
    }
    s->tape_was_ready = s->tape.ready;
    s->tape_was_exception = s->tape.exception;
    stride_wd_update_tape(s);
}

static void stride_wd_tape_control(StrideWDState *s, uint8_t val)
{
    trace_stride_wd_tape_control(val, s->tape_out);
    s->tape_control = val;
    if (s->has_tape) {
        qic02_set_lines(&s->tape, ~s->tape_out, !(val & TAPE_NOT_ONLINE),
                        !(val & TAPE_NOT_REQUEST), !(val & TAPE_NOT_RESET));
        s->tape_was_exception = s->tape.exception;
        s->tape_was_ready = s->tape.ready;
    }
    stride_wd_update_tape(s);
}

static uint8_t stride_wd_tape_port(StrideWDState *s)
{
    uint8_t val = 0x80 | PORT_NO_EXCEPTION | PORT_NOT_READY | PORT_NO_ACK |
                  PORT_NO_TIMEOUT | PORT_NOT_TO_HOST | PORT_NO_XFER;

    if (s->has_tape) {
        if (s->tape.exception) {
            val &= ~PORT_NO_EXCEPTION;
        }
        if (s->tape.ready) {
            val &= ~PORT_NOT_READY;
        }
        if (s->tape.direction) {
            val &= ~PORT_NOT_TO_HOST;
        }
    }
    if (s->tape_ready_latch) {
        val |= PORT_READY_LATCH;
    }
    if (s->tape_timeout) {
        val &= ~PORT_NO_TIMEOUT;
    }
    return val;
}

static uint64_t stride_wd_tape_read(void *opaque, hwaddr addr, unsigned size)
{
    StrideWDState *s = opaque;
    uint8_t val = 0xff;

    switch (addr & 0xf) {
    case TAPE_DATA_IN:
        if (!s->has_tape || !qic02_read_byte(&s->tape, &s->tape_in)) {
            s->tape_timeout = true;
        }
        val = s->tape_in;
        break;
    case TAPE_LATCH_IN:
        if (s->has_tape && s->tape.direction) {
            s->tape_in = ~qic02_bus(&s->tape);
        }
        val = s->tape_in;
        break;
    case TAPE_PORT:
        val = stride_wd_tape_port(s);
        break;
    case TAPE_CLEAR:
        s->tape_ready_latch = false;
        s->tape_timeout = false;
        stride_wd_update_tape(s);
        break;
    default:
        break;
    }
    return val;
}

static void stride_wd_tape_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    StrideWDState *s = opaque;

    switch (addr & 0xf) {
    case TAPE_DATA_OUT:
        s->tape_out = val;
        if (!s->has_tape || !qic02_write_byte(&s->tape, val)) {
            s->tape_timeout = true;
        }
        break;
    case TAPE_LATCH_OUT:
        s->tape_out = val;
        break;
    case TAPE_CLEAR:
        s->tape_ready_latch = false;
        s->tape_timeout = false;
        stride_wd_update_tape(s);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps stride_wd_tape_ops = {
    .read = stride_wd_tape_read,
    .write = stride_wd_tape_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the registers -------- */

static uint64_t stride_wd_read(void *opaque, hwaddr addr, unsigned size)
{
    StrideWDState *s = opaque;
    uint8_t val = 0xff;

    /* a word access is to the odd byte: all but the counters have 8 bits */
    addr |= size == 2;
    switch (addr & 0x1c1) {
    case REG_DATA:
        if (s->control & CONTROL_CPU) {
            int place = stride_wd_place(s->address++);

            val = place < 0 ? 0xff : s->buffer[place];
        }
        break;
    case REG_STATUS:
        val = stride_wd_status(s);
        break;
    default:
        break;
    }
    return size == 2 ? 0xff00 | val : val;
}

static void stride_wd_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    StrideWDState *s = opaque;
    hwaddr reg = addr & 0x1c0;

    if (reg == REG_PRESET || reg == REG_COUNT) {
        /* the CPU gives a byte on both halves of its bus */
        uint16_t word = size == 1 ? val * 0x0101 : val;

        if (reg == REG_PRESET) {
            s->address = word;
            s->crc_bad = true;
        } else {
            s->count = word;
            stride_wd_update_irq(s);
        }
        return;
    }
    addr |= size == 2;
    val &= 0xff;
    switch (addr & 0x1c1) {
    case REG_DATA:
        if (s->control & CONTROL_CPU) {
            int place = stride_wd_place(s->address++);

            if (place >= 0) {
                s->buffer[place] = val;
            }
        }
        break;
    case REG_SELECT:
        s->select = val;
        stride_wd_update_irq(s);
        break;
    case REG_CONTROL:
        stride_wd_control(s, val);
        break;
    case REG_TAPE:
        stride_wd_tape_control(s, val);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps stride_wd_ops = {
    .read = stride_wd_read,
    .write = stride_wd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/* -------- the device -------- */

static void stride_wd_reset_hold(Object *obj, ResetType type)
{
    StrideWDState *s = STRIDE_WD(obj);

    timer_del(s->timer);
    timer_del(s->seek_timer);
    s->select = 0xff;
    s->control = CONTROL_NO_DONE_IRQ | CONTROL_NO_SEEK_IRQ | CONTROL_TRANSFER;
    s->tape_control = TAPE_NOT_ONLINE | TAPE_NOT_REQUEST | TAPE_NOT_RESET;
    s->address = s->count = 0;
    s->crc_bad = s->seeking = false;
    s->tape_ready_latch = s->tape_exception_latch = s->tape_timeout = false;
    if (s->has_tape) {
        device_cold_reset(DEVICE(&s->tape));
    }
    s->tape_was_ready = false;
    s->tape_was_exception = s->has_tape;
    s->tape_exception_latch = false;
    stride_wd_update_irq(s);
    stride_wd_update_tape(s);
}

/* The drives that Stride sold, by the size of the image */
static bool stride_wd_geometry(StrideWDDrive *d, Error **errp)
{
    static const struct {
        uint16_t cylinders, heads;
    } type[] = {
        { 615, 4 }, { 512, 8 }, { 830, 5 }, { 830, 7 }, { 1024, 8 },
        { 830, 10 }, { 918, 15 }, { 1224, 15 },
    };
    int64_t size = blk_getlength(d->conf.blk);
    g_autoptr(GString) sizes = g_string_new(NULL);

    for (int i = 0; i < ARRAY_SIZE(type); i++) {
        int64_t want = (int64_t)type[i].cylinders * type[i].heads *
                       STRIDE_WD_TRACK;

        if (size == want) {
            d->cylinders = type[i].cylinders;
            d->heads = type[i].heads;
            return true;
        }
        g_string_append_printf(sizes, "%s%" PRId64 " (%u cylinders, %u "
                               "heads)", i ? ", " : "", want,
                               type[i].cylinders, type[i].heads);
    }
    error_setg(errp, "the hard disk image has %" PRId64 " bytes, but a "
               "Stride drive has one of these sizes: %s", size, sizes->str);
    return false;
}

static void stride_wd_realize(DeviceState *dev, Error **errp)
{
    StrideWDState *s = STRIDE_WD(dev);

    s->timer = timer_new_us(QEMU_CLOCK_VIRTUAL, stride_wd_transfer, s);
    s->seek_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, stride_wd_seek_done, s);
    for (int i = 0; i < STRIDE_WD_DRIVES; i++) {
        StrideWDDrive *d = &s->drive[i];

        if (!d->conf.blk) {
            continue;
        }
        if (!blkconf_blocksizes(&d->conf, errp) ||
            !blkconf_apply_backend_options(&d->conf, false, false, errp) ||
            !stride_wd_geometry(d, errp)) {
            return;
        }
        trace_stride_wd_drive(i, d->cylinders, d->heads);
    }
    if (s->has_tape) {
        s->tape.changed = stride_wd_tape_changed;
        s->tape.opaque = s;
        qdev_realize(DEVICE(&s->tape), NULL, errp);
    }
}

static void stride_wd_init(Object *obj)
{
    StrideWDState *s = STRIDE_WD(obj);

    memory_region_init_io(&s->mmio, obj, &stride_wd_ops, s, TYPE_STRIDE_WD,
                          REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    memory_region_init_io(&s->tape_mmio, obj, &stride_wd_tape_ops, s,
                          "stride-wd.tape", TAPE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->tape_mmio);
    for (int i = 0; i < STRIDE_WD_IRQS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    object_initialize_child(obj, "tape", &s->tape, TYPE_QIC02_TAPE);
}

static const VMStateDescription vmstate_stride_wd_drive = {
    .name = "stride-wd-drive",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(cylinder, StrideWDDrive),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_stride_wd = {
    .name = TYPE_STRIDE_WD,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(drive, StrideWDState, STRIDE_WD_DRIVES, 1,
                             vmstate_stride_wd_drive, StrideWDDrive),
        VMSTATE_TIMER_PTR(timer, StrideWDState),
        VMSTATE_TIMER_PTR(seek_timer, StrideWDState),
        VMSTATE_UINT8(select, StrideWDState),
        VMSTATE_UINT8(control, StrideWDState),
        VMSTATE_UINT8(tape_control, StrideWDState),
        VMSTATE_UINT16(address, StrideWDState),
        VMSTATE_UINT16(count, StrideWDState),
        VMSTATE_BOOL(crc_bad, StrideWDState),
        VMSTATE_BOOL(seeking, StrideWDState),
        VMSTATE_UINT8_ARRAY(buffer, StrideWDState, STRIDE_WD_BUFFER),
        VMSTATE_UINT8(tape_out, StrideWDState),
        VMSTATE_UINT8(tape_in, StrideWDState),
        VMSTATE_BOOL(tape_ready_latch, StrideWDState),
        VMSTATE_BOOL(tape_exception_latch, StrideWDState),
        VMSTATE_BOOL(tape_timeout, StrideWDState),
        VMSTATE_BOOL(tape_was_ready, StrideWDState),
        VMSTATE_BOOL(tape_was_exception, StrideWDState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property stride_wd_properties[] = {
    DEFINE_PROP_DRIVE("hd0", StrideWDState, drive[0].conf.blk),
    DEFINE_PROP_DRIVE("hd1", StrideWDState, drive[1].conf.blk),
    DEFINE_PROP_DRIVE("hd2", StrideWDState, drive[2].conf.blk),
    DEFINE_PROP_DRIVE("hd3", StrideWDState, drive[3].conf.blk),
    DEFINE_PROP_BOOL("has-tape", StrideWDState, has_tape, true),
};

static void stride_wd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "Stride 400 Winchester and QIC-02 interface";
    dc->realize = stride_wd_realize;
    dc->vmsd = &vmstate_stride_wd;
    dc->user_creatable = false;
    rc->phases.hold = stride_wd_reset_hold;
    device_class_set_props(dc, stride_wd_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo stride_wd_types[] = {
    {
        .name = TYPE_STRIDE_WD,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(StrideWDState),
        .instance_init = stride_wd_init,
        .class_init = stride_wd_class_init,
    },
};

DEFINE_TYPES(stride_wd_types)
