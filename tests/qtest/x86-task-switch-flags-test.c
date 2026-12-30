/*
 * QTest: the flags a hardware task switch saves (x86, TCG)
 *
 * A far jump, a far call or an iret can switch tasks, and the CPU then
 * saves EFLAGS in the TSS of the task it leaves. The translator keeps the
 * condition codes of the last instructions aside and had not written them
 * back before these three: the saved EFLAGS held an operand of the last
 * compare. The kernel of NeXTSTEP 3.1 got TF back from its own TSS that
 * way, and stopped in a debug exception.
 *
 * The program runs in protected mode without paging, as task A. Each time
 * it compares %ebx with 0x100 (equal: ZF and PF; 0x100 as EFLAGS is TF)
 * and switches: A jumps to B, B jumps back, A calls C, C returns with
 * iret. The next task copies the EFLAGS that the switch saved and puts
 * clean ones there, so a TF is seen but never loaded.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"

#define PROG_PA         0x1000
#define PROG_TASK_B     0x1074
#define PROG_TASK_C     0x1098
#define GDT_PA          0x5000
#define TSS_A           0x6100
#define TSS_B           0x6200
#define TSS_C           0x6300
#define TSS_SIZE        0x68
#define RES_LJMP        0x7000
#define RES_LCALL       0x7004
#define RES_IRET        0x7008
#define DONE_PA         0x700c

#define SEL_CODE        0x08
#define SEL_DATA        0x10

#define EFLAGS_WANT     0x46    /* ZF, PF and bit 1, which is always set */

static const uint8_t prog[] = {
    /* 16 bit: to protected mode, flat segments */
    0xfa,                                       /* cli */
    0x31, 0xc0,                                 /* xor  %ax, %ax */
    0x8e, 0xd8,                                 /* mov  %ax, %ds */
    0x66, 0x0f, 0x01, 0x16, 0x1c, 0x10,         /* lgdtl 0x101c */
    0x66, 0xb8, 0x01, 0x00, 0x00, 0x00,         /* mov  $1, %eax */
    0x0f, 0x22, 0xc0,                           /* mov  %eax, %cr0 */
    0x66, 0xea, 0x22, 0x10, 0x00, 0x00, 0x08, 0x00, /* ljmpl $8, $0x1022 */
    /* 0x101c: the GDT's limit and address */
    0x2f, 0x00, 0x00, 0x50, 0x00, 0x00,
    /* 0x1022, 32 bit: task A */
    0x66, 0xb8, 0x10, 0x00,                     /* mov  $0x10, %ax */
    0x8e, 0xd8,                                 /* mov  %ax, %ds */
    0x8e, 0xc0,                                 /* mov  %ax, %es */
    0x8e, 0xd0,                                 /* mov  %ax, %ss */
    0xbc, 0x00, 0x40, 0x00, 0x00,               /* mov  $0x4000, %esp */
    0x66, 0xb8, 0x18, 0x00,                     /* mov  $0x18, %ax */
    0x0f, 0x00, 0xd8,                           /* ltr  %ax */
    0xbb, 0x00, 0x01, 0x00, 0x00,               /* mov  $0x100, %ebx */
    0x6a, 0x02,                                 /* push $2 */
    0x9d,                                       /* popf */
    0x81, 0xfb, 0x00, 0x01, 0x00, 0x00,         /* cmp  $0x100, %ebx */
    0xea, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00,   /* ljmp $0x20, $0  to B */
    0x6a, 0x02,                                 /* push $2 */
    0x9d,                                       /* popf */
    0x81, 0xfb, 0x00, 0x01, 0x00, 0x00,         /* cmp  $0x100, %ebx */
    0x9a, 0x00, 0x00, 0x00, 0x00, 0x28, 0x00,   /* lcall $0x28, $0  C */
    0xa1, 0x24, 0x63, 0x00, 0x00,               /* mov  TSS_C+0x24, %eax */
    0xa3, 0x08, 0x70, 0x00, 0x00,               /* mov  %eax, RES_IRET */
    0xc7, 0x05, 0x0c, 0x70, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00,                     /* movl $1, DONE */
    0xf4,                                       /* hlt */
    0xeb, 0xfd,                                 /* jmp  hlt */
    /* 0x1074: task B */
    0xa1, 0x24, 0x61, 0x00, 0x00,               /* mov  TSS_A+0x24, %eax */
    0xa3, 0x00, 0x70, 0x00, 0x00,               /* mov  %eax, RES_LJMP */
    0xc7, 0x05, 0x24, 0x61, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00,                     /* movl $2, TSS_A+0x24 */
    0x6a, 0x02,                                 /* push $2 */
    0x9d,                                       /* popf */
    0x81, 0xfb, 0x00, 0x01, 0x00, 0x00,         /* cmp  $0x100, %ebx */
    0xea, 0x00, 0x00, 0x00, 0x00, 0x18, 0x00,   /* ljmp $0x18, $0  to A */
    /* 0x1098: task C */
    0xa1, 0x24, 0x61, 0x00, 0x00,               /* mov  TSS_A+0x24, %eax */
    0xa3, 0x04, 0x70, 0x00, 0x00,               /* mov  %eax, RES_LCALL */
    0xc7, 0x05, 0x24, 0x61, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00,                     /* movl $2, TSS_A+0x24 */
    0x68, 0x02, 0x40, 0x00, 0x00,               /* push $0x4002    NT */
    0x9d,                                       /* popf */
    0x81, 0xfb, 0x00, 0x01, 0x00, 0x00,         /* cmp  $0x100, %ebx */
    0xcf,                                       /* iret            to A */
};

static void gdt_entry(QTestState *qts, int sel, uint32_t base, uint32_t limit,
                      uint8_t access, uint8_t flags)
{
    qtest_writel(qts, GDT_PA + sel, (base << 16) | (limit & 0xffff));
    qtest_writel(qts, GDT_PA + sel + 4,
                 (base & 0xff000000) | (flags << 20) | (limit & 0xf0000) |
                 (access << 8) | ((base >> 16) & 0xff));
}

/* A 32-bit TSS, not busy, and the task's state in it */
static void tss(QTestState *qts, int sel, uint32_t pa, uint32_t eip,
                uint32_t esp)
{
    int i;

    gdt_entry(qts, sel, pa, TSS_SIZE - 1, 0x89, 0);
    qtest_memset(qts, pa, 0, TSS_SIZE);
    qtest_writel(qts, pa + 0x20, eip);
    qtest_writel(qts, pa + 0x24, 2);
    qtest_writel(qts, pa + 0x34, 0x100);        /* %ebx */
    qtest_writel(qts, pa + 0x38, esp);
    for (i = 0; i < 6; i++) {                   /* es, cs, ss, ds, fs, gs */
        qtest_writel(qts, pa + 0x48 + 4 * i, i == 1 ? SEL_CODE : SEL_DATA);
    }
    qtest_writel(qts, pa + 0x64, TSS_SIZE << 16);   /* no I/O map */
}

/* ROM: the reset vector jumps to 0000:PROG_PA */
static char *write_rom(void)
{
    g_autofree uint8_t *rom = g_malloc0(64 * KiB);
    char *path = NULL;
    int fd;

    rom[0xfff0] = 0xea;
    rom[0xfff1] = PROG_PA & 0xff;
    rom[0xfff2] = PROG_PA >> 8;
    fd = g_file_open_tmp("x86-task-switch-XXXXXX.bin", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

static void test_flags(void)
{
    g_autofree char *rom = write_rom();
    QTestState *qts = qtest_initf("-machine pc -accel tcg -nodefaults "
                                  "-bios %s -S", rom);
    uint32_t ljmp, lcall, iret;
    int i;

    qtest_memwrite(qts, PROG_PA, prog, sizeof(prog));
    qtest_memset(qts, GDT_PA, 0, 8);
    gdt_entry(qts, SEL_CODE, 0, 0xfffff, 0x9b, 0xc);
    gdt_entry(qts, SEL_DATA, 0, 0xfffff, 0x93, 0xc);
    tss(qts, 0x18, TSS_A, 0, 0);
    tss(qts, 0x20, TSS_B, PROG_TASK_B, 0x3800);
    tss(qts, 0x28, TSS_C, PROG_TASK_C, 0x3c00);

    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    for (i = 0; i < 500 && qtest_readl(qts, DONE_PA) != 1; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(qtest_readl(qts, DONE_PA), ==, 1);
    ljmp = qtest_readl(qts, RES_LJMP);
    lcall = qtest_readl(qts, RES_LCALL);
    iret = qtest_readl(qts, RES_IRET);
    g_test_message("EFLAGS saved by ljmp 0x%x, lcall 0x%x, iret 0x%x",
                   ljmp, lcall, iret);
    qtest_quit(qts);
    unlink(rom);

    g_assert_cmphex(ljmp, ==, EFLAGS_WANT);
    g_assert_cmphex(lcall, ==, EFLAGS_WANT);
    g_assert_cmphex(iret, ==, EFLAGS_WANT);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg") && qtest_has_machine("pc")) {
        qtest_add_func("/x86/task-switch/flags", test_flags);
    }
    return g_test_run();
}
