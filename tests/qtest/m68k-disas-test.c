/*
 * QTest for the m68k disassembler: it must decode the opcodes of the
 * CPU's own family only. On a 680x0, 0xAxxx is an A-line trap (a Mac OS
 * call), not a ColdFire MAC instruction.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define CODE 0x1000

/* Disassemble one word on a CPU; returns the monitor's text */
static char *disas_word(const char *cpu, uint16_t word)
{
    QTestState *qts = qtest_initf("-M none -cpu %s -m 1M", cpu);
    char *out;

    qtest_writew(qts, CODE, word);
    out = qtest_hmp(qts, "x /1i 0x%x", CODE);
    qtest_quit(qts);
    return out;
}

static void test_aline_68040(void)
{
    g_autofree char *out = disas_word("m68040", 0xa05d);

    g_assert_null(strstr(out, "mac"));
    g_assert_nonnull(strstr(out, ".short 0xa05d"));
}

static void test_aline_68000(void)
{
    g_autofree char *out = disas_word("m68000", 0xa9f4);

    g_assert_null(strstr(out, "mac"));
    g_assert_nonnull(strstr(out, ".short 0xa9f4"));
}

static void test_68k_still_decodes(void)
{
    g_autofree char *out = disas_word("m68040", 0x4e71);

    g_assert_nonnull(strstr(out, "nop"));
}

static void test_mac_on_coldfire(void)
{
    /* The m5208 has an EMAC: the same word is a MAC instruction there */
    g_autofree char *out = disas_word("m5208", 0xa05d);

    g_assert_nonnull(strstr(out, "mac"));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/m68k/disas/aline-68040", test_aline_68040);
    qtest_add_func("/m68k/disas/aline-68000", test_aline_68000);
    qtest_add_func("/m68k/disas/68k-still-decodes", test_68k_still_decodes);
    qtest_add_func("/m68k/disas/mac-on-coldfire", test_mac_on_coldfire);

    return g_test_run();
}
