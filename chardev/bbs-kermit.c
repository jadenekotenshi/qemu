/*
 * LEMU BBS: Kermit
 *
 * The Kermit protocol as in Frank da Cruz's "Kermit, A File Transfer
 * Protocol": send, receive and a server (send, get, remote dir, remote
 * cd, remote type, finish, bye). Control and 8th-bit prefixing, repeat
 * counts, block checks 1 to 3, long packets and file attributes. No
 * sliding windows, no host commands.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/crc-ccitt.h"
#include "bbs.h"

#define K_SOH       0x01
#define tochar(x)   ((uint8_t)((x) + 32))
#define unchar(x)   ((int)(x) - 32)
#define ctl(x)      ((x) ^ 64)

#define K_MAXL      94
#define K_MAXLX     9024        /* longest long packet we take */
#define K_RETRIES   10
#define K_START_MS  60000       /* for the guest to start its side */

#define K_BAD       (-100)      /* a damaged packet */
#define K_INTR      (-101)      /* Ctrl-C twice at the server */
#define K_ERROR     (-102)      /* the other side sent an E packet */

typedef struct Km {
    Bbs *b;

    /* The other side's wishes */
    int maxl;                   /* longest packet it takes */
    int time;                   /* seconds before it wants a resend */
    int npad;
    uint8_t padc;
    uint8_t eol;
    uint8_t qctl;               /* its control prefix */
    uint8_t qbin;               /* 8th-bit prefix in use, or 0 */
    uint8_t rept;               /* repeat prefix in use, or 0 */
    int chkt;                   /* block check type in use */
    int chkt_next;              /* the agreed one, after the S exchange */
    bool attr;
    bool parity;

    /* Packets */
    int seq;
    uint8_t *rbuf;              /* the packet that came, from LEN on */
    uint8_t *rdata;
    int rlen, rseq;
    uint8_t *sbuf;              /* the last packet sent, for resends */
    int slen;
    uint8_t *dec;               /* decoded data */

    char *msg;
    int files;
    int64_t total;
} Km;

static void k_defaults(Km *k)
{
    k->maxl = 80;
    k->time = 10;
    k->npad = 0;
    k->padc = 0;
    k->eol = '\r';
    k->qctl = '#';
    k->qbin = 0;
    k->rept = 0;
    k->chkt = k->chkt_next = 1;
    k->attr = false;
}

static bool k_prefix(int c)
{
    return (c >= 33 && c <= 62) || (c >= 96 && c <= 126);
}

static uint8_t k_chk1(const uint8_t *p, int n)
{
    unsigned s = 0;

    for (int i = 0; i < n; i++) {
        s += p[i];
    }
    return tochar((s + ((s & 0xc0) >> 6)) & 63);
}

/* The block check of @p[0..n) into @out: returns its length */
static int k_chk(const uint8_t *p, int n, int type, uint8_t *out)
{
    unsigned s = 0;
    uint16_t crc;

    switch (type) {
    case 2:
        for (int i = 0; i < n; i++) {
            s += p[i];
        }
        out[0] = tochar((s >> 6) & 63);
        out[1] = tochar(s & 63);
        return 2;
    case 3:
        crc = crc_ccitt(0, p, n);
        out[0] = tochar((crc >> 12) & 15);
        out[1] = tochar((crc >> 6) & 63);
        out[2] = tochar(crc & 63);
        return 3;
    default:
        out[0] = k_chk1(p, n);
        return 1;
    }
}

static void k_send(Km *k, int type, int seq, const uint8_t *data, int len)
{
    uint8_t *p = k->sbuf;
    int n = 0, start;

    for (int i = 0; i < k->npad; i++) {
        p[n++] = k->padc;
    }
    p[n++] = K_SOH;
    start = n;
    if (len + 2 + k->chkt <= K_MAXL) {
        p[n++] = tochar(len + 2 + k->chkt);
        p[n++] = tochar(seq & 63);
        p[n++] = type;
    } else {
        int x = len + k->chkt;

        p[n++] = tochar(0);
        p[n++] = tochar(seq & 63);
        p[n++] = type;
        p[n++] = tochar(x / 95);
        p[n++] = tochar(x % 95);
        p[n] = k_chk1(p + start, 5);
        n++;
    }
    memcpy(p + n, data, len);
    n += len;
    n += k_chk(p + start, n - start, k->chkt, p + n);
    p[n++] = k->eol;
    k->slen = n;
    bbs_write(k->b, p, n);
}

static void k_resend(Km *k)
{
    bbs_write(k->b, k->sbuf, k->slen);
}

/*
 * Receive a packet: returns its type, with its number in k->rseq and its
 * data in k->rdata, k->rlen; or BBS_TIMEOUT, K_BAD, K_INTR or a hangup.
 * @ms < 0 waits for ever.
 */
static int k_recv(Km *k, int ms, bool server)
{
    int64_t end = ms >= 0 ? bbs_now_ms() + ms : 0;
    uint8_t *p = k->rbuf;
    int c, n, len, hdr, cl, ctrlc = 0;
    bool parity;

    for (;;) {
        int left = ms < 0 ? -1 : (int)(end - bbs_now_ms());

        if (ms >= 0 && left <= 0) {
            return BBS_TIMEOUT;
        }
        c = bbs_getc(k->b, left);
        if (c < 0) {
            return c;
        }
        if ((c & 0x7f) == K_SOH) {
            break;
        }
        if (server && (c & 0x7f) == 3) {
            if (++ctrlc >= 2) {
                return K_INTR;
            }
        } else {
            ctrlc = 0;
        }
    }

restart:
    n = 0;
    parity = false;
    hdr = 3;
    for (int want = 3; n < want; ) {
        c = bbs_getc(k->b, 2000);
        if (c < 0) {
            return c == BBS_TIMEOUT ? K_BAD : c;
        }
        if (c & 0x80) {
            parity = true;
        }
        c &= 0x7f;
        if (c == K_SOH) {
            goto restart;
        }
        p[n++] = c;
        if (n == 3 && unchar(p[0]) == 0) {
            want = hdr = 6;
        }
    }
    if (hdr == 6) {
        if (p[5] != k_chk1(p, 5)) {
            return K_BAD;
        }
        len = unchar(p[3]) * 95 + unchar(p[4]);
    } else {
        len = unchar(p[0]) - 2;
    }
    if (len < 1 || len > K_MAXLX + 3) {
        return K_BAD;
    }
    for (int i = 0; i < len; i++) {
        c = bbs_getc(k->b, 2000);
        if (c < 0) {
            return c == BBS_TIMEOUT ? K_BAD : c;
        }
        if (parity) {
            c &= 0x7f;
        }
        if (c == K_SOH) {
            goto restart;
        }
        p[n++] = c;
    }
    k->parity = parity;

    /* An S or I, sent again after we changed the check, has type 1 */
    cl = k->chkt;
    for (int pass = 0; pass < 2; pass++) {
        uint8_t chk[3];

        if (len >= cl) {
            k_chk(p, n - cl, cl, chk);
            if (!memcmp(chk, p + n - cl, cl)) {
                k->rdata = p + hdr;
                k->rlen = n - cl - hdr;
                k->rseq = unchar(p[1]) & 63;
                return p[2];
            }
        }
        if (cl == 1 || !strchr("SI", p[2])) {
            break;
        }
        cl = 1;
    }
    return K_BAD;
}

/* Undo the prefixes of a data field: returns the length in k->dec */
static int k_decode(Km *k, const uint8_t *in, int len)
{
    uint8_t *out = k->dec;
    int i = 0, o = 0;

    while (i < len) {
        int a = in[i++], rep = 1, b8 = 0;

        if (k->rept && a == k->rept && i < len) {
            rep = unchar(in[i++]);
            if (i >= len) {
                break;
            }
            a = in[i++];
        }
        if (k->qbin && a == k->qbin && i < len) {
            b8 = 0x80;
            a = in[i++];
        }
        if (a == k->qctl && i < len) {
            int a7;

            a = in[i++];
            a7 = a & 0x7f;
            if ((a7 >= 0x40 && a7 <= 0x5f) || a7 == 0x3f) {
                a = ctl(a);
            }
        }
        a |= b8;
        rep = MAX(rep, 0);
        memset(out + o, a, rep);
        o += rep;
    }
    return o;
}

/* Prefix one byte: returns its length in @t */
static int k_enc1(Km *k, uint8_t a, uint8_t *t)
{
    uint8_t a7 = a & 0x7f;
    int n = 0;

    if (k->qbin && (a & 0x80)) {
        t[n++] = k->qbin;
        a = a7;
    }
    if (a7 < 32 || a7 == 127) {
        t[n++] = '#';
        a = ctl(a);
    } else if (a7 == '#' || (k->qbin && a7 == k->qbin) ||
               (k->rept && a7 == k->rept)) {
        t[n++] = '#';
    }
    t[n++] = a;
    return n;
}

/*
 * Prefix bytes into a data field of up to @cap characters: returns how
 * many source bytes went in, with the field's length in @dlen.
 */
static int k_encode(Km *k, const uint8_t *src, int len, uint8_t *dst,
                    int cap, int *dlen)
{
    int i = 0, o = 0;

    while (i < len) {
        uint8_t t[4];
        int tn = k_enc1(k, src[i], t), run = 1;

        if (k->rept) {
            while (i + run < len && src[i + run] == src[i] && run < 94) {
                run++;
            }
        }
        if (run > 2 || (run == 2 && tn > 1)) {
            if (o + 2 + tn > cap) {
                break;
            }
            dst[o++] = k->rept;
            dst[o++] = tochar(run);
        } else {
            run = 1;
            if (o + tn > cap) {
                break;
            }
        }
        memcpy(dst + o, t, tn);
        o += tn;
        i += run;
    }
    *dlen = o;
    return i;
}

static void k_encode_str(Km *k, const char *s, uint8_t *dst, int cap,
                         int *dlen)
{
    k_encode(k, (const uint8_t *)s, strlen(s), dst, cap, dlen);
}

/* Our Send-Init parameters. In an ACK, @ack: we agree with the sender */
static int k_rpar(Km *k, uint8_t *d, bool ack)
{
    int n = 0;

    d[n++] = tochar(K_MAXL);
    d[n++] = tochar(10);                /* TIME */
    d[n++] = tochar(0);                 /* NPAD */
    d[n++] = ctl(0);                    /* PADC */
    d[n++] = tochar('\r');              /* EOL */
    d[n++] = '#';                       /* QCTL */
    d[n++] = ack && k->qbin ? k->qbin : 'Y';
    d[n++] = '0' + (ack ? k->chkt_next : 3);
    d[n++] = ack ? (k->rept ? k->rept : ' ') : '~';
    d[n++] = tochar(8 | 2);             /* CAPAS: attributes, long packets */
    d[n++] = tochar(1);                 /* WINDO */
    d[n++] = tochar(K_MAXLX / 95);
    d[n++] = tochar(K_MAXLX % 95);
    return n;
}

/* The other side's Send-Init parameters. @sent: we sent the S */
static void k_spar(Km *k, const uint8_t *d, int n, bool sent)
{
    int capas = 0, i, x;

    k->maxl = n > 0 ? unchar(d[0]) : 80;
    if (k->maxl < 20 || k->maxl > K_MAXL) {
        k->maxl = 80;
    }
    k->time = n > 1 ? unchar(d[1]) : 10;
    if (k->time < 2 || k->time > 60) {
        k->time = 10;
    }
    k->npad = n > 2 ? MIN(MAX(unchar(d[2]), 0), 16) : 0;
    k->padc = n > 3 ? ctl(d[3]) : 0;
    k->eol = n > 4 ? unchar(d[4]) : '\r';
    if (k->eol < 1 || k->eol > 31) {
        k->eol = '\r';
    }
    k->qctl = n > 5 && k_prefix(d[5]) ? d[5] : '#';
    k->qbin = n > 6 && k_prefix(d[6]) ? d[6] : 0;
    x = n > 7 ? d[7] - '0' : 1;
    if (x < 1 || x > 3) {
        x = 1;
    }
    k->chkt_next = sent ? (x == 3 ? 3 : 1) : x;
    if (sent) {
        k->rept = n > 8 && d[8] == '~' ? '~' : 0;
    } else {
        k->rept = n > 8 && k_prefix(d[8]) ? d[8] : 0;
    }
    if (k->rept && (k->rept == k->qbin || k->rept == '#' ||
                    k->rept == k->qctl)) {
        k->rept = 0;
    }
    if (k->qbin && (k->qbin == '#' || k->qbin == k->qctl)) {
        k->qbin = 0;
    }
    if (n > 9) {
        capas = unchar(d[9]);
        for (i = 9; i < n && (unchar(d[i]) & 1); i++) {
            /* more CAPAS bytes */
        }
        i++;
        k->attr = capas & 8;
        if (capas & 2) {
            x = n > i + 2 ? unchar(d[i + 1]) * 95 + unchar(d[i + 2]) : 500;
            if (x > K_MAXL) {
                k->maxl = MIN(x, K_MAXLX);
            }
        }
    }
}

/* The most data characters a packet to the other side can hold */
static int k_cap(Km *k)
{
    if (k->maxl > K_MAXL) {
        return k->maxl - k->chkt - 6;
    }
    return k->maxl - k->chkt - 3;
}

static void k_error(Km *k, const char *msg)
{
    uint8_t d[96];
    int n;

    k_encode_str(k, msg, d, 80, &n);
    k_send(k, 'E', k->seq, d, n);
}

/* Send a packet until it is ACKed: 0, with the ACK in k->rdata */
static int k_send_wait(Km *k, int type, const uint8_t *data, int len,
                       int first_ms)
{
    int64_t end = bbs_now_ms() + first_ms;

    k_send(k, type, k->seq, data, len);
    for (int tries = 0; tries < K_RETRIES || bbs_now_ms() < end; ) {
        int t = k_recv(k, k->time * 1000, false);

        if ((t == 'Y' && k->rseq == k->seq) ||
            (t == 'N' && k->rseq == ((k->seq + 1) & 63))) {
            if (t == 'N') {
                k->rlen = 0;
            }
            k->seq = (k->seq + 1) & 63;
            return 0;
        }
        if (t == 'E') {
            int n = k_decode(k, k->rdata, k->rlen);

            g_free(k->msg);
            k->msg = g_strndup((char *)k->dec, n);
            return K_ERROR;
        }
        if (bbs_stop(t)) {
            return t;
        }
        if (t == 'N' || t == BBS_TIMEOUT || t == K_BAD) {
            tries++;
            k_resend(k);
        }
        /* Anything else is an old packet: wait on */
    }
    return BBS_TIMEOUT;
}

/*
 * Send files, or a text to show with @text (a listing): S, then F (or X)
 * with A and D packets and Z for each, then B.
 */
static int k_send_files(Km *k, GPtrArray *files, const char *text,
                        int first_ms)
{
    g_autofree uint8_t *pkt = g_malloc(K_MAXLX);
    g_autofree uint8_t *buf = g_malloc(65536);
    uint8_t d[32];
    int r, n, count = text ? 1 : files->len;

    k->seq = 0;
    k->chkt = 1;
    n = k_rpar(k, d, false);
    r = k_send_wait(k, 'S', d, n, first_ms);
    if (r < 0) {
        return r;
    }
    k_spar(k, k->rdata, k->rlen, true);
    k->chkt = k->chkt_next;

    for (int i = 0; i < count; i++) {
        BbsFile *bf = text ? NULL : files->pdata[i];
        FILE *f = NULL;
        size_t have = 0, off = 0;
        bool eof = false, stop = false;
        int64_t sent = 0;

        if (bf) {
            f = g_fopen(bf->path, "rb");
            if (!f) {
                continue;
            }
            k_encode_str(k, bf->name, pkt, k_cap(k), &n);
            r = k_send_wait(k, 'F', pkt, n, 0);
        } else {
            r = k_send_wait(k, 'X', NULL, 0, 0);
        }
        if (r >= 0 && bf && k->attr) {
            g_autofree char *size = g_strdup_printf("%" PRId64, bf->size);
            char date[32] = "";
            time_t t = bf->mtime;
            struct tm tm;
            GString *a = g_string_new("");

            g_string_append_printf(a, "1%c%s", tochar(strlen(size)), size);
            g_string_append_printf(a, "\"%cB8", tochar(2));
            if (gmtime_r(&t, &tm)) {
                strftime(date, sizeof(date), "%Y%m%d %H:%M:%S", &tm);
                g_string_append_printf(a, "#%c%s", tochar(strlen(date)),
                                       date);
            }
            r = k_send_wait(k, 'A', (uint8_t *)a->str, a->len, 0);
            g_string_free(a, true);
            if (r >= 0 && k->rlen > 0 && k->rdata[0] == 'N') {
                stop = true;
            }
        }
        while (r >= 0 && !stop) {
            int used;

            if (off == have && !eof) {
                if (f) {
                    have = fread(buf, 1, 65536, f);
                    eof = have < 65536;
                } else {
                    have = MIN(strlen(text), 65536);
                    memcpy(buf, text, have);
                    text += have;
                    eof = !*text;
                }
                off = 0;
            }
            if (off == have) {
                break;
            }
            used = k_encode(k, buf + off, have - off, pkt, k_cap(k), &n);
            r = k_send_wait(k, 'D', pkt, n, 0);
            off += used;
            sent += used;
            if (r >= 0 && k->rlen > 0 &&
                (k->rdata[0] == 'X' || k->rdata[0] == 'Z')) {
                /* The receiver stops this file, or all of them */
                stop = true;
                if (k->rdata[0] == 'Z') {
                    i = count;
                }
            }
        }
        if (f) {
            fclose(f);
        }
        if (r >= 0) {
            r = k_send_wait(k, 'Z', (uint8_t *)"D", stop ? 1 : 0, 0);
        }
        if (r < 0) {
            return r;
        }
        if (bf && !stop) {
            k->files++;
            k->total += sent;
        }
    }
    return k_send_wait(k, 'B', NULL, 0, 0);
}

/*
 * Receive files, after the S in k->rdata (@have_s) or once it comes:
 * F, A, D and Z for each file, then B.
 */
static int k_recv_files(Km *k, bool have_s)
{
    uint8_t d[96];
    BbsUpload *u = NULL;
    int64_t want = -1;
    int64_t start = bbs_now_ms();
    int expect, retries = 0, n, t;

    while (!have_s) {
        t = k_recv(k, 5000, false);
        if (t == 'S') {
            break;
        }
        if (bbs_stop(t)) {
            return t;
        }
        if (bbs_now_ms() - start > K_START_MS) {
            return BBS_TIMEOUT;
        }
        k_send(k, 'N', 0, NULL, 0);
    }
    k_spar(k, k->rdata, k->rlen, false);
    n = k_rpar(k, d, true);
    k_send(k, 'Y', k->rseq, d, n);
    k->chkt = k->chkt_next;
    expect = (k->rseq + 1) & 63;

    for (;;) {
        t = k_recv(k, k->time * 1000 + 2000, false);
        if (bbs_stop(t)) {
            break;
        }
        if (t == BBS_TIMEOUT || t == K_BAD) {
            if (++retries > K_RETRIES) {
                t = BBS_TIMEOUT;
                break;
            }
            k_send(k, 'N', expect, NULL, 0);
            continue;
        }
        if (t == 'E') {
            n = k_decode(k, k->rdata, k->rlen);
            g_free(k->msg);
            k->msg = g_strndup((char *)k->dec, n);
            t = K_ERROR;
            break;
        }
        if (k->rseq == ((expect - 1) & 63)) {
            /* Our ACK got lost */
            k_resend(k);
            continue;
        }
        if (k->rseq != expect) {
            k_send(k, 'N', expect, NULL, 0);
            continue;
        }
        retries = 0;
        switch (t) {
        case 'F': {
            g_autofree char *name = NULL;
            g_autofree char *err = NULL;
            bool upper = true;

            n = k_decode(k, k->rdata, k->rlen);
            name = g_strndup((char *)k->dec, n);
            /* Kermit's common form is in capitals */
            for (char *c = name; *c; c++) {
                upper &= !g_ascii_islower(*c);
            }
            if (upper) {
                char *lower = g_ascii_strdown(name, -1);

                g_free(name);
                name = lower;
            }
            if (u) {
                bbs_upload_close(u, false, -1, 0);
            }
            u = bbs_upload_open(k->b, name, &err);
            if (!u) {
                k->seq = k->rseq;
                k_error(k, err);
                g_free(k->msg);
                k->msg = g_steal_pointer(&err);
                return K_ERROR;
            }
            want = -1;
            k_encode_str(k, u->name, d, 80, &n);
            k_send(k, 'Y', k->rseq, d, n);
            break;
        }
        case 'A':
            for (int i = 0; i + 1 < k->rlen; ) {
                int tag = k->rdata[i], l = unchar(k->rdata[i + 1]);

                if (l < 0 || i + 2 + l > k->rlen) {
                    break;
                }
                if (tag == '1') {
                    g_autofree char *v = g_strndup((char *)k->rdata + i + 2,
                                                   l);

                    want = g_ascii_strtoll(v, NULL, 10);
                }
                i += 2 + l;
            }
            k_send(k, 'Y', k->rseq, NULL, 0);
            break;
        case 'D':
            n = k_decode(k, k->rdata, k->rlen);
            if (!u || !bbs_upload_write(u, k->dec, n)) {
                k->seq = k->rseq;
                k_error(k, "cannot write the file");
                t = K_ERROR;
                goto out;
            }
            k_send(k, 'Y', k->rseq, NULL, 0);
            break;
        case 'Z':
            if (u) {
                bool keep = !(k->rlen > 0 && k->rdata[0] == 'D');
                int64_t len = want >= 0 && want < u->len ? want : u->len;

                if (bbs_upload_close(u, keep, want, 0) && keep) {
                    k->files++;
                    k->total += len;
                }
                u = NULL;
            }
            k_send(k, 'Y', k->rseq, NULL, 0);
            break;
        case 'B':
            k_send(k, 'Y', k->rseq, NULL, 0);
            t = 0;
            goto out;
        case 'X':
            /* A text to show: there is no screen here, take it as a file */
            u = bbs_upload_open(k->b, "kermit.txt", &k->msg);
            k_send(k, 'Y', k->rseq, NULL, 0);
            break;
        default:
            k->seq = k->rseq;
            k_error(k, "unexpected packet");
            t = K_ERROR;
            goto out;
        }
        expect = (expect + 1) & 63;
    }
out:
    if (u) {
        bbs_upload_close(u, false, -1, 0);
    }
    return t;
}

static void k_init(Km *k, Bbs *b)
{
    memset(k, 0, sizeof(*k));
    k->b = b;
    k->rbuf = g_malloc(K_MAXLX + 16);
    k->sbuf = g_malloc(K_MAXLX + 64);
    k->dec = g_malloc(32 * K_MAXLX);
    k_defaults(k);
}

static void k_report(Km *k, const char *what, int r)
{
    if (r == BBS_ESCAPE) {
        /* Tell the other Kermit */
        k_error(k, "stopped");
        g_free(k->msg);
        k->msg = g_strdup("stopped");
    }
    bbs_purge(k->b, 500);
    if (k->msg) {
        bbs_printf(k->b, "\nkermit: %s\n", k->msg);
    } else if (r == BBS_TIMEOUT) {
        bbs_puts(k->b, "\nkermit: no answer\n");
    } else if (r == K_BAD) {
        bbs_puts(k->b, "\nkermit: too many errors\n");
    }
    if (k->files || r >= 0) {
        bbs_printf(k->b, "kermit: %d file(s), %" PRId64 " bytes %s\n",
                   k->files, k->total, what);
    }
    g_free(k->rbuf);
    g_free(k->sbuf);
    g_free(k->dec);
    g_free(k->msg);
}

void bbs_kermit_send(Bbs *b, GPtrArray *files)
{
    Km k;
    int r;

    k_init(&k, b);
    r = k_send_files(&k, files, NULL, K_START_MS);
    k_report(&k, "sent", r);
}

void bbs_kermit_recv(Bbs *b)
{
    Km k;
    int r;

    k_init(&k, b);
    r = k_recv_files(&k, false);
    k_report(&k, "received", r);
}

/* A generic command's first argument: a length, then the text */
static char *k_garg(const uint8_t *d, int n)
{
    int l;

    if (n < 2) {
        return g_strdup("");
    }
    l = MIN(unchar(d[1]), n - 2);
    return g_strndup((const char *)d + 2, MAX(l, 0));
}

static char *k_read_text(Bbs *b, const char *name)
{
    char *argv[] = { (char *)name };
    g_autoptr(GPtrArray) files = bbs_files(b, 1, argv, false);
    char *text = NULL;
    gsize len;

    if (files->len == 1) {
        BbsFile *f = files->pdata[0];

        if (f->size < 1024 * 1024 &&
            g_file_get_contents(f->path, &text, &len, NULL)) {
            /* CR LF for the guest's screen */
            GString *s = g_string_sized_new(len + len / 16);

            for (gsize i = 0; i < len; i++) {
                if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) {
                    g_string_append_c(s, '\r');
                }
                g_string_append_c(s, text[i]);
            }
            g_free(text);
            text = g_string_free(s, false);
        }
    }
    return text;
}

void bbs_kermit_server(Bbs *b)
{
    static const char help[] =
        "LEMU BBS Kermit server: send, get, remote dir, remote cd,\r\n"
        "remote type, finish, bye.\r\n";
    Km k;
    int r = 0;
    bool bye = false;

    k_init(&k, b);
    for (;;) {
        int t, n;

        k_defaults(&k);
        k.seq = 0;
        t = k_recv(&k, -1, true);
        if (t == K_INTR || bbs_stop(t)) {
            r = t;
            break;
        }
        if (t == K_BAD || t == BBS_TIMEOUT) {
            k_send(&k, 'N', 0, NULL, 0);
            continue;
        }
        k.seq = k.rseq;
        switch (t) {
        case 'I': {
            uint8_t d[32];

            k_spar(&k, k.rdata, k.rlen, false);
            n = k_rpar(&k, d, true);
            k_send(&k, 'Y', k.rseq, d, n);
            break;
        }
        case 'S':
            r = k_recv_files(&k, true);
            break;
        case 'R': {
            g_autofree char *name = NULL;
            g_autoptr(GPtrArray) files = NULL;
            char *argv[1];

            n = k_decode(&k, k.rdata, k.rlen);
            name = g_strndup((char *)k.dec, n);
            argv[0] = name;
            files = bbs_files(b, 1, argv, false);
            if (!files->len) {
                k_error(&k, "no such file");
                break;
            }
            r = k_send_files(&k, files, NULL, 0);
            break;
        }
        case 'G': {
            g_autofree char *arg = NULL;
            g_autofree char *text = NULL;
            g_autofree char *err = NULL;
            uint8_t d[96];
            int cmd;

            n = k_decode(&k, k.rdata, k.rlen);
            cmd = n ? k.dec[0] : 0;
            arg = k_garg(k.dec, n);
            switch (cmd) {
            case 'F':
                k_send(&k, 'Y', k.rseq, NULL, 0);
                goto done;
            case 'L':
                k_send(&k, 'Y', k.rseq, NULL, 0);
                bye = true;
                goto done;
            case 'C':
                if (!bbs_chdir(b, arg[0] ? arg : "/", &err)) {
                    k_error(&k, err);
                    break;
                }
                text = g_strdup_printf("/%s", b->cwd);
                k_encode_str(&k, text, d, 80, &n);
                k_send(&k, 'Y', k.rseq, d, n);
                break;
            case 'D':
                text = bbs_list(b, true);
                r = k_send_files(&k, NULL, text, 0);
                break;
            case 'H':
                r = k_send_files(&k, NULL, help, 0);
                break;
            case 'T':
                text = k_read_text(b, arg);
                if (!text) {
                    k_error(&k, "no such file");
                    break;
                }
                r = k_send_files(&k, NULL, text, 0);
                break;
            default:
                k_error(&k, "not supported");
                break;
            }
            break;
        }
        case 'C':
            k_error(&k, "LEMU runs no host commands");
            break;
        case 'E':
            break;
        default:
            k_error(&k, "not supported");
            break;
        }
        if (bbs_stop(r)) {
            break;
        }
        g_clear_pointer(&k.msg, g_free);
        r = 0;
    }
done:
    k_report(&k, "moved", r == BBS_ESCAPE ? r : k.files ? 0 : -1000);
    if (bye) {
        bbs_puts(b, "Bye.\n");
        b->greeted = false;
        b->prompt = false;
    }
}
