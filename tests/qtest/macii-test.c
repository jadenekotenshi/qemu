/*
 * QTest testcase for the Apple Macintosh IIx (-M macii)
 *
 * The Macintosh II Video Card (video=toby), LEMU's own card on the 24-bit
 * bus (video=lemufb), the ADB keyboard's register 2 and command timing,
 * and -kernel with an A/UX COFF kernel that runs the 68851's pmove #imm
 * and pflushr, the 680x0's usp, isp and vbr in the MCP debug tools, and
 * the NuBus Ethernet card (-nic model=ae6) in slot A.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "libqtest-single.h"
#include "qobject/qdict.h"

#define TOBY_BASE       0xf9000000u
#define TOBY_ROM_TOP    (TOBY_BASE + 0xfffffc)
#define TOBY_CLUT_ADDR  (TOBY_BASE + 0x9001c)
#define TOBY_CLUT_DATA  (TOBY_BASE + 0x90018)

#define LFB_BASE        0xf9000000u
#define LFB_BASE24      0xf9900000u /* the same bytes, for 24-bit mode */
#define LFB_REGS        (LFB_BASE + 0xf00000)
#define LFB_PB          (LFB_REGS + 0x04)
#define LFB_CALL        (LFB_REGS + 0x08)
#define LFB_RESULT      (LFB_REGS + 0x0c)
#define LFB_SIZE        (LFB_REGS + 0x1c)
#define LFB_STATUS      3
#define cscGetMode      2
#define cscGetNextResolution 17
#define PB              0x10000     /* CntrlParam: csCode 26, csParam 28 */
#define PARAM           0x10100

#define AE6_BASE        0xfa000000u
#define AE6_RAM         (AE6_BASE + 0xd0000)
#define AE6_REG(n)      (AE6_BASE + 0xe0000 + (15 - (n)) * 4)
#define AE6_ROM(i)      (AE6_BASE + 0xff000 + (i) * 4)
#define AE6_ROM_BYTES   0x400

#define VIA1_BASE       0x50000000u
#define VIA_ORB         (VIA1_BASE + 0x0000)
#define VIA_DDRB        (VIA1_BASE + 0x0400)
#define VIA_DDRA        (VIA1_BASE + 0x0600)
#define VIA_SR          (VIA1_BASE + 0x1400)
#define VIA_ACR         (VIA1_BASE + 0x1600)
#define VIA_IFR         (VIA1_BASE + 0x1a00)
#define VIA_ANH         (VIA1_BASE + 0x1e00)

/* byte i of the 4 KB Declaration ROM, on byte lane 0 */
static uint8_t toby_rom(QTestState *qts, int i)
{
    return qtest_readb(qts, TOBY_ROM_TOP - (0xfff - i) * 4);
}

static void test_toby_rom(void)
{
    QTestState *qts = qtest_init("-M macii,video=toby");
    uint32_t dir = 0, crc = 0;
    int i;

    /* the directory offset A/UX 0.7 looks for, at 0xfsffffb0 */
    for (i = 0; i < 4; i++) {
        dir = dir << 8 | qtest_readb(qts, TOBY_BASE + 0xffffb0 + i * 4);
    }
    g_assert_cmphex(dir, ==, 0x00fff014);
    /* byte lanes, test pattern, and the other lanes empty */
    g_assert_cmphex(toby_rom(qts, 0xfff), ==, 0xe1);
    g_assert_cmphex(toby_rom(qts, 0xffa), ==, 0x5a);
    g_assert_cmphex(toby_rom(qts, 0xffd), ==, 0xc7);
    g_assert_cmphex(qtest_readb(qts, TOBY_ROM_TOP + 3), ==, 0xff);
    /* the directory at the start: the board sResource first */
    g_assert_cmphex(toby_rom(qts, 0), ==, 0x01);
    /* the CRC */
    for (i = 0; i < 0x1000; i++) {
        crc = (crc << 1) | (crc >> 31);
        if (i < 0xff4 || i >= 0xff8) {
            crc += toby_rom(qts, i);
        }
    }
    g_assert_cmphex(crc, ==, (uint32_t)toby_rom(qts, 0xff4) << 24 |
                    toby_rom(qts, 0xff5) << 16 | toby_rom(qts, 0xff6) << 8 |
                    toby_rom(qts, 0xff7));
    qtest_quit(qts);
}

static void test_toby_regs(void)
{
    QTestState *qts = qtest_init("-M macii,video=toby");
    int i;

    /* VRAM keeps what the CPU writes */
    qtest_writel(qts, TOBY_BASE + 0x1000, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(qts, TOBY_BASE + 0x1000), ==, 0xdeadbeef);

    /*
     * The Bt453: three bytes to an entry, read back as written. The card
     * inverts the data lines, so the address goes down as it goes up.
     */
    qtest_writeb(qts, TOBY_CLUT_ADDR, 0xfa);
    for (i = 0; i < 6; i++) {
        qtest_writeb(qts, TOBY_CLUT_DATA, 0x12 + i * 0x11);
    }
    g_assert_cmphex(qtest_readb(qts, TOBY_CLUT_ADDR), ==, 0xf8);
    qtest_writeb(qts, TOBY_CLUT_ADDR, 0xfa);
    for (i = 0; i < 6; i++) {
        g_assert_cmphex(qtest_readb(qts, TOBY_CLUT_DATA), ==, 0x12 + i * 0x11);
    }
    qtest_quit(qts);
}

/* A status call to LEMU's card, as its driver makes it */
static int32_t lfb_status(QTestState *qts, int code)
{
    qtest_writew(qts, PB + 26, code);
    qtest_writel(qts, PB + 28, PARAM);
    qtest_writel(qts, LFB_PB, PB);
    qtest_writel(qts, LFB_CALL, LFB_STATUS);
    return qtest_readl(qts, LFB_RESULT);
}

/*
 * LEMU's card: this ROM and Mac OS without 32-Bit QuickDraw draw in 24-bit
 * mode, where a slot has 1 MB at $S00000. So the screen is at $FsS00000,
 * and no screen is larger than 1 MB or deeper than 8 bits.
 */
static void test_lemufb_24bit(void)
{
    QTestState *qts = qtest_init("-M macii,video=lemufb");
    uint32_t id = 0xfffffffe, w, h;     /* find the first */
    int n = 0;

    /* RAM at 0, not the ROM */
    qtest_writeb(qts, VIA_DDRA, 0x10);
    qtest_writeb(qts, VIA_ANH, 0x00);

    g_assert_cmphex(qtest_readl(qts, LFB_SIZE), ==, 1024 << 16 | 768);
    qtest_writel(qts, LFB_BASE24 + 0x1000, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(qts, LFB_BASE + 0x1000), ==, 0xdeadbeef);
    g_assert_cmpint(lfb_status(qts, cscGetMode), ==, 0);
    g_assert_cmphex(qtest_readl(qts, PARAM + 8), ==, LFB_BASE24);

    for (;;) {
        qtest_writel(qts, PARAM, id);
        g_assert_cmpint(lfb_status(qts, cscGetNextResolution), ==, 0);
        id = qtest_readl(qts, PARAM + 4);
        if (id == 0xfffffffd) {         /* no more */
            break;
        }
        w = qtest_readl(qts, PARAM + 8);
        h = qtest_readl(qts, PARAM + 12);
        g_assert_cmpuint(w * h, <, 1024 * 1024);
        g_assert_cmphex(qtest_readw(qts, PARAM + 20), ==, 0x83);
        g_assert_cmpint(++n, <=, 32);
    }
    g_assert_cmpint(n, >, 5);
    qtest_quit(qts);
}

static uint32_t ae6_rom32(QTestState *qts, uint32_t i)
{
    return qtest_readb(qts, AE6_ROM(i)) << 24 |
           qtest_readb(qts, AE6_ROM(i + 1)) << 16 |
           qtest_readb(qts, AE6_ROM(i + 2)) << 8 |
           qtest_readb(qts, AE6_ROM(i + 3));
}

/* where the entry at i points: its 24-bit offset is from the entry */
static uint32_t ae6_rom_follow(QTestState *qts, uint32_t i)
{
    return i + sextract32(ae6_rom32(qts, i), 0, 24);
}

/* the entry with this id in the sResource list at i */
static uint32_t ae6_rom_find(QTestState *qts, uint32_t i, uint8_t id)
{
    for (; ae6_rom32(qts, i) >> 24 != 0xff; i += 4) {
        if (ae6_rom32(qts, i) >> 24 == id) {
            return i;
        }
    }
    g_assert_not_reached();
}

static void test_ae6_rom(void)
{
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x57 };
    QTestState *qts = qtest_init("-M macii,video=toby"
                                 " -nic user,model=ae6,mac=52:54:00:12:34:57");
    uint32_t hdr = AE6_ROM_BYTES - 20, dir, rsrc, crc = 0, i;

    /* byte lane 0 at the top of the slot and through the 1 MB repeats */
    g_assert_cmphex(qtest_readb(qts, AE6_BASE + 0xfffffc), ==, 0xe1);
    g_assert_cmphex(qtest_readb(qts, AE6_BASE + 0x0ffffc), ==, 0xe1);
    g_assert_cmphex(qtest_readb(qts, AE6_BASE + 0xfffffd), ==, 0xff);
    g_assert_cmphex(ae6_rom32(qts, hdr + 14), ==, 0x5a932bc7);
    for (i = 0; i < AE6_ROM_BYTES; i++) {
        crc = (crc << 1) | (crc >> 31);
        if (i < hdr + 8 || i >= hdr + 12) {
            crc += qtest_readb(qts, AE6_ROM(i));
        }
    }
    g_assert_cmphex(ae6_rom32(qts, hdr + 8), ==, crc);

    /* the board ID, and the station address in entry 0x80 of sResource 128 */
    dir = ae6_rom_follow(qts, hdr);
    rsrc = ae6_rom_follow(qts, ae6_rom_find(qts, dir, 1));
    g_assert_cmphex(ae6_rom32(qts, ae6_rom_find(qts, rsrc, 32)), ==,
                    0x20000008);
    rsrc = ae6_rom_follow(qts, ae6_rom_find(qts, dir, 128));
    i = ae6_rom_follow(qts, ae6_rom_find(qts, rsrc, 0x80));
    for (int j = 0; j < 6; j++) {
        g_assert_cmphex(qtest_readb(qts, AE6_ROM(i + j)), ==, mac[j]);
    }
    qtest_quit(qts);
}

static void test_ae6_regs(void)
{
    QTestState *qts = qtest_init("-M macii,video=toby -nic user,model=ae6");

    /* 16 KB of RAM, repeated: A/UX looks for the repeat to size it */
    qtest_writew(qts, AE6_RAM, 0x1234);
    qtest_writel(qts, AE6_RAM + 2, 0x56789abc);
    g_assert_cmphex(qtest_readw(qts, AE6_RAM + 0x4000), ==, 0x1234);
    g_assert_cmphex(qtest_readl(qts, AE6_RAM + 0xc002), ==, 0x56789abc);

    /* stop: the DP8390 sets ISR RST, which A/UX waits for */
    qtest_writeb(qts, AE6_REG(0), 0x21);
    g_assert_cmphex(qtest_readb(qts, AE6_REG(0)), ==, 0x21);
    g_assert_cmphex(qtest_readb(qts, AE6_REG(7)) & 0x80, ==, 0x80);
    qtest_writeb(qts, AE6_REG(7), 0xff);
    /* only byte lane 0 reaches the chip */
    g_assert_cmphex(qtest_readb(qts, AE6_REG(0) + 1), ==, 0xff);

    /* page 1: the station address registers */
    qtest_writeb(qts, AE6_REG(0), 0x61);
    qtest_writeb(qts, AE6_REG(1), 0xa5);
    qtest_writeb(qts, AE6_REG(6), 0x5a);
    g_assert_cmphex(qtest_readb(qts, AE6_REG(1)), ==, 0xa5);
    g_assert_cmphex(qtest_readb(qts, AE6_REG(6)), ==, 0x5a);
    qtest_quit(qts);
}

/* No -nic with model=ae6, no card: slot A stays empty */
static void test_ae6_none(void)
{
    QTestState *qts = qtest_init("-M macii,video=toby -nic user");
    char *tree = qtest_hmp(qts, "info qtree");

    g_assert(!strstr(tree, "nubus-ae6"));
    g_free(tree);
    qtest_quit(qts);
}

/* An ADB talk, through the VIA1 shift register and state lines */
static uint16_t adb_talk(QTestState *qts, uint8_t cmd)
{
    uint16_t r;

    qtest_writeb(qts, VIA_ORB, 0x30);           /* idle */
    qtest_writeb(qts, VIA_ACR, 0x1c);           /* shift out */
    qtest_writeb(qts, VIA_SR, cmd);
    qtest_writeb(qts, VIA_ORB, 0x00);           /* new: the command */
    qtest_writeb(qts, VIA_ACR, 0x0c);           /* shift in */
    qtest_writeb(qts, VIA_ORB, 0x10);           /* even */
    r = qtest_readb(qts, VIA_SR) << 8;
    qtest_writeb(qts, VIA_ORB, 0x20);           /* odd */
    r |= qtest_readb(qts, VIA_SR);
    qtest_writeb(qts, VIA_ORB, 0x30);
    return r;
}

static void send_key(QTestState *qts, const char *key, bool down)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'input-send-event',"
                           " 'arguments': {'events': [{'type': 'key',"
                           " 'data': {'down': %i, 'key': {'type': 'qcode',"
                           " 'data': %s}}}]}}", down, key);

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

static void test_adb_kbd_reg2(void)
{
    QTestState *qts = qtest_init("-M macii,video=toby");

    qtest_writeb(qts, VIA_DDRB, 0x30);
    /* talk register 2 of the keyboard (address 2): no key down */
    g_assert_cmphex(adb_talk(qts, 0x2e), ==, 0xffff);
    send_key(qts, "ctrl", true);
    g_assert_cmphex(adb_talk(qts, 0x2e), ==, 0xf7ff);
    send_key(qts, "shift", true);
    g_assert_cmphex(adb_talk(qts, 0x2e), ==, 0xf3ff);
    send_key(qts, "ctrl", false);
    send_key(qts, "shift", false);
    g_assert_cmphex(adb_talk(qts, 0x2e), ==, 0xffff);
    qtest_quit(qts);
}

/*
 * System 6.0.2 ends an autopoll reply with the next command: it goes to the
 * new state while SR still shifts in, and then writes the command to SR
 */
static void test_adb_new_before_sr(void)
{
    QTestState *qts = qtest_init("-M macii,video=toby");
    uint16_t r;

    qtest_writeb(qts, VIA_DDRB, 0x30);
    qtest_writeb(qts, VIA_ORB, 0x30);           /* idle */
    qtest_writeb(qts, VIA_ACR, 0x0c);           /* shift in */
    qtest_writeb(qts, VIA_ORB, 0x00);           /* new, no command yet */
    qtest_writeb(qts, VIA_IFR, 0x04);
    qtest_writeb(qts, VIA_ACR, 0x1c);           /* shift out */
    g_assert_cmphex(qtest_readb(qts, VIA_IFR) & 0x04, ==, 0);
    qtest_writeb(qts, VIA_SR, 0x2e);            /* talk 2, register 2 */
    g_assert_cmphex(qtest_readb(qts, VIA_IFR) & 0x04, ==, 0x04);
    qtest_writeb(qts, VIA_ACR, 0x0c);
    qtest_writeb(qts, VIA_ORB, 0x10);           /* even */
    r = qtest_readb(qts, VIA_SR) << 8;
    qtest_writeb(qts, VIA_ORB, 0x20);           /* odd */
    r |= qtest_readb(qts, VIA_SR);
    /* no key is down */
    g_assert_cmphex(r, ==, 0xffff);
    g_assert_cmphex(qtest_readb(qts, VIA_ORB) & 0x08, ==, 0x08);
    qtest_writeb(qts, VIA_ORB, 0x30);

    /* the usual order still works after it */
    g_assert_cmphex(adb_talk(qts, 0x2e), ==, 0xffff);
    qtest_quit(qts);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = v >> 8;
    p[1] = v;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}

/* A COFF kernel with code at 0x1000, in a temporary file */
static char *kernel_file(const uint8_t *code, size_t len)
{
    g_autofree uint8_t *f = g_malloc0(88 + len);
    GError *err = NULL;
    char *path;
    int fd;

    put16(f, 0x0150);                   /* COFF, mc68k (A/UX) */
    put16(f + 2, 1);                    /* one section */
    put16(f + 16, 28);                  /* the a.out header */
    put16(f + 20, 0x0107);
    put32(f + 24, len);                 /* tsize */
    put32(f + 36, 0x1000);              /* entry */
    memcpy(f + 48, ".text", 5);
    put32(f + 56, 0x1000);              /* paddr */
    put32(f + 60, 0x1000);              /* vaddr */
    put32(f + 64, len);
    put32(f + 68, 88);                  /* file offset */
    put32(f + 84, 0x20);                /* STYP_TEXT */
    memcpy(f + 88, code, len);

    fd = g_file_open_tmp("macii-kernel-XXXXXX", &path, &err);
    g_assert_no_error(err);
    g_assert(write(fd, f, 88 + len) == 88 + len);
    close(fd);
    return path;
}

/* One bank of SIMMs: the other one is empty, but gives no bus error */
static void test_ram_empty_bank(void)
{
    static const uint8_t code[] = {
        0x20, 0x39, 0x04, 0x00, 0x00, 0x00,     /* move.l $04000000,d0 */
        0x23, 0xc0, 0x00, 0x00, 0x20, 0x00,     /* move.l d0,$2000 */
        0x23, 0xfc, 0x12, 0x34, 0x56, 0x78,     /* move.l #$12345678, */
        0x00, 0x00, 0x20, 0x04,                 /*   $2004 */
        0x60, 0xfe,                             /* bra.s * */
    };
    g_autofree char *path = kernel_file(code, sizeof(code));
    QTestState *qts;
    int i;

    qts = qtest_initf("-M macii,video=toby -m 64 -accel tcg -kernel %s",
                      path);
    for (i = 0; i < 500 && qtest_readl(qts, 0x2004) != 0x12345678; i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(qtest_readl(qts, 0x2004), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, 0x2000), ==, 0xffffffff);
    qtest_quit(qts);
    unlink(path);
}

static void test_kernel_coff(void)
{
    static const uint8_t code[] = {
        0xf0, 0x3c, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, /* pmove #0,%tc */
        0xf0, 0x3c, 0xa0, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, /* pflushr #0 */
        0x23, 0xfc, 0x12, 0x34, 0x56, 0x78,             /* move.l #,0x2000 */
        0x00, 0x00, 0x20, 0x00,
        0x60, 0xfe,                                     /* bra.s . */
    };
    g_autofree char *path = kernel_file(code, sizeof(code));
    QTestState *qts;
    int i;

    qts = qtest_initf("-M macii,video=toby -accel tcg -kernel %s", path);
    for (i = 0; i < 100 && qtest_readl(qts, 0x2000) != 0x12345678; i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(qtest_readl(qts, 0x2000), ==, 0x12345678);
    qtest_quit(qts);
    unlink(path);
}

/* RESET with -kernel resets the machine, which loads the kernel again */
static void test_kernel_reboot(void)
{
    static const uint8_t code[] = {
        0x52, 0xb9, 0x00, 0x00, 0x20, 0x00,             /* addq.l #1,0x2000 */
        0x0c, 0xb9, 0x00, 0x00, 0x00, 0x02,             /* cmpi.l #2,0x2000 */
        0x00, 0x00, 0x20, 0x00,
        0x67, 0x02,                                     /* beq.s +2 */
        0x4e, 0x70,                                     /* reset */
        0x60, 0xfe,                                     /* bra.s . */
    };
    g_autofree char *path = kernel_file(code, sizeof(code));
    QTestState *qts;
    int i;

    qts = qtest_initf("-M macii,video=toby -accel tcg -kernel %s", path);
    for (i = 0; i < 200 && qtest_readl(qts, 0x2000) != 2; i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(qtest_readl(qts, 0x2000), ==, 2);
    qtest_quit(qts);
    unlink(path);
}

/* The MCP debug tools name the stack pointers that are not in a7 */
/* info registers shows the 68030's own MMU registers */
static void test_mmu030_regs(void)
{
    static const uint8_t code[] = {
        0x41, 0xfa, 0x00, 0x0c,                         /* lea data,%a0 */
        0xf0, 0x10, 0x4c, 0x00,                         /* pmove (%a0),%crp */
        0xf0, 0x10, 0x48, 0x00,                         /* pmove (%a0),%srp */
        0x60, 0xfe,                                     /* bra.s . */
        0x7f, 0xff, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, /* data */
    };
    g_autofree char *path = kernel_file(code, sizeof(code));
    QTestState *qts;
    char *regs = NULL;
    int i;

    qts = qtest_initf("-M macii,video=toby -accel tcg -kernel %s", path);
    for (i = 0; i < 200; i++) {
        g_free(regs);
        regs = qtest_hmp(qts, "info registers");
        if (strstr(regs, "SRP 7fff000200010000")) {
            break;
        }
        g_usleep(10000);
    }
    g_assert(strstr(regs, "TC 00000000 CRP 7fff000200010000"
                    " SRP 7fff000200010000"));
    g_assert(strstr(regs, "TT0/1: 00000000/00000000"));
    g_assert(!strstr(regs, "TCR "));
    g_free(regs);
    qtest_quit(qts);
    unlink(path);
}

static void test_mcp_sys_regs(void)
{
    static const uint8_t code[] = {
        0x20, 0x7c, 0x00, 0x00, 0x12, 0x34,             /* movea.l #,%a0 */
        0x4e, 0x60,                                     /* move %a0,%usp */
        0x60, 0xfe,                                     /* bra.s . */
    };
    g_autofree char *path = kernel_file(code, sizeof(code));
    QTestState *qts;
    QDict *rsp, *ret;

    qts = qtest_initf("-M macii,video=toby -accel tcg -kernel %s -S", path);
    rsp = qtest_qmp(qts, "{'execute': 'debug-run', 'arguments':"
                    " {'address': '0x1008', 'condition': 'usp == 0x1234"
                    " && isp == 0x400 && vbr == 0 && sp == isp',"
                    " 'timeout-ms': 10000}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert(qdict_get_bool(ret, "reached"));
    qobject_unref(rsp);
    qtest_quit(qts);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/macii/toby/rom", test_toby_rom);
    qtest_add_func("/macii/toby/regs", test_toby_regs);
    qtest_add_func("/macii/lemufb/24bit", test_lemufb_24bit);
    qtest_add_func("/macii/adb/kbd-reg2", test_adb_kbd_reg2);
    qtest_add_func("/macii/adb/new-before-sr", test_adb_new_before_sr);
    qtest_add_func("/macii/ae6/rom", test_ae6_rom);
    qtest_add_func("/macii/ae6/regs", test_ae6_regs);
    qtest_add_func("/macii/ae6/none", test_ae6_none);
    qtest_add_func("/macii/kernel/coff", test_kernel_coff);
    qtest_add_func("/macii/ram/empty-bank", test_ram_empty_bank);
    qtest_add_func("/macii/kernel/reboot", test_kernel_reboot);
    qtest_add_func("/macii/mcp/sys-regs", test_mcp_sys_regs);
    qtest_add_func("/macii/mcp/mmu030-regs", test_mmu030_regs);

    return g_test_run();
}
