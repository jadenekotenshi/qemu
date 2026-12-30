/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM: read the boot block of a SCSI disk or a diskette.
 * All by polling, with the data through the 82380.
 */
#include "prom.h"

/* ---- DMA ---- */

/* From the device to memory */
void dma_read(int ch, u32 phys, int len)
{
    static const u8 page[8] = { 7, 3, 1, 2, 15, 11, 9, 10 };
    u32 base = V_82380 + (ch & 4 ? 0xc0 : 0);
    int c = ch & 3;

    len--;
    R8(base + 0x0a) = 4 | c;                    /* off */
    R8(base + 0x19) = c;                        /* no chaining */
    R8(base + 0x0c) = 0;                        /* low bytes first */
    R8(base + 0x0b) = 0x40 | 1 << 2 | c;        /* single, device to memory */
    R8(base + 0x01 + 2 * c) = len;
    R8(base + 0x01 + 2 * c) = len >> 8;
    R8(base + 0x11 + 2 * c) = len >> 16;
    R8(base + 0x00 + 2 * c) = phys;
    R8(base + 0x00 + 2 * c) = phys >> 8;
    R8(V_82380 + 0x80 + page[ch]) = phys >> 16;
    R8(base + 0x10 + 2 * c) = phys >> 24;
    R8(base + 0x0a) = c;                        /* on */
}

/* ---- SCSI: WD33C93 ---- */

#define SCSI_DMA        7
#define WD_OWN_ID       0x00
#define WD_CONTROL      0x01
#define WD_CDB          0x03
#define WD_LUN          0x0f
#define WD_PHASE        0x10
#define WD_SYNC         0x11
#define WD_COUNT        0x12
#define WD_DEST         0x15
#define WD_SOURCE       0x16
#define WD_STATUS       0x17
#define WD_COMMAND      0x18
#define CMD_RESET       0x00
#define CMD_SELECT_ATN  0x08            /* select and transfer */
#define STATUS_DONE     0x16
#define AUX_INT         0x80

static void wd_write(int reg, int val)
{
    R8(V_SCSI) = reg;
    R8(V_SCSI + 4) = val;
}

static int wd_read(int reg)
{
    R8(V_SCSI) = reg;
    return R8(V_SCSI + 4);
}

/* The chip's status when it is done, or -1 */
static int wd_wait(int ms)
{
    int end = nmiclock + ms;

    while (!(R8(V_SCSI) & AUX_INT)) {
        if (nmiclock - end > 0) {
            return -1;
        }
    }
    return wd_read(WD_STATUS);
}

static void scsi_reset(void)
{
    R8(V_SYSCTRL) &= ~0x10;
    delay(20);
    R8(V_SYSCTRL) |= 0x10;
    delay(20);
    wd_write(WD_OWN_ID, 7);
    wd_write(WD_COMMAND, CMD_RESET);
    wd_wait(100);
}

/* The target's status byte, or -1 */
static int scsi_command(int target, int lun, const u8 *cdb, u32 phys, int len)
{
    int s;

    if (len) {
        dma_read(SCSI_DMA, phys, len);
    }
    wd_write(WD_CONTROL, len ? 0x8c : 0x0c);
    wd_write(0x02, 0x20);                       /* the selection timeout */
    for (int i = 0; i < 6; i++) {
        wd_write(WD_CDB + i, cdb[i]);
    }
    wd_write(WD_LUN, lun);
    wd_write(WD_PHASE, 0);
    wd_write(WD_SYNC, 0);
    wd_write(WD_COUNT, len >> 16);
    wd_write(WD_COUNT + 1, len >> 8);
    wd_write(WD_COUNT + 2, len);
    wd_write(WD_DEST, target);
    wd_write(WD_SOURCE, 0);
    wd_write(WD_COMMAND, CMD_SELECT_ATN);
    s = wd_wait(5000);
    if (s != STATUS_DONE) {
        return -1;
    }
    return wd_read(WD_LUN);
}

/* Read the boot block: sectors 1 to 15.  0 if all went well */
int scsi_boot_read(int target, int lun, u32 phys, int len)
{
    static const u8 ready[6];
    const u8 read[6] = { 0x08, lun << 5, 0, 1, len / 512, 0 };
    int s = -1;

    scsi_reset();
    for (int i = 0; i < 4; i++) {
        s = scsi_command(target, lun, ready, 0, 0);
        if (s <= 0) {
            break;
        }
    }
    if (!s) {
        s = scsi_command(target, lun, read, phys, len);
    }
    scsi_reset();
    return s;
}

/* ---- diskettes ---- */

#define FD_DOR          0x3f2
#define FD_STATUS       0x3f4
#define FD_DATA         0x3f5
#define FD_RATE         0x3f7
#define FD_DMA          2

static int fd_wait(int bits, int ms)
{
    int end = nmiclock + ms;

    while ((inb(FD_STATUS) & 0xc0) != bits) {
        if (nmiclock - end > 0) {
            return -1;
        }
    }
    return 0;
}

static int fd_command(const u8 *cmd, int n, u8 *res, int nres)
{
    while (n--) {
        if (fd_wait(0x80, 500)) {
            return -1;
        }
        outb(FD_DATA, *cmd++);
    }
    while (nres--) {
        if (fd_wait(0xc0, 3000)) {
            return -1;
        }
        *res++ = inb(FD_DATA);
    }
    return 0;
}

/* The boot block starts at the second sector of the first track */
int floppy_boot_read(int unit, u32 phys, int len)
{
    static const u8 sense[] = { 0x08 }, specify[] = { 0x03, 0xdf, 0x02 };
    const u8 recal[] = { 0x07, unit };
    const u8 read[] = { 0xe6, unit, 0, 0, 2, 2, 1 + len / 512, 0x1b, 0xff };
    u8 r[7];
    int ok = -1;

    outb(FD_DOR, 0);
    delay(10);
    outb(FD_DOR, 0x0c | unit | 0x10 << unit);
    outb(FD_RATE, 0);                           /* 500 kbit/s */
    delay(20);
    for (int i = 0; i < 4; i++) {               /* one for each drive */
        fd_command(sense, 1, r, 2);
    }
    if (!fd_command(specify, 3, r, 0) && !fd_command(recal, 2, r, 0)) {
        for (int i = 0; i < 200; i++) {
            delay(10);
            if (!fd_command(sense, 1, r, 1) && r[0] != 0x80) {
                fd_wait(0xc0, 100);
                inb(FD_DATA);
                if (r[0] & 0x20) {
                    break;
                }
            }
        }
        dma_read(FD_DMA, phys, len);
        ok = fd_command(read, 9, r, 7);
        if (!ok && r[0] & 0xc0) {
            ok = -1;
        }
    }
    outb(FD_DOR, 0x0c);                         /* the motor off */
    return ok;
}
