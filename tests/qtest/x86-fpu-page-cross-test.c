/*
 * QTest: 80-bit x87 loads and stores that cross a page (x86, TCG)
 *
 * The part of the ten bytes after the page boundary belongs to the page that
 * is mapped there. The TCG helper used the physical page after the first one
 * instead when 1 to 7 bytes were in the first page: fstpt overwrote a page
 * the program had not named, and fldt read from it.
 *
 * The program runs in protected mode with paging. For each of the nine ways
 * to split the ten bytes it stores pi across a boundary, and loads pi across
 * another boundary where the test put it, then stores that in one piece. The
 * two pages at a boundary are never next to each other in physical memory,
 * and the page after the first one is filled with a marker.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"

#define PROG_PA         0x1000
#define GDT_PA          0x5000
#define DONE_PA         0x7000
#define LOADED_PA(n)    (0x7000 + 0x10 * (n))
#define PDIR_PA         0x10000
#define PTAB0_PA        0x11000         /* the first 4 MB, identity */
#define PTAB1_PA        0x12000         /* 4 MB to 8 MB */

/* n bytes in the first page; the pages for the load are 1 MB further on */
#define PAGE_SIZE       0x1000
#define STORE_VPN(n)    (2 * ((n) - 1))
#define LOAD_VPN(n)     (0x100 + STORE_VPN(n))
#define STORE_PA(n)     (0x200000 + 0x4000 * (n))
#define LOAD_PA(n)      (0x280000 + 0x4000 * (n))
#define SECOND(pa)      ((pa) + 2 * PAGE_SIZE)

#define MARK            0xa5
#define LEN             10

/* what fldpi and fstpt give in the default rounding mode */
static const uint8_t pi[LEN] = {
    0x35, 0xc2, 0x68, 0x21, 0xa2, 0xda, 0x0f, 0xc9, 0x00, 0x40
};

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
    0x17, 0x00, 0x00, 0x50, 0x00, 0x00,
    /* 0x1022, 32 bit */
    0x66, 0xb8, 0x10, 0x00,                     /* mov  $0x10, %ax */
    0x8e, 0xd8,                                 /* mov  %ax, %ds */
    0x8e, 0xd0,                                 /* mov  %ax, %ss */
    0xb8, 0x00, 0x00, 0x01, 0x00,               /* mov  $PDIR, %eax */
    0x0f, 0x22, 0xd8,                           /* mov  %eax, %cr3 */
    0xb8, 0x01, 0x00, 0x00, 0x80,               /* mov  $PG | PE, %eax */
    0x0f, 0x22, 0xc0,                           /* mov  %eax, %cr0 */
    0xdb, 0xe3,                                 /* fninit */
    0xbb, 0x01, 0x00, 0x00, 0x00,               /* mov  $1, %ebx */
    0xba, 0xff, 0x0f, 0x40, 0x00,               /* mov  $0x400fff, %edx */
    0xbf, 0x10, 0x70, 0x00, 0x00,               /* mov  $LOADED(1), %edi */
    0xd9, 0xeb,                                 /* 1: fldpi */
    0xdb, 0x3a,                                 /* fstpt (%edx) */
    0xdb, 0xaa, 0x00, 0x00, 0x10, 0x00,         /* fldt 0x100000(%edx) */
    0xdb, 0x3f,                                 /* fstpt (%edi) */
    0x81, 0xc2, 0xff, 0x1f, 0x00, 0x00,         /* add  $0x1fff, %edx */
    0x83, 0xc7, 0x10,                           /* add  $0x10, %edi */
    0x43,                                       /* inc  %ebx */
    0x83, 0xfb, 0x0a,                           /* cmp  $10, %ebx */
    0x75, 0xe5,                                 /* jne  1b */
    0xc7, 0x05, 0x00, 0x70, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00,                     /* movl $1, DONE */
    0xf4,                                       /* 2: hlt */
    0xeb, 0xfd,                                 /* jmp  2b */
};

/* ROM: the reset vector jumps to 0000:PROG_PA */
static char *write_rom(void)
{
    g_autofree uint8_t *rom = g_malloc0(64 * KiB);
    char *path = NULL;
    int fd;

    rom[0xfff0] = 0xea;
    rom[0xfff1] = PROG_PA & 0xff;
    rom[0xfff2] = PROG_PA >> 8;
    fd = g_file_open_tmp("x86-fpu-page-cross-XXXXXX.bin", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

static void map(QTestState *qts, int vpn, uint32_t pa)
{
    qtest_writel(qts, PTAB1_PA + 4 * vpn, pa | 3);
}

static void test_page_cross(void)
{
    g_autofree char *rom = write_rom();
    QTestState *qts = qtest_initf("-machine pc -accel tcg -m 16 -nodefaults "
                                  "-bios %s -S", rom);
    uint8_t want[LEN], got[LEN], mark[LEN];
    int i, n;

    memset(mark, MARK, LEN);
    qtest_memwrite(qts, PROG_PA, prog, sizeof(prog));
    qtest_writeq(qts, GDT_PA, 0);
    qtest_writeq(qts, GDT_PA + 0x08, 0x00cf9b000000ffffull);    /* code */
    qtest_writeq(qts, GDT_PA + 0x10, 0x00cf93000000ffffull);    /* data */

    qtest_memset(qts, PDIR_PA, 0, 3 * PAGE_SIZE);
    qtest_writel(qts, PDIR_PA, PTAB0_PA | 3);
    qtest_writel(qts, PDIR_PA + 4, PTAB1_PA | 3);
    for (i = 0; i < 1024; i++) {
        qtest_writel(qts, PTAB0_PA + 4 * i, (i * PAGE_SIZE) | 3);
    }
    for (n = 1; n < LEN; n++) {
        map(qts, STORE_VPN(n), STORE_PA(n));
        map(qts, STORE_VPN(n) + 1, SECOND(STORE_PA(n)));
        qtest_memset(qts, STORE_PA(n), MARK, 3 * PAGE_SIZE);

        map(qts, LOAD_VPN(n), LOAD_PA(n));
        map(qts, LOAD_VPN(n) + 1, SECOND(LOAD_PA(n)));
        qtest_memset(qts, LOAD_PA(n), MARK, 3 * PAGE_SIZE);
        qtest_memwrite(qts, LOAD_PA(n) + PAGE_SIZE - n, pi, n);
        qtest_memwrite(qts, SECOND(LOAD_PA(n)), pi + n, LEN - n);
    }

    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    for (i = 0; i < 500 && qtest_readl(qts, DONE_PA) != 1; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(qtest_readl(qts, DONE_PA), ==, 1);

    for (n = 1; n < LEN; n++) {
        g_test_message("%d of the %d bytes in the first page", n, LEN);

        /* the page after the first one is not the program's */
        qtest_memread(qts, STORE_PA(n) + PAGE_SIZE, got, LEN);
        g_assert_cmpmem(got, LEN, mark, LEN);

        qtest_memread(qts, STORE_PA(n) + PAGE_SIZE - n, got, n);
        g_assert_cmpmem(got, n, pi, n);
        memcpy(want, mark, LEN);
        memcpy(want, pi + n, LEN - n);
        qtest_memread(qts, SECOND(STORE_PA(n)), got, LEN);
        g_assert_cmpmem(got, LEN, want, LEN);

        qtest_memread(qts, LOADED_PA(n), got, LEN);
        g_assert_cmpmem(got, LEN, pi, LEN);
    }
    qtest_quit(qts);
    unlink(rom);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg") && qtest_has_machine("pc")) {
        qtest_add_func("/x86/fpu/page-cross", test_page_cross);
    }
    return g_test_run();
}
