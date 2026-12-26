/*
 * QTest testcase for the Sequent EISA machine: its SLIC, what the boot code
 * leaves for the kernel, its WD8013EBT and the SCSI tape drive
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "elf.h"

#define SLIC            0xf8000000
#define SLIC_CMD        0x00
#define SLIC_DEST       0x04
#define SLIC_MSG        0x08
#define SLIC_BININT     0x10
#define SLIC_TCONT      0x28
#define SLIC_TRV        0x2c
#define SLIC_TCTL       0x30
#define SLIC_SDR        0x34
#define SLIC_PROCID     0x3c

#define HBA             0x330
#define MBOX            0x10000
#define CCB             0x10100
#define DATA            0x20000

#define CHECK_COND      0x02

/* SLIC */

static uint8_t slic_cmd(QTestState *qts, uint8_t cmd, uint8_t node,
                        uint8_t msg)
{
    qtest_writeb(qts, SLIC + SLIC_DEST, node);
    qtest_writeb(qts, SLIC + SLIC_MSG, msg);
    qtest_writeb(qts, SLIC + SLIC_CMD, cmd);
    return qtest_readb(qts, SLIC + SLIC_CMD);
}

static uint8_t slic_slave(QTestState *qts, uint8_t reg)
{
    slic_cmd(qts, 0x90, 0, reg);
    g_assert_cmphex(slic_cmd(qts, 0x70, 0, 0) & 0x83, ==, 0x03);
    return qtest_readb(qts, SLIC + SLIC_SDR);
}

static void test_slic(void)
{
    QTestState *qts = qtest_init("-M sequent-els");
    uint8_t sum = 0;
    int i;

    g_assert_cmphex(qtest_readb(qts, SLIC + SLIC_PROCID), ==, 0);
    g_assert_cmphex(slic_slave(qts, 0), ==, 0x06);
    g_assert_cmphex(slic_slave(qts, 29), ==, 0x55);
    g_assert_cmphex(slic_slave(qts, 30), ==, 0xaa);
    for (i = 0; i < 32; i++) {
        sum += slic_slave(qts, i);
    }
    g_assert_cmphex(sum, ==, 0);

    /* no board at node 5 */
    g_assert_cmphex(slic_cmd(qts, 0x70, 5, 0) & 0x03, ==, 0);

    /* a gate can be had once */
    g_assert_cmphex(slic_cmd(qts, 0x40, 0, 9) & 0x10, ==, 0x10);
    g_assert_cmphex(slic_cmd(qts, 0x40, 0, 9) & 0x10, ==, 0);
    slic_cmd(qts, 0x50, 0, 9);
    g_assert_cmphex(slic_cmd(qts, 0x40, 0, 9) & 0x10, ==, 0x10);

    /* the timer: 100 ticks of 100 us, bin 3 */
    qtest_writeb(qts, SLIC + SLIC_TRV, 99);
    qtest_writeb(qts, SLIC + SLIC_TCONT, 99);
    qtest_writeb(qts, SLIC + SLIC_TCTL, 0x83);
    qtest_clock_step(qts, 5 * 1000 * 1000);
    g_assert_cmpuint(qtest_readb(qts, SLIC + SLIC_TCONT), ==, 49);
    g_assert_cmphex(qtest_readb(qts, SLIC + SLIC_BININT), ==, 0);
    qtest_clock_step(qts, 6 * 1000 * 1000);
    g_assert_cmphex(qtest_readb(qts, SLIC + SLIC_BININT), ==, 0x08);
    slic_cmd(qts, 0x20, 0, 0);
    g_assert_cmphex(qtest_readb(qts, SLIC + SLIC_SDR), ==, 3);
    g_assert_cmphex(qtest_readb(qts, SLIC + SLIC_BININT), ==, 0);

    /* the older machines' address */
    g_assert_cmphex(qtest_readb(qts, 0xc8000000 + SLIC_TRV), ==, 99);
    qtest_quit(qts);
}

/* What the kernel finds in memory */

static char *make_file(const void *data, size_t len)
{
    char *name;
    int fd = g_file_open_tmp("sequent-XXXXXX", &name, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert(write(fd, data, len) == len);
    close(fd);
    return name;
}

static void test_boot(void)
{
    /* the end of the kernel's idle loop */
    static const uint8_t idle[] = {
        0x8b, 0x43, 0x3c, 0x83, 0xf8, 0xff, 0x75, 0x12, 0x8b, 0x43, 0x08,
        0x85, 0xc6, 0x75, 0x0b, 0x8a, 0x43, 0x0d, 0x3c, 0x7f, 0x0f, 0x84,
        0x73, 0xff, 0xff, 0xff,
    };
    uint8_t elf[0x200] = { 0 };
    Elf32_Ehdr *eh = (Elf32_Ehdr *)elf;
    Elf32_Phdr *ph = (Elf32_Phdr *)(elf + sizeof(*eh));
    g_autofree char *file = NULL;
    QTestState *qts;
    char name[16];

    memcpy(eh->e_ident, ELFMAG, SELFMAG);
    eh->e_ident[EI_CLASS] = ELFCLASS32;
    eh->e_ident[EI_DATA] = ELFDATA2LSB;
    eh->e_machine = cpu_to_le16(EM_386);
    eh->e_entry = cpu_to_le32(0x100010);
    eh->e_phoff = cpu_to_le32(sizeof(*eh));
    eh->e_phentsize = cpu_to_le16(sizeof(*ph));
    eh->e_phnum = cpu_to_le16(1);
    ph->p_type = cpu_to_le32(PT_LOAD);
    ph->p_offset = cpu_to_le32(0x100);
    ph->p_vaddr = ph->p_paddr = cpu_to_le32(0x100000);
    ph->p_filesz = cpu_to_le32(0x100);
    ph->p_memsz = cpu_to_le32(0x1000);
    memset(elf + 0x100, 0x5a, 0x100);
    memcpy(elf + 0x120, idle, sizeof(idle));
    file = make_file(elf, sizeof(elf));

    qts = qtest_initf("-M sequent-els,console=com1 -m 24 -kernel %s", file);
    g_assert_cmphex(qtest_readl(qts, 0x1000fc), ==, 0x5a5a5a5a);
    g_assert_cmphex(qtest_readl(qts, 0x100100), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x600), ==, 0x100010);

    /* it halts now: sti, hlt, and a jump to the same place as before */
    g_assert_cmphex(qtest_readw(qts, 0x100020 + 18), ==, 0xf4fb);
    g_assert_cmphex(qtest_readb(qts, 0x100020 + 20), ==, 0xe9);
    g_assert_cmphex(qtest_readl(qts, 0x100020 + 21) + 25, ==,
                    (uint32_t)ldl_le_p(idle + 22) + 26);

    /* 48 half megabytes, all RAM but the second */
    g_assert_cmpuint(qtest_readl(qts, 0x202c), ==, 24 * 1024 - 512);
    g_assert_cmphex(qtest_readl(qts, 0x2030), ==, 24 * 1024 * 1024);
    g_assert_cmpuint(qtest_readl(qts, 0x2038), ==, 48);
    g_assert_cmphex(qtest_readl(qts, qtest_readl(qts, 0x2040)), ==,
                    0xfffffffd);
    g_assert_cmphex(qtest_readl(qts, qtest_readl(qts, 0x2040) + 4), ==,
                    0x0000ffff);
    g_assert_cmpuint(qtest_readb(qts, 0x2002), ==, 1);
    qtest_memread(qts, qtest_readl(qts, 0x2020), name, sizeof(name));
    g_assert_cmpstr(name, ==, "ad(0,0)unix -v");

    /* no RAM there */
    qtest_writel(qts, 0x80000, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, 0x80000), !=, 0x12345678);

    /* a reset loads it again */
    qtest_writel(qts, 0x1000fc, 0);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, 0x1000fc), ==, 0x5a5a5a5a);
    qtest_quit(qts);
    unlink(file);
}

/* The WD8013EBT: 16 KB where the ptx/LAN driver puts it */

static void test_net(void)
{
    QTestState *qts = qtest_init("-M sequent-els -nic user");
    uint8_t sum = 0;
    int i;

    for (i = 8; i < 16; i++) {
        sum += qtest_inb(qts, 0x2a0 + i);
    }
    g_assert_cmphex(sum, ==, 0xff);
    g_assert_cmphex(qtest_inb(qts, 0x2ae), ==, 0x05);
    qtest_outb(qts, 0x2a0, 0x42);
    qtest_writel(qts, 0x84000, 0x11223344);
    qtest_writel(qts, 0x86000, 0x55667788);
    g_assert_cmphex(qtest_readl(qts, 0x84000), ==, 0x11223344);
    g_assert_cmphex(qtest_readl(qts, 0x86000), ==, 0x55667788);
    qtest_quit(qts);
}

/* The tape drive, through the AHA-154x */

static void put24(uint8_t *p, uint32_t v)
{
    p[0] = v >> 16;
    p[1] = v >> 8;
    p[2] = v;
}

static void hba_cmd(QTestState *qts, const uint8_t *cmd, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        qtest_outb(qts, HBA + 1, cmd[i]);
    }
}

static void hba_init(QTestState *qts)
{
    uint8_t cmd[5] = { 0x01, 1 };

    put24(&cmd[2], MBOX);
    qtest_memset(qts, MBOX, 0, 8);
    hba_cmd(qts, cmd, sizeof(cmd));
    qtest_outb(qts, HBA, 0x20);
}

/* Returns the target status; the sense data goes to *SENSE. */
static uint8_t scsi(QTestState *qts, const uint8_t *cdb, uint32_t len,
                    uint8_t *sense)
{
    static const uint8_t start = 0x02;
    uint8_t ccb[18 + 6 + 18] = { 0 }, mb[4];
    int i;

    ccb[1] = 6 << 5;
    ccb[2] = 6;
    ccb[3] = 18;
    put24(&ccb[4], len);
    put24(&ccb[7], DATA);
    memcpy(&ccb[18], cdb, 6);
    qtest_memwrite(qts, CCB, ccb, sizeof(ccb));
    mb[0] = 1;
    put24(&mb[1], CCB);
    qtest_memwrite(qts, MBOX, mb, 4);
    hba_cmd(qts, &start, 1);

    for (i = 0; !(qtest_inb(qts, HBA + 2) & 1); i++) {
        g_assert_cmpint(i, <, 10000);
        qtest_clock_step(qts, 1000);
        g_usleep(100);
    }
    qtest_outb(qts, HBA, 0x20);
    qtest_memset(qts, MBOX + 4, 0, 4);
    qtest_memread(qts, CCB, ccb, sizeof(ccb));
    memcpy(sense, &ccb[24], 18);
    return ccb[15];
}

static void test_tape(void)
{
    static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36 };
    static const uint8_t rewind[6] = { 0x01 };
    static const uint8_t write3[6] = { 0x0a, 1, 0, 0, 3 };
    static const uint8_t mark[6] = { 0x10, 0, 0, 0, 1 };
    static const uint8_t write_var[6] = { 0x0a, 0, 0, 0, 101 };
    static const uint8_t read4[6] = { 0x08, 1, 0, 0, 4 };
    static const uint8_t read_var[6] = { 0x08, 0, 0, 2, 0 };
    static const uint8_t huge[6] = { 0x08, 1, 0xff, 0xff, 0xff };
    static const uint8_t back_mark[6] = { 0x11, 1, 0xff, 0xff, 0xff };
    g_autofree char *file = make_file("", 0);
    uint8_t buf[2048], in[2048], sense[18];
    QTestState *qts;
    int i;

    qts = qtest_initf("-M sequent-els -drive if=none,id=t,format=raw,file=%s "
                      "-device scsi-tape,scsi-id=6,drive=t", file);
    hba_init(qts);
    while (scsi(qts, inquiry, 36, sense)) {
        /* unit attention after the power on */
    }
    qtest_memread(qts, DATA, in, 36);
    g_assert_cmphex(in[0], ==, 0x01);
    g_assert_cmpint(memcmp(&in[8], "ARCHIVE VIPER 150", 17), ==, 0);
    scsi(qts, rewind, 0, sense);
    g_assert_cmphex(scsi(qts, rewind, 0, sense), ==, 0);

    /* three blocks, a filemark, a record of 101 bytes */
    for (i = 0; i < sizeof(buf); i++) {
        buf[i] = i * 7 + (i >> 8);
    }
    qtest_memwrite(qts, DATA, buf, sizeof(buf));
    g_assert_cmphex(scsi(qts, write3, 1536, sense), ==, 0);
    g_assert_cmphex(scsi(qts, mark, 0, sense), ==, 0);
    g_assert_cmphex(scsi(qts, write_var, 101, sense), ==, 0);
    g_assert_cmphex(scsi(qts, rewind, 0, sense), ==, 0);

    /* read one block too many: three, and the filemark */
    qtest_memset(qts, DATA, 0, sizeof(buf));
    g_assert_cmphex(scsi(qts, read4, 2048, sense), ==, CHECK_COND);
    g_assert_cmphex(sense[2], ==, 0x80);
    g_assert_cmpuint(ldl_be_p(&sense[3]), ==, 1);
    qtest_memread(qts, DATA, in, sizeof(in));
    g_assert_cmpint(memcmp(in, buf, 1536), ==, 0);
    g_assert_cmphex(in[1536], ==, 0);

    /* a short record: wrong length, 411 bytes less than asked for */
    g_assert_cmphex(scsi(qts, read_var, 512, sense), ==, CHECK_COND);
    g_assert_cmphex(sense[2], ==, 0x20);
    g_assert_cmpuint(ldl_be_p(&sense[3]), ==, 512 - 101);
    qtest_memread(qts, DATA, in, 101);
    g_assert_cmpint(memcmp(in, buf, 101), ==, 0);

    /* the end of the data */
    g_assert_cmphex(scsi(qts, read_var, 512, sense), ==, CHECK_COND);
    g_assert_cmphex(sense[2] & 0x0f, ==, 0x08);

    /* more than any host can take: 8 GB in one command */
    g_assert_cmphex(scsi(qts, huge, 512, sense), ==, CHECK_COND);
    g_assert_cmphex(sense[2] & 0x0f, ==, 0x05);

    /* back over the filemark: a read sees it at once */
    g_assert_cmphex(scsi(qts, back_mark, 0, sense), ==, 0);
    g_assert_cmphex(scsi(qts, read_var, 512, sense), ==, CHECK_COND);
    g_assert_cmphex(sense[2], ==, 0x80);
    qtest_quit(qts);
    unlink(file);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/sequent/slic", test_slic);
    qtest_add_func("/sequent/boot", test_boot);
    qtest_add_func("/sequent/net", test_net);
    qtest_add_func("/sequent/tape", test_tape);
    return g_test_run();
}
