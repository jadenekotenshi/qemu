/*
 * Apple Lisa speaker
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_AUDIO_LISA_SPEAKER_H
#define HW_AUDIO_LISA_SPEAKER_H

#include "hw/core/qdev.h"
#include "qemu/audio.h"
#include "qom/object.h"

#define TYPE_LISA_SPEAKER "lisa-speaker"
OBJECT_DECLARE_SIMPLE_TYPE(LisaSpeakerState, LISA_SPEAKER)

struct LisaSpeakerState {
    DeviceState parent_obj;

    AudioBackend *audio_be;
    SWVoiceOut *voice;
    uint32_t clock;         /* the VIA's clock, Hz */

    /* the free-running shift register: its byte and the cycles of a bit */
    uint8_t pattern;
    uint32_t bit_cycles;
    uint8_t volume;         /* 0 to 7 */
    uint64_t phase;         /* VIA cycles into the pattern, 16.16 */
};

/* the keyboard VIA's shift register runs free: 0 bit_cycles is silence */
void lisa_speaker_tone(LisaSpeakerState *s, uint8_t pattern,
                       uint32_t bit_cycles);
void lisa_speaker_volume(LisaSpeakerState *s, int volume);

#endif
