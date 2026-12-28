/*
 * Atari TT: a host folder as a GEMDOS drive
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After Hatari's gemdos.c (GPLv2+). As in Hatari, the drive sits at the
 * end of the GEMDOS chain, just in front of TOS: at the first trap #1 that
 * would go straight into the ROM, the GEMDOS vector is pointed at a small
 * stub in the unused half of the ROM window, so programs that hook GEMDOS
 * later (HDDRIVER, Geneva) see every call first. The stub's ILLEGAL
 * instructions come to atari_hostfs_exception(): calls for the drive are
 * done on the host, the others go on to TOS.
 *
 * Pexec of a program on the drive: the stub asks TOS for a basepage
 * (Pexec 7, through the whole chain), the program is loaded and relocated
 * into it here, then TOS runs it (Pexec 6 in place of the caller's 0).
 *
 * Names: a host name shows as an upper case 8.3 name, with '_' for the
 * characters FAT does not take and the rest cut off. A name from TOS
 * matches a host file by its own name or by its 8.3 name, in any case.
 * Dot files are hidden. The current folder is one for all programs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/ctype.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/core/cpu.h"
#include "hw/m68k/atari.h"
#include <glib/gstdio.h>
#include <dirent.h>
#include <utime.h>
#ifndef _WIN32
#include <sys/statvfs.h>
#endif

#define HFS_HANDLE0     64      /* our handles: not TOS ones, below 256 */
#define HFS_HANDLES     64
#define HFS_SEARCHES    256     /* Fsfirst searches in flight (DTAs) */
#define HFS_DTA_MAGIC   0x4c454d55
#define HFS_DEPTH       32      /* folders deep */
#define HFS_CHUNK       65536

/* GEMDOS */
#define G_OK            0
#define G_ERROR           (-1)
#define G_EINVFN          (-32)
#define G_EFILNF          (-33)
#define G_EPTHNF          (-34)
#define G_ENHNDL          (-35)
#define G_EACCDN          (-36)
#define G_EIHNDL          (-37)
#define G_ENSMEM          (-39)
#define G_ENSAME          (-48)
#define G_ENMFIL          (-49)
#define G_ERANGE          (-64)
#define G_EINTRN          (-65)
#define G_EPLFMT          (-66)

#define FA_RDONLY       0x01
#define FA_HIDDEN       0x02
#define FA_SYSTEM       0x04
#define FA_LABEL        0x08
#define FA_DIR          0x10
#define FA_ARCH         0x20

#define BP_HITPA        0x04
#define BP_DTA          0x20
#define BP_PARENT       0x24
#define BP_DEFDRV       0x37

#define CCR_V           0x02
#define CCR_Z           0x04

/*
 * The stub. Offsets: 0x00 OP_GEMDOS, 0x18 OP_PEXEC, 0x30 the old vector.
 *
 *  00 new_gemdos: illegal          ; V: Pexec, Z: done, else to TOS
 *  02          bvs.s   pexec
 *  04          bne.s   go_old
 *  06 do_rte:  rte
 *  08 go_old:  move.l  old(pc),-(sp)
 *  0c          rts
 *  0e pexec:   trap    #1          ; Pexec 7, pushed by us
 *  10          lea     16(sp),sp
 *  14          tst.l   d0
 *  16          bmi.s   do_rte
 *  18          illegal             ; V: run it (Pexec 6), Z: done
 *  1a          bvs.s   go_old
 *  1c          beq.s   do_rte
 *  1e          move.l  d0,-(sp)    ; error: free the basepage in a0
 *  20          move.l  a0,-(sp)
 *  22          move.w  #$49,-(sp)  ; Mfree
 *  26          trap    #1
 *  28          addq.l  #6,sp
 *  2a          move.l  (sp)+,d0
 *  2c          rte
 *  2e          nop
 *  30 old:     dc.l    0
 */
static const uint16_t hfs_stub[] = {
    0x4afc, 0x690a, 0x6602, 0x4e73, 0x2f3a, 0x0026, 0x4e75, 0x4e41,
    0x4fef, 0x0010, 0x4a80, 0x6bee, 0x4afc, 0x69ec, 0x67e8, 0x2f00,
    0x2f08, 0x3f3c, 0x0049, 0x4e41, 0x5c8f, 0x201f, 0x4e73, 0x4e71,
    0x0000, 0x0000,
};
#define STUB_GEMDOS     0x00
#define STUB_PEXEC      0x18
#define STUB_OLD        0x30

typedef struct HfsFile {
    int fd;                     /* -1: free */
    bool ro;
    uint32_t bp;                /* the basepage that opened it */
    char *path;
} HfsFile;

typedef struct HfsEntry {
    char name[14];
    uint8_t attr;
    uint16_t time, date;
    uint32_t size;
} HfsEntry;

typedef struct HfsSearch {
    uint32_t dta;               /* 0: free */
    HfsEntry *e;
    int n, pos;
} HfsSearch;

struct AtariHostFS {
    CPUState *cs;
    char *root;
    int drive;                  /* 2 = C: */
    uint8_t *stub;              /* the stub, in the ROM's RAM */
    uint32_t stub_addr;

    bool on;                    /* the vector went to the stub */
    uint32_t act_pd;            /* where TOS keeps the current basepage */
    uint16_t tos;

    char cwd[HFS_DEPTH][13];    /* the current folder, as TOS names */
    int ncwd;

    HfsFile f[HFS_HANDLES];
    struct {
        int own;                /* index into f, -1: not forced */
        uint32_t bp;
    } forced[6];
    HfsSearch s[HFS_SEARCHES];
    int next_search;

    uint32_t pexec_params;      /* the caller's Pexec, while TOS makes */
    int pexec_mode;             /* the basepage */
    char *pexec_path;
};

/* guest memory, through the MMU as the CPU sees it in supervisor mode */

static bool rd(AtariHostFS *h, uint32_t a, void *buf, int len)
{
    return cpu_memory_rw_debug(h->cs, a, buf, len, false) == 0;
}

static bool wr(AtariHostFS *h, uint32_t a, const void *buf, int len)
{
    return cpu_memory_rw_debug(h->cs, a, (void *)buf, len, true) == 0;
}

static uint32_t rdl(AtariHostFS *h, uint32_t a)
{
    uint8_t b[4] = { 0 };

    rd(h, a, b, 4);
    return ldl_be_p(b);
}

static uint16_t rdw(AtariHostFS *h, uint32_t a)
{
    uint8_t b[2] = { 0 };

    rd(h, a, b, 2);
    return lduw_be_p(b);
}

static uint8_t rdb(AtariHostFS *h, uint32_t a)
{
    uint8_t b = 0;

    rd(h, a, &b, 1);
    return b;
}

static void wrl(AtariHostFS *h, uint32_t a, uint32_t v)
{
    uint8_t b[4];

    stl_be_p(b, v);
    wr(h, a, b, 4);
}

static void wrw(AtariHostFS *h, uint32_t a, uint16_t v)
{
    uint8_t b[2];

    stw_be_p(b, v);
    wr(h, a, b, 2);
}

/* a C string from the guest, at most @size - 1 bytes; false if unreadable */
static bool rdstr(AtariHostFS *h, uint32_t a, char *buf, int size)
{
    for (int i = 0; i < size - 1; i++) {
        uint8_t c;

        if (!rd(h, a + i, &c, 1)) {
            return false;
        }
        buf[i] = c;
        if (!c) {
            return true;
        }
    }
    buf[size - 1] = 0;
    return true;
}

static uint32_t cur_bp(AtariHostFS *h)
{
    return rdl(h, h->act_pd);
}

/* names */

static bool fat_char(int c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           strchr("!#$%&'()-@^_`{}~", c);
}

/* the 8.3 name TOS sees for host name @src */
static void atari_name(const char *src, char *dst)
{
    const char *dot = strrchr(src, '.');
    const char *end = dot ? dot : src + strlen(src);
    int n = 0;

    for (const char *p = src; p < end && n < 8; p++) {
        int c = qemu_toupper((unsigned char)*p);

        if ((unsigned char)*p >= 0x80) {
            if (((unsigned char)*p & 0xc0) == 0x80) {
                continue;       /* one '_' for a UTF-8 character */
            }
            c = '_';
        }
        dst[n++] = fat_char(c) ? c : '_';
    }
    if (dot && dot[1]) {
        int e = 0;

        dst[n++] = '.';
        for (const char *p = dot + 1; *p && e < 3; p++) {
            int c = qemu_toupper((unsigned char)*p);

            if ((unsigned char)*p >= 0x80) {
                if (((unsigned char)*p & 0xc0) == 0x80) {
                    continue;
                }
                c = '_';
            }
            dst[n++] = fat_char(c) ? c : '_';
            e++;
        }
    }
    dst[n] = 0;
}

/* a name from TOS cut to 8.3, as TOS does, in upper case */
static void clip83(const char *src, char *dst)
{
    const char *dot = strchr(src, '.');
    int n = 0;

    if (!strcmp(src, ".") || !strcmp(src, "..")) {
        strcpy(dst, src);
        return;
    }
    for (const char *p = src; *p && p != dot && n < 8; p++) {
        dst[n++] = qemu_toupper((unsigned char)*p);
    }
    if (dot) {
        int e = 0;

        dst[n++] = '.';
        for (const char *p = dot + 1; *p && e < 3; p++, e++) {
            dst[n++] = qemu_toupper((unsigned char)*p);
        }
    }
    dst[n] = 0;
}

/* the 11 characters of a FAT entry; '*' fills with '?' */
static void fcb(const char *name, char *out)
{
    const char *p = name;
    int i;

    memset(out, ' ', 11);
    if (!strcmp(name, ".") || !strcmp(name, "..")) {
        memcpy(out, name, strlen(name));
        return;
    }
    for (i = 0; *p && *p != '.' && i < 8; p++) {
        if (*p == '*') {
            while (i < 8) {
                out[i++] = '?';
            }
            break;
        }
        out[i++] = qemu_toupper((unsigned char)*p);
    }
    p = strchr(name, '.');
    if (!p) {
        return;
    }
    p++;
    for (i = 8; *p && i < 11; p++) {
        if (*p == '*') {
            while (i < 11) {
                out[i++] = '?';
            }
            break;
        }
        out[i++] = qemu_toupper((unsigned char)*p);
    }
}

static bool fcb_match(const char *pat, const char *name)
{
    char p[11], n[11];

    fcb(pat, p);
    fcb(name, n);
    for (int i = 0; i < 11; i++) {
        if (p[i] != '?' && p[i] != n[i]) {
            return false;
        }
    }
    return true;
}

/*
 * The host entry of folder @dir for TOS name @name: its own name in any
 * case first, else the first whose 8.3 name is @name. NULL if none.
 */
static char *host_entry(const char *dir, const char *name)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char *by83 = NULL;
    char a[14];

    if (!d) {
        return NULL;
    }
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        if (!g_ascii_strcasecmp(e->d_name, name)) {
            g_free(by83);
            by83 = g_strdup(e->d_name);
            break;
        }
        if (!by83) {
            atari_name(e->d_name, a);
            if (!g_ascii_strcasecmp(a, name)) {
                by83 = g_strdup(e->d_name);
            }
        }
    }
    closedir(d);
    return by83;
}

typedef struct HfsPath {
    char comp[HFS_DEPTH][13];   /* TOS names, from the drive's root */
    int n;
    char *host;                 /* the host path */
    int missing;                /* the first part not there, or -1 */
} HfsPath;

/* the drive a GEMDOS name is on: -1 for a device such as CON: */
static int name_drive(AtariHostFS *h, const char *name)
{
    if (name[0] && name[1] == ':') {
        int c = qemu_toupper((unsigned char)name[0]);

        return c >= 'A' && c <= 'Z' ? c - 'A' : -1;
    }
    if (strlen(name) == 4 && name[3] == ':') {
        return -1;
    }
    return rdb(h, cur_bp(h) + BP_DEFDRV);
}

/* @name, on our drive, to a host path; false if it is too deep or bad */
static bool resolve(AtariHostFS *h, const char *name, HfsPath *p)
{
    GString *host;
    const char *s = name;

    memset(p, 0, sizeof(*p));
    p->missing = -1;
    if (s[0] && s[1] == ':') {
        s += 2;
    }
    if (*s != '\\' && *s != '/') {
        memcpy(p->comp, h->cwd, sizeof(h->cwd));
        p->n = h->ncwd;
    }
    while (*s) {
        char part[256];
        int len = 0;

        while (*s == '\\' || *s == '/') {
            s++;
        }
        while (*s && *s != '\\' && *s != '/') {
            if (len < sizeof(part) - 1) {
                part[len++] = *s;
            }
            s++;
        }
        part[len] = 0;
        if (!len || !strcmp(part, ".")) {
            continue;
        }
        if (!strcmp(part, "..")) {
            if (p->n) {
                p->n--;
            }
            continue;
        }
        if (p->n == HFS_DEPTH) {
            return false;
        }
        clip83(part, p->comp[p->n++]);
    }

    host = g_string_new(h->root);
    for (int i = 0; i < p->n; i++) {
        char *e = p->missing < 0 ? host_entry(host->str, p->comp[i]) : NULL;

        g_string_append_c(host, '/');
        if (e) {
            g_string_append(host, e);
            g_free(e);
        } else {
            if (p->missing < 0) {
                p->missing = i;
            }
            g_string_append(host, p->comp[i]);
        }
    }
    p->host = g_string_free(host, false);
    return true;
}

static int errno2gemdos(int err, bool path)
{
    switch (err) {
    case ENOENT:
        return path ? G_EPTHNF : G_EFILNF;
    case ENOTDIR:
        return G_EPTHNF;
    case EACCES:
    case EPERM:
    case EROFS:
    case EEXIST:
    case ENOTEMPTY:
    case EISDIR:
    case EBUSY:
        return G_EACCDN;
    case EMFILE:
    case ENFILE:
        return G_ENHNDL;
    case ENOMEM:
        return G_ENSMEM;
    default:
        return G_ERROR;
    }
}

static void dos_time(time_t t, uint16_t *tm, uint16_t *dt)
{
    struct tm lt;

    localtime_r(&t, &lt);
    if (lt.tm_year < 80) {
        lt.tm_year = 80;
        lt.tm_mon = 0;
        lt.tm_mday = 1;
        lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
    }
    *tm = (lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec / 2);
    *dt = ((lt.tm_year - 80) << 9) | ((lt.tm_mon + 1) << 5) | lt.tm_mday;
}

static time_t unix_time(uint16_t tm, uint16_t dt)
{
    struct tm lt = {
        .tm_sec = (tm & 31) * 2,
        .tm_min = (tm >> 5) & 63,
        .tm_hour = tm >> 11,
        .tm_mday = dt & 31,
        .tm_mon = ((dt >> 5) & 15) - 1,
        .tm_year = (dt >> 9) + 80,
        .tm_isdst = -1,
    };

    return mktime(&lt);
}

static uint8_t host_attr(const struct stat *st)
{
    uint8_t a = S_ISDIR(st->st_mode) ? FA_DIR : 0;

    if (!(st->st_mode & S_IWUSR)) {
        a |= FA_RDONLY;
    }
    return a;
}

/* handles */

static void close_file(AtariHostFS *h, int i)
{
    if (h->f[i].fd >= 0) {
        close(h->f[i].fd);
        h->f[i].fd = -1;
    }
    g_free(h->f[i].path);
    h->f[i].path = NULL;
    for (int s = 0; s < 6; s++) {
        if (h->forced[s].own == i) {
            h->forced[s].own = -1;
        }
    }
}

static bool bp_is_or_parent(AtariHostFS *h, uint32_t bp)
{
    uint32_t p = cur_bp(h);

    for (int i = 0; i < 12 && p; i++) {
        if (p == bp) {
            return true;
        }
        p = rdl(h, p + BP_PARENT);
    }
    return false;
}

/* our index for GEMDOS handle @hd, or -1 if TOS's */
static int our_file(AtariHostFS *h, int hd)
{
    if (hd >= 0 && hd < 6) {
        int own = h->forced[hd].own;

        if (own >= 0 && h->f[own].fd >= 0 &&
            bp_is_or_parent(h, h->forced[hd].bp)) {
            return own;
        }
        return -1;
    }
    hd -= HFS_HANDLE0;
    if (hd >= 0 && hd < HFS_HANDLES && h->f[hd].fd >= 0) {
        return hd;
    }
    return -1;
}

static int new_file(AtariHostFS *h, int fd, bool ro, const char *path)
{
    for (int i = 0; i < HFS_HANDLES; i++) {
        if (h->f[i].fd < 0) {
            h->f[i].fd = fd;
            h->f[i].ro = ro;
            h->f[i].bp = cur_bp(h);
            h->f[i].path = g_strdup(path);
            return HFS_HANDLE0 + i;
        }
    }
    close(fd);
    return G_ENHNDL;
}

static void end_process(AtariHostFS *h)
{
    uint32_t bp = cur_bp(h);

    for (int i = 0; i < HFS_HANDLES; i++) {
        if (h->f[i].fd >= 0 && h->f[i].bp == bp) {
            close_file(h, i);
        }
    }
    for (int s = 0; s < 6; s++) {
        if (h->forced[s].own >= 0 && h->forced[s].bp == bp) {
            h->forced[s].own = -1;
        }
    }
}

/* the calls; each gives the GEMDOS result, @params past the call number */

static int32_t do_fopen(AtariHostFS *h, const HfsPath *p, int mode)
{
    bool ro = (mode & 3) == 0;
    int fd = -1;

    if (p->missing >= 0) {
        return p->missing < p->n - 1 ? G_EPTHNF : G_EFILNF;
    }
    if (!ro) {
        fd = open(p->host, O_RDWR | O_BINARY);
    }
    if (fd < 0) {
        /* TOS lets a read-only file open for writing fail only on write */
        fd = open(p->host, O_RDONLY | O_BINARY);
        ro = true;
    }
    if (fd < 0) {
        return errno2gemdos(errno, false);
    }
    {
        struct stat st;

        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            close(fd);
            return G_EFILNF;
        }
    }
    return new_file(h, fd, ro, p->host);
}

static int32_t do_fcreate(AtariHostFS *h, const HfsPath *p, int attr)
{
    int fd;

    if (attr & FA_LABEL) {
        return G_EACCDN;
    }
    if (p->missing >= 0 && p->missing < p->n - 1) {
        return G_EPTHNF;
    }
    if (!p->n) {
        return G_EACCDN;
    }
    fd = open(p->host, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0) {
        return errno2gemdos(errno, false);
    }
    if (attr & FA_RDONLY) {
        g_chmod(p->host, 0444);
    }
    return new_file(h, fd, false, p->host);
}

static int32_t do_fread(AtariHostFS *h, int i, uint32_t count, uint32_t buf)
{
    g_autofree uint8_t *tmp = g_malloc(HFS_CHUNK);
    uint32_t done = 0;

    while (done < count) {
        ssize_t n = read(h->f[i].fd, tmp, MIN(count - done, HFS_CHUNK));

        if (n < 0) {
            return done ? done : errno2gemdos(errno, false);
        }
        if (!n) {
            break;
        }
        if (!wr(h, buf + done, tmp, n)) {
            return done ? done : G_EINTRN;
        }
        done += n;
    }
    return done;
}

static int32_t do_fwrite(AtariHostFS *h, int i, uint32_t count, uint32_t buf)
{
    g_autofree uint8_t *tmp = g_malloc(HFS_CHUNK);
    uint32_t done = 0;

    if (h->f[i].ro) {
        return G_EACCDN;
    }
    while (done < count) {
        uint32_t len = MIN(count - done, HFS_CHUNK);
        ssize_t n;

        if (!rd(h, buf + done, tmp, len)) {
            return done ? done : G_EINTRN;
        }
        n = write(h->f[i].fd, tmp, len);
        if (n < 0) {
            return done ? done : errno2gemdos(errno, false);
        }
        done += n;
        if (n < len) {
            break;
        }
    }
    return done;
}

static int32_t do_fseek(AtariHostFS *h, int i, int32_t off, int mode)
{
    int fd = h->f[i].fd;
    off_t cur = lseek(fd, 0, SEEK_CUR);
    off_t end = lseek(fd, 0, SEEK_END);
    off_t to;

    switch (mode) {
    case 0:
        to = off;
        break;
    case 1:
        to = cur + off;
        break;
    case 2:
        to = end + off;
        break;
    default:
        lseek(fd, cur, SEEK_SET);
        return G_EINVFN;
    }
    if (to < 0 || to > end) {
        lseek(fd, cur, SEEK_SET);
        return G_ERANGE;
    }
    return lseek(fd, to, SEEK_SET);
}

static int32_t do_fdatime(AtariHostFS *h, int i, uint32_t ptr, int set)
{
    struct stat st;
    uint16_t tm, dt;

    if (set) {
        struct utimbuf ut;

        tm = rdw(h, ptr);
        dt = rdw(h, ptr + 2);
        ut.actime = ut.modtime = unix_time(tm, dt);
        return g_utime(h->f[i].path, &ut) ? errno2gemdos(errno, false) : G_OK;
    }
    if (fstat(h->f[i].fd, &st)) {
        return errno2gemdos(errno, false);
    }
    dos_time(st.st_mtime, &tm, &dt);
    wrw(h, ptr, tm);
    wrw(h, ptr + 2, dt);
    return G_OK;
}

static int32_t do_fattrib(AtariHostFS *h, const HfsPath *p, int set, int attr)
{
    struct stat st;

    if (p->missing >= 0) {
        return p->missing < p->n - 1 ? G_EPTHNF : G_EFILNF;
    }
    if (stat(p->host, &st)) {
        return errno2gemdos(errno, false);
    }
    if (set && !S_ISDIR(st.st_mode)) {
        mode_t m = attr & FA_RDONLY ? st.st_mode & ~0222
                                    : st.st_mode | S_IWUSR;

        if (g_chmod(p->host, m & 07777)) {
            return errno2gemdos(errno, false);
        }
        st.st_mode = m;
    }
    return host_attr(&st);
}

static int32_t do_fdelete(AtariHostFS *h, const HfsPath *p)
{
    struct stat st;

    if (p->missing >= 0) {
        return p->missing < p->n - 1 ? G_EPTHNF : G_EFILNF;
    }
    if (stat(p->host, &st) == 0 && S_ISDIR(st.st_mode)) {
        return G_EFILNF;
    }
    return g_unlink(p->host) ? errno2gemdos(errno, false) : G_OK;
}

static int32_t do_frename(AtariHostFS *h, const HfsPath *o, const HfsPath *n)
{
    if (o->missing >= 0) {
        return o->missing < o->n - 1 ? G_EPTHNF : G_EFILNF;
    }
    if (n->missing >= 0 && n->missing < n->n - 1) {
        return G_EPTHNF;
    }
    if (n->missing < 0 || !n->n) {
        return G_EACCDN;      /* TOS does not rename over a file */
    }
    return g_rename(o->host, n->host) ? errno2gemdos(errno, false) : G_OK;
}

static int32_t do_dcreate(AtariHostFS *h, const HfsPath *p)
{
    if (!p->n || p->missing < 0) {
        return G_EACCDN;
    }
    if (p->missing < p->n - 1) {
        return G_EPTHNF;
    }
    return g_mkdir(p->host, 0777) ? errno2gemdos(errno, true) : G_OK;
}

static int32_t do_ddelete(AtariHostFS *h, const HfsPath *p)
{
    if (p->missing >= 0) {
        return G_EPTHNF;
    }
    if (!p->n) {
        return G_EACCDN;
    }
    if (g_rmdir(p->host)) {
        return errno2gemdos(errno, true);
    }
    /* the current folder may have gone with it */
    if (h->ncwd >= p->n &&
        !memcmp(h->cwd, p->comp, p->n * sizeof(h->cwd[0]))) {
        h->ncwd = p->n - 1;
    }
    return G_OK;
}

static int32_t do_dsetpath(AtariHostFS *h, const HfsPath *p)
{
    struct stat st;

    if (p->missing >= 0 || stat(p->host, &st) || !S_ISDIR(st.st_mode)) {
        return G_EPTHNF;
    }
    memcpy(h->cwd, p->comp, sizeof(h->cwd));
    h->ncwd = p->n;
    return G_OK;
}

static int32_t do_dgetpath(AtariHostFS *h, uint32_t buf)
{
    GString *s = g_string_new("");

    for (int i = 0; i < h->ncwd; i++) {
        g_string_append_c(s, '\\');
        g_string_append(s, h->cwd[i]);
    }
    wr(h, buf, s->str, s->len + 1);
    g_string_free(s, true);
    return G_OK;
}

static int32_t do_dfree(AtariHostFS *h, uint32_t buf)
{
    /* clusters of 1 KB; TOS 1.06 to 3 take up to 512 MB */
    uint64_t max = h->tos >= 0x400 ? 1024 * 1024 :
                   h->tos >= 0x106 ? 512 * 1024 : 256 * 1024;
    uint64_t total = 32 * 1024, avail = 16 * 1024;
#ifndef _WIN32
    struct statvfs v;

    if (statvfs(h->root, &v) == 0) {
        uint64_t bs = v.f_frsize ? v.f_frsize : v.f_bsize;

        total = (uint64_t)v.f_blocks * bs / 1024;
        avail = (uint64_t)v.f_bavail * bs / 1024;
    }
#endif
    total = MIN(total, max);
    avail = MIN(avail, total);
    if (!total) {
        total = max;
    }
    wrl(h, buf, avail);
    wrl(h, buf + 4, total);
    wrl(h, buf + 8, 512);
    wrl(h, buf + 12, 2);
    return G_OK;
}

/* Fsfirst and Fsnext: the DTA's reserved bytes hold our index and magic */

static void free_search(HfsSearch *s)
{
    g_free(s->e);
    memset(s, 0, sizeof(*s));
}

static int entry_cmp(const void *a, const void *b)
{
    return strcmp(((const HfsEntry *)a)->name, ((const HfsEntry *)b)->name);
}

static int32_t fill_dta(AtariHostFS *h, uint32_t dta, HfsSearch *s)
{
    uint8_t b[44 - 21];
    HfsEntry *e;

    if (s->pos >= s->n) {
        free_search(s);
        return G_ENMFIL;
    }
    e = &s->e[s->pos++];
    memset(b, 0, sizeof(b));
    b[0] = e->attr;
    stw_be_p(b + 1, e->time);
    stw_be_p(b + 3, e->date);
    stl_be_p(b + 5, e->size);
    memcpy(b + 9, e->name, strlen(e->name));
    wr(h, dta + 21, b, sizeof(b));
    return G_OK;
}

static int32_t do_fsfirst(AtariHostFS *h, const HfsPath *p, int attr)
{
    uint32_t dta = rdl(h, cur_bp(h) + BP_DTA);
    const char *pat = p->n ? p->comp[p->n - 1] : "";
    g_autofree char *dir = NULL;
    HfsSearch *s;
    uint8_t magic[6];
    int idx = -1;
    DIR *d;
    struct dirent *de;
    int cap = 0;

    if (p->missing >= 0 && p->missing < p->n - 1) {
        return G_EPTHNF;
    }
    if (!p->n && attr != FA_LABEL) {
        return G_EFILNF;
    }
    dir = p->n ? g_path_get_dirname(p->host) : g_strdup(p->host);

    /* the same DTA again: the same slot */
    if (rd(h, dta, magic, 6) && ldl_be_p(magic + 2) == HFS_DTA_MAGIC) {
        int i = lduw_be_p(magic);

        if (i < HFS_SEARCHES && h->s[i].dta == dta) {
            idx = i;
        }
    }
    if (idx < 0) {
        for (int i = 0; i < HFS_SEARCHES; i++) {
            if (h->s[i].dta == dta) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        idx = h->next_search;
        h->next_search = (h->next_search + 1) % HFS_SEARCHES;
    }
    s = &h->s[idx];
    free_search(s);
    s->dta = dta;
    stw_be_p(magic, idx);
    stl_be_p(magic + 2, HFS_DTA_MAGIC);
    wr(h, dta, magic, 6);

    if (attr == FA_LABEL) {
        g_autofree char *base = g_path_get_basename(h->root);
        HfsEntry *e;

        s->e = e = g_new0(HfsEntry, 1);
        s->n = 1;
        atari_name(base, e->name);
        e->name[8] = 0;
        if (strchr(e->name, '.')) {
            *strchr(e->name, '.') = 0;
        }
        e->attr = FA_LABEL;
        return fill_dta(h, dta, s);
    }

    d = opendir(dir);
    if (!d) {
        free_search(s);
        return G_EPTHNF;
    }
    while ((de = readdir(d))) {
        bool dots = !strcmp(de->d_name, ".") || !strcmp(de->d_name, "..");
        g_autofree char *full = NULL;
        struct stat st;
        HfsEntry e = { 0 };

        if (de->d_name[0] == '.' && (!dots || p->n <= 1)) {
            continue;           /* dot files; no . and .. in the root */
        }
        if (dots) {
            strcpy(e.name, de->d_name);
        } else {
            atari_name(de->d_name, e.name);
        }
        if (!fcb_match(pat, e.name)) {
            continue;
        }
        full = g_build_filename(dir, de->d_name, NULL);
        if (stat(full, &st)) {
            continue;
        }
        e.attr = host_attr(&st);
        if ((e.attr & FA_DIR) && !(attr & FA_DIR)) {
            continue;
        }
        dos_time(st.st_mtime, &e.time, &e.date);
        e.size = S_ISDIR(st.st_mode) ? 0 : MIN(st.st_size, UINT32_MAX);
        if (s->n == cap) {
            cap = cap ? cap * 2 : 32;
            s->e = g_renew(HfsEntry, s->e, cap);
        }
        s->e[s->n++] = e;
    }
    closedir(d);
    if (!s->n) {
        free_search(s);
        return G_EFILNF;
    }
    qsort(s->e, s->n, sizeof(HfsEntry), entry_cmp);
    s->dta = dta;
    return fill_dta(h, dta, s);
}

/* -1: not ours, TOS goes on */
static int64_t do_fsnext(AtariHostFS *h)
{
    uint32_t dta = rdl(h, cur_bp(h) + BP_DTA);
    uint8_t magic[6];
    int i;

    if (!rd(h, dta, magic, 6) || ldl_be_p(magic + 2) != HFS_DTA_MAGIC) {
        return -1;
    }
    i = lduw_be_p(magic);
    if (i >= HFS_SEARCHES || h->s[i].dta != dta) {
        return G_ENMFIL;
    }
    return fill_dta(h, dta, &h->s[i]);
}

/* Pexec */

static int32_t load_prg(AtariHostFS *h, const char *path, uint32_t bp)
{
    g_autofree uint8_t *prg = NULL;
    gsize size;
    uint32_t tlen, dlen, blen, slen, text, hitpa, rel, off;

    if (!g_file_get_contents(path, (gchar **)&prg, &size, NULL)) {
        return G_EFILNF;
    }
    if (size < 28 || lduw_be_p(prg) != 0x601a) {
        return G_EPLFMT;
    }
    tlen = ldl_be_p(prg + 2);
    dlen = ldl_be_p(prg + 6);
    blen = ldl_be_p(prg + 10);
    slen = ldl_be_p(prg + 14);
    if ((uint64_t)28 + tlen + dlen > size || (tlen | dlen | blen) >> 31) {
        return G_EPLFMT;
    }
    text = bp + 0x100;
    hitpa = rdl(h, bp + BP_HITPA);
    if ((uint64_t)text + tlen + dlen + blen > hitpa) {
        return G_ENSMEM;
    }

    /* relocate in the host copy, then copy it in at once */
    if (!lduw_be_p(prg + 26)) {
        uint64_t r = 28 + (uint64_t)tlen + dlen;

        if (r + slen + 4 <= size) {
            r += slen;
        }
        rel = r + 4 <= size ? ldl_be_p(prg + r) : 0;
        if (rel) {
            off = rel;
            r += 4;
            for (;;) {
                if ((uint64_t)off + 4 <= tlen + dlen) {
                    stl_be_p(prg + 28 + off, ldl_be_p(prg + 28 + off) + text);
                }
                while (r < size && prg[r] == 1) {
                    off += 254;
                    r++;
                }
                if (r >= size || !prg[r]) {
                    break;
                }
                off += prg[r++];
            }
        }
    }
    if (!wr(h, text, prg + 28, tlen + dlen)) {
        return G_EINTRN;
    }

    /* the BSS, and the heap too unless the fast load flag is set */
    {
        uint32_t from = text + tlen + dlen;
        uint32_t to = from + blen;
        g_autofree uint8_t *zero = g_malloc0(HFS_CHUNK);

        if (!(prg[25] & 1)) {
            to = hitpa;
        }
        while (from < to) {
            uint32_t n = MIN(to - from, HFS_CHUNK);

            wr(h, from, zero, n);
            from += n;
        }
    }
    wrl(h, bp + 0x08, text);
    wrl(h, bp + 0x0c, tlen);
    wrl(h, bp + 0x10, text + tlen);
    wrl(h, bp + 0x14, dlen);
    wrl(h, bp + 0x18, text + tlen + dlen);
    wrl(h, bp + 0x1c, blen);
    return G_OK;
}

/* the result of a call, or what the stub does next */
enum { NOT_OURS, DONE, PEXEC };

static int pexec(AtariHostFS *h, CPUM68KState *env, uint32_t params,
                 int32_t *res)
{
    int mode = rdw(h, params);
    char name[256];
    uint8_t hd[28];
    uint32_t sp;
    HfsPath p;
    int fd;

    if ((mode != 0 && mode != 3) || !rdstr(h, rdl(h, params + 2), name, 256)
        || name_drive(h, name) != h->drive || !resolve(h, name, &p)) {
        return NOT_OURS;
    }
    fd = p.missing < 0 ? open(p.host, O_RDONLY | O_BINARY) : -1;
    if (fd < 0) {
        g_free(p.host);
        *res = G_EFILNF;
        return DONE;
    }
    if (read(fd, hd, 28) != 28 || lduw_be_p(hd) != 0x601a ||
        (hd[2] | hd[6] | hd[10]) & 0x80) {
        close(fd);
        g_free(p.host);
        *res = G_EPLFMT;
        return DONE;
    }
    close(fd);

    /* the stub's trap #1: make a basepage for these flags and arguments */
    sp = env->aregs[7] - 16;
    wrw(h, sp, 0x4b);
    wrw(h, sp + 2, h->tos >= 0x200 ? 7 : 5);
    wrl(h, sp + 4, ldl_be_p(hd + 22));
    wrl(h, sp + 8, rdl(h, params + 6));
    wrl(h, sp + 12, rdl(h, params + 10));
    env->aregs[7] = sp;
    g_free(h->pexec_path);
    h->pexec_path = p.host;
    h->pexec_params = params;
    h->pexec_mode = mode;
    return PEXEC;
}

/* the stub's second ILLEGAL: TOS made the basepage, in d0 */
static void pexec_load(AtariHostFS *h, CPUM68KState *env)
{
    uint32_t bp = env->dregs[0];
    int32_t err = h->pexec_path ? load_prg(h, h->pexec_path, bp) : G_EINTRN;
    uint32_t ccr = 0;

    g_free(h->pexec_path);
    h->pexec_path = NULL;
    if (err) {
        env->aregs[0] = bp;
        env->dregs[0] = err;
    } else if (h->pexec_mode == 0) {
        /* the caller's call becomes "run it, then free it" */
        wrw(h, h->pexec_params, h->tos >= 0x104 ? 6 : 4);
        wrl(h, h->pexec_params + 6, bp);
        ccr = CCR_V;
    } else {
        ccr = CCR_Z;
    }
    cpu_m68k_set_ccr(env, ccr);
}

static int path_call(AtariHostFS *h, int op, uint32_t params, int32_t *res)
{
    char name[256];
    HfsPath p;

    if (!rdstr(h, rdl(h, params), name, sizeof(name)) || !name[0] ||
        name_drive(h, name) != h->drive) {
        return NOT_OURS;
    }
    if (!resolve(h, name, &p)) {
        *res = G_EPTHNF;
        return DONE;
    }
    switch (op) {
    case 0x39:
        *res = do_dcreate(h, &p);
        break;
    case 0x3a:
        *res = do_ddelete(h, &p);
        break;
    case 0x3b:
        *res = do_dsetpath(h, &p);
        break;
    case 0x3c:
        *res = do_fcreate(h, &p, rdw(h, params + 4));
        break;
    case 0x3d:
        *res = do_fopen(h, &p, rdw(h, params + 4));
        break;
    case 0x41:
        *res = do_fdelete(h, &p);
        break;
    case 0x43:
        *res = do_fattrib(h, &p, rdw(h, params + 4), rdw(h, params + 6));
        break;
    case 0x4e:
        *res = do_fsfirst(h, &p, rdw(h, params + 4));
        break;
    }
    g_free(p.host);
    return DONE;
}

static int gemdos(AtariHostFS *h, CPUM68KState *env, int op, uint32_t params,
                  int32_t *res)
{
    int i, drv;

    switch (op) {
    case 0x00:              /* Pterm0 */
    case 0x31:              /* Ptermres */
    case 0x4c:              /* Pterm */
        end_process(h);
        return NOT_OURS;

    case 0x36:              /* Dfree(buf, drive) */
    case 0x47:              /* Dgetpath(buf, drive) */
        drv = rdw(h, params + 4);
        drv = drv ? drv - 1 : rdb(h, cur_bp(h) + BP_DEFDRV);
        if (drv != h->drive) {
            return NOT_OURS;
        }
        *res = op == 0x36 ? do_dfree(h, rdl(h, params))
                          : do_dgetpath(h, rdl(h, params));
        return DONE;

    case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d:
    case 0x41: case 0x43: case 0x4e:
        return path_call(h, op, params, res);

    case 0x3e:              /* Fclose(h) */
        i = (int16_t)rdw(h, params);
        if (i >= 0 && i < 6) {
            if (our_file(h, i) < 0) {
                return NOT_OURS;
            }
            h->forced[i].own = -1;      /* back to TOS's own */
            *res = G_OK;
            return DONE;
        }
        i = our_file(h, i);
        if (i < 0) {
            return NOT_OURS;
        }
        close_file(h, i);
        *res = G_OK;
        return DONE;

    case 0x3f:              /* Fread(h, count, buf) */
    case 0x40:              /* Fwrite(h, count, buf) */
        i = our_file(h, (int16_t)rdw(h, params));
        if (i < 0) {
            return NOT_OURS;
        }
        *res = (op == 0x3f ? do_fread : do_fwrite)(h, i, rdl(h, params + 2),
                                                   rdl(h, params + 6));
        return DONE;

    case 0x42:              /* Fseek(off, h, mode) */
        i = our_file(h, (int16_t)rdw(h, params + 4));
        if (i < 0) {
            return NOT_OURS;
        }
        *res = do_fseek(h, i, rdl(h, params), rdw(h, params + 6));
        return DONE;

    case 0x46: {            /* Fforce(std, nonstd) */
        int std = (int16_t)rdw(h, params);
        int own = (int16_t)rdw(h, params + 2);

        if (std < 0 || std >= 6) {
            return NOT_OURS;
        }
        i = our_file(h, own);
        if (i < 0) {
            h->forced[std].own = -1;    /* TOS's own again */
            return NOT_OURS;
        }
        h->forced[std].own = i;
        h->forced[std].bp = cur_bp(h);
        *res = G_OK;
        return DONE;
    }

    case 0x4b:
        return pexec(h, env, params, res);

    case 0x4f: {            /* Fsnext */
        int64_t r = do_fsnext(h);

        if (r == -1) {
            return NOT_OURS;
        }
        *res = r;
        return DONE;
    }

    case 0x56: {            /* Frename(0, old, new) */
        char o[256], n[256];
        HfsPath po, pn;
        int od, nd;

        if (!rdstr(h, rdl(h, params + 2), o, 256) ||
            !rdstr(h, rdl(h, params + 6), n, 256)) {
            return NOT_OURS;
        }
        od = name_drive(h, o);
        nd = name_drive(h, n);
        if (od != h->drive && nd != h->drive) {
            return NOT_OURS;
        }
        if (od != nd) {
            *res = G_ENSAME;
            return DONE;
        }
        if (!resolve(h, o, &po)) {
            *res = G_EPTHNF;
            return DONE;
        }
        if (!resolve(h, n, &pn)) {
            g_free(po.host);
            *res = G_EPTHNF;
            return DONE;
        }
        *res = do_frename(h, &po, &pn);
        g_free(po.host);
        g_free(pn.host);
        return DONE;
    }

    case 0x57:              /* Fdatime(ptr, h, set) */
        i = our_file(h, (int16_t)rdw(h, params + 4));
        if (i < 0) {
            return NOT_OURS;
        }
        *res = do_fdatime(h, i, rdl(h, params), rdw(h, params + 6));
        return DONE;
    }
    return NOT_OURS;
}

/* the stub's first ILLEGAL: a GEMDOS call on its way to TOS */
static void gemdos_entry(AtariHostFS *h, CPUM68KState *env)
{
    uint32_t sp = env->aregs[7];
    uint16_t sr = rdw(h, sp);
    uint32_t params, drvbits;
    int32_t res = 0;
    int r;

    if (sr & SR_S) {
        params = sp + (m68k_feature(env, M68K_FEATURE_EXCEPTION_FORMAT_VEC)
                       ? 8 : 6);
    } else {
        params = env->sp[M68K_USP];
    }
    /* TOS and the drivers may have set the drives again */
    drvbits = rdl(h, 0x4c2);
    if (!(drvbits & (1u << h->drive))) {
        wrl(h, 0x4c2, drvbits | (1u << h->drive));
    }

    r = gemdos(h, env, rdw(h, params), params + 2, &res);
    if (r == DONE) {
        env->dregs[0] = res;
    }
    cpu_m68k_set_ccr(env, r == DONE ? CCR_Z : r == PEXEC ? CCR_V : 0);
}

/* the GEMDOS vector into the ROM: TOS's own; then the stub goes first */
static void hook_vector(AtariHostFS *h, CPUM68KState *env)
{
    uint32_t vec = rdl(h, env->vbr + 0x84);
    uint32_t sysbase;

    if (vec == h->stub_addr || (vec & 0xffffff) < 0xe00000 ||
        (vec & 0xffffff) >= 0xf00000 || (vec >> 24 && vec >> 24 != 0xff)) {
        return;
    }
    stl_be_p(h->stub + STUB_OLD, vec);
    wrl(h, env->vbr + 0x84, h->stub_addr);
    sysbase = rdl(h, 0x4f2);
    h->tos = rdw(h, sysbase + 2);
    h->act_pd = h->tos >= 0x102 ? rdl(h, sysbase + 0x28) : 0x602c;
    wrl(h, 0x4c2, rdl(h, 0x4c2) | (1u << h->drive));
    h->on = true;
}

bool atari_hostfs_exception(AtariHostFS *h, CPUM68KState *env, int excp)
{
    if (excp == EXCP_TRAP0 + 1) {
        hook_vector(h, env);
        return false;
    }
    if (excp != EXCP_ILLEGAL || !h->on) {
        return false;
    }
    if (env->pc == h->stub_addr + STUB_GEMDOS) {
        gemdos_entry(h, env);
    } else if (env->pc == h->stub_addr + STUB_PEXEC) {
        pexec_load(h, env);
    } else {
        return false;
    }
    env->pc += 2;
    return true;
}

void atari_hostfs_reset(AtariHostFS *h)
{
    for (int i = 0; i < HFS_HANDLES; i++) {
        close_file(h, i);
    }
    for (int i = 0; i < HFS_SEARCHES; i++) {
        free_search(&h->s[i]);
    }
    for (int s = 0; s < 6; s++) {
        h->forced[s].own = -1;
    }
    g_free(h->pexec_path);
    h->pexec_path = NULL;
    h->ncwd = 0;
    h->on = false;
}

AtariHostFS *atari_hostfs_new(CPUState *cs, const char *dir, int drive,
                              uint8_t *stub, uint32_t stub_addr, Error **errp)
{
    AtariHostFS *h;
    struct stat st;

    if (stat(dir, &st) || !S_ISDIR(st.st_mode)) {
        error_setg(errp, "hostfs: %s is not a folder", dir);
        return NULL;
    }
    h = g_new0(AtariHostFS, 1);
    h->cs = cs;
    h->root = g_canonicalize_filename(dir, NULL);
    h->drive = drive;
    h->stub = stub;
    h->stub_addr = stub_addr;
    for (int i = 0; i < ARRAY_SIZE(hfs_stub); i++) {
        stw_be_p(stub + 2 * i, hfs_stub[i]);
    }
    for (int i = 0; i < HFS_HANDLES; i++) {
        h->f[i].fd = -1;
    }
    atari_hostfs_reset(h);
    return h;
}
