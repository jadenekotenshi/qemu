/*
 * Crystal CS4231 codec core, for the DMA engines in front of it
 *
 * Copyright (c) 2006 Fabrice Bellard
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef HW_AUDIO_CS4231_CODEC_H
#define HW_AUDIO_CS4231_CODEC_H

#include "qemu/audio.h"

#define CS4231_FIFO     16384           /* bytes: > 50 ms at 48 kHz stereo */
#define CS4231_DREGS    32
#define CS4231_DRAIN_NS (200 * SCALE_MS) /* well past the 50 ms taken ahead */
#define CS4231_CAP_TICK_NS (10 * SCALE_MS) /* the capture clock's tick */
#define CS4231_CAP_STEPS   10              /* DMA writes a tick */
#define CS4231_CAP_BLOCK   2048            /* bytes: > a tick at 48 kHz */

/* The codec's own registers, as offset / 4 */
#define CS4231_IAR      0       /* index */
#define CS4231_IDR      1       /* data */
#define CS4231_STATUS   2       /* status */
#define CS4231_PIO      3       /* PIO data */
#define CS4231_REGS     4

/* Indirect registers */
#define CS4231_LDAC     6       /* left DAC output: mute, attenuation */
#define CS4231_RDAC     7       /* right DAC output */
#define CS4231_PFMT     8       /* playback format and rate */
#define CS4231_ICONF    9       /* interface configuration */
#define CS4231_MODE     12      /* mode and ID */
#define CS4231_IRQSTAT  24      /* alternate feature status: PI, CI, TI */
#define CS4231_CFMT     28      /* capture format (mode 2) */

#define CS4231_PEN      0x01    /* playback on (in CS4231_ICONF) */
#define CS4231_CEN      0x02    /* capture on (in CS4231_ICONF) */
#define CS4231_IRQ_PI   0x10    /* playback interrupt (in CS4231_IRQSTAT) */
#define CS4231_IRQ_CI   0x20    /* capture interrupt */
#define CS4231_IRQ_ALL  0x70    /* PI, CI and TI */
#define CS4231_INT      0x01    /* an interrupt flag is set (STATUS) */

/* Playback formats, bits 7-5 of CS4231_PFMT */
#define CS4231_FMT_U8       0
#define CS4231_FMT_ULAW     1
#define CS4231_FMT_S16LE    2
#define CS4231_FMT_ALAW     3
#define CS4231_FMT_ADPCM    5
#define CS4231_FMT_S16BE    6

typedef struct CS4231Codec CS4231Codec;

/* What the codec asks of the DMA engine in front of it */
typedef struct CS4231CodecOps {
    /* indirect register reg was written; old is what it held before */
    void (*reg_written)(void *opaque, int reg, uint8_t old);
    /* the audiodev wants samples: take them into the FIFO, if running */
    void (*play_feed)(void *opaque, int64_t now);
    /* the codec recorded len bytes, in the capture format */
    void (*capture)(void *opaque, const uint8_t *data, uint32_t len);
} CS4231CodecOps;

/*
 * The codec: its registers, the playback voice, and the playback clock.
 * The DMA engine takes samples from guest memory into the FIFO ahead of
 * the codec's clock; the codec plays them into the audiodev when the
 * clock gets to them. See cs4231.c for the APC's side of this.
 *
 * Capture runs on its own clock while the DMA engine has it on: every
 * CS4231_CAP_TICK_NS the codec records what the audiodev's input has
 * for that tick, hands it to the DMA engine in CS4231_CAP_STEPS parts
 * over the tick, and silence for what it lacks (a backend without input
 * records silence), and hands it to the DMA engine in the capture format.
 */
struct CS4231Codec {
    uint32_t regs[CS4231_REGS];
    uint8_t dregs[CS4231_DREGS];
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    const CS4231CodecOps *ops;
    void *opaque;
    int play_fmt;           /* from CS4231_PFMT */
    int play_channels;
    int play_freq;
    bool play_running;      /* since play_start, without a gap */
    int64_t play_start;     /* QEMU_CLOCK_VIRTUAL ns */
    uint64_t play_units;    /* taken since play_start */
    int64_t play_drain;     /* the voice stays on until then */
    int64_t play_end;       /* what was taken has been played by then */
    int16_t fifo[CS4231_FIFO / 2];  /* taken, converted, not yet played */
    uint32_t fifo_len;      /* bytes in fifo; it ends at play_end */
    SWVoiceIn *voice_in;    /* opened when capture first runs */
    bool in_failed;         /* the backend has no input: record silence */
    uint32_t in_cfg;        /* the voice_in's format, channels and rate */
    bool cap_running;       /* the capture clock runs */
    uint64_t cap_ticks;     /* capture clock ticks since it started */
    uint64_t cap_frames;    /* recorded since it started */
    int64_t cap_tick_at;    /* QEMU_CLOCK_VIRTUAL ns of this tick */
    int cap_step;           /* of the tick's CS4231_CAP_STEPS */
    uint32_t cap_len;       /* bytes recorded in this tick */
    uint32_t cap_done;      /* of them given to the DMA engine */
    uint8_t cap_block[CS4231_CAP_BLOCK];
    QEMUTimer *cap_timer;   /* the capture clock */
};

void cs4231_codec_init(CS4231Codec *c, const CS4231CodecOps *ops,
                       void *opaque);
void cs4231_codec_finalize(CS4231Codec *c);
void cs4231_codec_realize(CS4231Codec *c);
void cs4231_codec_reset(CS4231Codec *c);
uint32_t cs4231_codec_read(CS4231Codec *c, int reg);
void cs4231_codec_write(CS4231Codec *c, int reg, uint32_t val);

/* Playback is on in the codec (PEN) */
bool cs4231_codec_pen(CS4231Codec *c);
/* Set the codec's flags for a playback interrupt: PI in I24, and INT */
void cs4231_codec_play_irq(CS4231Codec *c);
/* Capture is on in the codec (CEN) */
bool cs4231_codec_cen(CS4231Codec *c);
/* Set the codec's flags for a capture interrupt: CI in I24, and INT */
void cs4231_codec_capture_irq(CS4231Codec *c);
/* The DMA engine takes what the codec records, or stops taking it */
void cs4231_codec_capture_run(CS4231Codec *c, bool on);

/* Playback clock: the DMA engine has something to play, or not */
void cs4231_codec_play_run(CS4231Codec *c, bool run, int64_t now);
/* Playback stopped: let the audiodev play what was taken ahead */
void cs4231_codec_play_stopped(CS4231Codec *c, int64_t now);
/* Units the DMA engine may take now: up to 50 ms ahead of the codec */
uint64_t cs4231_codec_play_budget(CS4231Codec *c, int64_t now);
/* Guest bytes and FIFO bytes per unit */
void cs4231_codec_play_units(CS4231Codec *c, uint32_t *in, uint32_t *out);
/* Units the FIFO has room for */
uint32_t cs4231_codec_play_room(CS4231Codec *c);
/* Put units taken from guest memory into the FIFO */
void cs4231_codec_play_push(CS4231Codec *c, const uint8_t *in,
                            uint32_t units);
/* Units in the FIFO that the codec has not got to yet */
uint32_t cs4231_codec_play_ahead(CS4231Codec *c, int64_t now);
/* The driver stopped playback: drop what lies past the codec's position */
void cs4231_codec_play_drop(CS4231Codec *c, int64_t now);

/* Migration: the registers are loaded, the voice is opened again */
void cs4231_codec_post_load(CS4231Codec *c);

#endif
