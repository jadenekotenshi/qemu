/*
 * LEMU BBS: the command line, line I/O and the host folder
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "bbs.h"

#ifndef _WIN32
#include <utime.h>
#endif

/* Line I/O */

int64_t bbs_now_ms(void)
{
    return g_get_monotonic_time() / 1000;
}

int bbs_getc(Bbs *b, int ms)
{
    int n;

    if (b->nback) {
        return b->back[--b->nback];
    }
    if (b->ipos < b->ilen) {
        return b->ibuf[b->ipos++];
    }
    if (b->dead) {
        return b->dead;
    }
    n = b->ops->read(b->opaque, b->ibuf, sizeof(b->ibuf), ms);
    if (n < 0) {
        if (n != BBS_TIMEOUT) {
            b->dead = n;
        }
        return n;
    }
    b->ipos = 1;
    b->ilen = n;
    return b->ibuf[0];
}

int bbs_read(Bbs *b, uint8_t *buf, int len, int ms)
{
    int n = 0;

    while (n < len && b->nback) {
        buf[n++] = b->back[--b->nback];
    }
    if (n < len && b->ipos < b->ilen) {
        int k = MIN(len - n, b->ilen - b->ipos);

        memcpy(buf + n, b->ibuf + b->ipos, k);
        b->ipos += k;
        n += k;
    }
    if (n) {
        return n;
    }
    if (b->dead) {
        return b->dead;
    }
    n = b->ops->read(b->opaque, buf, len, ms);
    if (n < 0 && n != BBS_TIMEOUT) {
        b->dead = n;
    }
    return n;
}

/* Give bytes back: the next reads return them first, in order */
void bbs_unget(Bbs *b, const uint8_t *buf, int len)
{
    while (len > 0 && b->nback < (int)sizeof(b->back)) {
        b->back[b->nback++] = buf[--len];
    }
}

bool bbs_write(Bbs *b, const void *buf, int len)
{
    int r;

    if (b->dead) {
        return false;
    }
    if (len <= 0) {
        return true;
    }
    r = b->ops->write(b->opaque, buf, len);
    if (r < 0) {
        b->dead = r;
        return false;
    }
    return true;
}

/* Write text, with CR LF line ends */
void bbs_puts(Bbs *b, const char *s)
{
    const char *nl;

    while ((nl = strchr(s, '\n'))) {
        bbs_write(b, s, nl - s);
        bbs_write(b, "\r\n", 2);
        s = nl + 1;
    }
    bbs_write(b, s, strlen(s));
}

void bbs_printf(Bbs *b, const char *fmt, ...)
{
    va_list ap;
    g_autofree char *s = NULL;

    va_start(ap, fmt);
    s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    bbs_puts(b, s);
}

/* Drop what comes in until the line has been quiet for @quiet_ms */
void bbs_purge(Bbs *b, int quiet_ms)
{
    uint8_t buf[256];

    b->nback = 0;
    b->ipos = b->ilen;
    while (bbs_read(b, buf, sizeof(buf), quiet_ms) > 0) {
        /* drop it */
    }
}

void bbs_drop_output(Bbs *b)
{
    b->ops->drop_output(b->opaque);
}

/* XMODEM and YMODEM data holds XON and XOFF: no XON/XOFF while raw */
void bbs_raw(Bbs *b, bool raw)
{
    b->ops->flow(b->opaque, raw ? b->flow & ~BBS_FLOW_XONXOFF : b->flow);
}

static void bbs_set_flow(Bbs *b, int flow)
{
    b->flow = flow;
    b->ops->flow(b->opaque, flow);
}

/* Checks: CRC-16/XMODEM and the CRC-32 of ZMODEM, without the inversions */

uint16_t bbs_crc16(uint16_t crc, const uint8_t *buf, size_t len)
{
    while (len--) {
        crc ^= *buf++ << 8;
        for (int i = 0; i < 8; i++) {
            crc = crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }
    return crc;
}

uint32_t bbs_crc32(uint32_t crc, const uint8_t *buf, size_t len)
{
    while (len--) {
        crc ^= *buf++;
        for (int i = 0; i < 8; i++) {
            crc = crc & 1 ? (crc >> 1) ^ 0xedb88320 : crc >> 1;
        }
    }
    return crc;
}

/* The host folder */

/*
 * A guest path as a path below the root, "" for the root itself.
 * Backslashes count as slashes, for DOS. ".." stops at the root.
 */
static char *bbs_rel(Bbs *b, const char *arg)
{
    g_autoptr(GPtrArray) parts = g_ptr_array_new();
    g_autofree char *norm = g_strdelimit(g_strdup(arg), "\\", '/');
    g_auto(GStrv) cwd = g_strsplit(b->cwd, "/", -1);
    g_auto(GStrv) el = g_strsplit(norm, "/", -1);

    if (norm[0] != '/') {
        for (int i = 0; cwd[i]; i++) {
            if (cwd[i][0]) {
                g_ptr_array_add(parts, cwd[i]);
            }
        }
    }
    for (int i = 0; el[i]; i++) {
        if (!el[i][0] || !strcmp(el[i], ".")) {
            continue;
        }
        if (!strcmp(el[i], "..")) {
            if (parts->len) {
                g_ptr_array_remove_index(parts, parts->len - 1);
            }
            continue;
        }
#ifdef _WIN32
        if (strpbrk(el[i], ":")) {
            return NULL;
        }
#endif
        g_ptr_array_add(parts, el[i]);
    }
    g_ptr_array_add(parts, NULL);
    return g_strjoinv("/", (char **)parts->pdata);
}

/* Is a host path inside the root, once symbolic links are followed? */
static bool bbs_inside(Bbs *b, const char *path)
{
#ifndef _WIN32
    char *real = realpath(path, NULL);
    size_t n = strlen(b->root_real);
    bool ok;

    if (!real) {
        g_autofree char *dir = g_path_get_dirname(path);

        real = realpath(dir, NULL);
        if (!real) {
            return false;
        }
    }
    ok = !strncmp(real, b->root_real, n) &&
         (real[n] == 0 || real[n] == '/' || (n == 1 && real[0] == '/'));
    free(real);
    return ok;
#else
    return true;
#endif
}

/* The host path of a guest path, or NULL */
static char *bbs_host_path(Bbs *b, const char *arg)
{
    g_autofree char *rel = NULL;
    char *path;

    if (!b->root) {
        return NULL;
    }
    rel = bbs_rel(b, arg);
    if (!rel) {
        return NULL;
    }
    path = g_build_filename(b->root, rel, NULL);
    if (!bbs_inside(b, path)) {
        g_free(path);
        return NULL;
    }
    return path;
}

bool bbs_chdir(Bbs *b, const char *dir, char **err)
{
    g_autofree char *path = bbs_host_path(b, dir);
    char *rel;

    if (!path || !g_file_test(path, G_FILE_TEST_IS_DIR)) {
        *err = g_strdup_printf("%s: no such folder", dir);
        return false;
    }
    rel = bbs_rel(b, dir);
    g_free(b->cwd);
    b->cwd = rel;
    return true;
}

void bbs_file_free(gpointer p)
{
    BbsFile *f = p;

    g_free(f->path);
    g_free(f->name);
    g_free(f);
}

static BbsFile *bbs_file_new(const char *path)
{
    GStatBuf st;
    BbsFile *f;

    if (g_stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
        return NULL;
    }
    f = g_new0(BbsFile, 1);
    f->path = g_strdup(path);
    f->name = g_path_get_basename(path);
    f->size = st.st_size;
    f->mtime = st.st_mtime;
    return f;
}

static gint bbs_strcmp(gconstpointer a, gconstpointer b)
{
    return strcmp(*(char * const *)a, *(char * const *)b);
}

/* The names in a host folder, sorted */
static GPtrArray *bbs_dir_names(const char *path)
{
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    GDir *dir = g_dir_open(path, 0, NULL);
    const char *n;

    if (dir) {
        while ((n = g_dir_read_name(dir))) {
            g_ptr_array_add(names, g_strdup(n));
        }
        g_dir_close(dir);
    }
    g_ptr_array_sort(names, bbs_strcmp);
    return names;
}

/*
 * The files the guest names, for a send: names with * and ? match in
 * their folder. Says which ones it cannot find.
 */
GPtrArray *bbs_files(Bbs *b, int argc, char **argv, bool verbose)
{
    GPtrArray *files = g_ptr_array_new_with_free_func(bbs_file_free);

    if (!b->root) {
        if (verbose) {
            bbs_puts(b, "No host folder: start LEMU with -chardev bbs,dir=...\n");
        }
        return files;
    }
    for (int i = 0; i < argc; i++) {
        g_autofree char *path = bbs_host_path(b, argv[i]);
        BbsFile *f;

        if (path && strpbrk(argv[i], "*?")) {
            g_autofree char *dir = g_path_get_dirname(path);
            g_autofree char *pat = g_path_get_basename(path);
            g_autoptr(GPtrArray) names = bbs_dir_names(dir);
            int found = 0;

            for (int j = 0; j < names->len; j++) {
                const char *n = names->pdata[j];
                g_autofree char *p = NULL;

                if (n[0] == '.' && pat[0] != '.') {
                    continue;
                }
                if (!g_pattern_match_simple(pat, n)) {
                    continue;
                }
                p = g_build_filename(dir, n, NULL);
                if (bbs_inside(b, p) && (f = bbs_file_new(p))) {
                    g_ptr_array_add(files, f);
                    found++;
                }
            }
            if (!found && verbose) {
                bbs_printf(b, "%s: no match\n", argv[i]);
            }
            continue;
        }
        if (!path || !(f = bbs_file_new(path))) {
            if (verbose) {
                bbs_printf(b, "%s: no such file\n", argv[i]);
            }
            continue;
        }
        g_ptr_array_add(files, f);
    }
    return files;
}

/* A file name from the guest, made safe: no folders, no odd characters */
static char *bbs_safe_name(const char *name)
{
    const char *p = name;
    const char *s;
    char *n;

    for (s = name; *s; s++) {
        if (*s == '/' || *s == '\\' || *s == ':') {
            p = s + 1;
        }
    }
    n = g_strndup(p, 200);
    for (char *c = n; *c; c++) {
        if ((unsigned char)*c < 0x20 || *c == 0x7f ||
            strchr("<>\"|?*", *c)) {
            *c = '_';
        }
    }
    if (!n[0] || !strcmp(n, ".") || !strcmp(n, "..")) {
        g_free(n);
        n = g_strdup("upload");
    }
    return n;
}

BbsUpload *bbs_upload_open(Bbs *b, const char *name, char **err)
{
    g_autofree char *safe = bbs_safe_name(name);
    g_autofree char *path = NULL;
    BbsUpload *u;
    FILE *f;

    if (!b->root) {
        *err = g_strdup("no host folder: start LEMU with -chardev bbs,dir=...");
        return NULL;
    }
    path = bbs_host_path(b, safe);
    if (!path) {
        *err = g_strdup_printf("%s: not allowed", safe);
        return NULL;
    }
    u = g_new0(BbsUpload, 1);
    u->tmp = g_strconcat(path, ".lemu-part", NULL);
    f = g_fopen(u->tmp, "wb");
    if (!f) {
        *err = g_strdup_printf("%s: %s", safe, g_strerror(errno));
        g_free(u->tmp);
        g_free(u);
        return NULL;
    }
    u->f = f;
    u->path = g_steal_pointer(&path);
    u->name = g_steal_pointer(&safe);
    return u;
}

bool bbs_upload_write(BbsUpload *u, const void *buf, size_t len)
{
    if (fwrite(buf, 1, len, u->f) != len) {
        return false;
    }
    u->len += len;
    return true;
}

/*
 * Finish an upload: keep it under its name, cut to @size if that is
 * known (>= 0), or throw it away.
 */
bool bbs_upload_close(BbsUpload *u, bool keep, int64_t size, int64_t mtime)
{
    bool ok = true;

    if (keep && size >= 0 && size < u->len) {
        fflush(u->f);
        ok = ftruncate(fileno(u->f), size) == 0;
        u->len = size;
    }
    if (fclose(u->f) != 0) {
        ok = false;
    }
    if (keep && ok) {
#ifdef _WIN32
        g_unlink(u->path);
#endif
        ok = g_rename(u->tmp, u->path) == 0;
#ifndef _WIN32
        if (ok && mtime > 0) {
            struct utimbuf t = { .actime = mtime, .modtime = mtime };

            utime(u->path, &t);
        }
#endif
    }
    if (!keep || !ok) {
        g_unlink(u->tmp);
    }
    g_free(u->tmp);
    g_free(u->path);
    g_free(u->name);
    g_free(u);
    return ok;
}

/* "ls -l" of the current folder */
char *bbs_list(Bbs *b, bool crlf)
{
    g_autofree char *dir = bbs_host_path(b, ".");
    g_autoptr(GPtrArray) names = NULL;
    GString *s = g_string_new("");
    const char *nl = crlf ? "\r\n" : "\n";

    if (!dir) {
        return g_string_free(s, false);
    }
    names = bbs_dir_names(dir);
    for (int i = 0; i < names->len; i++) {
        const char *n = names->pdata[i];
        g_autofree char *p = g_build_filename(dir, n, NULL);
        GStatBuf st;
        char when[32] = "";
        struct tm tm;
        time_t t;

        if (n[0] == '.' || g_stat(p, &st) < 0) {
            continue;
        }
        t = st.st_mtime;
        if (localtime_r(&t, &tm)) {
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
        }
        if (S_ISDIR(st.st_mode)) {
            g_string_append_printf(s, "%12s  %s  %s/%s", "<DIR>", when, n, nl);
        } else {
            g_string_append_printf(s, "%12" PRId64 "  %s  %s%s",
                                   (int64_t)st.st_size, when, n, nl);
        }
    }
    return g_string_free(s, false);
}

/* The command line */

static const char bbs_banner[] =
    "\n"
    "LEMU BBS. Type help for the commands.\n";

static void bbs_greet(Bbs *b)
{
    bbs_puts(b, bbs_banner);
    if (!b->root) {
        bbs_puts(b, "No host folder: file transfers are off.\n");
    }
    b->greeted = true;
}

/* Split a command line at spaces; "..." keeps spaces in a word */
static int bbs_split(char *line, char **argv, int max)
{
    int argc = 0;
    char *p = line;

    while (*p && argc < max) {
        char *w;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (*p == '"') {
            w = ++p;
            while (*p && *p != '"') {
                p++;
            }
        } else {
            w = p;
            while (*p && *p != ' ' && *p != '\t') {
                p++;
            }
        }
        if (*p) {
            *p++ = 0;
        }
        argv[argc++] = w;
    }
    return argc;
}

/*
 * Read a line with echo and editing: Backspace, Ctrl-U, Ctrl-C.
 * Returns its length, BBS_INTR, BBS_HANGUP or BBS_QUIT. A ZMODEM upload
 * or a Kermit packet that comes instead gives BBS_AUTO_ZMODEM or
 * BBS_AUTO_KERMIT, with its first bytes given back.
 */
int bbs_readline(Bbs *b, char *line, int size, bool echo)
{
    static const uint8_t zrqinit[] = { '*', 0x18, 'B', '0', '0' };
    uint8_t tail[sizeof(zrqinit)] = { 0 };
    int n = 0, esc = 0;
    bool junk = false;

    for (;;) {
        int c = bbs_getc(b, -1);

        if (c < 0) {
            return c;
        }
        memmove(tail, tail + 1, sizeof(tail) - 1);
        tail[sizeof(tail) - 1] = c;
        if (!memcmp(tail, zrqinit, sizeof(tail))) {
            static const uint8_t hdr[] = { '*', '*', 0x18, 'B', '0', '0' };

            bbs_unget(b, hdr, sizeof(hdr));
            return BBS_AUTO_ZMODEM;
        }
        if (c == 0x01) {
            uint8_t soh = c;

            bbs_unget(b, &soh, 1);
            return BBS_AUTO_KERMIT;
        }
        if (c == 0x18) {
            /* Ctrl-X, or the end of a transfer: not a command */
            junk = true;
            continue;
        }
        c &= 0x7f;
        if (esc == 1) {
            esc = (c == '[' || c == 'O') ? 2 : 0;
            continue;
        }
        if (esc == 2) {
            if (c >= 0x40 && c <= 0x7e) {
                esc = 0;
            }
            continue;
        }
        if (c == '\n' && b->last_cr) {
            b->last_cr = false;
            continue;
        }
        b->last_cr = c == '\r';
        switch (c) {
        case 0x1b:
            esc = 1;
            break;
        case '\r':
        case '\n':
            if (echo) {
                bbs_write(b, "\r\n", 2);
            }
            if (junk) {
                n = 0;
            }
            line[n] = 0;
            return n;
        case 0x08:
        case 0x7f:
            if (n) {
                n--;
                if (echo) {
                    bbs_write(b, "\b \b", 3);
                }
            }
            break;
        case 0x15:
            while (n) {
                n--;
                if (echo) {
                    bbs_write(b, "\b \b", 3);
                }
            }
            break;
        case 0x03:
            if (echo) {
                bbs_write(b, "^C\r\n", 4);
            }
            return BBS_INTR;
        default:
            if (c >= 0x20 && c < 0x7f && n < size - 1) {
                line[n++] = c;
                if (echo) {
                    char ch = c;

                    bbs_write(b, &ch, 1);
                }
            }
            break;
        }
    }
}

typedef struct BbsCmd {
    const char *name;
    void (*fn)(Bbs *b, int argc, char **argv);
    const char *args;
    const char *help;
} BbsCmd;

static void bbs_cmd_help(Bbs *b, int argc, char **argv);

static bool bbs_need_root(Bbs *b)
{
    if (!b->root) {
        bbs_puts(b, "No host folder: start LEMU with -chardev bbs,dir=...\n");
        return false;
    }
    return true;
}

static void bbs_cmd_ls(Bbs *b, int argc, char **argv)
{
    g_autofree char *dir = NULL;
    g_autoptr(GPtrArray) names = NULL;
    g_autoptr(GPtrArray) shown = NULL;
    int width = 0, cols, rows;

    if (!bbs_need_root(b)) {
        return;
    }
    if ((argc > 1 && !strcmp(argv[1], "-l")) ||
        !g_ascii_strcasecmp(argv[0], "dir")) {
        g_autofree char *l = bbs_list(b, false);

        bbs_puts(b, l);
        return;
    }
    dir = bbs_host_path(b, ".");
    names = bbs_dir_names(dir);
    shown = g_ptr_array_new_with_free_func(g_free);
    for (int i = 0; i < names->len; i++) {
        const char *n = names->pdata[i];
        g_autofree char *p = g_build_filename(dir, n, NULL);

        if (n[0] == '.') {
            continue;
        }
        g_ptr_array_add(shown, g_file_test(p, G_FILE_TEST_IS_DIR) ?
                               g_strconcat(n, "/", NULL) : g_strdup(n));
        width = MAX(width, (int)strlen(shown->pdata[shown->len - 1]));
    }
    if (!shown->len) {
        return;
    }
    width += 2;
    cols = MAX(1, 79 / width);
    rows = (shown->len + cols - 1) / cols;
    for (int r = 0; r < rows; r++) {
        GString *l = g_string_new("");

        for (int c = 0; c < cols; c++) {
            int i = c * rows + r;

            if (i < shown->len) {
                g_string_append_printf(l, "%-*s", width,
                                       (char *)shown->pdata[i]);
            }
        }
        while (l->len && l->str[l->len - 1] == ' ') {
            g_string_truncate(l, l->len - 1);
        }
        g_string_append_c(l, '\n');
        bbs_puts(b, l->str);
        g_string_free(l, true);
    }
}

static void bbs_cmd_cd(Bbs *b, int argc, char **argv)
{
    g_autofree char *err = NULL;

    if (!bbs_need_root(b)) {
        return;
    }
    if (!bbs_chdir(b, argc > 1 ? argv[1] : "/", &err)) {
        bbs_printf(b, "%s\n", err);
    }
}

static void bbs_cmd_pwd(Bbs *b, int argc, char **argv)
{
    bbs_printf(b, "/%s\n", b->cwd);
}

static void bbs_cmd_cat(Bbs *b, int argc, char **argv)
{
    g_autoptr(GPtrArray) files = NULL;

    if (argc < 2) {
        bbs_puts(b, "Usage: cat FILE\n");
        return;
    }
    files = bbs_files(b, argc - 1, argv + 1, true);
    for (int i = 0; i < files->len; i++) {
        BbsFile *bf = files->pdata[i];
        FILE *f = g_fopen(bf->path, "rb");
        char buf[512];
        size_t n;
        bool cr = false;

        if (!f) {
            bbs_printf(b, "%s: %s\n", bf->name, g_strerror(errno));
            continue;
        }
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            int c;

            for (size_t j = 0; j < n; j++) {
                if (buf[j] == '\n' && !cr) {
                    bbs_write(b, "\r", 1);
                }
                cr = buf[j] == '\r';
                bbs_write(b, buf + j, 1);
            }
            /* Ctrl-C stops, Ctrl-S waits for Ctrl-Q */
            c = bbs_getc(b, 0);
            if (c == 0x13) {
                do {
                    c = bbs_getc(b, -1);
                } while (c >= 0 && c != 0x11 && c != 0x03);
            }
            if (c == 0x03 || b->dead) {
                break;
            }
        }
        fclose(f);
        if (!cr) {
            bbs_write(b, "\r\n", 2);
        }
    }
}

static void bbs_cmd_sz(Bbs *b, int argc, char **argv)
{
    g_autoptr(GPtrArray) files = NULL;

    if (argc < 2) {
        bbs_printf(b, "Usage: %s FILE...\n", argv[0]);
        return;
    }
    files = bbs_files(b, argc - 1, argv + 1, true);
    if (!files->len) {
        return;
    }
    if (!g_ascii_strcasecmp(argv[0], "sz")) {
        bbs_zmodem_send(b, files);
    } else {
        bbs_raw(b, true);
        bbs_xmodem_send(b, files, true, true);
        bbs_raw(b, false);
    }
}

static void bbs_cmd_rz(Bbs *b, int argc, char **argv)
{
    if (!bbs_need_root(b)) {
        return;
    }
    if (!g_ascii_strcasecmp(argv[0], "rz")) {
        bbs_puts(b, "Start the ZMODEM upload now, Ctrl-X five times to stop.\n");
        bbs_zmodem_recv(b);
    } else {
        bbs_puts(b, "Start the YMODEM upload now, Ctrl-X twice to stop.\n");
        bbs_raw(b, true);
        bbs_xmodem_recv(b, NULL, true);
        bbs_raw(b, false);
    }
}

static void bbs_cmd_sx(Bbs *b, int argc, char **argv)
{
    g_autoptr(GPtrArray) files = NULL;
    bool k1 = false;
    int i = 1;

    if (argc > 1 && !strcmp(argv[1], "-k")) {
        k1 = true;
        i++;
    }
    if (argc != i + 1) {
        bbs_puts(b, "Usage: sx [-k] FILE\n");
        return;
    }
    files = bbs_files(b, 1, argv + i, true);
    if (files->len == 1) {
        bbs_raw(b, true);
        bbs_xmodem_send(b, files, false, k1);
        bbs_raw(b, false);
    } else if (files->len) {
        bbs_puts(b, "XMODEM sends one file: use sb or sz for more\n");
    }
}

static void bbs_cmd_rx(Bbs *b, int argc, char **argv)
{
    if (argc != 2) {
        bbs_puts(b, "Usage: rx FILE\n");
        return;
    }
    if (!bbs_need_root(b)) {
        return;
    }
    bbs_puts(b, "Start the XMODEM upload now, Ctrl-X twice to stop.\n");
    bbs_raw(b, true);
    bbs_xmodem_recv(b, argv[1], false);
    bbs_raw(b, false);
}

static void bbs_cmd_kermit(Bbs *b, int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "-s")) {
        g_autoptr(GPtrArray) files = bbs_files(b, argc - 2, argv + 2, true);

        if (files->len) {
            bbs_puts(b, "Sending: go back to your Kermit and type receive.\n");
            bbs_kermit_send(b, files);
        }
    } else if (argc == 2 && !strcmp(argv[1], "-r")) {
        if (bbs_need_root(b)) {
            bbs_puts(b, "Receiving: go back to your Kermit and type send FILE.\n");
            bbs_kermit_recv(b);
        }
    } else if (argc == 1 || (argc == 2 && !strcmp(argv[1], "-x"))) {
        bbs_puts(b, "Kermit server: go back to your Kermit and use send, get,\n"
                    "remote dir, remote cd, then finish. Ctrl-C twice ends it.\n");
        bbs_kermit_server(b);
    } else {
        bbs_puts(b, "Usage: kermit [-x | -s FILE... | -r]\n");
    }
}

/* telnet [-E] HOST [PORT] */
static void bbs_cmd_telnet(Bbs *b, int argc, char **argv)
{
    bool escape = true;
    int i = 1;

    if (argc > 1 && !strcmp(argv[1], "-E")) {
        escape = false;
        i++;
    }
    if (argc - i < 1 || argc - i > 2) {
        bbs_puts(b, "Usage: telnet [-E] HOST [PORT]\n");
        return;
    }
    if (!b->net) {
        bbs_puts(b, "The network is off (net=off)\n");
        return;
    }
    bbs_telnet(b, argv[i], argc - i == 2 ? argv[i + 1] : "23", escape, false);
}

static void bbs_cmd_ssh(Bbs *b, int argc, char **argv)
{
    if (!b->net) {
        bbs_puts(b, "The network is off (net=off)\n");
        return;
    }
    bbs_ssh(b, argc, argv);
}

static const char *const bbs_flow_names[] = {
    [0] = "none",
    [BBS_FLOW_RTSCTS] = "rts",
    [BBS_FLOW_XONXOFF] = "xon",
    [BBS_FLOW_RTSCTS | BBS_FLOW_XONXOFF] = "both",
};

static void bbs_show_flow(Bbs *b)
{
    static const char *const what[] = {
        [0] = "none",
        [BBS_FLOW_RTSCTS] = "RTS/CTS",
        [BBS_FLOW_XONXOFF] = "XON/XOFF",
        [BBS_FLOW_RTSCTS | BBS_FLOW_XONXOFF] = "RTS/CTS and XON/XOFF",
    };

    bbs_printf(b, "Flow control: %s\n", what[b->flow]);
}

/* flow [none|rts|xon|both] */
static void bbs_cmd_flow(Bbs *b, int argc, char **argv)
{
    if (argc == 2) {
        int i;

        for (i = 0; i < ARRAY_SIZE(bbs_flow_names); i++) {
            if (!g_ascii_strcasecmp(argv[1], bbs_flow_names[i])) {
                break;
            }
        }
        if (i == ARRAY_SIZE(bbs_flow_names)) {
            bbs_puts(b, "Usage: flow [none|rts|xon|both]\n");
            return;
        }
        bbs_set_flow(b, i);
    } else if (argc != 1) {
        bbs_puts(b, "Usage: flow [none|rts|xon|both]\n");
        return;
    }
    bbs_show_flow(b);
}

static void bbs_cmd_bye(Bbs *b, int argc, char **argv)
{
    bbs_puts(b, "Bye.\n");
    b->greeted = false;
    b->prompt = false;
}

static const BbsCmd bbs_cmds[] = {
    { "help",   bbs_cmd_help,   "",                 "this list" },
    { "ls",     bbs_cmd_ls,     "[-l]",             "list the files" },
    { "dir",    bbs_cmd_ls,     "",                 "list the files, with sizes" },
    { "cd",     bbs_cmd_cd,     "[DIR]",            "change the folder" },
    { "pwd",    bbs_cmd_pwd,    "",                 "show the folder" },
    { "cat",    bbs_cmd_cat,    "FILE",             "show a text file" },
    { "type",   bbs_cmd_cat,    NULL,               NULL },
    { "sz",     bbs_cmd_sz,     "FILE...",          "send files with ZMODEM" },
    { "rz",     bbs_cmd_rz,     "",                 "receive files with ZMODEM" },
    { "sb",     bbs_cmd_sz,     "FILE...",          "send files with YMODEM" },
    { "rb",     bbs_cmd_rz,     "",                 "receive files with YMODEM" },
    { "sx",     bbs_cmd_sx,     "[-k] FILE",        "send a file with XMODEM" },
    { "rx",     bbs_cmd_rx,     "FILE",             "receive a file with XMODEM" },
    { "kermit", bbs_cmd_kermit, "[-s FILE...|-r]",  "Kermit server, send or receive" },
    { "telnet", bbs_cmd_telnet, "[-E] HOST [PORT]", "log in to another computer" },
    { "ssh",    bbs_cmd_ssh,    "[-E] [-p PORT] [USER@]HOST", "log in with ssh" },
    { "flow",   bbs_cmd_flow,   "[none|rts|xon|both]", "show or set flow control" },
    { "bye",    bbs_cmd_bye,    "",                 "end the session" },
    { "exit",   bbs_cmd_bye,    NULL,               NULL },
    { "quit",   bbs_cmd_bye,    NULL,               NULL },
    { "logout", bbs_cmd_bye,    NULL,               NULL },
};

static void bbs_cmd_help(Bbs *b, int argc, char **argv)
{
    for (int i = 0; i < ARRAY_SIZE(bbs_cmds); i++) {
        const BbsCmd *c = &bbs_cmds[i];
        g_autofree char *use = NULL;

        if (!c->help) {
            continue;
        }
        use = g_strdup_printf("%s %s", c->name, c->args);
        bbs_printf(b, "  %-32s %s\n", use, c->help);
    }
    bbs_puts(b, "  ATDT HOST[:PORT]                 dial a telnet host, like a modem\n"
                "Ctrl-] leaves telnet and ssh (not with -E). Dropping DTR hangs up.\n");
}

/*
 * Hayes commands, so that terminal programs can dial: ATZ and the like
 * answer OK, ATD HOST[:PORT] dials a telnet host, ATD alone (or ATD
 * LEMU) gives this command line. Flow control: AT&K0 none, &K3 RTS/CTS,
 * &K4 XON/XOFF, &K6 both; \Q0, \Q1 and \Q3 the same. ATZ and AT&F set
 * it back, AT&V shows it.
 */
static void bbs_at(Bbs *b, const char *cmd)
{
    const char *p = cmd, *d = NULL;
    g_autofree char *host = NULL;
    bool info = false, show = false;
    char *port;

    while (*p) {
        char pre = 0, c = g_ascii_toupper(*p++);
        int num = 0;

        if (c == '&' || c == '\\' || c == '%') {
            pre = c;
            c = g_ascii_toupper(*p);
            if (*p) {
                p++;
            }
        } else if (c == '+') {
            /* An extended command: to the next ; */
            while (*p && *p++ != ';') {
                /* skip */
            }
            continue;
        } else if (c == 'D') {
            d = p;
            break;
        } else if (c == 'S') {
            /* S7=45, S0? */
            while (g_ascii_isdigit(*p)) {
                p++;
            }
            if (*p == '?') {
                p++;
            } else if (*p == '=') {
                p++;
                while (g_ascii_isdigit(*p)) {
                    p++;
                }
            }
            continue;
        }
        while (g_ascii_isdigit(*p)) {
            num = num * 10 + (*p++ - '0');
        }
        if ((!pre && c == 'Z') || (pre == '&' && c == 'F')) {
            bbs_set_flow(b, b->flow_opt);
        } else if (!pre && c == 'I') {
            info = num == 0;
        } else if (pre == '&' && c == 'V') {
            show = true;
        } else if ((pre == '&' && c == 'K') || (pre == '\\' && c == 'Q')) {
            static const int8_t k[] = {
                0, -1, -1, BBS_FLOW_RTSCTS, BBS_FLOW_XONXOFF,
                BBS_FLOW_XONXOFF, BBS_FLOW_RTSCTS | BBS_FLOW_XONXOFF,
            };
            static const int8_t q[] = {
                0, BBS_FLOW_XONXOFF, -1, BBS_FLOW_RTSCTS,
            };
            int f = -1;

            if (pre == '&' && num < ARRAY_SIZE(k)) {
                f = k[num];
            } else if (pre == '\\' && num < ARRAY_SIZE(q)) {
                f = q[num];
            }
            if (f < 0) {
                bbs_puts(b, "ERROR\n");
                return;
            }
            bbs_set_flow(b, f);
        }
    }
    if (!d) {
        if (info) {
            bbs_puts(b, "LEMU BBS\n");
        }
        if (show) {
            bbs_show_flow(b);
        }
        bbs_puts(b, "OK\n");
        return;
    }
    while (*d == 'T' || *d == 't' || *d == 'P' || *d == 'p' ||
           *d == 'W' || *d == 'w' || *d == ' ' || *d == ',') {
        d++;
    }
    host = g_strstrip(g_strdup(d));
    if (!host[0] || !g_ascii_strcasecmp(host, "lemu") ||
        !g_ascii_strcasecmp(host, "bbs")) {
        bbs_puts(b, "CONNECT\n");
        bbs_greet(b);
        return;
    }
    if (!b->net) {
        bbs_puts(b, "NO CARRIER\n");
        return;
    }
    port = strrchr(host, ':');
    if (!port) {
        port = strchr(host, ' ');
    }
    if (port) {
        *port++ = 0;
        g_strstrip(port);
    }
    bbs_telnet(b, host, port && *port ? port : "23", false, true);
}

static void bbs_execute(Bbs *b, char *line)
{
    char *argv[64];
    int argc;

    g_strstrip(line);
    if (line[0] == '+') {
        /*
         * A terminal program's escape to command mode, as in "+++ATH":
         * we are in command mode already.
         */
        while (*line == '+') {
            line++;
        }
        g_strstrip(line);
        if (!line[0]) {
            return;
        }
    }
    if (!line[0]) {
        if (!b->greeted) {
            bbs_greet(b);
        }
        return;
    }
    if (!g_ascii_strncasecmp(line, "AT", 2)) {
        bbs_at(b, line + 2);
        return;
    }
    if (line[0] == '?') {
        bbs_cmd_help(b, 0, NULL);
        return;
    }
    argc = bbs_split(line, argv, ARRAY_SIZE(argv));
    for (int i = 0; i < ARRAY_SIZE(bbs_cmds); i++) {
        if (!g_ascii_strcasecmp(argv[0], bbs_cmds[i].name)) {
            bbs_cmds[i].fn(b, argc, argv);
            return;
        }
    }
    bbs_printf(b, "%s: unknown command, try help\n", argv[0]);
}

void bbs_main(Bbs *b)
{
    char line[BBS_LINE_MAX];

    b->cwd = g_strdup("");
    for (;;) {
        int n;

        if (b->dead) {
            if (b->dead == BBS_QUIT) {
                return;
            }
            /* The guest hung up: the next call starts afresh */
            b->ops->reset(b->opaque);
            b->dead = 0;
            b->ipos = b->ilen = b->nback = 0;
            b->greeted = b->prompt = b->last_cr = false;
            g_free(b->cwd);
            b->cwd = g_strdup("");
            bbs_set_flow(b, b->flow_opt);
        }
        if (b->prompt) {
            bbs_puts(b, "lemu> ");
        }
        b->prompt = true;
        n = bbs_readline(b, line, sizeof(line), true);
        switch (n) {
        case BBS_AUTO_ZMODEM:
            bbs_zmodem_recv(b);
            break;
        case BBS_AUTO_KERMIT:
            bbs_kermit_server(b);
            break;
        case BBS_INTR:
            break;
        default:
            if (n >= 0) {
                bbs_execute(b, line);
            }
            break;
        }
    }
}
