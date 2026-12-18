/*
 * Atari ST DMA chip, WD1772 floppy controller and ACSI port
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The registers of the ST DMA chip and the WD1772, after Hatari's fdc.c
 * (GPLv2+). Floppy drive A is there and empty, and the ACSI port has no
 * devices: TOS finds no boot floppy and goes on to the SCSI disks.
 *
 *   0xff8604  word  FDC or ACSI register, or the sector count (by mode)
 *   0xff8606  word  DMA status (read), mode (write)
 *   0xff8609  byte  DMA address, high, mid and low at 0x09, 0x0b, 0x0d
 *   0xff860e  word  floppy density (TT and Falcon)
 *
 * GPIO out "irq": the FDC's INTRQ, active high (MFP GPIP5 is active low).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/m68k/atari.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariFDCState, ATARI_FDC)

#define MODE_A0         0x0002
#define MODE_A1         0x0004
#define MODE_HDC        0x0008
#define MODE_SECCNT     0x0010
#define MODE_WRITE      0x0100

#define ST_BUSY         0x01
#define ST_TR00         0x04
#define ST_RNF          0x10
#define ST_SPINUP       0x20
#define ST_MOTOR        0x80

struct AtariFDCState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    qemu_irq irq;
    QEMUTimer *timer;

    uint16_t mode;
    uint16_t sector_count;
    uint16_t dma_status;
    uint32_t dma_addr;
    uint16_t density;
    /* WD1772 */
    uint8_t status, track, sector, data, cmd;
    uint8_t head;       /* where the head is */
    bool intrq;
};

static void fdc_set_intrq(AtariFDCState *s, bool on)
{
    s->intrq = on;
    qemu_set_irq(s->irq, on);
}

/* a command ends */
static void fdc_done(void *opaque)
{
    AtariFDCState *s = opaque;

    s->status &= ~ST_BUSY;
    fdc_set_intrq(s, true);
}

static void fdc_command(AtariFDCState *s, uint8_t cmd)
{
    int64_t delay = 1000000;    /* 1 ms */
    int step = 0;

    s->cmd = cmd;
    fdc_set_intrq(s, false);
    if ((cmd & 0xf0) == 0xd0) {
        /* force interrupt: ends the command now, INTRQ with I3 */
        timer_del(s->timer);
        s->status &= ~ST_BUSY;
        if (cmd & 0x08) {
            fdc_set_intrq(s, true);
        }
        return;
    }
    if (!(cmd & 0x80)) {
        /* type I: restore, seek, step */
        switch (cmd >> 5) {
        case 0:
            if (cmd & 0x10) {
                s->head = s->data;      /* seek */
            } else {
                s->head = 0;            /* restore */
            }
            s->track = s->head;
            break;
        case 1:
            step = 0;                   /* step: same direction, no change */
            break;
        case 2:
            step = 1;
            break;
        case 3:
            step = -1;
            break;
        }
        if (step) {
            s->head = MAX(0, MIN(s->head + step, 85));
            if (cmd & 0x10) {
                s->track = s->head;
            }
        }
        s->status = ST_MOTOR | ST_SPINUP | ST_BUSY |
                    (s->head == 0 ? ST_TR00 : 0);
    } else {
        /* type II and III: no disk, so record not found */
        s->status = ST_MOTOR | ST_BUSY | ST_RNF;
        delay = 20000000;
    }
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
}

static uint16_t fdc_data_read(AtariFDCState *s)
{
    if (s->mode & MODE_SECCNT) {
        return s->sector_count;
    }
    if (s->mode & MODE_HDC) {
        return 0xff;    /* no ACSI device answers */
    }
    switch (s->mode & (MODE_A0 | MODE_A1)) {
    case 0:
        fdc_set_intrq(s, false);
        return s->status;
    case MODE_A0:
        return s->track;
    case MODE_A1:
        return s->sector;
    default:
        return s->data;
    }
}

static void fdc_data_write(AtariFDCState *s, uint16_t val)
{
    if (s->mode & MODE_SECCNT) {
        s->sector_count = val & 0xff;
        return;
    }
    if (s->mode & MODE_HDC) {
        qemu_log_mask(LOG_UNIMP, "atari-fdc: ACSI byte 0x%02x (no device)\n",
                      val & 0xff);
        return;
    }
    switch (s->mode & (MODE_A0 | MODE_A1)) {
    case 0:
        fdc_command(s, val);
        break;
    case MODE_A0:
        s->track = val;
        break;
    case MODE_A1:
        s->sector = val;
        break;
    default:
        s->data = val;
        break;
    }
}

/* the bytes that answer; the others give a bus error */
static bool fdc_io_ok(hwaddr a)
{
    return a >= 4 && a <= 0x0f;
}

static uint8_t fdc_byte_read(AtariFDCState *s, hwaddr a)
{
    uint16_t w;

    switch (a) {
    case 4:
    case 5:
        w = fdc_data_read(s);
        return a == 4 ? w >> 8 : w;
    case 6:
        return 0;
    case 7:
        return s->dma_status | (s->sector_count ? 2 : 0);
    case 9:
        return s->dma_addr >> 16;
    case 0x0b:
        return s->dma_addr >> 8;
    case 0x0d:
        return s->dma_addr;
    case 0x0e:
        return s->density >> 8;
    case 0x0f:
        return s->density;
    }
    return 0xff;
}

static MemTxResult fdc_read(void *opaque, hwaddr addr, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    AtariFDCState *s = opaque;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        if (!fdc_io_ok(addr + i)) {
            return MEMTX_DECODE_ERROR;
        }
    }
    if (size >= 2 && addr == 4) {
        /* a word read of the data register reads the chip once */
        v = fdc_data_read(s);
        if (size == 4) {
            v = (v << 16) | (fdc_byte_read(s, 6) << 8) | fdc_byte_read(s, 7);
        }
        *data = v;
        return MEMTX_OK;
    }
    for (unsigned i = 0; i < size; i++) {
        v = (v << 8) | fdc_byte_read(s, addr + i);
    }
    *data = v;
    return MEMTX_OK;
}

static void fdc_word_write(AtariFDCState *s, hwaddr a, uint16_t val)
{
    switch (a) {
    case 4:
        fdc_data_write(s, val);
        break;
    case 6:
        if ((val ^ s->mode) & MODE_WRITE) {
            /* toggling the direction resets the DMA status */
            s->dma_status = 1;
            s->sector_count = 0;
        }
        s->mode = val;
        break;
    case 0x0e:
        s->density = val;
        break;
    }
}

static MemTxResult fdc_write(void *opaque, hwaddr addr, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    AtariFDCState *s = opaque;

    for (unsigned i = 0; i < size; i++) {
        if (!fdc_io_ok(addr + i)) {
            return MEMTX_DECODE_ERROR;
        }
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;
        uint8_t b = data >> (8 * (size - 1 - i));

        switch (a) {
        case 4:
        case 6:
        case 0x0e:
            if (size - i >= 2) {
                fdc_word_write(s, a, (b << 8) | (uint8_t)(data >>
                               (8 * (size - 2 - i))));
                i++;
            } else {
                fdc_word_write(s, a, b);
            }
            break;
        case 5:
        case 7:
        case 0x0f:
            fdc_word_write(s, a - 1, b);
            break;
        case 9:
            s->dma_addr = (s->dma_addr & 0x00ffff) | (b << 16);
            break;
        case 0x0b:
            s->dma_addr = (s->dma_addr & 0xff00ff) | (b << 8);
            break;
        case 0x0d:
            s->dma_addr = (s->dma_addr & 0xffff00) | (b & 0xfe);
            break;
        }
    }
    return MEMTX_OK;
}

static const MemoryRegionOps fdc_ops = {
    .read_with_attrs = fdc_read,
    .write_with_attrs = fdc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void fdc_reset(DeviceState *dev)
{
    AtariFDCState *s = ATARI_FDC(dev);

    timer_del(s->timer);
    s->mode = 0;
    s->sector_count = 0;
    s->dma_status = 1;
    s->dma_addr = 0;
    s->density = 0;
    s->status = 0;
    s->track = s->sector = s->data = 0;
    s->head = 0;
    fdc_set_intrq(s, false);
}

static void fdc_init(Object *obj)
{
    AtariFDCState *s = ATARI_FDC(obj);

    memory_region_init_io(&s->mr, obj, &fdc_ops, s, "atari-fdc", 0x10);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    qdev_init_gpio_out_named(DEVICE(obj), &s->irq, "irq", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fdc_done, s);
}

static const VMStateDescription vmstate_fdc = {
    .name = "atari-fdc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(mode, AtariFDCState),
        VMSTATE_UINT16(sector_count, AtariFDCState),
        VMSTATE_UINT16(dma_status, AtariFDCState),
        VMSTATE_UINT32(dma_addr, AtariFDCState),
        VMSTATE_UINT16(density, AtariFDCState),
        VMSTATE_UINT8(status, AtariFDCState),
        VMSTATE_UINT8(track, AtariFDCState),
        VMSTATE_UINT8(sector, AtariFDCState),
        VMSTATE_UINT8(data, AtariFDCState),
        VMSTATE_UINT8(cmd, AtariFDCState),
        VMSTATE_UINT8(head, AtariFDCState),
        VMSTATE_BOOL(intrq, AtariFDCState),
        VMSTATE_TIMER_PTR(timer, AtariFDCState),
        VMSTATE_END_OF_LIST()
    }
};

static void fdc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, fdc_reset);
    dc->vmsd = &vmstate_fdc;
    dc->desc = "Atari ST DMA, WD1772 and ACSI";
}

static const TypeInfo fdc_info = {
    .name = TYPE_ATARI_FDC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariFDCState),
    .instance_init = fdc_init,
    .class_init = fdc_class_init,
};

static void fdc_register_types(void)
{
    type_register_static(&fdc_info);
}

type_init(fdc_register_types)
