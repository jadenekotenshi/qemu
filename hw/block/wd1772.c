/*
 * Western Digital WD1772 floppy disc controller, as in the Acorn
 * Archimedes (A3000, A400 series, A540).
 *
 * Modelled at sector level on plain sector images (ADF): ADFS D/E (800 KB,
 * 5 x 1024), F (1.6 MB, 10 x 1024), L (640 KB, 16 x 256), M and S, and
 * DOS 720 KB.  Data moves one byte per DRQ, at the pace the guest takes
 * it, so a slow FIQ handler never loses a byte.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the WD1772 datasheet and Arculator (wd1770.c, disc_adf.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/block/wd1772.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "trace.h"

#define ST_BUSY      0x01
#define ST_DRQ       0x02    /* type II/III; index pulse in type I */
#define ST_INDEX     0x02
#define ST_LOST      0x04    /* type II/III; track 0 in type I */
#define ST_TRACK0    0x04
#define ST_CRC       0x08
#define ST_RNF       0x10
#define ST_SPINUP    0x20    /* type I; record type in type II */
#define ST_WPROT     0x40
#define ST_MOTOR     0x80

enum {
    OP_NONE,
    OP_TYPE1,
    OP_READ,
    OP_WRITE,
    OP_READADDR,
    OP_WRITETRACK,
};

#define WRITETRACK_BYTES 6250    /* one double density track */

static void wd1772_set_intrq(WD1772State *s, bool level)
{
    s->intrq = level;
    qemu_set_irq(s->intrq_out, level);
}

static void wd1772_set_drq(WD1772State *s, bool level)
{
    if (level) {
        s->status |= ST_DRQ;
    } else {
        s->status &= ~ST_DRQ;
    }
    qemu_set_irq(s->drq_out, level);
}

static WD1772Drive *wd1772_cur(WD1772State *s)
{
    return &s->drives[s->drive];
}

/* A disc is in the drive; it may be blank, or in no format known yet */
static bool wd1772_media(WD1772Drive *d)
{
    return d->blk && blk_is_inserted(d->blk);
}

/* A disc is in the drive and its format is known, so it can be read */
static bool wd1772_has_disc(WD1772Drive *d)
{
    return wd1772_media(d) && d->sectors;
}

/*
 * A track is being formatted: follow it.  Formatting track 0 on side 0
 * starts a new layout from its sector IDs, as on a real disc, which has
 * no size of its own; each later track or side grows the image to match.
 * So a blank (even empty) image becomes whatever the guest formats.
 */
static void wd1772_format_track(WD1772Drive *d, int track, int head,
                                int sectors, int secsize, int first)
{
    int64_t size;

    /*
     * Only layouts the drive and the controller's buffer can hold: these
     * also keep the uint8_t counts from wrapping.
     */
    if (track < 0 || track >= 84 || head < 0 || head > 1 ||
        sectors < 1 || sectors > 64 || secsize < 128 ||
        secsize > WD1772_SECMAX) {
        return;
    }
    if (track == 0 && head == 0) {
        d->sectors = sectors;
        d->secsize = secsize;
        d->first = first;
        d->tracks = d->heads = 1;
    } else if (sectors != d->sectors || secsize != d->secsize) {
        return;
    }
    d->tracks = MAX(d->tracks, track + 1);
    d->heads = MAX(d->heads, head + 1);
    size = (int64_t)d->tracks * d->heads * d->sectors * d->secsize;
    if (blk_getlength(d->blk) != size) {
        Error *err = NULL;

        if (blk_truncate(d->blk, size, true, PREALLOC_MODE_OFF, 0,
                         &err) < 0) {
            /* the disc keeps its old size: it reads as unformatted */
            warn_reportf_err(err, "wd1772: cannot resize the floppy image: ");
            d->sectors = 0;
        }
    }
}

void wd1772_update_ready(WD1772State *s)
{
    WD1772Drive *d = wd1772_cur(s);

    qemu_set_irq(s->ready_out, s->motor && wd1772_media(d));
    /* The drive's disc changed line, for the selected drive */
    qemu_set_irq(s->dskchg_out, d->changed);
}

void wd1772_reset_changed(WD1772State *s)
{
    WD1772Drive *d = wd1772_cur(s);

    if (d && wd1772_media(d)) {
        d->changed = false;
        wd1772_update_ready(s);
    }
}

/* Work out the format of a disc from its size */
static void wd1772_geometry(WD1772Drive *d)
{
    static const struct {
        int64_t size;
        uint8_t tracks, heads, sectors, first;
        uint16_t secsize;
    } formats[] = {
        { 819200,  80, 2,  5, 0, 1024 },   /* ADFS D and E */
        { 1638400, 80, 2, 10, 0, 1024 },   /* ADFS F */
        { 655360,  80, 2, 16, 0,  256 },   /* ADFS L */
        { 327680,  80, 1, 16, 0,  256 },   /* ADFS M */
        { 163840,  40, 1, 16, 0,  256 },   /* ADFS S */
        { 737280,  80, 2,  9, 1,  512 },   /* DOS 720 KB */
        { 1474560, 80, 2, 18, 1,  512 },   /* DOS 1.44 MB */
        { 1228800, 80, 2, 15, 1,  512 },   /* DOS 1.2 MB (5.25") */
        /*
         * 360 KB: the Atari ST's single-sided 80 tracks.  DOS's 40-track
         * 360 KB is the same size, but its double-stepped tracks do not
         * work in this model.
         */
        { 368640,  80, 1,  9, 1,  512 },
    };
    int64_t size;

    d->sectors = 0;
    if (!d->blk || !blk_is_inserted(d->blk)) {
        return;
    }
    size = blk_getlength(d->blk);
    for (int i = 0; i < ARRAY_SIZE(formats); i++) {
        if (formats[i].size == size) {
            d->tracks = formats[i].tracks;
            d->heads = formats[i].heads;
            d->sectors = formats[i].sectors;
            d->first = formats[i].first;
            d->secsize = formats[i].secsize;
            return;
        }
    }
    if (size) {
        /* an empty image is a blank disc, waiting to be formatted */
        warn_report("wd1772: unknown floppy image size %" PRId64, size);
    }
}

/* Byte offset of a sector in the image, or -1 if it is not there */
static int64_t wd1772_offset(WD1772Drive *d, int track, int head, int id)
{
    int sec = id - d->first;

    if (!d->sectors || track >= d->tracks || head >= d->heads ||
        sec < 0 || sec >= d->sectors) {
        return -1;
    }
    return ((int64_t)(track * d->heads + head) * d->sectors + sec) *
           d->secsize;
}

static void wd1772_done(WD1772State *s, uint8_t status)
{
    trace_wd1772_done(status);
    s->op = OP_NONE;
    s->status = status;
    wd1772_set_drq(s, false);
    timer_del(s->timer);
    wd1772_set_intrq(s, true);
}

static void wd1772_after(WD1772State *s, int64_t us)
{
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + us * SCALE_US);
}

/* Start the next sector of a read or write */
static void wd1772_start_sector(WD1772State *s)
{
    WD1772Drive *d = wd1772_cur(s);
    int64_t off = wd1772_offset(d, d->track, s->side, s->sector);

    if (!wd1772_has_disc(d) || off < 0 || s->track != d->track) {
        /* Record not found, after the controller gives up */
        s->op = OP_NONE;
        s->pending = ST_MOTOR | ST_RNF;
        wd1772_after(s, 20000);
        return;
    }
    s->buf_len = d->secsize;
    s->buf_pos = 0;
    s->offset = off;
    if (s->op == OP_READ) {
        if (blk_pread(d->blk, off, d->secsize, s->buf, 0) < 0) {
            s->op = OP_NONE;
            s->pending = ST_MOTOR | ST_CRC;
            wd1772_after(s, 1000);
            return;
        }
    }
    wd1772_after(s, 200);
}

static void wd1772_timer_cb(void *opaque)
{
    WD1772State *s = opaque;
    WD1772Drive *d = wd1772_cur(s);

    switch (s->op) {
    case OP_NONE:
        /* a delayed completion */
        wd1772_done(s, s->pending);
        break;
    case OP_TYPE1:
        wd1772_done(s, ST_MOTOR | ST_SPINUP |
                    (d->track == 0 ? ST_TRACK0 : 0) |
                    (d->blk && !blk_is_writable(d->blk) ? ST_WPROT : 0));
        break;
    case OP_READ:
    case OP_READADDR:
        if (s->buf_pos < s->buf_len) {
            s->data = s->buf[s->buf_pos++];
            wd1772_set_drq(s, true);
        }
        break;
    case OP_WRITE:
    case OP_WRITETRACK:
        wd1772_set_drq(s, true);
        break;
    }
}

/* The guest has taken (read) or given (write) one byte */
static void wd1772_byte_done(WD1772State *s)
{
    WD1772Drive *d = wd1772_cur(s);

    wd1772_set_drq(s, false);
    /*
     * The drive is the one selected now: if the guest has selected one
     * with no disc in the middle of a write, the write fails.
     */
    if ((s->op == OP_WRITE || s->op == OP_WRITETRACK) && !wd1772_media(d)) {
        wd1772_done(s, ST_MOTOR | ST_RNF);
        return;
    }
    switch (s->op) {
    case OP_READ:
        if (s->buf_pos < s->buf_len) {
            wd1772_after(s, 16);
        } else if (s->cmd & 0x10) {
            s->sector++;
            wd1772_start_sector(s);
        } else {
            wd1772_done(s, ST_MOTOR);
        }
        break;
    case OP_READADDR:
        if (s->buf_pos < s->buf_len) {
            wd1772_after(s, 16);
        } else {
            wd1772_done(s, ST_MOTOR);
        }
        break;
    case OP_WRITE:
        s->buf[s->buf_pos++] = s->data;
        if (s->buf_pos < s->buf_len) {
            wd1772_after(s, 16);
            break;
        }
        if (blk_pwrite(d->blk, s->offset, s->buf_len, s->buf, 0) < 0) {
            wd1772_done(s, ST_MOTOR | ST_CRC);
        } else if (s->cmd & 0x10) {
            s->sector++;
            wd1772_start_sector(s);
        } else {
            wd1772_done(s, ST_MOTOR);
        }
        break;
    case OP_WRITETRACK:
        if (s->buf_pos < sizeof(s->buf)) {
            s->buf[s->buf_pos] = s->data;
        }
        s->buf_pos++;
        if (s->buf_pos < WRITETRACK_BYTES) {
            wd1772_after(s, 16);
            break;
        }
        /*
         * The track is written: find each ID field (F5 F5 F5 FE C H R N)
         * and the data field after it (F5 F5 F5 FB, then the data).  The
         * IDs say what format this is: follow it first.
         */
        {
            int ids = 0, first = 255, size = 0;

            for (int i = 3; i < sizeof(s->buf) - 4; i++) {
                if (s->buf[i - 1] == 0xf5 && s->buf[i - 2] == 0xf5 &&
                    s->buf[i] == 0xfe) {
                    ids++;
                    first = MIN(first, s->buf[i + 3]);
                    size = 128 << (s->buf[i + 4] & 3);
                    i += 4;
                }
            }
            if (ids) {
                wd1772_format_track(d, d->track, s->side, ids, size, first);
            }
        }
        for (int i = 3, id = -1, n = 0; i < sizeof(s->buf) - 4; i++) {
            bool mark = s->buf[i - 1] == 0xf5 && s->buf[i - 2] == 0xf5;

            if (mark && s->buf[i] == 0xfe) {
                id = s->buf[i + 3];
                n = 128 << (s->buf[i + 4] & 3);
                i += 4;
            } else if (mark && s->buf[i] == 0xfb && id >= 0) {
                int64_t off = wd1772_offset(d, d->track, s->side, id);

                if (off >= 0 && n == d->secsize &&
                    i + 1 + n <= sizeof(s->buf)) {
                    blk_pwrite(d->blk, off, n, &s->buf[i + 1], 0);
                }
                i += n;
                id = -1;
            }
        }
        wd1772_done(s, ST_MOTOR);
        break;
    default:
        break;
    }
}

static void wd1772_command(WD1772State *s, uint8_t cmd)
{
    WD1772Drive *d = wd1772_cur(s);
    int t;

    wd1772_set_intrq(s, false);
    trace_wd1772_command(cmd, s->drive, s->side, d->track, s->track,
                         s->sector, s->data);

    if ((cmd & 0xf0) == 0xd0) {
        /* Force interrupt: the status reads as type I afterwards */
        s->cmd = 0;
        timer_del(s->timer);
        wd1772_set_drq(s, false);
        s->op = OP_NONE;
        s->status = ST_MOTOR | (d->track == 0 ? ST_TRACK0 : 0);
        if (cmd & 0x08) {
            wd1772_set_intrq(s, true);
        }
        return;
    }
    if (s->status & ST_BUSY) {
        return;
    }
    s->cmd = cmd;
    s->status = ST_BUSY | ST_MOTOR;
    wd1772_set_drq(s, false);

    if (!(cmd & 0x80)) {
        /* Type I: restore, seek, step */
        s->old_track = d->track;
        switch (cmd >> 5) {
        case 0:
            if (cmd & 0x10) {           /* seek */
                t = s->data;
            } else {                    /* restore */
                t = 0;
                s->track = 0;
            }
            s->stepdir = t > d->track ? 1 : -1;
            d->track = t;
            if (cmd & 0x10) {
                s->track = t;
            }
            break;
        default:
            if ((cmd >> 5) == 2) {
                s->stepdir = 1;
            } else if ((cmd >> 5) == 3) {
                s->stepdir = -1;
            }
            t = d->track + s->stepdir;
            d->track = MAX(0, MIN(t, 83));
            if (cmd & 0x10) {
                s->track += s->stepdir;
            }
            break;
        }
        /* Moving the head with a disc in the drive resets disc changed */
        if (wd1772_media(d) && d->changed && d->track != s->old_track) {
            d->changed = false;
            wd1772_update_ready(s);
        }
        s->op = OP_TYPE1;
        wd1772_after(s, 500);
        return;
    }

    switch (cmd >> 4) {
    case 0x8: case 0x9:                 /* read sector */
        s->op = OP_READ;
        wd1772_start_sector(s);
        break;
    case 0xa: case 0xb:                 /* write sector */
        if (d->blk && !blk_is_writable(d->blk)) {
            s->op = OP_NONE;
            s->pending = ST_MOTOR | ST_WPROT;
            wd1772_after(s, 200);
            break;
        }
        s->op = OP_WRITE;
        wd1772_start_sector(s);
        break;
    case 0xc:                           /* read address */
        if (!wd1772_has_disc(d) || d->track >= d->tracks) {
            s->op = OP_NONE;
            s->pending = ST_MOTOR | ST_RNF;
            wd1772_after(s, 20000);
            break;
        }
        {
            /*
             * The next ID field to come under the head: the disc turns
             * once in 200 ms (300 rpm), the sectors spread evenly from
             * the index pulse.  ADFS counts the IDs it sees in one turn
             * to tell the format, so they must come at that pace.
             */
            int64_t pos = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
                           SCALE_US) % 200000;
            int64_t slot = 200000 / d->sectors;
            int64_t next = pos / slot + 1;

            s->op = OP_READADDR;
            s->buf[0] = d->track;
            s->buf[1] = s->side;
            s->buf[2] = d->first + next % d->sectors;
            s->buf[3] = ctz32(d->secsize >> 7);
            s->buf[4] = s->buf[5] = 0;
            s->buf_len = 6;
            s->buf_pos = 0;
            s->sector = d->track;
            wd1772_after(s, next * slot - pos);
        }
        break;
    case 0xf:                           /* write track */
        if (!wd1772_media(d) || !blk_is_writable(d->blk)) {
            s->op = OP_NONE;
            s->pending = ST_MOTOR | (wd1772_media(d) ? ST_WPROT : ST_RNF);
            wd1772_after(s, 200);
            break;
        }
        s->op = OP_WRITETRACK;
        memset(s->buf, 0, sizeof(s->buf));
        s->buf_pos = 0;
        wd1772_after(s, 200);
        break;
    default:                            /* read track: not supported */
        qemu_log_mask(LOG_UNIMP, "wd1772: command 0x%02x\n", cmd);
        s->op = OP_NONE;
        s->pending = ST_MOTOR | ST_RNF;
        wd1772_after(s, 200);
        break;
    }
}

uint8_t wd1772_read(WD1772State *s, unsigned reg)
{
    switch (reg & 3) {
    case 0: {
        uint8_t st = s->status;
        WD1772Drive *d = wd1772_cur(s);

        wd1772_set_intrq(s, false);
        if (!(st & ST_BUSY) || s->op == OP_TYPE1) {
            /* Type I status: track 0, index pulses, write protect */
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

            if (s->op == OP_NONE && !(s->cmd & 0x80)) {
                st &= ~(ST_INDEX | ST_TRACK0);
                st |= d->track == 0 ? ST_TRACK0 : 0;
                if (wd1772_media(d) && s->motor &&
                    (now / SCALE_MS) % 200 < 4) {
                    st |= ST_INDEX;
                }
            }
        }
        return st;
    }
    case 1:
        return s->track;
    case 2:
        return s->sector;
    default:
        if (s->status & ST_DRQ) {
            uint8_t v = s->data;

            wd1772_byte_done(s);
            return v;
        }
        return s->data;
    }
}

void wd1772_write(WD1772State *s, unsigned reg, uint8_t val)
{
    switch (reg & 3) {
    case 0:
        wd1772_command(s, val);
        break;
    case 1:
        s->track = val;
        break;
    case 2:
        s->sector = val;
        break;
    default:
        s->data = val;
        if ((s->status & ST_DRQ) &&
            (s->op == OP_WRITE || s->op == OP_WRITETRACK)) {
            wd1772_byte_done(s);
        }
        break;
    }
}

void wd1772_select(WD1772State *s, int drive, int side, bool motor)
{
    if (drive >= 0 && drive < WD1772_DRIVES) {
        s->drive = drive;
    }
    s->side = side;
    s->motor = motor;
    trace_wd1772_select(drive, side, motor);
    wd1772_update_ready(s);
}

static void wd1772_change_cb(void *opaque, bool load, Error **errp)
{
    WD1772Drive *d = opaque;

    if (!load) {
        blk_set_perm(d->blk, 0, BLK_PERM_ALL, &error_abort);
    } else {
        uint64_t perm = BLK_PERM_CONSISTENT_READ;

        if (blk_supports_write_perm(d->blk)) {
            perm |= BLK_PERM_WRITE | BLK_PERM_RESIZE;
        }
        if (blk_set_perm(d->blk, perm, BLK_PERM_ALL, errp) < 0) {
            return;
        }
    }
    wd1772_geometry(d);
    d->changed = true;
    wd1772_update_ready(d->ctrl);
}

static const BlockDevOps wd1772_block_ops = {
    .change_media_cb = wd1772_change_cb,
};

static void wd1772_reset(DeviceState *dev)
{
    WD1772State *s = WD1772(dev);

    timer_del(s->timer);
    s->op = OP_NONE;
    s->status = 0;
    s->cmd = 0;
    s->track = s->sector = s->data = 0;
    s->stepdir = 1;
    wd1772_set_drq(s, false);
    wd1772_set_intrq(s, false);
    wd1772_update_ready(s);
}

static void wd1772_realize(DeviceState *dev, Error **errp)
{
    WD1772State *s = WD1772(dev);

    for (int i = 0; i < s->ndrives && i < WD1772_DRIVES; i++) {
        WD1772Drive *d = &s->drives[i];
        uint64_t perm = BLK_PERM_CONSISTENT_READ;

        d->ctrl = s;
        if (!d->blk) {
            continue;
        }
        if (blk_is_inserted(d->blk)) {
            if (blk_supports_write_perm(d->blk)) {
                perm |= BLK_PERM_WRITE | BLK_PERM_RESIZE;
            }
            if (blk_set_perm(d->blk, perm, BLK_PERM_ALL, errp) < 0) {
                return;
            }
        }
        blk_set_dev_ops(d->blk, &wd1772_block_ops, d);
        wd1772_geometry(d);
        d->changed = true;    /* as a drive reports at power on */
    }

    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->drq_out);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->intrq_out);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->ready_out);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->dskchg_out);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wd1772_timer_cb, s);
}

static const VMStateDescription vmstate_wd1772_drive = {
    .name = "wd1772-drive",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(track, WD1772Drive),
        VMSTATE_BOOL(changed, WD1772Drive),
        VMSTATE_END_OF_LIST()
    }
};

/* A saved state is the guest's to shape: keep its indices in range */
static int wd1772_post_load(void *opaque, int version_id)
{
    WD1772State *s = opaque;

    if (s->drive < 0 || s->drive >= WD1772_DRIVES ||
        s->buf_len > sizeof(s->buf) || s->buf_pos > WRITETRACK_BYTES) {
        return -EINVAL;
    }
    for (int i = 0; i < WD1772_DRIVES; i++) {
        if (s->drives[i].track < 0 || s->drives[i].track > 83) {
            return -EINVAL;
        }
    }

    return 0;
}

static const VMStateDescription vmstate_wd1772 = {
    .name = "wd1772",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = wd1772_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(cmd, WD1772State),
        VMSTATE_UINT8(status, WD1772State),
        VMSTATE_UINT8(track, WD1772State),
        VMSTATE_UINT8(sector, WD1772State),
        VMSTATE_UINT8(data, WD1772State),
        VMSTATE_UINT8(pending, WD1772State),
        VMSTATE_INT32(op, WD1772State),
        VMSTATE_INT32(stepdir, WD1772State),
        VMSTATE_INT32(drive, WD1772State),
        VMSTATE_INT32(side, WD1772State),
        VMSTATE_BOOL(motor, WD1772State),
        VMSTATE_BOOL(intrq, WD1772State),
        VMSTATE_UINT8_ARRAY(buf, WD1772State, WD1772_BUF),
        VMSTATE_UINT32(buf_pos, WD1772State),
        VMSTATE_UINT32(buf_len, WD1772State),
        VMSTATE_INT64(offset, WD1772State),
        VMSTATE_STRUCT_ARRAY(drives, WD1772State, WD1772_DRIVES, 1,
                             vmstate_wd1772_drive, WD1772Drive),
        VMSTATE_TIMER_PTR(timer, WD1772State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property wd1772_properties[] = {
    DEFINE_PROP_DRIVE("drive0", WD1772State, drives[0].blk),
    DEFINE_PROP_DRIVE("drive1", WD1772State, drives[1].blk),
    DEFINE_PROP_DRIVE("drive2", WD1772State, drives[2].blk),
    DEFINE_PROP_DRIVE("drive3", WD1772State, drives[3].blk),
    DEFINE_PROP_INT32("drives", WD1772State, ndrives, 2),
};

static void wd1772_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = wd1772_realize;
    device_class_set_legacy_reset(dc, wd1772_reset);
    dc->vmsd = &vmstate_wd1772;
    device_class_set_props(dc, wd1772_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo wd1772_info = {
    .name = TYPE_WD1772,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(WD1772State),
    .class_init = wd1772_class_init,
};

static void wd1772_register_types(void)
{
    type_register_static(&wd1772_info);
}

type_init(wd1772_register_types)
