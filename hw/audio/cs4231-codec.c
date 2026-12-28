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

/*
 * The codec side of the CS4231: the index, data and status registers, the
 * indirect registers, the formats and rates, the DAC volume, and the
 * playback clock with the FIFO the DMA engine fills. The DMA engine in
 * front of it (the SPARCstation 5's APC, cs4231.c) decides when samples
 * are taken from guest memory, and raises its own interrupts; the codec
 * plays what was taken into the audiodev at its rate.
 *
 * Capture: while the DMA engine has capture on (and CEN is set in I9),
 * a clock in the codec records every CS4231_CAP_TICK_NS what the
 * audiodev's input voice has for that time, at the playback rate (I8;
 * the CS4231 has one sample clock) in the capture format (I28 in mode
 * 2, I8 in mode 1), and silence for what the voice lacks: a backend
 * without input records silence, as a machine with nothing plugged in.
 * The clock counts ticks, not time: a tick that comes late records one
 * tick's worth, as the backend, whose timer is late then too, fills the
 * voice with one period's worth. Counting time instead outran the input
 * and filled the gaps with silence (a 400 Hz tone recorded at 390 Hz).
 * A tick's samples go to the DMA engine in CS4231_CAP_STEPS parts over
 * the tick, not at once.
 * The input voice is opened when capture first runs, not before.
 *
 * Input gain: I0 (left, and mono) and I1 (right) set each channel's gain,
 * 0 to 22.5 dB in 1.5 dB steps, and with the microphone chosen as the
 * source, MGE adds 20 dB. Every recorded sample goes through it and is
 * clipped to 16 bits before it is encoded. The machine has one audiodev
 * input, plugged into the line, aux 1 and microphone inputs alike; the
 * fourth source, the DAC's output mixed back in, is not modelled and
 * records the audiodev's input too.
 *
 * The codec's own interrupt flags, INT in the status register and PI or
 * CI in I24, are set by the DMA engine with its interrupts, not by the
 * codec's sample counters (I14/I15, I30/I31, IEN in I10), which are not
 * modelled.
 * A write to I24 clears the flags written as 0, and INT when none is
 * left; a write to the status register clears them all.
 *
 * PUR in I11 (playback underrun) reads set while the codec has nothing
 * left to play: all it was given has been played (play_end), or it was
 * never given anything. The real chip sets it when its FIFO runs dry and
 * the DMA engine has stopped feeding it. Solaris's audiocs waits for it
 * after every stop of the playback DMA (apc_p_stop, eb2_p_stop: up to
 * 100000 reads of I11); without it each stop timed out, 0.1-0.3 s
 * apiece, and audioplay came back a second or more after its sound. The
 * bit is not kept once set: it follows the codec's state.
 */

#include "qemu/osdep.h"
#include "hw/audio/cs4231-codec.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "trace.h"

#define CS_MAXDREG  (CS4231_DREGS - 1)
#define CS_RAP(c)   ((c)->regs[CS4231_IAR] & CS_MAXDREG)
#define CS_VER      0xa0
#define CS_CDC_VER  0x8a
#define CS_DAC_MUTE 0x80
#define CS_MODE2    0x40
#define CS_ESI      11      /* error status and initialization */
#define CS_ESI_PUR  0x40    /* playback underrun (in CS_ESI) */
#define CS_LADC     0       /* left ADC input control */
#define CS_RADC     1       /* right ADC input control */
#define CS_ADC_SRC(v)  ((v) >> 6)   /* line, aux 1, microphone, loopback */
#define CS_ADC_MIC  2
#define CS_ADC_MGE  0x20    /* the microphone's 20 dB gain */
#define CS_ADC_GAIN 0x0f    /* 1.5 dB steps */

/* units a second: one sample of each channel, two for ADPCM */
static uint64_t cs_play_rate(CS4231Codec *c)
{
    return c->play_freq / (c->play_fmt == CS4231_FMT_ADPCM ? 2 : 1);
}

bool cs4231_codec_pen(CS4231Codec *c)
{
    return c->dregs[CS4231_ICONF] & CS4231_PEN;
}

bool cs4231_codec_cen(CS4231Codec *c)
{
    return c->dregs[CS4231_ICONF] & CS4231_CEN;
}

void cs4231_codec_play_irq(CS4231Codec *c)
{
    c->dregs[CS4231_IRQSTAT] |= CS4231_IRQ_PI;
    c->regs[CS4231_STATUS] |= CS4231_INT;
}

void cs4231_codec_capture_irq(CS4231Codec *c)
{
    c->dregs[CS4231_IRQSTAT] |= CS4231_IRQ_CI;
    c->regs[CS4231_STATUS] |= CS4231_INT;
}

void cs4231_codec_play_stopped(CS4231Codec *c, int64_t now)
{
    c->play_running = false;
    c->play_drain = now + CS4231_DRAIN_NS;
}

void cs4231_codec_play_run(CS4231Codec *c, bool run, int64_t now)
{
    if (run && !c->play_running) {
        /* the codec goes on after what it still has to play */
        c->play_start = MAX(now, c->play_end);
        c->play_end = c->play_start;
        c->play_units = 0;
    } else if (!run && c->play_running) {
        cs4231_codec_play_stopped(c, now);
    }
    c->play_running = run;
    if (c->voice) {
        audio_be_set_active_out(c->audio_be, c->voice,
                                run || now < c->play_drain);
    }
}

/* G.711 decoders, after Sun's public domain g711.c */
static int16_t cs_ulaw(uint8_t u)
{
    int t;

    u = ~u;
    t = (((u & 0x0f) << 3) + 0x84) << ((u & 0x70) >> 4);
    return (u & 0x80) ? 0x84 - t : t - 0x84;
}

static int16_t cs_alaw(uint8_t a)
{
    int t, seg;

    a ^= 0x55;
    t = (a & 0x0f) << 4;
    seg = (a & 0x70) >> 4;
    if (seg == 0) {
        t += 8;
    } else {
        t = (t + 0x108) << (seg - 1);
    }
    return (a & 0x80) ? t : -t;
}

/*
 * Guest bytes per unit and host bytes per unit: a unit is one sample of
 * each channel, or two of them for 4-bit ADPCM. The host side is always
 * 16-bit signed.
 */
void cs4231_codec_play_units(CS4231Codec *c, uint32_t *in, uint32_t *out)
{
    uint32_t ch = c->play_channels;

    switch (c->play_fmt) {
    case CS4231_FMT_S16LE:
    case CS4231_FMT_S16BE:
        *in = 2 * ch;
        *out = 2 * ch;
        break;
    case CS4231_FMT_ADPCM:
        *in = ch;
        *out = 4 * ch;
        break;
    default:
        *in = ch;
        *out = 2 * ch;
        break;
    }
}

static void cs_convert(CS4231Codec *c, const uint8_t *in, int16_t *out,
                       uint32_t units)
{
    uint32_t i, n = units * c->play_channels;

    switch (c->play_fmt) {
    case CS4231_FMT_U8:
        for (i = 0; i < n; i++) {
            out[i] = (in[i] - 128) * 256;
        }
        break;
    case CS4231_FMT_ULAW:
        for (i = 0; i < n; i++) {
            out[i] = cs_ulaw(in[i]);
        }
        break;
    case CS4231_FMT_ALAW:
        for (i = 0; i < n; i++) {
            out[i] = cs_alaw(in[i]);
        }
        break;
    case CS4231_FMT_S16LE:
        for (i = 0; i < n; i++) {
            out[i] = lduw_le_p(in + 2 * i);
        }
        break;
    case CS4231_FMT_S16BE:
        for (i = 0; i < n; i++) {
            out[i] = lduw_be_p(in + 2 * i);
        }
        break;
    default:
        /* ADPCM and the reserved formats: silence at the right rate */
        memset(out, 0, units * 4 * c->play_channels);
        break;
    }
}

uint64_t cs4231_codec_play_budget(CS4231Codec *c, int64_t now)
{
    uint64_t rate, due;
    int64_t ahead;

    /* the codec starts when it asks for its first samples: now */
    if (c->play_units == 0 && now > c->play_start) {
        c->play_start = now;
        c->play_end = now;
    }
    /* up to 50 ms ahead of the codec, which may start in the future */
    rate = cs_play_rate(c);
    ahead = now - c->play_start + NANOSECONDS_PER_SECOND / 20;
    due = ahead > 0 ? muldiv64(ahead, rate, NANOSECONDS_PER_SECOND) : 0;
    return due > c->play_units ? due - c->play_units : 0;
}

uint32_t cs4231_codec_play_room(CS4231Codec *c)
{
    uint32_t unit_in, unit_out;

    cs4231_codec_play_units(c, &unit_in, &unit_out);
    return (CS4231_FIFO - c->fifo_len) / unit_out;
}

void cs4231_codec_play_push(CS4231Codec *c, const uint8_t *in,
                            uint32_t units)
{
    uint32_t unit_in, unit_out;

    cs4231_codec_play_units(c, &unit_in, &unit_out);
    cs_convert(c, in, c->fifo + c->fifo_len / 2, units);
    c->fifo_len += units * unit_out;
    c->play_units += units;
    c->play_end = c->play_start +
        muldiv64(c->play_units, NANOSECONDS_PER_SECOND, cs_play_rate(c));
}

uint32_t cs4231_codec_play_ahead(CS4231Codec *c, int64_t now)
{
    uint32_t unit_in, unit_out;
    uint64_t ahead;

    if (c->play_end <= now) {
        return 0;
    }
    cs4231_codec_play_units(c, &unit_in, &unit_out);
    ahead = muldiv64(c->play_end - now, cs_play_rate(c),
                     NANOSECONDS_PER_SECOND);
    return MIN(ahead, c->fifo_len / unit_out);
}

/* Give the audiodev, which has room for room bytes, what the codec plays */
static void cs_play_out(CS4231Codec *c, uint32_t room, int64_t now)
{
    uint32_t unit_in, unit_out, units, len;

    cs4231_codec_play_units(c, &unit_in, &unit_out);
    units = c->fifo_len / unit_out - cs4231_codec_play_ahead(c, now);
    len = MIN(units, room / unit_out) * unit_out;
    if (len == 0) {
        return;
    }
    len = audio_be_write(c->audio_be, c->voice, c->fifo, len);
    len -= len % unit_out;
    c->fifo_len -= len;
    memmove(c->fifo, c->fifo + len / 2, c->fifo_len);
}

void cs4231_codec_play_drop(CS4231Codec *c, int64_t now)
{
    uint32_t unit_in, unit_out;

    cs4231_codec_play_units(c, &unit_in, &unit_out);
    c->fifo_len -= cs4231_codec_play_ahead(c, now) * unit_out;
    c->play_end = MIN(c->play_end, now);
}

/* The audiodev has room for avail bytes */
static void cs_audio_callback(void *opaque, int avail)
{
    CS4231Codec *c = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (c->play_running) {
        c->ops->play_feed(c->opaque, now);
    }
    cs_play_out(c, MAX(avail, 0), now);
    /* stopped: the voice is on only to play out the last samples */
    if (!c->play_running && now >= c->play_drain) {
        c->fifo_len = 0;
        audio_be_set_active_out(c->audio_be, c->voice, false);
    }
}

/* DAC attenuation is 1.5 dB a step; the mixer wants 0-255 */
static uint8_t cs_dac_level(uint8_t reg)
{
    uint32_t i, v = 255 << 8;

    if (reg & CS_DAC_MUTE) {
        return 0;
    }
    for (i = 0; i < (reg & 0x3f); i++) {
        v = v * 215 / 256;
    }
    return v >> 8;
}

static void cs_set_volume(CS4231Codec *c)
{
    uint8_t l = c->dregs[CS4231_LDAC], r = c->dregs[CS4231_RDAC];

    if (c->voice) {
        audio_be_set_volume_out_lr(c->audio_be, c->voice,
                                   (l & r & CS_DAC_MUTE) != 0,
                                   cs_dac_level(l), cs_dac_level(r));
    }
}

/* (Re)open the voice for the codec's playback format and rate */
static void cs_play_setup(CS4231Codec *c)
{
    static const int divide[8] = { 3072, 1536, 896, 768, 448, 384, 512, 2560 };
    uint8_t val = c->dregs[CS4231_PFMT];
    struct audsettings as;
    int fmt;

    as.freq = ((val & 1) ? 16934400 : 24576000) / divide[(val >> 1) & 7];
    as.nchannels = (val & 0x10) ? 2 : 1;
    as.fmt = AUDIO_FORMAT_S16;
    as.big_endian = HOST_BIG_ENDIAN;
    fmt = (val >> 5) & ((c->dregs[CS4231_MODE] & CS_MODE2) ? 7 : 3);
    if (fmt != c->play_fmt || as.nchannels != c->play_channels) {
        /* what the FIFO holds is in the old layout */
        c->fifo_len = 0;
    }
    c->play_channels = as.nchannels;
    c->play_freq = as.freq;
    c->play_fmt = fmt;
    trace_cs4231_play_format(as.freq, as.nchannels, c->play_fmt);
    if (!c->audio_be) {
        return;
    }
    c->voice = audio_be_open_out(c->audio_be, c->voice, "cs4231", c,
                                 cs_audio_callback, &as);
    cs_set_volume(c);
}

/* G.711 encoders, after Sun's public domain g711.c */
static uint8_t cs_seg(int v, const int *end)
{
    uint8_t seg;

    for (seg = 0; seg < 8 && v > end[seg]; seg++) {
        /* find the segment */
    }
    return seg;
}

static uint8_t cs_enc_ulaw(int16_t pcm)
{
    static const int end[8] = {
        0x3f, 0x7f, 0xff, 0x1ff, 0x3ff, 0x7ff, 0xfff, 0x1fff
    };
    int v = pcm >> 2, mask;
    uint8_t seg;

    if (v < 0) {
        v = -v;
        mask = 0x7f;
    } else {
        mask = 0xff;
    }
    v = MIN(v, 8159) + 0x21;
    seg = cs_seg(v, end);
    if (seg >= 8) {
        return 0x7f ^ mask;
    }
    return ((seg << 4) | ((v >> (seg + 1)) & 0x0f)) ^ mask;
}

static uint8_t cs_enc_alaw(int16_t pcm)
{
    static const int end[8] = {
        0x1f, 0x3f, 0x7f, 0xff, 0x1ff, 0x3ff, 0x7ff, 0xfff
    };
    int v = pcm >> 3, mask;
    uint8_t seg, aval;

    if (v >= 0) {
        mask = 0xd5;
    } else {
        mask = 0x55;
        v = -v - 1;
    }
    seg = cs_seg(v, end);
    if (seg >= 8) {
        return 0x7f ^ mask;
    }
    aval = seg << 4;
    aval |= seg < 2 ? (v >> 1) & 0x0f : (v >> seg) & 0x0f;
    return aval ^ mask;
}

/* The capture format and channels: I28 in mode 2, else I8's */
static void cs_cap_format(CS4231Codec *c, int *fmt, int *channels)
{
    bool mode2 = c->dregs[CS4231_MODE] & CS_MODE2;
    uint8_t val = c->dregs[mode2 ? CS4231_CFMT : CS4231_PFMT];

    *fmt = (val >> 5) & (mode2 ? 7 : 3);
    *channels = (val & 0x10) ? 2 : 1;
}

/* The input gain in 1/256: 256 * 10^(1.5 * gain / 20) */
static const uint16_t cs_in_gain_q8[16] = {
    256, 304, 362, 430, 511, 607, 722, 858,
    1019, 1211, 1440, 1711, 2033, 2417, 2872, 3414,
};

static int32_t cs_in_factor(uint8_t adc)
{
    int32_t g = cs_in_gain_q8[adc & CS_ADC_GAIN];

    if (CS_ADC_SRC(adc) == CS_ADC_MIC && (adc & CS_ADC_MGE)) {
        g *= 10;
    }
    return g;
}

/* I0 and I1's gain on frames of recorded samples (mono: I0's) */
static void cs_in_gain(CS4231Codec *c, int channels, int16_t *pcm,
                       uint32_t frames)
{
    int32_t g[2] = {
        cs_in_factor(c->dregs[CS_LADC]), cs_in_factor(c->dregs[CS_RADC]),
    };
    uint32_t i, n = frames * channels;

    if (g[0] == 256 && g[1] == 256) {
        return;
    }
    for (i = 0; i < n; i++) {
        int32_t v = (int32_t)pcm[i] * g[i % channels] / 256;

        pcm[i] = MIN(MAX(v, INT16_MIN), INT16_MAX);
    }
}

static void cs_trace_input(CS4231Codec *c)
{
    static const char *const src[4] = { "line", "aux1", "mic", "loopback" };
    uint8_t l = c->dregs[CS_LADC], r = c->dregs[CS_RADC];

    trace_cs4231_capture_input(src[CS_ADC_SRC(l)], l & CS_ADC_GAIN,
                               CS_ADC_SRC(l) == CS_ADC_MIC &&
                               (l & CS_ADC_MGE) ? 20 : 0,
                               src[CS_ADC_SRC(r)], r & CS_ADC_GAIN,
                               CS_ADC_SRC(r) == CS_ADC_MIC &&
                               (r & CS_ADC_MGE) ? 20 : 0);
}

/* Encode frames of recorded samples into the capture format */
static uint32_t cs_cap_encode(int fmt, int channels, const int16_t *pcm,
                              uint8_t *out, uint32_t frames)
{
    uint32_t i, n = frames * channels;

    switch (fmt) {
    case CS4231_FMT_U8:
        for (i = 0; i < n; i++) {
            out[i] = (pcm[i] >> 8) + 128;
        }
        return n;
    case CS4231_FMT_ULAW:
        for (i = 0; i < n; i++) {
            out[i] = cs_enc_ulaw(pcm[i]);
        }
        return n;
    case CS4231_FMT_ALAW:
        for (i = 0; i < n; i++) {
            out[i] = cs_enc_alaw(pcm[i]);
        }
        return n;
    case CS4231_FMT_S16LE:
        for (i = 0; i < n; i++) {
            stw_le_p(out + 2 * i, pcm[i]);
        }
        return 2 * n;
    case CS4231_FMT_S16BE:
        for (i = 0; i < n; i++) {
            stw_be_p(out + 2 * i, pcm[i]);
        }
        return 2 * n;
    default:
        /* ADPCM and the reserved formats: a byte a channel per two frames */
        memset(out, 0, frames / 2 * channels);
        return frames / 2 * channels;
    }
}

/* The capture clock: record what is due, from the input voice or silence */
/* The input voice's samples for one tick, encoded into cap_block */
static void cs_cap_record(CS4231Codec *c)
{
    int16_t pcm[512];
    uint64_t due;
    int fmt, channels;

    cs_cap_format(c, &fmt, &channels);
    c->cap_ticks++;
    due = muldiv64(c->cap_ticks * CS4231_CAP_TICK_NS, c->play_freq,
                   NANOSECONDS_PER_SECOND) - c->cap_frames;
    c->cap_len = 0;
    c->cap_done = 0;
    while (due) {
        uint32_t frames = MIN(due, ARRAY_SIZE(pcm) / channels);
        uint32_t frame = channels * 2, got = 0;

        if (fmt == CS4231_FMT_ADPCM) {
            /* whole bytes: an odd frame waits for the next tick */
            frames &= ~1U;
        }
        if (!frames) {
            break;
        }
        /* a read stops at the end of the backend's ring: read on */
        while (c->voice_in && got < frames) {
            size_t r = audio_be_read(c->audio_be, c->voice_in,
                                     (uint8_t *)pcm + got * frame,
                                     (frames - got) * frame);
            if (r < frame) {
                break;
            }
            got += r / frame;
        }
        if (got < frames) {
            trace_cs4231_capture_silence(got, frames - got);
            memset((uint8_t *)pcm + got * frame, 0, (frames - got) * frame);
        }
        cs_in_gain(c, channels, pcm, frames);
        assert(c->cap_len + frames * frame <= CS4231_CAP_BLOCK);
        c->cap_frames += frames;
        due -= frames;
        c->cap_len += cs_cap_encode(fmt, channels, pcm,
                                    c->cap_block + c->cap_len, frames);
    }
}

/*
 * The capture clock. Each tick records what the input has for it; the
 * DMA engine gets it in CS4231_CAP_STEPS parts over the tick, as the
 * codec's FIFO would fill, so a driver with buffers shorter than a tick
 * (Solaris 8 and 9: 1,096 bytes, 5.7 ms at 48 kHz) can load the next
 * one in time. The next tick comes CS4231_CAP_TICK_NS after this one
 * began, even when it began late (see the top).
 */
static void cs_cap_tick(void *opaque)
{
    CS4231Codec *c = opaque;
    int fmt, channels;
    uint32_t unit, upto;

    if (!c->cap_running) {
        return;
    }
    if (c->cap_step == 0) {
        c->cap_tick_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        cs_cap_record(c);
    }
    cs_cap_format(c, &fmt, &channels);
    unit = fmt == CS4231_FMT_ADPCM ? 1 :
           channels * (fmt == CS4231_FMT_S16LE || fmt == CS4231_FMT_S16BE ?
                       2 : 1);
    c->cap_step++;
    upto = c->cap_len * c->cap_step / CS4231_CAP_STEPS;
    upto -= upto % unit;
    if (c->cap_step == CS4231_CAP_STEPS) {
        upto = c->cap_len;
    }
    if (upto > c->cap_done) {
        uint32_t from = c->cap_done;

        c->cap_done = upto;
        c->ops->capture(c->opaque, c->cap_block + from, upto - from);
    }
    if (!c->cap_running) {
        return;
    }
    if (c->cap_step == CS4231_CAP_STEPS) {
        c->cap_step = 0;
    }
    timer_mod(c->cap_timer, c->cap_tick_at + (c->cap_step ?
              CS4231_CAP_TICK_NS * c->cap_step / CS4231_CAP_STEPS :
              CS4231_CAP_TICK_NS));
}

/* the capture clock pulls what the input voice has */
static void cs_in_callback(void *opaque, int avail)
{
}

void cs4231_codec_capture_run(CS4231Codec *c, bool on)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int fmt, channels;
    uint32_t cfg;

    if (!on) {
        if (c->cap_running) {
            c->cap_running = false;
            timer_del(c->cap_timer);
            if (c->voice_in) {
                audio_be_set_active_in(c->audio_be, c->voice_in, false);
            }
        }
        return;
    }
    cs_cap_format(c, &fmt, &channels);
    cfg = fmt | channels << 4 | (uint32_t)c->play_freq << 8;
    if (c->audio_be && !c->in_failed &&
        (!c->voice_in || c->in_cfg != cfg)) {
        struct audsettings as = {
            .freq = c->play_freq,
            .nchannels = channels,
            .fmt = AUDIO_FORMAT_S16,
            .big_endian = HOST_BIG_ENDIAN,
        };

        trace_cs4231_capture_format(as.freq, as.nchannels, fmt);
        c->voice_in = audio_be_open_in(c->audio_be, c->voice_in,
                                       "cs4231.capture", c, cs_in_callback,
                                       &as);
        /* no input in this backend: don't ask again until a reset */
        c->in_failed = !c->voice_in;
    }
    if (c->voice_in) {
        audio_be_set_active_in(c->audio_be, c->voice_in, true);
    }
    if (!c->cap_running || c->in_cfg != cfg) {
        /* the clock starts now, also after a change of format or rate */
        c->cap_running = true;
        c->cap_ticks = 0;
        c->cap_frames = 0;
        c->cap_step = 0;
        c->cap_len = 0;
        c->cap_done = 0;
        timer_mod(c->cap_timer, now + CS4231_CAP_TICK_NS);
    }
    c->in_cfg = cfg;
}

void cs4231_codec_reset(CS4231Codec *c)
{
    memset(c->regs, 0, sizeof(c->regs));
    memset(c->dregs, 0, sizeof(c->dregs));
    c->dregs[12] = CS_CDC_VER;
    c->dregs[25] = CS_VER;
    c->play_running = false;
    c->play_drain = 0;
    c->play_end = 0;
    c->fifo_len = 0;
    cs4231_codec_capture_run(c, false);
    c->in_failed = false;
    cs_play_setup(c);
}

uint32_t cs4231_codec_read(CS4231Codec *c, int reg)
{
    uint32_t ret;

    if (reg == CS4231_IDR) {
        ret = c->dregs[CS_RAP(c)];
        if (CS_RAP(c) == CS_ESI &&
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= c->play_end) {
            ret |= CS_ESI_PUR;
        }
        trace_cs4231_mem_readl_dreg(CS_RAP(c), ret);
    } else {
        ret = c->regs[reg];
        trace_cs4231_mem_readl_reg(reg, ret);
    }
    return ret;
}

void cs4231_codec_write(CS4231Codec *c, int reg, uint32_t val)
{
    int rap = CS_RAP(c);
    uint8_t old;

    trace_cs4231_mem_writel_reg(reg, c->regs[reg], val);
    switch (reg) {
    case CS4231_IDR:
        trace_cs4231_mem_writel_dreg(rap, c->dregs[rap], val);
        old = c->dregs[rap];
        switch (rap) {
        case CS_ESI:
        case 25: /* read only */
            return;
        case CS4231_MODE:
            val &= CS_MODE2;
            val |= CS_CDC_VER;
            c->dregs[rap] = val;
            cs_play_setup(c);
            break;
        case CS4231_LDAC:
        case CS4231_RDAC:
            c->dregs[rap] = val;
            cs_set_volume(c);
            break;
        case CS_LADC:
        case CS_RADC:
            c->dregs[rap] = val;
            if (val != old) {
                cs_trace_input(c);
            }
            break;
        case CS4231_PFMT:
            c->dregs[rap] = val;
            cs_play_setup(c);
            break;
        case CS4231_IRQSTAT:
            /* 0s clear the flags; INT goes when none is left */
            c->dregs[CS4231_IRQSTAT] &= val;
            if (!(c->dregs[CS4231_IRQSTAT] & CS4231_IRQ_ALL)) {
                c->regs[CS4231_STATUS] &= ~CS4231_INT;
            }
            break;
        default:
            c->dregs[rap] = val;
            break;
        }
        c->ops->reg_written(c->opaque, rap, old);
        break;
    case CS4231_STATUS:
        /*
         * A write clears INT and PI, CI and TI in I24, as the datasheet
         * says; the other bits are read only
         */
        c->dregs[CS4231_IRQSTAT] &= ~CS4231_IRQ_ALL;
        c->regs[CS4231_STATUS] &= ~CS4231_INT;
        break;
    default:
        c->regs[reg] = val;
        break;
    }
}

void cs4231_codec_post_load(CS4231Codec *c)
{
    uint32_t fifo_len = c->fifo_len;

    c->play_running = false;
    c->play_drain = 0;
    c->cap_running = false;
    /* it compares the layout with the defaults here and would empty it */
    cs_play_setup(c);
    c->fifo_len = fifo_len;
    if (fifo_len) {
        /* the codec still has these to play, also when the pipe is empty */
        c->play_drain = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                        CS4231_DRAIN_NS;
    }
}

void cs4231_codec_init(CS4231Codec *c, const CS4231CodecOps *ops,
                       void *opaque)
{
    c->ops = ops;
    c->opaque = opaque;
    c->cap_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cs_cap_tick, c);
}

/* Also of an instance that was never realized (device-list-properties) */
void cs4231_codec_finalize(CS4231Codec *c)
{
    timer_free(c->cap_timer);
}

/*
 * Without an audiodev the codec takes the default backend. The codec is
 * on the board, so if there is none the machine still starts: the codec
 * keeps its registers and plays nothing.
 */
void cs4231_codec_realize(CS4231Codec *c)
{
    Error *err = NULL;

    if (!audio_be_check(&c->audio_be, &err)) {
        error_prepend(&err, "cs4231: no sound: ");
        warn_report_err(err);
        return;
    }
    cs_play_setup(c);
}
