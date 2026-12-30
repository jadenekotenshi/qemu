/*
 * QTest: the DBRI's registers on the SS-10, the SS-20 and the SPARCstation LX
 *
 * The DBRI fetches its commands from a queue in memory through the IOMMU:
 * REG8 is the queue pointer, and the chip stops on a WAIT command with
 * REG8 on it. Solaris 2.6's driver checks REG8 before it adds commands;
 * when it read 0 there (the registers were an unimplemented device), the
 * driver reset the chip in a routine that, under the SS-20 PROM's
 * "isdn-disabled", dereferenced a null pointer and panicked.
 *
 * The test checks that the registers keep what is written, that the soft
 * reset bit clears them, that the PIO pins read what the board connects,
 * and that the chip walks a queue through the IOMMU (commands of one, two
 * and three words and a JUMP) to its WAIT, goes on from there when REG0's
 * P bit is set, and stops on a queue it can't read. Nothing runs on the CPU.
 *
 * The SS-10 has the DBRI but no codec on the board: its CS4215 is in the
 * SpeakerBox, which the drivers find through PIO0 instead of PIO2 and
 * address 8 bits later in the CHI frame. The codec test reads the codec's
 * version (slot 7) through a fixed pipe at the cycle a driver uses on each
 * machine and checks that it comes from there and not from 8 bits off.
 *
 * The record test sets the codec to 8 kHz u-law through its control slots,
 * puts it in data mode and gives a receive pipe one descriptor: the chip
 * fills it at the codec's rate from the machine's audiodev (none: silence,
 * u-law 0xff), then marks it full and reports it (BRDY).
 *
 * The record gain test also sends data slots 5-8 through pipe 20, with
 * input gains of 12 (left) and 5 (right) in slots 7 and 8, and checks that
 * the codec takes them (its trace) and that silence stays silence.
 *
 * The record input test sends slot 7 with its input select bit (IS) set
 * (the microphone) or clear (the line input): the codec must report the
 * input it records from, the microphone with its 20 dB boost (MLB is not
 * set in the control slots here), and, with the audiodev unplugged from
 * that input ("mic-in" or "line-in" off), that nothing is plugged in.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/host-utils.h"

typedef struct {
    const char *machine;
    uint64_t dbri_base;         /* the registers, slot offset 0x10000 */
    uint64_t iommu_base;
    uint32_t pins;              /* REG2 after reset: the sensed pins */
    uint32_t codec_offset;      /* where the codec's slots start, in bits */
} DbriCase;

/* PIO2 (codec on the board) or PIO0 (codec in the SpeakerBox), PIO1 */
static const DbriCase ss10 = {
    "SS-10", 0xef8010000ULL, 0xfe0000000ULL, 0x3, 8
};
static const DbriCase ss20 = {
    "SS-20", 0xee0010000ULL, 0xfe0000000ULL, 0x6, 0
};
static const DbriCase lx = { "LX", 0x50010000ULL, 0x10000000ULL, 0x6, 0 };

#define REG(c, n)               ((c)->dbri_base + (n) * 4)
#define R0_RESET                0x00000001
#define R0_PROGRAM              0x00008000

#define CMD_WAIT                0x00000000
#define CMD_PAUSE               0x10000000
#define CMD_JUMP                0x20000000
#define CMD_IIQ                 0x30000000
#define CMD_SDP                 0x50000000
#define CMD_DTS                 0x70000000
#define CMD_SSP                 0x80000000
#define CMD_TEST                0xd0000000

/* a fixed pipe that reports what it receives (SDP IRM), and its slot */
#define SDP_FIXED               0x0000c000
#define SDP_IRM_CHANGE          0x00040000
#define DTS_VI                  0x00020000
#define DTS_INS                 0x00008000
#define R0_CHI_ACTIVE           0x00000010
#define INTQ_VALID              0x80000000U
#define INTR_FXDT               10
#define INTR_BRDY               1
#define SDP_TO_SER              0x00001000
#define SDP_PTR                 0x00000400
#define DTS_VO                  0x00010000
#define R2_DATA_MODE            0x00000088  /* PIO3 enabled and high */
#define RD_FULL                 0x80000000U /* F */
#define RD_COMPLETE             0x40000000U /* C */
#define RD_BREADY               0x00008000  /* B: report the full buffer */

#define IOMMU_CTRL(c)           ((c)->iommu_base + 0x0000)
#define IOMMU_BASE(c)           ((c)->iommu_base + 0x0004)
#define IOMMU_CTRL_64M_ENAB     0x9     /* range 64 MB, enable */
#define IOPTE_WRITE             0x4
#define IOPTE_VALID             0x2
#define DVMA_START_64M          0xfc000000U

/* the IOMMU table, and two queue pages that are not adjacent in memory */
#define IOPT_PA                 0x100000
#define QUEUE_PA                0x200000
#define QUEUE_DVMA              0xfc010000U
#define JUMP_PA                 0x300000
#define JUMP_DVMA               0xfc011000U
#define UNMAPPED_DVMA           0xfc020000U
#define INTQ_PA                 0x400000
#define INTQ_DVMA               0xfc030000U
#define RD_PA                   0x500000    /* descriptor, then buffer */
#define RD_DVMA                 0xfc040000U
#define REC_BYTES               400         /* 50 ms of 8 kHz u-law */

static QTestState *start(const DbriCase *c)
{
    return qtest_initf("-M %s -m 64 -nodefaults", c->machine);
}

static void test_registers(const void *opaque)
{
    const DbriCase *c = opaque;
    QTestState *qts = start(c);
    int i;

    /* the codec's presence pin and PIO1 (not in reset) read high */
    for (i = 0; i < 10; i++) {
        /* REG9 is the interrupt queue pointer, one word in */
        uint32_t want = (i == 2) ? c->pins : (i == 9) ? 0x4 : 0;

        g_assert_cmphex(qtest_readl(qts, REG(c, i)), ==, want);
    }

    /* REG0 keeps its bits; the P bit doesn't stay set */
    qtest_writel(qts, REG(c, 0), 0x00005010);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0x00005010);
    qtest_writel(qts, REG(c, 3), 0x12345678);
    g_assert_cmphex(qtest_readl(qts, REG(c, 3)), ==, 0x12345678);

    /* the pins the guest drives read as driven, with their enables */
    qtest_writel(qts, REG(c, 2), 0xf0);
    g_assert_cmphex(qtest_readl(qts, REG(c, 2)), ==, 0xf0);
    qtest_writel(qts, REG(c, 2), 0xff);
    g_assert_cmphex(qtest_readl(qts, REG(c, 2)), ==, 0xff);

    /* soft reset */
    qtest_writel(qts, REG(c, 0), R0_RESET);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, REG(c, 2)), ==, c->pins);
    g_assert_cmphex(qtest_readl(qts, REG(c, 3)), ==, 0);

    qtest_quit(qts);
}

static void map_page(QTestState *qts, uint32_t dvma, uint32_t pa)
{
    uint32_t idx = (dvma - DVMA_START_64M) >> 12;

    qtest_writel(qts, IOPT_PA + idx * 4,
                 (pa >> 4) | IOPTE_WRITE | IOPTE_VALID);
}

static void put_words(QTestState *qts, uint32_t pa, const uint32_t *w,
                      int n)
{
    int i;

    for (i = 0; i < n; i++) {
        qtest_writel(qts, pa + i * 4, w[i]);
    }
}

static void test_command_queue(const void *opaque)
{
    const DbriCase *c = opaque;
    QTestState *qts = start(c);
    /* IIQ, SDP, DTS, PAUSE, then a JUMP to the other page */
    static const uint32_t queue[] = {
        CMD_IIQ, 0xfc030000,
        CMD_SDP | 0x491, 0x00000000,
        CMD_DTS | 0x3c210, 0x00000000, 0x00000000,
        CMD_PAUSE,
        CMD_JUMP, JUMP_DVMA,
    };
    static const uint32_t jumped[] = {
        CMD_SDP | 0x492, 0x00000000,
        CMD_WAIT,
    };
    static const uint32_t more[] = {
        CMD_TEST, 0x00000000,
        CMD_WAIT,
    };
    const uint32_t wait1 = JUMP_DVMA + 2 * 4;
    const uint32_t wait2 = wait1 + 2 * 4;

    qtest_writel(qts, IOMMU_BASE(c), IOPT_PA >> 4);
    qtest_writel(qts, IOMMU_CTRL(c), IOMMU_CTRL_64M_ENAB);
    map_page(qts, QUEUE_DVMA, QUEUE_PA);
    map_page(qts, JUMP_DVMA, JUMP_PA);
    put_words(qts, QUEUE_PA, queue, ARRAY_SIZE(queue));
    put_words(qts, JUMP_PA, jumped, ARRAY_SIZE(jumped));

    /* writing REG8 starts the chip; it stops on the WAIT */
    qtest_writel(qts, REG(c, 8), QUEUE_DVMA);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, wait1);

    /* nothing new: the P bit leaves it on the same WAIT */
    qtest_writel(qts, REG(c, 0), R0_PROGRAM);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, wait1);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0);

    /* commands written over the WAIT run when the P bit is set */
    put_words(qts, JUMP_PA + 2 * 4, more, ARRAY_SIZE(more));
    qtest_writel(qts, REG(c, 0), 0x00005010 | R0_PROGRAM);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, wait2);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0x00005010);

    /* a queue it can't read: it stops where it is */
    qtest_writel(qts, REG(c, 8), UNMAPPED_DVMA);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, UNMAPPED_DVMA);

    qtest_quit(qts);
}

/*
 * Pipe 19 receives 8 bits at `cycle` and reports them; the codec is in
 * control mode (PIO3 not driven), where slot 7 holds its version. Returns
 * the interrupt queue's first entry.
 */
static uint32_t read_slot7(const DbriCase *c, uint32_t cycle)
{
    QTestState *qts = start(c);
    const uint32_t queue[] = {
        CMD_IIQ, INTQ_DVMA,
        CMD_SDP | SDP_IRM_CHANGE | SDP_FIXED | 19,
        CMD_DTS | DTS_VI | DTS_INS | 19, (8 << 24) | (cycle << 14), 0,
        CMD_WAIT,
    };
    uint32_t word;

    qtest_writel(qts, IOMMU_BASE(c), IOPT_PA >> 4);
    qtest_writel(qts, IOMMU_CTRL(c), IOMMU_CTRL_64M_ENAB);
    map_page(qts, QUEUE_DVMA, QUEUE_PA);
    map_page(qts, INTQ_DVMA, INTQ_PA);
    put_words(qts, QUEUE_PA, queue, ARRAY_SIZE(queue));
    qtest_writel(qts, REG(c, 8), QUEUE_DVMA);
    /* the CHI starts: the codec's slots go out to the pipes */
    qtest_writel(qts, REG(c, 0), R0_CHI_ACTIVE);
    /* entry 0 of the block links to the next one: the first is at 1 */
    word = qtest_readl(qts, INTQ_PA + 4);
    qtest_quit(qts);
    return word;
}

static void test_codec(const void *opaque)
{
    const DbriCase *c = opaque;
    /* the version (1), bit reversed as a short pipe shifts it in */
    const uint32_t version = INTQ_VALID | (19 << 24) | (INTR_FXDT << 20) |
                             0x80;
    uint32_t other = c->codec_offset ? 0 : 8;

    g_assert_cmphex(read_slot7(c, c->codec_offset + 48), ==, version);
    /* 8 bits off: slot 6 or 8 of the other layout, not the version */
    g_assert_cmphex(read_slot7(c, other + 48), !=, version);
}

/*
 * Control slots 0-3 through pipe 17 at the codec's first slot: 8 kHz (the
 * default clock), u-law, mono. A short pipe sends LSB first: the word is the
 * bit reversed control bytes 00 01 00 00.
 */
static void test_record(const void *opaque)
{
    const DbriCase *c = opaque;
    QTestState *qts = qtest_initf("-M %s -m 64 -nodefaults "
                                  "-audiodev none,id=snd0 "
                                  "-machine audiodev=snd0", c->machine);
    const uint32_t queue[] = {
        CMD_IIQ, INTQ_DVMA,
        CMD_SDP | SDP_FIXED | SDP_TO_SER | 17,
        CMD_DTS | DTS_VO | DTS_INS | 17, 0,
        (32 << 24) | (c->codec_offset << 14),
        CMD_SSP | 17, 0x00008000,
        CMD_SDP | SDP_PTR | 4, RD_DVMA,
        CMD_WAIT,
    };
    const uint32_t rd[] = {
        0, RD_DVMA + 0x100, 0, RD_BREADY | REC_BYTES,
    };
    uint8_t buf[REC_BYTES];
    int i;

    qtest_writel(qts, IOMMU_BASE(c), IOPT_PA >> 4);
    qtest_writel(qts, IOMMU_CTRL(c), IOMMU_CTRL_64M_ENAB);
    map_page(qts, QUEUE_DVMA, QUEUE_PA);
    map_page(qts, INTQ_DVMA, INTQ_PA);
    map_page(qts, RD_DVMA, RD_PA);
    put_words(qts, QUEUE_PA, queue, ARRAY_SIZE(queue));
    put_words(qts, RD_PA, rd, ARRAY_SIZE(rd));
    memset(buf, 0x55, sizeof(buf));
    qtest_memwrite(qts, RD_PA + 0x100, buf, sizeof(buf));

    /* the CHI runs, the queue sets the codec up, then data mode */
    qtest_writel(qts, REG(c, 0), R0_CHI_ACTIVE);
    qtest_writel(qts, REG(c, 8), QUEUE_DVMA);
    qtest_writel(qts, REG(c, 2), R2_DATA_MODE);

    /* 30 ms: 240 bytes, not full yet */
    qtest_clock_step(qts, 30 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, RD_PA), ==, 0);
    qtest_memread(qts, RD_PA + 0x100, buf, sizeof(buf));
    g_assert_cmphex(buf[0], ==, 0xff);
    g_assert_cmphex(buf[REC_BYTES - 1], ==, 0x55);

    /* 100 ms: full, all u-law silence, and reported */
    qtest_clock_step(qts, 70 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, RD_PA), ==,
                    RD_FULL | RD_COMPLETE | (REC_BYTES << 16));
    qtest_memread(qts, RD_PA + 0x100, buf, sizeof(buf));
    for (i = 0; i < REC_BYTES; i++) {
        g_assert_cmphex(buf[i], ==, 0xff);
    }
    g_assert_cmphex(qtest_readl(qts, INTQ_PA + 4), ==,
                    INTQ_VALID | (4 << 24) | (INTR_BRDY << 20));
    qtest_quit(qts);
}

/*
 * As test_record, with data slots 5-8 (bytes 00 00 0c 05) through pipe 20,
 * 32 bits after the control slots: the word is bit reversed, as for pipe 17.
 */
static void test_record_gain(const void *opaque)
{
    const DbriCase *c = opaque;
    g_autofree char *log = NULL;
    g_autofree char *trace = NULL;
    QTestState *qts;
    const uint32_t queue[] = {
        CMD_IIQ, INTQ_DVMA,
        CMD_SDP | SDP_FIXED | SDP_TO_SER | 17,
        CMD_DTS | DTS_VO | DTS_INS | 17, 0,
        (32 << 24) | (c->codec_offset << 14),
        CMD_SSP | 17, 0x00008000,
        CMD_SDP | SDP_FIXED | SDP_TO_SER | 20,
        CMD_DTS | DTS_VO | DTS_INS | 20, 0,
        (32 << 24) | ((c->codec_offset + 32) << 14),
        CMD_SSP | 20, 0xa0300000,
        CMD_SDP | SDP_PTR | 4, RD_DVMA,
        CMD_WAIT,
    };
    const uint32_t rd[] = {
        0, RD_DVMA + 0x100, 0, RD_BREADY | REC_BYTES,
    };
    uint8_t buf[REC_BYTES];
    int fd, i;

    fd = g_file_open_tmp("sun4m-dbri-gain-trace-XXXXXX", &log, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf("-M %s -m 64 -nodefaults -audiodev none,id=snd0 "
                      "-machine audiodev=snd0 -trace sun_dbri_rec_gain -D %s",
                      c->machine, log);
    qtest_writel(qts, IOMMU_BASE(c), IOPT_PA >> 4);
    qtest_writel(qts, IOMMU_CTRL(c), IOMMU_CTRL_64M_ENAB);
    map_page(qts, QUEUE_DVMA, QUEUE_PA);
    map_page(qts, INTQ_DVMA, INTQ_PA);
    map_page(qts, RD_DVMA, RD_PA);
    put_words(qts, QUEUE_PA, queue, ARRAY_SIZE(queue));
    put_words(qts, RD_PA, rd, ARRAY_SIZE(rd));

    qtest_writel(qts, REG(c, 0), R0_CHI_ACTIVE);
    qtest_writel(qts, REG(c, 8), QUEUE_DVMA);
    qtest_writel(qts, REG(c, 2), R2_DATA_MODE);

    /* 100 ms: full, and the gain doesn't turn silence into noise */
    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, RD_PA), ==,
                    RD_FULL | RD_COMPLETE | (REC_BYTES << 16));
    qtest_memread(qts, RD_PA + 0x100, buf, sizeof(buf));
    for (i = 0; i < REC_BYTES; i++) {
        g_assert_cmphex(buf[i], ==, 0xff);
    }
    qtest_quit(qts);

    g_assert_true(g_file_get_contents(log, &trace, NULL, NULL));
    unlink(log);
    g_assert_nonnull(strstr(trace, "input gain: left 12 right 5"));
}

/*
 * Record with data slots 5-8 sent through pipe 20 (`slots` as the codec
 * reads them, MSB first), traced with -trace `event` into the returned
 * text. What is recorded must be silence.
 */
static char *record_slots(const DbriCase *c, uint32_t slots,
                          const char *extra, const char *event)
{
    g_autofree char *log = NULL;
    char *trace = NULL;
    QTestState *qts;
    const uint32_t queue[] = {
        CMD_IIQ, INTQ_DVMA,
        CMD_SDP | SDP_FIXED | SDP_TO_SER | 17,
        CMD_DTS | DTS_VO | DTS_INS | 17, 0,
        (32 << 24) | (c->codec_offset << 14),
        CMD_SSP | 17, 0x00008000,
        CMD_SDP | SDP_FIXED | SDP_TO_SER | 20,
        CMD_DTS | DTS_VO | DTS_INS | 20, 0,
        (32 << 24) | ((c->codec_offset + 32) << 14),
        CMD_SSP | 20, revbit32(slots),
        CMD_SDP | SDP_PTR | 4, RD_DVMA,
        CMD_WAIT,
    };
    const uint32_t rd[] = {
        0, RD_DVMA + 0x100, 0, RD_BREADY | REC_BYTES,
    };
    uint8_t buf[REC_BYTES];
    int fd, i;

    fd = g_file_open_tmp("sun4m-dbri-input-trace-XXXXXX", &log, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf("-M %s -m 64 -nodefaults -audiodev none,id=snd0 "
                      "-machine audiodev=snd0 %s -trace %s -D %s",
                      c->machine, extra, event, log);
    qtest_writel(qts, IOMMU_BASE(c), IOPT_PA >> 4);
    qtest_writel(qts, IOMMU_CTRL(c), IOMMU_CTRL_64M_ENAB);
    map_page(qts, QUEUE_DVMA, QUEUE_PA);
    map_page(qts, INTQ_DVMA, INTQ_PA);
    map_page(qts, RD_DVMA, RD_PA);
    put_words(qts, QUEUE_PA, queue, ARRAY_SIZE(queue));
    put_words(qts, RD_PA, rd, ARRAY_SIZE(rd));

    qtest_writel(qts, REG(c, 0), R0_CHI_ACTIVE);
    qtest_writel(qts, REG(c, 8), QUEUE_DVMA);
    qtest_writel(qts, REG(c, 2), R2_DATA_MODE);

    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, RD_PA), ==,
                    RD_FULL | RD_COMPLETE | (REC_BYTES << 16));
    qtest_memread(qts, RD_PA + 0x100, buf, sizeof(buf));
    for (i = 0; i < REC_BYTES; i++) {
        g_assert_cmphex(buf[i], ==, 0xff);
    }
    qtest_quit(qts);

    g_assert_true(g_file_get_contents(log, &trace, NULL, NULL));
    unlink(log);
    return trace;
}

/* Slot 7: IS (bit 4) chooses the microphone, else the line input */
static void test_record_input(const void *opaque)
{
    const DbriCase *c = opaque;
    char *t;

    t = record_slots(c, 0x00001c05, "", "sun_dbri_rec_input");
    g_assert_nonnull(strstr(t, "CS4215 input: microphone, boost 20 dB\n"));
    g_free(t);
    t = record_slots(c, 0x00000c05, "", "sun_dbri_rec_input");
    g_assert_nonnull(strstr(t, "CS4215 input: line, boost 0 dB\n"));
    g_free(t);
    t = record_slots(c, 0x00001c05, "-global sun-DBRI.mic-in=off",
                     "sun_dbri_rec_input");
    g_assert_nonnull(strstr(t, "CS4215 input: microphone, boost 20 dB, "
                               "nothing plugged in"));
    g_free(t);
    t = record_slots(c, 0x00000c05, "-global sun-DBRI.line-in=off",
                     "sun_dbri_rec_input");
    g_assert_nonnull(strstr(t, "CS4215 input: line, boost 0 dB, "
                               "nothing plugged in"));
    g_free(t);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_data_func("/sun4m/dbri/registers/ss10", &ss10, test_registers);
    qtest_add_data_func("/sun4m/dbri/command-queue/ss10", &ss10,
                        test_command_queue);
    qtest_add_data_func("/sun4m/dbri/codec/ss10", &ss10, test_codec);
    qtest_add_data_func("/sun4m/dbri/codec/ss20", &ss20, test_codec);
    qtest_add_data_func("/sun4m/dbri/codec/lx", &lx, test_codec);
    qtest_add_data_func("/sun4m/dbri/record/ss10", &ss10, test_record);
    qtest_add_data_func("/sun4m/dbri/record/ss20", &ss20, test_record);
    qtest_add_data_func("/sun4m/dbri/record-gain/ss10", &ss10,
                        test_record_gain);
    qtest_add_data_func("/sun4m/dbri/record-gain/ss20", &ss20,
                        test_record_gain);
    qtest_add_data_func("/sun4m/dbri/record-input/ss10", &ss10,
                        test_record_input);
    qtest_add_data_func("/sun4m/dbri/record-input/ss20", &ss20,
                        test_record_input);

    qtest_add_data_func("/sun4m/dbri/registers/ss20", &ss20, test_registers);
    qtest_add_data_func("/sun4m/dbri/registers/lx", &lx, test_registers);
    qtest_add_data_func("/sun4m/dbri/command-queue/ss20", &ss20,
                        test_command_queue);
    qtest_add_data_func("/sun4m/dbri/command-queue/lx", &lx,
                        test_command_queue);

    return g_test_run();
}
