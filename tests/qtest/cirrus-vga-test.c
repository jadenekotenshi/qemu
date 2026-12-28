/*
 * QTest for the video memory banks of the Cirrus VGA in standard VGA modes
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest-single.h"
#include "qobject/qdict.h"

#define WINDOW      0xa0000

static void sr(uint8_t reg, uint8_t val)
{
    outb(0x3c4, reg);
    outb(0x3c5, val);
}

static void gr(uint8_t reg, uint8_t val)
{
    outb(0x3ce, reg);
    outb(0x3cf, val);
}

/* 16 colours, 64 KB at 0xa0000, as 1024x768 with 4 planes */
static void start(const char *args)
{
    qtest_start(args);
    outb(0x3c2, 0x01);
    sr(0x06, 0x12);
    sr(0x02, 0x0f);
    sr(0x04, 0x06);
    sr(0x07, 0x00);
    gr(0x00, 0x00);
    gr(0x01, 0x00);
    gr(0x03, 0x00);
    gr(0x04, 0x00);
    gr(0x05, 0x00);
    gr(0x06, 0x05);
    gr(0x08, 0xff);
    gr(0x09, 0x00);
    gr(0x0a, 0x00);
    gr(0x0b, 0x00);
}

/* GR9 moves the whole window in steps of 4 KB */
static void test_single(const void *args)
{
    start(args);
    writeb(WINDOW, 0x11);
    writeb(WINDOW + 0x8000, 0x22);
    gr(0x09, 0x10);
    writeb(WINDOW, 0x33);
    writeb(WINDOW + 0x8000, 0x44);
    g_assert_cmphex(readb(WINDOW), ==, 0x33);
    g_assert_cmphex(readb(WINDOW + 0x8000), ==, 0x44);
    gr(0x09, 0x00);
    g_assert_cmphex(readb(WINDOW), ==, 0x11);
    g_assert_cmphex(readb(WINDOW + 0x8000), ==, 0x22);
    gr(0x09, 0x08);
    g_assert_cmphex(readb(WINDOW), ==, 0x22);
    g_assert_cmphex(readb(WINDOW + 0x8000), ==, 0x33);
    qtest_end();
}

/* With GRB bit 0, GR9 and GRA each move 32 KB */
static void test_dual(const void *args)
{
    start(args);
    writeb(WINDOW, 0x11);
    gr(0x09, 0x10);
    writeb(WINDOW, 0x22);
    gr(0x0b, 0x01);
    gr(0x0a, 0x00);
    g_assert_cmphex(readb(WINDOW), ==, 0x22);
    g_assert_cmphex(readb(WINDOW + 0x8000), ==, 0x11);
    qtest_end();
}

/* The text window at 0xb8000 has no banks */
static void test_text(const void *args)
{
    start(args);
    gr(0x06, 0x0c);
    writeb(0xb8000, 0x55);
    gr(0x09, 0x10);
    g_assert_cmphex(readb(0xb8000), ==, 0x55);
    qtest_end();
}

static void cr(uint8_t reg, uint8_t val)
{
    outb(0x3d4, reg);
    outb(0x3d5, val);
}

/* The first pixel of a line in a screen dump: true if it is white */
static bool white(const char *file, int line)
{
    g_autofree char *data = NULL;
    gsize len;
    int skip;

    g_assert_true(g_file_get_contents(file, &data, &len, NULL));
    g_assert_true(g_str_has_prefix(data, "P6\n1024 768\n255\n"));
    skip = strlen("P6\n1024 768\n255\n");
    g_assert_cmpint(len, ==, skip + 1024 * 768 * 3);
    return (uint8_t)data[skip + line * 1024 * 3] == 0xff;
}

/* 1024x768: line 512 is past 64 KB, and shows line 0 without CR1B bit 1 */
static void test_display(const void *args)
{
    static const uint8_t crtc[] = {
        0xa1, 0x7f, 0x80, 0x04, 0x88, 0x9e, 0x26, 0xfd, 0x00, 0x60, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x08, 0x0a, 0xff, 0x40, 0x00, 0x04, 0x22, 0xc3,
        0xff, 0x00, 0x00, 0x02,
    };
    g_autofree char *file = NULL;
    int fd, i;

    fd = g_file_open_tmp("cirrus-vga-XXXXXX.ppm", &file, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    start(args);
    sr(0x00, 0x03);
    sr(0x01, 0x01);
    cr(0x11, 0x00);
    for (i = 0; i < ARRAY_SIZE(crtc); i++) {
        cr(i, crtc[i]);
    }
    inb(0x3da);
    for (i = 0; i < 16; i++) {
        outb(0x3c0, i);
        outb(0x3c0, i);
    }
    outb(0x3c0, 0x10);
    outb(0x3c0, 0x01);
    outb(0x3c0, 0x12);
    outb(0x3c0, 0x0f);
    outb(0x3c0, 0x20);
    outb(0x3c6, 0xff);
    outb(0x3c8, 0);
    for (i = 0; i < 16 * 3; i++) {
        outb(0x3c9, i < 3 ? 0 : 0x3f);
    }
    qtest_memset(global_qtest, WINDOW, 0, 64 * KiB);
    gr(0x09, 0x10);
    qtest_memset(global_qtest, WINDOW, 0, 64 * KiB);
    writeb(WINDOW, 0xff);

    qobject_unref(qmp("{'execute': 'screendump', 'arguments': "
                      "{'filename': %s}}", file));
    g_assert_false(white(file, 0));
    g_assert_true(white(file, 512));

    cr(0x1b, 0x00);
    gr(0x09, 0x00);
    writeb(WINDOW, 0x00);
    gr(0x09, 0x10);
    writeb(WINDOW, 0xff);
    qobject_unref(qmp("{'execute': 'screendump', 'arguments': "
                      "{'filename': %s}}", file));
    g_assert_false(white(file, 512));

    unlink(file);
    qtest_end();
}

int main(int argc, char **argv)
{
    static const char pci[] = "-machine pc -vga none -device cirrus-vga";
    static const char gd5434[] = "-machine pc -vga none "
                                 "-device cirrus-vga-gd5434";

    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/cirrus-vga/bank/single", pci, test_single);
    qtest_add_data_func("/cirrus-vga/bank/dual", pci, test_dual);
    qtest_add_data_func("/cirrus-vga/bank/text", pci, test_text);
    qtest_add_data_func("/cirrus-vga/bank/gd5434", gd5434, test_single);
    qtest_add_data_func("/cirrus-vga/display", pci, test_display);
    return g_test_run();
}
