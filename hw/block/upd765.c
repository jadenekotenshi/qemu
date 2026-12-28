/*
 * NEC uPD765 floppy disk controller, without DMA
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * For boards that move each byte with the CPU and that have the drive
 * select, motor and reset in latches of their own (see fdc.c for the
 * controller of a PC).  A sector image: no deleted data, no gaps.
 *
 * Reference: NEC uPD765A data sheet.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/block/upd765.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "trace.h"

enum { PHASE_COMMAND, PHASE_EXECUTION, PHASE_RESULT };

#define MSR_BUSY        0x10
#define MSR_NON_DMA     0x20
#define MSR_TO_CPU      0x40
#define MSR_RQM         0x80

#define CMD_READ_TRACK  0x02
#define CMD_SPECIFY     0x03
#define CMD_SENSE_DRIVE 0x04
#define CMD_WRITE       0x05
#define CMD_READ        0x06
#define CMD_RECALIBRATE 0x07
#define CMD_SENSE_INT   0x08
#define CMD_READ_ID     0x0a
#define CMD_FORMAT      0x0d
#define CMD_SEEK        0x0f

#define ST0_ABNORMAL    0x40
#define ST0_INVALID     0x80
#define ST0_SEEK_END    0x20
#define ST0_EQUIP_CHECK 0x10
#define ST0_NOT_READY   0x08
#define ST1_NO_ADDRESS  0x01
#define ST1_WRITE_PROT  0x02
#define ST1_NO_DATA     0x04
#define ST1_END_OF_CYL  0x80
#define ST2_WRONG_CYL   0x10
#define ST3_TWO_SIDE    0x08
#define ST3_TRACK0      0x10
#define ST3_READY       0x20
#define ST3_WRITE_PROT  0x40

/* Times in microseconds */
#define COMMAND_TIME    200     /* until the first byte of a sector */
#define TC_TIME         2000    /* the wait for TC after the last sector */
#define STEP_TIME       100

static UPD765Drive *upd765_drive(UPD765State *s)
{
    return s->selected < 0 ? NULL : &s->drive[s->selected];
}

static bool upd765_has_medium(UPD765Drive *d)
{
    return d && d->conf.blk && blk_is_inserted(d->conf.blk) && d->sectors;
}

static void upd765_irq(UPD765State *s, bool level)
{
    if (s->irq_level != level) {
        s->irq_level = level;
        qemu_set_irq(s->irq, level);
    }
}

static void upd765_after(UPD765State *s, int us)
{
    timer_mod(s->timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + us);
}

static void upd765_command_phase(UPD765State *s)
{
    s->phase = PHASE_COMMAND;
    s->cmd_pos = s->cmd_len = 0;
}

static void upd765_results(UPD765State *s, int len, bool irq)
{
    s->phase = PHASE_RESULT;
    s->ready = false;
    s->result_len = len;
    s->result_pos = 0;
    upd765_irq(s, irq);
}

/* The end of a command that moves data: the three status bytes and the ID */
static void upd765_end(UPD765State *s, uint8_t st0, uint8_t st1, uint8_t st2)
{
    UPD765Drive *d = upd765_drive(s);
    uint8_t head = s->cmd[1] >> 2 & 1;

    s->result[0] = st0 | (s->cmd[1] & 7);
    s->result[1] = st1;
    s->result[2] = st2;
    if ((s->cmd[0] & 0x1f) == CMD_READ_ID) {
        s->result[3] = d ? d->head_cyl : 0;
        s->result[4] = head;
        /* software counts the sectors: each time the next one of the turn */
        s->result[5] = 1;
        if (upd765_has_medium(d)) {
            s->result[5] += d->next_id % d->sectors;
            d->next_id = s->result[5] % d->sectors;
        }
        s->result[6] = d ? d->size_code : 0;
    } else {
        memcpy(&s->result[3], &s->cmd[2], 4);
    }
    trace_upd765_end(s->result[0], st1, st2, s->result[3], s->result[4],
                     s->result[5]);
    timer_del(s->timer);
    upd765_results(s, 7, true);
}

/* -------- the medium -------- */

static int64_t upd765_offset(UPD765Drive *d, int cyl, int head, int sector)
{
    return ((int64_t)(cyl * d->heads + head) * d->sectors + sector - 1) *
           (128 << d->size_code);
}

/*
 * Check the ID of the next sector of a read or write, and give its place
 * in the image, or -1 after the results of the error.
 */
static int64_t upd765_find(UPD765State *s)
{
    UPD765Drive *d = upd765_drive(s);
    uint8_t head = s->cmd[1] >> 2 & 1;

    if (head >= d->heads || d->head_cyl >= d->cylinders) {
        upd765_end(s, ST0_ABNORMAL, ST1_NO_ADDRESS, 0);
        return -1;
    }
    if (s->cmd[2] != d->head_cyl) {
        upd765_end(s, ST0_ABNORMAL, ST1_NO_DATA, ST2_WRONG_CYL);
        return -1;
    }
    if (s->cmd[3] != head || s->cmd[5] != d->size_code ||
        s->cmd[4] < 1 || s->cmd[4] > d->sectors) {
        upd765_end(s, ST0_ABNORMAL, ST1_NO_DATA, 0);
        return -1;
    }
    return upd765_offset(d, d->head_cyl, head, s->cmd[4]);
}

/* After a sector: the ID of the next one.  False: that was the last. */
static bool upd765_next_sector(UPD765State *s)
{
    if (s->cmd[4] != s->cmd[6]) {
        s->cmd[4]++;
        return true;
    }
    s->cmd[4] = 1;
    if ((s->cmd[0] & 0x80) && !(s->cmd[1] & 4)) {
        /* multi-track: the other side of the same cylinder */
        s->cmd[1] |= 4;
        s->cmd[3] |= 1;
        return true;
    }
    if (s->cmd[0] & 0x80) {
        s->cmd[3] &= ~1;
    }
    s->cmd[2]++;
    return false;
}

/* The next sector of a read or write, or the wait for TC after the last */
static void upd765_start_sector(UPD765State *s)
{
    UPD765Drive *d = upd765_drive(s);
    int64_t offset;

    if ((s->cmd[0] & 0x1f) == CMD_FORMAT) {
        s->buf_len = 4;
        s->buf_pos = 0;
        s->ready = true;
        upd765_irq(s, true);
        return;
    }
    offset = upd765_find(s);
    if (offset < 0) {
        return;
    }
    s->buf_len = 128 << d->size_code;
    s->buf_pos = 0;
    if (s->to_cpu && blk_pread(d->conf.blk, offset, s->buf_len, s->buf,
                               0) < 0) {
        upd765_end(s, ST0_ABNORMAL, ST1_NO_DATA, 0);
        return;
    }
    s->ready = true;
    upd765_irq(s, true);
}

/* A sector is complete: store it, then go on or stop */
static void upd765_finish_sector(UPD765State *s)
{
    UPD765Drive *d = upd765_drive(s);
    int cmd = s->cmd[0] & 0x1f;
    int64_t offset;
    bool more;

    s->ready = false;
    upd765_irq(s, false);
    if (cmd == CMD_FORMAT) {
        /* the ID of a sector came: C, H, R, N */
        if (s->buf[0] != d->head_cyl || s->buf[3] != d->size_code ||
            s->buf[2] < 1 || s->buf[2] > d->sectors ||
            (s->cmd[1] >> 2 & 1) >= d->heads) {
            qemu_log_mask(LOG_UNIMP, "upd765: format with an ID that the "
                          "image cannot hold\n");
        } else {
            g_autofree uint8_t *fill = g_malloc(128 << d->size_code);

            memset(fill, s->cmd[5], 128 << d->size_code);
            blk_pwrite(d->conf.blk,
                       upd765_offset(d, d->head_cyl, s->cmd[1] >> 2 & 1,
                                     s->buf[2]),
                       128 << d->size_code, fill, 0);
        }
        if (--s->cmd[3] == 0 || s->tc) {
            upd765_end(s, 0, 0, 0);
        } else {
            upd765_after(s, 20);
        }
        return;
    }
    if (!s->to_cpu) {
        offset = upd765_find(s);
        if (offset < 0) {
            return;
        }
        if (blk_pwrite(d->conf.blk, offset, s->buf_len, s->buf, 0) < 0) {
            upd765_end(s, ST0_ABNORMAL, ST1_WRITE_PROT, 0);
            return;
        }
    }
    more = upd765_next_sector(s);
    s->buf_len = s->buf_pos = 0;
    if (s->tc) {
        upd765_end(s, 0, 0, 0);
    } else {
        upd765_after(s, more ? 20 : TC_TIME);
        if (!more) {
            /* nothing left: the timer ends the command */
            s->cmd[6] = 0;
        }
    }
}

static void upd765_timer(void *opaque)
{
    UPD765State *s = opaque;
    UPD765Drive *d = upd765_drive(s);

    switch (s->cmd[0] & 0x1f) {
    case CMD_READ:
    case CMD_READ_TRACK:
    case CMD_WRITE:
        if (!upd765_has_medium(d)) {
            return;         /* it waits for an index hole for ever */
        }
        if (!s->cmd[6]) {
            upd765_end(s, ST0_ABNORMAL, ST1_END_OF_CYL, 0);
            return;
        }
        upd765_start_sector(s);
        break;
    case CMD_FORMAT:
        if (upd765_has_medium(d)) {
            upd765_start_sector(s);
        }
        break;
    case CMD_READ_ID:
        if (!upd765_has_medium(d)) {
            return;
        }
        if ((s->cmd[1] >> 2 & 1) >= d->heads ||
            d->head_cyl >= d->cylinders) {
            upd765_end(s, ST0_ABNORMAL, ST1_NO_ADDRESS, 0);
        } else {
            upd765_end(s, 0, 0, 0);
        }
        break;
    case CMD_SEEK:
    case CMD_RECALIBRATE:
        s->seek_done = true;
        upd765_command_phase(s);
        upd765_irq(s, true);
        break;
    default:
        break;
    }
}

/* -------- the commands -------- */

static int upd765_command_length(uint8_t cmd)
{
    switch (cmd & 0x1f) {
    case CMD_READ_TRACK:
    case CMD_READ:
    case CMD_WRITE:
        return 9;
    case CMD_FORMAT:
        return 6;
    case CMD_SPECIFY:
    case CMD_SEEK:
        return 3;
    case CMD_SENSE_DRIVE:
    case CMD_RECALIBRATE:
    case CMD_READ_ID:
        return 2;
    default:
        return 1;
    }
}

static void upd765_execute(UPD765State *s)
{
    UPD765Drive *d = upd765_drive(s);
    int target;

    trace_upd765_command(s->cmd[0], s->cmd_len, s->cmd[1], s->cmd[2],
                         s->cmd[3], s->cmd[4], s->cmd[6]);
    switch (s->cmd[0] & 0x1f) {
    case CMD_SPECIFY:
        upd765_command_phase(s);
        break;
    case CMD_SENSE_DRIVE:
        s->result[0] = (s->cmd[1] & 7) | ST3_READY;
        if (d && !d->head_cyl) {
            s->result[0] |= ST3_TRACK0;
        }
        if (d && d->heads != 1) {
            s->result[0] |= ST3_TWO_SIDE;
        }
        if (upd765_write_protected(s)) {
            s->result[0] |= ST3_WRITE_PROT;
        }
        upd765_results(s, 1, false);
        break;
    case CMD_SENSE_INT:
        if (s->seek_done) {
            s->seek_done = false;
            s->result[0] = s->seek_st0;
            s->result[1] = s->pcn;
            upd765_results(s, 2, false);
        } else {
            s->result[0] = ST0_INVALID;
            upd765_results(s, 1, false);
        }
        break;
    case CMD_RECALIBRATE:
    case CMD_SEEK:
        target = (s->cmd[0] & 0x1f) == CMD_SEEK ? s->cmd[2] : 0;
        s->phase = PHASE_EXECUTION;
        s->ready = false;
        s->seek_st0 = ST0_SEEK_END | (s->cmd[1] & 7);
        if (d) {
            d->head_cyl = target;
        } else if (!target) {
            /* no drive gives the TRACK 0 signal */
            s->seek_st0 |= ST0_ABNORMAL | ST0_EQUIP_CHECK;
        }
        s->pcn = target;
        upd765_after(s, STEP_TIME);
        break;
    case CMD_READ:
    case CMD_READ_TRACK:
    case CMD_READ_ID:
    case CMD_WRITE:
    case CMD_FORMAT:
        s->to_cpu = (s->cmd[0] & 0x1f) != CMD_WRITE &&
                    (s->cmd[0] & 0x1f) != CMD_FORMAT;
        s->phase = PHASE_EXECUTION;
        s->ready = false;
        if (!s->to_cpu && upd765_has_medium(d) && upd765_write_protected(s)) {
            upd765_end(s, ST0_ABNORMAL, ST1_WRITE_PROT, 0);
            break;
        }
        upd765_after(s, COMMAND_TIME);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "upd765: command 0x%02x\n", s->cmd[0]);
        s->result[0] = ST0_INVALID;
        upd765_results(s, 1, false);
        break;
    }
}

static uint8_t upd765_data_read(UPD765State *s)
{
    uint8_t val = 0xff;

    if (s->phase == PHASE_RESULT) {
        upd765_irq(s, false);
        val = s->result[s->result_pos++];
        if (s->result_pos == s->result_len) {
            upd765_command_phase(s);
        }
    } else if (s->phase == PHASE_EXECUTION && s->ready && s->to_cpu) {
        val = s->buf[s->buf_pos++];
        if (s->buf_pos == s->buf_len) {
            upd765_finish_sector(s);
        }
    }
    return val;
}

static void upd765_data_write(UPD765State *s, uint8_t val)
{
    if (s->phase == PHASE_COMMAND && !s->in_reset) {
        if (!s->cmd_pos) {
            s->cmd_len = upd765_command_length(val);
        }
        s->cmd[s->cmd_pos++] = val;
        if (s->cmd_pos == s->cmd_len) {
            upd765_execute(s);
        }
    } else if (s->phase == PHASE_EXECUTION && s->ready && !s->to_cpu) {
        s->buf[s->buf_pos++] = val;
        if (s->buf_pos == s->buf_len) {
            upd765_finish_sector(s);
        }
    }
}

static uint64_t upd765_read(void *opaque, hwaddr addr, unsigned size)
{
    UPD765State *s = opaque;
    uint8_t val;

    if (addr >> s->reg_shift & 1) {
        return upd765_data_read(s);
    }
    if (s->in_reset) {
        return 0;
    }
    switch (s->phase) {
    case PHASE_COMMAND:
        val = MSR_RQM | (s->cmd_pos ? MSR_BUSY : 0);
        break;
    case PHASE_EXECUTION:
        val = MSR_BUSY | MSR_NON_DMA;
        if (s->ready) {
            val |= MSR_RQM | (s->to_cpu ? MSR_TO_CPU : 0);
        }
        break;
    default:
        val = MSR_RQM | MSR_TO_CPU | MSR_BUSY;
        break;
    }
    return val;
}

static void upd765_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    UPD765State *s = opaque;

    if (addr >> s->reg_shift & 1) {
        upd765_data_write(s, val);
    }
}

static const MemoryRegionOps upd765_ops = {
    .read = upd765_read,
    .write = upd765_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the pins -------- */

void upd765_select(UPD765State *s, int drive)
{
    s->selected = drive < UPD765_DRIVES ? drive : -1;
}

void upd765_set_tc(UPD765State *s, bool level)
{
    bool rise = level && !s->tc;

    s->tc = level;
    if (!rise || s->phase != PHASE_EXECUTION) {
        return;
    }
    switch (s->cmd[0] & 0x1f) {
    case CMD_READ:
    case CMD_READ_TRACK:
        /* a sector that began is read to its end, for the check bytes */
        if (s->buf_pos) {
            s->buf_pos = s->buf_len;
            upd765_finish_sector(s);
        } else {
            upd765_end(s, 0, 0, 0);
        }
        break;
    case CMD_WRITE:
        /* the rest of a sector that began gets zeros */
        if (s->buf_pos) {
            memset(s->buf + s->buf_pos, 0, s->buf_len - s->buf_pos);
            s->buf_pos = s->buf_len;
            upd765_finish_sector(s);
        } else {
            upd765_end(s, 0, 0, 0);
        }
        break;
    default:
        break;
    }
}

void upd765_set_reset(UPD765State *s, bool level)
{
    if (level && !s->in_reset) {
        timer_del(s->timer);
        s->seek_done = false;
        s->ready = false;
        upd765_command_phase(s);
        upd765_irq(s, false);
    }
    s->in_reset = level;
}

/* The READY pin: a command that moves data ends when it goes low */
void upd765_set_ready(UPD765State *s, bool level)
{
    if (!level && s->phase == PHASE_EXECUTION &&
        (s->cmd[0] & 0x1f) != CMD_SEEK &&
        (s->cmd[0] & 0x1f) != CMD_RECALIBRATE) {
        upd765_end(s, ST0_ABNORMAL | ST0_NOT_READY, 0, 0);
    }
}

bool upd765_has_disk(UPD765State *s)
{
    return upd765_has_medium(upd765_drive(s));
}

bool upd765_irq_level(UPD765State *s)
{
    return s->irq_level;
}

bool upd765_write_protected(UPD765State *s)
{
    UPD765Drive *d = upd765_drive(s);

    return upd765_has_medium(d) && !blk_is_writable(d->conf.blk);
}

/* -------- the device -------- */

/* The common soft sector formats, by the size of the image */
static bool upd765_guess_format(UPD765Drive *d, int64_t size)
{
    static const struct {
        uint8_t cylinders, heads, sectors, size_code;
    } format[] = {
        { 80, 2, 8, 2 },    /* 640 KB */
        { 80, 2, 9, 2 },
        { 80, 2, 10, 2 },
        { 80, 2, 16, 1 },   /* 640 KB too: not found from the size */
        { 40, 2, 8, 2 },
        { 40, 2, 9, 2 },
        { 40, 1, 8, 2 },
        { 40, 1, 9, 2 },
        { 40, 2, 10, 2 },
        { 80, 2, 15, 2 },
        { 80, 2, 18, 2 },
    };

    d->cylinders = d->heads = d->sectors = d->size_code = 0;
    for (int i = 0; i < ARRAY_SIZE(format); i++) {
        if (size == (int64_t)format[i].cylinders * format[i].heads *
                    format[i].sectors * (128 << format[i].size_code)) {
            d->cylinders = format[i].cylinders;
            d->heads = format[i].heads;
            d->sectors = format[i].sectors;
            d->size_code = format[i].size_code;
            return true;
        }
    }
    return false;
}

static void upd765_change_media(void *opaque, bool load, Error **errp)
{
    UPD765Drive *d = opaque;

    d->sectors = 0;
    if (!load) {
        blk_set_perm(d->conf.blk, 0, BLK_PERM_ALL, &error_abort);
        return;
    }
    if (!upd765_guess_format(d, blk_getlength(d->conf.blk))) {
        error_setg(errp, "the image has the size of no known floppy format");
        return;
    }
    if (!blkconf_apply_backend_options(&d->conf,
                                       !blk_supports_write_perm(d->conf.blk),
                                       false, errp)) {
        d->sectors = 0;
    }
}

static const BlockDevOps upd765_block_ops = {
    .change_media_cb = upd765_change_media,
};

static void upd765_reset_hold(Object *obj, ResetType type)
{
    UPD765State *s = UPD765(obj);

    upd765_set_reset(s, true);
    upd765_set_reset(s, false);
    s->tc = false;
    s->selected = -1;
}

static void upd765_realize(DeviceState *dev, Error **errp)
{
    UPD765State *s = UPD765(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &upd765_ops, s, TYPE_UPD765,
                          2 << s->reg_shift);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    s->timer = timer_new_us(QEMU_CLOCK_VIRTUAL, upd765_timer, s);
    s->selected = -1;
    for (int i = 0; i < UPD765_DRIVES; i++) {
        UPD765Drive *d = &s->drive[i];
        BlockBackend *blk = d->conf.blk;

        if (!blk) {
            /* a drive without a medium, so that one can come later */
            d->conf.blk = blk = blk_new(qemu_get_aio_context(), 0,
                                        BLK_PERM_ALL);
            if (blk_attach_dev(blk, dev) < 0) {
                error_setg(errp, "upd765: no drive %d", i);
                return;
            }
        }
        if (!blkconf_blocksizes(&d->conf, errp) ||
            !blkconf_apply_backend_options(&d->conf,
                                           !blk_supports_write_perm(blk),
                                           false, errp)) {
            return;
        }
        blk_set_dev_ops(blk, &upd765_block_ops, d);
        if (blk_is_inserted(blk) &&
            !upd765_guess_format(d, blk_getlength(blk))) {
            error_setg(errp, "the image of floppy drive %d has the size of "
                       "no known format", i);
            return;
        }
    }
}

static void upd765_init(Object *obj)
{
    UPD765State *s = UPD765(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static int upd765_post_load(void *opaque, int version_id)
{
    UPD765State *s = opaque;

    if (s->cmd_pos >= sizeof(s->cmd) || s->cmd_len > sizeof(s->cmd) ||
        s->result_pos >= sizeof(s->result) || s->selected >= UPD765_DRIVES ||
        s->result_len > sizeof(s->result) || s->buf_len > sizeof(s->buf) ||
        s->buf_pos > s->buf_len) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_upd765_drive = {
    .name = "upd765-drive",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(head_cyl, UPD765Drive),
        VMSTATE_UINT8(next_id, UPD765Drive),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_upd765 = {
    .name = TYPE_UPD765,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = upd765_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(drive, UPD765State, UPD765_DRIVES, 1,
                             vmstate_upd765_drive, UPD765Drive),
        VMSTATE_INT32(selected, UPD765State),
        VMSTATE_TIMER_PTR(timer, UPD765State),
        VMSTATE_UINT8(phase, UPD765State),
        VMSTATE_BOOL(in_reset, UPD765State),
        VMSTATE_BOOL(tc, UPD765State),
        VMSTATE_BOOL(irq_level, UPD765State),
        VMSTATE_BOOL(ready, UPD765State),
        VMSTATE_BOOL(to_cpu, UPD765State),
        VMSTATE_UINT8_ARRAY(cmd, UPD765State, 9),
        VMSTATE_UINT8(cmd_len, UPD765State),
        VMSTATE_UINT8(cmd_pos, UPD765State),
        VMSTATE_UINT8_ARRAY(result, UPD765State, 7),
        VMSTATE_UINT8(result_len, UPD765State),
        VMSTATE_UINT8(result_pos, UPD765State),
        VMSTATE_UINT8(seek_st0, UPD765State),
        VMSTATE_BOOL(seek_done, UPD765State),
        VMSTATE_UINT8(pcn, UPD765State),
        VMSTATE_UINT8_ARRAY(buf, UPD765State, UPD765_MAX_SECTOR),
        VMSTATE_UINT32(buf_len, UPD765State),
        VMSTATE_UINT32(buf_pos, UPD765State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property upd765_properties[] = {
    DEFINE_PROP_DRIVE("fd0", UPD765State, drive[0].conf.blk),
    DEFINE_PROP_DRIVE("fd1", UPD765State, drive[1].conf.blk),
    /* the registers are 1 << reg-shift bytes apart */
    DEFINE_PROP_UINT8("reg-shift", UPD765State, reg_shift, 0),
};

static void upd765_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "NEC uPD765 floppy disk controller";
    dc->realize = upd765_realize;
    dc->vmsd = &vmstate_upd765;
    /* the board has the pins */
    dc->user_creatable = false;
    rc->phases.hold = upd765_reset_hold;
    device_class_set_props(dc, upd765_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo upd765_types[] = {
    {
        .name = TYPE_UPD765,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(UPD765State),
        .instance_init = upd765_init,
        .class_init = upd765_class_init,
    },
};

DEFINE_TYPES(upd765_types)
