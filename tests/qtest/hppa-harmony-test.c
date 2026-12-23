/*
 * QTest for the Harmony audio of the HP 9000/715
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "libqtest.h"
#include "qemu/bswap.h"

#define LASI        0xf0100000
#define LASI_IPR    (LASI + 0x08)
#define AUDIO       0xf0104000
#define CNTL        (AUDIO + 0x08)
#define GAINCTL     (AUDIO + 0x0c)
#define PNXTADD     (AUDIO + 0x10)
#define PCURADD     (AUDIO + 0x14)
#define RNXTADD     (AUDIO + 0x18)
#define DSTATUS     (AUDIO + 0x20)
#define DIAG        (AUDIO + 0x3c)

#define IE          0x80000000
#define PN          0x200
#define PC          0x100
#define RN          0x002
#define RC          0x001
#define AUDIO_IRQ   (1u << 13)

#define PAGE1       0x100000
#define PAGE2       0x200000

/* 44.1 kHz, 16 bits, stereo: 1024 frames in a page */
#define CNTL_CD     0x35
#define PAGE_NS     (1024 * 1000000000LL / 44100)
#define GAIN_FULL   0x02000000

static void fill(QTestState *qts, uint32_t addr, uint16_t left, uint16_t right)
{
    for (int i = 0; i < 4096; i += 4) {
        qtest_writel(qts, addr + i, (uint32_t)left << 16 | right);
    }
}

static void test_play(void)
{
    g_autofree char *wav = NULL;
    g_autofree gchar *data = NULL;
    QTestState *qts;
    int one = 0, two = 0;
    gsize len;
    int fd;

    fd = g_file_open_tmp("harmony-XXXXXX.wav", &wav, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    qts = qtest_initf("-M 715,audiodev=a -display none "
                      "-audiodev wav,id=a,path=%s,out.frequency=44100", wav);
    fill(qts, PAGE1, 0x1000, 0xf000);
    fill(qts, PAGE2, 0x2000, 0xe000);

    g_assert_cmphex(qtest_readl(qts, DIAG) & 1, ==, 1);
    qtest_writel(qts, CNTL, CNTL_CD);
    g_assert_cmphex(qtest_readl(qts, CNTL) & 0x800000ff, ==, CNTL_CD);
    qtest_writel(qts, GAINCTL, GAIN_FULL);

    /* the first page plays at once, and the next one is wanted */
    qtest_writel(qts, PNXTADD, PAGE1);
    g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, PN | PC);
    g_assert_cmphex(qtest_readl(qts, PCURADD) & ~0xfff, ==, PAGE1);
    g_assert_cmphex(qtest_readl(qts, LASI_IPR) & AUDIO_IRQ, ==, 0);
    qtest_writel(qts, DSTATUS, IE);
    g_assert_cmphex(qtest_readl(qts, LASI_IPR) & AUDIO_IRQ, ==, AUDIO_IRQ);

    /* giving it drops the request; the page is taken when its turn comes */
    qtest_writel(qts, PNXTADD, PAGE2);
    g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, IE | PC);
    g_assert_cmphex(qtest_readl(qts, LASI_IPR) & AUDIO_IRQ, ==, 0);
    for (int i = 0; i < 40 && !(qtest_readl(qts, DSTATUS) & PN); i++) {
        qtest_clock_step(qts, PAGE_NS / 16);
    }
    g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, IE | PN | PC);
    g_assert_cmphex(qtest_readl(qts, PCURADD) & ~0xfff, ==, PAGE2);
    g_assert_cmphex(qtest_readl(qts, LASI_IPR) & AUDIO_IRQ, ==, AUDIO_IRQ);

    /* outputs turned off now do not cut what was played before */
    qtest_writel(qts, GAINCTL, 0);

    /* without another page it stops */
    qtest_writel(qts, DSTATUS, 0);
    for (int i = 0; i < 40; i++) {
        qtest_clock_step(qts, PAGE_NS / 2);
    }
    g_assert_cmphex(qtest_readl(qts, DSTATUS) & PC, ==, 0);
    qtest_quit(qts);

    /* all of both pages were heard, in the right channels */
    g_assert_true(g_file_get_contents(wav, &data, &len, NULL));
    for (gsize i = 44; i + 4 <= len; i += 4) {
        int l = (int16_t)lduw_le_p(data + i);
        int r = (int16_t)lduw_le_p(data + i + 2);

        one += ABS(l - 0x1000) < 64 && ABS(r + 0x1000) < 64;
        two += ABS(l - 0x2000) < 64 && ABS(r + 0x2000) < 64;
    }
    g_assert_cmpint(one, ==, 1024);
    g_assert_cmpint(two, ==, 1024);
    g_unlink(wav);
}

static void test_record(void)
{
    QTestState *qts = qtest_init("-M 715 -display none -audio none");

    fill(qts, PAGE1, 0x1234, 0x5678);
    qtest_writel(qts, CNTL, CNTL_CD);
    qtest_writel(qts, RNXTADD, PAGE1);
    g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, RN | RC);
    g_assert_cmphex(qtest_readl(qts, PAGE1), ==, 0);
    qtest_clock_step(qts, PAGE_NS + 1000);
    g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, RN);
    qtest_quit(qts);
}

/* Both sides ask for their next pages at the same time */
static void test_both(void)
{
    QTestState *qts = qtest_init("-M 715 -display none -audio none");

    qtest_writel(qts, CNTL, CNTL_CD);
    qtest_writel(qts, PNXTADD, PAGE1);
    qtest_clock_step(qts, PAGE_NS / 8);
    qtest_writel(qts, RNXTADD, PAGE2);
    for (int page = 0; page < 20; page++) {
        uint32_t status;

        g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, PN | PC | RN | RC);
        qtest_writel(qts, PNXTADD, PAGE1);
        qtest_writel(qts, RNXTADD, PAGE2);
        g_assert_cmphex(qtest_readl(qts, DSTATUS), ==, PC | RC);
        for (int i = 0; i < 80; i++) {
            qtest_clock_step(qts, PAGE_NS / 32);
            status = qtest_readl(qts, DSTATUS) & (PN | RN);
            if (status) {
                break;
            }
        }
        g_assert_cmphex(status, ==, PN | RN);
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/hppa/harmony/play", test_play);
    qtest_add_func("/hppa/harmony/record", test_record);
    qtest_add_func("/hppa/harmony/both", test_both);
    return g_test_run();
}
