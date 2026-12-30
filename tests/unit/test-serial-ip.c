/*
 * SLIP, CSLIP and PPP for the guest (chardev/serial-ip.c)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "../../chardev/serial-ip.h"

/* One end of a line, with what came out of it */
typedef struct End {
    SerialIp s;
    struct End *peer;           /* the other end, for PPP with itself */
    bool deaf;                  /* its bytes get lost */
    GByteArray *line;
    GPtrArray *net;             /* GBytes */
} End;

static const SerialIpConfig config = {
    .gateway = { 10, 0, 2, 2 },
    .guest = { 10, 0, 2, 15 },
    .dns = { 10, 0, 2, 3 },
    .seed = 1234,
};

static void end_line(void *opaque, const uint8_t *buf, int len)
{
    End *e = opaque;

    if (!e->deaf) {
        g_byte_array_append(e->line, buf, len);
    }
}

static void end_net(void *opaque, const uint8_t *frame, int len)
{
    End *e = opaque;

    /* Not the ARP ones */
    if (frame[12] == 8 && frame[13] == 0) {
        g_ptr_array_add(e->net, g_bytes_new(frame + 14, len - 14));
    }
}

static const SerialIpOps end_ops = { .line = end_line, .net = end_net };

/* With @seed 2 it is a guest that has no address yet */
static End *end_new(SerialIpProto mode, uint32_t seed)
{
    End *e = g_new0(End, 1);
    SerialIpConfig c = config;

    c.seed = seed;
    if (seed == 2) {
        memset(c.gateway, 0, 4);
    }
    e->line = g_byte_array_new();
    e->net = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
    serial_ip_init(&e->s, mode, &c, &end_ops, e, 1000);
    return e;
}

static void end_free(End *e)
{
    g_byte_array_unref(e->line);
    g_ptr_array_unref(e->net);
    g_free(e);
}

static unsigned sum16(const uint8_t *p, int len, uint32_t sum)
{
    for (int i = 0; i < len; i++) {
        sum += i & 1 ? p[i] : p[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return ~sum & 0xffff;
}

static void put16(uint8_t *p, unsigned v)
{
    p[0] = v >> 8;
    p[1] = v;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}

/* An IPv4 packet of @len bytes from @last, all byte values in it */
static void make_ip(uint8_t *p, int len, int proto, int last)
{
    const uint8_t src[] = { 192, 168, 2, last }, dst[] = { 10, 0, 2, 2 };

    for (int i = 0; i < len; i++) {
        p[i] = i;
    }
    memset(p, 0, 20);
    p[0] = 0x45;
    put16(p + 2, len);
    put16(p + 4, 0xc0db);       /* END and ESC in the header too */
    p[8] = 64;
    p[9] = proto;
    memcpy(p + 12, src, 4);
    memcpy(p + 16, dst, 4);
    put16(p + 10, sum16(p, 20, 0));
}

/* The last packet that came out is @p; forget all */
static void check_packet(End *e, const uint8_t *p, int len)
{
    gsize n;
    const uint8_t *q;

    g_assert_cmpint(e->net->len, >=, 1);
    q = g_bytes_get_data(e->net->pdata[e->net->len - 1], &n);
    g_assert_cmpmem(q, n, p, len);
    g_ptr_array_set_size(e->net, 0);
}

/* A packet for the guest */
static void net_send(End *e, const uint8_t *p, int len)
{
    uint8_t f[SERIAL_IP_FRAME] = { 0 };

    put16(f + 12, 0x0800);
    memcpy(f + 14, p, len);
    /* Ethernet frames have at least 60 bytes */
    serial_ip_net(&e->s, f, MAX(60, 14 + len));
}

static void slip_out(GByteArray *a, const uint8_t *p, int len)
{
    static const uint8_t end = 0xc0, esc = 0xdb, e_end = 0xdc, e_esc = 0xdd;

    g_byte_array_append(a, &end, 1);
    for (int i = 0; i < len; i++) {
        if (p[i] == end || p[i] == esc) {
            g_byte_array_append(a, &esc, 1);
            g_byte_array_append(a, p[i] == end ? &e_end : &e_esc, 1);
        } else {
            g_byte_array_append(a, p + i, 1);
        }
    }
    g_byte_array_append(a, &end, 1);
}

static void test_slip(void)
{
    End *e = end_new(SERIAL_IP_SLIP, 1);
    g_autoptr(GByteArray) a = g_byte_array_new();
    uint8_t p[1000];

    /* In, after some noise */
    make_ip(p, sizeof(p), 17, 2);
    serial_ip_line(&e->s, (const uint8_t *)"login: \r\n", 9);
    slip_out(a, p, sizeof(p));
    for (int i = 0; i < a->len; i++) {
        serial_ip_line(&e->s, a->data + i, 1);
    }
    check_packet(e, p, sizeof(p));

    /* Out: the same bytes */
    net_send(e, p, sizeof(p));
    g_assert_cmpmem(e->line->data, e->line->len, a->data, a->len);

    /* The padding of a short frame stays out */
    make_ip(p, 28, 1, 2);
    g_byte_array_set_size(e->line, 0);
    g_byte_array_set_size(a, 0);
    net_send(e, p, 28);
    slip_out(a, p, 28);
    g_assert_cmpmem(e->line->data, e->line->len, a->data, a->len);

    /* A bad header checksum: no packet */
    p[10] ^= 1;
    g_byte_array_set_size(a, 0);
    slip_out(a, p, 28);
    serial_ip_line(&e->s, a->data, a->len);
    g_assert_cmpint(e->net->len, ==, 0);
    end_free(e);
}

/* A packet that is too big for SLIP comes in pieces */
static void test_fragments(void)
{
    End *e = end_new(SERIAL_IP_SLIP, 1);
    End *far = end_new(SERIAL_IP_SLIP, 1);
    uint8_t p[1500], all[1500];
    int got = 0;

    make_ip(p, sizeof(p), 17, 2);
    net_send(e, p, sizeof(p));
    serial_ip_line(&far->s, e->line->data, e->line->len);
    g_assert_cmpint(far->net->len, ==, 2);
    for (int i = 0; i < 2; i++) {
        gsize n;
        const uint8_t *q = g_bytes_get_data(far->net->pdata[i], &n);
        int at = ((q[6] << 8 | q[7]) & 0x1fff) * 8;

        g_assert_cmpint(n, <=, SERIAL_IP_SLIP_MTU);
        g_assert_cmpint(q[6] >> 5, ==, i == 0);
        g_assert_cmpint(at, ==, got);
        memcpy(all + 20 + at, q + 20, n - 20);
        got += n - 20;
    }
    g_assert_cmpmem(all + 20, got, p + 20, sizeof(p) - 20);
    end_free(e);
    end_free(far);
}

/* The guest's SYN asks for 1400 bytes at once, and gets less */
/* TCP data gets PSH on its way to the guest, all else stays as it is */
static void test_push(void)
{
    static const struct {
        uint8_t proto, off, flags, frag;
        int len;
        bool set;
    } t[] = {
        { 6, 0x50, 0x10, 0, 552, true },
        { 6, 0x50, 0x10, 0, 41, true },
        { 6, 0x80, 0x11, 0, 53, true },         /* options; FIN */
        { 6, 0x50, 0x10, 0x20, 552, true },     /* the first fragment */
        { 6, 0x50, 0x18, 0, 552, false },       /* has it */
        { 6, 0x50, 0x10, 0, 40, false },        /* no data */
        { 6, 0x80, 0x10, 0, 52, false },
        { 6, 0x50, 0x02, 0, 48, false },        /* SYN */
        { 6, 0x50, 0x14, 0, 48, false },        /* RST */
        { 6, 0x50, 0x10, 1, 552, false },       /* a later fragment */
        { 17, 0x50, 0x10, 0, 552, false },
    };

    for (int i = 0; i < ARRAY_SIZE(t) * 3; i++) {
        int k = i % ARRAY_SIZE(t), len = t[k].len;
        End *e = end_new(SERIAL_IP_SLIP, 1), *far = end_new(SERIAL_IP_SLIP, 1);
        uint8_t p[552];
        uint32_t pseudo = 6 + len - 20;

        make_ip(p, len, t[k].proto, 2);
        p[6] = t[k].frag == 0x20 ? 0x20 : 0;
        p[7] = t[k].frag == 1;
        put16(p + 10, 0);
        put16(p + 10, sum16(p, 20, 0));
        p[32] = t[k].off;
        p[33] = t[k].flags;
        /* also with the sums where a carry comes */
        put16(p + 38, i / ARRAY_SIZE(t) * 0x7fff);
        for (int j = 12; j < 20; j += 2) {
            pseudo += p[j] << 8 | p[j + 1];
        }
        put16(p + 36, 0);
        put16(p + 36, sum16(p + 20, len - 20, pseudo));
        net_send(e, p, len);
        serial_ip_line(&far->s, e->line->data, e->line->len);
        if (t[k].set) {
            p[33] |= 8;
            put16(p + 36, 0);
            put16(p + 36, sum16(p + 20, len - 20, pseudo));
        }
        check_packet(far, p, len);
        end_free(e);
        end_free(far);
    }
}

static void test_mss(void)
{
    static const uint8_t opts[][8] = {
        { 2, 4, 0x05, 0x78, 1, 1, 1, 0 },
        { 1, 2, 4, 0x05, 0x78, 1, 0, 0 },
        { 3, 3, 0, 2, 4, 0x05, 0x78, 0 },
        { 2, 4, 0x01, 0x00, 0, 0, 0, 0 },       /* small enough */
        { 1, 0, 2, 4, 0x05, 0x78, 0, 0 },       /* after the end */
        { 3, 0, 2, 4, 0x05, 0x78, 0, 0 },       /* a broken one */
        { 1, 1, 1, 1, 1, 1, 2, 4 },             /* cut off */
    };
    static const int at[] = { 2, 3, 5 };

    for (int i = 0; i < ARRAY_SIZE(opts) + 1; i++) {
        int k = i % ARRAY_SIZE(opts);
        End *e = end_new(SERIAL_IP_SLIP, 1);
        g_autoptr(GByteArray) a = g_byte_array_new();
        uint8_t p[48];
        uint32_t pseudo;

        make_ip(p, sizeof(p), 6, 2);
        p[32] = 0x70;
        p[33] = i < ARRAY_SIZE(opts) ? 0x02 : 0x10;     /* SYN; ACK */
        memcpy(p + 40, opts[k], 8);
        pseudo = 6 + 28;
        for (int j = 12; j < 20; j += 2) {
            pseudo += p[j] << 8 | p[j + 1];
        }
        put16(p + 36, 0);
        put16(p + 36, sum16(p + 20, 28, pseudo));
        slip_out(a, p, sizeof(p));
        serial_ip_line(&e->s, a->data, a->len);

        if (i < ARRAY_SIZE(at)) {
            put16(p + 40 + at[i], SERIAL_IP_MSS);
            put16(p + 36, 0);
            put16(p + 36, sum16(p + 20, 28, pseudo));
        }
        check_packet(e, p, sizeof(p));
        end_free(e);
    }
}

/* TCP with compressed headers, as RFC 1144's examples send it */
static void test_cslip(void)
{
    End *e = end_new(SERIAL_IP_SLIP, 1);
    g_autoptr(GByteArray) a = g_byte_array_new();
    uint32_t seq = 0x01fffff0, ack = 5000;
    unsigned id = 77, win = 4096;
    uint8_t p[600], z[600];
    int n = 0;

    for (int i = 0; i < 6; i++) {
        /* What each step sends: 0 full, 1 data, 2 more, 3 ack, 4 big, 5 -n */
        static const int data[] = { 100, 200, 200, 0, 300, 50 };
        int len = 40 + data[i];

        if (i) {
            seq += data[i - 1];
        }
        id += i == 4 ? 300 : 1;
        if (i == 3) {
            ack += 700;
            win -= 300;
        }
        make_ip(p, len, 6, 2);
        put16(p + 4, id);
        put16(p + 10, 0);
        put16(p + 10, sum16(p, 20, 0));
        put16(p + 20, 1025);
        put16(p + 22, 23);
        put32(p + 24, seq);
        put32(p + 28, ack);
        p[32] = 0x50;
        p[33] = i == 5 ? 0x18 : 0x10;
        put16(p + 34, win);
        put16(p + 36, 0x1234);
        put16(p + 38, 0);

        n = 0;
        if (i == 0) {
            memcpy(z, p, len);
            z[0] = 0x75;
            z[9] = 3;           /* connection 3 */
            n = len;
        } else {
            int c = 0x80 | (i == 5 ? 0x10 : 0);
            int nums = 0;
            uint8_t num[16];

            if (i == 2) {
                c |= 15;        /* sequence grew by the last data */
            } else {
                if (i == 3) {
                    unsigned d = (uint16_t)-300;

                    c |= 2 | 4;
                    num[nums++] = 0;
                    put16(num + nums, d);
                    num[nums + 2] = 0;
                    put16(num + nums + 3, 700);
                    nums += 5;
                }
                if (data[i - 1]) {
                    int d = data[i - 1];

                    c |= 8;
                    if (d > 255) {
                        num[nums++] = 0;
                        num[nums++] = d >> 8;
                    }
                    num[nums++] = d;
                }
                if (i == 4) {
                    c |= 0x20;
                    num[nums++] = 0;
                    num[nums++] = 300 >> 8;
                    num[nums++] = 300 & 255;
                }
            }
            if (i == 1) {
                c |= 0x40;
            }
            z[n++] = c;
            if (i == 1) {
                z[n++] = 3;
            }
            z[n++] = 0x12;
            z[n++] = 0x34;
            memcpy(z + n, num, nums);
            n += nums;
            memcpy(z + n, p + 40, data[i]);
            n += data[i];
        }
        g_byte_array_set_size(a, 0);
        slip_out(a, z, n);
        serial_ip_line(&e->s, a->data, a->len);
        check_packet(e, p, len);
    }

    /* After a broken packet, compressed ones wait for a full header */
    serial_ip_line(&e->s, (const uint8_t *)"\xdb\x01x\xc0", 4);
    serial_ip_line(&e->s, a->data, a->len);
    g_assert_cmpint(e->net->len, ==, 0);
    end_free(e);
}

/* Carry the bytes both ways until it is quiet */
static void talk(End *a, End *b)
{
    for (int i = 0; i < 100 && (a->line->len || b->line->len); i++) {
        End *from = a->line->len ? a : b, *to = from == a ? b : a;
        GByteArray *l = from->line;

        from->line = g_byte_array_new();
        serial_ip_line(&to->s, l->data, l->len);
        g_byte_array_unref(l);
    }
    g_assert_cmpint(a->line->len + b->line->len, ==, 0);
}

static void test_ppp(void)
{
    End *a = end_new(SERIAL_IP_PPP, 1), *b = end_new(SERIAL_IP_PPP, 2);
    uint8_t p[1500];

    talk(a, b);
    /* The server lets the guest ask for its address first */
    g_assert_false(a->s.up);
    g_assert_cmpint(serial_ip_tick(&a->s, 1000), ==, 1500);
    serial_ip_tick(&b->s, 2500);
    talk(b, a);
    g_assert_true(a->s.up);
    g_assert_true(b->s.up);
    g_assert_cmpint(serial_ip_tick(&a->s, 1000000), ==, -1);
    g_assert_cmpmem(b->s.ask_ip, 4, config.guest, 4);
    /* With no control character on the list, they go out as they are */
    g_assert_cmphex(a->s.tx_accm, ==, 0);

    make_ip(p, sizeof(p), 17, 2);
    net_send(a, p, sizeof(p));
    talk(a, b);
    check_packet(b, p, sizeof(p));
    make_ip(p, 40, 1, 3);
    net_send(b, p, 40);
    talk(a, b);
    check_packet(a, p, 40);

    /* One end leaves */
    serial_ip_close(&a->s);
    talk(a, b);
    g_assert_true(b->s.ended);
    end_free(a);
    end_free(b);
}

/* The guest starts: SERIAL_IP_AUTO waits, then follows */
static void test_auto(void)
{
    End *a = end_new(SERIAL_IP_AUTO, 1), *b;
    g_autoptr(GByteArray) slip = g_byte_array_new();
    uint8_t p[100];

    make_ip(p, sizeof(p), 17, 2);
    slip_out(slip, p, sizeof(p));

    g_assert_cmpint(serial_ip_tick(&a->s, 5000), ==, -1);
    serial_ip_line(&a->s, (const uint8_t *)"~\xc0 hello ~~\xc0\xc0", 14);
    g_assert_cmpint(a->line->len, ==, 0);

    serial_ip_line(&a->s, slip->data, slip->len);
    check_packet(a, p, sizeof(p));
    net_send(a, p, sizeof(p));
    g_assert_cmpmem(a->line->data, a->line->len, slip->data, slip->len);
    g_byte_array_set_size(a->line, 0);

    b = end_new(SERIAL_IP_PPP, 2);
    talk(b, a);
    serial_ip_tick(&b->s, 9000);
    talk(b, a);
    g_assert_true(a->s.up && b->s.up);
    g_assert_cmpint(a->s.proto, ==, SERIAL_IP_PPP);
    net_send(b, p, sizeof(p));
    talk(a, b);
    check_packet(a, p, sizeof(p));

    /* PPP ends: it listens again */
    serial_ip_close(&b->s);
    talk(a, b);
    g_assert_false(a->s.ended);
    serial_ip_line(&a->s, slip->data, slip->len);
    check_packet(a, p, sizeof(p));
    end_free(a);
    end_free(b);
}

/* PPP with a lost request, and with nobody there */
static void test_ppp_retry(void)
{
    End *a = end_new(SERIAL_IP_PPP, 1), *b = end_new(SERIAL_IP_PPP, 2);
    int64_t now = 1000;
    int wait;

    g_byte_array_set_size(a->line, 0);
    talk(a, b);
    g_assert_false(a->s.up && b->s.up);
    for (int i = 0; i < 3; i++) {
        now += 3000;
        serial_ip_tick(&a->s, now);
        serial_ip_tick(&b->s, now);
        talk(a, b);
    }
    g_assert_true(a->s.up && b->s.up);
    end_free(a);
    end_free(b);

    a = end_new(SERIAL_IP_PPP, 1);
    now = 1000;
    while ((wait = serial_ip_tick(&a->s, now)) >= 0) {
        g_assert_cmpint(wait, >, 0);
        now += wait;
    }
    g_assert_true(a->s.ended);
    g_assert_cmpint(now, <, 60000);
    end_free(a);
}

/* What the guest asks for in one request, and our answer */
static void test_ppp_options(void)
{
    /* LCP request 7: MRU 576, authentication PAP, no magic number */
    static const uint8_t req[] = {
        0x7e, 0xff, 0x7d, 0x23, 0xc0, 0x21, 0x7d, 0x21, 0x7d, 0x27, 0x7d,
        0x20, 0x7d, 0x2c, 0x7d, 0x21, 0x7d, 0x24, 0x7d, 0x22, 0x40, 0x7d,
        0x23, 0x7d, 0x24, 0xc0, 0x23,
    };
    End *a = end_new(SERIAL_IP_AUTO, 1);
    uint16_t fcs = 0xffff;
    bool esc = false;
    uint8_t tail[2];

    serial_ip_line(&a->s, req, sizeof(req));
    for (int i = 1; i < sizeof(req); i++) {
        uint8_t c = req[i];

        if (c == 0x7d) {
            esc = true;
            continue;
        }
        c ^= esc ? 0x20 : 0;
        esc = false;
        fcs ^= c;
        for (int j = 0; j < 8; j++) {
            fcs = fcs & 1 ? fcs >> 1 ^ 0x8408 : fcs >> 1;
        }
    }
    tail[0] = ~fcs;
    tail[1] = ~fcs >> 8;
    for (int i = 0; i < 2; i++) {
        uint8_t e[2] = { 0x7d, tail[i] ^ 0x20 };

        serial_ip_line(&a->s, e, 2);
    }
    serial_ip_line(&a->s, req, 1);

    /* Our own request, then a reject with the authentication alone */
    g_assert_cmpint(a->s.proto, ==, SERIAL_IP_PPP);
    g_assert_nonnull(memmem(a->line->data, a->line->len,
        "\xc0\x21\x7d\x24\x7d\x27\x7d\x20\x7d\x28\x7d\x23\x7d\x24\xc0\x23",
        16));
    end_free(a);
}

/* No bytes from the guest may do harm */
static void test_noise(void)
{
    static const uint8_t likely[] = {
        0xc0, 0xdb, 0xdc, 0xdd, 0x7e, 0x7d, 0x45, 0x75, 0x80, 0xff, 0x03,
        0xc0, 0x21, 0x80, 0x00, 0x01,
    };
    SerialIpProto modes[] = { SERIAL_IP_AUTO, SERIAL_IP_SLIP, SERIAL_IP_PPP };

    for (int m = 0; m < 3; m++) {
        End *e = end_new(modes[m], 1);
        GRand *r = g_rand_new_with_seed(m);
        int64_t now = 1000;

        for (int i = 0; i < 20000; i++) {
            uint8_t b[64];

            for (int j = 0; j < sizeof(b); j++) {
                b[j] = g_rand_int(r);
                if (b[j] & 1) {
                    b[j] = likely[g_rand_int(r) % sizeof(likely)];
                }
            }
            serial_ip_line(&e->s, b, sizeof(b));
            serial_ip_net(&e->s, b, sizeof(b));
            serial_ip_tick(&e->s, now += 10);
            g_byte_array_set_size(e->line, 0);
            g_ptr_array_set_size(e->net, 0);
        }
        g_rand_free(r);
        end_free(e);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/serial-ip/slip", test_slip);
    g_test_add_func("/serial-ip/fragments", test_fragments);
    g_test_add_func("/serial-ip/mss", test_mss);
    g_test_add_func("/serial-ip/push", test_push);
    g_test_add_func("/serial-ip/cslip", test_cslip);
    g_test_add_func("/serial-ip/ppp", test_ppp);
    g_test_add_func("/serial-ip/auto", test_auto);
    g_test_add_func("/serial-ip/ppp-retry", test_ppp_retry);
    g_test_add_func("/serial-ip/ppp-options", test_ppp_options);
    g_test_add_func("/serial-ip/noise", test_noise);
    return g_test_run();
}
