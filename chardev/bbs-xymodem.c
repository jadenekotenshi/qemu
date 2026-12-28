/*
 * LEMU BBS: XMODEM and YMODEM
 *
 * XMODEM sends one file in 128-byte blocks (1K with -k), with a checksum
 * or a CRC-16. YMODEM is XMODEM-1K with a block 0 that names each file
 * and gives its size, so it sends several files and keeps their length.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "bbs.h"

#define SOH     0x01
#define STX     0x02
#define EOT     0x04
#define ACK     0x06
#define NAK     0x15
#define CAN     0x18
#define CPMEOF  0x1a

#define X_EOT       (-100)
#define X_CAN       (-101)
#define X_BAD       (-102)

#define X_START_MS  60000       /* for the guest to start its side */
#define X_BLOCK_MS  10000
#define X_CHAR_MS   2000
#define X_RETRIES   10
#define X_TURN_MS   20          /* see x_turn */

/*
 * Receivers such as lrzsz empty their input just after they send 'C',
 * NAK or ACK. On a real line the next block comes later than that; here
 * it can come at once, and the receiver throws its start away. So wait
 * a little before the next block, as the line would.
 */
static void x_turn(void)
{
    g_usleep(X_TURN_MS * 1000);
}

static void x_cancel(Bbs *b)
{
    static const uint8_t can[] = {
        CAN, CAN, CAN, CAN, CAN, CAN, CAN, CAN, 8, 8, 8, 8, 8, 8, 8, 8
    };

    bbs_write(b, can, sizeof(can));
}

static void x_putc(Bbs *b, uint8_t c)
{
    bbs_write(b, &c, 1);
}

/* Read exactly @len bytes, @ms for each */
static int x_read_all(Bbs *b, uint8_t *buf, int len, int ms)
{
    int got = 0;

    while (got < len) {
        int n = bbs_read(b, buf + got, len - got, ms);

        if (n < 0) {
            return n;
        }
        got += n;
    }
    return got;
}

/*
 * Receive a block: returns its number with the data in @buf and its
 * length in @len, or X_EOT, X_CAN, X_BAD, BBS_TIMEOUT or a hangup.
 */
static int x_recv_block(Bbs *b, uint8_t *buf, int *len, bool crc, int ms)
{
    uint8_t hdr[2], chk[2];
    int c, n;

    for (;;) {
        c = bbs_getc(b, ms);
        if (c < 0) {
            return c;
        }
        if (c == SOH || c == STX) {
            break;
        }
        if (c == EOT) {
            return X_EOT;
        }
        if (c == CAN) {
            c = bbs_getc(b, X_CHAR_MS);
            if (c == CAN) {
                return X_CAN;
            }
            return bbs_stop(c) ? c : X_BAD;
        }
        /* Anything else is line noise before the block */
    }
    *len = c == STX ? 1024 : 128;
    n = x_read_all(b, hdr, 2, X_CHAR_MS);
    if (n >= 0) {
        n = x_read_all(b, buf, *len, X_CHAR_MS);
    }
    if (n >= 0) {
        n = x_read_all(b, chk, crc ? 2 : 1, X_CHAR_MS);
    }
    if (n < 0) {
        return n == BBS_TIMEOUT ? X_BAD : n;
    }
    if ((hdr[0] ^ hdr[1]) != 0xff) {
        return X_BAD;
    }
    if (crc) {
        if (bbs_crc16(0, buf, *len) != (chk[0] << 8 | chk[1])) {
            return X_BAD;
        }
    } else {
        uint8_t sum = 0;

        for (int i = 0; i < *len; i++) {
            sum += buf[i];
        }
        if (sum != chk[0]) {
            return X_BAD;
        }
    }
    return hdr[0];
}

/* After a bad block: let the line go quiet, then ask again */
static void x_nak(Bbs *b)
{
    bbs_purge(b, 1000);
    x_putc(b, NAK);
}

/*
 * Receive: one file named @name with XMODEM, or a batch with YMODEM
 * (@name NULL).
 */
void bbs_xmodem_recv(Bbs *b, const char *name, bool ymodem)
{
    g_autofree uint8_t *buf = g_malloc(1024);
    g_autofree char *err = NULL;
    g_autofree char *result = NULL;
    BbsUpload *u = NULL;
    int64_t size = -1, mtime = 0, total = 0;
    int files = 0;
    bool crc = true;

    for (;;) {
        int expect = ymodem ? 0 : 1;
        int64_t start = bbs_now_ms();
        int errors = 0, len, blk;

        /* Ask for the first block until it comes */
        for (;;) {
            /* XMODEM: CRC first, then the checksum for old senders */
            if (!ymodem && bbs_now_ms() - start > X_START_MS / 2) {
                crc = false;
            }
            x_putc(b, crc ? 'C' : NAK);
            blk = x_recv_block(b, buf, &len, crc, 3000);
            if (blk != BBS_TIMEOUT && blk != X_BAD) {
                break;
            }
            if (blk == X_BAD) {
                bbs_purge(b, 1000);
            }
            if (bbs_now_ms() - start > (files ? X_BLOCK_MS : X_START_MS)) {
                x_cancel(b);
                result = g_strdup("nothing came");
                goto out;
            }
        }

        for (;;) {
            if (blk == X_CAN) {
                result = g_strdup("cancelled");
                goto out;
            }
            if (blk == BBS_ESCAPE) {
                x_cancel(b);
                result = g_strdup("stopped");
                goto out;
            }
            if (bbs_stop(blk)) {
                goto out;
            }
            if (blk == X_EOT) {
                x_putc(b, ACK);
                if (!u) {
                    /* EOT before any data: nothing to keep */
                    if (!ymodem) {
                        result = g_strdup("no data");
                        goto out;
                    }
                    break;
                }
                total += u->len < size || size < 0 ? u->len : size;
                files++;
                bbs_upload_close(u, true, size, mtime);
                u = NULL;
                break;
            }
            if (blk == BBS_TIMEOUT || blk == X_BAD) {
                if (++errors > X_RETRIES) {
                    x_cancel(b);
                    result = g_strdup("too many errors");
                    goto out;
                }
                x_nak(b);
            } else if (blk == expect) {
                errors = 0;
                if (ymodem && expect == 0 && !u) {
                    /* Block 0: name and size, or empty for the end */
                    unsigned long long sz = 0;
                    unsigned long mt = 0;
                    const char *info;

                    if (!buf[0]) {
                        x_putc(b, ACK);
                        goto out;
                    }
                    buf[len - 1] = 0;
                    info = (char *)buf + strlen((char *)buf) + 1;
                    size = -1;
                    mtime = 0;
                    if (info < (char *)buf + len &&
                        sscanf(info, "%llu %lo", &sz, &mt) >= 1) {
                        size = sz;
                        mtime = mt;
                    }
                    u = bbs_upload_open(b, (char *)buf, &err);
                    if (!u) {
                        x_cancel(b);
                        goto out;
                    }
                    x_putc(b, ACK);
                    x_putc(b, 'C');
                } else {
                    if (!u) {
                        u = bbs_upload_open(b, name, &err);
                        if (!u) {
                            x_cancel(b);
                            goto out;
                        }
                    }
                    if (!bbs_upload_write(u, buf, len)) {
                        x_cancel(b);
                        err = g_strdup_printf("%s: %s", u->name,
                                              g_strerror(errno));
                        goto out;
                    }
                    x_putc(b, ACK);
                }
                expect = (expect + 1) & 0xff;
            } else if (blk == ((expect - 1) & 0xff)) {
                /* Our ACK got lost: the block came again */
                x_putc(b, ACK);
                if (ymodem && blk == 0) {
                    x_putc(b, 'C');
                }
            } else {
                x_cancel(b);
                result = g_strdup("blocks out of order");
                goto out;
            }
            blk = x_recv_block(b, buf, &len, crc, X_BLOCK_MS);
        }
        if (!ymodem) {
            goto out;
        }
    }

out:
    if (u) {
        bbs_upload_close(u, false, -1, 0);
    }
    bbs_purge(b, 500);
    if (err) {
        bbs_printf(b, "\n%s: %s\n", ymodem ? "rb" : "rx", err);
    } else if (result) {
        bbs_printf(b, "\n%s: %s, %d file(s) received\n",
                   ymodem ? "rb" : "rx", result, files);
    } else {
        bbs_printf(b, "\n%s: %d file(s), %" PRId64 " bytes received\n",
                   ymodem ? "rb" : "rx", files, total);
    }
}

/* Wait for the receiver to ask: 'C' for CRC, NAK for the checksum */
static int x_wait_start(Bbs *b, bool *crc, int ms)
{
    int64_t end = bbs_now_ms() + ms;

    for (;;) {
        int left = end - bbs_now_ms();
        int c;

        if (left <= 0) {
            return BBS_TIMEOUT;
        }
        c = bbs_getc(b, left);
        if (c < 0) {
            return c;
        }
        if (c == 'C') {
            *crc = true;
            x_turn();
            return 0;
        }
        if (c == NAK) {
            *crc = false;
            x_turn();
            return 0;
        }
        if (c == CAN && bbs_getc(b, X_CHAR_MS) == CAN) {
            return X_CAN;
        }
    }
}

/* Send a block until it is ACKed */
static int x_send_block(Bbs *b, int blk, const uint8_t *data, int len,
                        bool crc)
{
    uint8_t pkt[3 + 1024 + 2];
    int n = 0;

    pkt[n++] = len == 1024 ? STX : SOH;
    pkt[n++] = blk;
    pkt[n++] = ~blk;
    memcpy(pkt + n, data, len);
    n += len;
    if (crc) {
        uint16_t c = bbs_crc16(0, data, len);

        pkt[n++] = c >> 8;
        pkt[n++] = c;
    } else {
        uint8_t sum = 0;

        for (int i = 0; i < len; i++) {
            sum += data[i];
        }
        pkt[n++] = sum;
    }

    for (int tries = 0; tries < X_RETRIES; tries++) {
        int64_t end;

        bbs_write(b, pkt, n);
        end = bbs_now_ms() + X_BLOCK_MS;
        for (;;) {
            int left = end - bbs_now_ms();
            int c = left > 0 ? bbs_getc(b, left) : BBS_TIMEOUT;

            if (c == ACK) {
                x_turn();
                return 0;
            }
            if (c == NAK) {
                /*
                 * Some receivers flush their input just after the NAK:
                 * let that happen before the block goes again.
                 */
                bbs_purge(b, 50);
                break;
            }
            if (c == BBS_TIMEOUT) {
                break;
            }
            if (bbs_stop(c)) {
                return c;
            }
            if (c == CAN && bbs_getc(b, X_CHAR_MS) == CAN) {
                return X_CAN;
            }
            /* 'C' and noise: wait on */
        }
    }
    return X_BAD;
}

static int x_send_eot(Bbs *b)
{
    for (int tries = 0; tries < X_RETRIES; tries++) {
        int c;

        x_putc(b, EOT);
        c = bbs_getc(b, X_BLOCK_MS);
        if (c == ACK) {
            return 0;
        }
        if (bbs_stop(c)) {
            return c;
        }
    }
    return X_BAD;
}

void bbs_xmodem_send(Bbs *b, GPtrArray *files, bool ymodem, bool k1)
{
    g_autofree uint8_t *buf = g_malloc(1024);
    const char *cmd = ymodem ? "sb" : "sx";
    int64_t total = 0;
    int sent = 0, r = 0;
    bool crc = true;

    bbs_printf(b, "%s: start the %s download now, Ctrl-X twice to stop.\n",
               cmd, ymodem ? "YMODEM" : "XMODEM");

    for (int i = 0; i < files->len && r >= 0; i++) {
        BbsFile *bf = files->pdata[i];
        FILE *f = g_fopen(bf->path, "rb");
        int blk = 1;

        if (!f) {
            continue;
        }
        r = x_wait_start(b, &crc, X_START_MS);
        if (r < 0) {
            fclose(f);
            break;
        }
        if (ymodem) {
            int n;

            memset(buf, 0, 1024);
            n = snprintf((char *)buf, 1024, "%s", bf->name) + 1;
            snprintf((char *)buf + n, 1024 - n, "%" PRId64 " %" PRIo64
                     " 100644", bf->size, bf->mtime);
            n += strlen((char *)buf + n);
            r = x_send_block(b, 0, buf, n < 128 ? 128 : 1024, true);
            if (r >= 0) {
                r = x_wait_start(b, &crc, X_BLOCK_MS);
            }
        }
        while (r >= 0) {
            int len = (ymodem || (k1 && crc)) ? 1024 : 128;
            size_t n = fread(buf, 1, len, f);

            if (n == 0) {
                break;
            }
            if (len == 1024 && n <= 128) {
                len = 128;
            }
            memset(buf + n, CPMEOF, len - n);
            r = x_send_block(b, blk, buf, len, crc);
            blk = (blk + 1) & 0xff;
            total += n;
        }
        fclose(f);
        if (r >= 0) {
            r = x_send_eot(b);
        }
        if (r >= 0) {
            sent++;
        }
    }
    if (ymodem && r >= 0) {
        /* An empty block 0 ends the batch */
        r = x_wait_start(b, &crc, X_BLOCK_MS);
        if (r >= 0) {
            memset(buf, 0, 128);
            r = x_send_block(b, 0, buf, 128, true);
        }
    }
    if (r < 0 && r != BBS_HANGUP && r != BBS_QUIT && r != X_CAN) {
        x_cancel(b);
    }
    bbs_purge(b, 500);
    if (r < 0) {
        bbs_printf(b, "\n%s: %s, %d file(s) sent\n", cmd,
                   r == X_CAN ? "cancelled" :
                   r == BBS_ESCAPE ? "stopped" :
                   r == BBS_TIMEOUT ? "no answer" : "failed", sent);
    } else {
        bbs_printf(b, "\n%s: %d file(s), %" PRId64 " bytes sent\n",
                   cmd, sent, total);
    }
}
