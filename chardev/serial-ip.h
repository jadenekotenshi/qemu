/*
 * IP over a serial line: SLIP, CSLIP and PPP for the guest
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef CHARDEV_SERIAL_IP_H
#define CHARDEV_SERIAL_IP_H

#include <stdbool.h>
#include <stdint.h>

#define SERIAL_IP_MRU       2048    /* largest packet from the guest */
#define SERIAL_IP_FRAME     (14 + SERIAL_IP_MRU)
#define SERIAL_IP_SLIP_MTU  1006    /* RFC 1055 */
#define SERIAL_IP_PPP_MTU   1500

/*
 * TCP data in one packet, for guests with small windows. Their sizes are
 * multiples of it (4096...). With other sizes a rest is left in the window
 * that is too small to send, and the sender waits 5 seconds each time.
 */
#define SERIAL_IP_MSS       512
/* So libslirp must have this MTU: it forgets the MSS of a guest's SYN */
#define SERIAL_IP_NET_MTU   (SERIAL_IP_MSS + 60)

#define VJ_STATES           16
#define VJ_HDR              128

typedef enum SerialIpProto {
    SERIAL_IP_AUTO,             /* what the guest starts with */
    SERIAL_IP_SLIP,
    SERIAL_IP_PPP,
} SerialIpProto;

typedef struct SerialIpOps {
    /* Bytes for the guest's serial port */
    void (*line)(void *opaque, const uint8_t *buf, int len);
    /* An Ethernet frame for the network */
    void (*net)(void *opaque, const uint8_t *frame, int len);
} SerialIpOps;

typedef struct SerialIpConfig {
    uint8_t gateway[4];         /* our address */
    uint8_t guest[4];           /* the address for a guest that has none */
    uint8_t dns[4];
    uint32_t accm;              /* control characters the line eats */
    uint32_t seed;              /* any number, for PPP's magic number */
} SerialIpConfig;

/* A PPP control protocol: LCP or IPCP */
typedef struct PppFsm {
    uint16_t proto;
    uint8_t state;
    uint8_t id;                 /* of our last request */
    uint8_t rejected;           /* options the guest does not know */
    int tries;                  /* requests left before we give up */
    int64_t next;               /* when to send it again, in ms */
} PppFsm;

typedef struct SerialIp {
    const SerialIpOps *ops;
    void *opaque;
    SerialIpConfig cfg;
    SerialIpProto mode;         /* asked for */
    SerialIpProto proto;        /* in use; SERIAL_IP_AUTO: none yet */
    bool ended;                 /* the guest closed PPP, or never answered */
    bool up;                    /* packets can flow */
    int64_t now;                /* ms, from serial_ip_tick */
    uint8_t guest[4];           /* the address the guest uses */
    int mtu;                    /* largest packet for the guest */
    uint32_t rx, tx, bad;       /* packets */

    /* SLIP from the guest */
    uint8_t sbuf[SERIAL_IP_MRU];
    int slen;
    bool sesc, sbad;

    /* CSLIP: the last headers of each TCP connection */
    struct {
        uint8_t hdr[VJ_HDR];
        int len;
    } vj[VJ_STATES];
    int vj_last;                /* -1: wait for a full header */

    /* PPP from the guest */
    uint8_t pbuf[SERIAL_IP_MRU + 8];
    int plen;
    bool pesc, pbad;
    uint32_t rx_accm;

    /* PPP to the guest */
    uint32_t tx_accm;
    bool tx_pfc, tx_acfc;

    PppFsm lcp, ipcp;
    uint32_t magic;
    uint32_t ask_accm;
    uint8_t ask_ip[4];
    uint8_t rej_id;

    uint8_t frame[SERIAL_IP_FRAME];
    uint8_t frag[SERIAL_IP_FRAME];
    uint8_t push[SERIAL_IP_FRAME];
    uint8_t out[2 * (SERIAL_IP_FRAME + 8)];
} SerialIp;

void serial_ip_init(SerialIp *s, SerialIpProto mode,
                    const SerialIpConfig *cfg, const SerialIpOps *ops,
                    void *opaque, int64_t now_ms);
/* Bytes from the guest's serial port */
void serial_ip_line(SerialIp *s, const uint8_t *buf, int len);
/* An Ethernet frame from the network */
void serial_ip_net(SerialIp *s, const uint8_t *frame, int len);
/*
 * Call it before each wait and when the wait ends: @now_ms is any clock
 * that only goes up. Returns the longest wait in ms, -1: no limit.
 */
int serial_ip_tick(SerialIp *s, int64_t now_ms);
/* Say goodbye to a PPP guest */
void serial_ip_close(SerialIp *s);

#endif
