/*
 * NCR Tower fix/flex disk controller (Western Digital, Multibus)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An intelligent controller for two ST506 hard disks (units 0 and 1) and
 * two 5.25 inch floppy drives (units 4 and 5).  The host puts a command
 * block of 18 bytes in memory and gives its address to the board.  The
 * board fetches it, moves the data, stores a completion code in the
 * command block and interrupts through an 8259A of its own:
 *
 *   0x200, 0x201   the 8259A; the end of a command is its input 4
 *   0x203          bits 0-7, then bits 8-15 of the command block's address
 *   0x202          bits 16-23; this starts the command
 *
 * The command block:
 *
 *    0  command            4  block (long)      12  blocks (word)
 *    1  completion code    8  address (long)    14  sector, head and
 *    2  unit                                        cylinder of the block
 *    3  gap (to format)
 *
 * The host tells the board the geometry of the drives, one parameter for
 * each command.  A formatter finds out how many heads a drive has with
 * that: it claims one more each time, until a track cannot be written or
 * read back.  So the blocks of a command go through the claimed geometry
 * to a cylinder, head and sector, and from there to the image, which has
 * the sectors of the real drive in order.
 *
 * All this is from the driver of NCR UNIX 3.01 (wd.h, wdio.c, wds.c); there
 * is no manual of the board.  Not modelled: the bad block table (the board
 * would use an alternate block for a bad one, but images have none) and the
 * interleave.
 *
 * The raw commands move each sector with the four ECC bytes after it, which
 * an image has no place for.  The formatter writes patterns there, too, and
 * wants to read them back.  So for each sector the model keeps in memory how
 * the ECC that a raw write gave differs from the right one for the data,
 * until the sector is written in the normal way.
 *
 * A normal read corrects a burst of up to 5 wrong bits, and gives a CRC/ECC
 * error for more.  NCR's in-service diagnostics test that: they write a
 * sector, read it raw, write it back raw with 5 bits changed and expect a
 * normal read to give the first data.  The polynomial is that of the Western
 * Digital chips of the time; the start value is a guess, which a guest can't
 * tell from the real one unless it computes the ECC itself.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/block/tower_wd.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "trace.h"

#define IOPB_SIZE       18

/* offsets in the command block */
enum {
    IOPB_COMMAND = 0,
    IOPB_CODE = 1,
    IOPB_UNIT = 2,
    IOPB_BLOCK = 4,
    IOPB_ADDRESS = 8,
    IOPB_COUNT = 12,
    /* set parameter */
    IOPB_PARAM_NO = 4,
    IOPB_PARAM_VALUE = 6,
    /* the answer to sense status */
    IOPB_SENSE_BLOCK = 4,
    IOPB_SENSE_ECC = 8,
    IOPB_SENSE_ERROR = 10,
    IOPB_SENSE_STATUS = 11,
};

enum {
    CMD_NOP             = 0x00,
    CMD_SENSE           = 0x01,
    CMD_RESTORE         = 0x02,
    CMD_SEEK            = 0x03,
    CMD_READ            = 0x04,
    CMD_WRITE           = 0x05,
    CMD_READ_RAW        = 0x06,
    CMD_WRITE_RAW       = 0x07,
    CMD_WRITE_DELETED   = 0x08,
    CMD_SET_DEVICE      = 0x09,
    CMD_SET_CONTROL     = 0x0a,
    CMD_SELF_TEST       = 0x0b,
    CMD_FORMAT          = 0x0c,
    CMD_RESET           = 0x0d,
    CMD_READ_BBT        = 0x0e,
    CMD_WRITE_BBT       = 0x0f,
    CMD_READ_DEVICE     = 0x10,
    CMD_READ_CONTROL    = 0x11,
};

/* completion codes */
enum {
    CC_OK               = 0x00,
    CC_CONTROLLER       = 0x01,
    CC_PARAMETER        = 0x02,
    CC_ABORTED          = 0x03,
    CC_NOT_READY        = 0x04,     /* for sense status */
    CC_BAD_BLOCK        = 0x04,
    CC_DELETED          = 0x05,
    CC_NOT_FOUND        = 0x06,
    CC_CRC              = 0x07,
    CC_WRITE_PROTECTED  = 0x08,
    CC_WRITE_FAULT      = 0x09,
    CC_TIMEOUT          = 0x0a,
    CC_CANCEL           = 0x0b,
    CC_MULTIBUS         = 0x0c,
};

/* sense status: the error and the status byte */
#define SENSE_ERR_NOT_FOUND     0x10
#define SENSE_ERR_ABORTED       0x04
#define SENSE_ST_ERROR          0x01
#define SENSE_ST_SEEK_DONE      0x10
#define SENSE_ST_READY          0x40
#define SENSE_ST_PROTECTED      0x80

/* device parameters */
enum {
    PARAM_CYLINDERS = 1,
    PARAM_HEADS = 2,
    PARAM_SECTORS = 3,
    PARAM_SPARES = 4,
    PARAM_SECTOR_SIZE = 5,
};

#define ECC_SIZE        4
#define ECC_POLY        0x140a0445      /* and x^32 */
#define ECC_BURST       5               /* bits that can be corrected */
#define RAW_SECTOR      (TOWER_WD_SECTOR + ECC_SIZE)
#define FORMAT_FILL     0xe5

/* -------- the 8259A -------- */

#define PIC_INPUT       4
#define ICW1_ICW4       0x01
#define ICW1_SINGLE     0x02

static int pic_pending(TowerWDState *s)
{
    uint8_t request = s->pic_irr & ~s->pic_imr;

    for (int i = 0; i < 8; i++) {
        if (s->pic_isr & (1 << i)) {
            break;
        }
        if (request & (1 << i)) {
            return i;
        }
    }
    return -1;
}

static void pic_update(TowerWDState *s)
{
    qemu_set_irq(s->irq, pic_pending(s) >= 0);
}

static int pic_ack(TowerWDState *s)
{
    int n = pic_pending(s);

    if (n >= 0) {
        s->pic_irr &= ~(1 << n);
        s->pic_isr |= 1 << n;
        pic_update(s);
    }
    return n;
}

int tower_wd_iack(TowerWDState *s)
{
    int n = pic_ack(s);

    return s->pic_vector | (n < 0 ? 7 : n);
}

static uint8_t pic_read(TowerWDState *s, int reg)
{
    int n;

    if (s->pic_poll) {
        s->pic_poll = false;
        n = pic_ack(s);
        return n < 0 ? 0 : 0x80 | n;
    }
    if (reg) {
        return s->pic_imr;
    }
    return s->pic_read_isr ? s->pic_isr : s->pic_irr;
}

static void pic_write(TowerWDState *s, int reg, uint8_t val)
{
    if (reg) {
        switch (s->pic_step) {
        case 2:
            s->pic_vector = val & 0xf8;
            s->pic_step = !(s->pic_icw1 & ICW1_SINGLE) ? 3 :
                          s->pic_icw1 & ICW1_ICW4 ? 4 : 0;
            break;
        case 3:
            s->pic_step = s->pic_icw1 & ICW1_ICW4 ? 4 : 0;
            break;
        case 4:
            s->pic_step = 0;
            break;
        default:
            s->pic_imr = val;
            break;
        }
    } else if (val & 0x10) {
        s->pic_icw1 = val;
        s->pic_step = 2;
        s->pic_irr = s->pic_isr = s->pic_imr = 0;
        s->pic_poll = s->pic_read_isr = false;
    } else if (val & 0x08) {
        if (val & 0x04) {
            s->pic_poll = true;
        }
        if (val & 0x02) {
            s->pic_read_isr = val & 0x01;
        }
    } else if ((val & 0x60) == 0x60) {
        s->pic_isr &= ~(1 << (val & 7));
    } else if (val & 0x20) {
        s->pic_isr &= s->pic_isr - 1;
    }
    pic_update(s);
}

/* -------- the drives -------- */

static void drive_default_params(TowerWDDrive *d)
{
    memset(d->param, 0, sizeof(d->param));
    d->param[PARAM_CYLINDERS] = d->cylinders;
    d->param[PARAM_HEADS] = d->heads;
    d->param[PARAM_SECTORS] = d->sectors;
    d->param[PARAM_SECTOR_SIZE] = TOWER_WD_SECTOR;
}

static void floppy_geometry(TowerWDDrive *d)
{
    d->heads = 2;
    d->cylinders = d->blocks >= 2 * 8 * 70 ? 80 : 40;
    d->sectors = d->blocks / d->cylinders / 2;
    if (d->sectors < 8 || d->sectors * d->cylinders * 2 != d->blocks) {
        /* an image cut short: the disks of the Tower have 8 sectors */
        d->sectors = 8;
        d->cylinders = 80;
    }
}

/*
 * A hard disk image has only its size to say what drive it is of.  These
 * are the 5.25 inch drives that NCR's formatter knows.  For other sizes
 * take the lowest number of heads that needs no more than the 1024
 * cylinders of the controller.
 */
static void hard_disk_geometry(TowerWDDrive *d)
{
    static const struct {
        uint16_t cylinders;
        uint8_t heads, sectors;
    } drives[] = {
        {  612,  4, 18 },       /* Miniscribe 3425, NEC D5126 */
        {  306,  8, 17 },       /* Seagate ST425 */
        {  645,  7, 17 },       /* Atasi */
        {  830,  6, 17 },       /* Micropolis */
        {  977,  5, 17 },       /* Seagate ST4051 */
        {  823, 10, 17 },       /* Hitachi */
        {  754, 11, 17 },       /* Fujitsu */
        { 1022,  8, 17 },       /* Micropolis */
        {  925,  9, 17 },       /* Wren */
        {  918, 15, 17 },       /* Maxtor */
    };

    for (int i = 0; i < ARRAY_SIZE(drives); i++) {
        if (d->blocks == drives[i].cylinders * drives[i].heads *
                         drives[i].sectors) {
            d->cylinders = drives[i].cylinders;
            d->heads = drives[i].heads;
            d->sectors = drives[i].sectors;
            return;
        }
    }
    d->sectors = 17;
    d->heads = MIN(MAX(DIV_ROUND_UP(d->blocks, 1024 * 17), 2), 16);
    d->cylinders = MIN(d->blocks / (d->heads * 17), 1024);
}

static uint32_t drive_blocks(TowerWDDrive *d)
{
    return d->cylinders * d->heads * d->sectors;
}

static bool drive_load(TowerWDDrive *d, Error **errp)
{
    int unit = d - d->ctl->drive;
    int64_t len;

    d->present = false;
    g_clear_pointer(&d->ecc, g_free);
    if (!d->blk || !blk_is_inserted(d->blk)) {
        return true;
    }
    d->read_only = !blk_supports_write_perm(d->blk);
    if (blk_set_perm(d->blk, BLK_PERM_CONSISTENT_READ |
                     (d->read_only ? 0 : BLK_PERM_WRITE),
                     BLK_PERM_ALL, errp) < 0) {
        return false;
    }
    len = blk_getlength(d->blk);
    if (len < TOWER_WD_SECTOR) {
        error_setg(errp, "tower-wd: the image of unit %d is empty", unit);
        return false;
    }
    d->blocks = MIN(len / TOWER_WD_SECTOR, 16 * 17 * 1024);
    if (unit >= TOWER_WD_FLOPPY) {
        floppy_geometry(d);
    } else {
        hard_disk_geometry(d);
    }
    d->present = true;
    trace_tower_wd_disk(unit, d->cylinders, d->heads, d->sectors);
    return true;
}

static void drive_change_media(void *opaque, bool load, Error **errp)
{
    TowerWDDrive *d = opaque;

    if (load) {
        drive_load(d, errp);
    } else {
        d->present = false;
        blk_set_perm(d->blk, 0, BLK_PERM_ALL, &error_abort);
    }
}

static const BlockDevOps tower_wd_floppy_ops = {
    .change_media_cb = drive_change_media,
};

static const BlockDevOps tower_wd_disk_ops = {
};

/*
 * Find a block of the claimed geometry in the image, and how many go on
 * after it without a gap.  Returns a completion code.
 */
static int drive_find(TowerWDDrive *d, uint32_t block, uint32_t *lba,
                      uint32_t *run)
{
    uint32_t heads = d->param[PARAM_HEADS];
    uint32_t sectors = d->param[PARAM_SECTORS];
    uint32_t cylinder, head, sector;

    if (!heads || !sectors ||
        d->param[PARAM_SECTOR_SIZE] != TOWER_WD_SECTOR) {
        return CC_NOT_FOUND;
    }
    cylinder = block / (heads * sectors);
    head = block / sectors % heads;
    sector = block % sectors;
    if (cylinder >= d->cylinders || head >= d->heads ||
        sector >= d->sectors) {
        return CC_NOT_FOUND;
    }
    *lba = (cylinder * d->heads + head) * d->sectors + sector;
    if (heads == d->heads && sectors == d->sectors) {
        *run = drive_blocks(d) - *lba;
    } else {
        *run = MIN(sectors, d->sectors) - sector;
    }
    return CC_OK;
}

static uint32_t sector_ecc(const uint8_t *data)
{
    uint32_t ecc = UINT32_MAX;
    int i, bit;

    for (i = 0; i < TOWER_WD_SECTOR; i++) {
        ecc ^= (uint32_t)data[i] << 24;
        for (bit = 0; bit < 8; bit++) {
            ecc = (ecc << 1) ^ (ecc & 0x80000000 ? ECC_POLY : 0);
        }
    }
    return ecc;
}

/*
 * Correct a sector.  The syndrome is the difference between the ECC on the
 * disk and the one of the data: the wrong bits, as a polynomial, modulo
 * ECC_POLY.  Divide it by x until only a short burst is left; the number of
 * steps is the place of the burst, counted from the end of the ECC bytes.
 */
static bool sector_correct(uint8_t *data, uint32_t syndrome)
{
    const int bits = (TOWER_WD_SECTOR + ECC_SIZE) * 8;
    int pos, i;

    for (pos = 0; pos < bits; pos++) {
        if (syndrome < 1 << ECC_BURST) {
            for (i = 0; i < ECC_BURST; i++) {
                int bit = pos + i - ECC_SIZE * 8;

                if ((syndrome >> i & 1) && bit >= 0 &&
                    bit < TOWER_WD_SECTOR * 8) {
                    data[TOWER_WD_SECTOR - 1 - bit / 8] ^= 1 << bit % 8;
                }
            }
            return true;
        }
        syndrome = syndrome & 1 ? (syndrome ^ ECC_POLY) >> 1 | 0x80000000
                                : syndrome >> 1;
    }
    return false;
}

static int drive_read(TowerWDDrive *d, uint32_t lba, uint32_t n, void *buf)
{
    uint32_t there = lba < d->blocks ? MIN(n, d->blocks - lba) : 0;

    /* sectors that the image does not have are empty */
    memset(buf, 0, (size_t)n * TOWER_WD_SECTOR);
    if (there && blk_pread(d->blk, (int64_t)lba * TOWER_WD_SECTOR,
                           (int64_t)there * TOWER_WD_SECTOR, buf, 0) < 0) {
        return CC_CRC;
    }
    return CC_OK;
}

static int drive_write(TowerWDDrive *d, uint32_t lba, uint32_t n,
                       const void *buf)
{
    if (d->read_only) {
        return CC_WRITE_PROTECTED;
    }
    if (d->ecc) {
        memset(d->ecc + lba, 0, n * sizeof(d->ecc[0]));
    }
    if (blk_pwrite(d->blk, (int64_t)lba * TOWER_WD_SECTOR,
                   (int64_t)n * TOWER_WD_SECTOR, buf, 0) < 0) {
        return CC_WRITE_FAULT;
    }
    return CC_OK;
}

int tower_wd_read(TowerWDState *s, int unit, uint32_t block, uint32_t count,
                  void *buf)
{
    TowerWDDrive *d = &s->drive[unit];

    if (!d->present) {
        return CC_TIMEOUT;
    }
    if ((uint64_t)block + count > drive_blocks(d)) {
        return CC_NOT_FOUND;
    }
    return drive_read(d, block, count, buf);
}

/* -------- the commands -------- */

#define CHUNK_BLOCKS    128

static int cmd_transfer(TowerWDState *s, TowerWDDrive *d, uint8_t cmd,
                        uint32_t block, uint32_t addr, uint32_t count)
{
    g_autofree uint8_t *buf = g_malloc(CHUNK_BLOCKS * TOWER_WD_SECTOR);
    bool read = cmd == CMD_READ;

    while (count) {
        uint32_t lba, n, len;
        int code = drive_find(d, block, &lba, &n);

        d->last_block = block;
        if (code) {
            return code;
        }
        n = MIN(MIN(n, count), CHUNK_BLOCKS);
        len = n * TOWER_WD_SECTOR;
        if (read) {
            uint32_t i;

            code = drive_read(d, lba, n, buf);
            for (i = 0; !code && d->ecc && i < n; i++) {
                if (d->ecc[lba + i] &&
                    !sector_correct(buf + i * TOWER_WD_SECTOR,
                                    d->ecc[lba + i])) {
                    d->last_block = block + i;
                    code = CC_CRC;
                }
            }
        } else if (cmd == CMD_FORMAT) {
            memset(buf, FORMAT_FILL, len);
        } else if (!s->dma(s->dma_opaque, addr, buf, len, false)) {
            code = CC_MULTIBUS;
        }
        if (!code && !read) {
            code = drive_write(d, lba, n, buf);
        }
        if (!code && read && !s->dma(s->dma_opaque, addr, buf, len, true)) {
            code = CC_MULTIBUS;
        }
        if (code) {
            return code;
        }
        block += n;
        addr += len;
        count -= n;
    }
    return CC_OK;
}

/* Sectors with their four ECC bytes */
static int cmd_raw(TowerWDState *s, TowerWDDrive *d, bool read,
                   uint32_t block, uint32_t addr, uint32_t count)
{
    for (; count; count--, block++, addr += RAW_SECTOR) {
        uint8_t buf[RAW_SECTOR] = {};
        uint32_t lba, n;
        int code = drive_find(d, block, &lba, &n);

        d->last_block = block;
        if (code) {
            return code;
        }
        if (read) {
            code = drive_read(d, lba, 1, buf);
            stl_be_p(buf + TOWER_WD_SECTOR,
                     sector_ecc(buf) ^ (d->ecc ? d->ecc[lba] : 0));
            if (!code && !s->dma(s->dma_opaque, addr, buf, sizeof(buf),
                                 true)) {
                code = CC_MULTIBUS;
            }
        } else if (!s->dma(s->dma_opaque, addr, buf, sizeof(buf), false)) {
            code = CC_MULTIBUS;
        } else {
            code = drive_write(d, lba, 1, buf);
            if (!code) {
                if (!d->ecc) {
                    d->ecc = g_new0(uint32_t, drive_blocks(d));
                }
                d->ecc[lba] = sector_ecc(buf) ^
                              ldl_be_p(buf + TOWER_WD_SECTOR);
            }
        }
        if (code) {
            return code;
        }
    }
    return CC_OK;
}

/*
 * A 5.25" floppy drive has no signal that tells if a disk is in it, so an
 * empty one is ready too.  UNIX looks for its drives only when it starts:
 * the installer has the operator take the floppy out, restarts the machine
 * and then asks for the next floppy.
 */
static bool drive_ready(TowerWDDrive *d)
{
    return d->present || (d->blk && d - d->ctl->drive >= TOWER_WD_FLOPPY);
}

static int cmd_sense(TowerWDDrive *d, uint8_t *iopb)
{
    uint8_t status = SENSE_ST_SEEK_DONE;

    if (drive_ready(d)) {
        status |= SENSE_ST_READY;
    }
    if (d->present && d->read_only) {
        status |= SENSE_ST_PROTECTED;
    }
    if (d->error_bits) {
        status |= SENSE_ST_ERROR;
    }
    stl_be_p(iopb + IOPB_SENSE_BLOCK, d->last_block);
    stw_be_p(iopb + IOPB_SENSE_ECC, 0);
    iopb[IOPB_SENSE_ERROR] = d->error_bits;
    iopb[IOPB_SENSE_STATUS] = status;
    d->error_bits = 0;
    return drive_ready(d) ? CC_OK : CC_NOT_READY;
}

static int tower_wd_execute(TowerWDState *s, uint8_t *iopb)
{
    uint8_t cmd = iopb[IOPB_COMMAND];
    int unit = iopb[IOPB_UNIT] % TOWER_WD_UNITS;
    TowerWDDrive *d = &s->drive[unit];
    uint32_t block = ldl_be_p(iopb + IOPB_BLOCK);
    uint32_t addr = ldl_be_p(iopb + IOPB_ADDRESS) & 0xffffff;
    uint32_t count = lduw_be_p(iopb + IOPB_COUNT);
    int code;

    trace_tower_wd_command(cmd, unit, block, addr, count);
    switch (cmd) {
    case CMD_NOP:
    case CMD_SELF_TEST:
        return CC_OK;
    case CMD_SENSE:
        return cmd_sense(d, iopb);
    case CMD_SET_DEVICE:
        if (iopb[IOPB_PARAM_NO] < TOWER_WD_PARAMS) {
            d->param[iopb[IOPB_PARAM_NO]] =
                lduw_be_p(iopb + IOPB_PARAM_VALUE);
            return CC_OK;
        }
        return CC_PARAMETER;
    case CMD_SET_CONTROL:
        return CC_OK;
    case CMD_RESET:
        for (int i = 0; i < TOWER_WD_UNITS; i++) {
            drive_default_params(&s->drive[i]);
        }
        return CC_OK;
    case CMD_WRITE_BBT:
        if (iopb[IOPB_PARAM_VALUE]) {
            qemu_log_mask(LOG_UNIMP, "tower-wd: %d bad blocks of unit %d are "
                          "not replaced\n", iopb[IOPB_PARAM_VALUE], unit);
        }
        return CC_OK;
    case CMD_READ_BBT:
    case CMD_READ_DEVICE:
    case CMD_READ_CONTROL:
    default:
        qemu_log_mask(LOG_UNIMP, "tower-wd: command 0x%02x\n", cmd);
        return CC_PARAMETER;
    case CMD_RESTORE:
    case CMD_SEEK:
        return drive_ready(d) ? CC_OK : CC_TIMEOUT;
    case CMD_READ:
    case CMD_WRITE:
    case CMD_WRITE_DELETED:
    case CMD_FORMAT:
    case CMD_READ_RAW:
    case CMD_WRITE_RAW:
        break;
    }

    if (!d->present) {
        code = CC_TIMEOUT;
    } else if (cmd == CMD_READ_RAW || cmd == CMD_WRITE_RAW) {
        code = cmd_raw(s, d, cmd == CMD_READ_RAW, block, addr, count);
    } else {
        code = cmd_transfer(s, d, cmd, block, addr, count);
    }
    if (code) {
        d->error_bits = code == CC_NOT_FOUND ? SENSE_ERR_NOT_FOUND :
                                               SENSE_ERR_ABORTED;
    }
    return code;
}

/*
 * A command is over as soon as it starts.  While UNIX starts up, its driver
 * counts loops until a command ends, with one count for all of them, which
 * is a minute on the real CPU and much less here: any delay that this model
 * would add makes the driver give up on some commands.
 */
static void tower_wd_run(TowerWDState *s)
{
    uint8_t iopb[IOPB_SIZE];

    if (s->dma(s->dma_opaque, s->iopb, iopb, sizeof(iopb), false)) {
        iopb[IOPB_CODE] = tower_wd_execute(s, iopb);
        trace_tower_wd_done(iopb[IOPB_CODE]);
        if (iopb[IOPB_COMMAND] == CMD_SENSE) {
            s->dma(s->dma_opaque, s->iopb, iopb, sizeof(iopb), true);
        } else {
            s->dma(s->dma_opaque, s->iopb + IOPB_CODE, &iopb[IOPB_CODE], 1,
                   true);
        }
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "tower-wd: no command block at "
                      "0x%06x\n", s->iopb);
    }
    s->pic_irr |= 1 << PIC_INPUT;
    pic_update(s);
}

/* -------- the registers -------- */

static uint64_t tower_wd_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    TowerWDState *s = opaque;

    return addr < 2 ? pic_read(s, addr) : 0xff;
}

static void tower_wd_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    TowerWDState *s = opaque;

    switch (addr) {
    case 0:
    case 1:
        pic_write(s, addr, val);
        break;
    case 3:
        s->latch = s->latch >> 8 | val << 8;
        break;
    case 2:
        s->iopb = val << 16 | s->latch;
        tower_wd_run(s);
        break;
    }
}

static const MemoryRegionOps tower_wd_ops = {
    .read = tower_wd_mmio_read,
    .write = tower_wd_mmio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

void tower_wd_set_dma(TowerWDState *s, TowerWDDMA fn, void *opaque)
{
    s->dma = fn;
    s->dma_opaque = opaque;
}

static void tower_wd_reset_hold(Object *obj, ResetType type)
{
    TowerWDState *s = TOWER_WD(obj);

    s->latch = 0;
    s->pic_step = 0;
    s->pic_vector = 0;
    s->pic_irr = s->pic_isr = 0;
    s->pic_imr = 0xff;
    s->pic_poll = s->pic_read_isr = false;
    for (int i = 0; i < TOWER_WD_UNITS; i++) {
        drive_default_params(&s->drive[i]);
        s->drive[i].last_block = 0;
        s->drive[i].error_bits = 0;
    }
    pic_update(s);
}

static void tower_wd_realize(DeviceState *dev, Error **errp)
{
    TowerWDState *s = TOWER_WD(dev);

    for (int i = 0; i < TOWER_WD_UNITS; i++) {
        TowerWDDrive *d = &s->drive[i];

        d->ctl = s;
        if (d->blk) {
            blk_set_dev_ops(d->blk, i >= TOWER_WD_FLOPPY ?
                            &tower_wd_floppy_ops : &tower_wd_disk_ops, d);
            if (!drive_load(d, errp)) {
                return;
            }
        }
    }
}

static void tower_wd_init(Object *obj)
{
    TowerWDState *s = TOWER_WD(obj);

    memory_region_init_io(&s->mmio, obj, &tower_wd_ops, s, TYPE_TOWER_WD, 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_tower_wd_drive = {
    .name = "tower-wd-drive",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(param, TowerWDDrive, TOWER_WD_PARAMS),
        VMSTATE_UINT32(last_block, TowerWDDrive),
        VMSTATE_UINT8(error_bits, TowerWDDrive),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tower_wd = {
    .name = TYPE_TOWER_WD,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(drive, TowerWDState, TOWER_WD_UNITS, 1,
                             vmstate_tower_wd_drive, TowerWDDrive),
        VMSTATE_UINT16(latch, TowerWDState),
        VMSTATE_UINT32(iopb, TowerWDState),
        VMSTATE_UINT8(pic_icw1, TowerWDState),
        VMSTATE_UINT8(pic_step, TowerWDState),
        VMSTATE_UINT8(pic_vector, TowerWDState),
        VMSTATE_UINT8(pic_irr, TowerWDState),
        VMSTATE_UINT8(pic_isr, TowerWDState),
        VMSTATE_UINT8(pic_imr, TowerWDState),
        VMSTATE_BOOL(pic_poll, TowerWDState),
        VMSTATE_BOOL(pic_read_isr, TowerWDState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property tower_wd_properties[] = {
    DEFINE_PROP_DRIVE("hd0", TowerWDState, drive[0].blk),
    DEFINE_PROP_DRIVE("hd1", TowerWDState, drive[1].blk),
    DEFINE_PROP_DRIVE("fd0", TowerWDState, drive[TOWER_WD_FLOPPY].blk),
    DEFINE_PROP_DRIVE("fd1", TowerWDState, drive[TOWER_WD_FLOPPY + 1].blk),
};

static void tower_wd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "NCR Tower fix/flex disk controller";
    dc->realize = tower_wd_realize;
    dc->vmsd = &vmstate_tower_wd;
    /* it needs the board for its DMA */
    dc->user_creatable = false;
    rc->phases.hold = tower_wd_reset_hold;
    device_class_set_props(dc, tower_wd_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo tower_wd_types[] = {
    {
        .name = TYPE_TOWER_WD,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(TowerWDState),
        .instance_init = tower_wd_init,
        .class_init = tower_wd_class_init,
    },
};

DEFINE_TYPES(tower_wd_types)
