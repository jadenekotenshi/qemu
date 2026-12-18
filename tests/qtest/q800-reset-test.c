/*
 * QTest for the system reset of the Quadra 800
 *
 * At reset the Quadra maps its ROM at address 0, so the CPU takes its
 * stack pointer and PC from the ROM. RAM at 0 holds what the guest wrote
 * there, so a reset that reads it starts at a garbage PC. The test gives
 * the machine a small ROM, writes over RAM at 0 as Mac OS does, resets,
 * and checks that the CPU starts in the ROM again.
 *
 * Such a garbage PC can run into the I/O hole above RAM, where QEMU
 * aborted on an insn that crosses a page boundary. A second test runs
 * one there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define MACROM_ADDR     0x40800000u
#define ROM_SP          0xf1acad13u     /* the ROM's checksum */
#define ROM_PC_OFFSET   0x2au

static uint32_t cpu_reg(QTestState *qts, const char *name)
{
    g_autofree char *regs = qtest_hmp(qts, "info registers");
    g_autofree char *key = g_strdup_printf("%s = ", name);
    const char *p = strstr(regs, key);
    unsigned int val;

    g_assert_nonnull(p);
    g_assert_cmpint(sscanf(p + strlen(key), "%x", &val), ==, 1);
    return val;
}

/* A ROM file with the reset vectors; code at the reset PC */
static char *make_rom(const uint16_t *code, int words)
{
    uint8_t rom[1024] = { 0 };
    char *path;
    int i, fd;

    fd = g_file_open_tmp("q800-rom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    stl_be_p(rom, ROM_SP);
    stl_be_p(rom + 4, ROM_PC_OFFSET);
    for (i = 0; i < words; i++) {
        stw_be_p(rom + ROM_PC_OFFSET + 2 * i, code[i]);
    }
    g_assert_cmpint(write(fd, rom, sizeof(rom)), ==, sizeof(rom));
    close(fd);
    return path;
}

static void test_reset_starts_rom(void)
{
    g_autofree char *path = make_rom(NULL, 0);
    QTestState *qts;
    int i;

    qts = qtest_initf("-M q800 -bios %s", path);
    g_assert_cmphex(cpu_reg(qts, "PC"), ==, MACROM_ADDR + ROM_PC_OFFSET);
    g_assert_cmphex(cpu_reg(qts, "A7"), ==, ROM_SP);

    for (i = 0; i < 3; i++) {
        /* Mac OS puts its own values at 0 and 4 */
        qtest_writel(qts, 0, 0x40810000);
        qtest_writel(qts, 4, 0x40810000);
        qtest_system_reset(qts);
        g_assert_cmphex(cpu_reg(qts, "PC"), ==, MACROM_ADDR + ROM_PC_OFFSET);
        g_assert_cmphex(cpu_reg(qts, "A7"), ==, ROM_SP);
    }

    qtest_quit(qts);
    unlink(path);
}

/*
 * Above 256 MB of RAM, reads give 0: ori.b #0,d0, 4 bytes. One at
 * 0x10000ffe crosses a page boundary in I/O space.
 */
static void test_insn_across_io_page(void)
{
    static const uint16_t jmp[] = { 0x4ef9, 0x1000, 0x0ffe };  /* jmp.l */
    g_autofree char *path = make_rom(jmp, ARRAY_SIZE(jmp));
    QTestState *qts;
    int i;

    qts = qtest_initf("-M q800 -m 256 -bios %s -accel tcg", path);
    for (i = 0; i < 500 && cpu_reg(qts, "PC") < 0x10001006; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(cpu_reg(qts, "PC"), >=, 0x10001006);
    qtest_quit(qts);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/q800-reset/starts-rom", test_reset_starts_rom);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/q800-reset/insn-across-io-page",
                       test_insn_across_io_page);
    }

    return g_test_run();
}
