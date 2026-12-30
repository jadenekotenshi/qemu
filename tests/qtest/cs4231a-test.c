/*
 * QTest: CS4231A capture on the 40p
 *
 * Checks the SDC rule from the datasheet (playback wins when PEN and CEN
 * are both set) and the capture overrun flags: I11 COR and R2 SER clear
 * when R2 is read, while I24 CO has no documented clear rule.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define ISA_IO      0x80000000ULL
#define CS_BASE     (ISA_IO + 0x830)

#define CS_IAR      0
#define CS_IDR      1
#define CS_STATUS   2

#define CS_IFACE    9
#define CS_ESI      11
#define CS_MISC     12
#define CS_AFS      24
#define CS_REC_FMT  28

#define CS_PEN      0x01
#define CS_CEN      0x02
#define CS_SDC      0x04
#define CS_MODE2    0x40
#define CS_MCE      0x40

#define CS_CRDY     0x20
#define CS_SER      0x10
#define CS_COR      0x80
#define CS_CO       0x04

/* 48 kHz, stereo, 16-bit little endian on the 24.576 MHz crystal */
#define FMT_48K_S16_STEREO  0x5c

static void cs_index(QTestState *qts, uint8_t reg)
{
    qtest_writeb(qts, CS_BASE + CS_IAR, reg);
}

static void cs_write(QTestState *qts, uint8_t reg, uint8_t val)
{
    cs_index(qts, reg);
    qtest_writeb(qts, CS_BASE + CS_IDR, val);
}

static uint8_t cs_read(QTestState *qts, uint8_t reg)
{
    cs_index(qts, reg);
    return qtest_readb(qts, CS_BASE + CS_IDR);
}

static QTestState *cs_init(void)
{
    QTestState *qts = qtest_init("-machine 40p,audiodev=snd0 "
                                 "-audiodev none,id=snd0 -serial null");

    /* MODE 2, so I24 and I28 are reachable */
    cs_write(qts, CS_MISC, CS_MODE2);

    /* I8 sets the sample clock; I28 sets the MODE 2 capture format */
    cs_write(qts, CS_MCE | 8, FMT_48K_S16_STEREO);
    cs_write(qts, CS_MCE | CS_REC_FMT, FMT_48K_S16_STEREO);
    cs_index(qts, CS_REC_FMT);

    return qts;
}

/* In SDC mode PEN wins over CEN: capture stops and its FIFO is dropped */
static void test_sdc_playback_priority(void)
{
    QTestState *qts = cs_init();

    /* CEN alone in SDC mode does capture and fills the FIFO */
    cs_write(qts, CS_IFACE, CS_CEN | CS_SDC);
    qtest_clock_step(qts, 20 * 1000 * 1000);
    g_assert_true(qtest_readb(qts, CS_BASE + CS_STATUS) & CS_CRDY);

    /* Add PEN: playback takes the single DMA channel; capture stops */
    cs_write(qts, CS_IFACE, CS_PEN | CS_CEN | CS_SDC);
    qtest_clock_step(qts, 200 * 1000 * 1000);

    g_assert_false(qtest_readb(qts, CS_BASE + CS_STATUS) & CS_CRDY);
    g_assert_false(cs_read(qts, CS_ESI) & CS_COR);
    g_assert_false(cs_read(qts, CS_AFS) & CS_CO);
    qtest_quit(qts);
}

/* A full capture FIFO sets COR, SER and CO; R2 read clears COR and SER */
static void test_capture_overrun(void)
{
    QTestState *qts = cs_init();

    /* DMA channel 7 stays masked: the FIFO fills and overruns */
    cs_write(qts, CS_IFACE, CS_CEN);
    qtest_clock_step(qts, 200 * 1000 * 1000);

    g_assert_true(cs_read(qts, CS_ESI) & CS_COR);
    g_assert_true(cs_read(qts, CS_AFS) & CS_CO);

    g_assert_true(qtest_readb(qts, CS_BASE + CS_STATUS) & CS_SER);

    /* Reading R2 clears COR and SER; datasheet leaves I24 CO undefined */
    g_assert_false(cs_read(qts, CS_ESI) & CS_COR);
    g_assert_false(qtest_readb(qts, CS_BASE + CS_STATUS) & CS_SER);
    g_assert_true(cs_read(qts, CS_AFS) & CS_CO);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("cs4231a/sdc-playback-priority",
                   test_sdc_playback_priority);
    qtest_add_func("cs4231a/capture-overrun", test_capture_overrun);

    return g_test_run();
}
