/*
 * Hitachi HD63463 ST506 hard disc controller, as on the Acorn A4x0 and
 * R140 boards and the AKD52 expansion card.
 *
 * The host writes a command, after up to eight 16-bit parameter words
 * (drive, cylinder, head, sector, count...); results come back as
 * parameter words too.  Sector data (256 bytes) goes through a buffer
 * the host reads or fills a word at a time while the data request is
 * up, which on the A4x0 also raises the interrupt.  Status bits: busy,
 * parameters rejected/ready, command end, seek end, drive error,
 * abnormal end; bits 5-3 interrupt unless masked by the specify
 * command's OM1.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the HD63463 data sheet and Arculator (st506.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/block/hd63463.h"
#include "system/block-backend.h"
#include "migration/vmstate.h"
#include "trace.h"

#define ST_BUSY         0x80
#define ST_PARAMREJ     0x40
#define ST_COMEND       0x20
#define ST_SEEKEND      0x10
#define ST_DRIVEERR     0x08
#define ST_ABNEND       0x04

#define ERR_TOV         0x58    /* sector not found */
#define ERR_IPH         0x3c    /* bad head */
#define ERR_NSC         0x24    /* bad cylinder */
#define ERR_NRY         0x20    /* drive not ready */

#define CMD_DELAY_NS        (5 * SCALE_MS)
#define SECTOR_DELAY_NS     (500 * SCALE_US)

#define SECTOR_SIZE     256
#define BUF_END         (16 + SECTOR_SIZE)

static void hd_update_irq(HD63463State *s)
{
    qemu_set_irq(s->irq, (s->status & ~s->om1 & 0x38) || s->drq);
}

static void hd_error(HD63463State *s, uint8_t err)
{
    s->status = ST_ABNEND | ST_COMEND;
    s->drq = false;
    s->ssb = err;
    hd_update_irq(s);
    /* the results move up two words, the error goes in word 0 */
    memmove(&s->param[2], &s->param[0], 10);
    s->param[0] = 0;
    s->param[1] = err;
    s->rp = s->wp = 0;
}

static void hd_end(HD63463State *s)
{
    memmove(&s->param[2], &s->param[0], 10);
    s->param[0] = s->param[1] = 0;
    s->rp = s->wp = 0;
    s->status = (s->status | ST_COMEND | ST_PARAMREJ) & ~ST_BUSY;
    s->drq = false;
    hd_update_irq(s);
}

static bool hd_pick_drive(HD63463State *s)
{
    if (s->param[0] != 1 && s->param[0] != 2) {
        hd_error(s, ERR_NRY);
        return false;
    }
    s->drive = s->param[0] - 1;
    if (!s->blk[s->drive]) {
        hd_error(s, ERR_NRY);
        return false;
    }
    return true;
}

static bool hd_check_chs(HD63463State *s)
{
    int d = s->drive;

    if (s->lcyl > s->nc[d]) {
        hd_error(s, ERR_NSC);
        return false;
    }
    if (s->lhead > s->nh[d]) {
        hd_error(s, ERR_IPH);
        return false;
    }
    if (s->lcyl >= s->cyls[d] || s->lhead >= s->heads[d] ||
        s->lsect >= s->secs[d] || s->lsect > s->ns[d]) {
        hd_error(s, ERR_TOV);
        return false;
    }
    return true;
}

static int64_t hd_offset(HD63463State *s)
{
    int d = s->drive;

    return (((int64_t)s->lcyl * s->heads[d] + s->lhead) * s->secs[d] +
            s->lsect) * SECTOR_SIZE;
}

static void hd_next_sector(HD63463State *s)
{
    if (++s->lsect > s->ns[s->drive]) {
        s->lsect = 0;
        s->lhead++;
    }
}

static void hd_report_position(HD63463State *s)
{
    s->param[2] = s->lcyl >> 8;
    s->param[3] = s->lcyl;
    s->param[4] = s->lhead;
    s->param[5] = s->lsect;
    s->param[6] = s->oplen >> 8;
    s->param[7] = s->oplen;
}

/* read, check, write and format take drive, cylinder, head, sector, count */
static bool hd_start_transfer(HD63463State *s)
{
    if (!hd_pick_drive(s)) {
        return false;
    }
    s->lcyl = (s->param[2] << 8) | s->param[3];
    s->lhead = s->param[4];
    s->lsect = s->param[5];
    s->oplen = (s->param[6] << 8) | s->param[7];
    trace_hd63463_transfer(s->command, s->drive, s->lcyl, s->lhead,
                           s->lsect, s->oplen);
    if (!hd_check_chs(s)) {
        return false;
    }
    s->status |= ST_BUSY;
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              CMD_DELAY_NS);
    return true;
}

static void hd_command(HD63463State *s, uint8_t v)
{
    trace_hd63463_command(v);
    if ((s->status & ST_BUSY) && v != 0xf0) {
        return;
    }
    s->drq = false;
    if (v != 0xf0) {
        s->status = ST_PARAMREJ;
    }
    s->wp = s->rp = 0;
    s->command = v;
    if (v != 0x08 && v != 0xf0) {
        s->ssb = 0;
    }

    switch (v) {
    case 0x00:
    case 0xff:      /* RISC iX's driver issues it at start: nothing to do */
        return;
    case 0x08:      /* recall */
        s->status = 0;
        hd_update_irq(s);
        return;
    case 0x10:      /* enable polling */
    case 0x18:      /* disable polling */
        s->status &= ~ST_PARAMREJ;
        return;
    case 0x28: {    /* check drive */
        uint8_t unit = s->param[0] & 3;

        if (!hd_pick_drive(s)) {
            return;
        }
        s->status = 0;
        memset(s->param, 0, 6);
        s->param[2] = unit;
        s->param[4] = s->track[s->drive] ? 0xc0 : 0xe0;
        return;
    }
    case 0x40:      /* read data */
    case 0x48:      /* check data */
        hd_start_transfer(s);
        return;
    case 0x87:      /* write data */
        if (hd_start_transfer(s)) {
            s->first = true;
        }
        return;
    case 0xa3:      /* write format */
        if (!hd_pick_drive(s)) {
            return;
        }
        s->lcyl = s->track[s->drive];
        s->lhead = s->param[1];
        s->lsect = 0;
        s->oplen = (s->param[2] << 8) | s->param[3];
        if (!hd_check_chs(s)) {
            return;
        }
        s->status |= ST_BUSY;
        s->first = true;
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  CMD_DELAY_NS);
        return;
    case 0xc0:      /* seek */
        if (!hd_pick_drive(s)) {
            return;
        }
        s->track[s->drive] = (s->param[2] << 8) | s->param[3];
        memset(s->param, 0, 3);
        s->param[3] = s->cul;
        s->status |= ST_COMEND | ST_SEEKEND;
        hd_update_irq(s);
        return;
    case 0xc8:      /* recalibrate */
        if (!hd_pick_drive(s)) {
            return;
        }
        s->track[s->drive] = 0;
        memset(s->param, 0, 3);
        s->param[3] = s->cul;
        s->status |= ST_SEEKEND;
        return;
    case 0xe8:      /* specify */
        s->status = ST_PARAMREJ;
        s->om1 = s->param[1];
        s->cul = s->param[3];
        for (int d = 0; d < HD63463_DRIVES; d++) {
            if (s->cul & (2 << d)) {
                s->nc[d] = s->param[5] | ((s->param[4] & 3) << 8);
                s->nh[d] = s->param[6];
                s->ns[d] = s->param[7];
            }
        }
        s->param[0] = s->param[1] = 0;
        return;
    case 0xf0:      /* abort */
        timer_del(s->timer);
        s->status = (s->status & ST_PARAMREJ) | ST_COMEND;
        s->param[0] = 0;
        s->param[1] = 4;
        hd_update_irq(s);
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "hd63463: command 0x%02x\n", v);
        hd_error(s, ERR_NRY);
        return;
    }
}

static void hd_timer(void *opaque)
{
    HD63463State *s = opaque;
    BlockBackend *blk = s->blk[s->drive];

    switch (s->command) {
    case 0x40:      /* read: the next sector into the buffer */
    case 0x48:
        if (!s->oplen) {
            hd_end(s);
            return;
        }
        if (!hd_check_chs(s)) {
            return;
        }
        s->oplen--;
        if (s->command == 0x48) {
            hd_next_sector(s);
            hd_report_position(s);
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      SECTOR_DELAY_NS);
            return;
        }
        if (blk_pread(blk, hd_offset(s), SECTOR_SIZE, s->buffer, 0) < 0) {
            hd_error(s, ERR_TOV);
            return;
        }
        s->rp = 16;
        s->drq = true;
        hd_next_sector(s);
        hd_report_position(s);
        hd_update_irq(s);
        return;
    case 0x87:      /* write: the buffer to the disc, then ask for more */
        if (s->first) {
            s->first = false;
        } else {
            if (blk_pwrite(blk, hd_offset(s), SECTOR_SIZE, s->buffer, 0) < 0) {
                hd_error(s, ERR_TOV);
                return;
            }
            s->oplen--;
            if (!s->oplen) {
                hd_end(s);
                return;
            }
            hd_next_sector(s);
            if (!hd_check_chs(s)) {
                return;
            }
            hd_report_position(s);
        }
        s->rp = 16;
        s->drq = true;
        hd_update_irq(s);
        return;
    case 0xa3:      /* format: the buffer holds 64 sector IDs of a track */
        if (s->first) {
            s->first = false;
        } else {
            static const uint8_t blank[SECTOR_SIZE];

            for (int c = 0; c < SECTOR_SIZE && s->oplen; c += 4) {
                if (!hd_check_chs(s)) {
                    return;
                }
                s->oplen--;
                blk_pwrite(blk, hd_offset(s), SECTOR_SIZE, blank, 0);
                hd_next_sector(s);
            }
            if (!s->oplen) {
                hd_end(s);
                return;
            }
        }
        s->rp = 16;
        s->drq = true;
        hd_update_irq(s);
        return;
    }
}

/* the sector buffer, a little-endian word at a time */
static uint32_t hd_buffer_read(HD63463State *s)
{
    uint32_t v;

    if (s->rp < 16 || s->rp >= BUF_END) {
        if (s->rp > 16) {
            s->drq = false;
            hd_update_irq(s);
        }
        return 0;
    }
    v = lduw_le_p(&s->buffer[s->rp - 16]);
    s->rp += 2;
    if (s->rp == BUF_END) {
        s->drq = false;
        hd_update_irq(s);
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  SECTOR_DELAY_NS);
    }
    return v;
}

static void hd_buffer_write(HD63463State *s, uint16_t v)
{
    if (s->rp < 16 || s->rp >= BUF_END) {
        if (s->rp > 16) {
            s->drq = false;
            hd_update_irq(s);
        }
        return;
    }
    stw_le_p(&s->buffer[s->rp - 16], v);
    s->rp += 2;
    if (s->rp == BUF_END) {
        s->drq = false;
        hd_update_irq(s);
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  SECTOR_DELAY_NS);
    }
}

uint32_t hd63463_read(HD63463State *s, unsigned off)
{
    uint32_t v;

    switch (off & 0x3c) {
    case 0x08:
    case 0x0c:
        v = hd_buffer_read(s);
        break;
    case 0x20:
        v = s->status << 8;
        break;
    case 0x24:
        if (s->rp < 16) {
            v = (s->param[s->rp] << 8) | s->param[s->rp + 1];
            s->rp += 2;
        } else {
            v = hd_buffer_read(s);
        }
        break;
    default:
        v = 0xffff;
        break;
    }
    trace_hd63463_read(off & 0x3c, v);
    return v;
}

void hd63463_write(HD63463State *s, unsigned off, uint32_t v)
{
    trace_hd63463_write(off & 0x3c, v);
    switch (off & 0x3c) {
    case 0x00:
        hd_command(s, v);
        break;
    case 0x04:
        if (s->wp < 16) {
            s->param[s->wp] = v >> 8;
            s->param[s->wp + 1] = v;
            s->wp += 2;
            if (s->wp >= 16) {
                s->status |= ST_PARAMREJ;
            }
        }
        break;
    case 0x28:
    case 0x2c:
        hd_buffer_write(s, v);
        break;
    default:
        break;
    }
}

static void hd63463_reset(DeviceState *dev)
{
    HD63463State *s = HD63463(dev);

    timer_del(s->timer);
    s->status = 0;
    s->rp = s->wp = 0;
    s->drq = false;
    s->om1 = 0;
    for (int d = 0; d < HD63463_DRIVES; d++) {
        s->nc[d] = s->cyls[d];
        s->nh[d] = s->heads[d];
        s->ns[d] = s->secs[d];
        s->track[d] = 0;
    }
    hd_update_irq(s);
}

static void hd63463_realize(DeviceState *dev, Error **errp)
{
    HD63463State *s = HD63463(dev);

    for (int d = 0; d < HD63463_DRIVES; d++) {
        if (!s->blk[d]) {
            continue;
        }
        if (!blk_supports_write_perm(s->blk[d])) {
            error_setg(errp, "hd63463: drive %d is read-only", d);
            return;
        }
        if (blk_set_perm(s->blk[d], BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, errp) < 0) {
            return;
        }
        if (!s->cyls[d] || !s->heads[d] || !s->secs[d]) {
            error_setg(errp, "hd63463: drive %d has no geometry", d);
            return;
        }
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hd_timer, s);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

/* A saved state is the guest's to shape: keep its indices in range */
static int hd63463_post_load(void *opaque, int version_id)
{
    HD63463State *s = opaque;

    if (s->rp < 0 || s->rp > BUF_END || s->wp < 0 || s->wp > BUF_END ||
        s->drive < 0 || s->drive >= HD63463_DRIVES) {
        return -EINVAL;
    }

    return 0;
}

static const VMStateDescription vmstate_hd63463 = {
    .name = "hd63463",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = hd63463_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(status, HD63463State),
        VMSTATE_UINT8(ssb, HD63463State),
        VMSTATE_UINT8(command, HD63463State),
        VMSTATE_UINT8(om1, HD63463State),
        VMSTATE_UINT8(cul, HD63463State),
        VMSTATE_UINT8_ARRAY(param, HD63463State, 16),
        VMSTATE_UINT8_ARRAY(buffer, HD63463State, 256),
        VMSTATE_INT32(rp, HD63463State),
        VMSTATE_INT32(wp, HD63463State),
        VMSTATE_BOOL(drq, HD63463State),
        VMSTATE_BOOL(first, HD63463State),
        VMSTATE_INT32(drive, HD63463State),
        VMSTATE_UINT32(lcyl, HD63463State),
        VMSTATE_UINT32(lhead, HD63463State),
        VMSTATE_UINT32(lsect, HD63463State),
        VMSTATE_UINT32(oplen, HD63463State),
        VMSTATE_UINT32_ARRAY(track, HD63463State, HD63463_DRIVES),
        VMSTATE_UINT32_ARRAY(nc, HD63463State, HD63463_DRIVES),
        VMSTATE_UINT32_ARRAY(nh, HD63463State, HD63463_DRIVES),
        VMSTATE_UINT32_ARRAY(ns, HD63463State, HD63463_DRIVES),
        VMSTATE_TIMER_PTR(timer, HD63463State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hd63463_properties[] = {
    DEFINE_PROP_DRIVE("drive0", HD63463State, blk[0]),
    DEFINE_PROP_DRIVE("drive1", HD63463State, blk[1]),
    DEFINE_PROP_UINT32("cyls0", HD63463State, cyls[0], 0),
    DEFINE_PROP_UINT32("heads0", HD63463State, heads[0], 0),
    DEFINE_PROP_UINT32("secs0", HD63463State, secs[0], 32),
    DEFINE_PROP_UINT32("cyls1", HD63463State, cyls[1], 0),
    DEFINE_PROP_UINT32("heads1", HD63463State, heads[1], 0),
    DEFINE_PROP_UINT32("secs1", HD63463State, secs[1], 32),
};

static void hd63463_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hd63463_realize;
    device_class_set_legacy_reset(dc, hd63463_reset);
    dc->vmsd = &vmstate_hd63463;
    device_class_set_props(dc, hd63463_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo hd63463_info = {
    .name = TYPE_HD63463,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HD63463State),
    .class_init = hd63463_class_init,
};

static void hd63463_register_types(void)
{
    type_register_static(&hd63463_info);
}

type_init(hd63463_register_types)
