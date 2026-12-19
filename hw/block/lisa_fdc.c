/*
 * Apple Lisa floppy disk controller: a 6504 running the I/O ROM
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The Lisa's floppy controller is a 6504 at 2 MHz with 1 KB of RAM that
 * the 68000 shares (at $FCC001, odd bytes), a 4 KB ROM at $1000 (the "I/O
 * ROM": 341-0138-F for the Lisa 1's Twiggy drives, 341-0290-B for the
 * Lisa 2's Sony drive) and, at $0400-$041F, sixteen addressable latches:
 * address bits 4-1 pick the latch, bit 0 is its new value, on a read or a
 * write (MAME's lisafdc.cpp, BSD-3-Clause, gives the map):
 *
 *   0-3 PH0-PH3     4 !HDS (head)    5 LSS clock    6 Q6    7 Q7
 *   8 DR1   9 DR2   10 MT0   11 MT1   12 DIS   14 DSKDIAG   15 FDIR
 *
 * The disk data goes through a state machine like the Disk II's: with Q6
 * and Q7 low, reads of $0400-$040E (even) return the data latch, whose bit
 * 7 is set once a whole nibble has come in; with Q6 high they return the
 * drive's sense line in bit 7; with Q7 high, a write with Q6 high loads a
 * nibble to be written.  Here the latch is functional: the track under the
 * head is a ring of nibbles, one every 32 cycles of the 6504 (2 us bit
 * cells), and a read returns the nibble under the head once.
 *
 * The Lisa 2's Sony drive is driven as on a Macintosh: PH0-PH2 (CA0-CA2)
 * and HDS (SEL) pick one of sixteen status lines to sense, and a rising
 * PH3 (LSTRB) runs a command.  Its speed is set as on a Macintosh 128K's
 * drive, by the controller: the I/O ROM shifts a byte into the converter
 * board, PH0 being the data and MT1 the clock, from a table of one byte
 * per speed zone ($D5, $C0, $A7, $89, $64 for 394, 429, 472, 525 and 590
 * rpm, on a straight line), and trims the table by timing the drive's
 * tachometer.  Its tracks are built from the image in the
 * Macintosh GCR format (address marks D5 AA 96, data marks D5 AA AD, 12
 * tag and 512 data bytes encoded 6-and-2 with three running checksums),
 * after MAME's flopimg.cpp (BSD-3-Clause), and what the ROM writes is
 * decoded back into the image.
 *
 * The Lisa 1's two Twiggy drives (DR1 the upper, DR2 the lower) are
 * driven by I/O ROM 341-0138-F as the Lisa hardware manual (chapters 6 and
 * 9) has it: PH0-PH3 drive a stepper that moves both heads on one
 * carriage in steps of 1/8 track, and that clamps the disk as it comes
 * over it and throws the disk out past the outer tracks; HDS and PH0 pick
 * the sense line (calibration sensor, disk in place, eject button, write
 * protect); MT0 and MT1 clock each drive's speed code in from PH0.  The
 * spindle turns at the speed the code gives, and the ROM times it on the
 * bottom side's track -1.  Its tracks are those of the Sony with track,
 * sector, side and volume in their headers, in eight zones of 22 to 15
 * sectors.
 *
 * Images are AaruFormat images of Sony or Twiggy diskettes or DiskCopy 4.2
 * files (both keep the tags), or raw ones.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/loader.h"
#include "hw/block/lisa_fdc.h"
#include "system/block-backend.h"
#include "system/qtest.h"
#include "system/runstate.h"
#include "exec/icount.h"
#include "migration/vmstate.h"
#include "trace.h"

#define FDC_HZ          2000000
#define NIBBLE_CYCLES   32
#define SLICE_NS        (100 * SCALE_US)

#define DC42_HEADER     0x54
#define TAG_SIZE        12
#define SECTOR_SIZE     512

/* latches */
enum {
    L_PH0 = 0, L_PH1, L_PH2, L_PH3, L_HDS, L_LSS, L_Q6, L_Q7,
    L_DR1, L_DR2, L_MT0, L_MT1, L_DIS, L_NC, L_DIAG, L_FDIR,
};

static const uint8_t gcr6fw[0x40] = {
    0x96, 0x97, 0x9a, 0x9b, 0x9d, 0x9e, 0x9f, 0xa6,
    0xa7, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb2, 0xb3,
    0xb4, 0xb5, 0xb6, 0xb7, 0xb9, 0xba, 0xbb, 0xbc,
    0xbd, 0xbe, 0xbf, 0xcb, 0xcd, 0xce, 0xcf, 0xd3,
    0xd6, 0xd7, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde,
    0xdf, 0xe5, 0xe6, 0xe7, 0xe9, 0xea, 0xeb, 0xec,
    0xed, 0xee, 0xef, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6,
    0xf7, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff,
};

static uint8_t gcr6bw[0x100];

/* -------- the Sony 400K geometry -------- */

static int sony_sectors(int cyl)
{
    return 12 - MIN(cyl / 16, 4);
}

static int sony_first_sector(int cyl)
{
    int n = 0;

    for (int c = 0; c < cyl; c++) {
        n += sony_sectors(c);
    }
    return n;
}

/* nibbles in one turn: 60 / rpm / 16 us, for 394..590 rpm */
static uint32_t sony_track_nibbles(int cyl)
{
    static const int rpm[5] = { 394, 429, 472, 525, 590 };

    return 60 * 1000000 / rpm[MIN(cyl / 16, 4)] / 16;
}

/*
 * -------- the Twiggy geometry --------
 *
 * A Twiggy disk has 46 tracks on each side, in eight zones turned at eight
 * speeds: 22 sectors on tracks 0-3 at 218.3 rpm down to 15 on tracks 42-45
 * at 320.1 rpm, 851 sectors a side (the Lisa hardware manual, figure 6-11).
 * The two heads are on one carriage, but the bottom one's tracks run the
 * other way: where the top head is on track t, the bottom one is on track
 * 45 - t.  The I/O ROM counts the carriage in steps of 1/8 track from its
 * calibration point: the bottom head's track b is at step 16 + 8b, so step
 * 8 is the bottom side's track -1, kept for timing the spindle.
 */
#define TW_TRACKS       46
#define TW_SIDE         851
#define TW_SECTORS      (2 * TW_SIDE)
#define TW_STEP_TRACK0  16      /* bottom track 0, top track 45 */
#define TW_STEP_CAL     13      /* the optical sensor sees the carriage */
#define TW_STEP_EJECT   400     /* above this the disk is out of the clamp */
#define TW_STEP_PARK    472     /* where the carriage waits for a disk */
#define TW_STEP_MAX     520

static const uint8_t tw_zone_track[8] = { 0, 4, 11, 17, 23, 29, 35, 42 };
static const uint8_t tw_zone_code[8] = {
    0xdc, 0xcc, 0xb8, 0xa4, 0x8e, 0x75, 0x59, 0x38
};
static const double tw_zone_rpm[8] = {
    218.3, 228.7, 240.1, 252.7, 266.8, 282.5, 300.1, 320.1
};

static int twiggy_zone(int track)
{
    int z = 0;

    for (int i = 1; i < 8; i++) {
        if (track >= tw_zone_track[i]) {
            z = i;
        }
    }
    return z;
}

static int twiggy_sectors(int track)
{
    return 22 - twiggy_zone(track);
}

static int twiggy_first_sector(int track)
{
    int n = 0;

    for (int t = 0; t < track; t++) {
        n += twiggy_sectors(t);
    }
    return n;
}

/* nibbles in one turn at the zone's speed: 60 / rpm / 16 us */
static uint32_t twiggy_track_nibbles(int track)
{
    return 60e6 / tw_zone_rpm[twiggy_zone(track)] / 16;
}

/* the drive's speed for a speed code: on the lines through the table */
static double twiggy_rpm(uint8_t code)
{
    int z = 0;

    while (z < 6 && code < tw_zone_code[z + 1]) {
        z++;
    }
    return tw_zone_rpm[z] + (tw_zone_code[z] - code) *
           (tw_zone_rpm[z + 1] - tw_zone_rpm[z]) /
           (tw_zone_code[z] - tw_zone_code[z + 1]);
}

/*
 * The sector of an image for sector @p of the disk (side 0's tracks 0-45,
 * then side 1's, the order of DiskCopy 4.2 Twiggy images).  An AaruFormat
 * image keeps the Lisa OS's block order: side 1's tracks 45 to 24, 22 to
 * 0, and last 23, its spare track.
 */
static uint32_t twiggy_image_sector(LisaFloppy *d, uint32_t p)
{
    uint32_t n = TW_SIDE;
    int track = 0;

    if (!d->tagged || p < TW_SIDE) {
        return p;
    }
    p -= TW_SIDE;
    while (track < TW_TRACKS - 1 &&
           p >= twiggy_first_sector(track + 1)) {
        track++;
    }
    p -= twiggy_first_sector(track);
    if (track == 23) {
        return TW_SECTORS - twiggy_sectors(23) + p;
    }
    for (int t = TW_TRACKS - 1; t > track; t--) {
        if (t != 23) {
            n += twiggy_sectors(t);
        }
    }
    return n + p;
}

/* -------- images -------- */

static uint32_t dc42_checksum(const uint8_t *p, size_t len)
{
    uint32_t sum = 0;

    for (size_t i = 0; i + 1 < len; i += 2) {
        sum += lduw_be_p(p + i);
        sum = (sum >> 1) | (sum << 31);
    }
    return sum;
}

static void floppy_unload(LisaFloppy *d)
{
    g_free(d->data);
    g_free(d->tags);
    g_free(d->track);
    d->data = d->tags = d->track = NULL;
    d->inserted = false;
    d->track_cyl = -1;
    d->track_dirty = false;
}

static bool floppy_load(LisaFloppy *d, Error **errp)
{
    int64_t size;
    uint8_t h[DC42_HEADER];
    uint32_t dsize, tsize, sectors;
    int tag_size;

    floppy_unload(d);
    d->tagged = false;
    if (!d->blk || !blk_is_inserted(d->blk)) {
        return true;
    }
    size = blk_getlength(d->blk);
    if (size < 0) {
        error_setg(errp, "lisa-fdc: cannot get the size of the image");
        return false;
    }
    /* ask for writing, unless the image is read-only */
    blk_set_perm(d->blk, BLK_PERM_CONSISTENT_READ |
                 (blk_supports_write_perm(d->blk) ? BLK_PERM_WRITE : 0),
                 BLK_PERM_ALL, NULL);
    d->wprot = !blk_is_writable(d->blk);
    d->track_cyl = -1;

    sectors = d->type == LISA_DRIVE_TWIGGY ? TW_SECTORS : 800;
    tag_size = blk_sector_tag_size(d->blk);
    if (tag_size > 0) {
        /* an image that keeps each sector's tag beside it (AaruFormat) */
        if (tag_size != TAG_SIZE || size != sectors * SECTOR_SIZE) {
            error_setg(errp, "lisa-fdc: the image is not a %s diskette with "
                       "12-byte tags", d->type == LISA_DRIVE_TWIGGY ?
                       "Twiggy" : "400 KB Sony");
            return false;
        }
        d->dc42 = false;
        d->tagged = true;
        d->sectors = sectors;
        d->format = d->type == LISA_DRIVE_TWIGGY ? 0x01 : 0x02;
        d->data = g_malloc(size);
        d->tags = g_malloc0(d->sectors * TAG_SIZE);
        d->tags_present = true;
        for (uint32_t i = 0; i < d->sectors; i++) {
            uint32_t f = d->type == LISA_DRIVE_TWIGGY ?
                         twiggy_image_sector(d, i) : i;

            if (blk_pread(d->blk, (int64_t)f * SECTOR_SIZE, SECTOR_SIZE,
                          d->data + i * SECTOR_SIZE, 0) < 0 ||
                blk_pread_sector_tag(d->blk, f, d->tags + i * TAG_SIZE,
                                     BLOCK_SECTOR_TAG_SONY) < 0) {
                error_setg(errp, "lisa-fdc: cannot read the image");
                floppy_unload(d);
                return false;
            }
        }
        d->inserted = true;
        return true;
    }

    if (size == sectors * SECTOR_SIZE) {
        /* a raw image: data only */
        d->dc42 = false;
        d->sectors = sectors;
        d->format = d->type == LISA_DRIVE_TWIGGY ? 0x01 : 0x02;
        d->data = g_malloc(size);
        d->tags = g_malloc0(d->sectors * TAG_SIZE);
        d->tags_present = false;
        if (blk_pread(d->blk, 0, size, d->data, 0) < 0) {
            error_setg(errp, "lisa-fdc: cannot read the image");
            floppy_unload(d);
            return false;
        }
        d->inserted = true;
        return true;
    }

    if (size < DC42_HEADER || blk_pread(d->blk, 0, DC42_HEADER, h, 0) < 0) {
        error_setg(errp, "lisa-fdc: cannot read the image");
        return false;
    }
    dsize = ldl_be_p(h + 0x40);
    tsize = ldl_be_p(h + 0x44);
    if (h[0] >= 64 || lduw_be_p(h + 0x52) != 0x0100 ||
        DC42_HEADER + (int64_t)dsize + tsize > size ||
        dsize % SECTOR_SIZE) {
        error_setg(errp, "lisa-fdc: the image is neither a DiskCopy 4.2 "
                   "image nor a raw one");
        return false;
    }
    d->dc42 = true;
    d->format = h[0x51];
    d->sectors = dsize / SECTOR_SIZE;
    if (d->sectors != sectors) {
        error_setg(errp, "lisa-fdc: a %s drive takes disks of %u sectors, "
                   "not %u", d->type == LISA_DRIVE_TWIGGY ? "Twiggy" : "Sony",
                   sectors, d->sectors);
        return false;
    }
    d->data = g_malloc(dsize);
    d->tags = g_malloc0(d->sectors * TAG_SIZE);
    d->tags_present = tsize == d->sectors * TAG_SIZE;
    if (blk_pread(d->blk, DC42_HEADER, dsize, d->data, 0) < 0 ||
        (d->tags_present &&
         blk_pread(d->blk, DC42_HEADER + dsize, tsize, d->tags, 0) < 0)) {
        error_setg(errp, "lisa-fdc: cannot read the image");
        floppy_unload(d);
        return false;
    }
    d->inserted = true;
    return true;
}

/* Write sectors back, and the DC42 checksums */
static void floppy_save_sector(LisaFloppy *d, uint32_t lba)
{
    uint32_t f = d->type == LISA_DRIVE_TWIGGY ?
                 twiggy_image_sector(d, lba) : lba;

    if (!d->blk || d->wprot) {
        return;
    }
    if (!d->dc42) {
        blk_pwrite(d->blk, (int64_t)f * SECTOR_SIZE, SECTOR_SIZE,
                   d->data + lba * SECTOR_SIZE, 0);
        if (d->tagged) {
            blk_pwrite_sector_tag(d->blk, f, d->tags + lba * TAG_SIZE,
                                  BLOCK_SECTOR_TAG_SONY);
        }
        return;
    }
    blk_pwrite(d->blk, DC42_HEADER + (int64_t)f * SECTOR_SIZE, SECTOR_SIZE,
               d->data + lba * SECTOR_SIZE, 0);
    if (d->tags_present) {
        blk_pwrite(d->blk, DC42_HEADER + (int64_t)d->sectors * SECTOR_SIZE +
                   f * TAG_SIZE, TAG_SIZE, d->tags + lba * TAG_SIZE, 0);
    }
}

static void floppy_save_checksums(LisaFloppy *d)
{
    uint8_t sums[8];
    uint32_t tsum = 0;

    if (!d->blk || d->wprot || !d->dc42) {
        return;
    }
    stl_be_p(sums, dc42_checksum(d->data, d->sectors * SECTOR_SIZE));
    if (d->tags_present && d->sectors > 1) {
        /* the first sector's tags are left out */
        tsum = dc42_checksum(d->tags + TAG_SIZE,
                             (d->sectors - 1) * TAG_SIZE);
    }
    stl_be_p(sums + 4, tsum);
    blk_pwrite(d->blk, 0x48, 8, sums, 0);
}

/* -------- tracks -------- */

static void track_put(uint8_t *t, uint32_t *pos, uint8_t v)
{
    t[(*pos)++] = v;
}

/*
 * The 12 tag and 512 data bytes of a sector, 6-and-2 encoded with three
 * running checksums, as the Sony and Twiggy I/O ROMs read them
 */
static void gcr_put_data(uint8_t *t, uint32_t *pos, const uint8_t *tag,
                         const uint8_t *data)
{
    uint8_t ca = 0, cb = 0, cc = 0;

    for (int i = 0; i < 175; i++) {
        uint8_t v[3];
        uint8_t va, vb, vc;
        uint16_t suma, sumb;

        for (int k = 0; k < 3; k++) {
            int b = 3 * i + k;

            v[k] = b < TAG_SIZE ? tag[b] :
                   b < TAG_SIZE + SECTOR_SIZE ? data[b - TAG_SIZE] : 0;
        }
        va = v[0];
        vb = v[1];
        vc = v[2];
        cc = (cc << 1) | (cc >> 7);
        suma = ca + va + (cc & 1);
        ca = suma;
        va ^= cc;
        sumb = cb + vb + (suma >> 8);
        cb = sumb;
        vb ^= ca;
        if (i != 174) {
            cc = cc + vc + (sumb >> 8);
        }
        vc ^= cb;
        track_put(t, pos, gcr6fw[((va >> 2) & 0x30) | ((vb >> 4) & 0x0c) |
                                 ((vc >> 6) & 0x03)]);
        track_put(t, pos, gcr6fw[va & 0x3f]);
        track_put(t, pos, gcr6fw[vb & 0x3f]);
        if (i != 174) {
            track_put(t, pos, gcr6fw[vc & 0x3f]);
        }
    }
    track_put(t, pos, gcr6fw[((ca >> 2) & 0x30) | ((cb >> 4) & 0x0c) |
                             ((cc >> 6) & 0x03)]);
    track_put(t, pos, gcr6fw[ca & 0x3f]);
    track_put(t, pos, gcr6fw[cb & 0x3f]);
    track_put(t, pos, gcr6fw[cc & 0x3f]);
}

/* Build the track under the head of a Sony drive from the image */
static void sony_build_track(LisaFloppy *d)
{
    int cyl = d->cyl, side = d->side;
    int ns = sony_sectors(cyl);
    uint32_t len = sony_track_nibbles(cyl);
    uint32_t per = (len - 64) / ns;
    uint32_t pos = 0;
    int order[12], si = 0;

    g_free(d->track);
    d->track = g_malloc(len);
    memset(d->track, 0xff, len);
    d->track_len = len;
    d->track_cyl = cyl;
    d->track_side = side;
    d->track_dirty = false;
    if (!d->inserted || side) {
        /* a single-sided disk has nothing on its other side */
        if (!d->inserted) {
            memset(d->track, 0, len);
        }
        return;
    }

    /* the physical order of the sectors: 2:1 interleave */
    for (int i = 0; i < ns; i++) {
        order[si] = i;
        si = (si + 2) % ns;
        if (si == 0) {
            si = 1;
        }
    }

    pos = 64;
    for (int s = 0; s < ns; s++) {
        uint32_t start = pos;
        uint32_t lba = sony_first_sector(cyl) + order[s];
        uint8_t sec = order[s];
        uint8_t hside = (cyl & 0x40) ? 1 : 0;
        uint8_t fmt = d->format & 0x3f;
        const uint8_t *tag = d->tags + lba * TAG_SIZE;
        const uint8_t *data = d->data + lba * SECTOR_SIZE;

        for (int i = 0; i < 6; i++) {
            track_put(d->track, &pos, 0xff);
        }
        track_put(d->track, &pos, 0xd5);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0x96);
        track_put(d->track, &pos, gcr6fw[cyl & 0x3f]);
        track_put(d->track, &pos, gcr6fw[sec & 0x3f]);
        track_put(d->track, &pos, gcr6fw[hside]);
        track_put(d->track, &pos, gcr6fw[fmt]);
        track_put(d->track, &pos,
                  gcr6fw[((cyl & 0x3f) ^ sec ^ hside ^ fmt) & 0x3f]);
        track_put(d->track, &pos, 0xde);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0xff);
        for (int i = 0; i < 5; i++) {
            track_put(d->track, &pos, 0xff);
        }
        track_put(d->track, &pos, 0xd5);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0xad);
        track_put(d->track, &pos, gcr6fw[sec & 0x3f]);
        gcr_put_data(d->track, &pos, tag, data);
        track_put(d->track, &pos, 0xde);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0xff);
        /* the gap to the next sector */
        pos = start + per;
    }
}

static uint8_t track_nib(LisaFloppy *d, uint32_t pos)
{
    return d->track[pos % d->track_len];
}

/*
 * Decode a data field at nibble @q of the track into @buf (tag, then data):
 * false if its checksums are wrong
 */
static bool gcr_get_data(LisaFloppy *d, uint32_t q, uint8_t *buf)
{
    uint8_t ca = 0, cb = 0, cc = 0;
    uint8_t e0, e1, e2, e3;

    for (int i = 0; i < 175; i++) {
        uint8_t va, vb, vc;
        uint16_t suma, sumb;

        e0 = gcr6bw[track_nib(d, q++)];
        e1 = gcr6bw[track_nib(d, q++)];
        e2 = gcr6bw[track_nib(d, q++)];
        e3 = i < 174 ? gcr6bw[track_nib(d, q++)] : 0;
        va = ((e0 << 2) & 0xc0) | e1;
        vb = ((e0 << 4) & 0xc0) | e2;
        vc = ((e0 << 6) & 0xc0) | e3;
        cc = (cc << 1) | (cc >> 7);
        va ^= cc;
        suma = ca + va + (cc & 1);
        ca = suma;
        vb ^= ca;
        sumb = cb + vb + (suma >> 8);
        cb = sumb;
        vc ^= cb;
        buf[3 * i] = va;
        buf[3 * i + 1] = vb;
        if (i != 174) {
            cc = cc + vc + (sumb >> 8);
            buf[3 * i + 2] = vc;
        }
    }
    e0 = gcr6bw[track_nib(d, q)];
    e1 = gcr6bw[track_nib(d, q + 1)];
    e2 = gcr6bw[track_nib(d, q + 2)];
    e3 = gcr6bw[track_nib(d, q + 3)];
    return (((e0 << 2) & 0xc0) | e1) == ca &&
           (((e0 << 4) & 0xc0) | e2) == cb &&
           (((e0 << 6) & 0xc0) | e3) == cc;
}

/* Decode the sectors of a written track back into the image */
static void sony_decode_track(LisaFloppy *d)
{
    int cyl = d->track_cyl;
    int ns = sony_sectors(cyl);
    uint32_t len = d->track_len;
    bool changed = false;

    d->track_dirty = false;
    if (!d->inserted || d->track_side || !d->track) {
        return;
    }
    for (uint32_t p = 0; p < len; p++) {
        uint8_t h[7], buf[TAG_SIZE + SECTOR_SIZE + 3];
        uint32_t q, lba;
        uint8_t tr, se, v2, v3;
        bool found = false;

        if (track_nib(d, p) != 0xd5 || track_nib(d, p + 1) != 0xaa ||
            track_nib(d, p + 2) != 0x96) {
            continue;
        }
        for (int i = 0; i < 7; i++) {
            h[i] = track_nib(d, p + 3 + i);
        }
        v2 = gcr6bw[h[2]];
        v3 = gcr6bw[h[3]];
        tr = gcr6bw[h[0]] | ((v2 & 1) ? 0x40 : 0);
        se = gcr6bw[h[1]];
        if (((tr ^ se ^ v2 ^ v3) & 0x3f) != gcr6bw[h[4]] || se >= ns ||
            h[5] != 0xde || h[6] != 0xaa || tr != cyl) {
            continue;
        }
        /* the data mark, before the next address mark */
        for (q = p + 10; q < p + 10 + 64; q++) {
            if (track_nib(d, q) == 0xd5 && track_nib(d, q + 1) == 0xaa) {
                if (track_nib(d, q + 2) == 0xad) {
                    found = true;
                }
                break;
            }
        }
        if (!found) {
            continue;
        }
        q += 4;     /* the marks and the sector number */
        if (!gcr_get_data(d, q, buf)) {
            qemu_log_mask(LOG_GUEST_ERROR, "lisa-fdc: bad data checksum "
                          "writing track %d sector %d\n", cyl, se);
            continue;
        }
        lba = sony_first_sector(cyl) + se;
        if (memcmp(d->tags + lba * TAG_SIZE, buf, TAG_SIZE) ||
            memcmp(d->data + lba * SECTOR_SIZE, buf + TAG_SIZE,
                   SECTOR_SIZE)) {
            memcpy(d->tags + lba * TAG_SIZE, buf, TAG_SIZE);
            memcpy(d->data + lba * SECTOR_SIZE, buf + TAG_SIZE, SECTOR_SIZE);
            floppy_save_sector(d, lba);
            changed = true;
        }
        d->format = (d->format & ~0x3f) | (v3 & 0x3f);
    }
    if (changed) {
        floppy_save_checksums(d);
    }
}

/*
 * The track under the head of @side of a Twiggy whose bottom head is on
 * track @cyl: false off the disk
 */
static bool twiggy_track(int cyl, bool side, int *track)
{
    *track = side ? cyl : TW_TRACKS - 1 - cyl;
    return *track >= 0 && *track < TW_TRACKS;
}

/*
 * Build the track under the head of a Twiggy from the image, as the I/O
 * ROM formats it: sectors in 2:1 interleave (0, n/2, 1, n/2 + 1...), ten
 * A9 nibbles before sector 0, by which the ROM times a turn, headers of
 * track, sector, side, volume (1, a Lisa disk) and their XOR.  The bottom
 * side's track -1 has the A9 nibbles and a header nothing reads.
 */
static void twiggy_build_track(LisaFloppy *d)
{
    int track, ns;
    bool on = twiggy_track(d->cyl, d->side, &track);
    uint32_t len = twiggy_track_nibbles(MAX(0, MIN(track, TW_TRACKS - 1)));
    uint32_t per, pos;
    int order[22], half;

    g_free(d->track);
    d->track = g_malloc(len);
    memset(d->track, 0xff, len);
    d->track_len = len;
    d->track_cyl = d->cyl;
    d->track_side = d->side;
    d->track_dirty = false;
    if (!d->inserted) {
        memset(d->track, 0, len);
        return;
    }
    if (!on) {
        if (d->side && track == -1) {
            pos = 64;
            for (int i = 0; i < 10; i++) {
                track_put(d->track, &pos, 0xa9);
            }
            track_put(d->track, &pos, 0xd5);
            track_put(d->track, &pos, 0xaa);
            track_put(d->track, &pos, 0x96);
            for (int i = 0; i < 5; i++) {
                track_put(d->track, &pos, gcr6fw[0x3f]);
            }
        }
        return;
    }

    ns = twiggy_sectors(track);
    half = (ns + 1) / 2;
    for (int i = 0; i < ns; i++) {
        order[i] = (i & 1) ? half + i / 2 : i / 2;
    }
    per = (len - 64) / ns;
    pos = 32;
    for (int s = 0; s < ns; s++) {
        uint32_t start = pos;
        uint8_t sec = order[s];
        uint32_t lba = d->side * TW_SIDE + twiggy_first_sector(track) + sec;

        for (int i = 0; i < 6; i++) {
            track_put(d->track, &pos, 0xff);
        }
        if (s == 0) {
            for (int i = 0; i < 10; i++) {
                track_put(d->track, &pos, 0xa9);
            }
        }
        track_put(d->track, &pos, 0xd5);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0x96);
        track_put(d->track, &pos, gcr6fw[track]);
        track_put(d->track, &pos, gcr6fw[sec]);
        track_put(d->track, &pos, gcr6fw[d->side]);
        track_put(d->track, &pos, gcr6fw[1]);
        track_put(d->track, &pos, gcr6fw[track ^ sec ^ d->side ^ 1]);
        track_put(d->track, &pos, 0xde);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0xff);
        for (int i = 0; i < 5; i++) {
            track_put(d->track, &pos, 0xff);
        }
        track_put(d->track, &pos, 0xd5);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0xad);
        track_put(d->track, &pos, gcr6fw[sec]);
        gcr_put_data(d->track, &pos, d->tags + lba * TAG_SIZE,
                     d->data + lba * SECTOR_SIZE);
        track_put(d->track, &pos, 0xde);
        track_put(d->track, &pos, 0xaa);
        track_put(d->track, &pos, 0xff);
        pos = start + per;
    }
}

/* Decode the sectors of a written Twiggy track back into the image */
static void twiggy_decode_track(LisaFloppy *d)
{
    int track, ns;
    uint32_t len = d->track_len;
    bool changed = false;

    d->track_dirty = false;
    if (!d->inserted || !d->track ||
        !twiggy_track(d->track_cyl, d->track_side, &track)) {
        return;
    }
    ns = twiggy_sectors(track);
    for (uint32_t p = 0; p < len; p++) {
        uint8_t h[7], buf[TAG_SIZE + SECTOR_SIZE + 3];
        uint8_t tr, se, sd, vol;
        uint32_t q, lba;
        bool found = false;

        if (track_nib(d, p) != 0xd5 || track_nib(d, p + 1) != 0xaa ||
            track_nib(d, p + 2) != 0x96) {
            continue;
        }
        for (int i = 0; i < 7; i++) {
            h[i] = track_nib(d, p + 3 + i);
        }
        tr = gcr6bw[h[0]];
        se = gcr6bw[h[1]];
        sd = gcr6bw[h[2]];
        vol = gcr6bw[h[3]];
        if ((tr ^ se ^ sd ^ vol) != gcr6bw[h[4]] || h[5] != 0xde ||
            h[6] != 0xaa || tr != track || sd != d->track_side || se >= ns) {
            continue;
        }
        for (q = p + 10; q < p + 10 + 64; q++) {
            if (track_nib(d, q) == 0xd5 && track_nib(d, q + 1) == 0xaa) {
                if (track_nib(d, q + 2) == 0xad) {
                    found = true;
                }
                break;
            }
        }
        if (!found) {
            continue;
        }
        if (!gcr_get_data(d, q + 4, buf)) {
            qemu_log_mask(LOG_GUEST_ERROR, "lisa-fdc: bad data checksum "
                          "writing side %d track %d sector %d\n", sd, tr, se);
            continue;
        }
        lba = sd * TW_SIDE + twiggy_first_sector(track) + se;
        if (memcmp(d->tags + lba * TAG_SIZE, buf, TAG_SIZE) ||
            memcmp(d->data + lba * SECTOR_SIZE, buf + TAG_SIZE,
                   SECTOR_SIZE)) {
            memcpy(d->tags + lba * TAG_SIZE, buf, TAG_SIZE);
            memcpy(d->data + lba * SECTOR_SIZE, buf + TAG_SIZE, SECTOR_SIZE);
            floppy_save_sector(d, lba);
            changed = true;
        }
    }
    if (changed) {
        floppy_save_checksums(d);
    }
}

static void floppy_flush_track(LisaFloppy *d)
{
    if (!d->track_dirty) {
        return;
    }
    if (d->type == LISA_DRIVE_SONY) {
        sony_decode_track(d);
    } else {
        twiggy_decode_track(d);
    }
}

/* The track under the head, built if the head moved */
static LisaFloppy *fdc_track(LisaFDCState *s)
{
    LisaFloppy *d;

    if (s->sel != 1 && s->sel != 2) {
        return NULL;
    }
    d = &s->drive[s->sel - 1];
    if (d->type == LISA_DRIVE_NONE) {
        return NULL;
    }
    if (d->type == LISA_DRIVE_TWIGGY) {
        d->side = s->hds;   /* the bottom head is side 1 */
    }
    if (d->track_cyl != d->cyl || d->track_side != d->side || !d->track) {
        floppy_flush_track(d);
        if (d->type == LISA_DRIVE_SONY) {
            sony_build_track(d);
        } else {
            twiggy_build_track(d);
        }
    }
    return d;
}

/* -------- the drive's sense line and commands -------- */

static LisaFloppy *fdc_selected(LisaFDCState *s)
{
    if (s->sel == 1 || s->sel == 2) {
        LisaFloppy *d = &s->drive[s->sel - 1];

        if (d->type != LISA_DRIVE_NONE) {
            return d;
        }
    }
    return NULL;
}

static int64_t fdc_cycles(LisaFDCState *s)
{
    return s->cpu.cycles;
}

static bool sony_sense(LisaFDCState *s, LisaFloppy *d)
{
    int reg = (s->phases & 7) | (s->hds ? 8 : 0);

    switch (reg) {
    case 0x0:   /* step direction */
        return d->dir_down;
    case 0x1:   /* step in progress: never */
        return true;
    case 0x2:   /* motor off */
        return !d->motor;
    case 0x3:   /* disk switched: low after an insert */
        return !d->dskchg;
    case 0x4:   /* read data, lower head */
    case 0xc:   /* read data, upper head */
        return false;
    case 0x5:   /* a SuperDrive */
        return false;
    case 0x6:   /* double sided */
        return false;
    case 0x7:   /* no drive */
        return false;
    case 0x8:   /* no disk in place */
        return !d->inserted;
    case 0x9:   /* not write protected */
        return !d->wprot;
    case 0xa:   /* not on track 0 */
        return d->cyl != 0;
    case 0xb: { /* tachometer: 60 pulses a turn */
        /* the speed from the converter's byte, 394 rpm for $D5 */
        double rpm = 394.0 + (0xd5 - s->speed) * (590.0 - 394.0) /
                     (0xd5 - 0x64);
        uint64_t turn = (uint64_t)(FDC_HZ * 60.0 / MAX(rpm, 60.0));

        if (!d->inserted || !d->motor) {
            return false;
        }
        return ((fdc_cycles(s) % turn) * 120 / turn) & 1;
    }
    case 0xd:   /* MFM mode: never */
        return false;
    case 0xe:   /* not ready */
        return !(d->inserted && d->motor);
    case 0xf:   /* new interface */
        return false;
    }
    return true;
}

static void sony_command(LisaFDCState *s, LisaFloppy *d)
{
    int reg = (s->phases & 7) | (s->hds ? 8 : 0);

    trace_lisa_fdc_sony_command(reg, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
                                SCALE_MS);
    switch (reg) {
    case 0x0:
        d->dir_down = false;
        break;
    case 0x1:   /* step */
        if (d->dir_down) {
            if (d->cyl > 0) {
                d->cyl--;
            }
        } else if (d->cyl < 79) {
            d->cyl++;
        }
        break;
    case 0x2:
        d->motor = true;
        break;
    case 0x4:
        d->dir_down = true;
        break;
    case 0x6:
        d->motor = false;
        floppy_flush_track(d);
        break;
    case 0x7:   /* eject */
        floppy_flush_track(d);
        floppy_unload(d);
        d->motor = false;
        /* the disk is out of the drive: let go of the image too */
        if (d->blk && blk_is_inserted(d->blk)) {
            blk_remove_bs(d->blk);
        }
        d->tray_open = true;
        break;
    case 0xc:   /* clear the disk switched signal */
        d->dskchg = false;
        break;
    }
}

/* -------- the Twiggy drive -------- */

/*
 * Where the energized phases pull the stepper, in half steps (mod 8): one
 * phase holds it on that phase, two neighbouring ones between them.  The
 * I/O ROM steps the carriage with two phases on at a time and leaves it
 * held by one, PH0 on a track (the Lisa hardware manual, 9.3.2).
 */
static const int8_t tw_phase_pull[16] = {
    -1, 0, 2, 1, 4, -1, 3, -1, 6, 7, -1, -1, 5, -1, -1, -1,
};

/* Bring the spindle's turns up to the 6504's time */
static void twiggy_spin(LisaFDCState *s, LisaFloppy *d)
{
    int64_t c = fdc_cycles(s);

    if (d->motor) {
        d->turns += (c - d->turns_cycles) * twiggy_rpm(d->speed) /
                    (60.0 * FDC_HZ);
    }
    d->turns_cycles = c;
}

/* The nibble under the head, counted since the spindle first turned */
static int64_t twiggy_head_pos(LisaFDCState *s, LisaFloppy *d)
{
    twiggy_spin(s, d);
    return (int64_t)(d->turns * d->track_len);
}

static void twiggy_set_cyl(LisaFloppy *d)
{
    /* the bottom head's track, to the nearest one */
    int h = d->hstep - 2 * TW_STEP_TRACK0 + 8;

    d->cyl = h >= 0 ? h / 16 : -((15 - h) / 16);
}

static void twiggy_step(LisaFDCState *s, LisaFloppy *d)
{
    int pull = tw_phase_pull[s->phases & 15];
    int old = d->hstep, delta;

    if (pull < 0) {
        return;
    }
    delta = (pull - d->hstep) & 7;
    if (delta == 4) {
        return;     /* pulled from straight across: it stays */
    }
    if (delta > 4) {
        delta -= 8;
    }
    d->hstep = MAX(0, MIN(d->hstep + delta, 2 * TW_STEP_MAX));
    twiggy_set_cyl(d);
    if (old <= 2 * TW_STEP_EJECT && d->hstep > 2 * TW_STEP_EJECT &&
        d->inserted) {
        /* out of the clamp, the eject mechanism throws the disk out */
        trace_lisa_fdc_twiggy_eject(d - s->drive, d->hstep / 2, s->phases,
                                    s->sel);
        floppy_flush_track(d);
        floppy_unload(d);
        if (d->blk && blk_is_inserted(d->blk)) {
            blk_remove_bs(d->blk);
        }
        d->tray_open = true;
        d->eject_button = false;
    }
}

/*
 * HDS and PH0 pick what the sense line tells: the optical sensor at the
 * calibration point, the disk in place, the eject button and the write
 * protect slot (the Lisa hardware manual, 6.3.5).
 */
static bool twiggy_sense(LisaFDCState *s, LisaFloppy *d)
{
    bool ph0 = s->phases & 1;

    if (s->hds) {
        return ph0 ? d->inserted : d->eject_button;
    }
    return ph0 ? d->hstep <= 2 * TW_STEP_CAL : d->inserted && d->wprot;
}

static bool fdc_sense(LisaFDCState *s)
{
    LisaFloppy *d = fdc_selected(s);

    if (!d) {
        return true;
    }
    if (d->type == LISA_DRIVE_SONY) {
        bool v = sony_sense(s, d);

        trace_lisa_fdc_sense((s->phases & 7) | (s->hds ? 8 : 0), v, d->cyl);
        return v;
    }
    return twiggy_sense(s, d);
}

/* -------- the data path -------- */

static uint8_t fdc_read_data(LisaFDCState *s)
{
    LisaFloppy *d = fdc_track(s);
    int64_t pos;
    uint8_t v;

    if (!d || !d->inserted || !d->motor || !d->track) {
        return 0;
    }
    pos = d->type == LISA_DRIVE_TWIGGY ? twiggy_head_pos(s, d) :
          fdc_cycles(s) / NIBBLE_CYCLES;
    v = track_nib(d, pos);
    if (pos == s->last_read_pos) {
        /* already read: the next nibble is still coming in */
        return v & 0x7f;
    }
    s->last_read_pos = pos;
    trace_lisa_fdc_nibble(d->cyl, pos % d->track_len, v);
    return v;
}

static void fdc_write_data(LisaFDCState *s, uint8_t val)
{
    LisaFloppy *d = fdc_track(s);

    if (!d || !d->inserted || !d->motor || d->wprot || !d->track) {
        return;
    }
    d->track[s->write_pos % d->track_len] = val;
    s->write_pos++;
    d->track_dirty = true;
}

/* -------- the latches -------- */

static void fdc_set_latch(LisaFDCState *s, int n, bool v)
{
    bool old = (s->latch >> n) & 1;
    LisaFloppy *d;

    if (v) {
        s->latch |= 1 << n;
    } else {
        s->latch &= ~(1 << n);
    }
    if (old == v) {
        return;
    }
    switch (n) {
    case L_PH0:
    case L_PH1:
    case L_PH2:
    case L_PH3:
        s->phases = s->latch & 15;
        d = fdc_selected(s);
        if (n == L_PH3 && v && d && d->type == LISA_DRIVE_SONY) {
            sony_command(s, d);
        } else if (d && d->type == LISA_DRIVE_TWIGGY) {
            twiggy_step(s, d);
        }
        break;
    case L_HDS:
        /* the latch is !HDS */
        s->hds = !v;
        d = fdc_selected(s);
        if (d && d->type == LISA_DRIVE_SONY) {
            /* a single sided drive: SEL only picks status lines */
            break;
        }
        if (d) {
            d->side = !v;
        }
        break;
    case L_Q6:
        s->q6 = v;
        break;
    case L_Q7:
        if (v && !s->q7) {
            /* writing starts under the head */
            d = fdc_track(s);
            s->write_pos = d && d->type == LISA_DRIVE_TWIGGY ?
                           twiggy_head_pos(s, d) :
                           fdc_cycles(s) / NIBBLE_CYCLES;
        }
        s->q7 = v;
        if (!v) {
            d = fdc_selected(s);
            if (d && d->track_dirty) {
                floppy_flush_track(d);
            }
        }
        break;
    case L_MT0:
    case L_MT1:
        d = &s->drive[n - L_MT0];
        if (d->type == LISA_DRIVE_TWIGGY) {
            if (v) {
                /*
                 * MT0 and MT1 clock the speed code into each Twiggy, least
                 * significant bit first, from PH0; it turns at once
                 */
                twiggy_spin(s, d);
                d->speed = (d->speed >> 1) | ((s->phases & 1) << 7);
                d->motor = true;
            }
        } else if (n == L_MT1 && v) {
            /* the speed byte comes in, most significant bit first */
            s->speed = (s->speed << 1) | (s->phases & 1);
        }
        break;
    case L_DR1:
    case L_DR2:
        s->sel = (s->latch >> L_DR1) & 3;
        break;
    case L_DIAG:
        trace_lisa_fdc_diag(v, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / SCALE_MS);
        qemu_set_irq(s->diag, v);
        break;
    case L_FDIR:
        qemu_set_irq(s->fdir, v);
        break;
    }
}

static uint8_t fdc_io(LisaFDCState *s, uint16_t addr, bool write, uint8_t val)
{
    fdc_set_latch(s, (addr >> 1) & 15, addr & 1);
    if (write) {
        if (s->q7 && s->q6) {
            fdc_write_data(s, val);
        }
        return 0;
    }
    if ((addr & 0x31) != 0x00) {
        return 0;
    }
    if (s->q7) {
        return 0xff;
    }
    if (s->q6) {
        /* the state machine shifts the sense line into every bit */
        return fdc_sense(s) ? 0xff : 0x00;
    }
    return fdc_read_data(s);
}

/*
 * The Lisa 2/10's I/O board (I/O ROM 88) has an IWM in place of the latches
 * at $400: its eight state lines at $800-$80F (CA0-CA2, LSTRB, ENABLE,
 * SELECT, Q6, Q7, each with an off and an on address), and after them
 * latches for the speed counter, the side (the Sony's SEL), the 68000's
 * memory, DSKDIAG and FDIR, and the speed itself at $820.  The IWM's
 * registers come out on any read: data with Q6 and Q7 low, status (the
 * sense line, ENABLE and the mode) with Q6 high, the write handshake with
 * Q7 high, always ready here; a write with both high sets the mode while
 * the drive is off, or else is a nibble to write.
 */
static void iwm_update_sel(LisaFDCState *s)
{
    s->sel = !s->iwm_enable ? 0 : s->iwm_select ? 2 : 1;
}

static uint8_t fdc_iwm_io(LisaFDCState *s, uint16_t addr, bool write,
                          uint8_t val)
{
    bool on = addr & 1;

    if (addr < 0x810) {
        switch ((addr >> 1) & 7) {
        case 0 ... 3:   /* CA0-CA2, LSTRB: the Sony's phases */
            fdc_set_latch(s, L_PH0 + ((addr >> 1) & 3), on);
            break;
        case 4:
            s->iwm_enable = on;
            iwm_update_sel(s);
            break;
        case 5:
            s->iwm_select = on;
            iwm_update_sel(s);
            break;
        case 6:
            fdc_set_latch(s, L_Q6, on);
            break;
        case 7:
            fdc_set_latch(s, L_Q7, on);
            break;
        }
        if (write) {
            if (s->q6 && s->q7) {
                if (s->iwm_enable) {
                    fdc_write_data(s, val);
                } else {
                    s->iwm_mode = val & 0x1f;
                }
            }
            return 0;
        }
        if (s->q7) {
            return 0xff;    /* ready for the next nibble, no underrun */
        }
        if (s->q6) {
            return (fdc_sense(s) ? 0x80 : 0) | (s->iwm_enable ? 0x20 : 0) |
                   s->iwm_mode;
        }
        return s->iwm_enable ? fdc_read_data(s) : 0xff;
    }
    if (addr == 0x820) {
        if (write) {
            s->speed = val;     /* the PWM's value: higher is slower */
        }
        return 0;
    }
    switch (addr & 0x1e) {
    case 0x1a:  /* side select: the Sony's SEL */
        s->hds = on;
        break;
    case 0x1c:
        fdc_set_latch(s, L_DIAG, on);
        break;
    case 0x1e:
        fdc_set_latch(s, L_FDIR, on);
        break;
    }
    return 0;
}

/* -------- the 6504 -------- */

static uint8_t fdc_cpu_read(void *opaque, uint16_t addr)
{
    LisaFDCState *s = opaque;

    addr &= 0x1fff;
    if (addr < 0x400) {
        return s->ram[addr];
    }
    if (addr >= 0x1000) {
        return s->rom[addr & 0xfff];
    }
    if (s->iwm) {
        return addr >= 0x800 && addr < 0x840 ?
               fdc_iwm_io(s, addr, false, 0) : 0xff;
    }
    if (addr < 0x420) {
        return fdc_io(s, addr, false, 0);
    }
    return 0xff;
}

/* -------- the parameter memory, kept in a file -------- */

#define PRAM_START  0xc0
#define PRAM_SIZE   0x40

static void pram_save(void *opaque)
{
    LisaFDCState *s = opaque;
    g_autoptr(GError) err = NULL;

    if (!g_file_set_contents(s->pramfile, (char *)s->ram + PRAM_START,
                             PRAM_SIZE, &err)) {
        warn_report("lisa-fdc: cannot write parameter memory to %s: %s",
                    s->pramfile, err->message);
    }
}

/* The 6504 or the 68000 wrote to the shared RAM */
static void ram_store(LisaFDCState *s, uint16_t addr, uint8_t val)
{
    if (addr >= PRAM_START && addr < PRAM_START + PRAM_SIZE &&
        s->ram[addr] != val && s->pram_timer) {
        /* save when the guest has finished writing it */
        timer_mod(s->pram_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 500);
    }
    s->ram[addr] = val;
}

static void fdc_cpu_write(void *opaque, uint16_t addr, uint8_t val)
{
    LisaFDCState *s = opaque;

    addr &= 0x1fff;
    if (addr < 0x400) {
        if (addr == 8 && val && val != s->ram[8]) {
            trace_lisa_fdc_error(val, s->ram[5], s->ram[4]);
        }
        ram_store(s, addr, val);
    } else if (s->iwm) {
        if (addr >= 0x800 && addr < 0x840) {
            fdc_iwm_io(s, addr, true, val);
        }
    } else if (addr < 0x420) {
        fdc_io(s, addr, true, val);
    }
}

/* Run the 6504 up to the present */
static void fdc_sync(LisaFDCState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t target = muldiv64(now - s->epoch_ns, FDC_HZ,
                              NANOSECONDS_PER_SECOND);

    while ((int64_t)s->cpu.cycles < target) {
        m6502_step(&s->cpu);
    }
}

static void fdc_timer(void *opaque)
{
    LisaFDCState *s = opaque;

    fdc_sync(s);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SLICE_NS);
}

/* -------- the 68000's side -------- */

/*
 * While the 6504 holds DIS (as the I/O ROM does while it runs a command),
 * the controller gives the 68000 no DTACK: the access waits until DIS
 * drops, or until the bus timeout gives it a bus error (LisaTest's shared
 * bus test checks).  The 6504 runs on through the wait.
 */
static bool fdc_ram_disabled(LisaFDCState *s, MemTxAttrs attrs)
{
    uint64_t start, limit;

    if (attrs.debug || !(s->latch & (1 << L_DIS))) {
        return false;
    }
    start = s->cpu.cycles;
    limit = start + muldiv64(LISA_BUS_TIMEOUT_NS, FDC_HZ,
                             NANOSECONDS_PER_SECOND);
    while ((s->latch & (1 << L_DIS)) && s->cpu.cycles < limit) {
        m6502_step(&s->cpu);
    }
    icount_add_wait(muldiv64(s->cpu.cycles - start, NANOSECONDS_PER_SECOND,
                             FDC_HZ));
    if (!(s->latch & (1 << L_DIS))) {
        return false;
    }
    qemu_irq_pulse(s->bus_timeout);
    return true;
}

static MemTxResult fdc_ram_read(void *opaque, hwaddr addr, uint64_t *val,
                                unsigned size, MemTxAttrs attrs)
{
    LisaFDCState *s = opaque;

    fdc_sync(s);
    if (fdc_ram_disabled(s, attrs)) {
        return MEMTX_ERROR;
    }
    *val = (addr & 1) ? s->ram[(addr >> 1) & (LISA_FDC_RAM - 1)] : 0xff;
    return MEMTX_OK;
}

static MemTxResult fdc_ram_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size, MemTxAttrs attrs)
{
    LisaFDCState *s = opaque;

    fdc_sync(s);
    if (fdc_ram_disabled(s, attrs)) {
        return MEMTX_ERROR;
    }
    /*
     * The RAM is on the low byte of the data bus and does not look at the
     * byte strobes: a 68000 byte write puts the byte on both halves of the
     * bus, so one to the even address stores it too (LisaTest's Sony test
     * sends its commands there).  A word write leaves the low byte.
     */
    ram_store(s, (addr >> 1) & (LISA_FDC_RAM - 1), val);
    if ((addr >> 1) == 0 && val) {
        trace_lisa_fdc_command(val, s->ram[1], s->ram[2], s->ram[3],
                               s->ram[4], s->ram[5]);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps fdc_ram_ops = {
    .read_with_attrs = fdc_ram_read,
    .write_with_attrs = fdc_ram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- media changes -------- */

static void fdc_change_media(void *opaque, bool load, Error **errp)
{
    LisaFloppy *d = opaque;

    floppy_flush_track(d);
    d->tray_open = !load;
    d->eject_button = false;
    if (load) {
        if (floppy_load(d, errp)) {
            d->dskchg = d->inserted;
        }
    } else {
        floppy_unload(d);
    }
}

static bool fdc_is_tray_open(void *opaque)
{
    LisaFloppy *d = opaque;

    return d->tray_open;
}

/*
 * A Twiggy holds its disk until the Lisa lets it go: eject (without -f)
 * presses the drive's eject button, and the Lisa puts the disk's documents
 * away and throws it out.  eject -f takes the disk out at once.
 */
static bool fdc_is_medium_locked(void *opaque)
{
    LisaFloppy *d = opaque;

    return d->type == LISA_DRIVE_TWIGGY && d->inserted;
}

static void fdc_eject_request(void *opaque, bool force)
{
    LisaFloppy *d = opaque;

    d->eject_button = !force;
}

static const BlockDevOps fdc_block_ops = {
    .change_media_cb = fdc_change_media,
    .is_tray_open = fdc_is_tray_open,
    .is_medium_locked = fdc_is_medium_locked,
    .eject_request_cb = fdc_eject_request,
};

static void lisa_fdc_reset_hold(Object *obj, ResetType type)
{
    LisaFDCState *s = LISA_FDC(obj);

    s->latch = 0;
    s->phases = 0;
    s->hds = true;
    s->q6 = s->q7 = false;
    s->sel = 0;
    s->speed = 0xd5;
    s->last_read_pos = -1;
    qemu_set_irq(s->fdir, 0);
    qemu_set_irq(s->diag, 0);
    s->epoch_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    m6502_reset(&s->cpu);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SLICE_NS);
    for (int i = 0; i < LISA_FDC_DRIVES; i++) {
        LisaFloppy *d = &s->drive[i];

        d->motor = false;
        d->cyl = 0;
        d->speed = 0;
        d->turns = 0;
        d->turns_cycles = 0;
        if (d->type == LISA_DRIVE_TWIGGY) {
            /* a Twiggy's carriage waits above the clamp */
            d->hstep = 2 * TW_STEP_PARK;
            twiggy_set_cyl(d);
        }
    }
}

static void lisa_fdc_vm_state_change(void *opaque, bool running,
                                     RunState state);

static void lisa_fdc_realize(DeviceState *dev, Error **errp)
{
    LisaFDCState *s = LISA_FDC(dev);
    g_autofree char *path = NULL;
    int size;

    if (!s->romfile) {
        error_setg(errp, "lisa-fdc: no I/O ROM");
        return;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    if (!path && qtest_enabled()) {
        /* qtest runs without the ROMs, which are not in the tree */
        memset(s->rom, 0, LISA_FDC_ROM);
    } else if (!path) {
        error_setg(errp, "lisa-fdc: I/O ROM '%s' not found", s->romfile);
        return;
    } else {
        size = load_image_size(path, s->rom, LISA_FDC_ROM);
        if (size != LISA_FDC_ROM) {
            error_setg(errp, "lisa-fdc: I/O ROM '%s' is not 4 KB", path);
            return;
        }
    }

    for (int i = 0; i < 0x40; i++) {
        gcr6bw[gcr6fw[i]] = i;
    }

    /*
     * $C0-$FF is the parameter memory, kept by the battery: never set,
     * it holds no valid checksum.
     */
    memset(s->ram + PRAM_START, 0xff, PRAM_SIZE);
    if (s->pramfile) {
        g_autofree char *buf = NULL;
        gsize len = 0;

        if (g_file_get_contents(s->pramfile, &buf, &len, NULL)) {
            if (len != PRAM_SIZE) {
                error_setg(errp, "lisa-fdc: parameter memory file %s is not "
                           "%d bytes", s->pramfile, PRAM_SIZE);
                return;
            }
            memcpy(s->ram + PRAM_START, buf, PRAM_SIZE);
        }
        s->pram_timer = timer_new_ms(QEMU_CLOCK_REALTIME, pram_save, s);
    }

    memory_region_init_io(&s->ram_io, OBJECT(s), &fdc_ram_ops, s,
                          "lisa-fdc-ram", 2 * LISA_FDC_RAM);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->ram_io);

    s->cpu.read = fdc_cpu_read;
    s->cpu.write = fdc_cpu_write;
    s->cpu.opaque = s;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fdc_timer, s);
    s->vmsentry = qemu_add_vm_change_state_handler(lisa_fdc_vm_state_change,
                                                   s);

    for (int i = 0; i < LISA_FDC_DRIVES; i++) {
        LisaFloppy *d = &s->drive[i];

        d->fdc = s;
        d->track_cyl = -1;
        if (d->type == LISA_DRIVE_NONE) {
            continue;
        }
        if (d->blk) {
            blk_set_dev_ops(d->blk, &fdc_block_ops, d);
            if (!floppy_load(d, errp)) {
                return;
            }
        }
        d->tray_open = !d->inserted;
    }
}

static void lisa_fdc_init(Object *obj)
{
    LisaFDCState *s = LISA_FDC(obj);

    qdev_init_gpio_out_named(DEVICE(obj), &s->fdir, "fdir", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->diag, "diag", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->bus_timeout, "bus-timeout", 1);
}

static void lisa_fdc_unrealize(DeviceState *dev)
{
    LisaFDCState *s = LISA_FDC(dev);

    if (s->pram_timer) {
        if (timer_pending(s->pram_timer)) {
            pram_save(s);
        }
        timer_free(s->pram_timer);
        s->pram_timer = NULL;
    }
    if (s->vmsentry) {
        qemu_del_vm_change_state_handler(s->vmsentry);
        s->vmsentry = NULL;
    }
    for (int i = 0; i < LISA_FDC_DRIVES; i++) {
        floppy_flush_track(&s->drive[i]);
        floppy_unload(&s->drive[i]);
    }
}

/*
 * A drive's state, with the track under its head: what the Lisa wrote on
 * it goes to the image when the head leaves the track.
 */
static int lisa_floppy_pre_save(void *opaque)
{
    LisaFloppy *d = opaque;

    memcpy(&d->turns_bits, &d->turns, sizeof(d->turns_bits));
    d->track_saved_len = d->track ? d->track_len : 0;
    return 0;
}

static int lisa_floppy_pre_load(void *opaque)
{
    LisaFloppy *d = opaque;

    /* the saved track takes its place */
    g_free(d->track);
    d->track = NULL;
    d->track_saved_len = 0;
    return 0;
}

/* nibbles in the track a drive builds for @cyl and @side */
static uint32_t floppy_track_len(LisaFloppy *d, int cyl, bool side)
{
    int track;

    if (d->type == LISA_DRIVE_SONY) {
        return sony_track_nibbles(cyl);
    }
    twiggy_track(cyl, side, &track);
    return twiggy_track_nibbles(MAX(0, MIN(track, TW_TRACKS - 1)));
}

static int lisa_floppy_post_load(void *opaque, int version_id)
{
    LisaFloppy *d = opaque;
    uint32_t len = d->track_saved_len;
    bool bad = false;

    memcpy(&d->turns, &d->turns_bits, sizeof(d->turns));
    if (d->type == LISA_DRIVE_SONY) {
        bad = d->cyl < 0 || d->cyl >= 80 ||
              (d->track && (d->track_cyl < 0 || d->track_cyl >= 80));
    } else if (d->type == LISA_DRIVE_TWIGGY) {
        bad = d->hstep < 0 || d->hstep > 2 * TW_STEP_MAX;
        if (!bad) {
            twiggy_set_cyl(d);
        }
    }
    if (bad || !(d->turns >= 0 && d->turns < 1e12) || d->turns_cycles < 0 ||
        (d->track && (d->type == LISA_DRIVE_NONE || (d->track_side & ~1) ||
                      len != floppy_track_len(d, d->track_cyl,
                                              d->track_side)))) {
        g_free(d->track);
        d->track = NULL;
        return -EINVAL;
    }
    d->track_len = len;
    if (!d->track) {
        d->track_cyl = -1;
        d->track_dirty = false;
    }
    /* the medium is read again before the machine runs */
    d->reload = true;
    return 0;
}

/*
 * After a saved state is loaded, before the machine runs: read the medium
 * as the block device holds it now (the image may have been written since
 * this QEMU read it), and keep the saved track under the head.  Loading
 * runs in a coroutine, where the block layer cannot be called like this.
 */
static void lisa_fdc_vm_state_change(void *opaque, bool running,
                                     RunState state)
{
    LisaFDCState *s = opaque;

    if (!running) {
        return;
    }
    for (int i = 0; i < LISA_FDC_DRIVES; i++) {
        LisaFloppy *d = &s->drive[i];
        uint8_t *track = d->track;
        uint32_t len = d->track_len;
        int track_cyl = d->track_cyl, track_side = d->track_side;
        bool dirty = d->track_dirty;
        Error *err = NULL;

        if (!d->reload) {
            continue;
        }
        d->reload = false;
        d->track = NULL;
        if (d->type != LISA_DRIVE_NONE && !floppy_load(d, &err)) {
            error_report_err(err);
        }
        if (track && d->inserted) {
            d->track = track;
            d->track_len = len;
            d->track_cyl = track_cyl;
            d->track_side = track_side;
            d->track_dirty = dirty;
        } else {
            g_free(track);
            d->track_cyl = -1;
            d->track_dirty = false;
        }
    }
}

static const VMStateDescription vmstate_lisa_floppy = {
    .name = "lisa-floppy",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = lisa_floppy_pre_save,
    .pre_load = lisa_floppy_pre_load,
    .post_load = lisa_floppy_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(cyl, LisaFloppy),
        VMSTATE_BOOL(side, LisaFloppy),
        VMSTATE_BOOL(dir_down, LisaFloppy),
        VMSTATE_BOOL(motor, LisaFloppy),
        VMSTATE_BOOL(dskchg, LisaFloppy),
        VMSTATE_BOOL(tray_open, LisaFloppy),
        VMSTATE_BOOL(eject_button, LisaFloppy),
        VMSTATE_INT32(hstep, LisaFloppy),
        VMSTATE_UINT8(speed, LisaFloppy),
        VMSTATE_UINT64(turns_bits, LisaFloppy),
        VMSTATE_INT64(turns_cycles, LisaFloppy),
        VMSTATE_INT32(track_cyl, LisaFloppy),
        VMSTATE_INT32(track_side, LisaFloppy),
        VMSTATE_BOOL(track_dirty, LisaFloppy),
        VMSTATE_UINT32(track_saved_len, LisaFloppy),
        VMSTATE_VBUFFER_ALLOC_UINT32(track, LisaFloppy, 0, NULL,
                                     track_saved_len),
        VMSTATE_END_OF_LIST()
    }
};

static int lisa_fdc_post_load(void *opaque, int version_id)
{
    LisaFDCState *s = opaque;

    /* write_pos indexes the track, modulo its length */
    if (s->write_pos < 0 || s->sel > 3) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_lisa_fdc = {
    .name = "lisa-fdc",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = lisa_fdc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(cpu, LisaFDCState, 1, vmstate_m6502, M6502),
        VMSTATE_UINT8_ARRAY(ram, LisaFDCState, LISA_FDC_RAM),
        VMSTATE_INT64(epoch_ns, LisaFDCState),
        VMSTATE_UINT16(latch, LisaFDCState),
        VMSTATE_UINT8(phases, LisaFDCState),
        VMSTATE_BOOL(hds, LisaFDCState),
        VMSTATE_BOOL(q6, LisaFDCState),
        VMSTATE_BOOL(q7, LisaFDCState),
        VMSTATE_UINT8(sel, LisaFDCState),
        VMSTATE_UINT8(speed, LisaFDCState),
        VMSTATE_BOOL(iwm_enable, LisaFDCState),
        VMSTATE_BOOL(iwm_select, LisaFDCState),
        VMSTATE_UINT8(iwm_mode, LisaFDCState),
        VMSTATE_INT64(last_read_pos, LisaFDCState),
        VMSTATE_INT64(write_pos, LisaFDCState),
        VMSTATE_UINT8(data_latch, LisaFDCState),
        VMSTATE_STRUCT_ARRAY(drive, LisaFDCState, LISA_FDC_DRIVES, 1,
                             vmstate_lisa_floppy, LisaFloppy),
        VMSTATE_TIMER_PTR(timer, LisaFDCState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lisa_fdc_properties[] = {
    DEFINE_PROP_STRING("rom", LisaFDCState, romfile),
    /* the Lisa 2/10's board: an IWM drives the Sony */
    DEFINE_PROP_BOOL("iwm", LisaFDCState, iwm, false),
    /* a 64-byte file for the parameter memory, made when first written */
    DEFINE_PROP_STRING("pram", LisaFDCState, pramfile),
    DEFINE_PROP_UINT32("drive0-type", LisaFDCState, drive[0].type,
                       LISA_DRIVE_SONY),
    DEFINE_PROP_UINT32("drive1-type", LisaFDCState, drive[1].type,
                       LISA_DRIVE_NONE),
    DEFINE_PROP_DRIVE("drive0", LisaFDCState, drive[0].blk),
    DEFINE_PROP_DRIVE("drive1", LisaFDCState, drive[1].blk),
};

static void lisa_fdc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = lisa_fdc_realize;
    dc->unrealize = lisa_fdc_unrealize;
    dc->vmsd = &vmstate_lisa_fdc;
    rc->phases.hold = lisa_fdc_reset_hold;
    device_class_set_props(dc, lisa_fdc_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo lisa_fdc_info = {
    .name = TYPE_LISA_FDC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(LisaFDCState),
    .instance_init = lisa_fdc_init,
    .class_init = lisa_fdc_class_init,
};

static void lisa_fdc_register_types(void)
{
    type_register_static(&lisa_fdc_info);
}

type_init(lisa_fdc_register_types)
