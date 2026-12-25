/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * SCSI tape drive on a SIMH .tap image.
 *
 * The .tap format keeps the records and filemarks of a tape: a record is
 * its length (32 bits, little endian), the data, a pad byte if the length
 * is odd, and the length again; a length of 0 is a filemark, 0xffffffff
 * is the end of the medium and 0xfffffffe an erased gap.
 *
 * The drive has the fixed and the variable block mode. The default
 * INQUIRY data is that of an Archive Viper 150 (QIC-150), which the tm
 * driver of DYNIX/ptx looks for; vendor, product and ver change it.
 *
 * A blank tape is an empty file. The image grows as the guest writes:
 *   -drive if=none,id=t0,format=raw,file=x.tap
 *   -device scsi-tape,scsi-id=6,drive=t0
 *
 * The commands and the sense data follow the tape drive in the MAME
 * driver sequent_els.cpp of https://github.com/ajfa/mame-dynix-ptx
 * (BSD-3-Clause, Copyright (c) MAME Team and contributors).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/scsi/scsi.h"
#include "migration/vmstate.h"
#include "scsi/constants.h"
#include "scsi/utils.h"
#include "system/block-backend.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_SCSI_TAPE "scsi-tape"
OBJECT_DECLARE_SIMPLE_TYPE(SCSITapeState, SCSI_TAPE)

#define CMD_TAPE_VERIFY 0x13    /* VERIFY(6), for tapes only */

#define TAP_MARK        0x00000000
#define TAP_GAP         0xfffffffe
#define TAP_EOM         0xffffffff
#define TAP_LEN_MASK    0x00ffffff

#define TAPE_MAX_BLOCK  0xffffff
#define TAPE_MAX_XFER   (32 * 1024 * 1024)
#define TAPE_CACHE      (64 * 1024)

/* Bits in byte 2 of the sense data, next to the sense key */
#define SENSE_FILEMARK  0x80
#define SENSE_EOM       0x40
#define SENSE_ILI       0x20

typedef enum TapeStatus {
    TAPE_OK,
    TAPE_FILEMARK,
    TAPE_EOD,           /* nothing recorded from here */
    TAPE_BOT,
    TAPE_ERROR,
} TapeStatus;

struct SCSITapeState {
    SCSIDevice qdev;

    char *vendor;
    char *product;
    char *version;

    uint64_t pos;               /* byte offset in the image */
    uint32_t block;             /* logical block number, for READ POSITION */
    uint8_t sense[18];          /* what REQUEST SENSE returns */
    bool tray_open;
    bool locked;

    uint8_t *cache;
    uint64_t cache_pos;
    uint32_t cache_len;
};

typedef struct SCSITapeReq {
    SCSIRequest req;
    uint8_t *buf;
    uint32_t len;
    bool sent;                  /* the data phase has started */
    bool check;                 /* end with CHECK CONDITION */
} SCSITapeReq;

/* The image */

static uint64_t tape_size(SCSITapeState *s)
{
    int64_t len = blk_getlength(s->qdev.conf.blk);

    return len > 0 ? len : 0;
}

static bool tape_present(SCSITapeState *s)
{
    return !s->tray_open && blk_is_available(s->qdev.conf.blk);
}

static bool tape_read_image(SCSITapeState *s, uint64_t pos, void *buf,
                            uint32_t len)
{
    uint8_t *p = buf;

    while (len) {
        uint32_t off, n;

        if (pos < s->cache_pos || pos >= s->cache_pos + s->cache_len) {
            uint64_t size = tape_size(s);

            if (pos >= size) {
                return false;
            }
            s->cache_len = MIN(TAPE_CACHE, size - pos);
            s->cache_pos = pos;
            if (blk_pread(s->qdev.conf.blk, pos, s->cache_len, s->cache,
                          0) < 0) {
                s->cache_len = 0;
                return false;
            }
        }
        off = pos - s->cache_pos;
        n = MIN(len, s->cache_len - off);
        memcpy(p, s->cache + off, n);
        p += n;
        pos += n;
        len -= n;
    }
    return true;
}

static bool tape_write_image(SCSITapeState *s, uint64_t pos, const void *buf,
                             uint32_t len)
{
    BlockBackend *blk = s->qdev.conf.blk;
    uint64_t size = tape_size(s);

    s->cache_len = 0;
    if (pos + len > size) {
        /*
         * Grow by a megabyte at a time. The new part reads as filemarks,
         * but tape_end_data() ends the tape before it.
         */
        uint64_t want = ROUND_UP(pos + len, 1024 * 1024);

        if (blk_truncate(blk, want, false, PREALLOC_MODE_OFF, 0, NULL) < 0) {
            return false;
        }
    }
    return blk_pwrite(blk, pos, len, buf, 0) >= 0;
}

/* The length word at POS; the end of the image is the end of the data. */
static uint32_t tape_word(SCSITapeState *s, uint64_t pos)
{
    uint8_t w[4];

    return tape_read_image(s, pos, w, 4) ? ldl_le_p(w) : TAP_EOM;
}

/* The bytes a record takes in the image */
static uint64_t tape_rec_size(uint32_t len)
{
    return 8 + (uint64_t)len + (len & 1);
}

/*
 * One record or filemark forward. *LEN is the record's length; up to MAX
 * bytes of it go to BUF.
 */
static TapeStatus tape_forward(SCSITapeState *s, uint8_t *buf, uint32_t max,
                               uint32_t *len)
{
    uint32_t w, n;

    *len = 0;
    while ((w = tape_word(s, s->pos)) == TAP_GAP) {
        s->pos += 4;
    }
    if (w == TAP_EOM) {
        return TAPE_EOD;
    }
    if (w == TAP_MARK) {
        s->pos += 4;
        s->block++;
        return TAPE_FILEMARK;
    }
    n = w & TAP_LEN_MASK;
    if (tape_word(s, s->pos + tape_rec_size(n) - 4) != w) {
        return TAPE_ERROR;
    }
    if (max && !tape_read_image(s, s->pos + 4, buf, MIN(n, max))) {
        return TAPE_ERROR;
    }
    s->pos += tape_rec_size(n);
    s->block++;
    *len = n;
    /* class bits: 8 is a record with an unrecovered error */
    return w & 0x80000000 ? TAPE_ERROR : TAPE_OK;
}

static TapeStatus tape_back(SCSITapeState *s)
{
    uint32_t w = TAP_GAP;
    uint64_t size;

    while (s->pos >= 4 && (w = tape_word(s, s->pos - 4)) == TAP_GAP) {
        s->pos -= 4;
    }
    if (s->pos < 4) {
        s->pos = 0;
        s->block = 0;
        return TAPE_BOT;
    }
    size = w == TAP_MARK ? 4 : tape_rec_size(w & TAP_LEN_MASK);
    if (w == TAP_EOM || size > s->pos) {
        return TAPE_ERROR;
    }
    s->pos -= size;
    s->block -= s->block ? 1 : 0;
    return w == TAP_MARK ? TAPE_FILEMARK : TAPE_OK;
}

/* Nothing that was on the tape after the last write is left. */
static bool tape_end_data(SCSITapeState *s)
{
    uint8_t eom[4];

    stl_le_p(eom, TAP_EOM);
    return tape_write_image(s, s->pos, eom, 4);
}

static bool tape_write_record(SCSITapeState *s, const uint8_t *buf,
                              uint32_t len)
{
    uint64_t size = tape_rec_size(len);
    g_autofree uint8_t *rec = g_malloc0(size);

    stl_le_p(rec, len);
    memcpy(rec + 4, buf, len);
    stl_le_p(rec + size - 4, len);
    if (!tape_write_image(s, s->pos, rec, size)) {
        return false;
    }
    s->pos += size;
    s->block++;
    return true;
}

static void tape_rewind(SCSITapeState *s)
{
    s->pos = 0;
    s->block = 0;
}

/* Sense data */

static void tape_set_sense(SCSITapeReq *r, uint8_t key, uint8_t flags,
                           int32_t info, uint8_t asc, uint8_t ascq)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);

    memset(s->sense, 0, sizeof(s->sense));
    s->sense[0] = 0xf0;                 /* current, information valid */
    s->sense[2] = key | flags;
    stl_be_p(&s->sense[3], info);
    s->sense[7] = 10;
    s->sense[12] = asc;
    s->sense[13] = ascq;
    memcpy(r->req.sense, s->sense, sizeof(s->sense));
    r->req.sense_len = sizeof(s->sense);
    r->check = true;
}

static void tape_set_status(SCSITapeReq *r, TapeStatus st, int32_t resid)
{
    switch (st) {
    case TAPE_OK:
        break;
    case TAPE_FILEMARK:
        tape_set_sense(r, NO_SENSE, SENSE_FILEMARK, resid, 0x00, 0x01);
        break;
    case TAPE_EOD:
        tape_set_sense(r, BLANK_CHECK, 0, resid, 0x00, 0x05);
        break;
    case TAPE_BOT:
        tape_set_sense(r, NO_SENSE, SENSE_EOM, resid, 0x00, 0x04);
        break;
    case TAPE_ERROR:
        tape_set_sense(r, MEDIUM_ERROR, 0, resid, 0x11, 0x00);
        break;
    }
}

static void tape_invalid(SCSITapeReq *r, bool opcode)
{
    tape_set_sense(r, ILLEGAL_REQUEST, 0, 0, opcode ? 0x20 : 0x24, 0x00);
}

/* Commands */

static void tape_cmd_read(SCSITapeReq *r, const uint8_t *cdb)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    bool fixed = cdb[1] & 1, sili = cdb[1] & 2;
    uint32_t want = ldl_be_p(&cdb[1]) & 0xffffff;
    uint32_t blocklen = fixed ? s->qdev.blocksize : want;
    uint32_t i, len;
    TapeStatus st;

    if (!want) {
        return;
    }
    if (fixed && (!blocklen || sili)) {
        tape_invalid(r, false);
        return;
    }
    if (!fixed) {
        st = tape_forward(s, r->buf, want, &len);
        r->len = MIN(len, want);
        if (st != TAPE_OK) {
            tape_set_status(r, st, want - r->len);
        } else if (len != want && !(sili && len < want)) {
            tape_set_sense(r, NO_SENSE, SENSE_ILI, want - len, 0, 0);
        }
        return;
    }
    for (i = 0; i < want; i++) {
        st = tape_forward(s, r->buf + r->len, blocklen, &len);
        if (st == TAPE_OK && len != blocklen) {
            r->len += MIN(len, blocklen);
            tape_set_sense(r, NO_SENSE, SENSE_ILI, want - i, 0, 0);
            return;
        }
        if (st != TAPE_OK) {
            tape_set_status(r, st, want - i);
            return;
        }
        r->len += blocklen;
    }
}

static void tape_cmd_write(SCSITapeReq *r)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    const uint8_t *cdb = r->req.cmd.buf;
    bool fixed = cdb[1] & 1;
    uint32_t want = ldl_be_p(&cdb[1]) & 0xffffff;
    uint32_t count = fixed ? want : 1;
    uint32_t blocklen = fixed ? s->qdev.blocksize : want;
    uint32_t i;

    for (i = 0; i < count; i++) {
        if (!tape_write_record(s, r->buf + i * blocklen, blocklen)) {
            break;
        }
    }
    if (i < count || !tape_end_data(s)) {
        tape_set_sense(r, MEDIUM_ERROR, 0, fixed ? want - i : want,
                       0x0c, 0x00);
    }
}

static void tape_cmd_filemarks(SCSITapeReq *r, uint32_t count)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    static const uint8_t mark[4];

    for (; count; count--) {
        if (!tape_write_image(s, s->pos, mark, 4)) {
            break;
        }
        s->pos += 4;
        s->block++;
    }
    if (count || !tape_end_data(s)) {
        tape_set_sense(r, MEDIUM_ERROR, 0, count, 0x0c, 0x00);
    }
}

static void tape_cmd_space(SCSITapeReq *r, const uint8_t *cdb)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    int32_t count = sextract32(ldl_be_p(&cdb[1]), 0, 24);
    uint8_t code = cdb[1] & 7;
    uint32_t left = count < 0 ? -count : count;
    uint32_t len;
    TapeStatus st;

    if (code == 3) {
        do {
            st = tape_forward(s, NULL, 0, &len);
        } while (st == TAPE_OK || st == TAPE_FILEMARK);
        if (st == TAPE_ERROR) {
            tape_set_status(r, st, 0);
        }
        return;
    }
    if (code > 1) {
        tape_invalid(r, false);
        return;
    }
    while (left) {
        st = count > 0 ? tape_forward(s, NULL, 0, &len) : tape_back(s);
        if (code == 1 && st == TAPE_OK) {
            continue;                   /* records do not count */
        }
        if (st == (code == 1 ? TAPE_FILEMARK : TAPE_OK)) {
            left--;
            continue;
        }
        tape_set_status(r, st, left);
        return;
    }
}

static void tape_cmd_locate(SCSITapeReq *r, uint32_t block)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    uint32_t len;

    if (block < s->block) {
        tape_rewind(s);
    }
    while (s->block < block) {
        TapeStatus st = tape_forward(s, NULL, 0, &len);

        if (st != TAPE_OK && st != TAPE_FILEMARK) {
            tape_set_status(r, st, 0);
            return;
        }
    }
}

static void tape_cmd_mode_sense(SCSITapeReq *r, bool ten)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    uint8_t *p = r->buf;
    /* buffered mode 1 */
    uint8_t dev = 0x10 |
                  (blk_is_writable(s->qdev.conf.blk) ? 0 : 0x80);

    if (ten) {
        stw_be_p(p, 14);
        p[3] = dev;
        p[7] = 8;
        p += 8;
    } else {
        p[0] = 11;
        p[2] = dev;
        p[3] = 8;
        p += 4;
    }
    /* block descriptor: default density, all blocks, the block length */
    stl_be_p(&p[4], s->qdev.blocksize);
    r->len = MIN(r->req.cmd.xfer, ten ? 16 : 12);
}

static void tape_cmd_mode_select(SCSITapeReq *r)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    bool ten = r->req.cmd.buf[0] == MODE_SELECT_10;
    uint32_t hdr = ten ? 8 : 4;
    uint32_t desc;

    if (r->len < hdr) {
        return;
    }
    desc = ten ? lduw_be_p(&r->buf[6]) : r->buf[3];
    if (desc >= 8 && r->len >= hdr + 8) {
        s->qdev.blocksize = ldl_be_p(&r->buf[hdr + 4]) & 0xffffff;
        trace_scsi_tape_blocksize(s->qdev.blocksize);
    }
}

static void tape_cmd_inquiry(SCSITapeReq *r, const uint8_t *cdb)
{
    SCSITapeState *s = SCSI_TAPE(r->req.dev);
    uint8_t *p = r->buf;

    if (cdb[1] & 1 || cdb[2]) {
        tape_invalid(r, false);         /* SCSI-1 and -2: no such pages */
        return;
    }
    p[0] = TYPE_TAPE;
    p[1] = 0x80;                        /* removable */
    p[2] = 0x02;                        /* SCSI-2 */
    p[3] = 0x02;
    p[4] = 31;
    strpadcpy((char *)&p[8], 8, s->vendor, ' ');
    strpadcpy((char *)&p[16], 16, s->product, ' ');
    strpadcpy((char *)&p[32], 4, s->version, ' ');
    r->len = MIN(r->req.cmd.xfer, 36);
}

static bool tape_needs_medium(uint8_t cmd)
{
    switch (cmd) {
    case INQUIRY:
    case REQUEST_SENSE:
    case MODE_SENSE:
    case MODE_SENSE_10:
    case MODE_SELECT:
    case MODE_SELECT_10:
    case READ_BLOCK_LIMITS:
    case RESERVE:
    case RELEASE:
    case ALLOW_MEDIUM_REMOVAL:
    case LOAD_UNLOAD:
        return false;
    default:
        return true;
    }
}

static int32_t tape_send_command(SCSIRequest *req, uint8_t *cdb)
{
    SCSITapeReq *r = DO_UPCAST(SCSITapeReq, req, req);
    SCSITapeState *s = SCSI_TAPE(req->dev);
    bool to_dev = req->cmd.mode == SCSI_XFER_TO_DEV;

    trace_scsi_tape_command(cdb[0], cdb[1], ldl_be_p(&cdb[1]) & 0xffffff,
                            s->pos, s->block);
    if (tape_needs_medium(cdb[0]) && !tape_present(s)) {
        tape_set_sense(r, NOT_READY, 0, 0, 0x3a, 0x00);
        goto done;
    }
    if ((cdb[0] == WRITE_6 || cdb[0] == WRITE_FILEMARKS || cdb[0] == ERASE) &&
        !blk_is_writable(s->qdev.conf.blk)) {
        tape_set_sense(r, DATA_PROTECT, 0, 0, 0x27, 0x00);
        goto done;
    }
    if (req->cmd.xfer > TAPE_MAX_XFER) {
        tape_invalid(r, false);
        goto done;
    }
    if (req->cmd.xfer) {
        /* room for the replies that are longer than the host asked for */
        r->buf = g_malloc0(MAX(req->cmd.xfer, 64));
    }

    switch (cdb[0]) {
    case TEST_UNIT_READY:
    case RESERVE:
    case RELEASE:
    case CMD_TAPE_VERIFY:
        break;
    case ALLOW_MEDIUM_REMOVAL:
        s->locked = cdb[4] & 1;
        break;
    case REWIND:
        tape_rewind(s);
        break;
    case LOAD_UNLOAD:
        tape_rewind(s);
        break;
    case REQUEST_SENSE:
        if (r->buf) {
            memcpy(r->buf, s->sense, sizeof(s->sense));
            r->buf[0] |= 0x70;
            r->len = MIN(req->cmd.xfer, sizeof(s->sense));
            memset(s->sense, 0, sizeof(s->sense));
        }
        break;
    case INQUIRY:
        if (r->buf) {
            tape_cmd_inquiry(r, cdb);
        }
        break;
    case READ_BLOCK_LIMITS:
        stl_be_p(r->buf, TAPE_MAX_BLOCK);
        stw_be_p(r->buf + 4, 1);
        r->len = 6;
        break;
    case MODE_SENSE:
    case MODE_SENSE_10:
        if (r->buf) {
            tape_cmd_mode_sense(r, cdb[0] == MODE_SENSE_10);
        }
        break;
    case READ_POSITION:
        if (cdb[1] & 0x1e) {
            tape_invalid(r, false);     /* only the short form */
            break;
        }
        if (!s->pos) {
            r->buf[0] = 0x80;
        }
        stl_be_p(r->buf + 4, s->block);
        stl_be_p(r->buf + 8, s->block);
        r->len = 20;
        break;
    case LOCATE_10:
        tape_cmd_locate(r, ldl_be_p(&cdb[3]));
        break;
    case SPACE:
        tape_cmd_space(r, cdb);
        break;
    case WRITE_FILEMARKS:
        tape_cmd_filemarks(r, ldl_be_p(&cdb[1]) & 0xffffff);
        break;
    case ERASE:
        if (!tape_end_data(s)) {
            tape_set_sense(r, MEDIUM_ERROR, 0, 0, 0x0c, 0x00);
        }
        break;
    case READ_6:
        tape_cmd_read(r, cdb);
        break;
    case WRITE_6:
        if (cdb[1] & 1 && !s->qdev.blocksize) {
            tape_invalid(r, false);
            break;
        }
        r->len = req->cmd.xfer;
        break;
    case MODE_SELECT:
    case MODE_SELECT_10:
        r->len = req->cmd.xfer;
        break;
    default:
        trace_scsi_tape_unknown(cdb[0]);
        tape_invalid(r, true);
        break;
    }

done:
    if (r->len && !(to_dev && r->check)) {
        return to_dev ? -(int32_t)r->len : (int32_t)r->len;
    }
    scsi_req_complete(req, r->check ? CHECK_CONDITION : GOOD);
    return 0;
}

static void tape_read_data(SCSIRequest *req)
{
    SCSITapeReq *r = DO_UPCAST(SCSITapeReq, req, req);

    if (!r->sent) {
        r->sent = true;
        scsi_req_data(req, r->len);
        return;
    }
    scsi_req_complete(req, r->check ? CHECK_CONDITION : GOOD);
}

static void tape_write_data(SCSIRequest *req)
{
    SCSITapeReq *r = DO_UPCAST(SCSITapeReq, req, req);

    if (!r->sent) {
        r->sent = true;
        scsi_req_data(req, r->len);
        return;
    }
    if (req->cmd.buf[0] == WRITE_6) {
        tape_cmd_write(r);
    } else {
        tape_cmd_mode_select(r);
    }
    scsi_req_complete(req, r->check ? CHECK_CONDITION : GOOD);
}

static uint8_t *tape_get_buf(SCSIRequest *req)
{
    return DO_UPCAST(SCSITapeReq, req, req)->buf;
}

static void tape_free_req(SCSIRequest *req)
{
    g_free(DO_UPCAST(SCSITapeReq, req, req)->buf);
}

static const SCSIReqOps tape_req_ops = {
    .size = sizeof(SCSITapeReq),
    .free_req = tape_free_req,
    .send_command = tape_send_command,
    .read_data = tape_read_data,
    .write_data = tape_write_data,
    .get_buf = tape_get_buf,
};

static SCSIRequest *tape_new_request(SCSIDevice *d, uint32_t tag,
                                     uint32_t lun, uint8_t *buf,
                                     void *hba_private)
{
    return scsi_req_alloc(&tape_req_ops, d, tag, lun, hba_private);
}

/* A tape that the host can write is not write protected, and may grow. */
static bool tape_set_perm(SCSITapeState *s, Error **errp)
{
    BlockConf *conf = &s->qdev.conf;
    uint64_t perm, shared;

    if (!blkconf_apply_backend_options(conf,
                                       !blk_supports_write_perm(conf->blk),
                                       true, errp)) {
        return false;
    }
    blk_get_perm(conf->blk, &perm, &shared);
    return !(perm & BLK_PERM_WRITE) ||
           blk_set_perm(conf->blk, perm | BLK_PERM_RESIZE, shared, errp) >= 0;
}

/* The monitor's change and eject commands */

static void tape_change_media_cb(void *opaque, bool load, Error **errp)
{
    SCSITapeState *s = opaque;

    s->cache_len = 0;
    s->tray_open = !load;
    s->locked = false;
    tape_rewind(s);
    if (!load) {
        blk_set_perm(s->qdev.conf.blk, 0, BLK_PERM_ALL, &error_abort);
    } else if (tape_set_perm(s, errp)) {
        scsi_device_set_ua(&s->qdev, SENSE_CODE(MEDIUM_CHANGED));
    }
}

static void tape_eject_request_cb(void *opaque, bool force)
{
    SCSITapeState *s = opaque;

    if (force) {
        s->locked = false;
    }
}

static bool tape_is_tray_open(void *opaque)
{
    return SCSI_TAPE(opaque)->tray_open;
}

static bool tape_is_medium_locked(void *opaque)
{
    return SCSI_TAPE(opaque)->locked;
}

static const BlockDevOps tape_block_ops = {
    .change_media_cb = tape_change_media_cb,
    .eject_request_cb = tape_eject_request_cb,
    .is_tray_open = tape_is_tray_open,
    .is_medium_locked = tape_is_medium_locked,
};

static void tape_reset(DeviceState *dev)
{
    SCSITapeState *s = SCSI_TAPE(dev);

    scsi_device_purge_requests(&s->qdev, SENSE_CODE(RESET));
    memset(s->sense, 0, sizeof(s->sense));
    s->locked = false;
    s->qdev.blocksize = 512;
    tape_rewind(s);
}

static void tape_realize(SCSIDevice *dev, Error **errp)
{
    SCSITapeState *s = SCSI_TAPE(dev);

    if (!dev->conf.blk) {
        /* an empty drive */
        dev->conf.blk = blk_new(qemu_get_aio_context(), 0, BLK_PERM_ALL);
        if (blk_attach_dev(dev->conf.blk, &dev->qdev) < 0) {
            error_setg(errp, "scsi-tape: cannot attach the drive");
            return;
        }
    }
    if (!blkconf_blocksizes(&dev->conf, errp) || !tape_set_perm(s, errp)) {
        return;
    }
    if (!s->vendor) {
        s->vendor = g_strdup("ARCHIVE");
    }
    if (!s->product) {
        s->product = g_strdup("VIPER 150");
    }
    if (!s->version) {
        s->version = g_strdup("21XX");
    }
    s->cache = g_malloc(TAPE_CACHE);
    dev->type = TYPE_TAPE;
    dev->blocksize = 512;
    blk_set_dev_ops(dev->conf.blk, &tape_block_ops, s);
}

static void tape_unrealize(SCSIDevice *dev)
{
    SCSITapeState *s = SCSI_TAPE(dev);

    g_clear_pointer(&s->cache, g_free);
}

static const VMStateDescription vmstate_scsi_tape = {
    .name = TYPE_SCSI_TAPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SCSI_DEVICE(qdev, SCSITapeState),
        VMSTATE_INT32(qdev.blocksize, SCSITapeState),
        VMSTATE_UINT64(pos, SCSITapeState),
        VMSTATE_UINT32(block, SCSITapeState),
        VMSTATE_BUFFER(sense, SCSITapeState),
        VMSTATE_BOOL(tray_open, SCSITapeState),
        VMSTATE_BOOL(locked, SCSITapeState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property tape_properties[] = {
    DEFINE_BLOCK_PROPERTIES(SCSITapeState, qdev.conf),
    DEFINE_PROP_STRING("vendor", SCSITapeState, vendor),
    DEFINE_PROP_STRING("product", SCSITapeState, product),
    DEFINE_PROP_STRING("ver", SCSITapeState, version),
};

static void tape_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SCSIDeviceClass *sc = SCSI_DEVICE_CLASS(klass);

    sc->realize = tape_realize;
    sc->unrealize = tape_unrealize;
    sc->alloc_req = tape_new_request;
    device_class_set_legacy_reset(dc, tape_reset);
    device_class_set_props(dc, tape_properties);
    dc->vmsd = &vmstate_scsi_tape;
    dc->fw_name = "tape";
    dc->desc = "virtual SCSI tape (SIMH .tap image)";
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo tape_types[] = {
    {
        .name = TYPE_SCSI_TAPE,
        .parent = TYPE_SCSI_DEVICE,
        .instance_size = sizeof(SCSITapeState),
        .class_init = tape_class_init,
    },
};

DEFINE_TYPES(tape_types)
