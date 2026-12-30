/*
 * IP over a serial line: SLIP, CSLIP and PPP for the guest
 *
 * This is the far end of the guest's serial line. It takes the guest's
 * IP packets out of SLIP or PPP and gives them to a virtual Ethernet
 * (libslirp's NAT), and the other way round.
 *
 * SLIP (RFC 1055): the guest sets its own address, any address works.
 * CSLIP (RFC 1144): we take the guest's compressed TCP headers, but
 * send ours in full, which every CSLIP accepts.
 * PPP (RFC 1661, 1662): LCP and IPCP. No password. The guest gets an
 * address and a DNS server (RFC 1877) if it asks, or keeps its own.
 * SERIAL_IP_AUTO: the first good SLIP packet or PPP frame decides.
 *
 * Plain C with no other parts of the emulator: LEMU has this file as
 * chardev/serial-ip.c, Hatari as src/serial-ip.c. Keep them the same.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#if __has_include("qemu/osdep.h")
#include "qemu/osdep.h"
#endif
#include <string.h>
#include "serial-ip.h"

/* The guest's end of the virtual Ethernet, and libslirp's */
static const uint8_t mac_guest[6] = { 0x52, 0x54, 0x00, 0x53, 0x4c, 0x49 };
static const uint8_t mac_net[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

static unsigned rd16(const uint8_t *p)
{
    return p[0] << 8 | p[1];
}

static void wr16(uint8_t *p, unsigned v)
{
    p[0] = v >> 8;
    p[1] = v;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)rd16(p) << 16 | rd16(p + 2);
}

static void wr32(uint8_t *p, uint32_t v)
{
    wr16(p, v >> 16);
    wr16(p + 2, v);
}

/* The checksum of an IP header: 0 if it is good */
static unsigned ip_sum(const uint8_t *p, int len)
{
    uint32_t sum = 0;

    for (int i = 0; i < len; i += 2) {
        sum += rd16(p + i);
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return ~sum & 0xffff;
}

/* The length of the IPv4 packet in @p, or 0 if there is none */
static int ip_len(const uint8_t *p, int len)
{
    int hl, total;

    if (len < 20 || p[0] >> 4 != 4) {
        return 0;
    }
    hl = (p[0] & 15) * 4;
    total = rd16(p + 2);
    if (hl < 20 || total < hl || total > len || ip_sum(p, hl)) {
        return 0;
    }
    return total;
}

/* To the network */

static void eth_header(uint8_t *f, unsigned type)
{
    memcpy(f, mac_net, 6);
    memcpy(f + 6, mac_guest, 6);
    wr16(f + 12, type);
}

/* Tell the network that @ip is here */
static void arp_reply(SerialIp *s, const uint8_t *ip, const uint8_t *to_ip,
                      const uint8_t *to_mac)
{
    uint8_t f[60] = { 0 };

    eth_header(f, 0x0806);
    wr16(f + 14, 1);            /* Ethernet */
    wr16(f + 16, 0x0800);
    f[18] = 6;
    f[19] = 4;
    wr16(f + 20, 2);            /* reply */
    memcpy(f + 22, mac_guest, 6);
    memcpy(f + 28, ip, 4);
    memcpy(f + 32, to_mac, 6);
    memcpy(f + 38, to_ip, 4);
    s->ops->net(s->opaque, f, sizeof(f));
}

/* The guest opens a TCP connection: don't let it ask for big segments */
static void tcp_mss(uint8_t *p, int len)
{
    int hl = (p[0] & 15) * 4;
    uint8_t *t = p + hl, *o, *end;

    if (p[9] != 6 || (rd16(p + 6) & 0x3fff) || len < hl + 20 || !(t[13] & 2)) {
        return;
    }
    end = t + (t[12] >> 4) * 4;
    if (end > p + len) {
        return;
    }
    for (o = t + 20; o + 4 <= end && o[0]; o += o[0] == 1 ? 1 : o[1]) {
        if (o[0] == 2 && o[1] == 4 && rd16(o + 2) > SERIAL_IP_MSS) {
            uint8_t was[2] = { o[2], o[3] };
            int odd = (o - t) & 1;
            uint32_t sum;

            wr16(o + 2, SERIAL_IP_MSS);
            /* RFC 1624 */
            sum = (~rd16(t + 16) & 0xffff) +
                  (~(was[odd] << 8 | was[!odd]) & 0xffff) +
                  (o[2 + odd] << 8 | o[2 + !odd]);
            sum = (sum & 0xffff) + (sum >> 16);
            sum = (sum & 0xffff) + (sum >> 16);
            wr16(t + 16, ~sum);
        }
        if (o[0] != 1 && o[1] < 2) {
            return;
        }
    }
}

/* A packet from the guest. Returns false if it is not a good one. */
static bool ip_from_guest(SerialIp *s, const uint8_t *p, int len)
{
    len = ip_len(p, len);
    if (!len) {
        s->bad++;
        return false;
    }
    s->rx++;
    if (memcmp(p + 12, s->guest, 4) && rd32(p + 12)) {
        memcpy(s->guest, p + 12, 4);
        arp_reply(s, s->guest, s->cfg.gateway, mac_net);
    }
    eth_header(s->frame, 0x0800);
    memcpy(s->frame + 14, p, len);
    tcp_mss(s->frame + 14, len);
    s->ops->net(s->opaque, s->frame, 14 + len);
    return true;
}

/* SLIP */

#define SLIP_END        0xc0
#define SLIP_ESC        0xdb
#define SLIP_ESC_END    0xdc
#define SLIP_ESC_ESC    0xdd

static void slip_send(SerialIp *s, const uint8_t *p, int len)
{
    uint8_t *o = s->out;

    *o++ = SLIP_END;            /* ends what noise there was */
    for (int i = 0; i < len; i++) {
        if (p[i] == SLIP_END) {
            *o++ = SLIP_ESC;
            *o++ = SLIP_ESC_END;
        } else if (p[i] == SLIP_ESC) {
            *o++ = SLIP_ESC;
            *o++ = SLIP_ESC_ESC;
        } else {
            *o++ = p[i];
        }
    }
    *o++ = SLIP_END;
    s->ops->line(s->opaque, s->out, o - s->out);
}

/* A number in a compressed header: 1 to 255, or 0 and two bytes */
static bool vj_num(const uint8_t **p, const uint8_t *end, unsigned *v)
{
    if (*p < end && **p) {
        *v = *(*p)++;
        return true;
    }
    if (end - *p < 3) {
        return false;
    }
    *v = rd16(*p + 1);
    *p += 3;
    return true;
}

/*
 * A TCP packet with a compressed header, or a full one that starts a
 * connection (RFC 1144): put the full packet in @out, SERIAL_IP_MRU
 * bytes. Returns its length, 0 if it is lost.
 */
static int vj_uncompress(SerialIp *s, const uint8_t *in, int len,
                         uint8_t *out)
{
    const uint8_t *p = in, *end = in + len;
    uint8_t *ip, *tcp;
    unsigned changes, v = 0;
    int hl, data;

    if (!(in[0] & 0x80)) {
        /* All of it, with the connection's number for the protocol */
        if (len < 40 || in[9] >= VJ_STATES) {
            goto lost;
        }
        hl = (in[0] & 15) * 4;
        if (hl < 20 || len < hl + 20) {
            goto lost;
        }
        hl += (in[hl + 12] >> 4) * 4;
        if (hl < 40 || hl > len || hl > VJ_HDR) {
            goto lost;
        }
        memcpy(out, in, len);
        out[0] = 0x40 | (in[0] & 15);
        out[9] = 6;
        s->vj_last = in[9];
        memcpy(s->vj[s->vj_last].hdr, out, hl);
        s->vj[s->vj_last].len = hl;
        return len;
    }

    changes = *p++;
    if (changes & 0x40) {
        if (p == end || *p >= VJ_STATES) {
            goto lost;
        }
        s->vj_last = *p++;
    }
    if (s->vj_last < 0 || !s->vj[s->vj_last].len || end - p < 2) {
        goto lost;
    }
    ip = s->vj[s->vj_last].hdr;
    hl = s->vj[s->vj_last].len;
    tcp = ip + (ip[0] & 15) * 4;
    data = rd16(ip + 2) - hl;   /* what the last packet carried */
    memcpy(tcp + 16, p, 2);
    p += 2;
    tcp[13] = (tcp[13] & ~8) | (changes & 0x10 ? 8 : 0);        /* PUSH */
    switch (changes & 15) {
    case 11:                    /* typed characters that came back */
        wr32(tcp + 8, rd32(tcp + 8) + data);
        wr32(tcp + 4, rd32(tcp + 4) + data);
        break;
    case 15:                    /* the next data of a transfer */
        wr32(tcp + 4, rd32(tcp + 4) + data);
        break;
    default:
        tcp[13] &= ~0x20;
        if (changes & 1) {      /* URG */
            if (!vj_num(&p, end, &v)) {
                goto lost;
            }
            tcp[13] |= 0x20;
            wr16(tcp + 18, v);
        }
        if (changes & 2) {      /* window */
            if (!vj_num(&p, end, &v)) {
                goto lost;
            }
            wr16(tcp + 14, rd16(tcp + 14) + v);
        }
        if (changes & 4) {      /* ack */
            if (!vj_num(&p, end, &v)) {
                goto lost;
            }
            wr32(tcp + 8, rd32(tcp + 8) + v);
        }
        if (changes & 8) {      /* sequence */
            if (!vj_num(&p, end, &v)) {
                goto lost;
            }
            wr32(tcp + 4, rd32(tcp + 4) + v);
        }
        break;
    }
    v = 1;
    if ((changes & 0x20) && !vj_num(&p, end, &v)) {
        goto lost;
    }
    wr16(ip + 4, rd16(ip + 4) + v);
    data = end - p;
    if (hl + data > SERIAL_IP_MRU) {
        goto lost;
    }
    wr16(ip + 2, hl + data);
    wr16(ip + 10, 0);
    wr16(ip + 10, ip_sum(ip, (ip[0] & 15) * 4));
    memcpy(out, ip, hl);
    memcpy(out + hl, p, data);
    return hl + data;

lost:
    /* Every later header builds on this one: wait for a full one */
    s->vj_last = -1;
    return 0;
}

static void slip_packet(SerialIp *s)
{
    const uint8_t *p = s->sbuf;
    int len = s->slen;

    if ((p[0] & 0x80) || p[0] >> 4 == 7) {
        len = vj_uncompress(s, p, len, s->frag);
        if (!len) {
            s->bad++;
            return;
        }
        p = s->frag;
    }
    if (s->proto != SERIAL_IP_SLIP) {
        /* Not known yet: a good packet makes it SLIP */
        if (!ip_len(p, len)) {
            return;
        }
        s->proto = SERIAL_IP_SLIP;
        s->mtu = SERIAL_IP_SLIP_MTU;
        s->up = true;
    }
    ip_from_guest(s, p, len);
}

static void slip_byte(SerialIp *s, uint8_t c)
{
    if (c == SLIP_END) {
        if (s->slen && !s->sbad && !s->sesc) {
            slip_packet(s);
        } else if (s->sbad || s->sesc) {
            s->vj_last = -1;
        }
        s->slen = 0;
        s->sesc = s->sbad = false;
        return;
    }
    if (c == SLIP_ESC) {
        s->sesc = true;
        return;
    }
    if (s->sesc) {
        s->sesc = false;
        if (c == SLIP_ESC_END) {
            c = SLIP_END;
        } else if (c == SLIP_ESC_ESC) {
            c = SLIP_ESC;
        } else {
            s->sbad = true;
        }
    }
    if (s->slen < (int)sizeof(s->sbuf)) {
        s->sbuf[s->slen++] = c;
    } else {
        s->sbad = true;
    }
}

/* PPP */

#define PPP_FLAG        0x7e
#define PPP_ESC         0x7d
#define PPP_FCS_GOOD    0xf0b8

#define PPP_IP          0x0021
#define PPP_IPCP        0x8021
#define PPP_LCP         0xc021

#define CONF_REQ        1
#define CONF_ACK        2
#define CONF_NAK        3
#define CONF_REJ        4
#define TERM_REQ        5
#define TERM_ACK        6
#define CODE_REJ        7
#define PROT_REJ        8
#define ECHO_REQ        9
#define ECHO_REP        10
#define DISCARD_REQ     11
#define IDENT           12
#define TIME_LEFT       13

#define LCP_MRU         1
#define LCP_ACCM        2
#define LCP_MAGIC       5
#define LCP_PFC         7
#define LCP_ACFC        8

#define IPCP_ADDR       3
#define IPCP_DNS1       129
#define IPCP_DNS2       131

/* States of a control protocol */
enum {
    PPP_CLOSED,                 /* waits for the guest's request */
    PPP_REQ_SENT,
    PPP_ACK_RCVD,               /* the guest took our request */
    PPP_ACK_SENT,               /* we took the guest's */
    PPP_OPENED,
};

/* Bits in PppFsm.rejected */
#define NO_ACCM         1
#define NO_MAGIC        2
#define NO_ADDR         1

#define PPP_RETRY_MS    3000
#define PPP_PATIENCE_MS 1500
#define PPP_NEVER       INT64_MAX
#define PPP_TRIES       10

static uint16_t ppp_fcs(uint16_t fcs, uint8_t c)
{
    fcs ^= c;
    for (int i = 0; i < 8; i++) {
        fcs = fcs & 1 ? fcs >> 1 ^ 0x8408 : fcs >> 1;
    }
    return fcs;
}

static void ppp_send(SerialIp *s, unsigned proto, const uint8_t *p, int len)
{
    /* LCP goes out in the form that needs no agreement */
    bool plain = proto == PPP_LCP;
    uint32_t accm = plain ? 0xffffffff : s->tx_accm;
    uint8_t head[4] = { 0xff, 0x03, proto >> 8, proto };
    uint8_t tail[2];
    uint8_t *o = s->out;
    uint16_t fcs = 0xffff;
    int from = !plain && s->tx_acfc ? 2 : 0;
    int total = sizeof(head) + len + sizeof(tail);

    *o++ = PPP_FLAG;
    for (int i = from; i < total; i++) {
        uint8_t c;

        if (i == 2 && !plain && s->tx_pfc && proto < 0x100) {
            continue;
        }
        if (i < (int)sizeof(head)) {
            c = head[i];
        } else if (i < (int)sizeof(head) + len) {
            c = p[i - sizeof(head)];
        } else {
            if (i == (int)sizeof(head) + len) {
                tail[0] = ~fcs;
                tail[1] = ~fcs >> 8;
            }
            c = tail[i - sizeof(head) - len];
        }
        fcs = ppp_fcs(fcs, c);
        if (c == PPP_FLAG || c == PPP_ESC || (c < 0x20 && (accm >> c & 1))) {
            *o++ = PPP_ESC;
            c ^= 0x20;
        }
        *o++ = c;
    }
    *o++ = PPP_FLAG;
    s->ops->line(s->opaque, s->out, o - s->out);
}

/* Send a control packet; @len bytes of data */
static void ppp_control(SerialIp *s, unsigned proto, int code, int id,
                        const uint8_t *data, int len)
{
    uint8_t *p = s->frag;

    if (len > SERIAL_IP_PPP_MTU - 4) {
        len = SERIAL_IP_PPP_MTU - 4;
    }
    memmove(p + 4, data, len);
    p[0] = code;
    p[1] = id;
    wr16(p + 2, 4 + len);
    ppp_send(s, proto, p, 4 + len);
}

static void ppp_request(SerialIp *s, PppFsm *f)
{
    uint8_t opt[16];
    int n = 0;

    if (f->proto == PPP_LCP) {
        if (!(f->rejected & NO_ACCM)) {
            opt[n++] = LCP_ACCM;
            opt[n++] = 6;
            wr32(opt + n, s->ask_accm);
            n += 4;
        }
        if (!(f->rejected & NO_MAGIC)) {
            opt[n++] = LCP_MAGIC;
            opt[n++] = 6;
            wr32(opt + n, s->magic);
            n += 4;
        }
    } else if (!(f->rejected & NO_ADDR)) {
        opt[n++] = IPCP_ADDR;
        opt[n++] = 6;
        memcpy(opt + n, s->ask_ip, 4);
        n += 4;
    }
    f->next = s->now + PPP_RETRY_MS;
    ppp_control(s, f->proto, CONF_REQ, ++f->id, opt, n);
}

static void ppp_open(SerialIp *s, PppFsm *f)
{
    f->state = PPP_REQ_SENT;
    f->tries = PPP_TRIES;
    f->rejected = 0;
    ppp_request(s, f);
}

static void ppp_new_magic(SerialIp *s)
{
    do {
        s->cfg.seed = s->cfg.seed * 1664525 + 1013904223;
        s->magic = s->cfg.seed ^ s->cfg.seed >> 15;
    } while (!s->magic);
}

/* The layer above has to start again */
static void ppp_down(SerialIp *s, PppFsm *f)
{
    s->up = false;
    if (f == &s->lcp) {
        s->ipcp.state = PPP_CLOSED;
        s->rx_accm = s->tx_accm = 0xffffffff;
        s->tx_pfc = s->tx_acfc = false;
        s->mtu = SERIAL_IP_PPP_MTU;
    }
}

static void ppp_begin(SerialIp *s)
{
    s->proto = SERIAL_IP_PPP;
    s->ended = false;
    s->ask_accm = s->cfg.accm;
    memcpy(s->ask_ip, s->cfg.gateway, 4);
    ppp_new_magic(s);
    ppp_down(s, &s->lcp);
    ppp_open(s, &s->lcp);
}

/* The guest closed the line, or does not answer */
static void ppp_end(SerialIp *s)
{
    ppp_down(s, &s->lcp);
    s->lcp.state = PPP_CLOSED;
    if (s->mode == SERIAL_IP_AUTO) {
        s->proto = SERIAL_IP_AUTO;
    } else {
        s->ended = true;
    }
}

static void ppp_opened(SerialIp *s, PppFsm *f)
{
    f->state = PPP_OPENED;
    if (f == &s->lcp) {
        s->rx_accm = f->rejected & NO_ACCM ? 0xffffffff : s->ask_accm;
        /* Let the guest ask first: it may not listen for IPCP yet */
        s->ipcp.state = PPP_CLOSED;
        s->ipcp.next = s->now + PPP_PATIENCE_MS;
    } else {
        s->up = true;
    }
}

/*
 * One option of the guest's request, @o with @len bytes. Returns
 * CONF_ACK, CONF_REJ, or CONF_NAK with the value we want put in it.
 */
static int ppp_option(SerialIp *s, unsigned proto, uint8_t *o, int len)
{
    static const uint8_t none[4];

    if (proto == PPP_LCP) {
        switch (o[0]) {
        case LCP_MRU:
            if (len != 4) {
                return CONF_REJ;
            }
            if (rd16(o + 2) < 128) {
                wr16(o + 2, 128);
                return CONF_NAK;
            }
            return CONF_ACK;
        case LCP_ACCM:
            return len == 6 ? CONF_ACK : CONF_REJ;
        case LCP_MAGIC:
            if (len != 6) {
                return CONF_REJ;
            }
            if (!rd32(o + 2) || rd32(o + 2) == s->magic) {
                /* Our own request came back, or a guest without a clock */
                ppp_new_magic(s);
                wr32(o + 2, s->magic);
                ppp_new_magic(s);
                return CONF_NAK;
            }
            return CONF_ACK;
        case LCP_PFC:
        case LCP_ACFC:
            return len == 2 ? CONF_ACK : CONF_REJ;
        }
        return CONF_REJ;
    }
    if (len != 6) {
        return CONF_REJ;
    }
    switch (o[0]) {
    case IPCP_ADDR:
        if (!memcmp(o + 2, none, 4) || !memcmp(o + 2, s->ask_ip, 4)) {
            /* It has none, or ours */
            memcpy(o + 2, memcmp(s->ask_ip, s->cfg.guest, 4) ?
                          s->cfg.guest : s->cfg.gateway, 4);
            return CONF_NAK;
        }
        return CONF_ACK;
    case IPCP_DNS1:
    case IPCP_DNS2:
        if (!memcmp(o + 2, none, 4)) {
            memcpy(o + 2, s->cfg.dns, 4);
            return CONF_NAK;
        }
        return CONF_ACK;
    }
    return CONF_REJ;
}

/* We agreed to the guest's LCP request: send like it wants */
static void ppp_use(SerialIp *s, const uint8_t *o, int len)
{
    s->tx_accm = 0xffffffff;
    s->tx_pfc = s->tx_acfc = false;
    s->mtu = SERIAL_IP_PPP_MTU;
    for (; len >= 2; len -= o[1], o += o[1]) {
        switch (o[0]) {
        case LCP_MRU:
            if ((int)rd16(o + 2) < s->mtu) {
                s->mtu = rd16(o + 2);
            }
            break;
        case LCP_ACCM:
            s->tx_accm = rd32(o + 2);
            break;
        case LCP_PFC:
            s->tx_pfc = true;
            break;
        case LCP_ACFC:
            s->tx_acfc = true;
            break;
        }
    }
}

/* The guest's request: take it, or say what we want */
static void ppp_conf_req(SerialIp *s, PppFsm *f, int id, uint8_t *opt,
                         int len)
{
    uint8_t reply[SERIAL_IP_PPP_MTU - 4];
    int answer = CONF_ACK, n = 0;

    if (len > (int)sizeof(reply)) {
        return;
    }
    for (int i = 0; i < len; i += opt[i + 1]) {
        uint8_t o[256];
        int l, r;

        if (len - i < 2 || opt[i + 1] < 2 || opt[i + 1] > len - i) {
            return;
        }
        l = opt[i + 1];
        memcpy(o, opt + i, l);
        r = ppp_option(s, f->proto, o, l);
        if (r > answer) {
            /* Options we don't know go first, alone */
            answer = r;
            n = 0;
        }
        if (r == answer) {
            memcpy(reply + n, o, l);
            n += l;
        }
    }

    if (f->state == PPP_OPENED || f->state == PPP_CLOSED) {
        /* The guest starts, or starts again */
        ppp_down(s, f);
        ppp_open(s, f);
    }
    ppp_control(s, f->proto, answer, id, reply, n);
    if (answer != CONF_ACK) {
        if (f->state == PPP_ACK_SENT) {
            f->state = PPP_REQ_SENT;
        }
        return;
    }
    if (f == &s->lcp) {
        ppp_use(s, opt, len);
    }
    if (f->state == PPP_ACK_RCVD) {
        ppp_opened(s, f);
    } else {
        f->state = PPP_ACK_SENT;
    }
}

/* The guest wants other values than we asked for */
static void ppp_conf_nak(SerialIp *s, PppFsm *f, bool rej,
                         const uint8_t *o, int len)
{
    for (; len >= 2 && o[1] >= 2 && o[1] <= len; len -= o[1], o += o[1]) {
        if (f == &s->lcp && o[0] == LCP_ACCM) {
            if (rej) {
                f->rejected |= NO_ACCM;
            } else if (o[1] == 6) {
                s->ask_accm |= rd32(o + 2);
            }
        } else if (f == &s->lcp && o[0] == LCP_MAGIC) {
            if (rej) {
                f->rejected |= NO_MAGIC;
            } else {
                ppp_new_magic(s);
            }
        } else if (f == &s->ipcp && o[0] == IPCP_ADDR) {
            if (rej) {
                f->rejected |= NO_ADDR;
            } else if (o[1] == 6) {
                /* Any name for our end will do */
                memcpy(s->ask_ip, o + 2, 4);
            }
        }
    }
    if (f->tries > 0) {
        f->tries--;
        ppp_request(s, f);
    }
}

static void ppp_fsm(SerialIp *s, PppFsm *f, uint8_t *p, int len)
{
    int code, id, n;

    if (len < 4) {
        return;
    }
    code = p[0];
    id = p[1];
    n = rd16(p + 2);
    if (n < 4 || n > len) {
        return;
    }
    n -= 4;
    switch (code) {
    case CONF_REQ:
        ppp_conf_req(s, f, id, p + 4, n);
        break;
    case CONF_ACK:
        if (id != f->id) {
            break;
        }
        if (f->state == PPP_REQ_SENT) {
            f->state = PPP_ACK_RCVD;
            f->tries = PPP_TRIES;
        } else if (f->state == PPP_ACK_SENT) {
            ppp_opened(s, f);
        }
        break;
    case CONF_NAK:
    case CONF_REJ:
        if (id == f->id && (f->state == PPP_REQ_SENT ||
                            f->state == PPP_ACK_SENT)) {
            ppp_conf_nak(s, f, code == CONF_REJ, p + 4, n);
        }
        break;
    case TERM_REQ:
        ppp_control(s, f->proto, TERM_ACK, id, NULL, 0);
        if (f == &s->lcp) {
            ppp_end(s);
        } else {
            ppp_down(s, f);
            f->state = PPP_CLOSED;
            f->next = PPP_NEVER;
        }
        break;
    case PROT_REJ:
        if (f == &s->lcp && n >= 2 && rd16(p + 4) == PPP_IPCP) {
            /* A guest without IP */
            ppp_control(s, PPP_LCP, TERM_REQ, ++f->id, NULL, 0);
            ppp_end(s);
        }
        break;
    case ECHO_REQ:
        if (f == &s->lcp && f->state == PPP_OPENED && n >= 4) {
            wr32(p + 4, f->rejected & NO_MAGIC ? 0 : s->magic);
            ppp_control(s, PPP_LCP, ECHO_REP, id, p + 4, n);
        }
        break;
    case TERM_ACK:
    case CODE_REJ:
    case ECHO_REP:
    case DISCARD_REQ:
    case IDENT:
    case TIME_LEFT:
        break;
    default:
        ppp_control(s, f->proto, CODE_REJ, ++s->rej_id, p, n + 4);
        break;
    }
}

/* A good frame, without its checksum */
static void ppp_frame(SerialIp *s, uint8_t *p, int len)
{
    unsigned proto;

    if (len >= 2 && p[0] == 0xff && p[1] == 0x03) {
        p += 2;
        len -= 2;
    }
    if (len >= 1 && (p[0] & 1)) {
        proto = *p++;
        len--;
    } else if (len >= 2) {
        proto = rd16(p);
        p += 2;
        len -= 2;
    } else {
        return;
    }

    if (s->proto != SERIAL_IP_PPP) {
        /* Not known yet, or SLIP until now: only LCP starts PPP */
        if (proto != PPP_LCP || len < 4 || p[0] != CONF_REQ) {
            return;
        }
        ppp_begin(s);
    }
    if (proto == PPP_LCP) {
        ppp_fsm(s, &s->lcp, p, len);
    } else if (s->lcp.state != PPP_OPENED) {
        /* Too early */
    } else if (proto == PPP_IPCP) {
        ppp_fsm(s, &s->ipcp, p, len);
    } else if (proto == PPP_IP) {
        if (s->up) {
            ip_from_guest(s, p, len);
        }
    } else {
        /* Say no, with what came: CCP, IPV6CP, IPXCP, ATCP... */
        uint8_t *rej = s->frame;

        len = len > 1000 ? 1000 : len;
        wr16(rej, proto);
        memcpy(rej + 2, p, len);
        ppp_control(s, PPP_LCP, PROT_REJ, ++s->rej_id, rej, 2 + len);
    }
}

static void ppp_byte(SerialIp *s, uint8_t c)
{
    if (c == PPP_FLAG) {
        if (s->plen && !s->pbad && !s->pesc) {
            uint16_t fcs = 0xffff;

            for (int i = 0; i < s->plen; i++) {
                fcs = ppp_fcs(fcs, s->pbuf[i]);
            }
            if (fcs == PPP_FCS_GOOD && s->plen > 3) {
                ppp_frame(s, s->pbuf, s->plen - 2);
            } else {
                s->bad += s->proto == SERIAL_IP_PPP;
            }
        }
        s->plen = 0;
        s->pesc = s->pbad = false;
        return;
    }
    if (c < 0x20 && (s->rx_accm >> c & 1)) {
        return;                 /* the line put it in */
    }
    if (c == PPP_ESC) {
        s->pesc = true;
        return;
    }
    if (s->pesc) {
        s->pesc = false;
        c ^= 0x20;
    }
    if (s->plen < (int)sizeof(s->pbuf)) {
        s->pbuf[s->plen++] = c;
    } else {
        s->pbad = true;
    }
}

/* To the guest */

static void ip_send(SerialIp *s, const uint8_t *p, int len)
{
    s->tx++;
    if (s->proto == SERIAL_IP_PPP) {
        ppp_send(s, PPP_IP, p, len);
    } else {
        slip_send(s, p, len);
    }
}

/*
 * Set PSH on all TCP data. Without it, Minix keeps the data back until 4096
 * bytes are there. After a short segment its window has no room for so many,
 * and the connection stops for ever.
 */
static const uint8_t *tcp_push(SerialIp *s, const uint8_t *p, int len)
{
    int hl = (p[0] & 15) * 4;
    uint8_t *t = s->push + hl;
    uint32_t sum;

    if (p[9] != 6 || (rd16(p + 6) & 0x1fff) || len < hl + 20 ||
        (p[hl + 13] & 0x0e) || len <= hl + (p[hl + 12] >> 4) * 4) {
        return p;       /* no data, or it has SYN, RST or PSH */
    }
    memcpy(s->push, p, len);
    t[13] |= 8;
    sum = (~rd16(t + 16) & 0xffff) + 8;
    wr16(t + 16, ~((sum & 0xffff) + (sum >> 16)));
    return s->push;
}

/* A packet from the network: cut it if the guest can't take it whole */
static void ip_to_guest(SerialIp *s, const uint8_t *p, int len)
{
    uint8_t *f = s->frag;
    int hl, flags, step, n;

    len = ip_len(p, len);
    if (!len || !s->up) {
        return;
    }
    p = tcp_push(s, p, len);
    if (len <= s->mtu) {
        ip_send(s, p, len);
        return;
    }
    hl = (p[0] & 15) * 4;
    flags = rd16(p + 6);
    step = (s->mtu - hl) & ~7;
    for (int at = hl; at < len; at += n) {
        bool more = (flags & 0x2000) || len - at > step;

        n = len - at > step ? step : len - at;
        memcpy(f, p, hl);
        memcpy(f + hl, p + at, n);
        wr16(f + 2, hl + n);
        wr16(f + 6, ((flags & 0x1fff) + (at - hl) / 8) | (more ? 0x2000 : 0));
        wr16(f + 10, 0);
        wr16(f + 10, ip_sum(f, hl));
        ip_send(s, f, hl + n);
    }
}

void serial_ip_net(SerialIp *s, const uint8_t *f, int len)
{
    if (len < 14 || len > SERIAL_IP_FRAME) {
        return;
    }
    if (rd16(f + 12) == 0x0800) {
        ip_to_guest(s, f + 14, len - 14);
    } else if (rd16(f + 12) == 0x0806 && len >= 42 && rd16(f + 20) == 1) {
        /* All that the network looks for is behind the line */
        arp_reply(s, f + 38, f + 28, f + 22);
    }
}

void serial_ip_line(SerialIp *s, const uint8_t *buf, int len)
{
    for (int i = 0; i < len && !s->ended; i++) {
        if (s->mode != SERIAL_IP_PPP) {
            slip_byte(s, buf[i]);
        }
        if (s->mode != SERIAL_IP_SLIP) {
            ppp_byte(s, buf[i]);
        }
    }
}

int serial_ip_tick(SerialIp *s, int64_t now_ms)
{
    PppFsm *f;

    s->now = now_ms;
    if (s->proto != SERIAL_IP_PPP || s->ended) {
        return -1;
    }
    f = s->lcp.state == PPP_OPENED ? &s->ipcp : &s->lcp;
    if (f->state == PPP_OPENED || f->next == PPP_NEVER) {
        return -1;
    }
    if (now_ms >= f->next) {
        if (f->state == PPP_CLOSED) {
            ppp_open(s, f);
        } else if (--f->tries <= 0) {
            ppp_control(s, PPP_LCP, TERM_REQ, ++s->lcp.id, NULL, 0);
            ppp_end(s);
            return -1;
        } else {
            if (f->state == PPP_ACK_RCVD) {
                f->state = PPP_REQ_SENT;
            }
            ppp_request(s, f);
        }
    }
    return f->next - now_ms;
}

void serial_ip_close(SerialIp *s)
{
    if (s->proto == SERIAL_IP_PPP && !s->ended &&
        s->lcp.state != PPP_CLOSED) {
        ppp_control(s, PPP_LCP, TERM_REQ, ++s->lcp.id, NULL, 0);
    }
    s->up = false;
    s->ended = true;
}

void serial_ip_init(SerialIp *s, SerialIpProto mode,
                    const SerialIpConfig *cfg, const SerialIpOps *ops,
                    void *opaque, int64_t now_ms)
{
    memset(s, 0, sizeof(*s));
    s->now = now_ms;
    s->ops = ops;
    s->opaque = opaque;
    s->cfg = *cfg;
    s->mode = s->proto = mode;
    s->vj_last = -1;
    s->lcp.proto = PPP_LCP;
    s->ipcp.proto = PPP_IPCP;
    s->rx_accm = s->tx_accm = 0xffffffff;
    s->mtu = SERIAL_IP_SLIP_MTU;
    if (mode == SERIAL_IP_SLIP) {
        s->up = true;
    } else if (mode == SERIAL_IP_PPP) {
        ppp_begin(s);
    }
}
