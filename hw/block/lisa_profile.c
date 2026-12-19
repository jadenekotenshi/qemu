/*
 * Apple ProFile hard disk, on a Lisa parallel port
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The ProFile talks over 8 data lines with CMD, BSY, R/W and PSTRB, as the
 * Lisa boot ROM's PROREAD and the Lisa OS's PROFASM drive it:
 *
 * - The Lisa lowers CMD.  The drive puts a reply on the bus and lowers
 *   BSY: $01 when idle (send a command), then $02 for a read, $03 for a
 *   write, $04 for a write with verify, $06 when the data to write is in.
 * - The Lisa answers $55 on the bus and raises CMD.  The drive does what
 *   the reply said, staying busy for a while, then raises BSY.  Any other
 *   answer sends it back to idle.
 * - Bytes then move one per PSTRB pulse: the 6 bytes of the command
 *   (type 0 read, 1 write, 2 write with verify; the block number, 3
 *   bytes; the retry count; the sparing threshold), the 532 bytes of a
 *   block to write, or 4 status bytes and the block read: 20 tag bytes
 *   then 512 data bytes.
 * - Block $FFFFFF holds the drive's description and spare table.
 *
 * BSY changes on timers, never at once: operating systems (UniPlus and
 * XENIX among them) take its rising edge as an interrupt through CA1.
 *
 * The image is an AaruFormat one of an Apple ProFile or Widget (whose
 * sectors keep their 20-byte tags beside them), raw 532-byte blocks, data
 * first, then the tag, or a DiskCopy 4.2 file with 20-byte tags (as LisaEm
 * makes them).
 * A 5 MB ProFile has 9728 blocks, a 10 MB one 19456.
 *
 * With "widget" set it is the Lisa 2/10's internal Widget, as the Lisa OS
 * driver (PROFILEASM) and boot loader (LDPROF) drive it.  Its blocks go
 * over the wire data first, then the 20-byte header, also for the ProFile's
 * 6-byte commands (high nibble 0); "tags-first" makes it the disk of a
 * system that takes them tag first (see wire_tag_first()).  Its own
 * commands give their length in the low nibble of the first byte and end
 * with a check byte:
 * - $26 cmd count block(3): read (cmd 0) or write (cmd 1) up to 127
 *   blocks.  A read answers $22 for each block, giving 4 status bytes and
 *   the block; a write takes each block straight after the command or the
 *   last block, answers $23 for each, then $27 and 4 status bytes.
 * - $12 $0D: the spare table, answered $0F, then 4 status bytes and 512
 *   bytes; the driver checks the interleave in it.
 * - $13 $01 $05: the controller's state, answered $03 and 4 bytes.
 * The Lisa answers $69 when it is done with the drive.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/block/lisa_profile.h"
#include "system/block-backend.h"
#include "migration/vmstate.h"
#include "trace.h"

#define DC42_HEADER     0x54

#define REPLY_NS        (20 * SCALE_US)     /* CMD to BSY low */
#define HANDSHAKE_NS    (50 * SCALE_US)     /* $55 to BSY high */
#define SEEK_NS         (1 * SCALE_MS)      /* $55 to a read or write done */

enum {
    PROF_IDLE,
    PROF_REPLY,     /* reply on the bus, BSY low, waiting for CMD to rise */
    PROF_COMMAND,   /* taking the command bytes */
    PROF_RECEIVE,   /* taking a block to write */
    PROF_SEND,      /* giving status and data */
    PROF_WAIT,      /* busy, then next_state */
    PROF_WDONE,     /* a Widget's blocks are all written: answer $27 */
};

static void profile_set_busy(LisaProfileState *s, bool busy)
{
    if (s->busy != busy) {
        s->busy = busy;
        trace_lisa_profile_bsy(busy);
        qemu_set_irq(s->bsy, !busy);
    }
}

/* -------- the image -------- */

static int64_t profile_tag_offset(LisaProfileState *s, uint32_t block)
{
    if (s->dc42) {
        return DC42_HEADER + (int64_t)s->blocks * 512 + block * PROFILE_TAG;
    }
    return (int64_t)block * PROFILE_BLOCK + 512;
}

static int64_t profile_data_offset(LisaProfileState *s, uint32_t block)
{
    if (s->dc42) {
        return DC42_HEADER + (int64_t)block * 512;
    }
    return (int64_t)block * PROFILE_BLOCK;
}

/*
 * The description of the drive, in block $FFFFFF, from the first byte on
 * the wire: the Lisa OS takes byte 14 (non-zero for a Widget) and the size
 * in bytes 18-20.
 */
static void profile_spare_table(LisaProfileState *s, uint8_t *b)
{
    memset(b, 0, PROFILE_BLOCK);
    memcpy(b, s->widget ? "WIDGET-10    " :
              s->blocks > 9728 ? "PROFILE 10   " : "PROFILE      ", 13);
    if (s->widget) {
        b[14] = 0x01;                           /* the device: a Widget */
    } else {
        b[15] = s->blocks > 9728 ? 0x10 : 0x00; /* 10 MB or 5 MB */
    }
    b[16] = 0x03;                               /* firmware revision */
    b[17] = 0x98;
    b[18] = s->blocks >> 16;
    b[19] = s->blocks >> 8;
    b[20] = s->blocks;
    b[21] = PROFILE_BLOCK >> 8;
    b[22] = PROFILE_BLOCK & 0xff;
    b[23] = 0x20;                               /* spare blocks */
    b[24] = 0;                                  /* spares used */
    b[25] = 0;                                  /* bad blocks */
    memset(b + 26, 0xff, 6);                    /* empty lists */
}

static uint32_t profile_block(LisaProfileState *s)
{
    return (s->command[1] << 16) | (s->command[2] << 8) | s->command[3];
}

/* A Widget command: its class in the high nibble of its first byte */
static bool widget_cmd(LisaProfileState *s)
{
    return s->widget && (s->command[0] >> 4) != 0;
}

/*
 * Where the tag and the data go in the 532 bytes on the wire.  A ProFile
 * sends the 20-byte tag first, then the data.  A Widget keeps and sends the
 * data first, then its 20-byte header, whichever commands it is given: the
 * Lisa OS reads it with ProFile commands and takes it so.  A system made
 * for the ProFile (UniPlus, XENIX) takes the first 20 bytes as its tag
 * there too; with "tags-first" set the Widget is that system's disk, and
 * the image keeps what it means as data and as a ProFile tag (converted to
 * the Widget's header and back).  Images keep each block's data, then its
 * tag.
 */
static bool wire_tag_first(LisaProfileState *s)
{
    return !s->widget || (s->tags_first && !widget_cmd(s));
}

static uint8_t *wire_tag(LisaProfileState *s, uint8_t *b)
{
    return wire_tag_first(s) ? b : b + 512;
}

static uint8_t *wire_data(LisaProfileState *s, uint8_t *b)
{
    return wire_tag_first(s) ? b + PROFILE_TAG : b;
}

static BlockSectorTagFormat wire_tag_format(LisaProfileState *s)
{
    return wire_tag_first(s) ? BLOCK_SECTOR_TAG_PROFILE :
                               BLOCK_SECTOR_TAG_WIDGET;
}

/* The bytes a command takes: a Widget's give their length, then a check */
static int profile_cmd_len(LisaProfileState *s)
{
    return widget_cmd(s) ? (s->command[0] & 15) + 1 : 6;
}

/* An image whose sectors keep their tags: data and tag of a block */
static int profile_tagged_read(LisaProfileState *s, uint32_t block,
                               uint8_t *b)
{
    if (blk_pread(s->blk, (int64_t)block * 512, 512, wire_data(s, b), 0) < 0 ||
        blk_pread_sector_tag(s->blk, block, wire_tag(s, b),
                             wire_tag_format(s)) < 0) {
        return -1;
    }
    return 0;
}

static int profile_tagged_write(LisaProfileState *s, uint32_t block,
                                uint8_t *b)
{
    if (blk_pwrite(s->blk, (int64_t)block * 512, 512, wire_data(s, b), 0) < 0 ||
        blk_pwrite_sector_tag(s->blk, block, wire_tag(s, b),
                              wire_tag_format(s)) < 0) {
        return -1;
    }
    return 0;
}

static void profile_read(LisaProfileState *s, uint32_t block)
{
    uint8_t *b = s->buf + 4;

    memset(s->buf, 0, 4);
    trace_lisa_profile_read(block, s->command[0]);
    if (block == 0xffffff) {
        profile_spare_table(s, b);
    } else if (s->tagged && block < s->blocks) {
        if (profile_tagged_read(s, block, b) < 0) {
            memset(b, 0, PROFILE_BLOCK);
            s->buf[0] = 0x04;
        }
    } else if (block >= s->blocks ||
               blk_pread(s->blk, profile_tag_offset(s, block), PROFILE_TAG,
                         wire_tag(s, b), 0) < 0 ||
               blk_pread(s->blk, profile_data_offset(s, block), 512,
                         wire_data(s, b), 0) < 0) {
        memset(b, 0, PROFILE_BLOCK);
        s->buf[0] = 0x04;       /* unrecoverable read error */
    }
    s->pos = 0;
    s->len = 4 + PROFILE_BLOCK;
}

static void profile_write(LisaProfileState *s, uint32_t block)
{
    uint8_t *b = s->buf + 4;

    trace_lisa_profile_write(block, s->command[0]);
    if (block >= s->blocks || !blk_is_writable(s->blk) ||
        (s->tagged && profile_tagged_write(s, block, b) < 0) ||
        (!s->tagged &&
         (blk_pwrite(s->blk, profile_tag_offset(s, block), PROFILE_TAG,
                     wire_tag(s, b), 0) < 0 ||
          blk_pwrite(s->blk, profile_data_offset(s, block), 512,
                     wire_data(s, b), 0) < 0))) {
        memset(s->buf, 0, 4);
        s->buf[0] = 0x04;
    } else {
        memset(s->buf, 0, 4);
    }
    s->pos = 0;
    s->len = 4;
}

/* The Widget's spare table: the driver checks its interleave map */
static void widget_spare_table(LisaProfileState *s)
{
    uint8_t *b = s->buf + 4;

    memset(s->buf, 0, sizeof(s->buf));
    b[9] = 0x01;                        /* soft interleave in use */
    b[454] = 0x00;                      /* the interleave map */
    b[455] = 0x0c;
    b[456] = 0x05;
    b[457] = 0x11;
    s->pos = 0;
    s->len = 4 + 512;
}

/* A Widget command is complete */
static void widget_command_done(LisaProfileState *s)
{
    if (s->command[0] == 0x26) {
        s->multi_block = (s->command[3] << 16) | (s->command[4] << 8) |
                         s->command[5];
        s->multi_left = MAX(s->command[2], 1);
        if (s->command[1] == 1) {
            /* the first block to write follows at once */
            s->state = PROF_RECEIVE;
            s->pos = 0;
            s->len = PROFILE_BLOCK;
        }
    }
}

/* -------- the handshake -------- */

static void profile_timer(void *opaque)
{
    LisaProfileState *s = opaque;

    if (s->state == PROF_IDLE && s->cmd) {
        /* CMD went low: reply */
        s->state = PROF_REPLY;
        profile_set_busy(s, true);
    } else if (s->state == PROF_WAIT) {
        s->state = s->next_state;
        profile_set_busy(s, false);
    }
}

/* What the drive replies when CMD goes low in each state */
static uint8_t profile_reply_for(LisaProfileState *s, int state)
{
    switch (state) {
    case PROF_COMMAND:
        if (widget_cmd(s)) {
            switch (s->command[0]) {
            case 0x26:
                return 0x22;    /* a read: here comes the first block */
            case 0x12:
                return 0x0f;    /* the spare table */
            case 0x13:
                return 0x03;    /* the controller's state */
            default:
                return 0x01;
            }
        }
        switch (s->command[0]) {
        case 1:
            return 0x03;
        case 2:
            return 0x04;
        default:
            return 0x02;
        }
    case PROF_RECEIVE:
        if (widget_cmd(s)) {
            return 0x23;        /* a block to write is in */
        }
        return 0x06;
    case PROF_WDONE:
        return 0x27;
    case PROF_SEND:
        if (widget_cmd(s) && s->command[0] == 0x26 && s->command[1] == 0 &&
            s->multi_left > 0) {
            return 0x22;        /* the next block of a read */
        }
        return 0x01;
    default:
        return 0x01;
    }
}

void lisa_profile_control(LisaProfileState *s, bool cmd_low, bool lisa_reads,
                          uint8_t bus)
{
    bool was = s->cmd;

    s->lisa_reads = lisa_reads;
    s->cmd = cmd_low;
    if (cmd_low && !was) {
        if (s->state == PROF_WAIT) {
            return;
        }
        s->reply = profile_reply_for(s, s->state);
        trace_lisa_profile_reply(s->reply);
        s->next_state = s->state;
        s->state = PROF_IDLE;
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + REPLY_NS);
    } else if (!cmd_low && was && s->state == PROF_REPLY) {
        int64_t delay = HANDSHAKE_NS;

        trace_lisa_profile_answer(bus);
        if (bus != 0x55) {
            s->next_state = PROF_IDLE;
        } else {
            switch (s->reply) {
            case 0x01:
                s->ncommand = 0;
                memset(s->command, 0, sizeof(s->command));
                s->multi_left = 0;
                s->next_state = PROF_COMMAND;
                break;
            case 0x02:
                profile_read(s, profile_block(s));
                s->next_state = PROF_SEND;
                delay = SEEK_NS;
                break;
            case 0x03:
                if (widget_cmd(s)) {
                    /* the controller's state: all well */
                    memset(s->buf, 0, 4);
                    s->pos = 0;
                    s->len = 4;
                    s->next_state = PROF_SEND;
                    break;
                }
                /* fall through */
            case 0x04:
                s->pos = 0;
                s->len = PROFILE_BLOCK;
                s->next_state = PROF_RECEIVE;
                break;
            case 0x06:
                profile_write(s, profile_block(s));
                s->next_state = PROF_SEND;
                delay = SEEK_NS;
                break;
            case 0x0f:
                widget_spare_table(s);
                s->next_state = PROF_SEND;
                delay = SEEK_NS;
                break;
            case 0x22:
                profile_read(s, s->multi_block++);
                s->multi_left--;
                s->next_state = PROF_SEND;
                delay = SEEK_NS;
                break;
            case 0x23:
                profile_write(s, s->multi_block++);
                s->multi_left--;
                s->pos = 0;
                s->len = PROFILE_BLOCK;
                s->next_state = s->multi_left > 0 ? PROF_RECEIVE : PROF_WDONE;
                delay = SEEK_NS;
                break;
            case 0x27:
                memset(s->buf, 0, 4);
                s->pos = 0;
                s->len = 4;
                s->next_state = PROF_SEND;
                break;
            }
        }
        s->state = PROF_WAIT;
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
    } else if (!cmd_low && was && s->state == PROF_IDLE) {
        /* CMD came and went before the drive replied */
        timer_del(s->timer);
        s->state = s->next_state;
    }
}

void lisa_profile_strobe(LisaProfileState *s, uint8_t bus)
{
    switch (s->state) {
    case PROF_COMMAND:
        if (s->ncommand < sizeof(s->command)) {
            s->command[s->ncommand++] = bus;
        }
        if (s->widget && s->ncommand == profile_cmd_len(s) &&
            widget_cmd(s)) {
            widget_command_done(s);
        }
        break;
    case PROF_RECEIVE:
        if (s->pos < s->len) {
            s->buf[4 + s->pos++] = bus;
        }
        break;
    case PROF_SEND:
        if (s->pos < s->len) {
            s->pos++;
        }
        break;
    }
}

int lisa_profile_data(LisaProfileState *s)
{
    if (s->state == PROF_REPLY) {
        return s->reply;
    }
    if (s->state == PROF_SEND && s->lisa_reads) {
        return s->pos < s->len ? s->buf[s->pos] : 0;
    }
    return -1;
}

bool lisa_profile_busy(LisaProfileState *s)
{
    return s->busy;
}

void lisa_profile_reset(LisaProfileState *s)
{
    timer_del(s->timer);
    s->state = PROF_IDLE;
    s->next_state = PROF_IDLE;
    s->cmd = false;
    profile_set_busy(s, false);
}

static void lisa_profile_reset_hold(Object *obj, ResetType type)
{
    lisa_profile_reset(LISA_PROFILE(obj));
}

static void lisa_profile_realize(DeviceState *dev, Error **errp)
{
    LisaProfileState *s = LISA_PROFILE(dev);
    int64_t size;
    int tag_size;
    uint8_t h[DC42_HEADER];

    if (!s->blk || !blk_is_inserted(s->blk)) {
        error_setg(errp, "lisa-profile: no image");
        return;
    }
    if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ |
                     (blk_supports_write_perm(s->blk) ? BLK_PERM_WRITE : 0),
                     BLK_PERM_ALL, errp) < 0) {
        return;
    }
    size = blk_getlength(s->blk);
    if (size < 0) {
        error_setg(errp, "lisa-profile: cannot get the size of the image");
        return;
    }
    s->tagged = false;
    s->dc42 = false;
    tag_size = blk_sector_tag_size(s->blk);
    if (tag_size > 0) {
        if (tag_size != PROFILE_TAG || size % 512) {
            error_setg(errp, "lisa-profile: the image keeps %d-byte sector "
                       "tags, not a ProFile's or Widget's 20", tag_size);
            return;
        }
        s->tagged = true;
        s->blocks = size / 512;
    } else if (size >= DC42_HEADER &&
        blk_pread(s->blk, 0, DC42_HEADER, h, 0) >= 0 &&
        h[0] < 64 && lduw_be_p(h + 0x52) == 0x0100 &&
        DC42_HEADER + (int64_t)ldl_be_p(h + 0x40) + ldl_be_p(h + 0x44) <=
        size && ldl_be_p(h + 0x40) % 512 == 0 &&
        ldl_be_p(h + 0x44) == ldl_be_p(h + 0x40) / 512 * PROFILE_TAG) {
        s->dc42 = true;
        s->blocks = ldl_be_p(h + 0x40) / 512;
    } else if (size % PROFILE_BLOCK == 0) {
        s->dc42 = false;
        s->blocks = size / PROFILE_BLOCK;
    } else {
        error_setg(errp, "lisa-profile: the image is neither 532-byte "
                   "blocks nor a DiskCopy 4.2 file with 20-byte tags");
        return;
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, profile_timer, s);
}

static void lisa_profile_init(Object *obj)
{
    LisaProfileState *s = LISA_PROFILE(obj);

    qdev_init_gpio_out_named(DEVICE(obj), &s->bsy, "bsy", 1);
}

static int lisa_profile_post_load(void *opaque, int version_id)
{
    LisaProfileState *s = opaque;

    /* a block taken goes to buf[4 + pos], a block given comes from buf[pos] */
    if (s->state < PROF_IDLE || s->state > PROF_WDONE ||
        s->next_state < PROF_IDLE || s->next_state > PROF_WDONE ||
        s->ncommand < 0 || s->ncommand > sizeof(s->command) ||
        s->len < 0 || s->len > sizeof(s->buf) ||
        (s->state == PROF_RECEIVE && s->len > PROFILE_BLOCK) ||
        s->pos < 0 || s->pos > s->len) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_lisa_profile = {
    .name = "lisa-profile",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = lisa_profile_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(state, LisaProfileState),
        VMSTATE_BOOL(busy, LisaProfileState),
        VMSTATE_UINT8(reply, LisaProfileState),
        VMSTATE_BOOL(cmd, LisaProfileState),
        VMSTATE_BOOL(lisa_reads, LisaProfileState),
        VMSTATE_UINT8_ARRAY(command, LisaProfileState, 16),
        VMSTATE_UINT32(multi_block, LisaProfileState),
        VMSTATE_INT32(multi_left, LisaProfileState),
        VMSTATE_INT32(ncommand, LisaProfileState),
        VMSTATE_UINT8_ARRAY(buf, LisaProfileState, 4 + PROFILE_BLOCK),
        VMSTATE_INT32(pos, LisaProfileState),
        VMSTATE_INT32(len, LisaProfileState),
        VMSTATE_TIMER_PTR(timer, LisaProfileState),
        VMSTATE_INT32(next_state, LisaProfileState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lisa_profile_properties[] = {
    DEFINE_PROP_DRIVE("drive", LisaProfileState, blk),
    /* the Lisa 2/10's internal Widget, not a ProFile */
    DEFINE_PROP_BOOL("widget", LisaProfileState, widget, false),
    DEFINE_PROP_BOOL("tags-first", LisaProfileState, tags_first, false),
};

static void lisa_profile_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = lisa_profile_realize;
    dc->vmsd = &vmstate_lisa_profile;
    rc->phases.hold = lisa_profile_reset_hold;
    device_class_set_props(dc, lisa_profile_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo lisa_profile_info = {
    .name = TYPE_LISA_PROFILE,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(LisaProfileState),
    .instance_init = lisa_profile_init,
    .class_init = lisa_profile_class_init,
};

static void lisa_profile_register_types(void)
{
    type_register_static(&lisa_profile_info);
}

type_init(lisa_profile_register_types)
