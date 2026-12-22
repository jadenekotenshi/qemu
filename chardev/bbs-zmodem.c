/*
 * LEMU BBS: ZMODEM
 *
 * Chuck Forsberg's ZMODEM, as in his 1988 paper and lrzsz: headers in
 * hex or binary with a CRC-16 or CRC-32, data streamed in subpackets,
 * and the receiver's ZRPOS to resume after an error. No compression,
 * no encryption, no remote commands.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "bbs.h"

#define ZPAD        '*'
#define ZDLE        0x18
#define ZBIN        'A'
#define ZHEX        'B'
#define ZBIN32      'C'
#define XON         0x11

/* Frame types */
enum {
    ZRQINIT, ZRINIT, ZSINIT, ZACK, ZFILE, ZSKIP, ZNAK, ZABORT, ZFIN,
    ZRPOS, ZDATA, ZEOF, ZFERR, ZCRC, ZCHALLENGE, ZCOMPL, ZCAN, ZFREECNT,
    ZCOMMAND, ZSTDERR,
};

/* Subpacket ends */
#define ZCRCE       'h'         /* end of frame, a header follows */
#define ZCRCG       'i'         /* more data follows, no answer */
#define ZCRCQ       'j'         /* more data follows, ZACK wanted */
#define ZCRCW       'k'         /* end of frame, ZACK wanted */
#define ZRUB0       'l'
#define ZRUB1       'm'

/* ZRINIT flags, in ZF0 */
#define CANFDX      0x01
#define CANOVIO     0x02
#define CANFC32     0x20
#define ESCCTL      0x40

/* ZFILE conversion, in ZF0 */
#define ZCBIN       1

/* What the readers return besides bytes and frame types */
#define Z_GOT       0x100       /* | the subpacket end */
#define Z_CANCEL    (-100)      /* five CANs */
#define Z_BAD       (-101)      /* bad CRC or format */

#define Z_HDR_MS    10000
#define Z_START_MS  60000       /* for the guest to start its side */
#define Z_RETRIES   10
#define Z_SUBPACKET 1024
#define Z_MAXDATA   8192        /* the longest subpacket we take */

typedef struct Zm {
    Bbs *b;
    uint8_t hdr[4];             /* of the last header: ZP0..ZP3 */
    bool rx32;                  /* it came with a CRC-32 */
    bool tx32;                  /* we send CRC-32 */
    bool escctl;                /* escape all control characters */
    uint8_t last;               /* the last byte sent */
    uint8_t obuf[2048];
    int olen;
} Zm;

static void z_flush(Zm *z)
{
    if (z->olen) {
        bbs_write(z->b, z->obuf, z->olen);
        z->olen = 0;
    }
}

static void z_put(Zm *z, uint8_t c)
{
    if (z->olen == sizeof(z->obuf)) {
        z_flush(z);
    }
    z->obuf[z->olen++] = c;
    z->last = c;
}

/* A byte with ZDLE escapes where the line might eat it */
static void z_send(Zm *z, uint8_t c)
{
    bool esc;

    switch (c) {
    case ZDLE:
    case 0x10: case 0x11: case 0x13:
    case 0x90: case 0x91: case 0x93:
        esc = true;
        break;
    case 0x0d: case 0x8d:
        /* "@ CR" logs some systems out */
        esc = z->escctl || (z->last & 0x7f) == '@';
        break;
    default:
        esc = z->escctl && !(c & 0x60);
        break;
    }
    if (esc) {
        z_put(z, ZDLE);
        c ^= 0x40;
    }
    z_put(z, c);
}

static void z_hex(Zm *z, uint8_t c)
{
    static const char digits[] = "0123456789abcdef";

    z_put(z, digits[c >> 4]);
    z_put(z, digits[c & 15]);
}

static void z_stohdr(uint8_t *hdr, uint32_t pos)
{
    hdr[0] = pos;
    hdr[1] = pos >> 8;
    hdr[2] = pos >> 16;
    hdr[3] = pos >> 24;
}

static uint32_t z_rclhdr(const uint8_t *hdr)
{
    return hdr[0] | hdr[1] << 8 | hdr[2] << 16 | (uint32_t)hdr[3] << 24;
}

static void z_hex_header(Zm *z, int type, uint32_t pos)
{
    uint8_t h[5] = { type };
    uint16_t crc;

    z_stohdr(h + 1, pos);
    crc = bbs_crc16(0, h, 5);
    z_put(z, ZPAD);
    z_put(z, ZPAD);
    z_put(z, ZDLE);
    z_put(z, ZHEX);
    for (int i = 0; i < 5; i++) {
        z_hex(z, h[i]);
    }
    z_hex(z, crc >> 8);
    z_hex(z, crc);
    z_put(z, '\r');
    z_put(z, 0x8a);
    if (type != ZFIN && type != ZACK) {
        z_put(z, XON);
    }
    z_flush(z);
}

static void z_bin_header(Zm *z, int type, const uint8_t *hdr4)
{
    uint8_t h[5] = { type, hdr4[0], hdr4[1], hdr4[2], hdr4[3] };

    z_put(z, ZPAD);
    z_put(z, ZDLE);
    if (z->tx32) {
        uint32_t crc = ~bbs_crc32(0xffffffff, h, 5);

        z_put(z, ZBIN32);
        for (int i = 0; i < 5; i++) {
            z_send(z, h[i]);
        }
        for (int i = 0; i < 4; i++) {
            z_send(z, crc >> (8 * i));
        }
    } else {
        uint16_t crc = bbs_crc16(0, h, 5);

        z_put(z, ZBIN);
        for (int i = 0; i < 5; i++) {
            z_send(z, h[i]);
        }
        z_send(z, crc >> 8);
        z_send(z, crc);
    }
}

static void z_data(Zm *z, const uint8_t *buf, int len, uint8_t end)
{
    for (int i = 0; i < len; i++) {
        z_send(z, buf[i]);
    }
    z_put(z, ZDLE);
    z_put(z, end);
    if (z->tx32) {
        uint32_t crc = bbs_crc32(0xffffffff, buf, len);

        crc = ~bbs_crc32(crc, &end, 1);
        for (int i = 0; i < 4; i++) {
            z_send(z, crc >> (8 * i));
        }
    } else {
        uint16_t crc = bbs_crc16(bbs_crc16(0, buf, len), &end, 1);

        z_send(z, crc >> 8);
        z_send(z, crc);
    }
    if (end == ZCRCW) {
        z_put(z, XON);
        z_flush(z);
    }
}

/* Cancel: the sequence lrzsz sends */
static void z_cancel(Zm *z)
{
    static const uint8_t can[] = {
        ZDLE, ZDLE, ZDLE, ZDLE, ZDLE, ZDLE, ZDLE, ZDLE, ZDLE, ZDLE,
        8, 8, 8, 8, 8, 8, 8, 8, 8, 8
    };

    z->olen = 0;
    bbs_drop_output(z->b);
    bbs_write(z->b, can, sizeof(can));
}

/* A byte, without XON and XOFF, which flow control may have put in */
static int z_getc(Zm *z, int ms)
{
    for (;;) {
        int c = bbs_getc(z->b, ms);

        if (c < 0) {
            return c;
        }
        if ((c & 0x7f) != XON && (c & 0x7f) != 0x13) {
            return c;
        }
    }
}

/* A byte of a binary header or subpacket, ZDLE escapes undone */
static int z_dlread(Zm *z, int ms)
{
    int c = z_getc(z, ms);

    if (c != ZDLE) {
        return c;
    }
    for (int cans = 1;;) {
        c = z_getc(z, ms);
        if (c < 0) {
            return c;
        }
        if (c != ZDLE) {
            break;
        }
        if (++cans >= 5) {
            return Z_CANCEL;
        }
    }
    switch (c) {
    case ZCRCE:
    case ZCRCG:
    case ZCRCQ:
    case ZCRCW:
        return c | Z_GOT;
    case ZRUB0:
        return 0x7f;
    case ZRUB1:
        return 0xff;
    default:
        if ((c & 0x60) == 0x40) {
            return c ^ 0x40;
        }
        return Z_BAD;
    }
}

static int z_hexbyte(Zm *z, int ms)
{
    int v = 0;

    for (int i = 0; i < 2; i++) {
        int c = z_getc(z, ms);

        if (c < 0) {
            return c;
        }
        c &= 0x7f;
        if (c >= '0' && c <= '9') {
            v = v << 4 | (c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v = v << 4 | (c - 'a' + 10);
        } else {
            return Z_BAD;
        }
    }
    return v;
}

/*
 * Read a header: returns its frame type, with ZP0..ZP3 in z->hdr, or
 * BBS_TIMEOUT, Z_CANCEL, Z_BAD or a hangup. Skips what comes before it,
 * for up to three times @ms.
 */
static int z_header(Zm *z, int ms)
{
    int64_t end = bbs_now_ms() + 3 * (int64_t)ms;
    uint8_t h[9];
    int c, cans = 0, fmt, n;

    for (;;) {
        if (bbs_now_ms() > end) {
            return BBS_TIMEOUT;
        }
        c = z_getc(z, ms);
        if (c < 0) {
            return c;
        }
        if (c == ZDLE) {
            if (++cans >= 5) {
                return Z_CANCEL;
            }
            continue;
        }
        cans = 0;
        if ((c & 0x7f) != ZPAD) {
            continue;
        }
        do {
            c = z_getc(z, ms);
        } while ((c & 0x7f) == ZPAD);
        if (c < 0) {
            return c;
        }
        if (c != ZDLE) {
            continue;
        }
        fmt = z_getc(z, ms);
        if (fmt < 0) {
            return fmt;
        }
        fmt &= 0x7f;
        if (fmt == ZBIN || fmt == ZBIN32 || fmt == ZHEX) {
            break;
        }
    }

    if (fmt == ZHEX) {
        for (int i = 0; i < 7; i++) {
            c = z_hexbyte(z, ms);
            if (c < 0) {
                return c;
            }
            h[i] = c;
        }
        if (bbs_crc16(0, h, 7)) {
            return Z_BAD;
        }
        /* CR LF (and an XON) end it */
        c = z_getc(z, 100);
        if ((c & 0x7f) == '\r') {
            c = z_getc(z, 100);
            if (c >= 0 && (c & 0x7f) != '\n') {
                bbs_unget(z->b, (uint8_t *)&(uint8_t){ c }, 1);
            }
        } else if (c >= 0) {
            bbs_unget(z->b, (uint8_t *)&(uint8_t){ c }, 1);
        }
        z->rx32 = false;
    } else {
        n = fmt == ZBIN32 ? 9 : 7;
        for (int i = 0; i < n; i++) {
            c = z_dlread(z, ms);
            if (c < 0) {
                return c;
            }
            if (c & Z_GOT) {
                return Z_BAD;
            }
            h[i] = c;
        }
        if (fmt == ZBIN32) {
            if (bbs_crc32(0xffffffff, h, 9) != 0xdebb20e3) {
                return Z_BAD;
            }
        } else if (bbs_crc16(0, h, 7)) {
            return Z_BAD;
        }
        z->rx32 = fmt == ZBIN32;
    }
    memcpy(z->hdr, h + 1, 4);
    return h[0];
}

/*
 * Read a data subpacket: returns its end (ZCRCE..ZCRCW) with the data in
 * @buf and its length in @len, or an error.
 */
static int z_subpacket(Zm *z, uint8_t *buf, int max, int *len)
{
    uint8_t crc[4];
    int c, n = 0, end;

    for (;;) {
        c = z_dlread(z, Z_HDR_MS);
        if (c < 0) {
            return c;
        }
        if (c & Z_GOT) {
            break;
        }
        if (n == max) {
            return Z_BAD;
        }
        buf[n++] = c;
    }
    end = c & 0xff;
    for (int i = 0; i < (z->rx32 ? 4 : 2); i++) {
        c = z_dlread(z, Z_HDR_MS);
        if (c < 0) {
            return c;
        }
        if (c & Z_GOT) {
            return Z_BAD;
        }
        crc[i] = c;
    }
    if (z->rx32) {
        uint32_t r = bbs_crc32(0xffffffff, buf, n);
        uint8_t e = end;

        r = bbs_crc32(r, &e, 1);
        if (bbs_crc32(r, crc, 4) != 0xdebb20e3) {
            return Z_BAD;
        }
    } else {
        uint8_t e = end;
        uint16_t r = bbs_crc16(bbs_crc16(0, buf, n), &e, 1);

        if (bbs_crc16(r, crc, 2)) {
            return Z_BAD;
        }
    }
    *len = n;
    return end;
}

/* Receive */

static const char *z_err(int r)
{
    switch (r) {
    case Z_CANCEL:
        return "cancelled";
    case BBS_TIMEOUT:
        return "no answer";
    case BBS_ESCAPE:
        return "stopped";
    default:
        return "too many errors";
    }
}

static void z_send_rinit(Zm *z)
{
    uint8_t h[4] = { 0, 0, 0, CANFDX | CANOVIO | CANFC32 };

    z_hex_header(z, ZRINIT, z_rclhdr(h));
}

/*
 * One file, after its ZFILE: returns 0 when it is in, or an error.
 * @info is the ZFILE subpacket: name, NUL, "size mtime mode ...".
 */
static int z_recv_file(Zm *z, uint8_t *buf, int len, int64_t *total,
                       char **err)
{
    unsigned long long size = 0;
    unsigned long mtime = 0;
    int64_t want = -1;
    uint32_t pos = 0;
    BbsUpload *u;
    const char *info;
    int errors = 0;

    buf[len] = 0;
    info = (char *)buf + strlen((char *)buf) + 1;
    if (info < (char *)buf + len && sscanf(info, "%llu %lo", &size,
                                           &mtime) >= 1) {
        want = size;
    }
    u = bbs_upload_open(z->b, (char *)buf, err);
    if (!u) {
        z_hex_header(z, ZSKIP, 0);
        return 0;
    }
    z_hex_header(z, ZRPOS, 0);

    for (;;) {
        int t = z_header(z, Z_HDR_MS);
        int end = 0, n;

        switch (t) {
        case ZDATA:
            if (z_rclhdr(z->hdr) != pos) {
                if (++errors > Z_RETRIES) {
                    goto fail;
                }
                z_hex_header(z, ZRPOS, pos);
                break;
            }
            for (;;) {
                end = z_subpacket(z, buf, Z_MAXDATA, &n);
                if (end < 0) {
                    t = end;
                    break;
                }
                if (!bbs_upload_write(u, buf, n)) {
                    *err = g_strdup_printf("%s: %s", u->name,
                                           g_strerror(errno));
                    z_cancel(z);
                    bbs_upload_close(u, false, -1, 0);
                    return Z_CANCEL;
                }
                pos += n;
                errors = 0;
                if (end == ZCRCW || end == ZCRCQ) {
                    z_hex_header(z, ZACK, pos);
                }
                if (end == ZCRCW || end == ZCRCE) {
                    break;
                }
            }
            if (end >= 0) {
                break;
            }
            /* fall through */
        case Z_BAD:
        case BBS_TIMEOUT:
            if (t == Z_CANCEL || bbs_stop(t)) {
                goto fail_t;
            }
            if (++errors > Z_RETRIES) {
                goto fail;
            }
            /* The header reader skips the rest of the stream */
            z_hex_header(z, ZRPOS, pos);
            break;
        case ZEOF:
            if (z_rclhdr(z->hdr) != pos) {
                /* An old ZEOF: the data comes again after our ZRPOS */
                break;
            }
            *total += pos;
            if (!bbs_upload_close(u, true, want >= 0 && want < pos ?
                                  want : -1, mtime)) {
                *err = g_strdup("could not save the file");
            }
            return 0;
        case ZFILE:
            /* It missed our ZRPOS */
            z_subpacket(z, buf, Z_MAXDATA, &n);
            z_hex_header(z, ZRPOS, pos);
            break;
        case ZFIN:
        case ZABORT:
        case Z_CANCEL:
        default:
            if (t < 0 || t == ZFIN || t == ZABORT) {
                goto fail_t;
            }
            break;
        }
        continue;
fail_t:
        if (t != Z_CANCEL && !bbs_gone(t)) {
            z_cancel(z);
        }
        bbs_upload_close(u, false, -1, 0);
        return t < 0 ? t : Z_CANCEL;
    }
fail:
    z_cancel(z);
    bbs_upload_close(u, false, -1, 0);
    return Z_BAD;
}

void bbs_zmodem_recv(Bbs *b)
{
    Zm z = { .b = b };
    g_autofree uint8_t *buf = g_malloc(Z_MAXDATA + 1);
    g_autofree char *err = NULL;
    int64_t start = bbs_now_ms(), total = 0;
    int files = 0, r = 0, errors = 0;
    bool send_init = true;

    for (;;) {
        int t, n;

        if (send_init) {
            z_send_rinit(&z);
        }
        send_init = true;
        t = z_header(&z, 5000);
        switch (t) {
        case ZRQINIT:
            continue;
        case ZSINIT:
            z_subpacket(&z, buf, Z_MAXDATA, &n);
            z_hex_header(&z, ZACK, 1);
            send_init = false;
            continue;
        case ZFILE:
            t = z_subpacket(&z, buf, Z_MAXDATA, &n);
            if (t < 0) {
                if (bbs_stop(t) || t == Z_CANCEL) {
                    r = t;
                    goto out;
                }
                z_hex_header(&z, ZNAK, 0);
                send_init = false;
                continue;
            }
            g_clear_pointer(&err, g_free);
            r = z_recv_file(&z, buf, n, &total, &err);
            if (r < 0) {
                goto out;
            }
            if (!err) {
                files++;
            }
            errors = 0;
            continue;
        case ZFIN:
            z_hex_header(&z, ZFIN, 0);
            /* "OO", over and out */
            bbs_getc(b, 1000);
            bbs_getc(b, 200);
            goto out;
        case ZFREECNT:
            z_hex_header(&z, ZACK, 0xffffffff);
            send_init = false;
            continue;
        case ZCOMMAND:
            /* Never: the guest runs no host commands */
            z_subpacket(&z, buf, Z_MAXDATA, &n);
            z_hex_header(&z, ZCOMPL, 1);
            send_init = false;
            continue;
        case Z_CANCEL:
            r = t;
            goto out;
        default:
            if (bbs_stop(t)) {
                r = t;
                goto out;
            }
            if (bbs_now_ms() - start > (files ? 30000 : Z_START_MS) ||
                (t == Z_BAD && ++errors > Z_RETRIES)) {
                r = t;
                z_cancel(&z);
                goto out;
            }
            continue;
        }
    }
out:
    if (r == BBS_ESCAPE) {
        z_cancel(&z);
    }
    bbs_purge(b, 500);
    if (err) {
        bbs_printf(b, "\nrz: %s\n", err);
    }
    if (r < 0) {
        bbs_printf(b, "\nrz: %s, %d file(s) received\n", z_err(r), files);
    } else {
        bbs_printf(b, "\nrz: %d file(s), %" PRId64 " bytes received\n",
                   files, total);
    }
}

/* Send */

/* Wait for the receiver's ZRINIT */
static int z_get_rinit(Zm *z, int ms)
{
    int64_t end = bbs_now_ms() + ms;

    for (;;) {
        int t = z_header(z, 5000);

        switch (t) {
        case ZRINIT:
            z->tx32 = z->hdr[3] & CANFC32;
            z->escctl = z->hdr[3] & ESCCTL;
            return 0;
        case ZCHALLENGE:
            z_hex_header(z, ZACK, z_rclhdr(z->hdr));
            continue;
        case Z_CANCEL:
        case ZABORT:
        case ZFIN:
            return Z_CANCEL;
        default:
            if (bbs_stop(t)) {
                return t;
            }
            if (bbs_now_ms() > end) {
                return BBS_TIMEOUT;
            }
            if (t == BBS_TIMEOUT) {
                z_hex_header(z, ZRQINIT, 0);
            }
            continue;
        }
    }
}

/* CRC-32 of a file's first @len bytes, for ZCRC */
static uint32_t z_file_crc(FILE *f, uint32_t len)
{
    uint8_t buf[4096];
    uint32_t crc = 0xffffffff;
    size_t n;

    fseek(f, 0, SEEK_SET);
    while (len && (n = fread(buf, 1, MIN(len, sizeof(buf)), f)) > 0) {
        crc = bbs_crc32(crc, buf, n);
        len -= n;
    }
    return ~crc;
}

/* Returns 0 when sent, 1 when the receiver skipped it, or an error */
static int z_send_file(Zm *z, BbsFile *bf, int left, int64_t left_bytes,
                       int64_t *total)
{
    g_autofree uint8_t *buf = g_malloc(Z_SUBPACKET);
    uint8_t info[1024];
    uint8_t hdr[4] = { 0, 0, 0, ZCBIN };
    uint32_t pos = 0;
    int n, t, tries = 0, stale = 0;
    uint32_t last_err = 0;
    FILE *f = g_fopen(bf->path, "rb");

    if (!f) {
        return 1;
    }
    n = snprintf((char *)info, sizeof(info), "%s", bf->name) + 1;
    n += snprintf((char *)info + n, sizeof(info) - n,
                  "%" PRId64 " %" PRIo64 " 100644 0 %d %" PRId64,
                  bf->size, bf->mtime, left, left_bytes) + 1;

    /* ZFILE until the receiver says where to start */
    for (;;) {
        if (++tries > Z_RETRIES) {
            fclose(f);
            return BBS_TIMEOUT;
        }
        z_bin_header(z, ZFILE, hdr);
        z_data(z, info, n, ZCRCW);
again:
        t = z_header(z, Z_HDR_MS);
        switch (t) {
        case ZRPOS:
            pos = z_rclhdr(z->hdr);
            goto data;
        case ZSKIP:
            fclose(f);
            return 1;
        case ZCRC:
            z_hex_header(z, ZCRC, z_file_crc(f, z_rclhdr(z->hdr)));
            goto again;
        case ZRINIT:
            /* Often a second ZRINIT, sent before our ZFILE came */
            if (++stale < 3) {
                goto again;
            }
            stale = 0;
            continue;
        case ZNAK:
        case BBS_TIMEOUT:
        case Z_BAD:
            continue;
        default:
            fclose(f);
            return t < 0 ? t : Z_CANCEL;
        }
    }

data:
    for (tries = 0; tries < Z_RETRIES; tries++) {
        bool eof = false;

        /* Count only the errors that make no headway */
        if (pos > last_err) {
            tries = 0;
        }
        last_err = pos;

        if (fseek(f, pos, SEEK_SET) < 0) {
            break;
        }
        z_stohdr(hdr, pos);
        z_bin_header(z, ZDATA, hdr);
        while (!eof) {
            size_t len = fread(buf, 1, Z_SUBPACKET, f);
            int c;

            eof = pos + len >= bf->size || len < Z_SUBPACKET;
            z_data(z, buf, len, eof ? ZCRCE : ZCRCG);
            pos += len;
            if (eof) {
                break;
            }
            /*
             * Anything from the receiver while we stream? Read all of
             * it: receivers send many XON/XOFF bytes before a header.
             */
            do {
                c = bbs_getc(z->b, 0);
            } while (c >= 0 && (c & 0x7f) != ZPAD && c != ZDLE);
            if (c == BBS_TIMEOUT) {
                continue;
            }
            if (c < 0) {
                fclose(f);
                return c;
            }
            bbs_unget(z->b, (uint8_t *)&(uint8_t){ c }, 1);
            t = z_header(z, 2000);
            if (t == ZRPOS) {
                /* Throw away what is queued and go back */
                z->olen = 0;
                bbs_drop_output(z->b);
                pos = z_rclhdr(z->hdr);
                goto resend;
            }
            if (t == ZSKIP) {
                fclose(f);
                return 1;
            }
            if (t == Z_CANCEL || t == ZABORT || t == ZFIN ||
                bbs_stop(t)) {
                fclose(f);
                return t < 0 ? t : Z_CANCEL;
            }
            /* ZACK and noise: stream on */
        }

        for (int eofs = 0; eofs < Z_RETRIES; eofs++) {
            z_stohdr(hdr, pos);
            z_bin_header(z, ZEOF, hdr);
            z_flush(z);
            t = z_header(z, Z_HDR_MS);
            if (t == ZRINIT) {
                fclose(f);
                *total += bf->size;
                return 0;
            }
            if (t == ZRPOS) {
                pos = z_rclhdr(z->hdr);
                goto resend;
            }
            if (t == ZSKIP) {
                fclose(f);
                return 1;
            }
            if (t == Z_CANCEL || t == ZABORT || t == ZFIN ||
                bbs_stop(t)) {
                fclose(f);
                return t < 0 ? t : Z_CANCEL;
            }
        }
        break;
resend:
        continue;
    }
    fclose(f);
    return Z_BAD;
}

void bbs_zmodem_send(Bbs *b, GPtrArray *files)
{
    Zm z = { .b = b };
    int64_t total = 0, left_bytes = 0;
    int sent = 0, r;

    for (int i = 0; i < files->len; i++) {
        left_bytes += ((BbsFile *)files->pdata[i])->size;
    }
    bbs_puts(b, "sz: starting the ZMODEM download, Ctrl-X five times to stop.\n");
    z_hex_header(&z, ZRQINIT, 0);
    r = z_get_rinit(&z, Z_START_MS);

    for (int i = 0; i < files->len && r >= 0; i++) {
        BbsFile *bf = files->pdata[i];

        r = z_send_file(&z, bf, files->len - i, left_bytes, &total);
        left_bytes -= bf->size;
        if (r == 0) {
            sent++;
        }
    }
    if (r >= 0) {
        z_hex_header(&z, ZFIN, 0);
        for (int tries = 0; tries < 3; ) {
            int t = z_header(&z, 3000);

            if (t == ZFIN) {
                bbs_write(b, "OO", 2);
                break;
            }
            if (bbs_stop(t) || t == Z_CANCEL) {
                break;
            }
            if (t == BBS_TIMEOUT || t == Z_BAD) {
                tries++;
                z_hex_header(&z, ZFIN, 0);
            }
            /* An old ZRINIT: wait on */
        }
    } else if (r != Z_CANCEL && r != BBS_HANGUP && r != BBS_QUIT) {
        z_cancel(&z);
    }
    bbs_purge(b, 500);
    if (r < 0) {
        bbs_printf(b, "\nsz: %s, %d file(s) sent\n", z_err(r), sent);
    } else {
        bbs_printf(b, "\nsz: %d file(s), %" PRId64 " bytes sent\n",
                   sent, total);
    }
}
