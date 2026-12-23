/*
 * QTest testcase for the IBM 8514/A
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define DISP_STAT       0x02e8
#define DAC_WINDEX      0x02ec
#define DAC_DATA        0x02ed
#define H_DISP          0x06e8
#define V_DISP          0x16e8
#define DISP_CNTL       0x22e8
#define ADVFUNC_CNTL    0x4ae8
#define CUR_Y           0x82e8
#define CUR_X           0x86e8
#define DESTY_AXSTP     0x8ae8
#define DESTX_DIASTP    0x8ee8
#define ERR_TERM        0x92e8
#define MAJ_AXIS_PCNT   0x96e8
#define CMD             0x9ae8
#define FRGD_COLOR      0xa6e8
#define WRT_MASK        0xaae8
#define RD_MASK         0xaee8
#define FRGD_MIX        0xbae8
#define MULTIFUNC_CNTL  0xbee8
#define PIX_TRANS       0xe2e8

#define FILL            0x40b1  /* rectangle, right and down, draw, write */
#define READ            0x53b0  /* the same, read by the CPU in words */
#define BLIT            0xc0b1

#define COLOR           0x5a

static void rect(QTestState *qts, int x, int y, int w, int h, uint16_t cmd)
{
    qtest_outw(qts, CUR_X, x);
    qtest_outw(qts, CUR_Y, y);
    qtest_outw(qts, MAJ_AXIS_PCNT, w - 1);
    qtest_outw(qts, MULTIFUNC_CNTL, h - 1);
    qtest_outw(qts, CMD, cmd);
}

static unsigned pixel(QTestState *qts, int x, int y)
{
    rect(qts, x, y, 2, 1, READ);
    return qtest_inw(qts, PIX_TRANS) & 0xff;
}

static QTestState *start(void)
{
    QTestState *qts = qtest_init("-M pc -vga none -device ibm8514");

    qtest_outw(qts, WRT_MASK, 0xff);
    qtest_outw(qts, RD_MASK, 0xff);
    qtest_outw(qts, MULTIFUNC_CNTL, 0xa000);
    qtest_outw(qts, FRGD_COLOR, COLOR);
    qtest_outw(qts, FRGD_MIX, 0x27);
    return qts;
}

/* Drivers find the card by a register that keeps what they write */
static void test_probe(void)
{
    QTestState *qts = start();

    qtest_outw(qts, ERR_TERM, 0x5a5a & 0x3fff);
    g_assert_cmphex(qtest_inw(qts, ERR_TERM), ==, 0x5a5a & 0x3fff);
    qtest_quit(qts);
}

/* The map is 2048x2048: a fill and a copy past the real card's 1024 */
static void test_draw(void)
{
    QTestState *qts = start();

    rect(qts, 1900, 1500, 10, 4, FILL);
    g_assert_cmphex(pixel(qts, 1900, 1500), ==, COLOR);
    g_assert_cmphex(pixel(qts, 1909, 1503), ==, COLOR);
    g_assert_cmphex(pixel(qts, 1910, 1503), ==, 0);
    g_assert_cmphex(pixel(qts, 1899, 1500), ==, 0);
    g_assert_cmphex(pixel(qts, 1900, 1504), ==, 0);

    qtest_outw(qts, FRGD_MIX, 0x67);
    qtest_outw(qts, DESTX_DIASTP, 100);
    qtest_outw(qts, DESTY_AXSTP, 1200);
    rect(qts, 1900, 1500, 10, 4, BLIT);
    g_assert_cmphex(pixel(qts, 100, 1200), ==, COLOR);
    g_assert_cmphex(pixel(qts, 109, 1203), ==, COLOR);
    g_assert_cmphex(pixel(qts, 110, 1203), ==, 0);
    qtest_quit(qts);
}

/* The CRT controller shows any size that fits the map */
static void test_mode(void)
{
    static const struct {
        int w, h;
    } mode[] = {
        { 1024, 768 }, { 1600, 1200 }, { 2048, 1536 },
    };
    g_autofree char *file = NULL;
    QTestState *qts = start();
    int fd = g_file_open_tmp("ibm8514-XXXXXX.ppm", &file, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    rect(qts, 1000, 700, 10, 10, FILL);
    qtest_outb(qts, DAC_WINDEX, COLOR);
    qtest_outb(qts, DAC_DATA, 0x3f);
    qtest_outb(qts, DAC_DATA, 0);
    qtest_outb(qts, DAC_DATA, 0);

    for (int i = 0; i < ARRAY_SIZE(mode); i++) {
        int v = mode[i].h - 1;
        g_autofree char *header = g_strdup_printf("P6\n%d %d\n255\n",
                                                  mode[i].w, mode[i].h);
        g_autofree char *data = NULL;
        const char *p;
        gsize len;

        qtest_outw(qts, H_DISP, mode[i].w / 8 - 1);
        qtest_outw(qts, V_DISP, (v & ~3) << 1 | (v & 3));
        qtest_outw(qts, DISP_CNTL, 0x23);
        qtest_outw(qts, ADVFUNC_CNTL, 7);
        qtest_qmp_assert_success(qts, "{ 'execute': 'screendump',"
                                 " 'arguments': { 'filename': %s } }", file);
        g_assert_true(g_file_get_contents(file, &data, &len, NULL));
        g_assert_cmpuint(len, ==, strlen(header) +
                         (gsize)mode[i].w * mode[i].h * 3);
        g_assert_true(g_str_has_prefix(data, header));
        p = data + strlen(header) + (705 * mode[i].w + 1005) * 3;
        g_assert_cmphex((uint8_t)p[0], >=, 0xfc);
        g_assert_cmphex(p[1], ==, 0);
        g_assert_cmphex(p[2], ==, 0);
    }
    unlink(file);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/ibm8514/probe", test_probe);
    qtest_add_func("/ibm8514/draw", test_draw);
    qtest_add_func("/ibm8514/mode", test_mode);
    return g_test_run();
}
