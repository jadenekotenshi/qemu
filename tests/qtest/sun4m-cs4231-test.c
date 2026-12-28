/*
 * QTest: CS4231 playback through the APC DMA engine on the SPARCstation 5
 *
 * The test programs the chip the way the SunOS and NetBSD drivers do:
 * IOMMU mappings for two u-law buffers, the playback format in the codec,
 * the first buffer in the APC's next registers, the CSR with DMA on and
 * its interrupts enabled, and then playback on in the codec (PEN). Driven
 * by the virtual clock, the APC must take the first buffer (PI, the next
 * registers free again: PD), take the second one when the first has been
 * played and then run empty (PMI, PM), in real time at 8000 Hz, with each
 * of those interrupts at SBus level 5, the CPU's level 9, as on the real
 * machine and as OpenBIOS's "intr" 9 says. The samples must reach the
 * audiodev decoded, all of them, also when the driver turns the DMA off as
 * soon as the pipe is empty: a wav file with the right values for exactly
 * the length of the two buffers.
 *
 * The capture cases at the end record the audiodev's input (silence from
 * -audiodev none) through the APC's capture registers; capture-gain sets
 * the input gain and source in I0 and I1 and checks that the codec takes
 * them (its trace) and that silence stays silence.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

/* SPARCstation 5 */
#define CS_BASE         0x6c000000ULL
#define IOMMU_BASE      0x10000000ULL
#define INTCTL_CPU0     0x71e00000ULL   /* per-CPU pending: 1 << PIL */
#define INTCTL_SYS      0x71e10000ULL   /* system pending: 1 << bit */

/* Codec and APC registers */
#define CS_IAR          (CS_BASE + 0x00)
#define CS_IDR          (CS_BASE + 0x04)
#define CS_STATUS       (CS_BASE + 0x08)
#define APC_CSR         (CS_BASE + 0x10)
#define APC_PVA         (CS_BASE + 0x30)
#define APC_PC          (CS_BASE + 0x34)
#define APC_PNVA        (CS_BASE + 0x38)
#define APC_PNC         (CS_BASE + 0x3c)

#define APC_IP          0x00800000
#define APC_PI          0x00400000
#define APC_EI          0x00100000
#define APC_IE          0x00080000
#define APC_PIE         0x00040000
#define APC_EIE         0x00010000
#define APC_PMI         0x00008000
#define APC_PM          0x00004000
#define APC_PD          0x00002000
#define APC_PMIE        0x00001000
#define APC_PPAUSE      0x00000080
#define APC_PDMA_GO     0x00000008
#define APC_ENABLES     (APC_IE | APC_PIE | APC_PMIE | APC_PDMA_GO)

#define CS_PFMT         8
#define CS_ICONF        9
#define CS_PFMT_ULAW_8K 0x20            /* u-law, mono, 24.576 MHz / 3072 */
#define CS_PEN          0x01
#define CS_IRQSTAT      24
#define CS_IRQ_PI       0x10
#define CS_IRQ_ALL      0x70            /* PI, CI and TI */
#define CS_INT          0x01            /* in CS_STATUS */
#define CS_ESI          11
#define CS_ESI_PUR      0x40            /* playback underrun (in CS_ESI) */

/* The buffers in RAM and their DVMA addresses through the IOMMU */
#define IOPTE_TABLE     0x200000ULL
#define BUF_RAM         0x100000ULL
#define BUF_DVMA        0xff000000U
#define BUF_LEN         800             /* 100 ms at 8000 Hz */
#define BUF2_OFFSET     0x1000          /* the second one on the next page */

#define CS_LEVEL        9               /* processor level, the "intr" */
#define CS_INTBIT       11              /* system bit: SBus level 5 */
#define OTHER_LEVELS    ((1u << 5) | (1u << 11))    /* not these */
#define IOMMU_INTBIT    30              /* system bit: the IOMMU, level 15 */
#define IOMMU_PGFLUSH   (IOMMU_BASE + 0x18)
#define IOMMU_AFSR      (IOMMU_BASE + 0x1000)
#define IOMMU_AFSR_ERR  0x80000000

/* Two u-law values and what they decode to (G.711) */
#define ULAW_POS        0xa0
#define ULAW_NEG        0x20
#define PCM_VALUE       7932

static void codec_write(QTestState *qts, uint8_t reg, uint8_t val)
{
    qtest_writeb(qts, CS_IAR, reg);
    qtest_writeb(qts, CS_IDR, val);
}

static uint8_t codec_read(QTestState *qts, uint8_t reg)
{
    qtest_writeb(qts, CS_IAR, reg);
    return qtest_readb(qts, CS_IDR);
}

/* Linux reads the status register as a byte */
static bool codec_int(QTestState *qts)
{
    return qtest_readb(qts, CS_STATUS) & CS_INT;
}

static bool level_pending(QTestState *qts, int level)
{
    return qtest_readl(qts, INTCTL_CPU0) & (1u << level);
}

/* Step the virtual clock 1 ms at a time until the CSR has `bits` */
static int64_t wait_csr(QTestState *qts, uint32_t bits, int64_t limit_ms)
{
    int64_t ms;

    for (ms = 0; ms < limit_ms; ms++) {
        if ((qtest_readl(qts, APC_CSR) & bits) == bits) {
            return ms;
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    g_assert_not_reached();
}

/*
 * The wav file is stereo: the mixer doubles a mono voice played into a
 * mono output (it adds left and right), so the test does not use one.
 */
static void check_wav(const char *path)
{
    g_autofree uint8_t *wav = NULL;
    gsize len, frames, i, start, sound;
    int16_t l, r;

    g_assert_true(g_file_get_contents(path, (gchar **)&wav, &len, NULL));
    g_assert_cmpuint(len, >, 44);
    g_assert_cmpmem(wav, 4, "RIFF", 4);
    g_assert_cmpuint(lduw_le_p(wav + 22), ==, 2);           /* channels */
    g_assert_cmpuint(ldl_le_p(wav + 24), ==, 8000);         /* Hz */
    g_assert_cmpuint(lduw_le_p(wav + 34), ==, 16);          /* bits */
    frames = (len - 44) / 4;

    /* Skip any silence before the sound starts */
    for (start = 0; start < frames; start++) {
        if (lduw_le_p(wav + 44 + 4 * start) != 0) {
            break;
        }
    }
    /* Both buffers, every sample, in order, and nothing after them */
    for (sound = 0; start + sound < frames; sound++) {
        if (lduw_le_p(wav + 44 + 4 * (start + sound)) == 0) {
            break;
        }
    }
    g_assert_cmpuint(sound, ==, 2 * BUF_LEN);
    for (i = 0; i < 2 * BUF_LEN; i++) {
        l = lduw_le_p(wav + 44 + 4 * (start + i));
        r = lduw_le_p(wav + 44 + 4 * (start + i) + 2);
        g_assert_cmpint(l, ==, r);
        g_assert_cmpint(abs(l), >=, PCM_VALUE - 2);
        g_assert_cmpint(abs(l), <=, PCM_VALUE + 2);
        g_assert_cmpint(l > 0, ==, i < BUF_LEN);
    }
}

static void test_playback(void)
{
    g_autofree char *wav = NULL;
    uint8_t buf[BUF_LEN];
    QTestState *qts;
    uint32_t csr;
    int64_t t1, t2;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.wav", &wav, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf("-machine SS-5,audiodev=snd0 "
                      "-audiodev wav,id=snd0,path=%s,out.frequency=8000,"
                      "out.channels=2,out.format=s16", wav);

    /* Before anything is loaded: the pipe is empty, no interrupt */
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PM | APC_PD | APC_IP), ==, APC_PM | APC_PD);

    /* Two pages mapped at BUF_DVMA, the second buffer on the second */
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);         /* 16 MB range, enabled */
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    memset(buf, ULAW_NEG, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);

    /* Loaded, but the codec has not asked for samples: nothing taken */
    qtest_clock_step(qts, 50 * 1000 * 1000);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PI | APC_PD | APC_IP), ==, 0);
    g_assert_false(level_pending(qts, CS_LEVEL));

    /* PEN: the first buffer is taken at the next audio callback */
    codec_write(qts, CS_ICONF, CS_PEN);
    t1 = wait_csr(qts, APC_PI, 100);
    g_assert_cmpint(t1, <=, 20);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_IP | APC_PD | APC_PM), ==, APC_IP | APC_PD);
    g_assert_cmphex(qtest_readl(qts, APC_PVA) & 0xfffff000, ==, BUF_DVMA);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), <=, BUF_LEN);
    g_assert_true(level_pending(qts, CS_LEVEL));
    g_assert_true(qtest_readl(qts, INTCTL_SYS) & (1u << CS_INTBIT));
    g_assert_false(qtest_readl(qts, INTCTL_CPU0) & OTHER_LEVELS);

    /* The driver clears PI and loads the second buffer */
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_PI | APC_IP));
    g_assert_false(level_pending(qts, CS_LEVEL));
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PD);

    /* It takes the second one when the first has played: about 100 ms */
    t2 = wait_csr(qts, APC_PI, 300);
    g_assert_cmpint(t2, >=, 80);
    g_assert_cmpint(t2, <=, 130);
    g_assert_cmphex(qtest_readl(qts, APC_PVA) & 0xfffff000, ==,
                    BUF_DVMA + BUF2_OFFSET);
    g_assert_true(qtest_readl(qts, APC_CSR) & APC_PD);
    g_assert_true(level_pending(qts, CS_LEVEL));
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);

    /* No third buffer: the pipe runs empty when the second has played */
    t2 = wait_csr(qts, APC_PMI, 300);
    g_assert_cmpint(t2, >=, 80);
    g_assert_cmpint(t2, <=, 130);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_IP | APC_PM | APC_PD), ==,
                    APC_IP | APC_PM | APC_PD);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, 0);
    g_assert_cmphex(qtest_readl(qts, APC_PVA), ==,
                    BUF_DVMA + BUF2_OFFSET + BUF_LEN);
    g_assert_true(level_pending(qts, CS_LEVEL));

    /* At once PMI cleared and the DMA off, as a driver may: quiet */
    qtest_writel(qts, APC_CSR, APC_PMI);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_IP);
    g_assert_false(level_pending(qts, CS_LEVEL));
    /* The backend still plays what was taken ahead; then the file */
    qtest_clock_step(qts, 300 * 1000 * 1000);
    qtest_quit(qts);
    check_wav(wav);
    unlink(wav);
}

/*
 * PUR in I11: set while the codec has nothing to play, clear while it
 * plays. Solaris's audiocs waits for it after it stops the playback DMA
 * (100000 reads of I11 at most); without it audioplay came back late.
 */
static void test_underrun(void)
{
    uint8_t buf[BUF_LEN];
    QTestState *qts;

    qts = qtest_init("-machine SS-5,audiodev=snd0 -audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    /* Nothing given to the codec yet, with or without PEN */
    g_assert_true(codec_read(qts, CS_ESI) & CS_ESI_PUR);
    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);

    /* Playing the 100 ms buffer: no underrun */
    wait_csr(qts, APC_PI, 100);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    g_assert_false(codec_read(qts, CS_ESI) & CS_ESI_PUR);
    qtest_clock_step(qts, 50 * 1000 * 1000);
    g_assert_false(codec_read(qts, CS_ESI) & CS_ESI_PUR);

    /* Played: the pipe is empty, and so is the codec */
    wait_csr(qts, APC_PMI, 200);
    g_assert_true(codec_read(qts, CS_ESI) & CS_ESI_PUR);

    /* audiocs's stop: pause, then PUR at once, without the clock moving */
    qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES | APC_PPAUSE);
    g_assert_true(qtest_readl(qts, APC_CSR) & APC_PM);
    qtest_writel(qts, APC_CSR, APC_IE | APC_PIE | APC_PMIE);
    g_assert_true(codec_read(qts, CS_ESI) & CS_ESI_PUR);
    /* I11 stays read only */
    codec_write(qts, CS_ESI, 0x00);
    g_assert_true(codec_read(qts, CS_ESI) & CS_ESI_PUR);
    qtest_quit(qts);
}

/* DMA off drops the buffers, and the reset bit clears the APC */
static void test_stop_reset(void)
{
    QTestState *qts = qtest_init("-machine SS-5,audiodev=snd0 "
                                 "-audiodev none,id=snd0");

    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    g_assert_true(level_pending(qts, CS_LEVEL));

    /* DMA off: the buffer is dropped, the pipe empty */
    qtest_writel(qts, APC_CSR, APC_PI | (APC_ENABLES & ~APC_PDMA_GO));
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, 0);
    g_assert_true(qtest_readl(qts, APC_CSR) & APC_PM);
    g_assert_false(level_pending(qts, CS_LEVEL));

    /* Reset: CSR back to the empty state, nothing pending */
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, 0x1);
    g_assert_cmphex(qtest_readl(qts, APC_CSR) & ~0x1, ==,
                    APC_PM | APC_PD | 0x800 | 0x400);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, 0);
    qtest_quit(qts);
}

/*
 * A short sound, as SimCity's audiomixer writes them: one buffer of 40
 * bytes (5 ms). SunOS's interrupt handler looks at PMI before PI and acts
 * on PMI only after a PI has found nothing more to load, so the two must
 * come in two interrupts: PI first, PMI only after PI has been cleared
 * and the codec has played the buffer. Before the fix both were set in
 * the same audio callback.
 */
#define SHORT_LEN       40

static void test_short_buffer(void)
{
    QTestState *qts;
    uint8_t buf[SHORT_LEN];
    uint32_t csr;
    int64_t ms;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, SHORT_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);

    /* The first interrupt: PI alone */
    for (ms = 0; ms < 100; ms++) {
        csr = qtest_readl(qts, APC_CSR);
        if (csr & (APC_PI | APC_PMI)) {
            break;
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    g_assert_cmpint(ms, <, 100);
    g_assert_cmphex(csr & (APC_PI | APC_PMI), ==, APC_PI);

    /* While the driver has not cleared PI, no PMI, however long */
    qtest_clock_step(qts, 50 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PMI);

    /*
     * PI cleared, nothing more loaded: the buffer has long been played,
     * so PMI comes at once, as an interrupt of its own
     */
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    g_assert_cmpint(wait_csr(qts, APC_PMI, 20), ==, 0);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_IP | APC_PI | APC_PM), ==, APC_IP | APC_PM);
    g_assert_true(level_pending(qts, CS_LEVEL));
    qtest_quit(qts);
}

/*
 * A long buffer and then a short one: the short one's PI comes when the
 * codec gets to it, and its PMI not before the codec has played it.
 */
static void test_short_tail(void)
{
    QTestState *qts;
    uint8_t buf[BUF_LEN];
    int64_t t_pi, t_pmi;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, SHORT_LEN);

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, SHORT_LEN);

    /* PI for the 5 ms buffer when the 100 ms one has played, PMI apart */
    t_pi = wait_csr(qts, APC_PI, 300);
    g_assert_cmpint(t_pi, >=, 80);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PMI);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    t_pmi = wait_csr(qts, APC_PMI, 100);
    g_assert_cmpint(t_pmi, >=, 3);
    g_assert_cmpint(t_pmi, <=, 20);
    qtest_quit(qts);
}

/*
 * A driver that loads the next buffer as soon as the next registers are
 * free (PD), without waiting for the PI: 800 bytes, then 40, then 40 more
 * when PD shows. Each buffer taken must give a PI of its own, so PD must
 * not show before the PI of the buffer that was taken.
 */
static void test_load_on_pd(void)
{
    QTestState *qts;
    uint8_t buf[BUF_LEN];
    uint32_t csr;
    int64_t ms;
    int npi = 0, npmi = 0;
    bool loaded = false;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, SHORT_LEN);

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    npi++;
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, SHORT_LEN);

    for (ms = 0; ms < 400; ms++) {
        csr = qtest_readl(qts, APC_CSR);
        if (!loaded && (csr & APC_PD) && !(csr & APC_PI)) {
            /* the same 40 bytes once more */
            qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
            qtest_writel(qts, APC_PNC, SHORT_LEN);
            loaded = true;
        }
        if (csr & APC_PI) {
            npi++;
            qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
        }
        if (csr & APC_PMI) {
            npmi++;
            qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES);
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    g_assert_true(loaded);
    g_assert_cmpint(npi, ==, 3);
    g_assert_cmpint(npmi, ==, 1);
    qtest_quit(qts);
}

/*
 * A stream of short buffers, each loaded when the PI for the one before
 * comes: 20 times 40 bytes are 100 ms of sound and must play in that
 * time, one after the other. Taken only at the audio callbacks, every
 * 10 ms, each 5 ms buffer was followed by 5 ms of nothing.
 */
#define CHAIN_BUFS      20

static void test_short_chain(void)
{
    QTestState *qts;
    uint8_t buf[SHORT_LEN];
    uint32_t csr;
    int64_t ms;
    int loaded = 1;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, SHORT_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);

    for (ms = 0; ms < 400; ms++) {
        csr = qtest_readl(qts, APC_CSR);
        if (csr & APC_PMI) {
            break;
        }
        if (csr & APC_PI) {
            /* never with the PMI: that is short-buffer's case */
            qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
            if (loaded < CHAIN_BUFS) {
                qtest_writel(qts, APC_PNVA, BUF_DVMA);
                qtest_writel(qts, APC_PNC, SHORT_LEN);
                loaded++;
            }
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    g_assert_cmpint(loaded, ==, CHAIN_BUFS);
    g_assert_cmpint(ms, >=, 95);
    g_assert_cmpint(ms, <=, 125);
    qtest_quit(qts);
}

/*
 * The same stream from a driver that loads each buffer only on the PMI of
 * the one before, as OpenBSD's does. It comes a moment after the pipe ran
 * empty, and must follow without a gap: the codec asks for samples all the
 * time. Taken only at the next audio callback, each left some ms of nothing.
 */
static void test_pmi_chain(void)
{
    QTestState *qts;
    uint8_t buf[SHORT_LEN];
    uint32_t csr;
    int64_t ms;
    int loaded = 1, npi = 0;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, SHORT_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);

    for (ms = 0; ms < 600; ms++) {
        csr = qtest_readl(qts, APC_CSR);
        qtest_writel(qts, APC_CSR, (csr & (APC_PI | APC_PMI)) | APC_ENABLES);
        if (csr & APC_PI) {
            npi++;
        }
        if (csr & APC_PMI) {
            if (loaded == CHAIN_BUFS) {
                break;
            }
            qtest_writel(qts, APC_PNVA, BUF_DVMA);
            qtest_writel(qts, APC_PNC, SHORT_LEN);
            loaded++;
            /* no PI yet: the driver is still in its interrupt handler */
            g_assert_false(qtest_readl(qts, APC_CSR) & APC_PI);
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    g_assert_cmpint(loaded, ==, CHAIN_BUFS);
    g_assert_cmpint(npi, ==, CHAIN_BUFS);
    g_assert_cmpint(ms, >=, 95);
    g_assert_cmpint(ms, <=, 125);
    qtest_quit(qts);
}

/*
 * FreeBSD turns the DMA off to stop, then waits for the codec's underrun flag
 * and complains after half a second without it.
 */
static void test_underrun_go_off(void)
{
    QTestState *qts;
    uint8_t buf[SHORT_LEN];

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, SHORT_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    g_assert_cmphex(codec_read(qts, 11) & 0x40, ==, 0);
    qtest_writel(qts, APC_CSR, 0);
    g_assert_cmphex(codec_read(qts, 11) & 0x40, ==, 0x40);
    qtest_quit(qts);
}

static void migrate_to_file(QTestState *qts, const char *uri)
{
    QDict *rsp;
    const char *status;
    int i;

    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    for (i = 0; i < 3000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-migrate'}");
        status = qdict_haskey(rsp, "status") ? qdict_get_str(rsp, "status")
                                             : "";
        if (!strcmp(status, "completed")) {
            qobject_unref(rsp);
            return;
        }
        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/*
 * The destination loads the file and resumes before our QMP client has
 * connected, so its RESUME event is lost: poll the status instead.
 */
static void wait_running(QTestState *qts)
{
    QDict *rsp;
    bool running;
    int i;

    for (i = 0; i < 1000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-status'}");
        running = !strcmp(qdict_get_str(rsp, "status"), "running");
        qobject_unref(rsp);
        if (running) {
            return;
        }
        g_usleep(10 * 1000);
    }
    g_error("destination not running 10 s after -incoming");
}

/*
 * A migration in the middle of a short sound: the 40 bytes have been
 * taken and PI is set, the driver has not cleared it yet, and PMI waits
 * behind it. On the other side the PI is cleared, and PMI must still
 * come: SunOS's AUDIO_DRAIN sleeps until it does.
 */
static void test_migrate(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src, *dst;
    uint8_t buf[SHORT_LEN];
    uint32_t csr;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    src = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(src, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(src, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(src, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(src, BUF_RAM, buf, sizeof(buf));
    codec_write(src, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(src, APC_PNVA, BUF_DVMA);
    qtest_writel(src, APC_PNC, SHORT_LEN);
    qtest_writel(src, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(src, CS_ICONF, CS_PEN);
    wait_csr(src, APC_PI, 100);
    csr = qtest_readl(src, APC_CSR);
    g_assert_cmphex(csr & (APC_PI | APC_PMI), ==, APC_PI);
    migrate_to_file(src, uri);
    qtest_quit(src);

    dst = qtest_initf("-machine SS-5,audiodev=snd0 -audiodev none,id=snd0 "
                      "-incoming %s", uri);
    wait_running(dst);
    csr = qtest_readl(dst, APC_CSR);
    g_assert_cmphex(csr & (APC_PI | APC_PMI), ==, APC_PI);
    g_assert_true(level_pending(dst, CS_LEVEL));

    /* The driver clears the PI; the buffer plays out, then PMI */
    qtest_writel(dst, APC_CSR, APC_PI | APC_ENABLES);
    g_assert_cmpint(wait_csr(dst, APC_PMI, 100), <=, 20);
    g_assert_true(level_pending(dst, CS_LEVEL));
    qtest_quit(dst);
    unlink(path);
}

/*
 * The codec's INT status bit and I24's PI come with the APC's playback
 * interrupts: Linux ignores an interrupt without INT. Writing I24 clears
 * the flags written as 0 and INT with the last one; writing the status
 * register clears INT and all of I24's flags. They do not drive the interrupt line: SunOS never
 * clears them, and the line follows the APC CSR alone.
 */
static void test_codec_int(void)
{
    QTestState *qts;
    uint8_t buf[BUF_LEN];

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    g_assert_false(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT), ==, 0);

    /* The APC's PI sets INT and I24's PI */
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    g_assert_true(level_pending(qts, CS_LEVEL));
    g_assert_true(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT) & CS_IRQ_PI, ==, CS_IRQ_PI);

    /* PI cleared in the APC only, as SunOS does: the line goes, INT stays */
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    g_assert_false(level_pending(qts, CS_LEVEL));
    g_assert_true(codec_int(qts));

    /* A 1 written to I24's PI keeps it; a 0 clears it, and INT with it */
    codec_write(qts, CS_IRQSTAT, CS_IRQ_PI);
    g_assert_true(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT) & CS_IRQ_PI, ==, CS_IRQ_PI);
    codec_write(qts, CS_IRQSTAT, 0);
    g_assert_false(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT), ==, 0);

    /*
     * No next buffer: PMI sets them again; a status write clears INT and
     * I24's PI, CI and TI
     */
    wait_csr(qts, APC_PMI, 300);
    g_assert_true(level_pending(qts, CS_LEVEL));
    g_assert_true(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT) & CS_IRQ_PI, ==, CS_IRQ_PI);
    qtest_writeb(qts, CS_STATUS, 0);
    g_assert_false(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT) & CS_IRQ_ALL, ==, 0);
    /* the line still follows the APC */
    g_assert_true(level_pending(qts, CS_LEVEL));
    qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES);
    g_assert_false(level_pending(qts, CS_LEVEL));
    qtest_quit(qts);
}

/* The frames of sound in a wav file, after any silence before them */
static gsize wav_sound_frames(const char *path)
{
    g_autofree uint8_t *wav = NULL;
    gsize len, frames, start, sound;

    g_assert_true(g_file_get_contents(path, (gchar **)&wav, &len, NULL));
    g_assert_cmpuint(len, >, 44);
    frames = (len - 44) / 4;
    for (start = 0; start < frames; start++) {
        if (lduw_le_p(wav + 44 + 4 * start) != 0) {
            break;
        }
    }
    for (sound = 0; start + sound < frames; sound++) {
        if (lduw_le_p(wav + 44 + 4 * (start + sound)) == 0) {
            break;
        }
    }
    return sound;
}

/*
 * A stop in the middle of a buffer, as Linux stops when its last period
 * has played: the driver zeroes the counts and turns the DMA off while
 * the APC has taken up to 50 ms past the codec's position. What was
 * taken past that point must not reach the audiodev: the wav file must
 * end where the codec was at the stop. playback checks that a stop at
 * PMI still plays everything that was taken.
 */
#define STOP_MS         40

static void test_mid_stop(void)
{
    g_autofree char *wav = NULL;
    uint8_t buf[BUF_LEN];
    QTestState *qts;
    gsize sound;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.wav", &wav, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf("-machine SS-5,audiodev=snd0 "
                      "-audiodev wav,id=snd0,path=%s,out.frequency=8000,"
                      "out.channels=2,out.format=s16", wav);
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);

    /* The codec starts on the buffer with its PI */
    wait_csr(qts, APC_PI, 100);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_clock_step(qts, STOP_MS * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PMI);

    /* Linux's stop: counts to 0, then the DMA off */
    qtest_writel(qts, APC_PNC, 0);
    qtest_writel(qts, APC_PNVA, 0);
    qtest_writel(qts, APC_PC, 0);
    qtest_writel(qts, APC_PVA, 0);
    qtest_writel(qts, APC_CSR, APC_IE | APC_PIE | APC_PMIE);
    qtest_clock_step(qts, 300 * 1000 * 1000);
    qtest_quit(qts);

    /* What the codec played in STOP_MS ms at 8000 Hz, and no more */
    sound = wav_sound_frames(wav);
    g_assert_cmpuint(sound, >=, (STOP_MS - 2) * 8);
    g_assert_cmpuint(sound, <=, (STOP_MS + 2) * 8);
    unlink(wav);
}

/*
 * A migration while the APC has taken samples ahead of the codec: 20 ms
 * into a 100 ms buffer it has taken up to 70 ms of it. On the other side
 * the address and count must read as before (the codec's position), the
 * codec must play the rest of the buffer, what was taken ahead included,
 * and PMI must come when it has, 80 ms later.
 */
static void test_migrate_fifo(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    g_autofree char *wav = NULL;
    QTestState *src, *dst;
    uint8_t buf[BUF_LEN];
    uint32_t pva, pc;
    int64_t t, now;
    gsize sound;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.wav", &wav, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    src = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(src, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(src, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(src, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(src, BUF_RAM, buf, sizeof(buf));
    codec_write(src, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(src, APC_PNVA, BUF_DVMA);
    qtest_writel(src, APC_PNC, BUF_LEN);
    qtest_writel(src, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(src, CS_ICONF, CS_PEN);
    wait_csr(src, APC_PI, 100);
    qtest_writel(src, APC_CSR, APC_PI | APC_ENABLES);
    qtest_clock_step(src, 20 * 1000 * 1000);

    /* The codec's position, about 160 bytes in, not the APC's */
    now = qtest_clock_step(src, 1);
    pva = qtest_readl(src, APC_PVA);
    pc = qtest_readl(src, APC_PC);
    g_assert_cmphex(pva + pc, ==, BUF_DVMA + BUF_LEN);
    g_assert_cmpuint(pc, >=, BUF_LEN - 180);
    g_assert_cmpuint(pc, <=, BUF_LEN - 150);
    migrate_to_file(src, uri);
    qtest_quit(src);

    dst = qtest_initf("-machine SS-5,audiodev=snd0 "
                      "-audiodev wav,id=snd0,path=%s,out.frequency=8000,"
                      "out.channels=2,out.format=s16 -incoming %s", wav, uri);
    wait_running(dst);
    /*
     * Under TCG and KVM the virtual clock goes on from the source's; the
     * qtest clock starts at 0 in each process, so set it
     */
    qtest_clock_step(dst, now - qtest_clock_step(dst, 1));
    g_assert_cmphex(qtest_readl(dst, APC_PVA), ==, pva);
    g_assert_cmphex(qtest_readl(dst, APC_PC), ==, pc);

    /* PMI when the codec has played the other 80 ms */
    t = wait_csr(dst, APC_PMI, 200);
    g_assert_cmpint(t, >=, 75);
    g_assert_cmpint(t, <=, 90);
    qtest_writel(dst, APC_CSR, APC_PMI | APC_ENABLES);
    qtest_clock_step(dst, 300 * 1000 * 1000);
    qtest_quit(dst);

    /* All of those 80 ms reached the audiodev, 640 frames */
    sound = wav_sound_frames(wav);
    g_assert_cmpuint(sound, >=, 620);
    g_assert_cmpuint(sound, <=, 660);
    unlink(wav);
    unlink(path);
}

/*
 * Registers read back what was written, I3 (right auxiliary #2 input)
 * too: Solaris 8 and 9 write 0x88 to it and check. Its neighbours and the
 * read only registers come first, as they were before I3 could be read.
 */
#define CS_AUX2_L       2
#define CS_AUX2_R       3
#define CS_AUX1_L       4
#define CS_AUX1_R       5
#define CS_VERSION      25

static void test_registers(void)
{
    QTestState *qts = qtest_init("-machine SS-5,audiodev=snd0 "
                                 "-audiodev none,id=snd0");
    uint8_t ver = codec_read(qts, CS_VERSION);

    /* The other auxiliary inputs read back, each its own value */
    codec_write(qts, CS_AUX2_L, 0x9f);
    codec_write(qts, CS_AUX1_L, 0x84);
    codec_write(qts, CS_AUX1_R, 0x85);
    g_assert_cmphex(codec_read(qts, CS_AUX2_L), ==, 0x9f);
    g_assert_cmphex(codec_read(qts, CS_AUX1_L), ==, 0x84);
    g_assert_cmphex(codec_read(qts, CS_AUX1_R), ==, 0x85);

    /* I11 and I25 ignore writes; idle, I11 has only PUR */
    codec_write(qts, CS_ESI, 0xff);
    g_assert_cmphex(codec_read(qts, CS_ESI), ==, CS_ESI_PUR);
    codec_write(qts, CS_VERSION, ver ^ 0xff);
    g_assert_cmphex(codec_read(qts, CS_VERSION), ==, ver);

    /* I3: what was written, and its neighbours keep theirs */
    codec_write(qts, CS_AUX2_R, 0x88);
    g_assert_cmphex(codec_read(qts, CS_AUX2_R), ==, 0x88);
    codec_write(qts, CS_AUX2_R, 0x1f);
    g_assert_cmphex(codec_read(qts, CS_AUX2_R), ==, 0x1f);
    g_assert_cmphex(codec_read(qts, CS_AUX2_L), ==, 0x9f);
    g_assert_cmphex(codec_read(qts, CS_AUX1_L), ==, 0x84);

    /* A reset clears it, as it does the others */
    qtest_writel(qts, APC_CSR, 0x1);
    g_assert_cmphex(codec_read(qts, CS_AUX2_L), ==, 0);
    g_assert_cmphex(codec_read(qts, CS_AUX2_R), ==, 0);
    qtest_quit(qts);
}

/*
 * SunOS 4.1.4's abort of a play (Ctrl-C, AUDIO_FLUSH), in its order: with
 * one buffer playing and the next loaded it pauses the APC, reads the
 * counts, turns PEN off and unmaps the buffers. At the next open it
 * unpauses, loads only a next buffer and turns PEN on. That buffer must be
 * the first one played, with its PI, and nothing may be read from the
 * unmapped pages: the IOMMU's fault interrupt is level 15, which SunOS
 * never clears. The old current buffer was played from them.
 */
#define BUF3_OFFSET     0x2000          /* the new buffer, on the third page */

static void test_pause_abort(void)
{
    QTestState *qts;
    uint8_t buf[BUF_LEN];
    uint32_t csr;
    int64_t t;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 8, ((BUF_RAM + BUF3_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, sizeof(buf));
    memset(buf, ULAW_NEG, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF3_OFFSET, buf, sizeof(buf));

    /* The first play: one buffer taken, the next loaded, 20 ms in */
    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_clock_step(qts, 20 * 1000 * 1000);

    /* The abort: pause, PMI cleared, the counts read, PEN off, unmapped */
    qtest_writel(qts, APC_CSR, APC_ENABLES | APC_PPAUSE);
    g_assert_true(qtest_readl(qts, APC_CSR) & APC_PM);
    qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES | APC_PPAUSE);
    g_assert_cmpuint(qtest_readl(qts, APC_PNC), ==, BUF_LEN);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), <, BUF_LEN);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), >, 0);
    codec_write(qts, CS_ICONF, 0);
    qtest_writel(qts, IOPTE_TABLE, 0);
    qtest_writel(qts, IOPTE_TABLE + 4, 0);
    qtest_writel(qts, IOMMU_PGFLUSH, BUF_DVMA);
    qtest_writel(qts, IOMMU_PGFLUSH, BUF_DVMA + BUF2_OFFSET);
    qtest_clock_step(qts, 500 * 1000 * 1000);

    /* The next open: PIE off, unpaused, a new next buffer, PEN */
    qtest_writel(qts, APC_CSR, (APC_ENABLES & ~APC_PIE) | APC_PPAUSE);
    qtest_writel(qts, APC_CSR, APC_ENABLES & ~APC_PIE);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF3_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);

    /* Nothing faulted, and the new buffer is taken at once, with its PI */
    t = wait_csr(qts, APC_PI, 200);
    g_assert_false(qtest_readl(qts, INTCTL_SYS) & (1u << IOMMU_INTBIT));
    g_assert_false(qtest_readl(qts, IOMMU_AFSR) & IOMMU_AFSR_ERR);
    g_assert_cmpint(t, <=, 20);
    g_assert_cmphex(qtest_readl(qts, APC_PVA) & 0xfffff000, ==,
                    BUF_DVMA + BUF3_OFFSET);

    /* It plays to the end and the pipe runs empty, still without a fault */
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    t = wait_csr(qts, APC_PMI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 130);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PM | APC_PD), ==, APC_PM | APC_PD);
    g_assert_false(qtest_readl(qts, INTCTL_SYS) & (1u << IOMMU_INTBIT));
    g_assert_false(qtest_readl(qts, IOMMU_AFSR) & IOMMU_AFSR_ERR);
    qtest_quit(qts);
}

/*
 * A pause with PEN on keeps the buffers, with or without the abort above:
 * at the resume the APC goes on where it stopped. Paused 20 ms into a
 * 100 ms buffer, when the APC has taken 70 ms of it, the 50 ms taken
 * ahead play during the pause, as before; after the resume the other
 * 30 ms play, then the next buffer with its PI (about 40 ms after the
 * resume, at the audio callbacks), and the pipe runs empty 100 ms later.
 */
static void test_pause_resume(void)
{
    QTestState *qts;
    uint8_t buf[BUF_LEN];
    int64_t t;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_clock_step(qts, 20 * 1000 * 1000);

    qtest_writel(qts, APC_CSR, APC_ENABLES | APC_PPAUSE);
    qtest_clock_step(qts, 200 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_PI | APC_PMI));
    g_assert_cmpuint(qtest_readl(qts, APC_PNC), ==, BUF_LEN);

    qtest_writel(qts, APC_CSR, APC_ENABLES);
    t = wait_csr(qts, APC_PI, 300);
    g_assert_cmpint(t, >=, 30);
    g_assert_cmpint(t, <=, 50);
    g_assert_cmphex(qtest_readl(qts, APC_PVA) & 0xfffff000, ==,
                    BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    t = wait_csr(qts, APC_PMI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 130);
    g_assert_false(qtest_readl(qts, INTCTL_SYS) & (1u << IOMMU_INTBIT));
    qtest_quit(qts);
}

/*
 * A buffer at a DVMA address without an IOMMU mapping: the APC stops with
 * EI (EIE enabled, as SunOS has it) at its first read of it, the buffers
 * are dropped and the pipe is empty, and it does not read the address
 * again: once the IOMMU's fault is cleared it stays clear. Before, the APC
 * read it again at every audio callback and played what it got.
 */
static void test_dma_error(void)
{
    QTestState *qts;
    uint32_t csr;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);         /* nothing mapped */
    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES | APC_EIE);
    codec_write(qts, CS_ICONF, CS_PEN);

    /* EI; the buffer was taken from the next registers first (its PI) */
    g_assert_cmpint(wait_csr(qts, APC_EI, 100), <=, 20);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_IP | APC_EI | APC_PM | APC_PD), ==,
                    APC_IP | APC_EI | APC_PM | APC_PD);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, 0);
    g_assert_true(level_pending(qts, CS_LEVEL));

    /* EI and PI cleared with 1s: the line goes */
    qtest_writel(qts, APC_CSR, APC_EI | APC_PI | APC_ENABLES | APC_EIE);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_EI | APC_PI | APC_IP));
    g_assert_false(level_pending(qts, CS_LEVEL));

    /*
     * The fault, once: cleared, it does not come back, and no PMI. A read
     * that faults is latched but does not interrupt the CPU on sun4m
     * (sun4m-iommu.read-fault-irq is off there).
     */
    g_assert_false(qtest_readl(qts, INTCTL_SYS) & (1u << IOMMU_INTBIT));
    g_assert_true(qtest_readl(qts, IOMMU_AFSR) & IOMMU_AFSR_ERR);
    qtest_writel(qts, IOMMU_AFSR, 0);
    g_assert_false(qtest_readl(qts, INTCTL_SYS) & (1u << IOMMU_INTBIT));
    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, INTCTL_SYS) & (1u << IOMMU_INTBIT));
    g_assert_false(qtest_readl(qts, IOMMU_AFSR) & IOMMU_AFSR_ERR);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_PMI | APC_EI | APC_IP));
    qtest_quit(qts);
}

/*
 * Solaris loads two buffers before it sets GO. The first moves into the
 * empty current registers and the second waits in the next ones: both
 * must play, each with its PI, and PD must stay clear until the codec
 * gets to the second. With one pair of registers the second load
 * replaced the first, and the first buffer's sound was lost.
 */
static void test_two_loads(void)
{
    g_autofree char *wav = NULL;
    uint8_t buf[BUF_LEN];
    QTestState *qts;
    uint32_t csr;
    int64_t t;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.wav", &wav, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf("-machine SS-5,audiodev=snd0 "
                      "-audiodev wav,id=snd0,path=%s,out.frequency=8000,"
                      "out.channels=2,out.format=s16", wav);
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    memset(buf, ULAW_NEG, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    /* Both loads before GO, with nothing in between */
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, BUF_LEN);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    g_assert_cmphex(qtest_readl(qts, APC_PVA), ==, BUF_DVMA);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);

    /* Nothing taken and no PI before PEN; both pairs are loaded */
    qtest_clock_step(qts, 50 * 1000 * 1000);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PI | APC_PMI | APC_PD | APC_PM | APC_IP),
                    ==, 0);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, BUF_LEN);

    /* PEN: the first buffer's PI; the second still waits, so no PD */
    codec_write(qts, CS_ICONF, CS_PEN);
    t = wait_csr(qts, APC_PI, 100);
    g_assert_cmpint(t, <=, 20);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PD | APC_PM | APC_PMI), ==, 0);
    g_assert_true(level_pending(qts, CS_LEVEL));
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    g_assert_false(level_pending(qts, CS_LEVEL));

    /* The second buffer's PI when the first has played, then PD */
    t = wait_csr(qts, APC_PI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 130);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PMI);
    g_assert_true(qtest_readl(qts, APC_CSR) & APC_PD);
    g_assert_cmphex(qtest_readl(qts, APC_PVA) & 0xfffff000, ==,
                    BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);

    /* And the pipe runs empty when that one has played */
    t = wait_csr(qts, APC_PMI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 130);
    qtest_writel(qts, APC_CSR, APC_PMI);
    qtest_clock_step(qts, 300 * 1000 * 1000);
    qtest_quit(qts);
    /* every sample of both buffers, the first one first */
    check_wav(wav);
    unlink(wav);
}

/*
 * A zero next count unloads a buffer that was moved into the current
 * registers before the codec got to it: nothing of it plays and no PI
 * comes for it. A buffer loaded after that plays as the first.
 */
static void test_moved_unload(void)
{
    QTestState *qts;
    uint8_t buf[BUF_LEN];
    uint32_t csr;
    int64_t t;

    qts = qtest_init("-machine SS-5,audiodev=snd0 "
                     "-audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, SHORT_LEN);

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_PNC, 0);
    g_assert_cmpuint(qtest_readl(qts, APC_PC), ==, 0);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PD | APC_PM), ==, APC_PD | APC_PM);

    /* The short buffer alone: its PI, then PMI about 5 ms on */
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, SHORT_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    t = wait_csr(qts, APC_PI, 100);
    g_assert_cmpint(t, <=, 20);
    g_assert_cmphex(qtest_readl(qts, APC_PVA) & 0xfffff000, ==,
                    BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    t = wait_csr(qts, APC_PMI, 100);
    g_assert_cmpint(t, <=, 20);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PI);
    qtest_quit(qts);
}

/*
 * Capture. The codec records the machine's audiodev input; -audiodev none
 * gives silence at the codec's rate, which each format encodes as one
 * byte value. The buffers are filled with CAP_FILL first, so what the APC
 * wrote, and where it stopped, can be read back.
 */
#define APC_CVA         (CS_BASE + 0x20)
#define APC_CC          (CS_BASE + 0x24)
#define APC_CNVA        (CS_BASE + 0x28)
#define APC_CNC         (CS_BASE + 0x2c)
#define APC_CI          0x00200000
#define APC_CIE         0x00020000
#define APC_CM          0x00000800
#define APC_CD          0x00000400
#define APC_CMI         0x00000200
#define APC_CMIE        0x00000100
#define APC_CPAUSE      0x00000040
#define APC_CDMA_GO     0x00000004
#define APC_CENABLES    (APC_IE | APC_CIE | APC_CMIE | APC_CDMA_GO)

#define CS_MODE         12
#define CS_MODE2        0x40
#define CS_CFMT         28
#define CS_CEN          0x02
#define CS_IRQ_CI       0x20
#define CS_FMT_ULAW     0x20            /* u-law, mono */
#define CS_FMT_ALAW     0x60            /* A-law, mono */
#define CS_FMT_S16BE_ST 0xd0            /* 16-bit big endian, stereo */
#define CS_PFMT_U8_8K   0x00            /* 8-bit unsigned, mono, 8000 Hz */

#define CAP_FILL        0x5a
#define CAP_GUARD       16              /* after each buffer, not written */
#define SILENCE_ULAW    0xff
#define SILENCE_ALAW    0xd5
#define SILENCE_U8      0x80

static QTestState *cap_init_args(uint8_t pfmt, uint8_t cfmt, bool mode2,
                                 uint32_t iopte_flags, const char *args)
{
    QTestState *qts;
    uint8_t fill[BUF2_OFFSET + BUF_LEN + CAP_GUARD];

    qts = qtest_initf("-machine SS-5,audiodev=snd0 "
                      "-audiodev none,id=snd0 %s", args);
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | iopte_flags);
    qtest_writel(qts, IOPTE_TABLE + 4,
                 ((BUF_RAM + BUF2_OFFSET) >> 4) | iopte_flags);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(fill, CAP_FILL, sizeof(fill));
    qtest_memwrite(qts, BUF_RAM, fill, sizeof(fill));
    if (mode2) {
        codec_write(qts, CS_MODE, CS_MODE2);
    }
    codec_write(qts, CS_PFMT, pfmt);
    codec_write(qts, CS_CFMT, cfmt);
    return qts;
}

static QTestState *cap_init(uint8_t pfmt, uint8_t cfmt, bool mode2,
                            uint32_t iopte_flags)
{
    return cap_init_args(pfmt, cfmt, mode2, iopte_flags, "");
}

/* Bytes equal to val in len bytes at addr */
static gsize cap_count(QTestState *qts, uint64_t addr, gsize len,
                       uint8_t val)
{
    g_autofree uint8_t *buf = g_malloc(len);
    gsize i, n = 0;

    qtest_memread(qts, addr, buf, len);
    for (i = 0; i < len; i++) {
        n += buf[i] == val;
    }
    return n;
}

/*
 * Capture as NetBSD and Linux start it: the first buffer moves into the
 * empty current registers at once (CD set again), the second waits in
 * the next ones. Nothing is recorded before CEN. Then the first buffer's
 * CI comes with its first samples, the second's when the first is full,
 * 100 ms later at 8000 Hz u-law, with CD set, and CMI when the second is
 * full and nothing is loaded. Every byte of both buffers is u-law
 * silence and nothing past them is written. A buffer loaded after that
 * gets its CI with its first samples; capture DMA off drops it.
 */
static void test_capture(void)
{
    QTestState *qts;
    uint32_t csr;
    int64_t t;
    gsize n;

    qts = cap_init(CS_PFMT_ULAW_8K, CS_FMT_ULAW, true, 0x6);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_CM | APC_CD | APC_IP), ==, APC_CM | APC_CD);

    qtest_writel(qts, APC_CNVA, BUF_DVMA);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    g_assert_cmphex(qtest_readl(qts, APC_CVA), ==, BUF_DVMA);
    g_assert_cmpuint(qtest_readl(qts, APC_CC), ==, BUF_LEN);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_CM | APC_CD), ==, APC_CM | APC_CD);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CMI | APC_CENABLES);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_CM | APC_CD | APC_CI), ==, APC_CD);
    qtest_writel(qts, APC_CNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_CD);

    /* GO, but no CEN: nothing recorded, no CI */
    qtest_clock_step(qts, 50 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_CI | APC_IP));
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL), ==,
                     BUF_LEN);
    g_assert_false(level_pending(qts, CS_LEVEL));

    /* CEN: the first samples and the first buffer's CI */
    codec_write(qts, CS_ICONF, CS_CEN);
    t = wait_csr(qts, APC_CI, 100);
    g_assert_cmpint(t, <=, 20);
    g_assert_true(level_pending(qts, CS_LEVEL));
    g_assert_true(codec_int(qts));
    g_assert_cmphex(codec_read(qts, CS_IRQSTAT) & CS_IRQ_ALL, ==, CS_IRQ_CI);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_CD);
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, SILENCE_ULAW), >, 0);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CENABLES);
    qtest_writeb(qts, CS_STATUS, 0);
    g_assert_false(level_pending(qts, CS_LEVEL));

    /* the first is full: the second moves in, CI with CD */
    t = wait_csr(qts, APC_CI, 300);
    g_assert_cmpint(t, >=, 70);
    g_assert_cmpint(t, <=, 110);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_CD | APC_CM | APC_CMI), ==, APC_CD);
    g_assert_cmphex(qtest_readl(qts, APC_CVA) & 0xfffff000, ==,
                    BUF_DVMA + BUF2_OFFSET);
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, SILENCE_ULAW), ==,
                     BUF_LEN);
    g_assert_cmpuint(cap_count(qts, BUF_RAM + BUF_LEN, CAP_GUARD, CAP_FILL),
                     ==, CAP_GUARD);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CENABLES);

    /* the second is full with nothing loaded: CMI, the pipe is empty */
    t = wait_csr(qts, APC_CMI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 110);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_CI | APC_CM | APC_CD), ==, APC_CM | APC_CD);
    g_assert_cmpuint(qtest_readl(qts, APC_CC), ==, 0);
    g_assert_true(level_pending(qts, CS_LEVEL));
    g_assert_cmpuint(cap_count(qts, BUF_RAM + BUF2_OFFSET, BUF_LEN,
                               SILENCE_ULAW), ==, BUF_LEN);
    g_assert_cmpuint(cap_count(qts, BUF_RAM + BUF2_OFFSET + BUF_LEN,
                               CAP_GUARD, CAP_FILL), ==, CAP_GUARD);
    qtest_writel(qts, APC_CSR, APC_CMI | APC_CENABLES);
    g_assert_false(level_pending(qts, CS_LEVEL));

    /* loaded again after that: CI with its first samples */
    qtest_memset(qts, BUF_RAM, CAP_FILL, BUF_LEN);
    qtest_writel(qts, APC_CNVA, BUF_DVMA);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    g_assert_cmpint(wait_csr(qts, APC_CI, 100), <=, 20);
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL), <, BUF_LEN);

    /* capture DMA off: the buffer is dropped and nothing more written */
    qtest_writel(qts, APC_CSR, APC_CI | APC_IE | APC_CIE | APC_CMIE);
    g_assert_cmpuint(qtest_readl(qts, APC_CC), ==, 0);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_CM | APC_CD), ==, APC_CM | APC_CD);
    n = cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL);
    qtest_clock_step(qts, 50 * 1000 * 1000);
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL), ==, n);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_CI | APC_CMI));
    qtest_quit(qts);
}

/*
 * NetBSD's halt_input pauses the capture DMA, waits for CM and turns CEN
 * off, and never turns the DMA off; its next trigger loads a new buffer
 * and unpauses. The paused APC reads as empty (CM), and CEN off then
 * drops the old buffers: the new one alone is written.
 */
static void test_capture_halt(void)
{
    QTestState *qts;
    gsize n;

    qts = cap_init(CS_PFMT_ULAW_8K, CS_FMT_ULAW, true, 0x6);
    qtest_writel(qts, APC_CNVA, BUF_DVMA);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CMI | APC_CENABLES);
    codec_write(qts, CS_ICONF, CS_CEN);
    wait_csr(qts, APC_CI, 100);
    qtest_clock_step(qts, 30 * 1000 * 1000);

    /* halt: pause, CM, CEN off */
    qtest_writel(qts, APC_CSR, APC_CI | APC_CENABLES | APC_CPAUSE);
    g_assert_true(qtest_readl(qts, APC_CSR) & APC_CM);
    codec_write(qts, CS_ICONF, 0);
    g_assert_cmpuint(qtest_readl(qts, APC_CC), ==, 0);
    n = cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL);
    g_assert_cmpuint(n, <, BUF_LEN);

    /* trigger: a new buffer, unpause, CEN: only the new one is written */
    qtest_writel(qts, APC_CNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_CENABLES);
    codec_write(qts, CS_ICONF, CS_CEN);
    g_assert_cmpint(wait_csr(qts, APC_CI, 100), <=, 20);
    qtest_clock_step(qts, 30 * 1000 * 1000);
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL), ==, n);
    g_assert_cmpuint(cap_count(qts, BUF_RAM + BUF2_OFFSET, BUF_LEN,
                               SILENCE_ULAW), >, 0);
    qtest_quit(qts);
}

/* Record until the first buffer is full: when, and the byte it holds */
static int64_t cap_fill_time(QTestState *qts, uint8_t silence)
{
    int64_t t;

    qtest_writel(qts, APC_CNVA, BUF_DVMA);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CMI | APC_CENABLES);
    qtest_writel(qts, APC_CNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    codec_write(qts, CS_ICONF, CS_CEN);
    wait_csr(qts, APC_CI, 100);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CENABLES);
    t = wait_csr(qts, APC_CI, 300);
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, silence), ==, BUF_LEN);
    return t;
}

/*
 * The capture format is I28's in mode 2 and I8's in mode 1, at I8's rate
 * either way: A-law and 16-bit big-endian stereo silence in mode 2, and
 * 8-bit unsigned silence in mode 1 with A-law in I28. 800 bytes of
 * 16-bit stereo at 8000 Hz fill in 25 ms instead of 100.
 */
static void test_capture_formats(void)
{
    QTestState *qts;
    int64_t t;

    qts = cap_init(CS_PFMT_ULAW_8K, CS_FMT_ALAW, true, 0x6);
    t = cap_fill_time(qts, SILENCE_ALAW);
    g_assert_cmpint(t, >=, 70);
    g_assert_cmpint(t, <=, 110);
    qtest_quit(qts);

    qts = cap_init(CS_PFMT_ULAW_8K, CS_FMT_S16BE_ST, true, 0x6);
    t = cap_fill_time(qts, 0);
    g_assert_cmpint(t, >=, 10);
    g_assert_cmpint(t, <=, 40);
    qtest_quit(qts);

    qts = cap_init(CS_PFMT_U8_8K, CS_FMT_ALAW, false, 0x6);
    t = cap_fill_time(qts, SILENCE_U8);
    g_assert_cmpint(t, >=, 70);
    g_assert_cmpint(t, <=, 110);
    qtest_quit(qts);
}

/*
 * The input gain: I0 (left) the microphone with its 20 dB (MGE) and a
 * gain of 15, I1 (right) the line input with a gain of 5 and MGE, which
 * does nothing for the line input. The codec must take them (its trace),
 * and the gain must leave silence silent, in u-law and in 16-bit stereo.
 */
#define CS_LADC         0
#define CS_RADC         1
#define CS_ADC_MIC      0x80
#define CS_ADC_MGE      0x20

static void test_capture_gain(void)
{
    g_autofree char *log = NULL;
    g_autofree char *args = NULL;
    g_autofree char *trace = NULL;
    QTestState *qts;
    int64_t t;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-gain-XXXXXX", &log, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    args = g_strdup_printf("-trace cs4231_capture_input -D %s", log);

    qts = cap_init_args(CS_PFMT_ULAW_8K, CS_FMT_ULAW, true, 0x6, args);
    codec_write(qts, CS_LADC, CS_ADC_MIC | CS_ADC_MGE | 15);
    codec_write(qts, CS_RADC, CS_ADC_MGE | 5);
    t = cap_fill_time(qts, SILENCE_ULAW);
    g_assert_cmpint(t, >=, 70);
    g_assert_cmpint(t, <=, 110);
    qtest_quit(qts);
    g_assert_true(g_file_get_contents(log, &trace, NULL, NULL));
    g_assert_nonnull(strstr(trace, "input left mic gain 15 boost 20 dB, "
                                   "right line gain 5 boost 0 dB"));

    qts = cap_init_args(CS_PFMT_ULAW_8K, CS_FMT_S16BE_ST, true, 0x6, "");
    codec_write(qts, CS_LADC, CS_ADC_MIC | CS_ADC_MGE | 15);
    codec_write(qts, CS_RADC, CS_ADC_MIC | CS_ADC_MGE | 15);
    t = cap_fill_time(qts, 0);
    g_assert_cmpint(t, >=, 10);
    g_assert_cmpint(t, <=, 40);
    qtest_quit(qts);
    unlink(log);
}

/*
 * A buffer the APC cannot write (here mapped read-only) stops the capture
 * DMA with EI: the buffers are dropped, and no CMI follows.
 */
static void test_capture_error(void)
{
    QTestState *qts;
    uint32_t csr;

    qts = cap_init(CS_PFMT_ULAW_8K, CS_FMT_ULAW, true, 0x2);
    qtest_writel(qts, APC_CNVA, BUF_DVMA);
    qtest_writel(qts, APC_CNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_CI | APC_CMI | APC_CENABLES | APC_EIE);
    codec_write(qts, CS_ICONF, CS_CEN);
    g_assert_cmpint(wait_csr(qts, APC_EI, 100), <=, 20);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_EI | APC_CM | APC_CD | APC_CMI), ==,
                    APC_EI | APC_CM | APC_CD);
    g_assert_cmpuint(qtest_readl(qts, APC_CC), ==, 0);
    g_assert_true(level_pending(qts, CS_LEVEL));
    g_assert_cmpuint(cap_count(qts, BUF_RAM, BUF_LEN, CAP_FILL), ==, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_EI | APC_CI | APC_CENABLES | APC_EIE);
    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_EI | APC_CMI));
    qtest_writel(qts, IOMMU_AFSR, 0);
    qtest_quit(qts);
}

/*
 * A migration while capturing, with the second buffer still in the next
 * registers: on the other side capture goes on into the first, the
 * second moves in with its CI, and CMI comes when it is full.
 */
static void test_capture_migrate(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src, *dst;
    int64_t t;
    int fd;

    fd = g_file_open_tmp("sun4m-cs4231-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    src = cap_init(CS_PFMT_ULAW_8K, CS_FMT_ULAW, true, 0x6);
    qtest_writel(src, APC_CNVA, BUF_DVMA);
    qtest_writel(src, APC_CNC, BUF_LEN);
    qtest_writel(src, APC_CSR, APC_CI | APC_CMI | APC_CENABLES);
    qtest_writel(src, APC_CNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(src, APC_CNC, BUF_LEN);
    codec_write(src, CS_ICONF, CS_CEN);
    wait_csr(src, APC_CI, 100);
    qtest_writel(src, APC_CSR, APC_CI | APC_CENABLES);
    qtest_clock_step(src, 20 * 1000 * 1000);
    migrate_to_file(src, uri);
    qtest_quit(src);

    dst = qtest_initf("-machine SS-5,audiodev=snd0 -audiodev none,id=snd0 "
                      "-incoming %s", uri);
    wait_running(dst);
    g_assert_false(qtest_readl(dst, APC_CSR) & APC_CD);
    t = wait_csr(dst, APC_CI, 300);
    g_assert_cmpint(t, <=, 100);
    g_assert_cmpuint(cap_count(dst, BUF_RAM, BUF_LEN, SILENCE_ULAW), ==,
                     BUF_LEN);
    qtest_writel(dst, APC_CSR, APC_CI | APC_CENABLES);
    t = wait_csr(dst, APC_CMI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 110);
    g_assert_cmpuint(cap_count(dst, BUF_RAM + BUF2_OFFSET, BUF_LEN,
                               SILENCE_ULAW), ==, BUF_LEN);
    qtest_quit(dst);
    unlink(path);
}

/*
 * Linux 2.2 ends with a zero next address and count, written in the PI
 * of the last buffer, and frees that buffer on the next PI with PD and
 * without PMI: the empty pair's, at the end. PMI after that PI.
 */
static void test_zero_end(void)
{
    uint8_t buf[BUF_LEN];
    QTestState *qts;
    uint32_t csr;
    int64_t t;

    qts = qtest_init("-machine SS-5,audiodev=snd0 -audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    t = wait_csr(qts, APC_PI, 100);
    g_assert_cmpint(t, <=, 20);

    /* In that PI: nothing more, a zero pair. It waits in the registers */
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, 0);
    qtest_writel(qts, APC_PNC, 0);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_PD | APC_PM));

    /* The end of the buffer: the pair's PI with PD, PMI not yet */
    t = wait_csr(qts, APC_PI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 130);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_IP | APC_PD | APC_PMI), ==, APC_IP | APC_PD);
    qtest_clock_step(qts, 20 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & APC_PMI);

    /* Cleared, and the zero pair written again: PMI, no other PI */
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, 0);
    qtest_writel(qts, APC_PNC, 0);
    t = wait_csr(qts, APC_PMI, 20);
    g_assert_cmpint(t, <=, 2);
    csr = qtest_readl(qts, APC_CSR);
    g_assert_cmphex(csr & (APC_PI | APC_PM | APC_PD), ==, APC_PM | APC_PD);
    qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES);
    qtest_clock_step(qts, 200 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_PI | APC_PMI | APC_IP));
    qtest_quit(qts);
}

/*
 * Linux 2.2 with more to play after an underrun: in the empty pair's PI
 * it loads the next buffer, and on the PMI after it writes the same
 * address and count again. The buffer plays once: its PI when the
 * codec gets to it, PMI one buffer (100 ms) later, not two.
 */
static void test_zero_reload(void)
{
    uint8_t buf[BUF_LEN];
    QTestState *qts;
    int64_t t;

    qts = qtest_init("-machine SS-5,audiodev=snd0 -audiodev none,id=snd0");
    qtest_writel(qts, IOPTE_TABLE, (BUF_RAM >> 4) | 0x2);
    qtest_writel(qts, IOPTE_TABLE + 4, ((BUF_RAM + BUF2_OFFSET) >> 4) | 0x2);
    qtest_writel(qts, IOMMU_BASE + 4, IOPTE_TABLE >> 4);
    qtest_writel(qts, IOMMU_BASE, 0x1);
    memset(buf, ULAW_POS, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM, buf, sizeof(buf));
    qtest_memwrite(qts, BUF_RAM + BUF2_OFFSET, buf, sizeof(buf));

    codec_write(qts, CS_PFMT, CS_PFMT_ULAW_8K);
    qtest_writel(qts, APC_PNVA, BUF_DVMA);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    codec_write(qts, CS_ICONF, CS_PEN);
    wait_csr(qts, APC_PI, 100);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, 0);
    qtest_writel(qts, APC_PNC, 0);

    /* The empty pair's PI: cleared first, PMI then; the next buffer */
    wait_csr(qts, APC_PI, 300);
    qtest_writel(qts, APC_CSR, APC_PI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);
    /* On the PMI: the same pair again */
    qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES);
    qtest_writel(qts, APC_PNVA, BUF_DVMA + BUF2_OFFSET);
    qtest_writel(qts, APC_PNC, BUF_LEN);

    /* Its PI, then the pipe empty one buffer later */
    t = wait_csr(qts, APC_PI, 100);
    g_assert_cmpint(t, <=, 20);
    qtest_writel(qts, APC_CSR, APC_PI | APC_PMI | APC_ENABLES);
    t = wait_csr(qts, APC_PMI, 300);
    g_assert_cmpint(t, >=, 80);
    g_assert_cmpint(t, <=, 130);
    qtest_writel(qts, APC_CSR, APC_PMI | APC_ENABLES);
    qtest_clock_step(qts, 200 * 1000 * 1000);
    g_assert_false(qtest_readl(qts, APC_CSR) & (APC_PI | APC_PMI));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4m-cs4231/playback", test_playback);
    qtest_add_func("sun4m-cs4231/stop-reset", test_stop_reset);
    qtest_add_func("sun4m-cs4231/underrun", test_underrun);
    qtest_add_func("sun4m-cs4231/short-buffer", test_short_buffer);
    qtest_add_func("sun4m-cs4231/short-tail", test_short_tail);
    qtest_add_func("sun4m-cs4231/load-on-pd", test_load_on_pd);
    qtest_add_func("sun4m-cs4231/short-chain", test_short_chain);
    qtest_add_func("sun4m-cs4231/pmi-chain", test_pmi_chain);
    qtest_add_func("sun4m-cs4231/underrun-go-off", test_underrun_go_off);
    qtest_add_func("sun4m-cs4231/migrate", test_migrate);
    qtest_add_func("sun4m-cs4231/codec-int", test_codec_int);
    qtest_add_func("sun4m-cs4231/mid-stop", test_mid_stop);
    qtest_add_func("sun4m-cs4231/migrate-fifo", test_migrate_fifo);
    qtest_add_func("sun4m-cs4231/registers", test_registers);
    qtest_add_func("sun4m-cs4231/pause-abort", test_pause_abort);
    qtest_add_func("sun4m-cs4231/pause-resume", test_pause_resume);
    qtest_add_func("sun4m-cs4231/dma-error", test_dma_error);
    qtest_add_func("sun4m-cs4231/two-loads", test_two_loads);
    qtest_add_func("sun4m-cs4231/moved-unload", test_moved_unload);
    qtest_add_func("sun4m-cs4231/zero-end", test_zero_end);
    qtest_add_func("sun4m-cs4231/zero-reload", test_zero_reload);
    qtest_add_func("sun4m-cs4231/capture", test_capture);
    qtest_add_func("sun4m-cs4231/capture-halt", test_capture_halt);
    qtest_add_func("sun4m-cs4231/capture-formats", test_capture_formats);
    qtest_add_func("sun4m-cs4231/capture-gain", test_capture_gain);
    qtest_add_func("sun4m-cs4231/capture-error", test_capture_error);
    qtest_add_func("sun4m-cs4231/capture-migrate", test_capture_migrate);

    return g_test_run();
}
