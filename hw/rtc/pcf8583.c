/*
 * Philips PCF8583 clock/calendar with 240 bytes of RAM, on I2C.
 *
 * Acorn machines keep their CMOS settings in its RAM (addresses 0x10 to
 * 0xff).  The 256 bytes are kept in a block device ("drive" property),
 * written through on every change.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Philips PCF8583 datasheet and MAME (pcf8583.cpp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bcd.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "system/rtc.h"
#include "system/system.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_PCF8583 "pcf8583"
OBJECT_DECLARE_SIMPLE_TYPE(PCF8583State, PCF8583)

#define PCF8583_SIZE 256

enum {
    REG_CONTROL = 0,
    REG_HUNDREDTHS,
    REG_SECONDS,
    REG_MINUTES,
    REG_HOURS,
    REG_YEAR_DATE,
    REG_WDAY_MONTH,
};

struct PCF8583State {
    I2CSlave parent_obj;

    BlockBackend *blk;
    int32_t year_addr;       /* RAM address of a two-byte year, or -1 */
    int64_t offset;          /* seconds from the host clock */
    uint8_t ram[PCF8583_SIZE];
    uint8_t ptr;
    bool addr_byte;
};

/* Latch the clock into registers 1 to 6 */
static void pcf8583_capture(PCF8583State *s)
{
    struct tm now;

    if (s->ram[REG_CONTROL] & 0x80) {
        return;    /* clock stopped */
    }
    qemu_get_timedate(&now, s->offset);
    /*
     * The hundredths count too: RISC iX tells a machine with a working
     * clock (and its reboot) from an A500 prototype by watching them.
     */
    s->ram[REG_HUNDREDTHS] = to_bcd((qemu_clock_get_ms(rtc_clock) % 1000)
                                    / 10);
    s->ram[REG_SECONDS] = to_bcd(now.tm_sec);
    s->ram[REG_MINUTES] = to_bcd(now.tm_min);
    if (s->ram[REG_HOURS] & 0x80) {
        int h = now.tm_hour % 12;

        s->ram[REG_HOURS] = 0x80 | (now.tm_hour >= 12 ? 0x40 : 0) |
                            to_bcd(h ? h : 12);
    } else {
        s->ram[REG_HOURS] = to_bcd(now.tm_hour);
    }
    s->ram[REG_YEAR_DATE] = ((now.tm_year & 3) << 6) | to_bcd(now.tm_mday);
    s->ram[REG_WDAY_MONTH] = (now.tm_wday << 5) | to_bcd(now.tm_mon + 1);
}

/* The guest set the clock: work out the new offset from the host */
static void pcf8583_set_time(PCF8583State *s)
{
    struct tm now, set;
    int hours = s->ram[REG_HOURS];

    qemu_get_timedate(&now, s->offset);
    set = now;
    set.tm_sec = from_bcd(s->ram[REG_SECONDS] & 0x7f);
    set.tm_min = from_bcd(s->ram[REG_MINUTES] & 0x7f);
    if (hours & 0x80) {
        set.tm_hour = from_bcd(hours & 0x1f) % 12 + ((hours & 0x40) ? 12 : 0);
    } else {
        set.tm_hour = from_bcd(hours & 0x3f);
    }
    set.tm_mday = from_bcd(s->ram[REG_YEAR_DATE] & 0x3f);
    set.tm_mon = from_bcd(s->ram[REG_WDAY_MONTH] & 0x1f) - 1;
    /* The chip keeps only the year modulo 4: keep the host's century. */
    set.tm_year = now.tm_year - (now.tm_year & 3) +
                  (s->ram[REG_YEAR_DATE] >> 6);
    s->offset = qemu_timedate_diff(&set);
}

static void pcf8583_save(PCF8583State *s, unsigned addr)
{
    if (s->blk && blk_pwrite(s->blk, addr, 1, &s->ram[addr], 0) < 0) {
        error_report("pcf8583: cannot write the CMOS RAM file");
    }
}

static int pcf8583_event(I2CSlave *i2c, enum i2c_event event)
{
    PCF8583State *s = PCF8583(i2c);

    switch (event) {
    case I2C_START_RECV:
        pcf8583_capture(s);
        break;
    case I2C_START_SEND:
        s->addr_byte = true;
        break;
    default:
        break;
    }
    return 0;
}

static uint8_t pcf8583_recv(I2CSlave *i2c)
{
    PCF8583State *s = PCF8583(i2c);

    return s->ram[s->ptr++];
}

static int pcf8583_send(I2CSlave *i2c, uint8_t data)
{
    PCF8583State *s = PCF8583(i2c);
    uint8_t addr;

    if (s->addr_byte) {
        s->ptr = data;
        s->addr_byte = false;
        return 0;
    }
    addr = s->ptr++;
    s->ram[addr] = data;
    if (addr >= REG_SECONDS && addr <= REG_WDAY_MONTH) {
        pcf8583_set_time(s);
    } else if (addr >= 0x10) {
        pcf8583_save(s, addr);
    }
    return 0;
}

static void pcf8583_realize(DeviceState *dev, Error **errp)
{
    PCF8583State *s = PCF8583(dev);

    if (s->blk) {
        if (blk_getlength(s->blk) < PCF8583_SIZE) {
            error_setg(errp, "pcf8583: the CMOS RAM file must hold %d bytes",
                       PCF8583_SIZE);
            return;
        }
        if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, errp) < 0) {
            return;
        }
        if (blk_pread(s->blk, 0, PCF8583_SIZE, s->ram, 0) < 0) {
            error_setg(errp, "pcf8583: cannot read the CMOS RAM file");
            return;
        }
    }
    /* The clock always runs, in 24-hour mode. */
    s->ram[REG_CONTROL] = 0;
    s->ram[REG_HOURS] &= 0x3f;

    /*
     * The chip counts only the year modulo 4.  Acorn machines keep the
     * full year in two RAM bytes (year in the century, then the century)
     * and step it as the chip's year rolls over, which works only while
     * the machine has power.  Load the host's year there, as if the
     * clock had been kept running.
     */
    if (s->year_addr >= 0 && s->year_addr < PCF8583_SIZE - 1) {
        struct tm now;

        qemu_get_timedate(&now, 0);
        s->ram[s->year_addr] = (now.tm_year + 1900) % 100;
        s->ram[s->year_addr + 1] = (now.tm_year + 1900) / 100;
    }
}

static const VMStateDescription vmstate_pcf8583 = {
    .name = TYPE_PCF8583,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, PCF8583State),
        VMSTATE_INT64(offset, PCF8583State),
        VMSTATE_UINT8_ARRAY(ram, PCF8583State, PCF8583_SIZE),
        VMSTATE_UINT8(ptr, PCF8583State),
        VMSTATE_BOOL(addr_byte, PCF8583State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property pcf8583_properties[] = {
    DEFINE_PROP_DRIVE("drive", PCF8583State, blk),
    DEFINE_PROP_INT32("year-addr", PCF8583State, year_addr, -1),
};

static void pcf8583_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    dc->realize = pcf8583_realize;
    dc->vmsd = &vmstate_pcf8583;
    device_class_set_props(dc, pcf8583_properties);
    k->event = pcf8583_event;
    k->recv = pcf8583_recv;
    k->send = pcf8583_send;
}

static const TypeInfo pcf8583_info = {
    .name          = TYPE_PCF8583,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(PCF8583State),
    .class_init    = pcf8583_class_init,
};

static void pcf8583_register_types(void)
{
    type_register_static(&pcf8583_info);
}

type_init(pcf8583_register_types)
