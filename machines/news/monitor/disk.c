/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NWS-4000 monitor: disks and CD-ROMs on the two SCSI buses, each a SPIFI3
 * with a DMAC3.
 *
 * scsi(bus,unit,partition)path: the unit is ten times the ID and the LUN.
 * What is not given is 0. With two numbers they are the bus and the unit.
 */

#include "monitor.h"

#define SPIFI(bus, n)   REG(0x1e280000 + (bus) * 0x100000 + (n) * 4)
#define DMAC(bus, n)    REG(0x1e200000 + (bus) * 0x100000 + (n) * 4)
#define PASTEL_MAP      REG(0x160000a4)

/* SPIFI3 */
#define CMLEN           1
#define CNT_HI          3
#define CNT_MID         4
#define CNT_LOW         5
#define INTR            9
#define INTR_ASK        0x01
#define INTR_TIMEOUT    0x08
#define INTR_COMPLETE   0x80
#define INTMASK         10
#define CONFIG          16
#define AUTO_STAT       19
#define SELECT          21
#define PR_CMD          22
#define PR_PAD          4
#define AUX_CTRL        23
#define AUX_CHIP_RESET  0x40
#define AUTO_DATA       24
#define IDENTIFY        27
#define CMD_BUFFER(id)  (0x80 + (id) * 16)
#define OUR_ID          7

/* DMAC3 */
#define CSTAT           0
#define CS_ON           0x01
#define CS_TO_MEMORY    0x02
#define CS_RESET        0x04
#define COUNT           2
#define ADDRESS         3

#define LABEL_OFFSET    64
#define LABEL_MAGIC     0x82564557
#define LABEL_PARTS     (148 / 4)

#define TYPE_DISK       0
#define TYPE_CD         5

static struct file {
    uint8_t used, bus, id, lun;
    uint32_t start;             /* in blocks of 512 bytes */
    uint32_t pos;               /* in bytes */
    uint32_t block;             /* size of the drive's blocks */
} files[8];

static uint8_t sector[2048];

/* One command that reads n bytes into the buffer "bounce", or none */
static int scsi(int bus, int id, int lun, const uint8_t *cdb, int len, int n)
{
    int i, intr;

    DMAC(bus, CSTAT) = CS_RESET;
    if (n) {
        DMAC(bus, COUNT) = n;
        DMAC(bus, ADDRESS) = 0;
        DMAC(bus, CSTAT) = CS_ON | CS_TO_MEMORY;
    }
    for (i = 0; i < len; i++) {
        SPIFI(bus, CMD_BUFFER(OUR_ID) + i) = cdb[i];
    }
    SPIFI(bus, INTR) = 0;
    SPIFI(bus, IDENTIFY) = 0xc0 | lun;
    SPIFI(bus, CNT_HI) = n >> 16;
    SPIFI(bus, CNT_MID) = n >> 8 & 0xff;
    SPIFI(bus, CNT_LOW) = n & 0xff;
    SPIFI(bus, AUTO_STAT) = 1 << id;
    SPIFI(bus, AUTO_DATA) = n ? 0xc0 | id : 0;
    SPIFI(bus, CMLEN) = 0x80 | len;
    SPIFI(bus, SELECT) = id << 4 | 8;

    for (;;) {
        intr = SPIFI(bus, INTR);
        SPIFI(bus, INTR) = ~intr & 0xff;
        if (intr & INTR_TIMEOUT) {
            return -1;
        }
        if (intr & INTR_COMPLETE) {
            break;
        }
        if (intr & INTR_ASK) {
            SPIFI(bus, PR_CMD) = PR_PAD;        /* more than we want */
        }
    }
    DMAC(bus, CSTAT) = 0;
    return SPIFI(bus, CMD_BUFFER(id) + 15);
}

/* A new drive says once that it was reset: try again */
static int scsi_retry(int bus, int id, int lun, const uint8_t *cdb, int len,
                      int n)
{
    static const uint8_t sense[6] = { 0x03, 0, 0, 0, 18, 0 };
    int i, status = -1;

    for (i = 0; i < 4; i++) {
        status = scsi(bus, id, lun, cdb, len, n);
        if (status <= 0) {
            break;
        }
        scsi(bus, id, lun, sense, sizeof(sense), 18);
    }
    return status;
}

static uint32_t word(const uint8_t *p)
{
    return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static int read_blocks(struct file *f, uint32_t block, int count)
{
    uint8_t cdb[10] = { 0x28 };

    cdb[1] = f->lun << 5;
    cdb[2] = block >> 24;
    cdb[3] = block >> 16;
    cdb[4] = block >> 8;
    cdb[5] = block;
    cdb[7] = count >> 8;
    cdb[8] = count;
    return scsi_retry(f->bus, f->id, f->lun, cdb, sizeof(cdb),
                      count * f->block);
}

/* The type of a drive, -1 if there is none; its name goes to "bounce" */
static int inquiry(int bus, int id, int lun)
{
    uint8_t cdb[6] = { 0x12, lun << 5, 0, 0, 36, 0 };

    memset(bounce, 0, 37);
    return scsi_retry(bus, id, lun, cdb, sizeof(cdb), 36) ? -1
                                                          : bounce[0] & 0x1f;
}

void disk_list(void)
{
    int bus, id, type;

    for (bus = 0; bus < 2; bus++) {
        for (id = 0; id < OUR_ID; id++) {
            type = inquiry(bus, id, 0);
            if (type >= 0) {
                print("scsi(%d,%d): %s%s\n", bus, id * 10, bounce + 8,
                      type == TYPE_CD ? " (CD-ROM)" :
                      type == TYPE_DISK ? "" : " (not a disk)");
            }
        }
    }
}

void disk_init(void)
{
    uint32_t *map = (uint32_t *)dma_map;
    int i;

    for (i = 0; i < BOUNCE_SIZE / MAP_PAGE; i++) {
        map[i] = (PHYS(bounce) + i * MAP_PAGE) >> 12 << 6 | 2;
    }
    PASTEL_MAP = PHYS(dma_map);
    for (i = 0; i < 2; i++) {
        SPIFI(i, AUX_CTRL) = AUX_CHIP_RESET;
        SPIFI(i, AUX_CTRL) = 0;
        SPIFI(i, CONFIG) = OUR_ID;
        SPIFI(i, INTMASK) = 0xff;
    }
    memset(files, 0, sizeof(files));
}

int disk_open(const char *name)
{
    uint8_t cdb[10] = { 0x25 };
    int arg[3] = { 0, 0, 0 }, fd, i;
    struct file *f;
    int type;

    if (str_ncmp(name, "scsi(", 5)) {
        return -ENXIO_;
    }
    name += 5;
    for (i = 0; i < 3; i++) {
        arg[i] = number(name, &name, 10);
        if (*name != ',') {
            break;
        }
        name++;
    }
    if (*name != ')' || arg[0] > 1 || arg[1] / 10 > 7 || arg[1] % 10 > 7) {
        return -ENXIO_;
    }

    for (fd = 4; fd < 8 && files[fd].used; fd++) {
    }
    if (fd == 8) {
        return -ENXIO_;
    }
    f = &files[fd];
    f->bus = arg[0];
    f->id = arg[1] / 10;
    f->lun = arg[1] % 10;
    f->start = f->pos = 0;
    type = inquiry(f->bus, f->id, f->lun);
    if (type != TYPE_DISK && type != TYPE_CD) {
        return -ENXIO_;
    }
    cdb[1] = f->lun << 5;
    if (scsi_retry(f->bus, f->id, f->lun, cdb, sizeof(cdb), 8)) {
        return -EIO_;
    }
    f->block = word(bounce + 4);
    if (!f->block || f->block > sizeof(sector)) {
        return -EIO_;
    }
    f->used = 1;
    if (arg[2]) {
        const uint32_t *label = (uint32_t *)(sector + LABEL_OFFSET);

        if (disk_read(fd, sector, 512) != 512 || label[0] != LABEL_MAGIC ||
            arg[2] > 7) {
            f->used = 0;
            return -ENXIO_;
        }
        f->start = label[LABEL_PARTS + arg[2] * 4 + 1];
        f->pos = 0;
    }
    return fd;
}

static struct file *file(int fd)
{
    return fd >= 4 && fd < 8 && files[fd].used ? &files[fd] : NULL;
}

int disk_close(int fd)
{
    struct file *f = file(fd);

    if (!f) {
        return -EBADF_;
    }
    f->used = 0;
    return 0;
}

int disk_read(int fd, void *to, int n)
{
    struct file *f = file(fd);
    int done = 0;

    if (!f) {
        return -EBADF_;
    }
    while (done < n) {
        /* no 64-bit division: the first part in blocks, then the rest */
        uint32_t per = f->block / 512;
        uint32_t sect = f->start + f->pos / 512;
        uint32_t skip = sect % per * 512 + f->pos % 512;
        int len = n - done, count;

        if (len > (int)(BOUNCE_SIZE - skip)) {
            len = BOUNCE_SIZE - skip;
        }
        count = (skip + len + f->block - 1) / f->block;
        if (read_blocks(f, sect / per, count)) {
            return done ? done : -EIO_;
        }
        memcpy((char *)to + done, bounce + skip, len);
        f->pos += len;
        done += len;
    }
    return done;
}

int disk_seek(int fd, int offset, int whence)
{
    struct file *f = file(fd);

    if (!f || whence > 1) {
        return -EBADF_;
    }
    f->pos = whence ? f->pos + offset : (uint32_t)offset;
    return f->pos;
}
