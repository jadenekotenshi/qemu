/*
 * HP Harmony audio of the LASI chip (HP 9000/712 and 715)
 *
 * Harmony connects a CS4215 or AD1849 codec to memory. The driver writes the
 * address of a 4 KB page to PNXTADD; when the page before it has been played
 * the chip moves it to PCURADD and asks for the next one with an interrupt.
 * Recording works in the same way with RNXTADD and RCURADD. Both sides run
 * on the clock of the codec, and when both are active their pages end at the
 * same time: the driver of NeXTSTEP 3.3 waits for the play side only, and
 * then writes both addresses.
 *
 * Registers as in "712 I/O Subsystem ERS", revision 1.1, as described by the
 * Linux and NetBSD drivers.
 *
 * Recording gives silence, at the right speed: the drivers need the
 * interrupts of the record side even when they only play.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/audio.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/audio/harmony.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "qom/object.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(HarmonyState, HARMONY)

#define HARMONY_ID          0x00
#define HARMONY_RESET       0x04
#define HARMONY_CNTL        0x08
#define HARMONY_GAINCTL     0x0c
#define HARMONY_PNXTADD     0x10
#define HARMONY_PCURADD     0x14
#define HARMONY_RNXTADD     0x18
#define HARMONY_RCURADD     0x1c
#define HARMONY_DSTATUS     0x20
#define HARMONY_OV          0x24
#define HARMONY_PIO         0x28
#define HARMONY_DIAG        0x3c

#define ID_REV_NOTS         0x00140000  /* no telephone interface */
#define RESET_RST           0x00000001
#define CNTL_C              0x80000000  /* codec is in control mode */
#define CNTL_CODEC_REV      0x0ff00000
#define CNTL_CODEC_REV_E    0x00200000
#define CNTL_FORMAT         0x000000c0
#define CNTL_FORMAT_S16     0x00000000
#define CNTL_FORMAT_ULAW    0x00000040
#define CNTL_FORMAT_ALAW    0x00000080
#define CNTL_STEREO         0x00000020
#define CNTL_RATE           0x0000001f
#define CNTL_RATE_8000      0x00000008
#define GAIN_OUTPUTS        0x0e000000  /* headphones, line, speaker */
#define GAIN_SILENCE        0x00f00fff
#define DSTATUS_IE          0x80000000
#define DSTATUS_PN          0x00000200  /* play: next address wanted */
#define DSTATUS_PC          0x00000100  /* play: active */
#define DSTATUS_RN          0x00000002
#define DSTATUS_RC          0x00000001
#define DIAG_CO             0x00000001  /* the codec's clock runs */

#define HARMONY_PAGE        4096
#define HARMONY_FRAME       4               /* host: 16-bit stereo */
/* the longest page is 4096 mono frames */
#define HARMONY_RING        (8 * HARMONY_PAGE * HARMONY_FRAME)
/* Take the next page when the host has this much left to play */
#define HARMONY_LEAD_NS     (40 * SCALE_MS)

typedef struct HarmonyDMA {
    uint32_t next;
    uint32_t cur;
    bool next_valid;
} HarmonyDMA;

struct HarmonyState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    int voice_freq;

    uint32_t reset;
    uint32_t cntl;
    uint32_t gainctl;
    uint32_t dstatus;
    uint32_t pio;
    bool irq_level;
    HarmonyDMA play;
    HarmonyDMA rec;
    QEMUTimer *timer;       /* the end of the current pages */
    int64_t start;
    int64_t end;

    uint8_t *ring;          /* 16-bit big-endian stereo for the host */
    uint32_t ring_head;
    uint32_t ring_len;
    uint32_t mute_after;    /* mute when this much of it is played */
    int idle_frames;        /* silence sent since the last sound */
};

static int harmony_freq(uint32_t cntl)
{
    static const int freq[32] = {
        [0x08] = 8000,  [0x09] = 16000, [0x0a] = 27428, [0x0b] = 32000,
        [0x0e] = 48000, [0x0f] = 9600,  [0x10] = 5512,  [0x11] = 11025,
        [0x12] = 18900, [0x13] = 22050, [0x14] = 37800, [0x15] = 44100,
        [0x16] = 33075, [0x17] = 6615,
    };
    int f = freq[cntl & CNTL_RATE];

    return f ? f : 8000;
}

static int harmony_guest_frame(uint32_t cntl)
{
    return ((cntl & CNTL_FORMAT) == CNTL_FORMAT_S16 ? 2 : 1) *
           (cntl & CNTL_STEREO ? 2 : 1);
}

static int64_t harmony_page_ns(HarmonyState *s)
{
    return muldiv64(HARMONY_PAGE / harmony_guest_frame(s->cntl),
                    NANOSECONDS_PER_SECOND, harmony_freq(s->cntl));
}

static void harmony_update_irq(HarmonyState *s)
{
    bool level = (s->dstatus & DSTATUS_IE) &&
                 (s->dstatus & (DSTATUS_PN | DSTATUS_RN));

    /* LASI latches each request, so only tell it about changes */
    if (level != s->irq_level) {
        s->irq_level = level;
        qemu_set_irq(s->irq, level);
    }
}

/* ---- host side ---- */

static uint8_t harmony_volume(uint32_t atten)
{
    /* steps of 1.5 dB */
    return atten == 0x3f ? 0 : lrint(255 * pow(10.0, atten * -1.5 / 20));
}

static void harmony_update_volume(HarmonyState *s)
{
    bool mute = (s->reset & RESET_RST) || !(s->gainctl & GAIN_OUTPUTS);

    /*
     * The host plays a little behind the guest, which turns the outputs off
     * when its sound is over: first play what came before that.
     */
    s->mute_after = mute ? s->ring_len : 0;
    if (s->voice && !s->mute_after) {
        audio_be_set_volume_out_lr(s->audio_be, s->voice, mute,
                                   harmony_volume((s->gainctl >> 6) & 0x3f),
                                   harmony_volume(s->gainctl & 0x3f));
    }
}

static void harmony_out_callback(void *opaque, int avail)
{
    HarmonyState *s = opaque;

    if (!s->ring_len && !(s->dstatus & DSTATUS_PC)) {
        /*
         * Stopping at once would lose what the host still has in its
         * buffers, so let some silence push it out first.
         */
        static uint8_t silence[1024 * HARMONY_FRAME];

        if (s->idle_frames >= s->voice_freq / 10) {
            audio_be_set_active_out(s->audio_be, s->voice, false);
            return;
        }
        while (avail >= HARMONY_FRAME) {
            size_t n = audio_be_write(s->audio_be, s->voice, silence,
                                      MIN((size_t)avail, sizeof(silence)));

            if (!n) {
                return;
            }
            s->idle_frames += n / HARMONY_FRAME;
            avail -= n;
        }
        return;
    }
    while (avail >= HARMONY_FRAME && s->ring_len) {
        size_t n = MIN(MIN((uint32_t)avail, s->ring_len),
                       HARMONY_RING - s->ring_head);

        if (s->mute_after) {
            n = MIN(n, s->mute_after);
        }
        n = audio_be_write(s->audio_be, s->voice, s->ring + s->ring_head, n);
        if (!n) {
            return;
        }
        s->ring_head = (s->ring_head + n) % HARMONY_RING;
        s->ring_len -= n;
        avail -= n;
        if (s->mute_after) {
            s->mute_after -= n;
            if (!s->mute_after) {
                audio_be_set_volume_out_lr(s->audio_be, s->voice, true, 0, 0);
            }
        }
    }
}

static void harmony_open_voice(HarmonyState *s)
{
    struct audsettings as = {
        .freq = harmony_freq(s->cntl),
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = true,
    };

    if (s->voice && s->voice_freq == as.freq) {
        return;
    }
    s->ring_len = 0;
    s->voice_freq = as.freq;
    s->voice = audio_be_open_out(s->audio_be, s->voice, "harmony.out", s,
                                 harmony_out_callback, &as);
    harmony_update_volume(s);
}

static int16_t harmony_ulaw(uint8_t v)
{
    int t;

    v = ~v;
    t = (((v & 0x0f) << 3) + 0x84) << ((v >> 4) & 7);
    return v & 0x80 ? 0x84 - t : t - 0x84;
}

static int16_t harmony_alaw(uint8_t v)
{
    int seg, t;

    v ^= 0x55;
    seg = (v >> 4) & 7;
    t = ((v & 0x0f) << 4) + (seg ? 0x108 : 8);
    if (seg > 1) {
        t <<= seg - 1;
    }
    return v & 0x80 ? t : -t;
}

static int16_t harmony_sample(uint32_t format, const uint8_t *p)
{
    switch (format) {
    case CNTL_FORMAT_S16:
        return lduw_be_p(p);
    case CNTL_FORMAT_ULAW:
        return harmony_ulaw(*p);
    case CNTL_FORMAT_ALAW:
        return harmony_alaw(*p);
    default:
        return (*p - 0x80) * 256;
    }
}

/* Give the current page to the host */
static void harmony_play_page(HarmonyState *s)
{
    uint32_t format = s->cntl & CNTL_FORMAT;
    int size = format == CNTL_FORMAT_S16 ? 2 : 1;
    int frame = harmony_guest_frame(s->cntl);
    uint8_t page[HARMONY_PAGE];

    if (dma_memory_read(&address_space_memory, s->play.cur, page,
                        sizeof(page), MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "harmony: no memory at 0x%08x\n",
                      s->play.cur);
        memset(page, 0, sizeof(page));
    }

    harmony_open_voice(s);
    if (!s->voice) {
        return;
    }
    for (int i = 0; i < HARMONY_PAGE &&
         s->ring_len <= HARMONY_RING - HARMONY_FRAME; i += frame) {
        uint8_t *out = s->ring + (s->ring_head + s->ring_len) % HARMONY_RING;

        stw_be_p(out, harmony_sample(format, page + i));
        stw_be_p(out + 2, harmony_sample(format, page + i + frame - size));
        s->ring_len += HARMONY_FRAME;
    }
    s->idle_frames = 0;
    audio_be_set_active_out(s->audio_be, s->voice, true);
}

/* ---- DMA ---- */

static int64_t harmony_play_delay(HarmonyState *s)
{
    int64_t page = harmony_page_ns(s);
    int64_t left;

    if (!s->voice) {
        return page;
    }
    /* follow the clock of the host, within limits */
    left = muldiv64(s->ring_len / HARMONY_FRAME, NANOSECONDS_PER_SECOND,
                    s->voice_freq);
    return MIN(MAX(left - HARMONY_LEAD_NS, page / 4), page * 2);
}

/* Start the next page of one side, if there is one */
static void harmony_next_play(HarmonyState *s)
{
    if (!s->play.next_valid) {
        s->dstatus &= ~DSTATUS_PC;
        return;
    }
    s->play.cur = s->play.next;
    s->play.next_valid = false;
    s->dstatus |= DSTATUS_PC | DSTATUS_PN;
    trace_harmony_page("play", s->play.cur);
    harmony_play_page(s);
}

static void harmony_next_rec(HarmonyState *s)
{
    static const uint8_t silence[4] = { 0, 0xff, 0xd5, 0x80 };

    if (!s->rec.next_valid) {
        s->dstatus &= ~DSTATUS_RC;
        return;
    }
    s->rec.cur = s->rec.next;
    s->rec.next_valid = false;
    s->dstatus |= DSTATUS_RC | DSTATUS_RN;
    trace_harmony_page("record", s->rec.cur);
    dma_memory_set(&address_space_memory, s->rec.cur,
                   silence[(s->cntl & CNTL_FORMAT) >> 6], HARMONY_PAGE,
                   MEMTXATTRS_UNSPECIFIED);
}

static void harmony_start_clock(HarmonyState *s)
{
    if (!(s->dstatus & (DSTATUS_PC | DSTATUS_RC))) {
        return;
    }
    s->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->end = s->start + (s->dstatus & DSTATUS_PC ? harmony_play_delay(s)
                                                 : harmony_page_ns(s));
    timer_mod(s->timer, s->end);
}

static void harmony_tick(void *opaque)
{
    HarmonyState *s = opaque;

    harmony_next_play(s);
    harmony_next_rec(s);
    harmony_start_clock(s);
    harmony_update_irq(s);
}

static void harmony_set_next(HarmonyState *s, bool play, uint32_t addr)
{
    HarmonyDMA *d = play ? &s->play : &s->rec;
    bool idle = !(s->dstatus & (DSTATUS_PC | DSTATUS_RC));

    d->next = addr & -HARMONY_PAGE;
    if (s->reset & RESET_RST) {
        return;
    }
    d->next_valid = true;
    s->dstatus &= ~(play ? DSTATUS_PN : DSTATUS_RN);
    /* the request is over even if the next one follows at once */
    harmony_update_irq(s);
    if (play && !(s->dstatus & DSTATUS_PC)) {
        harmony_next_play(s);
    } else if (!play && !(s->dstatus & DSTATUS_RC)) {
        harmony_next_rec(s);
    }
    if (idle) {
        harmony_start_clock(s);
    }
    harmony_update_irq(s);
}

static uint32_t harmony_current(HarmonyState *s, HarmonyDMA *d)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t done = HARMONY_PAGE - 16;

    if (!timer_pending(s->timer)) {
        return d->cur;
    }
    if (now < s->end) {
        done = (now - s->start) * HARMONY_PAGE / (s->end - s->start);
    }
    return d->cur + (MIN(done, HARMONY_PAGE - 16) & ~15);
}

static void harmony_stop(HarmonyState *s)
{
    timer_del(s->timer);
    s->play.next_valid = false;
    s->rec.next_valid = false;
    s->ring_len = 0;
    s->dstatus = 0;
    harmony_update_irq(s);
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, false);
    }
}

/* ---- registers ---- */

static uint64_t harmony_read(void *opaque, hwaddr addr, unsigned size)
{
    HarmonyState *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case HARMONY_ID:
        val = ID_REV_NOTS;
        break;
    case HARMONY_RESET:
        val = s->reset;
        break;
    case HARMONY_CNTL:
        /* the codec takes new settings at once: never in control mode */
        val = s->cntl | CNTL_CODEC_REV_E;
        break;
    case HARMONY_GAINCTL:
        val = s->gainctl;
        break;
    case HARMONY_PNXTADD:
        val = s->play.next;
        break;
    case HARMONY_PCURADD:
        val = harmony_current(s, &s->play);
        break;
    case HARMONY_RNXTADD:
        val = s->rec.next;
        break;
    case HARMONY_RCURADD:
        val = harmony_current(s, &s->rec);
        break;
    case HARMONY_DSTATUS:
        val = s->dstatus;
        break;
    case HARMONY_OV:
        break;
    case HARMONY_PIO:
        val = s->pio;
        break;
    case HARMONY_DIAG:
        /* HP-UX 9 checks this before it uses the beeper */
        val = DIAG_CO;
        break;
    }
    trace_harmony_read(addr, val);
    return val;
}

static void harmony_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    HarmonyState *s = opaque;

    trace_harmony_write(addr, val);
    switch (addr) {
    case HARMONY_RESET:
        s->reset = val & RESET_RST;
        if (s->reset) {
            harmony_stop(s);
        }
        harmony_update_volume(s);
        break;
    case HARMONY_CNTL:
        s->cntl = val & ~(CNTL_C | CNTL_CODEC_REV);
        break;
    case HARMONY_GAINCTL:
        s->gainctl = val;
        harmony_update_volume(s);
        break;
    case HARMONY_PNXTADD:
        harmony_set_next(s, true, val);
        break;
    case HARMONY_RNXTADD:
        harmony_set_next(s, false, val);
        break;
    case HARMONY_DSTATUS:
        s->dstatus = (s->dstatus & ~DSTATUS_IE) | (val & DSTATUS_IE);
        harmony_update_irq(s);
        break;
    case HARMONY_PIO:
        s->pio = val & 2;
        break;
    }
}

static const MemoryRegionOps harmony_ops = {
    .read = harmony_read,
    .write = harmony_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* ---- device ---- */

static void harmony_reset_hold(Object *obj, ResetType type)
{
    HarmonyState *s = HARMONY(obj);

    harmony_stop(s);
    s->reset = 0;
    s->cntl = CNTL_RATE_8000 | CNTL_FORMAT_ULAW;
    s->gainctl = GAIN_SILENCE;
    s->pio = 0;
    s->play.next = s->play.cur = 0;
    s->rec.next = s->rec.cur = 0;
    harmony_update_volume(s);
}

static void harmony_realize(DeviceState *dev, Error **errp)
{
    HarmonyState *s = HARMONY(dev);

    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    s->ring = g_malloc0(HARMONY_RING);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, harmony_tick, s);
}

static void harmony_init(Object *obj)
{
    HarmonyState *s = HARMONY(obj);

    memory_region_init_io(&s->iomem, obj, &harmony_ops, s, "harmony", 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static int harmony_post_load(void *opaque, int version_id)
{
    HarmonyState *s = opaque;

    /* the page being played goes on in time, but is not heard again */
    s->ring_len = 0;
    harmony_open_voice(s);
    harmony_update_volume(s);
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice,
                                s->dstatus & DSTATUS_PC);
    }
    return 0;
}

static const VMStateDescription vmstate_harmony_dma = {
    .name = "harmony-dma",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(next, HarmonyDMA),
        VMSTATE_UINT32(cur, HarmonyDMA),
        VMSTATE_BOOL(next_valid, HarmonyDMA),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_harmony = {
    .name = "harmony",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = harmony_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(reset, HarmonyState),
        VMSTATE_UINT32(cntl, HarmonyState),
        VMSTATE_UINT32(gainctl, HarmonyState),
        VMSTATE_UINT32(dstatus, HarmonyState),
        VMSTATE_UINT32(pio, HarmonyState),
        VMSTATE_BOOL(irq_level, HarmonyState),
        VMSTATE_STRUCT(play, HarmonyState, 1, vmstate_harmony_dma, HarmonyDMA),
        VMSTATE_STRUCT(rec, HarmonyState, 1, vmstate_harmony_dma, HarmonyDMA),
        VMSTATE_TIMER_PTR(timer, HarmonyState),
        VMSTATE_INT64(start, HarmonyState),
        VMSTATE_INT64(end, HarmonyState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property harmony_properties[] = {
    DEFINE_AUDIO_PROPERTIES(HarmonyState, audio_be),
};

static void harmony_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "HP Harmony audio";
    dc->realize = harmony_realize;
    dc->vmsd = &vmstate_harmony;
    dc->user_creatable = false;
    rc->phases.hold = harmony_reset_hold;
    device_class_set_props(dc, harmony_properties);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
}

static const TypeInfo harmony_info = {
    .name = TYPE_HARMONY,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HarmonyState),
    .instance_init = harmony_init,
    .class_init = harmony_class_init,
};

static void harmony_register_types(void)
{
    type_register_static(&harmony_info);
}

type_init(harmony_register_types)
