/*
 * QTest testcase for an x86 idle loop that jumps to itself
 *
 * TCG halts the CPU on "jmp $". Interrupts must still get through, and
 * come back to the jump.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define BIOS_TICKS      0x46c

static bool idle(QTestState *qts)
{
    g_autofree char *regs = qtest_hmp(qts, "info registers");

    return strstr(regs, "EIP=00007c01") && strstr(regs, "HLT=1");
}

static void wait_idle(QTestState *qts)
{
    for (int i = 0; i < 6000; i++) {
        if (idle(qts)) {
            return;
        }
        g_usleep(10000);
    }
    g_assert_not_reached();
}

static void test_boot_sector(void)
{
    uint8_t disk[512] = { 0xfb, 0xeb, 0xfe };   /* sti; jmp $ */
    g_autofree char *file = NULL;
    QTestState *qts;
    uint32_t ticks;
    int fd = g_file_open_tmp("idle-jmp-XXXXXX.img", &file, NULL);

    g_assert_cmpint(fd, >=, 0);
    disk[510] = 0x55;
    disk[511] = 0xaa;
    g_assert_cmpint(write(fd, disk, sizeof(disk)), ==, sizeof(disk));
    close(fd);

    qts = qtest_initf("-M pc -accel tcg -display none "
                      "-drive file=%s,format=raw,if=ide,snapshot=on", file);
    wait_idle(qts);
    ticks = qtest_readl(qts, BIOS_TICKS);
    while (qtest_readl(qts, BIOS_TICKS) - ticks < 5) {
        g_usleep(10000);
    }
    wait_idle(qts);
    qtest_quit(qts);
    unlink(file);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/x86/idle-jmp", test_boot_sector);
    return g_test_run();
}
