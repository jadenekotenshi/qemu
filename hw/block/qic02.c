/*
 * Cartridge tape drive with the QIC-02 interface
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The tape is a SIMH .tap image of 512-byte records and filemarks: a record
 * is its length, the data and the length again, the lengths 32-bit
 * little-endian; a filemark is four zero bytes.
 *
 * Reference: QIC-02, 1/4-inch cartridge tape drive intelligent interface.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/block/qic02.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "trace.h"

enum {
    PHASE_IDLE,
    PHASE_REQUEST,          /* a command came; the drive looks at it */
    PHASE_ACCEPTED,         /* READY says so; REQUEST is still on */
    PHASE_BUSY,             /* it runs */
    PHASE_STATUS,           /* the status bytes go to the host */
    PHASE_STATUS_TAKEN,     /* one is taken; REQUEST is still on */
};

#define CMD_REWIND      0x21
#define CMD_ERASE       0x22
#define CMD_RETENSION   0x24
#define CMD_WRITE       0x40
#define CMD_WRITE_MARK  0x60
#define CMD_READ        0x80
#define CMD_READ_MARK   0xa0
#define CMD_STATUS      0xc0

#define ST0_ANY         0x80
#define ST0_NO_CARTRIDGE 0x40
#define ST0_PROTECTED   0x10
#define ST0_END_OF_TAPE 0x08
#define ST0_DATA_ERROR  0x04
#define ST0_NOT_FOUND   0x02
#define ST0_FILEMARK    0x01
#define ST1_ANY         0x80
#define ST1_ILLEGAL     0x40
#define ST1_NO_DATA     0x20
#define ST1_BEGINNING   0x08
#define ST1_RESET       0x01

#define TAP_EOM         0xffffffffu

/*
 * Times in microseconds.  Drivers count on the time before a command is
 * accepted: UniStride's goes to sleep only after it gave the command, and
 * misses an interrupt that comes at once.
 */
#define ACCEPT_TIME     500
#define ANSWER_TIME     40
#define COMMAND_TIME    1000
#define BLOCK_TIME      200

static void qic02_changed(QIC02State *s)
{
    if (s->changed) {
        s->changed(s->opaque);
    }
}

static void qic02_set_ready(QIC02State *s, bool ready)
{
    if (s->ready != ready) {
        s->ready = ready;
        qic02_changed(s);
    }
}

static void qic02_after(QIC02State *s, int us)
{
    timer_mod(s->timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + us);
}

static bool qic02_loaded(QIC02State *s)
{
    return s->conf.blk && blk_is_inserted(s->conf.blk);
}

/* Something for the host to ask about: EXCEPTION, and no READY */
static void qic02_raise(QIC02State *s, uint8_t st0, uint8_t st1)
{
    trace_qic02_exception(st0, st1);
    s->status[0] |= st0;
    s->status[1] |= st1;
    s->mode = 0;
    s->buf_full = false;
    s->direction = false;
    s->phase = PHASE_IDLE;
    s->ready = false;
    s->exception = true;
    qic02_changed(s);
}

static void qic02_status_bytes(QIC02State *s)
{
    if (!qic02_loaded(s)) {
        s->status[0] |= ST0_NO_CARTRIDGE;
    } else if (!blk_is_writable(s->conf.blk)) {
        s->status[0] |= ST0_PROTECTED;
    }
    if (qic02_loaded(s) && !s->pos) {
        s->status[1] |= ST1_BEGINNING;
    }
    if (s->status[0]) {
        s->status[0] |= ST0_ANY;
    }
    if (s->status[1]) {
        s->status[1] |= ST1_ANY;
    }
}

/* -------- the tape -------- */

/* The length word at the position: false at the end of the image */
static bool qic02_word(QIC02State *s, uint32_t *word)
{
    uint8_t b[4];

    if (s->pos + 4 > blk_getlength(s->conf.blk) ||
        blk_pread(s->conf.blk, s->pos, 4, b, 0) < 0) {
        return false;
    }
    *word = ldl_le_p(b);
    return *word != TAP_EOM;
}

/* Get the next block for the host, or raise EXCEPTION */
static void qic02_next_block(QIC02State *s)
{
    uint32_t len;

    if (!qic02_word(s, &len)) {
        qic02_raise(s, ST0_DATA_ERROR | ST0_NOT_FOUND, ST1_NO_DATA);
        return;
    }
    if (!len) {
        s->pos += 4;
        qic02_raise(s, ST0_FILEMARK, 0);
        return;
    }
    if (len != QIC02_BLOCK ||
        blk_pread(s->conf.blk, s->pos + 4, QIC02_BLOCK, s->buf, 0) < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "qic02: a record of %u bytes at "
                      "%" PRIu64 " of the tape image\n", len, s->pos);
        qic02_raise(s, ST0_DATA_ERROR, 0);
        return;
    }
    s->pos += QIC02_BLOCK + 8;
    s->buf_pos = 0;
    s->buf_full = true;
    qic02_set_ready(s, true);
}

/* To the block after the next filemark */
static void qic02_skip_file(QIC02State *s)
{
    uint32_t len;

    while (qic02_word(s, &len)) {
        if (!len) {
            s->pos += 4;
            qic02_raise(s, ST0_FILEMARK, 0);
            return;
        }
        s->pos += QEMU_ALIGN_UP((uint64_t)(len & 0xffffff), 2) + 8;
    }
    qic02_raise(s, ST0_DATA_ERROR | ST0_NOT_FOUND, ST1_NO_DATA);
}

static bool qic02_put(QIC02State *s, const void *buf, int len)
{
    if (blk_pwrite(s->conf.blk, s->pos, len, buf, 0) < 0) {
        return false;
    }
    s->pos += len;
    return true;
}

/* What was written last is the end of the tape */
static bool qic02_put_block(QIC02State *s)
{
    uint8_t word[4];
    uint64_t start = s->pos;

    stl_le_p(word, QIC02_BLOCK);
    if (blk_truncate(s->conf.blk, start + QIC02_BLOCK + 8, false,
                     PREALLOC_MODE_OFF, 0, NULL) < 0 ||
        !qic02_put(s, word, 4) || !qic02_put(s, s->buf, QIC02_BLOCK) ||
        !qic02_put(s, word, 4)) {
        s->pos = start;
        return false;
    }
    return true;
}

static bool qic02_put_mark(QIC02State *s)
{
    static const uint8_t mark[4];

    return blk_truncate(s->conf.blk, s->pos + 4, false, PREALLOC_MODE_OFF,
                        0, NULL) >= 0 &&
           qic02_put(s, mark, 4);
}

/* -------- the commands -------- */

static void qic02_execute(QIC02State *s)
{
    if (s->command == CMD_STATUS) {
        qic02_status_bytes(s);
        s->status_pos = 0;
        s->phase = PHASE_STATUS;
        s->direction = true;
        qic02_set_ready(s, true);
        return;
    }
    if (!qic02_loaded(s)) {
        qic02_raise(s, ST0_NO_CARTRIDGE, 0);
        return;
    }
    if (s->mode && s->command != s->mode &&
        !(s->mode == CMD_WRITE && s->command == CMD_WRITE_MARK) &&
        !(s->mode == CMD_READ && s->command == CMD_READ_MARK)) {
        s->mode = 0;
        s->buf_full = false;
        s->direction = false;
    }
    s->phase = PHASE_IDLE;
    if (s->command == CMD_WRITE || s->command == CMD_WRITE_MARK ||
        s->command == CMD_ERASE) {
        if (!blk_is_writable(s->conf.blk)) {
            qic02_raise(s, ST0_PROTECTED, 0);
            return;
        }
    }

    switch (s->command) {
    case CMD_REWIND:
    case CMD_RETENSION:
        s->pos = 0;
        break;
    case CMD_ERASE:
        s->pos = 0;
        blk_truncate(s->conf.blk, 0, false, PREALLOC_MODE_OFF, 0, NULL);
        break;
    case CMD_READ:
        s->mode = CMD_READ;
        s->direction = true;
        if (!s->buf_full) {
            qic02_next_block(s);
            return;
        }
        break;
    case CMD_WRITE:
        s->mode = CMD_WRITE;
        s->buf_pos = 0;
        break;
    case CMD_WRITE_MARK:
        if (!qic02_put_mark(s)) {
            qic02_raise(s, ST0_DATA_ERROR, 0);
            return;
        }
        break;
    case CMD_READ_MARK:
        s->buf_full = false;
        qic02_skip_file(s);
        return;
    default:
        if ((s->command & 0xf0) <= 0x10) {
            break;          /* select a drive and a track: only one here */
        }
        qemu_log_mask(LOG_UNIMP, "qic02: command 0x%02x\n", s->command);
        qic02_raise(s, 0, ST1_ILLEGAL);
        return;
    }
    qic02_set_ready(s, true);
}

static void qic02_timer(void *opaque)
{
    QIC02State *s = opaque;

    switch (s->phase) {
    case PHASE_REQUEST:
        s->phase = PHASE_ACCEPTED;
        qic02_set_ready(s, true);
        break;
    case PHASE_BUSY:
        qic02_execute(s);
        break;
    case PHASE_STATUS:
        qic02_set_ready(s, true);
        break;
    case PHASE_IDLE:
        if (s->mode == CMD_READ && !s->buf_full) {
            qic02_next_block(s);
        } else {
            qic02_set_ready(s, true);
        }
        break;
    default:
        break;
    }
}

static void qic02_request(QIC02State *s, uint8_t bus)
{
    if (s->phase == PHASE_STATUS) {
        s->phase = PHASE_STATUS_TAKEN;
        qic02_set_ready(s, false);
        return;
    }
    timer_del(s->timer);
    s->command = bus;
    trace_qic02_command(bus, s->pos);
    if (s->exception && bus != CMD_STATUS) {
        /* the host must read the status first */
        return;
    }
    s->exception = false;
    s->phase = PHASE_REQUEST;
    qic02_set_ready(s, false);
    qic02_after(s, ACCEPT_TIME);
}

static void qic02_request_end(QIC02State *s)
{
    if (s->phase == PHASE_STATUS_TAKEN) {
        if (++s->status_pos < QIC02_STATUS) {
            s->phase = PHASE_STATUS;
            qic02_after(s, ANSWER_TIME);
        } else {
            memset(s->status, 0, sizeof(s->status));
            s->direction = s->mode == CMD_READ;
            s->phase = PHASE_IDLE;
            qic02_after(s, ANSWER_TIME);
        }
    } else if (s->phase == PHASE_ACCEPTED || s->phase == PHASE_REQUEST) {
        s->phase = PHASE_BUSY;
        qic02_set_ready(s, false);
        qic02_after(s, s->command == CMD_STATUS ? ANSWER_TIME :
                                                  COMMAND_TIME);
    }
}

static void qic02_hard_reset(QIC02State *s)
{
    timer_del(s->timer);
    memset(s->status, 0, sizeof(s->status));
    s->pos = 0;
    s->buf_full = false;
    qic02_raise(s, 0, ST1_RESET);
}

void qic02_set_lines(QIC02State *s, uint8_t bus, bool online, bool request,
                     bool reset)
{
    if (reset && !s->in_reset) {
        qic02_hard_reset(s);
    }
    s->in_reset = reset;
    if (reset) {
        s->request = request;
        s->online = online;
        return;
    }
    if (!online && s->online && s->mode) {
        /* the end of the reads or writes: the tape goes back to its start */
        if (s->mode == CMD_WRITE) {
            qic02_put_mark(s);
        }
        s->mode = 0;
        s->buf_full = false;
        s->direction = false;
        s->pos = 0;
        s->phase = PHASE_IDLE;
        qic02_set_ready(s, false);
        qic02_after(s, COMMAND_TIME);
    }
    s->online = online;
    if (request != s->request) {
        s->request = request;
        if (request) {
            qic02_request(s, bus);
        } else {
            qic02_request_end(s);
        }
    }
}

/* -------- the data -------- */

uint8_t qic02_bus(QIC02State *s)
{
    if (s->phase == PHASE_STATUS || s->phase == PHASE_STATUS_TAKEN) {
        return s->status[s->status_pos];
    }
    return s->buf_full ? s->buf[s->buf_pos] : 0;
}

bool qic02_can_transfer(QIC02State *s)
{
    return s->phase == PHASE_IDLE &&
           ((s->mode == CMD_READ && s->buf_full) ||
            (s->mode == CMD_WRITE && !timer_pending(s->timer)));
}

bool qic02_read_byte(QIC02State *s, uint8_t *val)
{
    if (s->mode != CMD_READ || !qic02_can_transfer(s)) {
        return false;
    }
    *val = s->buf[s->buf_pos++];
    if (s->buf_pos == QIC02_BLOCK) {
        s->buf_full = false;
        qic02_after(s, BLOCK_TIME);
    }
    qic02_set_ready(s, false);
    return true;
}

bool qic02_write_byte(QIC02State *s, uint8_t val)
{
    if (s->mode != CMD_WRITE || !qic02_can_transfer(s)) {
        return false;
    }
    s->buf[s->buf_pos++] = val;
    qic02_set_ready(s, false);
    if (s->buf_pos == QIC02_BLOCK) {
        s->buf_pos = 0;
        if (!qic02_put_block(s)) {
            qic02_raise(s, ST0_END_OF_TAPE, 0);
        } else {
            qic02_after(s, BLOCK_TIME);
        }
    }
    return true;
}

/* -------- the device -------- */

static void qic02_change_media(void *opaque, bool load, Error **errp)
{
    QIC02State *s = opaque;

    /* a new cartridge, or none: the host sees it at the next command */
    s->pos = 0;
    s->mode = 0;
    s->buf_full = false;
    if (load) {
        blkconf_apply_backend_options(&s->conf,
                                      !blk_supports_write_perm(s->conf.blk),
                                      true, errp);
    } else {
        blk_set_perm(s->conf.blk, 0, BLK_PERM_ALL, &error_abort);
    }
}

static const BlockDevOps qic02_block_ops = {
    .change_media_cb = qic02_change_media,
};

static void qic02_reset(DeviceState *dev)
{
    QIC02State *s = QIC02_TAPE(dev);

    s->online = s->request = s->in_reset = false;
    qic02_hard_reset(s);
}

static void qic02_realize(DeviceState *dev, Error **errp)
{
    QIC02State *s = QIC02_TAPE(dev);

    s->timer = timer_new_us(QEMU_CLOCK_VIRTUAL, qic02_timer, s);
    if (!s->conf.blk) {
        /* no cartridge, but one can come later */
        s->conf.blk = blk_new(qemu_get_aio_context(), 0, BLK_PERM_ALL);
        if (blk_attach_dev(s->conf.blk, dev) < 0) {
            error_setg(errp, "qic02: no drive");
            return;
        }
    } else if (!blkconf_blocksizes(&s->conf, errp) ||
               !blkconf_apply_backend_options(&s->conf,
                                    !blk_supports_write_perm(s->conf.blk),
                                    true, errp)) {
        return;
    }
    blk_set_dev_ops(s->conf.blk, &qic02_block_ops, s);
}

static int qic02_post_load(void *opaque, int version_id)
{
    QIC02State *s = opaque;

    return s->status_pos <= QIC02_STATUS && s->buf_pos < QIC02_BLOCK ?
           0 : -EINVAL;
}

static const VMStateDescription vmstate_qic02 = {
    .name = TYPE_QIC02_TAPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = qic02_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, QIC02State),
        VMSTATE_BOOL(ready, QIC02State),
        VMSTATE_BOOL(exception, QIC02State),
        VMSTATE_BOOL(direction, QIC02State),
        VMSTATE_BOOL(online, QIC02State),
        VMSTATE_BOOL(request, QIC02State),
        VMSTATE_BOOL(in_reset, QIC02State),
        VMSTATE_UINT8(phase, QIC02State),
        VMSTATE_UINT8(command, QIC02State),
        VMSTATE_UINT8(mode, QIC02State),
        VMSTATE_UINT8_ARRAY(status, QIC02State, QIC02_STATUS),
        VMSTATE_UINT8(status_pos, QIC02State),
        VMSTATE_UINT64(pos, QIC02State),
        VMSTATE_UINT8_ARRAY(buf, QIC02State, QIC02_BLOCK),
        VMSTATE_UINT32(buf_pos, QIC02State),
        VMSTATE_BOOL(buf_full, QIC02State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property qic02_properties[] = {
    DEFINE_BLOCK_PROPERTIES(QIC02State, conf),
};

static void qic02_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "QIC-02 cartridge tape drive (SIMH .tap image)";
    dc->realize = qic02_realize;
    dc->vmsd = &vmstate_qic02;
    /* it needs the cable to a board */
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, qic02_reset);
    device_class_set_props(dc, qic02_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo qic02_types[] = {
    {
        .name = TYPE_QIC02_TAPE,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(QIC02State),
        .class_init = qic02_class_init,
    },
};

DEFINE_TYPES(qic02_types)
