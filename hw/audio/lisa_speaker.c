/*
 * Apple Lisa speaker
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The Lisa's speaker sounds what the keyboard VIA's shift register sends
 * out on CB2 while it runs free at timer 2's rate: the Lisa OS's Noise and
 * Beep (LIBHW) load a pattern of 01010101, 00110011 or 00001111, which
 * goes round and round, a square wave whose pitch timer 2 sets.  Port B
 * bits 1-3 of the same VIA set the volume, 0 (soft) to 7 (loud).
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/audio/lisa_speaker.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "trace.h"

#define RATE    44100

/* the shift register's bits, most significant first, as samples */
static void lisa_speaker_callback(void *opaque, int free)
{
    LisaSpeakerState *s = opaque;
    int16_t buf[512];
    uint64_t step = ((uint64_t)s->clock << 16) / RATE;
    int16_t amp = 1000 * (s->volume + 1);

    while (free >= (int)sizeof(int16_t)) {
        int n = MIN(free / (int)sizeof(int16_t), (int)ARRAY_SIZE(buf));
        int done;

        for (int i = 0; i < n; i++) {
            if (s->bit_cycles) {
                uint64_t bit = (s->phase >> 16) / s->bit_cycles;

                buf[i] = (s->pattern >> (7 - bit % 8)) & 1 ? amp : -amp;
                s->phase += step;
                if ((s->phase >> 16) >= 8ULL * s->bit_cycles) {
                    s->phase -= (8ULL * s->bit_cycles) << 16;
                }
            } else {
                buf[i] = 0;
            }
        }
        done = audio_be_write(s->audio_be, s->voice, buf,
                              n * sizeof(int16_t));
        if (done <= 0) {
            break;
        }
        free -= done;
    }
}

/* how many times the pattern goes from 0 to 1: square waves per byte */
static int lisa_speaker_cycles(uint8_t pattern)
{
    return ctpop8(pattern & ~((pattern << 1) | (pattern >> 7)));
}

void lisa_speaker_tone(LisaSpeakerState *s, uint8_t pattern,
                       uint32_t bit_cycles)
{
    if (s->bit_cycles != bit_cycles || s->pattern != pattern) {
        s->phase = 0;
        trace_lisa_speaker_tone(pattern, bit_cycles,
                                bit_cycles ? s->clock / (8 * bit_cycles) *
                                lisa_speaker_cycles(pattern) : 0);
    }
    s->pattern = pattern;
    s->bit_cycles = bit_cycles;
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, bit_cycles != 0);
    }
}

void lisa_speaker_volume(LisaSpeakerState *s, int volume)
{
    if (s->volume != (volume & 7)) {
        trace_lisa_speaker_volume(volume & 7);
    }
    s->volume = volume & 7;
}

static void lisa_speaker_realize(DeviceState *dev, Error **errp)
{
    LisaSpeakerState *s = LISA_SPEAKER(dev);
    struct audsettings as = { RATE, 1, AUDIO_FORMAT_S16, 0 };

    if (!s->clock) {
        error_setg(errp, "lisa-speaker: no clock");
        return;
    }
    /* without -audiodev, QEMU's default audio backend */
    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, s->voice, "lisa-speaker",
                                 s, lisa_speaker_callback, &as);
    if (!s->voice) {
        error_setg(errp, "lisa-speaker: cannot open a voice");
    }
}

static int lisa_speaker_post_load(void *opaque, int version_id)
{
    LisaSpeakerState *s = opaque;

    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, s->bit_cycles != 0);
    }
    return 0;
}

static const VMStateDescription vmstate_lisa_speaker = {
    .name = "lisa-speaker",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = lisa_speaker_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(pattern, LisaSpeakerState),
        VMSTATE_UINT32(bit_cycles, LisaSpeakerState),
        VMSTATE_UINT8(volume, LisaSpeakerState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lisa_speaker_properties[] = {
    DEFINE_AUDIO_PROPERTIES(LisaSpeakerState, audio_be),
    DEFINE_PROP_UINT32("clock", LisaSpeakerState, clock, 0),
};

static void lisa_speaker_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = lisa_speaker_realize;
    dc->vmsd = &vmstate_lisa_speaker;
    device_class_set_props(dc, lisa_speaker_properties);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
}

static const TypeInfo lisa_speaker_info = {
    .name = TYPE_LISA_SPEAKER,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(LisaSpeakerState),
    .class_init = lisa_speaker_class_init,
};

static void lisa_speaker_register_types(void)
{
    type_register_static(&lisa_speaker_info);
}

type_init(lisa_speaker_register_types)
