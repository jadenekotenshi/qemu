/*
 * QEMU Crystal CS4231 audio chip emulation
 *
 * Copyright (c) 2006 Fabrice Bellard
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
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
 */

#include "qemu/osdep.h"
#include "hw/audio/model.h"
#include "qemu/audio.h"
#include "hw/core/irq.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qom/object.h"

/*
  Missing features:
  Loopback
  Timer
  ADPCM
  More...
*/

#define DEBUG 0
/* #define DEBUG_XLAW */

static struct {
    int aci_counter;
} conf = {1};

#define dolog(fmt, ...) do { \
        if (DEBUG) { \
            error_report("cs4231a: " fmt, ##__VA_ARGS__); \
        } \
    } while (0)

#define lwarn(fmt, ...) warn_report("cs4231a: " fmt, ##__VA_ARGS__)
#define lerr(fmt, ...) error_report("cs4231a: " fmt, ##__VA_ARGS__)

#define CS_REGS 16
#define CS_DREGS 32

/* The capture clock: ticks every 10 ms, handed to DMA in 10 steps */
#define CS_CAP_TICK_NS (10 * 1000000LL)
#define CS_CAP_STEPS   10
#define CS_CAP_BLOCK   2048     /* bytes: more than a tick at 48 kHz stereo 16-bit */
#define CS_CAP_FIFO    8192     /* codec capture FIFO size in bytes */

#define TYPE_CS4231A "cs4231a"
typedef struct CSState CSState;
DECLARE_INSTANCE_CHECKER(CSState, CS4231A,
                         TYPE_CS4231A)

struct CSState {
    ISADevice dev;
    AudioBackend *audio_be;
    MemoryRegion ioports;
    qemu_irq pic;
    uint32_t regs[CS_REGS];
    uint8_t dregs[CS_DREGS];
    /*
     * The base count holds the number of samples less one, and one-shot
     * DMA stops at terminal count, as the datasheet has it. Off by default;
     * the BeBox turns it on.
     */
    bool exact_dma;
    uint32_t irq;
    uint32_t dma;
    int32_t dma_capture;
    uint32_t port;
    IsaDma *isa_dma;
    IsaDma *isa_cdma;
    IsaDma *cap_dma;
    int cap_dmach;
    int shift;
    int cshift;
    int cfmt;
    int cchannels;
    int cfreq;
    uint32_t in_cfg;
    int dma_running;
    int cdma_running;
    int audio_free;
    int transferred;
    int ctransferred;
    int aci_counter;
    bool in_failed;
    bool cap_running;
    uint64_t cap_ticks;
    uint64_t cap_frames;
    int64_t cap_tick_at;
    int cap_step;
    uint32_t cap_len;
    uint32_t cap_done;
    uint8_t cap_block[CS_CAP_BLOCK];
    uint8_t cap_fifo[CS_CAP_FIFO];
    uint32_t cap_fifo_pos;
    uint32_t cap_count;
    SWVoiceOut *voice;
    SWVoiceIn *voice_in;
    QEMUTimer *cap_timer;
    const int16_t *tab;
};

#define MODE2 (1 << 6)
#define MCE (1 << 6)
#define PMCE (1 << 4)
#define CMCE (1 << 5)
#define TE (1 << 6)
#define PEN (1 << 0)
#define CEN (1 << 1)
#define SDC (1 << 2)
#define CPIO (1 << 7)
#define INT (1 << 0)
#define IEN (1 << 1)
#define PPIO (1 << 6)
#define PI (1 << 4)
#define CI (1 << 5)
#define TI (1 << 6)
#define TRD (1 << 5)      /* R0: DMA transfers stop while INT is set */
#define CRDY (1 << 5)     /* R2: capture data available */
#define SER (1 << 4)      /* R2: sample error */
#define CO (1 << 2)       /* I24: capture overrun */
#define COR (1 << 7)      /* I11: capture overrun */

enum {
    Index_Address,
    Index_Data,
    Status,
    PIO_Data
};

enum {
    Left_ADC_Input_Control,
    Right_ADC_Input_Control,
    Left_AUX1_Input_Control,
    Right_AUX1_Input_Control,
    Left_AUX2_Input_Control,
    Right_AUX2_Input_Control,
    Left_DAC_Output_Control,
    Right_DAC_Output_Control,
    FS_And_Playback_Data_Format,
    Interface_Configuration,
    Pin_Control,
    Error_Status_And_Initialization,
    MODE_And_ID,
    Loopback_Control,
    Playback_Upper_Base_Count,
    Playback_Lower_Base_Count,
    Alternate_Feature_Enable_I,
    Alternate_Feature_Enable_II,
    Left_Line_Input_Control,
    Right_Line_Input_Control,
    Timer_Low_Base,
    Timer_High_Base,
    RESERVED,
    Alternate_Feature_Enable_III,
    Alternate_Feature_Status,
    Version_Chip_ID,
    Mono_Input_And_Output_Control,
    RESERVED_2,
    Capture_Data_Format,
    RESERVED_3,
    Capture_Upper_Base_Count,
    Capture_Lower_Base_Count
};

static const int freqs[2][8] = {
    { 8000, 16000, 27420, 32000,    -1,    -1, 48000, 9000 },
    { 5510, 11025, 18900, 22050, 37800, 44100, 33075, 6620 }
};

/* Tables courtesy http://hazelware.luggle.com/tutorials/mulawcompression.html */
static const int16_t MuLawDecompressTable[256] =
{
     -32124,-31100,-30076,-29052,-28028,-27004,-25980,-24956,
     -23932,-22908,-21884,-20860,-19836,-18812,-17788,-16764,
     -15996,-15484,-14972,-14460,-13948,-13436,-12924,-12412,
     -11900,-11388,-10876,-10364, -9852, -9340, -8828, -8316,
      -7932, -7676, -7420, -7164, -6908, -6652, -6396, -6140,
      -5884, -5628, -5372, -5116, -4860, -4604, -4348, -4092,
      -3900, -3772, -3644, -3516, -3388, -3260, -3132, -3004,
      -2876, -2748, -2620, -2492, -2364, -2236, -2108, -1980,
      -1884, -1820, -1756, -1692, -1628, -1564, -1500, -1436,
      -1372, -1308, -1244, -1180, -1116, -1052,  -988,  -924,
       -876,  -844,  -812,  -780,  -748,  -716,  -684,  -652,
       -620,  -588,  -556,  -524,  -492,  -460,  -428,  -396,
       -372,  -356,  -340,  -324,  -308,  -292,  -276,  -260,
       -244,  -228,  -212,  -196,  -180,  -164,  -148,  -132,
       -120,  -112,  -104,   -96,   -88,   -80,   -72,   -64,
        -56,   -48,   -40,   -32,   -24,   -16,    -8,     0,
      32124, 31100, 30076, 29052, 28028, 27004, 25980, 24956,
      23932, 22908, 21884, 20860, 19836, 18812, 17788, 16764,
      15996, 15484, 14972, 14460, 13948, 13436, 12924, 12412,
      11900, 11388, 10876, 10364,  9852,  9340,  8828,  8316,
       7932,  7676,  7420,  7164,  6908,  6652,  6396,  6140,
       5884,  5628,  5372,  5116,  4860,  4604,  4348,  4092,
       3900,  3772,  3644,  3516,  3388,  3260,  3132,  3004,
       2876,  2748,  2620,  2492,  2364,  2236,  2108,  1980,
       1884,  1820,  1756,  1692,  1628,  1564,  1500,  1436,
       1372,  1308,  1244,  1180,  1116,  1052,   988,   924,
        876,   844,   812,   780,   748,   716,   684,   652,
        620,   588,   556,   524,   492,   460,   428,   396,
        372,   356,   340,   324,   308,   292,   276,   260,
        244,   228,   212,   196,   180,   164,   148,   132,
        120,   112,   104,    96,    88,    80,    72,    64,
         56,    48,    40,    32,    24,    16,     8,     0
};

static const int16_t ALawDecompressTable[256] =
{
     -5504, -5248, -6016, -5760, -4480, -4224, -4992, -4736,
     -7552, -7296, -8064, -7808, -6528, -6272, -7040, -6784,
     -2752, -2624, -3008, -2880, -2240, -2112, -2496, -2368,
     -3776, -3648, -4032, -3904, -3264, -3136, -3520, -3392,
     -22016,-20992,-24064,-23040,-17920,-16896,-19968,-18944,
     -30208,-29184,-32256,-31232,-26112,-25088,-28160,-27136,
     -11008,-10496,-12032,-11520,-8960, -8448, -9984, -9472,
     -15104,-14592,-16128,-15616,-13056,-12544,-14080,-13568,
     -344,  -328,  -376,  -360,  -280,  -264,  -312,  -296,
     -472,  -456,  -504,  -488,  -408,  -392,  -440,  -424,
     -88,   -72,   -120,  -104,  -24,   -8,    -56,   -40,
     -216,  -200,  -248,  -232,  -152,  -136,  -184,  -168,
     -1376, -1312, -1504, -1440, -1120, -1056, -1248, -1184,
     -1888, -1824, -2016, -1952, -1632, -1568, -1760, -1696,
     -688,  -656,  -752,  -720,  -560,  -528,  -624,  -592,
     -944,  -912,  -1008, -976,  -816,  -784,  -880,  -848,
      5504,  5248,  6016,  5760,  4480,  4224,  4992,  4736,
      7552,  7296,  8064,  7808,  6528,  6272,  7040,  6784,
      2752,  2624,  3008,  2880,  2240,  2112,  2496,  2368,
      3776,  3648,  4032,  3904,  3264,  3136,  3520,  3392,
      22016, 20992, 24064, 23040, 17920, 16896, 19968, 18944,
      30208, 29184, 32256, 31232, 26112, 25088, 28160, 27136,
      11008, 10496, 12032, 11520, 8960,  8448,  9984,  9472,
      15104, 14592, 16128, 15616, 13056, 12544, 14080, 13568,
      344,   328,   376,   360,   280,   264,   312,   296,
      472,   456,   504,   488,   408,   392,   440,   424,
      88,    72,   120,   104,    24,     8,    56,    40,
      216,   200,   248,   232,   152,   136,   184,   168,
      1376,  1312,  1504,  1440,  1120,  1056,  1248,  1184,
      1888,  1824,  2016,  1952,  1632,  1568,  1760,  1696,
      688,   656,   752,   720,   560,   528,   624,   592,
      944,   912,  1008,   976,   816,   784,   880,   848
};

static void cs_update_irq (CSState *s);
static void cs_cap_release_dreq (CSState *s);

static void cs4231a_reset (DeviceState *dev)
{
    CSState *s = CS4231A (dev);

    s->cap_running = false;
    timer_del(s->cap_timer);
    cs_cap_release_dreq(s);
    s->cap_dma = s->isa_cdma;
    s->cap_dmach = s->dma_capture;
    if (s->audio_be) {
        audio_be_set_active_in(s->audio_be, s->voice_in, false);
    }
    s->cdma_running = 0;
    s->ctransferred = 0;
    s->in_failed = false;
    s->in_cfg = 0;
    s->cap_ticks = 0;
    s->cap_frames = 0;
    s->cap_step = 0;
    s->cap_len = 0;
    s->cap_done = 0;
    s->cap_count = 0;
    s->cap_fifo_pos = 0;

    s->regs[Index_Address] = 0x40;
    s->regs[Index_Data]    = 0x00;
    s->regs[Status]        = 0x00;
    s->regs[PIO_Data]      = 0x00;

    s->dregs[Left_ADC_Input_Control]          = 0x00;
    s->dregs[Right_ADC_Input_Control]         = 0x00;
    s->dregs[Left_AUX1_Input_Control]         = 0x88;
    s->dregs[Right_AUX1_Input_Control]        = 0x88;
    s->dregs[Left_AUX2_Input_Control]         = 0x88;
    s->dregs[Right_AUX2_Input_Control]        = 0x88;
    s->dregs[Left_DAC_Output_Control]         = 0x80;
    s->dregs[Right_DAC_Output_Control]        = 0x80;
    s->dregs[FS_And_Playback_Data_Format]     = 0x00;
    s->dregs[Interface_Configuration]         = 0x08;
    s->dregs[Pin_Control]                     = 0x00;
    s->dregs[Error_Status_And_Initialization] = 0x00;
    s->dregs[MODE_And_ID]                     = 0x8a;
    s->dregs[Loopback_Control]                = 0x00;
    s->dregs[Playback_Upper_Base_Count]       = 0x00;
    s->dregs[Playback_Lower_Base_Count]       = 0x00;
    s->dregs[Alternate_Feature_Enable_I]      = 0x00;
    s->dregs[Alternate_Feature_Enable_II]     = 0x00;
    s->dregs[Left_Line_Input_Control]         = 0x88;
    s->dregs[Right_Line_Input_Control]        = 0x88;
    s->dregs[Timer_Low_Base]                  = 0x00;
    s->dregs[Timer_High_Base]                 = 0x00;
    s->dregs[RESERVED]                        = 0x00;
    s->dregs[Alternate_Feature_Enable_III]    = 0x00;
    s->dregs[Alternate_Feature_Status]        = 0x00;
    s->dregs[Version_Chip_ID]                 = 0xa0;
    s->dregs[Mono_Input_And_Output_Control]   = 0xa0;
    s->dregs[RESERVED_2]                      = 0x00;
    s->dregs[Capture_Data_Format]             = 0x00;
    s->dregs[RESERVED_3]                      = 0x00;
    s->dregs[Capture_Upper_Base_Count]        = 0x00;
    s->dregs[Capture_Lower_Base_Count]        = 0x00;
    cs_update_irq (s);
}

static void cs_audio_callback (void *opaque, int free)
{
    CSState *s = opaque;
    s->audio_free = free;
}

static void cs_reset_voices (CSState *s, uint32_t val)
{
    int xtal;
    struct audsettings as;
    IsaDmaClass *k = ISADMA_GET_CLASS(s->isa_dma);

#ifdef DEBUG_XLAW
    if (val == 0 || val == 32)
        val = (1 << 4) | (1 << 5);
#endif

    xtal = val & 1;
    as.freq = freqs[xtal][(val >> 1) & 7];

    if (as.freq == -1) {
        lerr("unsupported frequency (val=0x%x)", val);
        goto error;
    }

    as.nchannels = (val & (1 << 4)) ? 2 : 1;
    as.big_endian = false;
    s->tab = NULL;

    switch ((val >> 5) & ((s->dregs[MODE_And_ID] & MODE2) ? 7 : 3)) {
    case 0:
        as.fmt = AUDIO_FORMAT_U8;
        s->shift = as.nchannels == 2;
        break;

    case 1:
        s->tab = MuLawDecompressTable;
        goto x_law;
    case 3:
        s->tab = ALawDecompressTable;
    x_law:
        as.fmt = AUDIO_FORMAT_S16;
        as.big_endian = HOST_BIG_ENDIAN;
        s->shift = as.nchannels == 2;
        break;

    case 6:
        as.big_endian = true;
        /* fall through */
    case 2:
        as.fmt = AUDIO_FORMAT_S16;
        s->shift = as.nchannels;
        break;

    case 7:
    case 4:
        lerr("attempt to use reserved format value (0x%x)", val);
        goto error;

    case 5:
        lerr("ADPCM 4 bit IMA compatible format is not supported");
        goto error;
    }

    s->voice = audio_be_open_out(
        s->audio_be,
        s->voice,
        "cs4231a",
        s,
        cs_audio_callback,
        &as
        );

    if (s->dregs[Interface_Configuration] & PEN) {
        if (!s->dma_running) {
            k->hold_DREQ(s->isa_dma, s->dma);
            audio_be_set_active_out(s->audio_be, s->voice, 1);
            s->transferred = 0;
        }
        s->dma_running = 1;
    }
    else {
        if (s->dma_running) {
            k->release_DREQ(s->isa_dma, s->dma);
            audio_be_set_active_out(s->audio_be, s->voice, 0);
        }
        s->dma_running = 0;
    }
    return;

 error:
    if (s->dma_running) {
        k->release_DREQ(s->isa_dma, s->dma);
        audio_be_set_active_out(s->audio_be, s->voice, 0);
    }
}

/* G.711 encoders, after Sun's public domain g711.c */
static uint8_t cs_seg (int v, const int *end)
{
    uint8_t seg;

    for (seg = 0; seg < 8 && v > end[seg]; seg++) {
        /* find the segment */
    }
    return seg;
}

static uint8_t cs_enc_ulaw (int16_t pcm)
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
    v = MIN (v, 8159) + 0x21;
    seg = cs_seg (v, end);
    if (seg >= 8) {
        return 0x7f ^ mask;
    }
    return ((seg << 4) | ((v >> (seg + 1)) & 0x0f)) ^ mask;
}

static uint8_t cs_enc_alaw (int16_t pcm)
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
    seg = cs_seg (v, end);
    if (seg >= 8) {
        return 0x7f ^ mask;
    }
    aval = seg << 4;
    aval |= seg < 2 ? (v >> 1) & 0x0f : (v >> seg) & 0x0f;
    return aval ^ mask;
}

/* The input gain in 1/256: 256 * 10^(1.5 * gain / 20) */
static const uint16_t cs_in_gain_q8[16] = {
    256, 304, 362, 430, 511, 607, 722, 858,
    1019, 1211, 1440, 1711, 2033, 2417, 2872, 3414,
};

static int32_t cs_in_factor (uint8_t adc)
{
    int32_t g = cs_in_gain_q8[adc & 0x0f];

    if ((adc >> 6) == 2 && (adc & 0x20)) { /* microphone with MGE */
        g *= 10;
    }
    return g;
}

/* I0 and I1's gain on recorded samples (mono: I0's) */
static void cs_in_gain (CSState *s, int channels, int16_t *pcm, uint32_t frames)
{
    int32_t g[2] = {
        cs_in_factor(s->dregs[Left_ADC_Input_Control]),
        cs_in_factor(s->dregs[Right_ADC_Input_Control]),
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

/* Encode frames of recorded samples into the capture format */
static uint32_t cs_cap_encode (int fmt, int channels, const int16_t *pcm,
                               uint8_t *out, uint32_t frames)
{
    uint32_t i, n = frames * channels;

    switch (fmt) {
    case 0: /* linear 8-bit unsigned */
        for (i = 0; i < n; i++) {
            out[i] = (pcm[i] >> 8) + 128;
        }
        return n;
    case 1: /* u-law */
        for (i = 0; i < n; i++) {
            out[i] = cs_enc_ulaw(pcm[i]);
        }
        return n;
    case 3: /* A-law */
        for (i = 0; i < n; i++) {
            out[i] = cs_enc_alaw(pcm[i]);
        }
        return n;
    case 2: /* linear 16-bit little endian */
        for (i = 0; i < n; i++) {
            stw_le_p(out + 2 * i, pcm[i]);
        }
        return 2 * n;
    case 6: /* linear 16-bit big endian */
        for (i = 0; i < n; i++) {
            stw_be_p(out + 2 * i, pcm[i]);
        }
        return 2 * n;
    default:
        return 0;
    }
}

/* the capture clock pulls what the input voice has */
static void cs_capture_callback (void *opaque, int avail)
{
}

/* Record what is due for one tick, from the input voice or silence */
static void cs_cap_record (CSState *s)
{
    int16_t pcm[512];
    uint64_t due;
    uint32_t channels = s->cchannels;
    uint32_t frame = channels * 2;

    s->cap_ticks++;
    due = muldiv64(s->cap_ticks * CS_CAP_TICK_NS, s->cfreq,
                   NANOSECONDS_PER_SECOND) - s->cap_frames;
    s->cap_len = 0;
    s->cap_done = 0;
    while (due) {
        uint32_t frames = MIN(due, ARRAY_SIZE(pcm) / channels);
        uint32_t got = 0;

        /* a read stops at the end of the backend's ring: read on */
        while (s->voice_in && got < frames) {
            size_t r = audio_be_read(s->audio_be, s->voice_in,
                                     (uint8_t *)pcm + got * frame,
                                     (frames - got) * frame);
            if (r < frame) {
                break;
            }
            got += r / frame;
        }
        if (got < frames) {
            memset((uint8_t *)pcm + got * frame, 0, (frames - got) * frame);
        }
        cs_in_gain(s, channels, pcm, frames);
        assert(s->cap_len + frames * frame <= CS_CAP_BLOCK);
        s->cap_frames += frames;
        due -= frames;
        s->cap_len += cs_cap_encode(s->cfmt, channels, pcm,
                                    s->cap_block + s->cap_len, frames);
    }
}

/* CRDY follows the capture FIFO; IRQ pin is INT (R2) gated by IEN (I10) */
static void cs_update_irq (CSState *s)
{
    if (s->cap_running && s->cap_count) {
        s->regs[Status] |= CRDY;
    }
    else {
        s->regs[Status] &= ~CRDY;
    }
    if ((s->regs[Status] & INT) && (s->dregs[Pin_Control] & IEN)) {
        qemu_irq_raise (s->pic);
    }
    else {
        qemu_irq_lower (s->pic);
    }
}

/* in SDC mode capture shares the playback DMA channel, which PEN owns */
static bool cs_cap_channel_is_playback (CSState *s)
{
    return s->cap_dma == s->isa_dma &&
           s->cap_dmach == (int)s->dma &&
           (s->dregs[Interface_Configuration] & PEN);
}

static void cs_cap_release_dreq (CSState *s)
{
    if (s->cap_dma && !cs_cap_channel_is_playback(s)) {
        IsaDmaClass *k = ISADMA_GET_CLASS(s->cap_dma);
        k->release_DREQ(s->cap_dma, s->cap_dmach);
    }
}

static bool cs_cap_owns_channel (CSState *s)
{
    uint32_t iconf = s->dregs[Interface_Configuration];

    /* in SDC mode playback wins when both PEN and CEN are set */
    return s->cdma_running && (iconf & CEN) && !(iconf & CPIO) &&
           !((iconf & SDC) && (iconf & PEN));
}

static bool cs_cap_can_dma (CSState *s)
{
    if (!cs_cap_owns_channel(s)) {
        return false;
    }
    if ((s->regs[Index_Address] & TRD) && (s->regs[Status] & INT)) {
        return false;
    }
    return s->cap_count != 0;
}

static void cs_cap_dreq_update (CSState *s)
{
    if (!s->cap_dma) {
        return;
    }
    if (cs_cap_can_dma(s)) {
        IsaDmaClass *k = ISADMA_GET_CLASS(s->cap_dma);
        k->hold_DREQ(s->cap_dma, s->cap_dmach);
    }
    else {
        cs_cap_release_dreq(s);
    }
}

static void cs_cap_fifo_push (CSState *s, const uint8_t *data, uint32_t len)
{
    uint32_t wpos, first, unit = 1 << s->cshift;
    uint32_t room = CS_CAP_FIFO - s->cap_count;

    if (len > room) {
        /* overrun: keep the buffered samples, discard the new ones */
        s->regs[Status] |= SER;
        s->dregs[Error_Status_And_Initialization] |= COR;
        s->dregs[Alternate_Feature_Status] |= CO;
        len = room & ~(unit - 1);
        if (!len) {
            return;
        }
    }
    wpos = (s->cap_fifo_pos + s->cap_count) % CS_CAP_FIFO;
    first = MIN(len, (uint32_t)CS_CAP_FIFO - wpos);
    memcpy(s->cap_fifo + wpos, data, first);
    if (len > first) {
        memcpy(s->cap_fifo, data + first, len - first);
    }
    s->cap_count += len;
}

/*
 * The capture clock. Each tick records what the input has for it and
 * fills the codec's FIFO in CS_CAP_STEPS parts over the tick, requesting
 * DMA while the FIFO has bytes.
 */
static void cs_cap_tick (void *opaque)
{
    CSState *s = opaque;
    uint32_t upto, unit = 1 << s->cshift;

    if (!s->cap_running) {
        return;
    }
    if (s->cap_step == 0) {
        s->cap_tick_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        cs_cap_record(s);
    }
    s->cap_step++;
    upto = s->cap_len * s->cap_step / CS_CAP_STEPS;
    upto -= upto % unit;
    if (s->cap_step == CS_CAP_STEPS) {
        upto = s->cap_len;
    }
    if (upto > s->cap_done) {
        cs_cap_fifo_push(s, s->cap_block + s->cap_done, upto - s->cap_done);
        s->cap_done = upto;
    }
    cs_cap_dreq_update (s);
    cs_update_irq (s);
    if (s->cap_step == CS_CAP_STEPS) {
        s->cap_step = 0;
    }
    timer_mod(s->cap_timer, s->cap_tick_at + (s->cap_step ?
              CS_CAP_TICK_NS * s->cap_step / CS_CAP_STEPS :
              CS_CAP_TICK_NS));
}

static void cs_stop_capture (CSState *s)
{
    cs_cap_release_dreq(s);
    s->cdma_running = 0;
    s->cap_running = false;
    timer_del(s->cap_timer);
    if (s->audio_be) {
        audio_be_set_active_in(s->audio_be, s->voice_in, false);
    }
    s->ctransferred = 0;
    s->cap_count = 0;
    s->cap_fifo_pos = 0;
    s->cap_len = 0;
    s->cap_done = 0;
    s->in_cfg = 0;
    cs_update_irq (s);
}

/*
 * Start or stop capture with CEN and the capture format. The codec has
 * one sample clock, I8's, for playback and capture; capture format and
 * channels come from I28 in MODE 2, else from I8. Capture DMA runs on
 * its own DMA channel (CDRQ) unless SDC (single DMA) is set, in which
 * case it uses the playback DMA channel whenever PEN is clear.
 */
static void cs_reset_capture (CSState *s)
{
    int xtal, fmt, mode2, freq, channels, sdc;
    uint32_t cfg, iconf = s->dregs[Interface_Configuration];
    uint32_t val = s->dregs[FS_And_Playback_Data_Format];
    IsaDma *cap_dma;
    int cap_dmach;

    if (!(iconf & CEN) || (iconf & CPIO) ||
        ((iconf & SDC) && (iconf & PEN))) {
        if ((iconf & CEN) && (iconf & CPIO)) {
            lwarn("capture PIO is not supported");
        }
        cs_stop_capture (s);
        return;
    }

    xtal = val & 1;
    freq = freqs[xtal][(val >> 1) & 7];

    if (freq == -1) {
        lerr("unsupported capture frequency (val=0x%x)", val);
        goto error;
    }

    mode2 = s->dregs[MODE_And_ID] & MODE2;
    val = mode2 ? s->dregs[Capture_Data_Format] : val;
    fmt = (val >> 5) & (mode2 ? 7 : 3);
    channels = (val & (1 << 4)) ? 2 : 1;

    switch (fmt) {
    case 0: /* U8 */
    case 1: /* u-law */
    case 3: /* A-law */
        s->cshift = channels == 2;
        break;

    case 6: /* S16 big endian */
    case 2: /* S16 little endian */
        s->cshift = channels;
        break;

    case 5:
        lerr("capture ADPCM 4 bit IMA compatible format is not supported");
        goto error;

    default:
        lerr("unsupported capture format value (0x%x)", val);
        goto error;
    }

    sdc = iconf & SDC;
    cap_dma = sdc ? s->isa_dma : s->isa_cdma;
    cap_dmach = sdc ? (int)s->dma : s->dma_capture;
    cfg = 1 | (fmt << 4) | (channels << 8) | ((uint32_t)freq << 9) |
          (sdc ? (1u << 25) : 0) | (mode2 ? (1u << 26) : 0);

    s->cfmt = fmt;
    s->cchannels = channels;
    s->cfreq = freq;

    if (s->in_cfg != cfg || !s->cap_running || s->cap_dma != cap_dma ||
        s->cap_dmach != cap_dmach) {
        if (!s->in_failed) {
            struct audsettings in_as = {
                .freq = freq,
                .nchannels = channels,
                .fmt = AUDIO_FORMAT_S16,
                .big_endian = HOST_BIG_ENDIAN,
            };

            s->voice_in = audio_be_open_in(
                s->audio_be,
                s->voice_in,
                "cs4231a.capture",
                s,
                cs_capture_callback,
                &in_as
                );
            /* no input in this backend: record silence until reset */
            s->in_failed = !s->voice_in;
        }
        if (s->voice_in) {
            audio_be_set_active_in(s->audio_be, s->voice_in, true);
        }

        /* a change of capture config restarts the clock and FIFO */
        cs_cap_release_dreq (s);
        s->cap_dma = cap_dma;
        s->cap_dmach = cap_dmach;
        s->cap_running = true;
        s->cap_ticks = 0;
        s->cap_frames = 0;
        s->cap_step = 0;
        s->cap_len = 0;
        s->cap_done = 0;
        s->cap_count = 0;
        s->cap_fifo_pos = 0;
        s->ctransferred = 0;
        timer_mod(s->cap_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CS_CAP_TICK_NS);
    }
    s->cdma_running = 1;
    s->in_cfg = cfg;
    cs_cap_dreq_update (s);
    return;

 error:
    cs_stop_capture (s);
}

static uint64_t cs_read (void *opaque, hwaddr addr, unsigned size)
{
    CSState *s = opaque;
    uint32_t saddr, iaddr, ret;

    saddr = addr;
    iaddr = ~0U;

    switch (saddr) {
    case Index_Address:
        ret = s->regs[saddr] & ~0x80;
        break;

    case Index_Data:
        if (!(s->dregs[MODE_And_ID] & MODE2))
            iaddr = s->regs[Index_Address] & 0x0f;
        else
            iaddr = s->regs[Index_Address] & 0x1f;

        ret = s->dregs[iaddr];
        if (iaddr == Error_Status_And_Initialization) {
            /* keep SEAL happy */
            if (s->aci_counter) {
                ret |= 1 << 5;
                s->aci_counter -= 1;
            }
        }
        break;

    case Status:
        ret = s->regs[saddr];
        /* datasheet: reading R2 clears COR (I11) and SER (R2); I24 CO is not specified */
        s->regs[Status] &= ~SER;
        s->dregs[Error_Status_And_Initialization] &= ~COR;
        break;

    default:
        ret = s->regs[saddr];
        break;
    }
    dolog("read %d:%d -> %d", saddr, iaddr, ret);
    return ret;
}

static void cs_write (void *opaque, hwaddr addr,
                      uint64_t val64, unsigned size)
{
    CSState *s = opaque;
    uint32_t saddr, iaddr, val;

    saddr = addr;
    val = val64;

    switch (saddr) {
    case Index_Address:
        if (!(s->regs[Index_Address] & MCE) && (val & MCE)
            && (s->dregs[Interface_Configuration] & (3 << 3)))
            s->aci_counter = conf.aci_counter;

        s->regs[Index_Address] = val & ~(1 << 7);
        cs_cap_dreq_update (s);
        break;

    case Index_Data:
        if (!(s->dregs[MODE_And_ID] & MODE2))
            iaddr = s->regs[Index_Address] & 0x0f;
        else
            iaddr = s->regs[Index_Address] & 0x1f;

        switch (iaddr) {
        case RESERVED:
        case RESERVED_2:
        case RESERVED_3:
            lwarn("attempt to write 0x%x to reserved indirect register %d",
                   val, iaddr);
            break;

        case FS_And_Playback_Data_Format:
            if (s->regs[Index_Address] & MCE) {
                cs_reset_voices (s, val);
            }
            else {
                if (s->dregs[Alternate_Feature_Status] & PMCE) {
                    val = (val & ~0x0f) | (s->dregs[iaddr] & 0x0f);
                    cs_reset_voices (s, val);
                }
                else {
                    lwarn("[P]MCE(0x%x, 0x%x) is not set, val=0x%x",
                           s->regs[Index_Address],
                           s->dregs[Alternate_Feature_Status],
                           val);
                    break;
                }
            }
            s->dregs[iaddr] = val;
            cs_reset_capture (s);
            break;

        case Interface_Configuration:
            val &= ~(1 << 5);   /* D5 is reserved */
            s->dregs[iaddr] = val;
            cs_reset_capture (s);
            if (val & PPIO) {
                lwarn("PIO is not supported (0x%x)", val);
                break;
            }
            if (val & PEN) {
                if (!s->dma_running) {
                    cs_reset_voices (s, s->dregs[FS_And_Playback_Data_Format]);
                }
            }
            else {
                if (s->dma_running) {
                    IsaDmaClass *k = ISADMA_GET_CLASS(s->isa_dma);
                    k->release_DREQ(s->isa_dma, s->dma);
                    audio_be_set_active_out(s->audio_be, s->voice, 0);
                    s->dma_running = 0;
                }
            }
            cs_cap_dreq_update (s);
            break;

        case Pin_Control:
            s->dregs[iaddr] = val;
            cs_update_irq (s);
            break;

        case Error_Status_And_Initialization:
            lwarn("attempt to write to read only register %d", iaddr);
            break;

        case MODE_And_ID:
            dolog("val=0x%x", val);
            if (val & MODE2)
                s->dregs[iaddr] |= MODE2;
            else
                s->dregs[iaddr] &= ~MODE2;
            cs_reset_capture (s);
            break;

        case Alternate_Feature_Enable_I:
            if (val & TE)
                lerr("timer is not yet supported");
            s->dregs[iaddr] = val;
            break;

        case Alternate_Feature_Status:
            /* PI, CI and TI are write-0-to-clear; INT goes when none is left */
            s->dregs[iaddr] &= val | (uint8_t)~(PI | CI | TI);
            if (!(s->dregs[iaddr] & (PI | CI | TI))) {
                s->regs[Status] &= ~INT;
            }
            cs_update_irq (s);
            cs_cap_dreq_update (s);
            break;

        case Capture_Data_Format:
            /* FMT1-FMT0, C/L and S/M need MCE or CMCE (I16) */
            if ((s->regs[Index_Address] & MCE) ||
                (s->dregs[Alternate_Feature_Enable_I] & CMCE)) {
                s->dregs[iaddr] = val & 0xf0;
                cs_reset_capture (s);
            }
            break;

        case Playback_Upper_Base_Count:
            s->dregs[iaddr] = val;
            /* in MODE 1 or SDC I14/I15 are capture's base count too */
            if (!(s->dregs[MODE_And_ID] & MODE2) ||
                (s->dregs[Interface_Configuration] & SDC)) {
                s->ctransferred = 0;
            }
            break;

        case Capture_Upper_Base_Count:
            s->dregs[iaddr] = val;
            s->ctransferred = 0;
            break;

        case Version_Chip_ID:
            lwarn("write to Version_Chip_ID register 0x%x", val);
            s->dregs[iaddr] = val;
            break;

        default:
            s->dregs[iaddr] = val;
            break;
        }
        dolog("written value 0x%x to indirect register %d", val, iaddr);
        break;

    case Status:
        s->regs[Status] &= ~INT;
        s->dregs[Alternate_Feature_Status] &= ~(PI | CI | TI);
        cs_update_irq (s);
        cs_cap_dreq_update (s);
        break;

    case PIO_Data:
        lwarn("attempt to write value 0x%x to PIO register", val);
        break;
    }
}

static int cs_write_audio (CSState *s, int nchan, int dma_pos,
                           int dma_len, int len)
{
    int temp, net;
    QEMU_UNINITIALIZED uint8_t tmpbuf[4096];
    IsaDmaClass *k = ISADMA_GET_CLASS(s->isa_dma);

    temp = len;
    net = 0;

    while (temp) {
        int left = dma_len - dma_pos;
        int copied;
        size_t to_copy;

        to_copy = MIN (temp, left);
        if (to_copy > sizeof (tmpbuf)) {
            to_copy = sizeof (tmpbuf);
        }

        copied = k->read_memory(s->isa_dma, nchan, tmpbuf, dma_pos, to_copy);
        if (s->tab) {
            int i;
            QEMU_UNINITIALIZED int16_t linbuf[4096];

            for (i = 0; i < copied; ++i)
                linbuf[i] = s->tab[tmpbuf[i]];
            copied = audio_be_write(s->audio_be, s->voice, linbuf, copied << 1);
            copied >>= 1;
        }
        else {
            copied = audio_be_write(s->audio_be, s->voice, tmpbuf, copied);
        }

        temp -= copied;
        dma_pos = (dma_pos + copied) % dma_len;
        net += copied;

        if (!copied) {
            break;
        }
    }

    return net;
}

static int cs_dma_read (void *opaque, int nchan, int dma_pos, int dma_len)
{
    CSState *s = opaque;
    IsaDmaClass *k = ISADMA_GET_CLASS(s->isa_dma);
    bool autoinit = !s->exact_dma ||
                    k->has_autoinitialization(s->isa_dma, nchan);
    int copy, written;
    int till = -1;

    copy = s->voice ? (s->audio_free >> (s->tab != NULL)) : dma_len;

    if (s->dregs[Pin_Control] & IEN) {
        /* with exact-dma, the base count holds the samples less one */
        till = ((s->dregs[Playback_Lower_Base_Count]
                 | (s->dregs[Playback_Upper_Base_Count] << 8)) +
                s->exact_dma) << s->shift;
        till -= s->transferred;
        copy = MIN (till, copy);
    }

    /*
     * Without autoinitialization the DMA channel stops at terminal count
     * until the driver gives it the next buffer: don't go round again.
     */
    if (!autoinit) {
        copy = MIN (copy, dma_len - dma_pos);
    }

    if ((copy <= 0) || (dma_len <= 0)) {
        return dma_pos;
    }

    written = cs_write_audio (s, nchan, dma_pos, dma_len, copy);

    dma_pos += written;
    if (autoinit) {
        dma_pos %= dma_len;
    }
    s->audio_free -= (written << (s->tab != NULL));

    if (written == till) {
        s->regs[Status] |= INT;
        s->dregs[Alternate_Feature_Status] |= PI;
        s->transferred = 0;
        qemu_irq_raise (s->pic);
    }
    else {
        s->transferred += written;
    }

    return dma_pos;
}

static int cs_read_audio (CSState *s, int nchan, int dma_pos,
                          int dma_len, int len, bool autoinit)
{
    IsaDmaClass *k = ISADMA_GET_CLASS(s->cap_dma);
    uint8_t tmpbuf[4096];
    uint32_t unit = 1 << s->cshift;
    int temp = len, net = 0;

    while (temp > 0 && s->cap_count) {
        int left = dma_len - dma_pos;
        int copied, to_copy;
        size_t first;
        uint32_t pos = s->cap_fifo_pos;

        if (left < (int)unit) {
            if (!autoinit) {
                break;
            }
            dma_pos = 0;
            left = dma_len;
        }
        to_copy = MIN (temp, left) & ~(unit - 1);
        to_copy = MIN (to_copy, (int)sizeof (tmpbuf));
        to_copy = MIN (to_copy, (int)s->cap_count) & ~(unit - 1);
        if (to_copy <= 0) {
            break;
        }

        first = MIN((size_t)to_copy, (size_t)CS_CAP_FIFO - pos);
        memcpy(tmpbuf, s->cap_fifo + pos, first);
        if ((size_t)to_copy > first) {
            memcpy(tmpbuf + first, s->cap_fifo, to_copy - first);
        }

        copied = k->write_memory(s->cap_dma, nchan, tmpbuf, dma_pos, to_copy);
        if (copied <= 0) {
            break;
        }
        s->cap_fifo_pos = (pos + copied) % CS_CAP_FIFO;
        s->cap_count -= copied;

        temp -= copied;
        dma_pos += copied;
        if (dma_pos >= dma_len) {
            if (!autoinit) {
                net += copied;
                break;
            }
            dma_pos %= dma_len;
        }
        net += copied;
    }

    return net;
}

static int cs_dma_write (void *opaque, int nchan, int dma_pos, int dma_len)
{
    CSState *s = opaque;
    IsaDmaClass *k = ISADMA_GET_CLASS(s->cap_dma);
    bool autoinit = k->has_autoinitialization(s->cap_dma, nchan);
    uint32_t iconf = s->dregs[Interface_Configuration];
    uint32_t base_reg, unit = 1 << s->cshift;
    int copy, written, count;

    if (!cs_cap_owns_channel(s)) {
        cs_cap_release_dreq (s);
        return dma_pos;
    }

    if (dma_len <= 0 || dma_pos < 0) {
        cs_cap_release_dreq (s);
        return dma_pos;
    }

    /* Capture base count: I30/I31 in MODE 2 with SDC clear, else I14/I15 */
    base_reg = ((s->dregs[MODE_And_ID] & MODE2) && !(iconf & SDC)) ?
               Capture_Lower_Base_Count : Playback_Lower_Base_Count;

    /* the base count holds the number of sample frames less one */
    count = ((s->dregs[base_reg] | (s->dregs[base_reg - 1] << 8)) + 1) <<
            s->cshift;
    if (s->ctransferred >= count) {
        s->ctransferred = 0;
    }
    copy = MIN (count - (int)s->ctransferred, (int)s->cap_count);

    if (!autoinit) {
        int left = (dma_len - dma_pos) & ~(int)(unit - 1);

        if (left <= 0) {
            /* no whole sample left in the DMA buffer: terminal count */
            cs_cap_release_dreq (s);
            return dma_len;
        }
        copy = MIN (copy, left);
    }
    copy &= ~(unit - 1);

    if (copy > 0) {
        written = cs_read_audio (s, nchan, dma_pos, dma_len, copy, autoinit);

        dma_pos += written;
        if (autoinit && dma_pos >= dma_len) {
            dma_pos %= dma_len;
        }

        s->ctransferred += written;
        if (s->ctransferred >= count) {
            /* base count rolled under, even with IEN clear */
            s->regs[Status] |= INT;
            if (iconf & SDC) {
                /* CI is non-functional in SDC mode, PI covers both */
                s->dregs[Alternate_Feature_Status] |= PI;
            }
            else {
                s->dregs[Alternate_Feature_Status] |= CI;
            }
            s->ctransferred = 0;
        }
    }
    cs_update_irq (s);
    cs_cap_dreq_update (s);

    return dma_pos;
}

/* the playback DMA channel only serves capture in SDC mode */
static int cs_dma_playback (void *opaque, int nchan, int dma_pos, int dma_len)
{
    CSState *s = opaque;

    if ((s->dregs[Interface_Configuration] & SDC) &&
        cs_cap_owns_channel (s)) {
        return cs_dma_write (opaque, nchan, dma_pos, dma_len);
    }
    return cs_dma_read (opaque, nchan, dma_pos, dma_len);
}

static int cs4231a_pre_load (void *opaque)
{
    CSState *s = opaque;

    if (s->dma_running) {
        IsaDmaClass *k = ISADMA_GET_CLASS(s->isa_dma);
        k->release_DREQ(s->isa_dma, s->dma);
        audio_be_set_active_out(s->audio_be, s->voice, 0);
    }
    s->dma_running = 0;

    cs_stop_capture (s);
    s->in_failed = false;
    return 0;
}

static int cs4231a_post_load (void *opaque, int version_id)
{
    CSState *s = opaque;
    int cdma_running = s->cdma_running;

    if (s->dma_running && (s->dregs[Interface_Configuration] & PEN)) {
        s->dma_running = 0;
        cs_reset_voices (s, s->dregs[FS_And_Playback_Data_Format]);
    }
    s->cdma_running = 0;
    s->in_cfg = 0;
    s->in_failed = false;
    if (cdma_running && (s->dregs[Interface_Configuration] & CEN)) {
        cs_reset_capture (s);
    }
    return 0;
}

static bool cs4231a_capture_needed (void *opaque)
{
    CSState *s = opaque;

    return s->cdma_running != 0;
}

static const VMStateDescription vmstate_cs4231a_capture = {
    .name = "cs4231a/capture",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cs4231a_capture_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32 (cdma_running, CSState),
        VMSTATE_END_OF_LIST ()
    }
};

static const VMStateDescription vmstate_cs4231a = {
    .name = "cs4231a",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = cs4231a_pre_load,
    .post_load = cs4231a_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY (regs, CSState, CS_REGS),
        VMSTATE_BUFFER (dregs, CSState),
        VMSTATE_INT32 (dma_running, CSState),
        VMSTATE_INT32 (audio_free, CSState),
        VMSTATE_INT32 (transferred, CSState),
        VMSTATE_INT32 (aci_counter, CSState),
        VMSTATE_END_OF_LIST ()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cs4231a_capture,
        NULL
    }
};

static const MemoryRegionOps cs_ioport_ops = {
    .read = cs_read,
    .write = cs_write,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    }
};

static void cs4231a_initfn (Object *obj)
{
    CSState *s = CS4231A (obj);

    memory_region_init_io (&s->ioports, OBJECT(s), &cs_ioport_ops, s,
                           "cs4231a", 4);
    s->cap_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cs_cap_tick, s);
    s->cap_dma = NULL;
}

static void cs4231a_finalize (Object *obj)
{
    CSState *s = CS4231A (obj);

    timer_free(s->cap_timer);
    if (s->voice_in && s->audio_be) {
        audio_be_close_in(s->audio_be, s->voice_in);
    }
}

static void cs4231a_realizefn (DeviceState *dev, Error **errp)
{
    ISADevice *d = ISA_DEVICE (dev);
    ISABus *bus = isa_bus_from_device(d);
    CSState *s = CS4231A (dev);
    IsaDmaClass *k;

    s->isa_dma = isa_bus_get_dma(bus, s->dma);
    if (!s->isa_dma) {
        error_setg(errp, "ISA controller does not support DMA");
        return;
    }

    if (s->dma_capture == -1) {
        s->dma_capture = (s->dma == 0) ? 1 : 0;
    }
    if (s->dma_capture < 0 || s->dma_capture >= 8 ||
        (uint32_t)s->dma_capture == s->dma) {
        error_setg(errp, "Invalid capture DMA channel %" PRId32
                   " (must be 0-7 and differ from playback DMA %u)",
                   s->dma_capture, s->dma);
        return;
    }
    s->isa_cdma = isa_bus_get_dma(bus, s->dma_capture);
    if (!s->isa_cdma) {
        error_setg(errp, "ISA controller does not support capture DMA");
        return;
    }
    s->cap_dma = s->isa_cdma;
    s->cap_dmach = s->dma_capture;

    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }

    if (s->irq >= ISA_NUM_IRQS) {
        error_setg(errp, "Invalid IRQ %d (max %d)", s->irq, ISA_NUM_IRQS - 1);
        return;
    }
    s->pic = isa_bus_get_irq(bus, s->irq);
    k = ISADMA_GET_CLASS(s->isa_dma);
    k->register_channel(s->isa_dma, s->dma, cs_dma_playback, s);
    k = ISADMA_GET_CLASS(s->isa_cdma);
    k->register_channel(s->isa_cdma, s->dma_capture, cs_dma_write, s);

    isa_register_ioport (d, &s->ioports, s->port);
}

static const Property cs4231a_properties[] = {
    DEFINE_AUDIO_PROPERTIES(CSState, audio_be),
    DEFINE_PROP_UINT32 ("iobase",  CSState, port, 0x534),
    DEFINE_PROP_UINT32 ("irq",     CSState, irq,  9),
    DEFINE_PROP_UINT32 ("dma",     CSState, dma,  3),
    DEFINE_PROP_INT32 ("dma-capture", CSState, dma_capture, -1),
    DEFINE_PROP_BOOL ("exact-dma", CSState, exact_dma, false),
};

static void cs4231a_class_initfn(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS (klass);

    dc->realize = cs4231a_realizefn;
    device_class_set_legacy_reset(dc, cs4231a_reset);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    dc->desc = "Crystal Semiconductor CS4231A";
    dc->vmsd = &vmstate_cs4231a;
    device_class_set_props(dc, cs4231a_properties);
}

static const TypeInfo cs4231a_info = {
    .name          = TYPE_CS4231A,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof (CSState),
    .instance_init = cs4231a_initfn,
    .instance_finalize = cs4231a_finalize,
    .class_init    = cs4231a_class_initfn,
};

static void cs4231a_register_types (void)
{
    type_register_static (&cs4231a_info);
    audio_register_model("cs4231a", "CS4231A", TYPE_CS4231A);
}

type_init (cs4231a_register_types)
