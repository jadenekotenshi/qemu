/*
 * MC146818 real time clock and NVRAM of the Atari TT030
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After the MC146818A data sheet and Hatari's falcon/nvram.c (GPLv2+).
 *
 *   0xff8961  register number (0-63)
 *   0xff8963  data
 *
 * Registers 0-9 are the clock, 10-13 control, 14-63 battery RAM: the
 * TOS settings, with a checksum in 62-63. The RAM can live in a file
 * (property "nvram", 50 bytes, Hatari's hatari.nvram format).
 *
 * Property "boot-rez" (4, 6 or 7: TT medium, high, low) puts 'T' and that
 * mode in NVRAM bytes 14 and 15 at power on. The Falcon keeps its video
 * mode there; TOS 3.06 on the TT does not use these bytes, so a boot
 * program can read them to pick the resolution (-M ataritt,rez=).
 *
 * The year register counts from 1968, as TOS and Hatari do. The clock
 * is the host's clock plus an offset the guest sets. It starts at the
 * host's local time, or at UTC with the property "utc" (for NetBSD,
 * -M ataritt,rtc-utc=on).
 *
 * The periodic interrupt (rate select in register A, PIE in register
 * B) is the system clock of Atari System V: 128 Hz on TT MFP GPIP6.
 * The IRQ line goes to GPIO out "irq", active high.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/atari.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariRTCState, ATARI_RTC)

#define RTC_RAM_START   14
#define RTC_RAM_SIZE    50
#define YEAR_BASE       68          /* the year register counts from 1968 */

#define REG_A           10
#define REG_B           11
#define REG_C           12
#define REG_D           13

#define A_UIP           0x80
#define B_SET           0x80
#define B_PIE           0x40
#define B_AIE           0x20
#define B_UIE           0x10
#define B_DM            0x04
#define B_24H           0x02
#define C_IRQF          0x80
#define C_PF            0x40
#define C_AF            0x20
#define C_UF            0x10
#define D_VRT           0x80

struct AtariRTCState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    qemu_irq irq;
    QEMUTimer *periodic;
    QEMUTimer *update;
    char *nvram_file;
    uint8_t boot_rez;
    bool utc;

    uint8_t index;
    uint8_t regs[64];
    int64_t offset;             /* seconds: guest clock - host clock */
    int64_t next_periodic;
};

/* ---- clock ---- */

static int64_t host_seconds(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_HOST) / NANOSECONDS_PER_SECOND;
}

static void rtc_get_tm(AtariRTCState *s, struct tm *tm)
{
    time_t t = host_seconds() + s->offset;

    gmtime_r(&t, tm);
}

static void rtc_set_tm(AtariRTCState *s, struct tm *tm)
{
    s->offset = (int64_t)mktimegm(tm) - host_seconds();
}

static uint8_t rtc_to_reg(AtariRTCState *s, int v)
{
    return (s->regs[REG_B] & B_DM) ? v : (((v / 10) << 4) | (v % 10));
}

static int rtc_from_reg(AtariRTCState *s, uint8_t v)
{
    return (s->regs[REG_B] & B_DM) ? v : ((v >> 4) * 10 + (v & 15));
}

static uint8_t rtc_hour_reg(AtariRTCState *s, int h)
{
    if (s->regs[REG_B] & B_24H) {
        return rtc_to_reg(s, h);
    }
    return rtc_to_reg(s, (h % 12) ? h % 12 : 12) | (h >= 12 ? 0x80 : 0);
}

static int rtc_hour_from_reg(AtariRTCState *s, uint8_t v)
{
    int h;

    if (s->regs[REG_B] & B_24H) {
        return rtc_from_reg(s, v);
    }
    h = rtc_from_reg(s, v & 0x7f) % 12;
    return (v & 0x80) ? h + 12 : h;
}

static uint8_t rtc_clock_read(AtariRTCState *s, int r)
{
    struct tm tm;

    rtc_get_tm(s, &tm);
    switch (r) {
    case 0:
        return rtc_to_reg(s, tm.tm_sec);
    case 2:
        return rtc_to_reg(s, tm.tm_min);
    case 4:
        return rtc_hour_reg(s, tm.tm_hour);
    case 6:
        return rtc_to_reg(s, tm.tm_wday + 1);
    case 7:
        return rtc_to_reg(s, tm.tm_mday);
    case 8:
        return rtc_to_reg(s, tm.tm_mon + 1);
    case 9:
        return rtc_to_reg(s, (tm.tm_year - YEAR_BASE) % 100);
    }
    return s->regs[r];
}

static void rtc_clock_write(AtariRTCState *s, int r, uint8_t v)
{
    struct tm tm;

    rtc_get_tm(s, &tm);
    switch (r) {
    case 0:
        tm.tm_sec = rtc_from_reg(s, v);
        break;
    case 2:
        tm.tm_min = rtc_from_reg(s, v);
        break;
    case 4:
        tm.tm_hour = rtc_hour_from_reg(s, v);
        break;
    case 6:
        return;     /* the weekday follows from the date */
    case 7:
        tm.tm_mday = rtc_from_reg(s, v);
        break;
    case 8:
        tm.tm_mon = rtc_from_reg(s, v) - 1;
        break;
    case 9:
        tm.tm_year = rtc_from_reg(s, v) + YEAR_BASE;
        break;
    default:
        s->regs[r] = v;
        return;
    }
    rtc_set_tm(s, &tm);
}

/* ---- interrupts ---- */

static void rtc_update_irq(AtariRTCState *s)
{
    uint8_t on = s->regs[REG_C] & s->regs[REG_B] & (C_PF | C_AF | C_UF);

    if (on) {
        s->regs[REG_C] |= C_IRQF;
    } else {
        s->regs[REG_C] &= ~C_IRQF;
    }
    qemu_set_irq(s->irq, on != 0);
}

/* the periodic rate in ns, or 0 when it is off */
static int64_t rtc_period(AtariRTCState *s)
{
    int rs = s->regs[REG_A] & 15;

    if (!rs || (s->regs[REG_A] & 0x70) != 0x20) {
        return 0;
    }
    if (rs <= 2) {
        rs += 7;
    }
    return muldiv64(1 << (rs - 1), NANOSECONDS_PER_SECOND, 32768);
}

static void rtc_schedule_periodic(AtariRTCState *s)
{
    int64_t period = rtc_period(s);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!period || !(s->regs[REG_B] & B_PIE)) {
        timer_del(s->periodic);
        return;
    }
    if (!timer_pending(s->periodic)) {
        s->next_periodic = now + period;
        timer_mod(s->periodic, s->next_periodic);
    }
}

static void rtc_periodic_cb(void *opaque)
{
    AtariRTCState *s = opaque;
    int64_t period = rtc_period(s);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->regs[REG_C] |= C_PF;
    rtc_update_irq(s);
    if (!period || !(s->regs[REG_B] & B_PIE)) {
        return;
    }
    s->next_periodic += period;
    if (s->next_periodic <= now) {
        /* the VM was stopped or slow: don't catch up */
        s->next_periodic = now + period;
    }
    timer_mod(s->periodic, s->next_periodic);
}

static void rtc_schedule_update(AtariRTCState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!(s->regs[REG_B] & (B_UIE | B_AIE))) {
        timer_del(s->update);
        return;
    }
    timer_mod(s->update, now + NANOSECONDS_PER_SECOND -
              qemu_clock_get_ns(QEMU_CLOCK_HOST) % NANOSECONDS_PER_SECOND);
}

static void rtc_update_cb(void *opaque)
{
    AtariRTCState *s = opaque;

    if (!(s->regs[REG_B] & B_SET)) {
        s->regs[REG_C] |= C_UF;
        if (rtc_clock_read(s, 0) == s->regs[1] &&
            rtc_clock_read(s, 2) == s->regs[3] &&
            rtc_clock_read(s, 4) == s->regs[5]) {
            s->regs[REG_C] |= C_AF;
        }
        rtc_update_irq(s);
    }
    rtc_schedule_update(s);
}

/* ---- NVRAM file ---- */

static void rtc_checksum(AtariRTCState *s)
{
    uint8_t sum = 0;

    for (int i = RTC_RAM_START; i < 62; i++) {
        sum += s->regs[i];
    }
    s->regs[62] = ~sum;
    s->regs[63] = sum;
}

static void rtc_load(AtariRTCState *s)
{
    FILE *f;

    if (!s->nvram_file) {
        return;
    }
    f = fopen(s->nvram_file, "rb");
    if (!f) {
        return;
    }
    if (fread(&s->regs[RTC_RAM_START], 1, RTC_RAM_SIZE, f) != RTC_RAM_SIZE) {
        warn_report("atari-rtc: %s is shorter than %d bytes",
                    s->nvram_file, RTC_RAM_SIZE);
    }
    fclose(f);
}

static void rtc_save(AtariRTCState *s)
{
    FILE *f;

    if (!s->nvram_file) {
        return;
    }
    f = fopen(s->nvram_file, "wb");
    if (!f) {
        warn_report("atari-rtc: cannot write %s", s->nvram_file);
        return;
    }
    if (fwrite(&s->regs[RTC_RAM_START], 1, RTC_RAM_SIZE, f) != RTC_RAM_SIZE) {
        warn_report("atari-rtc: cannot write %s", s->nvram_file);
    }
    fclose(f);
}

/* ---- registers ---- */

static uint8_t rtc_data_read(AtariRTCState *s)
{
    int r = s->index & 63;
    uint8_t v;

    switch (r) {
    case REG_A:
        v = s->regs[REG_A] & ~A_UIP;
        /* the update takes the last 244 us of each second */
        if (qemu_clock_get_ns(QEMU_CLOCK_HOST) % NANOSECONDS_PER_SECOND >
            NANOSECONDS_PER_SECOND - 244000) {
            v |= A_UIP;
        }
        return v;
    case REG_C:
        v = s->regs[REG_C];
        s->regs[REG_C] = 0;
        rtc_update_irq(s);
        return v;
    case REG_D:
        return D_VRT;
    }
    if (r < REG_A) {
        return rtc_clock_read(s, r);
    }
    return s->regs[r];
}

static void rtc_data_write(AtariRTCState *s, uint8_t v)
{
    int r = s->index & 63;

    switch (r) {
    case REG_A:
        s->regs[REG_A] = v & 0x7f;
        timer_del(s->periodic);
        rtc_schedule_periodic(s);
        break;
    case REG_B:
        s->regs[REG_B] = v;
        rtc_schedule_periodic(s);
        rtc_schedule_update(s);
        rtc_update_irq(s);
        break;
    case REG_C:
    case REG_D:
        break;
    default:
        if (r < REG_A) {
            rtc_clock_write(s, r, v);
        } else if (s->regs[r] != v) {
            s->regs[r] = v;
            rtc_save(s);
        }
        break;
    }
}

/*
 * The chip answers on the odd bytes: a lone even byte is a bus error,
 * a word or long that takes in an odd byte is not (the even half reads
 * as 0xff), as the boot loader's CLOCK probe of 0xff8960 wants.
 */
static MemTxResult rtc_read(void *opaque, hwaddr addr, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    AtariRTCState *s = opaque;
    uint64_t v = 0;

    if (size == 1 && !(addr & 1)) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;
        uint8_t b = 0xff;

        if (a == 1) {
            b = s->index;
        } else if (a == 3) {
            b = rtc_data_read(s);
        }
        v = (v << 8) | b;
    }
    *data = v;
    return MEMTX_OK;
}

static MemTxResult rtc_write(void *opaque, hwaddr addr, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    AtariRTCState *s = opaque;

    if (size == 1 && !(addr & 1)) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;
        uint8_t b = data >> (8 * (size - 1 - i));

        if (a == 1) {
            s->index = b;
        } else if (a == 3) {
            rtc_data_write(s, b);
        }
    }
    return MEMTX_OK;
}

static const MemoryRegionOps rtc_ops = {
    .read_with_attrs = rtc_read,
    .write_with_attrs = rtc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- device ---- */

static void rtc_reset(DeviceState *dev)
{
    AtariRTCState *s = ATARI_RTC(dev);

    s->regs[REG_B] &= ~(B_PIE | B_AIE | B_UIE | 0x08);
    s->regs[REG_C] = 0;
    timer_del(s->periodic);
    timer_del(s->update);
    rtc_update_irq(s);
}

static void rtc_realize(DeviceState *dev, Error **errp)
{
    AtariRTCState *s = ATARI_RTC(dev);
    struct tm tm;
    time_t t = host_seconds();

    s->periodic = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtc_periodic_cb, s);
    s->update = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtc_update_cb, s);
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[REG_A] = 0x20;
    s->regs[REG_B] = B_DM | B_24H;
    rtc_checksum(s);
    rtc_load(s);
    if (s->boot_rez) {
        s->regs[RTC_RAM_START + 14] = 'T';
        s->regs[RTC_RAM_START + 15] = s->boot_rez;
        rtc_checksum(s);
    }
    /* the clock starts at the host's local time, as TOS wants, or at UTC */
    if (!s->utc) {
        localtime_r(&t, &tm);
        s->offset = (int64_t)mktimegm(&tm) - t;
    }
}

static void rtc_init(Object *obj)
{
    AtariRTCState *s = ATARI_RTC(obj);

    memory_region_init_io(&s->mr, obj, &rtc_ops, s, "atari-rtc", 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    qdev_init_gpio_out_named(DEVICE(obj), &s->irq, "irq", 1);
}

static int rtc_post_load(void *opaque, int version_id)
{
    AtariRTCState *s = opaque;

    timer_del(s->periodic);
    rtc_schedule_periodic(s);
    rtc_schedule_update(s);
    return 0;
}

static const VMStateDescription vmstate_rtc = {
    .name = "atari-rtc",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rtc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(index, AtariRTCState),
        VMSTATE_UINT8_ARRAY(regs, AtariRTCState, 64),
        VMSTATE_INT64(offset, AtariRTCState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property rtc_properties[] = {
    DEFINE_PROP_STRING("nvram", AtariRTCState, nvram_file),
    DEFINE_PROP_UINT8("boot-rez", AtariRTCState, boot_rez, 0),
    DEFINE_PROP_BOOL("utc", AtariRTCState, utc, false),
};

static void rtc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = rtc_realize;
    device_class_set_legacy_reset(dc, rtc_reset);
    dc->vmsd = &vmstate_rtc;
    device_class_set_props(dc, rtc_properties);
    dc->desc = "MC146818 RTC and NVRAM";
}

static const TypeInfo rtc_info = {
    .name = TYPE_ATARI_RTC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariRTCState),
    .instance_init = rtc_init,
    .class_init = rtc_class_init,
};

static void rtc_register_types(void)
{
    type_register_static(&rtc_info);
}

type_init(rtc_register_types)
