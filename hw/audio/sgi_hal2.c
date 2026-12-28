/*
 * SGI HAL2 audio with its codecs, as in the Indy
 *
 * The HAL2 sits on the PBUS of the HPC3. It has four DMA engines, each on a
 * PBUS DMA channel that software picks: codec A (the DAC, a Crystal CS4216),
 * codec B (the ADC, another CS4216), the AES transmitter (CS8401A) and the
 * AES receiver (CS8411). Three Bresenham clock generators make the sample
 * rates. Most registers are indirect: software fills the data registers
 * IDR0-3 and then writes the address of the register to IAR. A volume
 * control outside the chip (a multiplying DAC) follows codec A.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * The parts from IRIS come under this licence:
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/audio/sgi_hal2.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"

/* Direct registers: 16 bits wide, 16 bytes apart */
#define HAL2_ISR            0x10
#define HAL2_REV            0x20
#define HAL2_IAR            0x30
#define HAL2_IDR0           0x40
#define HAL2_IDR1           0x50
#define HAL2_IDR2           0x60
#define HAL2_IDR3           0x70

#define ISR_CODEC_MODE      0x04        /* 1: quad */
#define ISR_GLOBAL_RESET_N  0x08
#define ISR_CODEC_RESET_N   0x10
#define ISR_WRITABLE        0x1c        /* the busy bits below always read 0 */

#define REV_VALUE           0x4010      /* bit 15 clear: audio is present */

/* The IAR: unit type, unit number, read or write, register, word to read */
#define IAR_TYPE(iar)       ((iar) >> 12)
#define IAR_NUM(iar)        (((iar) >> 8) & 0xf)
#define IAR_READ            0x80
#define IAR_PARAM(iar)      (((iar) >> 2) & 3)
#define IAR_WORD(iar)       ((iar) & 3)

#define TYPE_DMA            1
#define TYPE_BRES           2
#define TYPE_UTIME          3
#define TYPE_GLOBAL         9

/* Registers of TYPE_GLOBAL, by IAR_PARAM */
#define GLOBAL_RELAY        0
#define GLOBAL_ENABLE       1
#define GLOBAL_ENDIAN       2
#define GLOBAL_DRIVE        3

/* Units of TYPE_DMA, by IAR_NUM; unit n has bit n - 1 in GLOBAL_ENABLE */
#define UNIT_AES_RX         2
#define UNIT_AES_TX         3
#define UNIT_CODEC_A        4
#define UNIT_CODEC_B        5
#define UNITS               7           /* with the synthesizer's 1 and 6 */

/* Control 1 of a DMA unit */
#define CTRL1_CHAN(v)       ((v) & 7)
#define CTRL1_CLOCK(v)      (((v) >> 3) & 3)    /* generator 1-3, or none */
#define CTRL1_MODE(v)       (((v) >> 8) & 3)
#define MODE_MONO           1
#define MODE_STEREO         2
#define MODE_QUAD           3

/* Control 2 of a codec: two words */
#define CTRL2_MUTE          0x0400              /* word 0 */
#define CTRL2_ATTEN_L(v)    (((v) >> 7) & 0x1f) /* word 1, 1.5 dB a step */
#define CTRL2_ATTEN_R(v)    (((v) >> 2) & 0x1f)

/* The AES chips on PBUS PIO channel 1: byte registers, one in each word */
#define AES_BASE            0x400
#define AES_RX_SR2          0x01
#define AES_RX_SR2_UNLOCKED 0x08

#define VOLUME_RIGHT        0x0
#define VOLUME_LEFT         0x4

/* The DMA engines; the receiver takes its clock from the transmitter */
enum {
    HAL2_CODEC_A,
    HAL2_CODEC_B,
    HAL2_AES_TX,
    HAL2_AES_RX,
    HAL2_ENGINES
};

static const uint8_t engine_unit[HAL2_ENGINES] = {
    UNIT_CODEC_A, UNIT_CODEC_B, UNIT_AES_TX, UNIT_AES_RX
};

/*
 * Pacing. A timer moves the samples that are due, in small batches. After a
 * stall an engine catches up at 5/4 of its speed, and what is more than
 * HAL2_BACKLOG_NS late is dropped.
 */
#define HAL2_PERIOD_NS      (500 * SCALE_US)
#define HAL2_SLICE_NS       (5 * SCALE_MS)      /* the most in one batch */
#define HAL2_BACKLOG_NS     (100 * SCALE_MS)

/*
 * IRIX plays through a ring of 202 frames. It reads the DMA position each
 * millisecond and then writes up to 2 ms past it. When that code runs late,
 * the DMA would run into the samples of the lap before. So while the guest
 * follows the position this closely, codec A waits for it 1.75 ms after the
 * position it last read. A guest that reads the position now and then, or
 * has stopped reading it, is not waited for.
 */
#define HAL2_POLL_NS        (3 * SCALE_MS)      /* a close follower */
#define HAL2_POLL_LOST_NS   (50 * SCALE_MS)
#define HAL2_POLLS          8
#define HAL2_POLLS_MAX      64
#define HAL2_AHEAD(rate)    ((rate) * 7 / 4000 + 1)

/* Frames for the host */
#define HAL2_RING           16384
#define HAL2_PREBUFFER(r)   ((r) / 25)          /* 40 ms */
#define HAL2_RING_HIGH(r)   ((r) * 3 / 20)      /* 150 ms */
#define HAL2_DRAIN_NS       (200 * SCALE_MS)
#define HAL2_MIN_RATE       1000                /* the lowest one to be heard */

#define HAL2_LOOP           4096                /* frames from AES TX to RX */

typedef struct HAL2Engine {
    uint32_t rate;          /* frames in a second; 0: stopped */
    int64_t start;          /* when it had moved no frames at this rate */
    int64_t last;           /* when it last moved frames */
    uint64_t done;          /* frames moved or dropped since start */
} HAL2Engine;

OBJECT_DECLARE_SIMPLE_TYPE(SGIHAL2State, SGI_HAL2)

struct SGIHAL2State {
    SysBusDevice parent_obj;

    MemoryRegion regs_mr;
    MemoryRegion volume_mr;
    AudioBackend *audio_be;
    SGIHAL2DMAFunc dma;
    void *dma_opaque;
    QEMUTimer *timer;

    uint16_t isr;
    uint16_t iar;
    uint16_t idr[4];
    uint16_t global[4];
    uint16_t ctrl[UNITS][3];    /* control 1, the two words of control 2 */
    uint16_t bres[4][3];        /* master clock, increment, modulus control */
    uint64_t utime;             /* the Unix timer in 0.1 us, and when */
    int64_t utime_set;
    uint8_t aes[64];
    uint8_t volume[2];          /* right, left */

    HAL2Engine engine[HAL2_ENGINES];
    uint8_t idle;               /* PBUS DMA channels known to be stopped */
    bool busy;                  /* in the DMA function */

    /* How the guest follows codec A's position */
    uint64_t moved;             /* frames read from memory */
    uint64_t polled;            /* moved when the guest last looked */
    int64_t last_poll;
    uint32_t polls;

    /* From here on nothing is migrated */
    SWVoiceOut *voice;
    uint32_t voice_rate;
    bool voice_on;
    bool feeding;               /* false: fill the ring first */
    int64_t drained;            /* when the last sound left the ring, or 0 */
    int16_t ring[HAL2_RING][2];
    uint32_t ring_pos;
    uint32_t ring_len;
    uint16_t loop[HAL2_LOOP][2];
    uint32_t loop_pos;
    uint32_t loop_len;
};

/* ---- the host's side of codec A ---- */

static void hal2_voice_stop(SGIHAL2State *s)
{
    if (s->voice_on) {
        audio_be_set_active_out(s->audio_be, s->voice, false);
    }
    s->voice_on = false;
    s->feeding = false;
    s->drained = 0;
    s->ring_len = 0;
}

static void hal2_voice_callback(void *opaque, int avail)
{
    SGIHAL2State *s = opaque;
    bool running = s->engine[HAL2_CODEC_A].rate != 0;
    uint32_t want = MAX(avail, 0) / sizeof(s->ring[0]);
    uint32_t size = audio_be_get_buffer_size_out(s->audio_be, s->voice) /
                    sizeof(s->ring[0]);

    if (running && s->feeding && want + 4 >= size && s->ring_len < want) {
        /* the host has run dry: get ahead of it again */
        trace_sgi_hal2_underrun(s->ring_len);
        s->feeding = false;
    }
    if (running && !s->feeding &&
        s->ring_len < HAL2_PREBUFFER(s->voice_rate)) {
        return;
    }
    s->feeding = true;

    want = MIN(want, s->ring_len);
    while (want) {
        uint32_t n = MIN(want, HAL2_RING - s->ring_pos);

        n = audio_be_write(s->audio_be, s->voice, s->ring[s->ring_pos],
                           n * sizeof(s->ring[0])) / sizeof(s->ring[0]);
        if (!n) {
            break;
        }
        s->ring_pos = (s->ring_pos + n) % HAL2_RING;
        s->ring_len -= n;
        want -= n;
    }

    /* The voice stays on until the host has played the end of the sound */
    if (running || s->ring_len) {
        s->drained = 0;
    } else {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        if (!s->drained) {
            s->drained = now;
        } else if (now - s->drained >= HAL2_DRAIN_NS) {
            hal2_voice_stop(s);
        }
    }
}

/* Get the voice ready for samples at this rate */
static void hal2_voice_start(SGIHAL2State *s, uint32_t rate)
{
    if (!s->audio_be) {
        return;
    }
    if (s->voice_rate != rate) {
        struct audsettings as = {
            .freq = rate,
            .nchannels = 2,
            .fmt = AUDIO_FORMAT_S16,
            .big_endian = HOST_BIG_ENDIAN,
        };
        SWVoiceOut *old = s->voice;

        trace_sgi_hal2_voice(rate);
        hal2_voice_stop(s);
        s->voice = NULL;
        s->voice_rate = rate;
        if (rate >= HAL2_MIN_RATE) {
            s->voice = audio_be_open_out(s->audio_be, NULL, "sgi-hal2", s,
                                         hal2_voice_callback, &as);
        }
        /* the new one first, so that the host's stream stays open */
        audio_be_close_out(s->audio_be, old);
    }
    if (s->voice && !s->voice_on) {
        s->voice_on = true;
        audio_be_set_active_out(s->audio_be, s->voice, true);
    }
}

/* 32768 * 10 ^ (-1.5 * step / 20) */
static const uint16_t atten_q15[32] = {
    32768, 27571, 23198, 19519, 16423, 13818, 11627,  9783,
     8231,  6925,  5827,  4903,  4125,  3471,  2920,  2457,
     2068,  1740,  1464,  1232,  1036,   872,   734,   617,
      519,   437,   368,   309,   260,   219,   184,   155,
};

static int16_t hal2_scale(int16_t sample, unsigned atten, uint8_t volume)
{
    return (int64_t)sample * (atten_q15[atten] * volume) / (32768 * 255);
}

static void hal2_play(SGIHAL2State *s, int16_t l, int16_t r)
{
    const uint16_t *ctrl2 = &s->ctrl[UNIT_CODEC_A][1];
    uint32_t pos;

    if (!s->voice) {
        return;
    }
    if (s->ring_len >= HAL2_RING_HIGH(s->voice_rate)) {
        /* the host is slower than the guest, or does not play at all */
        uint32_t drop = s->ring_len - HAL2_PREBUFFER(s->voice_rate);

        trace_sgi_hal2_overrun(drop);
        s->ring_pos = (s->ring_pos + drop) % HAL2_RING;
        s->ring_len -= drop;
    }
    if (ctrl2[0] & CTRL2_MUTE) {
        l = r = 0;
    }
    pos = (s->ring_pos + s->ring_len) % HAL2_RING;
    s->ring[pos][0] = hal2_scale(l, CTRL2_ATTEN_L(ctrl2[1]), s->volume[1]);
    s->ring[pos][1] = hal2_scale(r, CTRL2_ATTEN_R(ctrl2[1]), s->volume[0]);
    s->ring_len++;
}

/* ---- the DMA engines ---- */

/*
 * A clock generator adds the increment on each master clock, and ticks and
 * takes the modulus off when the sum gets to it. Software writes the modulus
 * as increment - modulus - 1. A modulus of 0 ticks on every master clock.
 */
static uint32_t hal2_bres_rate(const uint16_t *bres)
{
    /* 2 is the clock of the AES receiver, which is not modelled */
    uint32_t master = bres[0] == 1 ? 44100 : 48000;
    uint32_t inc = bres[1];
    uint32_t mod = (inc - bres[2] - 1) & 0xffff;

    return mod == 0 || inc >= mod ? master : master * inc / mod;
}

static uint32_t hal2_engine_rate(SGIHAL2State *s, int n)
{
    uint16_t ctrl1 = s->ctrl[engine_unit[n]][0];
    unsigned clock = CTRL1_CLOCK(ctrl1);

    if (!(s->global[GLOBAL_ENABLE] & (1 << (engine_unit[n] - 1))) ||
        (s->idle & (1 << CTRL1_CHAN(ctrl1)))) {
        return 0;
    }
    if (clock) {
        return hal2_bres_rate(s->bres[clock]);
    }
    if (n == HAL2_AES_RX) {
        /* IRIX gives it no generator: it runs from the incoming signal */
        return s->engine[HAL2_AES_TX].rate ?: 48000;
    }
    return 0;
}

/* Start, stop or change the speed of the engines after a change */
static void hal2_update(SGIHAL2State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool any = false;

    for (int n = 0; n < HAL2_ENGINES; n++) {
        HAL2Engine *e = &s->engine[n];
        uint32_t rate = hal2_engine_rate(s, n);

        any |= rate != 0;
        if (rate == e->rate) {
            continue;
        }
        trace_sgi_hal2_engine(n, CTRL1_CHAN(s->ctrl[engine_unit[n]][0]),
                              CTRL1_MODE(s->ctrl[engine_unit[n]][0]), rate);
        if (!e->rate) {
            if (n == HAL2_CODEC_A) {
                s->polls = 0;
                s->feeding = s->feeding && s->ring_len;
            } else if (n == HAL2_AES_RX) {
                s->loop_len = 0;
            }
        }
        e->rate = rate;
        e->start = now;
        e->last = now;
        e->done = 0;
    }
    if (!any) {
        timer_del(s->timer);
    } else if (!timer_pending(s->timer)) {
        timer_mod(s->timer, now + HAL2_PERIOD_NS);
    }
}

/* One word through the engine's channel, false if that has stopped */
static bool hal2_dma(SGIHAL2State *s, int n, uint16_t *val, bool to_mem)
{
    int chan = CTRL1_CHAN(s->ctrl[engine_unit[n]][0]);
    uint32_t v = *val;

    if ((s->idle & (1 << chan)) || !s->dma ||
        !s->dma(s->dma_opaque, chan, &v, to_mem)) {
        s->idle |= 1 << chan;
        return false;
    }
    *val = v;
    return true;
}

static bool hal2_frame_codec_a(SGIHAL2State *s, unsigned mode)
{
    uint16_t l = 0, r, rear = 0;
    bool more;

    if (!hal2_dma(s, HAL2_CODEC_A, &l, false)) {
        return false;
    }
    r = l;
    more = mode == MODE_MONO || hal2_dma(s, HAL2_CODEC_A, &r, false);
    if (more && mode == MODE_QUAD) {
        /* the back speakers, which have no voice */
        more = hal2_dma(s, HAL2_CODEC_A, &rear, false) &&
               hal2_dma(s, HAL2_CODEC_A, &rear, false);
    }
    hal2_play(s, l, r);
    return more;
}

/* Nothing is plugged into codec B: it records silence */
static bool hal2_frame_codec_b(SGIHAL2State *s, unsigned mode)
{
    unsigned words;

    if (!mode) {
        mode = s->isr & ISR_CODEC_MODE ? MODE_QUAD : MODE_STEREO;
    }
    words = mode == MODE_MONO ? 1 : mode == MODE_QUAD ? 4 : 2;
    while (words--) {
        uint16_t val = 0;

        if (!hal2_dma(s, HAL2_CODEC_B, &val, true)) {
            return false;
        }
    }
    return true;
}

/* The AES output is wired to the AES input */
static bool hal2_frame_aes_tx(SGIHAL2State *s, unsigned mode)
{
    uint16_t l = 0, r;
    uint32_t pos;
    bool more;

    if (!hal2_dma(s, HAL2_AES_TX, &l, false)) {
        return false;
    }
    r = l;
    more = mode == MODE_MONO || hal2_dma(s, HAL2_AES_TX, &r, false);
    if (s->engine[HAL2_AES_RX].rate) {
        if (s->loop_len == HAL2_LOOP) {
            s->loop_pos = (s->loop_pos + 1) % HAL2_LOOP;
            s->loop_len--;
        }
        pos = (s->loop_pos + s->loop_len) % HAL2_LOOP;
        s->loop[pos][0] = l;
        s->loop[pos][1] = r;
        s->loop_len++;
    }
    return more;
}

static bool hal2_frame_aes_rx(SGIHAL2State *s, unsigned mode)
{
    uint16_t l = 0, r = 0;

    if (s->loop_len) {
        l = s->loop[s->loop_pos][0];
        r = s->loop[s->loop_pos][1];
        s->loop_pos = (s->loop_pos + 1) % HAL2_LOOP;
        s->loop_len--;
    }
    return hal2_dma(s, HAL2_AES_RX, &l, true) &&
           (mode == MODE_MONO || hal2_dma(s, HAL2_AES_RX, &r, true));
}

static bool hal2_frame(SGIHAL2State *s, int n)
{
    unsigned mode = CTRL1_MODE(s->ctrl[engine_unit[n]][0]);

    switch (n) {
    case HAL2_CODEC_A:
        s->moved++;
        return hal2_frame_codec_a(s, mode);
    case HAL2_CODEC_B:
        return hal2_frame_codec_b(s, mode);
    case HAL2_AES_TX:
        return hal2_frame_aes_tx(s, mode);
    default:
        return hal2_frame_aes_rx(s, mode);
    }
}

/* How many frames codec A may still read before the guest looks again */
static uint64_t hal2_poll_room(SGIHAL2State *s, int64_t now, uint32_t rate)
{
    uint64_t ahead = s->moved - s->polled;

    if (s->polls < HAL2_POLLS || now - s->last_poll > HAL2_POLL_LOST_NS) {
        return UINT64_MAX;
    }
    return ahead < HAL2_AHEAD(rate) ? HAL2_AHEAD(rate) - ahead : 0;
}

/* Move the frames that are due */
static void hal2_run(SGIHAL2State *s, int n, int64_t now)
{
    HAL2Engine *e = &s->engine[n];
    uint32_t rate = e->rate;
    uint64_t due, most;

    if (!rate || s->busy) {
        return;
    }
    due = muldiv64(now - e->start, rate, NANOSECONDS_PER_SECOND) - e->done;
    most = muldiv64(HAL2_BACKLOG_NS, rate, NANOSECONDS_PER_SECOND);
    if (due > most) {
        trace_sgi_hal2_late(n, due - most);
        e->done += due - most;
        due = most;
    }
    most = muldiv64(MIN(now - e->last, HAL2_SLICE_NS), rate * 5 / 4,
                    NANOSECONDS_PER_SECOND) + 1;
    due = MIN(due, most);
    if (n == HAL2_CODEC_A) {
        due = MIN(due, hal2_poll_room(s, now, rate));
    }
    e->last = now;
    if (!due) {
        return;
    }

    if (n == HAL2_CODEC_A) {
        hal2_voice_start(s, rate);
    }
    /*
     * The DMA function may stop the channel, and so change e->rate. A wild
     * buffer address may also lead it back to the registers here.
     */
    s->busy = true;
    while (due-- && e->rate == rate) {
        e->done++;
        if (!hal2_frame(s, n)) {
            break;
        }
    }
    s->busy = false;
    hal2_update(s);
}

static void hal2_tick(void *opaque)
{
    SGIHAL2State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (int n = 0; n < HAL2_ENGINES; n++) {
        hal2_run(s, n, now);
    }
    hal2_update(s);
}

void sgi_hal2_set_dma(DeviceState *dev, SGIHAL2DMAFunc fn, void *opaque)
{
    SGIHAL2State *s = SGI_HAL2(dev);

    s->dma = fn;
    s->dma_opaque = opaque;
}

void sgi_hal2_dma_kick(DeviceState *dev, int chan, bool active)
{
    SGIHAL2State *s = SGI_HAL2(dev);

    trace_sgi_hal2_kick(chan, active);
    s->idle = deposit32(s->idle, chan, 1, !active);
    hal2_update(s);
}

void sgi_hal2_dma_sync(DeviceState *dev, int chan)
{
    SGIHAL2State *s = SGI_HAL2(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->busy) {
        return;
    }
    for (int n = 0; n < HAL2_ENGINES; n++) {
        if (!s->engine[n].rate ||
            CTRL1_CHAN(s->ctrl[engine_unit[n]][0]) != chan) {
            continue;
        }
        if (n == HAL2_AES_RX) {
            hal2_run(s, HAL2_AES_TX, now);
        }
        hal2_run(s, n, now);
        if (n == HAL2_CODEC_A) {
            if (now - s->last_poll < HAL2_POLL_NS) {
                s->polls = MIN(s->polls + 1, HAL2_POLLS_MAX);
            } else {
                s->polls -= MIN(s->polls, HAL2_POLLS);
            }
            s->last_poll = now;
            s->polled = s->moved;
        }
    }
}

/* ---- registers ---- */

/*
 * The Unix timer: microseconds in the low 20 bits, tenths of them in the
 * next four, seconds in the upper two words.
 */
static void hal2_utime_read(SGIHAL2State *s, uint16_t *w)
{
    uint64_t t = s->utime +
        (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->utime_set) / 100;
    uint32_t sec = t / 10000000;
    uint32_t us = t % 10000000 / 10;

    w[0] = us;
    w[1] = us >> 16 | t % 10 << 4;
    w[2] = sec;
    w[3] = sec >> 16;
}

static void hal2_utime_write(SGIHAL2State *s, const uint16_t *w)
{
    s->utime = (w[2] | (uint64_t)w[3] << 16) * 10000000 +
               (w[0] | (w[1] & 0xf) << 16) * 10 + ((w[1] >> 4) & 0xf);
    s->utime_set = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* The words of the indirect register that iar names, or NULL */
static uint16_t *hal2_indirect(SGIHAL2State *s, uint16_t iar, unsigned *words)
{
    unsigned num = IAR_NUM(iar), param = IAR_PARAM(iar);
    uint16_t *reg;

    switch (IAR_TYPE(iar)) {
    case TYPE_GLOBAL:
        *words = 1;
        return &s->global[param];
    case TYPE_DMA:
        if (num < 1 || num >= UNITS) {
            return NULL;
        }
        reg = s->ctrl[num];
        break;
    case TYPE_BRES:
        if (num < 1 || num > 3) {
            return NULL;
        }
        reg = s->bres[num];
        break;
    default:
        return NULL;
    }
    if (param != 1 && param != 2) {
        return NULL;
    }
    *words = param;
    return &reg[param - 1];
}

static void hal2_iar_write(SGIHAL2State *s, uint16_t iar)
{
    unsigned words = 0;
    uint16_t utime[4];
    uint16_t *reg;

    s->iar = iar;
    if (IAR_TYPE(iar) == TYPE_UTIME) {
        if (!(iar & IAR_READ)) {
            hal2_utime_write(s, s->idr);
            return;
        }
        hal2_utime_read(s, utime);
        reg = utime;
        words = 4;
    } else {
        reg = hal2_indirect(s, iar, &words);
    }
    if (!reg) {
        qemu_log_mask(LOG_UNIMP, "sgi-hal2: no indirect register 0x%04x\n",
                      iar);
        return;
    }

    if (iar & IAR_READ) {
        /* the word asked for goes to IDR0; after word 0 come the others */
        if (IAR_WORD(iar) == 0) {
            memcpy(s->idr, reg, words * sizeof(*reg));
        } else if (IAR_WORD(iar) < words) {
            s->idr[0] = reg[IAR_WORD(iar)];
        }
        trace_sgi_hal2_indirect_read(iar, s->idr[0], s->idr[1]);
    } else {
        trace_sgi_hal2_indirect_write(iar, s->idr[0], s->idr[1]);
        memcpy(reg, s->idr, words * sizeof(*reg));
        hal2_update(s);
    }
}

static void hal2_chip_reset(SGIHAL2State *s)
{
    memset(s->global, 0, sizeof(s->global));
    memset(s->ctrl, 0, sizeof(s->ctrl));
    for (int i = 0; i < ARRAY_SIZE(s->bres); i++) {
        s->bres[i][0] = 1;
        s->bres[i][1] = 1;
        s->bres[i][2] = 0xffff;
    }
    s->utime = 0;
    s->utime_set = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void hal2_isr_write(SGIHAL2State *s, uint16_t val)
{
    s->isr = val & ISR_WRITABLE;
    if (!(val & ISR_GLOBAL_RESET_N)) {
        hal2_chip_reset(s);
    } else if (!(val & ISR_CODEC_RESET_N)) {
        s->global[GLOBAL_ENABLE] = 0;
        memset(s->ctrl, 0, sizeof(s->ctrl));
    }
    hal2_update(s);
}

static uint64_t hal2_read(void *opaque, hwaddr addr, unsigned size)
{
    SGIHAL2State *s = opaque;
    uint32_t val = 0;

    if (addr >= AES_BASE) {
        unsigned reg = (addr >> 2) % ARRAY_SIZE(s->aes);

        val = s->aes[reg];
        if (reg == AES_RX_SR2) {
            /* there is a signal only while the transmitter plays */
            val = s->engine[HAL2_AES_TX].rate ? 0 : AES_RX_SR2_UNLOCKED;
        }
    } else {
        switch (addr & 0xf0) {
        case HAL2_ISR:
            val = s->isr;
            break;
        case HAL2_REV:
            val = REV_VALUE;
            break;
        case HAL2_IAR:
            val = s->iar;
            break;
        case HAL2_IDR0:
        case HAL2_IDR1:
        case HAL2_IDR2:
        case HAL2_IDR3:
            val = s->idr[(addr >> 4) & 3];
            break;
        }
        if (size == 1) {
            val = extract32(val, addr & 1 ? 0 : 8, 8);
        }
    }
    trace_sgi_hal2_read(addr, size, val);
    return val;
}

static void hal2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SGIHAL2State *s = opaque;

    trace_sgi_hal2_write(addr, size, val);
    if (addr >= AES_BASE) {
        s->aes[(addr >> 2) % ARRAY_SIZE(s->aes)] = val;
        return;
    }
    if (size == 1) {
        qemu_log_mask(LOG_GUEST_ERROR, "sgi-hal2: byte write to a 16-bit "
                      "register, 0x%02x\n", (unsigned)addr);
        return;
    }
    switch (addr & 0xf0) {
    case HAL2_ISR:
        hal2_isr_write(s, val);
        break;
    case HAL2_IAR:
        hal2_iar_write(s, val);
        break;
    case HAL2_IDR0:
    case HAL2_IDR1:
    case HAL2_IDR2:
    case HAL2_IDR3:
        s->idr[(addr >> 4) & 3] = val;
        break;
    }
}

static const MemoryRegionOps hal2_ops = {
    .read = hal2_read,
    .write = hal2_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t hal2_volume_read(void *opaque, hwaddr addr, unsigned size)
{
    SGIHAL2State *s = opaque;

    addr &= ~3;
    return addr <= VOLUME_LEFT ? s->volume[addr / 4] : 0;
}

static void hal2_volume_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    SGIHAL2State *s = opaque;

    addr &= ~3;
    if (addr <= VOLUME_LEFT) {
        trace_sgi_hal2_volume(addr == VOLUME_LEFT ? "left" : "right",
                              (uint8_t)val);
        s->volume[addr / 4] = val;
    }
}

static const MemoryRegionOps hal2_volume_ops = {
    .read = hal2_volume_read,
    .write = hal2_volume_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- device ---- */

static void hal2_reset_hold(Object *obj, ResetType type)
{
    SGIHAL2State *s = SGI_HAL2(obj);

    s->isr = 0;
    s->iar = 0;
    memset(s->idr, 0, sizeof(s->idr));
    hal2_chip_reset(s);
    memset(s->aes, 0, sizeof(s->aes));
    /* full, until the guest sets it */
    memset(s->volume, 0xff, sizeof(s->volume));
    s->idle = 0;
    hal2_update(s);
    s->polls = 0;
    hal2_voice_stop(s);
}

static int hal2_post_load(void *opaque, int version_id)
{
    SGIHAL2State *s = opaque;

    hal2_voice_stop(s);
    s->loop_len = 0;
    return 0;
}

static const VMStateDescription vmstate_hal2_engine = {
    .name = "sgi-hal2/engine",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(rate, HAL2Engine),
        VMSTATE_INT64(start, HAL2Engine),
        VMSTATE_INT64(last, HAL2Engine),
        VMSTATE_UINT64(done, HAL2Engine),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hal2 = {
    .name = "sgi-hal2",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = hal2_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(isr, SGIHAL2State),
        VMSTATE_UINT16(iar, SGIHAL2State),
        VMSTATE_UINT16_ARRAY(idr, SGIHAL2State, 4),
        VMSTATE_UINT16_ARRAY(global, SGIHAL2State, 4),
        VMSTATE_UINT16_2DARRAY(ctrl, SGIHAL2State, UNITS, 3),
        VMSTATE_UINT16_2DARRAY(bres, SGIHAL2State, 4, 3),
        VMSTATE_UINT64(utime, SGIHAL2State),
        VMSTATE_INT64(utime_set, SGIHAL2State),
        VMSTATE_UINT8_ARRAY(aes, SGIHAL2State, 64),
        VMSTATE_UINT8_ARRAY(volume, SGIHAL2State, 2),
        VMSTATE_STRUCT_ARRAY(engine, SGIHAL2State, HAL2_ENGINES, 1,
                             vmstate_hal2_engine, HAL2Engine),
        VMSTATE_UINT8(idle, SGIHAL2State),
        VMSTATE_UINT64(moved, SGIHAL2State),
        VMSTATE_UINT64(polled, SGIHAL2State),
        VMSTATE_INT64(last_poll, SGIHAL2State),
        VMSTATE_UINT32(polls, SGIHAL2State),
        VMSTATE_TIMER_PTR(timer, SGIHAL2State),
        VMSTATE_END_OF_LIST()
    }
};

static void hal2_realize(DeviceState *dev, Error **errp)
{
    SGIHAL2State *s = SGI_HAL2(dev);

    if (s->audio_be) {
        if (!audio_be_check(&s->audio_be, errp)) {
            return;
        }
    } else {
        Error *err = NULL;

        /* without a usable default the DMA runs and nobody hears it */
        if (!audio_be_check(&s->audio_be, &err)) {
            error_free(err);
            s->audio_be = NULL;
        }
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hal2_tick, s);
}

static void hal2_init(Object *obj)
{
    SGIHAL2State *s = SGI_HAL2(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->regs_mr, obj, &hal2_ops, s, "sgi-hal2", 0x800);
    sysbus_init_mmio(sbd, &s->regs_mr);
    memory_region_init_io(&s->volume_mr, obj, &hal2_volume_ops, s,
                          "sgi-hal2-volume", 0x400);
    sysbus_init_mmio(sbd, &s->volume_mr);
}

static const Property hal2_properties[] = {
    DEFINE_AUDIO_PROPERTIES(SGIHAL2State, audio_be),
};

static void hal2_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "SGI HAL2 audio";
    dc->realize = hal2_realize;
    dc->vmsd = &vmstate_hal2;
    rc->phases.hold = hal2_reset_hold;
    device_class_set_props(dc, hal2_properties);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
}

static const TypeInfo hal2_types[] = {
    {
        .name = TYPE_SGI_HAL2,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SGIHAL2State),
        .instance_init = hal2_init,
        .class_init = hal2_class_init,
    },
};

DEFINE_TYPES(hal2_types)
