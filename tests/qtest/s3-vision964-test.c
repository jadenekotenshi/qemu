/*
 * QTest for the S3 Vision964 and its Bt485 colour chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define DEVFN       0x10 /* slot 2, where -vga puts it on the pc machine */

static uint8_t cr_read(uint8_t reg)
{
    outb(0x3d4, reg);
    return inb(0x3d5);
}

static void cr_write(uint8_t reg, uint8_t val)
{
    outb(0x3d4, reg);
    outb(0x3d5, val);
}

/* CR55 selects one of four groups of four Bt485 registers. */
static uint16_t dac_port(unsigned reg)
{
    static const uint16_t port[4] = { 0x3c8, 0x3c9, 0x3c6, 0x3c7 };

    cr_write(0x55, reg >> 2);
    return port[reg & 3];
}

static uint8_t dac_read(unsigned reg)
{
    return inb(dac_port(reg));
}

static void dac_write(unsigned reg, uint8_t val)
{
    outb(dac_port(reg), val);
}

static void start(const char *args)
{
    qtest_start(args);
    outb(0x3c2, 0x01);
    cr_write(0x38, 0x48);
    cr_write(0x39, 0xa5);
}

static void test_id(void)
{
    start("-machine pc -vga s3vision");
    outl(0xcf8, 0x80000000 | DEVFN << 8);
    g_assert_cmphex(inl(0xcfc), ==, 0x88d05333);
    g_assert_cmphex(cr_read(0x30), ==, 0xd0);
    g_assert_cmphex(cr_read(0x36) >> 5, ==, 0); /* 4 MB */
    qtest_end();

    start("-machine pc -vga none -device s3-v964,vram_size_mb=2");
    g_assert_cmphex(cr_read(0x36) >> 5, ==, 4); /* 2 MB */
    qtest_end();
}

static void test_commands(void)
{
    start("-machine pc -vga s3vision");
    dac_write(6, 0x82);
    dac_write(8, 0x20);
    dac_write(9, 0x30);
    /* Register 10 is the status until address 1 selects command 3. */
    dac_write(0, 0);
    g_assert_cmphex(dac_read(10), ==, 0x60);
    dac_write(0, 1);
    dac_write(10, 0x08);
    g_assert_cmphex(dac_read(10), ==, 0x08);
    g_assert_cmphex(dac_read(6), ==, 0x82);
    g_assert_cmphex(dac_read(8), ==, 0x20);
    g_assert_cmphex(dac_read(9), ==, 0x30);
    qtest_end();
}

static void test_cursor(void)
{
    int i;

    start("-machine pc -vga s3vision");
    /* 64x64 cursor: its memory takes ten address bits, two in command 3. */
    dac_write(6, 0x80);
    dac_write(0, 1);
    dac_write(10, 0x04);
    dac_write(0, 0);
    for (i = 0; i < 1024; i++) {
        dac_write(11, i ^ (i >> 8));
    }
    dac_write(0, 1);
    dac_write(10, 0x06);
    dac_write(3, 0x10);
    g_assert_cmphex(dac_read(11), ==, 0x10 ^ 2);
    g_assert_cmphex(dac_read(11), ==, 0x11 ^ 2);

    dac_write(12, 0x34);
    dac_write(13, 0xf2);
    g_assert_cmphex(dac_read(12), ==, 0x34);
    g_assert_cmphex(dac_read(13), ==, 0x02);
    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/s3-vision964/id", test_id);
    qtest_add_func("/s3-vision964/bt485/commands", test_commands);
    qtest_add_func("/s3-vision964/bt485/cursor", test_cursor);
    return g_test_run();
}
