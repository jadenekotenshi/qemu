/*
 * NEC uPD72065 floppy disc controller (a uPD765A with the PC/AT DOR and
 * DIR registers), as in the Chips and Technologies 82C710/82C711, with
 * the 82077's CONFIGURE, PERPENDICULAR, VERSION, LOCK and DUMPREG as the
 * SMC FDC37C665 has them.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A sector-level model.  Discs are raw images; the format follows from
 * the size, so ADFS D/E/F discs (1024-byte sectors) work as well as DOS
 * ones.  Data moves one byte per DMA acknowledge, as on the Acorn A5000,
 * whose FIQ handler reads or writes each byte at the DACK address and
 * gives terminal count on the last one; with SPECIFY's ND bit it moves
 * through the data register instead.
 *
 * The index output pulses low for 2 ms each turn (200 ms) of a disc in
 * the selected drive with its motor on: RISC OS's ADFS counts these to
 * see that a disc is there.
 *
 * Registers: 2 DOR (drive select, reset, DMA and IRQ enable, motors),
 * 4 MSR (read) and data rate select (write), 5 data, 7 DIR (disc changed,
 * read) and configuration control (write).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "hw/block/upd72065.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "trace.h"

enum {
    PH_CMD,
    PH_EXEC,
    PH_RESULT,
};

enum {
    OP_NONE,
    OP_READ,
    OP_WRITE,
    OP_FORMAT,
    OP_READID,
};

#define MSR_RQM 0x80
#define MSR_DIO 0x40
#define MSR_NDM 0x20
#define MSR_CB  0x10

#define ST0_AT  0x40            /* abnormal termination */
#define ST0_IC  0x80            /* invalid command */
#define ST0_SE  0x20            /* seek end */
#define ST0_EC  0x10            /* equipment check */
#define ST1_EN  0x80            /* end of cylinder */
#define ST1_ND  0x04            /* no data */
#define ST1_NW  0x02            /* write protected */
#define ST1_MA  0x01            /* missing address mark */
#define ST2_WC  0x10            /* wrong cylinder */

#define DOR_RESET  0x04         /* low resets */
#define DOR_DMAEN  0x08

static void upd72065_geometry(UPD72065Drive *d)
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
        warn_report("upd72065: unknown floppy image size %" PRId64, size);
    }
}

/* A disc is in the drive; it may be blank, or in no format known yet */
static bool upd72065_media(UPD72065Drive *d)
{
    return d->blk && blk_is_inserted(d->blk);
}

/* A disc is in the drive and its format is known, so it can be read */
static bool upd72065_has_disc(UPD72065Drive *d)
{
    return upd72065_media(d) && d->sectors;
}

/*
 * A track is being formatted: follow it.  Formatting track 0 on side 0
 * starts a new layout from its sector IDs, as on a real disc, which has
 * no size of its own; each later track or side grows the image to match.
 * So a blank (even empty) image becomes whatever the guest formats.
 */
static void upd72065_format_track(UPD72065Drive *d, int track, int head,
                                  int sectors, int secsize, int first)
{
    int64_t size;

    /*
     * Only layouts the drive and the controller's buffer can hold: these
     * also keep the uint8_t counts from wrapping.
     */
    if (track < 0 || track >= 84 || head < 0 || head > 1 ||
        sectors < 1 || sectors > 64 || secsize < 128 ||
        secsize > UPD72065_SECMAX) {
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
            warn_reportf_err(err, "upd72065: cannot resize the floppy image: ");
            d->sectors = 0;
        }
    }
}

/*
 * Whether the data rate suits the disc: high density discs (more than
 * 6 KB a track) read at 500 kbit/s (rate 0), the others at 250 or 300.
 * Drivers find a disc's density by trying the rates.
 */
static bool upd72065_rate_ok(UPD72065State *s, UPD72065Drive *d)
{
    bool hd = d->sectors * d->secsize > 6 * 1024;

    return hd ? (s->rate & 3) == 0 : (s->rate & 3) == 1 || (s->rate & 3) == 2;
}

/* Byte offset of a sector on the head's track, or -1 if it is not there */
static int64_t upd72065_offset(UPD72065Drive *d, int head, int id)
{
    int sec = id - d->first;

    if (!upd72065_has_disc(d) || d->track < 0 || d->track >= d->tracks ||
        head >= d->heads || sec < 0 || sec >= d->sectors) {
        return -1;
    }
    return ((int64_t)(d->track * d->heads + head) * d->sectors + sec) *
           d->secsize;
}

/* The time one byte takes at the selected data rate */
static int64_t upd72065_byte_ns(UPD72065State *s)
{
    static const int64_t ns[4] = { 16000, 26667, 32000, 8000 };

    return ns[s->rate & 3];
}

static void upd72065_update(UPD72065State *s)
{
    bool on = (s->dor & DOR_RESET) && (s->dor & DOR_DMAEN);

    qemu_set_irq(s->irq_out, s->irq && on);
    qemu_set_irq(s->drq_out, s->drq && on);
}

static void upd72065_set_irq(UPD72065State *s, bool level)
{
    s->irq = level;
    upd72065_update(s);
}

static void upd72065_set_drq(UPD72065State *s, bool level)
{
    s->drq = level;
    upd72065_update(s);
}

static bool upd72065_dma(UPD72065State *s)
{
    return !s->nd;
}

static void upd72065_result(UPD72065State *s, int len, bool irq)
{
    trace_upd72065_result(len, s->res[0], len > 1 ? s->res[1] : 0,
                          len > 2 ? s->res[2] : 0);
    s->op = OP_NONE;
    s->phase = len ? PH_RESULT : PH_CMD;
    s->res_pos = 0;
    s->res_len = len;
    upd72065_set_drq(s, false);
    if (irq) {
        upd72065_set_irq(s, true);
    }
}

/* End a read, write or format with ST0 to ST2 and the next sector's ID */
static void upd72065_end(UPD72065State *s, uint8_t st0, uint8_t st1,
                         uint8_t st2)
{
    s->res[0] = st0 | (s->head << 2) | s->drive;
    s->res[1] = st1;
    s->res[2] = st2;
    s->res[3] = s->c;
    s->res[4] = s->h;
    s->res[5] = s->r;
    s->res[6] = s->n;
    upd72065_result(s, 7, true);
}

static void upd72065_drq_later(UPD72065State *s, int64_t ns)
{
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

/*
 * Find sector R on the current track and check its ID: the cylinder of
 * every ID on a track is the track, the head the side, and N the size.
 */
static bool upd72065_find(UPD72065State *s, int64_t *off)
{
    UPD72065Drive *d = &s->drives[s->drive];

    if (!upd72065_has_disc(d) || !upd72065_rate_ok(s, d)) {
        upd72065_end(s, ST0_AT, ST1_MA, 0);
        return false;
    }
    *off = upd72065_offset(d, s->head, s->r);
    if (*off < 0 || s->c != d->track || s->h != s->head ||
        (128 << MIN(s->n, 7)) != d->secsize) {
        upd72065_end(s, ST0_AT, ST1_ND, s->c != d->track ? ST2_WC : 0);
        return false;
    }
    return true;
}

/* Load sector R for a read; false if the command ended */
static bool upd72065_load(UPD72065State *s)
{
    UPD72065Drive *d = &s->drives[s->drive];
    int64_t off;

    if (!upd72065_find(s, &off)) {
        return false;
    }
    s->len = d->secsize;
    s->pos = 0;
    if (blk_pread(d->blk, off, s->len, s->buf, 0) < 0) {
        upd72065_end(s, ST0_AT, ST1_ND, 0);
        return false;
    }
    trace_upd72065_sector("read", s->drive, d->track, s->head, s->r);
    return true;
}

/*
 * Move on to the next sector after R: on to the other side for a
 * multi-track command, else to the next cylinder, as the result reports.
 * True if the transfer goes on (the sector after R is still within EOT).
 */
static bool upd72065_next(UPD72065State *s)
{
    UPD72065Drive *d = &s->drives[s->drive];

    if (s->r != s->eot) {
        s->r++;
        return true;
    }
    s->r = d->sectors ? d->first : 1;
    if (s->mt && !(s->h & 1)) {
        s->h |= 1;
        s->head = 1;
        return true;
    }
    if (s->mt) {
        s->h &= ~1;
    }
    s->c++;
    return false;
}

static void upd72065_byte_done(UPD72065State *s)
{
    UPD72065Drive *d = &s->drives[s->drive];
    int64_t off;

    if (s->pos < s->len && !s->tc) {
        upd72065_drq_later(s, upd72065_byte_ns(s));
        return;
    }

    if (s->op == OP_WRITE) {
        if (s->pos < s->len) {
            memset(s->buf + s->pos, 0, s->len - s->pos);
        }
        off = upd72065_offset(d, s->head, s->r);
        if (off < 0 || blk_pwrite(d->blk, off, s->len, s->buf, 0) < 0) {
            upd72065_end(s, ST0_AT, ST1_ND, 0);
            return;
        }
        trace_upd72065_sector("write", s->drive, d->track, s->head, s->r);
    }

    if (!upd72065_next(s)) {
        /* past the last sector without terminal count */
        upd72065_end(s, s->tc ? 0 : ST0_AT, s->tc ? 0 : ST1_EN, 0);
        return;
    }
    if (s->tc) {
        upd72065_end(s, 0, 0, 0);
        return;
    }
    if (s->op == OP_READ) {
        if (!upd72065_load(s)) {
            return;
        }
    } else {
        if (!upd72065_find(s, &off)) {
            return;
        }
        s->len = d->secsize;
        s->pos = 0;
    }
    upd72065_drq_later(s, upd72065_byte_ns(s) * 30);
}

/* A FORMAT ID field is complete: write that sector with the fill byte */
static void upd72065_format_id(UPD72065State *s)
{
    UPD72065Drive *d = &s->drives[s->drive];
    uint8_t *id = s->buf;
    int64_t off;

    if (s->count == 0) {
        upd72065_format_track(d, d->track, s->head, s->eot,
                              128 << s->n, id[2]);
    }
    off = upd72065_offset(d, s->head, id[2]);

    s->c = id[0];
    s->h = id[1];
    s->r = id[2];
    if (off >= 0 && (128 << MIN(id[3], 7)) == d->secsize &&
        id[0] == d->track) {
        g_autofree uint8_t *data = g_malloc(d->secsize);

        memset(data, s->fill, d->secsize);
        if (blk_pwrite(d->blk, off, d->secsize, data, 0) < 0) {
            upd72065_end(s, ST0_AT, ST1_ND, 0);
            return;
        }
    } else {
        qemu_log_mask(LOG_UNIMP, "upd72065: cannot format C%u H%u R%u N%u "
                      "on this image\n", id[0], id[1], id[2], id[3]);
    }
    s->pos = 0;
    s->count++;
    if (s->count >= s->eot || s->tc) {
        upd72065_end(s, 0, 0, 0);
        return;
    }
    upd72065_drq_later(s, upd72065_byte_ns(s));
}

uint8_t upd72065_dack_read(UPD72065State *s, bool tc)
{
    uint8_t v = 0xff;

    upd72065_set_drq(s, false);
    if (s->phase != PH_EXEC || s->op != OP_READ || s->pos >= s->len) {
        return v;
    }
    v = s->buf[s->pos++];
    trace_upd72065_dack(s->pos - 1, v, tc);
    s->tc |= tc;
    upd72065_byte_done(s);
    return v;
}

void upd72065_dack_write(UPD72065State *s, uint8_t val, bool tc)
{
    upd72065_set_drq(s, false);
    if (s->phase != PH_EXEC) {
        return;
    }
    s->tc |= tc;
    if (s->op == OP_WRITE && s->pos < s->len) {
        s->buf[s->pos++] = val;
        upd72065_byte_done(s);
    } else if (s->op == OP_FORMAT) {
        s->buf[s->pos++] = val;
        if (s->pos == 4) {
            upd72065_format_id(s);
        } else {
            upd72065_drq_later(s, upd72065_byte_ns(s));
        }
    }
}

static void upd72065_timer_cb(void *opaque)
{
    UPD72065State *s = opaque;

    if (s->phase != PH_EXEC) {
        return;
    }
    if (s->op == OP_READID) {
        UPD72065Drive *d = &s->drives[s->drive];

        s->c = d->track;
        s->h = s->head;
        s->r = d->first + (s->idrot++ % d->sectors);
        s->n = ctz32(d->secsize >> 7);
        upd72065_end(s, 0, 0, 0);
        return;
    }
    /* the next byte is due */
    if (upd72065_dma(s)) {
        upd72065_set_drq(s, true);
    }
}

/* The index hole passes: low for 2 ms of each 200 ms turn */
static void upd72065_index_cb(void *opaque)
{
    UPD72065State *s = opaque;
    int drive = s->dor & 3;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->index) {
        s->index = false;
        qemu_irq_raise(s->index_out);
        timer_mod(s->index_timer, now + 198 * SCALE_MS);
        return;
    }
    if (drive < UPD72065_DRIVES && (s->dor & (0x10 << drive)) &&
        upd72065_media(&s->drives[drive])) {
        s->index = true;
        qemu_irq_lower(s->index_out);
        timer_mod(s->index_timer, now + 2 * SCALE_MS);
        return;
    }
    timer_mod(s->index_timer, now + 200 * SCALE_MS);
}

static void upd72065_seek(UPD72065State *s, int drive, int head, int track,
                          bool recal)
{
    UPD72065Drive *d = &s->drives[drive & 1];
    uint8_t st0 = ST0_SE | (head << 2) | drive;

    if (drive >= UPD72065_DRIVES || !d->blk) {
        /* no drive: track 0 never comes */
        st0 = ST0_AT | ST0_SE | ST0_EC | (head << 2) | (drive & 3);
    } else {
        d->track = recal ? 0 : track;
        if (upd72065_media(d)) {
            /* stepping with a disc in the drive clears disc changed */
            d->changed = false;
        }
    }
    trace_upd72065_seek(drive, recal ? 0 : track);
    if (drive < UPD72065_DRIVES) {
        s->seek_st0[drive] = st0;
        s->seek_pending |= 1 << drive;
    }
    upd72065_set_irq(s, true);
}

static int upd72065_cmd_len(uint8_t cmd)
{
    switch (cmd & 0x1f) {
    case 0x02: case 0x05: case 0x06: case 0x09: case 0x0c:
        return 9;
    case 0x03: case 0x0f:
        return 3;
    case 0x13:
        return 4;
    case 0x04: case 0x07: case 0x0a: case 0x12:
        return 2;
    case 0x0d:
        return 6;
    case 0x08:
    default:
        return 1;
    }
}

static void upd72065_start_xfer(UPD72065State *s, int op)
{
    UPD72065Drive *d;
    int64_t off;

    s->drive = s->cmd[1] & 1;
    s->head = (s->cmd[1] >> 2) & 1;
    s->mt = s->cmd[0] & 0x80;
    s->op = op;
    s->tc = false;
    s->phase = PH_EXEC;
    s->pos = 0;
    d = &s->drives[s->drive];

    if (s->cmd[1] & 2) {
        /* drives 2 and 3 are not there */
        s->c = s->h = s->r = s->n = 0;
        upd72065_end(s, ST0_AT, ST1_MA, 0);
        return;
    }
    if (op == OP_FORMAT) {
        s->n = s->cmd[2];
        s->eot = s->cmd[3];         /* sectors per track */
        s->fill = s->cmd[5];
        s->count = 0;
        s->len = 4;
        s->c = d->track;
        s->h = s->head;
        s->r = 1;
        /* no sector larger than the buffer, nor a track of none */
        if (s->n > 3 || s->eot == 0) {
            upd72065_end(s, ST0_AT, ST1_ND, 0);
            return;
        }
        if (!upd72065_media(d) ||
            (s->eot * (128 << s->n) > 6 * 1024 ?
             (s->rate & 3) != 0 : (s->rate & 3) == 0)) {
            upd72065_end(s, ST0_AT, ST1_MA, 0);
            return;
        }
        if (!blk_is_writable(d->blk)) {
            upd72065_end(s, ST0_AT, ST1_NW, 0);
            return;
        }
        upd72065_drq_later(s, 200000);
        return;
    }

    s->c = s->cmd[2];
    s->h = s->cmd[3];
    s->r = s->cmd[4];
    s->n = s->cmd[5];
    s->eot = s->cmd[6];
    if (op == OP_READ) {
        if (!upd72065_load(s)) {
            return;
        }
    } else {
        if (upd72065_has_disc(d) && !blk_is_writable(d->blk)) {
            upd72065_end(s, ST0_AT, ST1_NW, 0);
            return;
        }
        if (!upd72065_find(s, &off)) {
            return;
        }
        s->len = d->secsize;
    }
    if (!upd72065_dma(s)) {
        /* through the data register; RQM says when a byte is there */
        return;
    }
    upd72065_drq_later(s, 200000);
}

static void upd72065_command(UPD72065State *s)
{
    uint8_t *c = s->cmd;
    int drive = c[1] & 3;
    UPD72065Drive *d = &s->drives[drive & 1];

    trace_upd72065_command(c[0], c[1], c[2], c[3], c[4], c[5], c[6]);
    switch (c[0] & 0x1f) {
    case 0x03:          /* SPECIFY */
        s->nd = c[2] & 1;
        upd72065_result(s, 0, false);
        break;
    case 0x04:          /* SENSE DRIVE STATUS */
        s->res[0] = (c[1] & 7) | 0x08 | 0x20;
        if (drive < UPD72065_DRIVES) {
            if (d->track == 0) {
                s->res[0] |= 0x10;
            }
            if (upd72065_has_disc(d) && !blk_is_writable(d->blk)) {
                s->res[0] |= 0x40;
            }
        }
        upd72065_result(s, 1, false);
        break;
    case 0x07:          /* RECALIBRATE */
        upd72065_result(s, 0, false);
        upd72065_seek(s, drive, 0, 0, true);
        break;
    case 0x0f:          /* SEEK */
        upd72065_result(s, 0, false);
        upd72065_seek(s, drive, (c[1] >> 2) & 1, c[2], false);
        break;
    case 0x08:          /* SENSE INTERRUPT STATUS */
        upd72065_set_irq(s, false);
        if (s->reset_poll) {
            int n = 4 - s->reset_poll--;

            s->res[0] = 0xc0 | n;
            s->res[1] = n < UPD72065_DRIVES ? s->drives[n].track : 0;
            upd72065_result(s, 2, false);
        } else if (s->seek_pending) {
            int n = ctz32(s->seek_pending);

            s->seek_pending &= ~(1 << n);
            s->res[0] = s->seek_st0[n];
            s->res[1] = s->drives[n].track;
            upd72065_result(s, 2, false);
        } else {
            s->res[0] = ST0_IC;
            upd72065_result(s, 1, false);
        }
        break;
    case 0x0a:          /* READ ID */
        s->drive = drive & 1;
        s->head = (c[1] >> 2) & 1;
        s->phase = PH_EXEC;
        if (drive >= UPD72065_DRIVES || !upd72065_has_disc(d) ||
            !upd72065_rate_ok(s, d)) {
            s->c = s->h = s->r = s->n = 0;
            upd72065_end(s, ST0_AT, ST1_MA, 0);
            break;
        }
        s->op = OP_READID;
        upd72065_drq_later(s, 50000);
        break;
    case 0x06:          /* READ DATA */
    case 0x0c:          /* READ DELETED DATA */
    case 0x02:          /* READ TRACK */
        upd72065_start_xfer(s, OP_READ);
        break;
    case 0x05:          /* WRITE DATA */
    case 0x09:          /* WRITE DELETED DATA */
        upd72065_start_xfer(s, OP_WRITE);
        break;
    case 0x0d:          /* FORMAT TRACK */
        upd72065_start_xfer(s, OP_FORMAT);
        break;
    /*
     * The 82077's additions, which the FDC37C665 of the Risc PC has too
     * and RISC OS 3.5 uses.
     */
    case 0x13:          /* CONFIGURE */
    case 0x12:          /* PERPENDICULAR MODE */
        upd72065_result(s, 0, false);
        break;
    case 0x10:          /* VERSION: an 82077 */
        s->res[0] = 0x90;
        upd72065_result(s, 1, false);
        break;
    case 0x14:          /* LOCK and UNLOCK */
        s->res[0] = (c[0] & 0x80) >> 3;
        upd72065_result(s, 1, false);
        break;
    case 0x0e:          /* DUMPREG */
        s->res[0] = s->drives[0].track;
        s->res[1] = s->drives[1].track;
        s->res[2] = s->res[3] = 0;
        s->res[4] = 0;
        s->res[5] = s->nd ? 1 : 0;
        s->res[6] = s->eot;
        s->res[7] = s->res[8] = s->res[9] = 0;
        upd72065_result(s, 10, false);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "upd72065: command 0x%02x\n", c[0]);
        s->res[0] = ST0_IC;
        upd72065_result(s, 1, false);
        break;
    }
}

static uint8_t upd72065_msr(UPD72065State *s)
{
    uint8_t msr = s->seek_busy;

    switch (s->phase) {
    case PH_CMD:
        msr |= MSR_RQM | (s->cmd_pos ? MSR_CB : 0);
        break;
    case PH_RESULT:
        msr |= MSR_RQM | MSR_DIO | MSR_CB;
        break;
    case PH_EXEC:
        msr |= MSR_CB;
        if (!upd72065_dma(s) && s->op != OP_READID) {
            msr |= MSR_NDM | MSR_RQM | (s->op == OP_READ ? MSR_DIO : 0);
        }
        break;
    }
    return msr;
}

static uint8_t upd72065_data_read(UPD72065State *s)
{
    uint8_t v;

    if (s->phase == PH_EXEC && !upd72065_dma(s)) {
        return upd72065_dack_read(s, false);
    }
    if (s->phase != PH_RESULT) {
        return 0xff;
    }
    upd72065_set_irq(s, false);
    v = s->res[s->res_pos++];
    if (s->res_pos >= s->res_len) {
        s->phase = PH_CMD;
        s->cmd_pos = 0;
    }
    return v;
}

static void upd72065_data_write(UPD72065State *s, uint8_t val)
{
    if (s->phase == PH_EXEC && !upd72065_dma(s)) {
        upd72065_dack_write(s, val, false);
        return;
    }
    if (s->phase != PH_CMD) {
        return;
    }
    if (s->cmd_pos == 0) {
        s->cmd_len = upd72065_cmd_len(val);
        if ((val & 0x1f) != 0x08) {
            upd72065_set_irq(s, false);
        }
    }
    s->cmd[s->cmd_pos++] = val;
    if (s->cmd_pos >= s->cmd_len) {
        s->cmd_pos = 0;
        upd72065_command(s);
    }
}

static void upd72065_soft_reset(UPD72065State *s)
{
    timer_del(s->timer);
    s->phase = PH_CMD;
    s->op = OP_NONE;
    s->cmd_pos = 0;
    s->res_pos = s->res_len = 0;
    s->seek_pending = 0;
    s->seek_busy = 0;
    s->reset_poll = 0;
    s->drq = false;
    s->irq = false;
    upd72065_update(s);
}

uint8_t upd72065_read(UPD72065State *s, unsigned reg)
{
    UPD72065Drive *d;
    uint8_t v = 0xff;

    switch (reg & 7) {
    case 2:
        v = s->dor;
        break;
    case 4:
        v = upd72065_msr(s);
        break;
    case 5:
        v = upd72065_data_read(s);
        break;
    case 7:
        /* disc changed, of the selected drive with its motor on */
        d = &s->drives[s->dor & 1];
        v = ((s->dor & (0x10 << (s->dor & 3))) &&
             (!upd72065_media(d) || d->changed)) ? 0x80 : 0x00;
        break;
    }
    trace_upd72065_read(reg & 7, v);
    return v;
}

void upd72065_write(UPD72065State *s, unsigned reg, uint8_t val)
{
    trace_upd72065_write(reg & 7, val);
    switch (reg & 7) {
    case 2:
        if (!(val & DOR_RESET)) {
            upd72065_soft_reset(s);
        } else if (!(s->dor & DOR_RESET)) {
            /* out of reset: it polls the drives and interrupts */
            s->reset_poll = 4;
            s->irq = true;
        }
        s->dor = val;
        upd72065_update(s);
        break;
    case 4:
        /* data rate select; bit 7 resets */
        if (val & 0x80) {
            upd72065_soft_reset(s);
            s->reset_poll = 4;
            upd72065_set_irq(s, true);
        }
        s->rate = val & 3;
        break;
    case 5:
        upd72065_data_write(s, val);
        break;
    case 7:
        s->rate = val & 3;
        break;
    }
}

static void upd72065_change_cb(void *opaque, bool load, Error **errp)
{
    UPD72065Drive *d = opaque;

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
    upd72065_geometry(d);
    d->changed = true;
}

static const BlockDevOps upd72065_block_ops = {
    .change_media_cb = upd72065_change_cb,
};

static void upd72065_reset(DeviceState *dev)
{
    UPD72065State *s = UPD72065(dev);

    s->dor = 0;
    s->nd = false;
    s->rate = 0;
    upd72065_soft_reset(s);
    s->index = false;
    qemu_irq_raise(s->index_out);
    timer_mod(s->index_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200 * SCALE_MS);
}

static void upd72065_realize(DeviceState *dev, Error **errp)
{
    UPD72065State *s = UPD72065(dev);

    for (int i = 0; i < UPD72065_DRIVES; i++) {
        UPD72065Drive *d = &s->drives[i];
        uint64_t perm = BLK_PERM_CONSISTENT_READ;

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
        blk_set_dev_ops(d->blk, &upd72065_block_ops, d);
        upd72065_geometry(d);
        d->changed = true;    /* as a drive reports at power on */
    }

    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_out);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->drq_out);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->index_out);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, upd72065_timer_cb, s);
    s->index_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, upd72065_index_cb, s);
}

static const VMStateDescription vmstate_upd72065_drive = {
    .name = "upd72065-drive",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(track, UPD72065Drive),
        VMSTATE_BOOL(changed, UPD72065Drive),
        VMSTATE_END_OF_LIST()
    }
};

/* A saved state is the guest's to shape: keep its indices in range */
static int upd72065_post_load(void *opaque, int version_id)
{
    UPD72065State *s = opaque;

    if (s->drive >= UPD72065_DRIVES || s->len > sizeof(s->buf) ||
        s->pos > s->len ||
        s->cmd_len > sizeof(s->cmd) || s->cmd_pos >= MAX(s->cmd_len, 1) ||
        s->res_len > sizeof(s->res) || s->res_pos > s->res_len) {
        return -EINVAL;
    }
    for (int i = 0; i < UPD72065_DRIVES; i++) {
        if (s->drives[i].track < 0 || s->drives[i].track > 255) {
            return -EINVAL;
        }
    }

    return 0;
}

static const VMStateDescription vmstate_upd72065 = {
    .name = "upd72065",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = upd72065_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(dor, UPD72065State),
        VMSTATE_UINT8(rate, UPD72065State),
        VMSTATE_INT32(phase, UPD72065State),
        VMSTATE_UINT8_ARRAY(cmd, UPD72065State, 9),
        VMSTATE_UINT32(cmd_pos, UPD72065State),
        VMSTATE_UINT32(cmd_len, UPD72065State),
        VMSTATE_UINT8_ARRAY(res, UPD72065State, 10),
        VMSTATE_UINT32(res_pos, UPD72065State),
        VMSTATE_UINT32(res_len, UPD72065State),
        VMSTATE_BOOL(nd, UPD72065State),
        VMSTATE_INT32(op, UPD72065State),
        VMSTATE_UINT8(drive, UPD72065State),
        VMSTATE_UINT8(head, UPD72065State),
        VMSTATE_UINT8(c, UPD72065State),
        VMSTATE_UINT8(h, UPD72065State),
        VMSTATE_UINT8(r, UPD72065State),
        VMSTATE_UINT8(n, UPD72065State),
        VMSTATE_UINT8(eot, UPD72065State),
        VMSTATE_UINT8(fill, UPD72065State),
        VMSTATE_BOOL(mt, UPD72065State),
        VMSTATE_UINT32(count, UPD72065State),
        VMSTATE_UINT8_ARRAY(buf, UPD72065State, UPD72065_SECMAX),
        VMSTATE_UINT32(pos, UPD72065State),
        VMSTATE_UINT32(len, UPD72065State),
        VMSTATE_BOOL(tc, UPD72065State),
        VMSTATE_UINT8_ARRAY(seek_st0, UPD72065State, UPD72065_DRIVES),
        VMSTATE_UINT8(seek_pending, UPD72065State),
        VMSTATE_UINT8(seek_busy, UPD72065State),
        VMSTATE_UINT32(reset_poll, UPD72065State),
        VMSTATE_UINT32(idrot, UPD72065State),
        VMSTATE_BOOL(irq, UPD72065State),
        VMSTATE_BOOL(drq, UPD72065State),
        VMSTATE_STRUCT_ARRAY(drives, UPD72065State, UPD72065_DRIVES, 1,
                             vmstate_upd72065_drive, UPD72065Drive),
        VMSTATE_TIMER_PTR(timer, UPD72065State),
        VMSTATE_BOOL(index, UPD72065State),
        VMSTATE_TIMER_PTR(index_timer, UPD72065State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property upd72065_properties[] = {
    DEFINE_PROP_DRIVE("drive0", UPD72065State, drives[0].blk),
    DEFINE_PROP_DRIVE("drive1", UPD72065State, drives[1].blk),
};

static void upd72065_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = upd72065_realize;
    device_class_set_legacy_reset(dc, upd72065_reset);
    dc->vmsd = &vmstate_upd72065;
    device_class_set_props(dc, upd72065_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo upd72065_info = {
    .name = TYPE_UPD72065,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(UPD72065State),
    .class_init = upd72065_class_init,
};

static void upd72065_register_types(void)
{
    type_register_static(&upd72065_info);
}

type_init(upd72065_register_types)
