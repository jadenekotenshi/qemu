/*
 * sun4v-ldom virtual network device and its virtual switch
 *
 * The switch is the peer the Solaris vnet driver ("vgen") talks to over an LDC
 * channel.  The VIO network protocol is symmetric: both ends run the same
 * handshake (version, attributes and descriptor ring registration, RDX) and
 * both ends own a transmit descriptor ring that the other end reads:
 *
 *   guest -> switch   the guest's ring is read through its LDC cookies
 *                     (sun4v_ldc_cookie_rw); the frames go to the backend
 *   switch -> guest   our ring and its data buffers are QEMU memory exported
 *                     to the guest (sun4v_ldc_export); the guest maps the ring
 *                     (falling back to copying when ldc_mapin is refused) and
 *                     copies the frames out with ldc_copy
 *
 * Descriptors are vnet_public_desc_t (state and ack byte, nbytes, ncookies,
 * two cookies); a data buffer holds 6 bytes of padding and then the frame.
 * Descriptor ring messages carry start and end indices: a receiver processes
 * the ready descriptors from the start index on, up to one that is not ready,
 * and then acknowledges with the "stopped" state; the sender sends a new
 * message whenever the receiver has stopped and descriptors are ready.
 *
 * Every message a side sends carries that side's own session id; the first
 * version message of the peer fixes the id expected from then on.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/memalign.h"
#include "qemu/atomic.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "net/net.h"
#include "hw/sparc/sun4v_vnet.h"

/* VIO message tag values */
#define VIO_TYPE_CTRL       0x1
#define VIO_TYPE_DATA       0x2
#define VIO_SUBTYPE_INFO    0x1
#define VIO_SUBTYPE_ACK     0x2
#define VIO_SUBTYPE_NACK    0x4
#define VIO_VER_INFO        0x0001
#define VIO_ATTR_INFO       0x0002
#define VIO_DRING_REG       0x0003
#define VIO_RDX             0x0005
#define VIO_PKT_DATA        0x0040
#define VIO_DRING_DATA      0x0042
#define VNET_MCAST_INFO     0x0101
#define VNET_DDS_INFO       0x0102
#define VNET_PHYSLINK_INFO  0x0103
#define VDEV_NETWORK        0x1
#define VDEV_NETWORK_SWITCH 0x2
#define VIO_DRING_MODE_V1_2 0x4
#define VIO_DP_ACTIVE       1
#define VIO_DP_STOPPED      2
#define VIO_DESC_FREE       0x1
#define VIO_DESC_READY      0x2
#define VIO_DESC_ACCEPTED   0x3
#define VIO_DESC_DONE       0x4
#define ADDR_TYPE_MAC       0x1
#define PHYSLINK_UPDATE_STATE_MASK  0x3
#define PHYSLINK_UPDATE_STATE       0x1
#define PHYSLINK_UPDATE_STATE_ACK   0x2
#define PHYSLINK_UPDATE_STATE_NACK  0x3
#define VNET_PHYSLINK_STATE_DOWN    0x1
#define VNET_PHYSLINK_STATE_UP      0x2
#define VIO_TX_DRING        0x1     /* ATTR/DRING_REG options of VIO 1.6 */

#define VIO_MSG_LEN         56      /* ver, attr, rdx, dring data, mcast */
#define VIO_DRING_REG_LEN   48      /* one cookie */
#define VN_VER_MAJOR        1
#define VN_ETHERMIN         60
#define VN_ETHERMAX         1514
#define VN_VLAN_TAGSZ       4
#define VN_IPALIGN          6       /* padding in front of every frame */
#define VN_MAX_ACK_FREQ     64

/*
 * our transmit ring: 128 descriptors of vnet_public_desc_t and one buffer per
 * descriptor, 2 KB at least and big enough for a frame of the interface's MTU
 */
#define VN_NUM_DESC         128
#define VN_DESC_SIZE        48
#define VN_BUF_MIN          2048
#define VN_RING_BYTES       (VN_NUM_DESC * VN_DESC_SIZE)
#define VN_BUF_OFF          8192        /* the buffers start on a page */

/* the guest's ring is addressed as ident 1 in its messages to us */
#define VN_GUEST_RING_IDENT 1

/* vnet_public_desc_t */
#define VD_STATE            0
#define VD_ACK              1
#define VD_NBYTES           8
#define VD_NCOOKIES         0xc
#define VD_COOKIE0          0x10

/* handshake progress, the way vgen keeps it: what was sent and received */
enum {
    VER_INFO_SENT   = 1 << 0,  VER_ACK_RCVD   = 1 << 1,
    VER_INFO_RCVD   = 1 << 2,  VER_ACK_SENT   = 1 << 3,
    ATTR_INFO_SENT  = 1 << 4,  ATTR_ACK_RCVD  = 1 << 5,
    ATTR_INFO_RCVD  = 1 << 6,  ATTR_ACK_SENT  = 1 << 7,
    DRING_INFO_SENT = 1 << 8,  DRING_ACK_RCVD = 1 << 9,
    DRING_INFO_RCVD = 1 << 10, DRING_ACK_SENT = 1 << 11,
    RDX_INFO_SENT   = 1 << 12, RDX_ACK_RCVD   = 1 << 13,
    RDX_INFO_RCVD   = 1 << 14, RDX_ACK_SENT   = 1 << 15,
};
#define VER_DONE    0x000f
#define ATTR_DONE   0x00f0
#define DRING_DONE  0x0f00
#define RDX_DONE    0xf000

typedef enum VnPhase {
    VN_IDLE,        /* nothing received yet */
    VN_PHASE1,      /* versions */
    VN_PHASE2,      /* attributes and rings */
    VN_PHASE3,      /* RDX */
    VN_DONE,
} VnPhase;

struct Sun4vVnet {
    DeviceState parent_obj;

    NICConf conf;
    NICState *nic;
    uint32_t cfg_handle;
    uint32_t proto_minor;       /* minor version of VIO we speak (1.x) */
    uint32_t mtu;               /* payload bytes of the interface */

    Sun4vHv *hv;
    Sun4vLdcEndpoint *ep;

    VnPhase phase;
    uint32_t hstate;
    uint32_t local_sid, peer_sid;
    uint16_t ver_minor;         /* agreed */
    uint32_t frame_max;         /* mtu + header + vlan tag: our ATTR mtu */
    uint32_t amtu;              /* the mtu both ends agreed on */
    uint64_t next_txseq, next_rxseq;

    /* the guest's transmit ring, read through its cookies */
    bool grg_valid;
    uint64_t grg_cookie;
    uint32_t grg_num, grg_dsize;

    /* our transmit ring and buffers, exported to the guest */
    uint8_t *region;
    size_t region_bytes;
    uint32_t buf_size;          /* bytes of one buffer */
    uint64_t region_cookie;
    bool rg_ready;
    uint64_t rg_ident;          /* chosen by the guest in its ACK */
    uint32_t rx_next;           /* next descriptor to fill */
    bool peer_stopped;          /* the guest waits for a message from us */
    bool plink;                 /* the guest takes physical link updates */
};

#define VN_TRACE(v, fmt, ...) \
    do { \
        if ((v)->hv && (v)->hv->ldc_debug) { \
            fprintf(stderr, "vnet[%u]: " fmt "\n", (v)->cfg_handle, \
                    ## __VA_ARGS__); \
        } \
    } while (0)

uint32_t sun4v_vnet_cfg_handle(Sun4vVnet *v)
{
    return v->cfg_handle;
}

void sun4v_vnet_set_cfg_handle(Sun4vVnet *v, uint32_t handle)
{
    v->cfg_handle = handle;
}

uint64_t sun4v_vnet_mac(Sun4vVnet *v)
{
    uint64_t mac = 0;
    int i;

    for (i = 0; i < 6; i++) {
        mac = (mac << 8) | v->conf.macaddr.a[i];
    }
    return mac;
}

uint32_t sun4v_vnet_mtu(Sun4vVnet *v)
{
    return v->mtu;
}

bool sun4v_vnet_linkprop(Sun4vVnet *v)
{
    return v->proto_minor >= 5;
}

/* ---- message helpers ----------------------------------------------------- */

static uint8_t *vn_desc(Sun4vVnet *v, uint32_t idx)
{
    return v->region + (uint64_t)idx * VN_DESC_SIZE;
}

static uint8_t *vn_buf(Sun4vVnet *v, uint32_t idx)
{
    return v->region + VN_BUF_OFF + (uint64_t)idx * v->buf_size;
}

static uint64_t vn_buf_cookie(Sun4vVnet *v, uint32_t idx)
{
    return v->region_cookie + VN_BUF_OFF + (uint64_t)idx * v->buf_size;
}

static void vn_msg_init(Sun4vVnet *v, uint8_t *m, size_t len, uint8_t type,
                        uint8_t subtype, uint16_t env)
{
    memset(m, 0, len);
    m[0] = type;
    m[1] = subtype;
    stw_be_p(m + 2, env);
    stl_be_p(m + 4, v->local_sid);
}

static void vn_send(Sun4vVnet *v, uint8_t *m, size_t len)
{
    sun4v_ldc_send(v->ep, m, len);
}

/* ---- start over --------------------------------------------------------- */

static void vn_reset(Sun4vVnet *v)
{
    uint32_t i;

    v->phase = VN_IDLE;
    v->hstate = 0;
    v->peer_sid = 0;
    v->local_sid = (uint32_t)qemu_clock_get_ms(QEMU_CLOCK_REALTIME) | 1;
    v->next_txseq = v->next_rxseq = 1;
    v->grg_valid = false;
    v->rg_ready = false;
    v->rg_ident = 0;
    v->rx_next = 0;
    v->peer_stopped = true;
    v->plink = false;
    if (v->region) {
        for (i = 0; i < VN_NUM_DESC; i++) {
            vn_desc(v, i)[VD_STATE] = VIO_DESC_FREE;
        }
    }
}

/* ---- handshake ----------------------------------------------------------- */

static void vn_send_ver(Sun4vVnet *v)
{
    uint8_t m[VIO_MSG_LEN];

    vn_msg_init(v, m, sizeof(m), VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_VER_INFO);
    stw_be_p(m + 8, VN_VER_MAJOR);
    stw_be_p(m + 10, v->proto_minor);
    m[12] = VDEV_NETWORK_SWITCH;
    v->hstate |= VER_INFO_SENT;
    vn_send(v, m, sizeof(m));
}

static void vn_send_attr(Sun4vVnet *v)
{
    uint8_t m[VIO_MSG_LEN];

    vn_msg_init(v, m, sizeof(m), VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_ATTR_INFO);
    m[8] = VIO_DRING_MODE_V1_2;
    m[9] = ADDR_TYPE_MAC;
    stw_be_p(m + 10, 0);                /* ack_freq: only when stopped */
    /* VIO 1.6: the ring modes we can use, one of which the peer has to pick */
    m[13] = v->ver_minor >= 6 ? VIO_TX_DRING : 0;
    stq_be_p(m + 16, SUN4V_VNET_SWITCH_MAC);
    stq_be_p(m + 24, v->frame_max);
    v->amtu = v->frame_max;
    v->hstate |= ATTR_INFO_SENT;
    vn_send(v, m, sizeof(m));
}

static void vn_send_dring_reg(Sun4vVnet *v)
{
    uint8_t m[VIO_DRING_REG_LEN];

    vn_msg_init(v, m, sizeof(m), VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_DRING_REG);
    stq_be_p(m + 8, 0);                 /* ident: the guest chooses it */
    stl_be_p(m + 16, VN_NUM_DESC);
    stl_be_p(m + 20, VN_DESC_SIZE);
    /* VIO 1.6 names the use of a ring: ours carries what we transmit */
    stw_be_p(m + 24, v->ver_minor >= 6 ? VIO_TX_DRING : 0);
    stl_be_p(m + 28, 1);
    stq_be_p(m + 32, v->region_cookie);
    stq_be_p(m + 40, VN_RING_BYTES);
    v->hstate |= DRING_INFO_SENT;
    vn_send(v, m, sizeof(m));
}

/* VIO 1.5: the state of the "physical" link, the backend's link status */
static void vn_send_physlink(Sun4vVnet *v)
{
    uint8_t m[VIO_MSG_LEN];
    bool down = v->nic && qemu_get_queue(v->nic)->link_down;

    vn_msg_init(v, m, sizeof(m), VIO_TYPE_CTRL, VIO_SUBTYPE_INFO,
                VNET_PHYSLINK_INFO);
    stl_be_p(m + 8, down ? VNET_PHYSLINK_STATE_DOWN : VNET_PHYSLINK_STATE_UP);
    VN_TRACE(v, "physical link %s", down ? "down" : "up");
    vn_send(v, m, sizeof(m));
}

static void vn_send_rdx(Sun4vVnet *v)
{
    uint8_t m[VIO_MSG_LEN];

    vn_msg_init(v, m, sizeof(m), VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_RDX);
    v->hstate |= RDX_INFO_SENT;
    vn_send(v, m, sizeof(m));
}

static void vn_up(Sun4vVnet *v)
{
    uint32_t i;

    VN_TRACE(v, "handshake complete, version 1.%u, mtu %u", v->ver_minor,
             v->amtu);
    for (i = 0; i < VN_NUM_DESC; i++) {
        vn_desc(v, i)[VD_STATE] = VIO_DESC_FREE;
    }
    v->rx_next = 0;
    v->peer_stopped = true;
    v->phase = VN_DONE;
    if (v->plink) {
        vn_send_physlink(v);            /* the first update comes with the end
                                         * of the handshake */
    }
    if (v->nic) {
        qemu_flush_queued_packets(qemu_get_queue(v->nic));
    }
}

/* move through the phases as far as what was exchanged allows */
static void vn_advance(Sun4vVnet *v)
{
    for (;;) {
        if (v->phase == VN_PHASE1 && (v->hstate & VER_DONE) == VER_DONE) {
            v->phase = VN_PHASE2;
            vn_send_attr(v);
            vn_send_dring_reg(v);
        } else if (v->phase == VN_PHASE2 &&
                   (v->hstate & ATTR_DONE) == ATTR_DONE &&
                   (v->hstate & DRING_DONE) == DRING_DONE) {
            v->phase = VN_PHASE3;
            vn_send_rdx(v);
        } else if (v->phase == VN_PHASE3 && (v->hstate & RDX_DONE) == RDX_DONE) {
            vn_up(v);
        } else {
            return;
        }
    }
}

/* a failed handshake: the guest will retry from the start */
static void vn_fail(Sun4vVnet *v, const char *why)
{
    VN_TRACE(v, "handshake failed: %s", why);
    vn_reset(v);
}

static void vn_ver(Sun4vVnet *v, uint8_t *m, size_t len)
{
    unsigned int major = lduw_be_p(m + 8), minor = lduw_be_p(m + 10);

    switch (m[1]) {
    case VIO_SUBTYPE_INFO:
        VN_TRACE(v, "VER INFO v%u.%u class %u", major, minor, m[12]);
        if (v->phase != VN_PHASE1) {
            /* the guest (re)starts: so do we */
            uint32_t sid = ldl_be_p(m + 4);

            vn_reset(v);
            v->peer_sid = sid;
            v->phase = VN_PHASE1;
        }
        v->hstate |= VER_INFO_RCVD;
        if (m[12] != VDEV_NETWORK && m[12] != VDEV_NETWORK_SWITCH) {
            m[1] = VIO_SUBTYPE_NACK;
            stl_be_p(m + 4, v->local_sid);
            vn_send(v, m, len);
            vn_fail(v, "unsupported device class");
            return;
        }
        if (major == VN_VER_MAJOR) {
            if (minor > v->proto_minor) {
                stw_be_p(m + 10, v->proto_minor);
            }
            m[1] = VIO_SUBTYPE_ACK;
            v->ver_minor = lduw_be_p(m + 10);
        } else if (major > VN_VER_MAJOR) {
            m[1] = VIO_SUBTYPE_NACK;
            stw_be_p(m + 8, VN_VER_MAJOR);
            stw_be_p(m + 10, v->proto_minor);
        } else {
            m[1] = VIO_SUBTYPE_NACK;
            stw_be_p(m + 8, 0);
            stw_be_p(m + 10, 0);
        }
        stl_be_p(m + 4, v->local_sid);
        vn_send(v, m, len);
        if (m[1] != VIO_SUBTYPE_ACK) {
            vn_fail(v, "no common version");
            return;
        }
        v->hstate |= VER_ACK_SENT;
        if (!(v->hstate & VER_INFO_SENT)) {
            vn_send_ver(v);
        }
        break;
    case VIO_SUBTYPE_ACK:
        VN_TRACE(v, "VER ACK v%u.%u", major, minor);
        if (v->phase != VN_PHASE1) {
            vn_fail(v, "version ACK in the wrong phase");
            return;
        }
        v->hstate |= VER_ACK_RCVD;
        break;
    default:
        vn_fail(v, "version NACK");
        return;
    }
    vn_advance(v);
}

static void vn_attr(Sun4vVnet *v, uint8_t *m, size_t len)
{
    uint64_t mtu = ldq_be_p(m + 24);

    if (v->phase != VN_PHASE2) {
        vn_fail(v, "attribute message in the wrong phase");
        return;
    }
    switch (m[1]) {
    case VIO_SUBTYPE_INFO: {
        bool ok = m[9] == ADDR_TYPE_MAC && lduw_be_p(m + 10) <= VN_MAX_ACK_FREQ &&
                  m[8] == VIO_DRING_MODE_V1_2 && mtu >= VN_ETHERMAX;

        VN_TRACE(v, "ATTR INFO mode %u mtu %" PRIu64 " ack_freq %u mac 0x%"
                 PRIx64, m[8], mtu, lduw_be_p(m + 10), ldq_be_p(m + 16));
        v->hstate |= ATTR_INFO_RCVD;
        if (ok) {
            uint64_t agreed = MIN(mtu, (uint64_t)v->frame_max);

            if (v->hstate & ATTR_ACK_RCVD) {
                ok = agreed == v->amtu;
            } else {
                v->amtu = agreed;
            }
            stq_be_p(m + 24, agreed);
        }
        v->plink = false;
        if (ok && v->ver_minor >= 5) {
            if ((m[12] & PHYSLINK_UPDATE_STATE_MASK) == PHYSLINK_UPDATE_STATE) {
                /* the guest wants to hear about the link: it will */
                m[12] = (m[12] & ~PHYSLINK_UPDATE_STATE_MASK) |
                        PHYSLINK_UPDATE_STATE_ACK;
                v->plink = true;
            }
        } else {
            m[12] = 0;                  /* reserved before VIO 1.5 */
        }
        if (ok && v->ver_minor >= 6) {
            /* a mode to pick from the ones offered: the plain Tx ring */
            if (m[13] & VIO_TX_DRING) {
                m[13] = VIO_TX_DRING;
            } else {
                ok = false;
            }
        } else if (ok) {
            m[13] = 0;                  /* reserved before VIO 1.6 */
        }
        m[1] = ok ? VIO_SUBTYPE_ACK : VIO_SUBTYPE_NACK;
        stl_be_p(m + 4, v->local_sid);
        vn_send(v, m, len);
        if (!ok) {
            vn_fail(v, "attributes refused");
            return;
        }
        v->hstate |= ATTR_ACK_SENT;
        break;
    }
    case VIO_SUBTYPE_ACK:
        VN_TRACE(v, "ATTR ACK mtu %" PRIu64, mtu);
        if (v->hstate & ATTR_ACK_SENT) {
            if (mtu != v->amtu) {
                vn_fail(v, "attribute mtu mismatch");
                return;
            }
        } else {
            if (mtu > v->frame_max) {
                vn_fail(v, "attribute mtu too big");
                return;
            }
            v->amtu = mtu;
        }
        v->hstate |= ATTR_ACK_RCVD;
        break;
    default:
        vn_fail(v, "attribute NACK");
        return;
    }
    vn_advance(v);
}

static void vn_dring_reg(Sun4vVnet *v, uint8_t *m, size_t len)
{
    if (v->phase < VN_PHASE2) {
        vn_fail(v, "ring registration in the wrong phase");
        return;
    }
    switch (m[1]) {
    case VIO_SUBTYPE_INFO: {
        uint32_t num = ldl_be_p(m + 16), dsize = ldl_be_p(m + 20);
        uint32_t ncookies = ldl_be_p(m + 28);
        bool ok = ncookies == 1 && len >= VIO_DRING_REG_LEN && num >= 2 &&
                  dsize >= VN_DESC_SIZE &&
                  (uint64_t)num * dsize <= ldq_be_p(m + 40);

        VN_TRACE(v, "DRING_REG INFO %u x %u bytes, cookie 0x%" PRIx64, num,
                 dsize, ldq_be_p(m + 32));
        v->hstate |= DRING_INFO_RCVD;
        if (ok) {
            v->grg_num = num;
            v->grg_dsize = dsize;
            v->grg_cookie = ldq_be_p(m + 32);
            v->grg_valid = true;
            stq_be_p(m + 8, VN_GUEST_RING_IDENT);
        }
        m[1] = ok ? VIO_SUBTYPE_ACK : VIO_SUBTYPE_NACK;
        stl_be_p(m + 4, v->local_sid);
        vn_send(v, m, len);
        if (!ok) {
            vn_fail(v, "ring refused");
            return;
        }
        v->hstate |= DRING_ACK_SENT;
        break;
    }
    case VIO_SUBTYPE_ACK:
        v->rg_ident = ldq_be_p(m + 8);
        v->rg_ready = true;
        v->hstate |= DRING_ACK_RCVD;
        VN_TRACE(v, "DRING_REG ACK ident 0x%" PRIx64, v->rg_ident);
        break;
    default:
        vn_fail(v, "ring NACK");
        return;
    }
    vn_advance(v);
}

static void vn_rdx(Sun4vVnet *v, uint8_t *m, size_t len)
{
    if (v->phase != VN_PHASE3) {
        vn_fail(v, "RDX in the wrong phase");
        return;
    }
    switch (m[1]) {
    case VIO_SUBTYPE_INFO:
        v->hstate |= RDX_INFO_RCVD;
        m[1] = VIO_SUBTYPE_ACK;
        stl_be_p(m + 4, v->local_sid);
        vn_send(v, m, len);
        v->hstate |= RDX_ACK_SENT;
        break;
    case VIO_SUBTYPE_ACK:
        v->hstate |= RDX_ACK_RCVD;
        break;
    default:
        vn_fail(v, "RDX NACK");
        return;
    }
    vn_advance(v);
}

/* ---- data: guest -> backend ---------------------------------------------- */

static int vn_gring_rw(Sun4vVnet *v, uint32_t idx, uint32_t off, void *buf,
                       size_t len, bool write)
{
    return sun4v_ldc_cookie_rw(v->ep, v->grg_cookie +
                               (uint64_t)idx * v->grg_dsize + off, buf, len,
                               write);
}

static void vn_send_ack(Sun4vVnet *v, const uint8_t *info, uint32_t start,
                        int32_t end, uint8_t state)
{
    uint8_t m[VIO_MSG_LEN];

    memcpy(m, info, sizeof(m));
    m[1] = VIO_SUBTYPE_ACK;
    stl_be_p(m + 4, v->local_sid);
    stl_be_p(m + 24, start);
    stl_be_p(m + 28, end);
    m[32] = state;
    vn_send(v, m, sizeof(m));
}

/*
 * A descriptor ring message from the guest: take the frames from the ready
 * descriptors starting at the start index, up to one that is not ready.
 */
static void vn_guest_tx(Sun4vVnet *v, const uint8_t *info)
{
    uint32_t start = ldl_be_p(info + 24);
    uint32_t idx = start, ack_start = start, count = 0;
    int32_t ack_end;
    bool set_ack_start = true;

    if (!v->grg_valid || ldq_be_p(info + 16) != VN_GUEST_RING_IDENT ||
        start >= v->grg_num) {
        VN_TRACE(v, "ring message refused: ident 0x%" PRIx64 " start %u",
                 ldq_be_p(info + 16), start);
        return;
    }
    ack_end = (start + v->grg_num - 1) % v->grg_num;
    do {
        uint8_t d[VN_DESC_SIZE];
        uint32_t nbytes, ncookies, n, i;
        uint64_t done = 0;
        g_autofree uint8_t *buf = NULL;

        if (vn_gring_rw(v, idx, 0, d, sizeof(d), false)) {
            VN_TRACE(v, "descriptor %u cannot be read", idx);
            break;
        }
        if (d[VD_STATE] != VIO_DESC_READY) {
            break;
        }
        if (set_ack_start) {
            ack_start = idx;
            set_ack_start = false;
        }
        nbytes = ldl_be_p(d + VD_NBYTES);
        ncookies = ldl_be_p(d + VD_NCOOKIES);
        if (nbytes < VN_ETHERMIN || nbytes > v->amtu || ncookies == 0 ||
            ncookies > 2) {
            VN_TRACE(v, "descriptor %u unusable: %u bytes, %u cookies", idx,
                     nbytes, ncookies);
        } else {
            n = (VN_IPALIGN + nbytes + 7) & ~7u;
            buf = g_malloc0(n);
            for (i = 0; i < ncookies && done < n; i++) {
                uint64_t addr = ldq_be_p(d + VD_COOKIE0 + 16 * i);
                uint64_t size = ldq_be_p(d + VD_COOKIE0 + 16 * i + 8);
                uint64_t take = MIN(size, n - done);

                if (sun4v_ldc_cookie_rw(v->ep, addr, buf + done, take, false)) {
                    VN_TRACE(v, "descriptor %u: data cookie 0x%" PRIx64
                             " unreadable", idx, addr);
                    break;
                }
                done += take;
            }
            if (done == n && v->nic) {
                qemu_send_packet(qemu_get_queue(v->nic), buf + VN_IPALIGN,
                                 nbytes);
            }
        }
        {
            uint8_t st = VIO_DESC_DONE;

            vn_gring_rw(v, idx, VD_STATE, &st, 1, true);
        }
        ack_end = idx;
        count++;
        if (d[VD_ACK]) {
            vn_send_ack(v, info, ack_start, ack_end, VIO_DP_ACTIVE);
            set_ack_start = true;
        }
        idx = (idx + 1) % v->grg_num;
    } while (idx != start);

    if (set_ack_start) {
        ack_start = ack_end;
    }
    vn_send_ack(v, info, ack_start, ack_end, VIO_DP_STOPPED);
    VN_TRACE(v, "guest sent %u frame(s)", count);
}

/* ---- data: backend -> guest ---------------------------------------------- */

static void vn_send_dring_data(Sun4vVnet *v, uint32_t start, int32_t end)
{
    uint8_t m[VIO_MSG_LEN];

    vn_msg_init(v, m, sizeof(m), VIO_TYPE_DATA, VIO_SUBTYPE_INFO, VIO_DRING_DATA);
    stq_be_p(m + 8, v->next_txseq++);
    stq_be_p(m + 16, v->rg_ident);
    stl_be_p(m + 24, start);
    stl_be_p(m + 28, end);
    vn_send(v, m, sizeof(m));
}

/* the guest acknowledged messages of ours */
static void vn_guest_ack(Sun4vVnet *v, const uint8_t *m)
{
    uint32_t end = ldl_be_p(m + 28);

    if (ldq_be_p(m + 16) != v->rg_ident || end >= VN_NUM_DESC) {
        return;
    }
    if (m[32] != VIO_DP_STOPPED) {
        return;                         /* it keeps on reading */
    }
    /* the guest has stopped: restart it if descriptors are ready */
    end = (end + 1) % VN_NUM_DESC;
    if (vn_desc(v, end)[VD_STATE] == VIO_DESC_READY) {
        vn_send_dring_data(v, end, -1);
        v->peer_stopped = false;
    } else {
        v->peer_stopped = true;
    }
    if (v->nic) {
        qemu_flush_queued_packets(qemu_get_queue(v->nic));
    }
}

static bool vn_can_receive(NetClientState *nc)
{
    Sun4vVnet *v = qemu_get_nic_opaque(nc);

    return v->phase == VN_DONE && v->rg_ready;
}

static ssize_t vn_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    Sun4vVnet *v = qemu_get_nic_opaque(nc);
    uint32_t idx = v->rx_next;
    uint8_t *d, *b;
    size_t nbytes = MAX(size, (size_t)VN_ETHERMIN);

    if (v->phase != VN_DONE || !v->rg_ready) {
        return 0;
    }
    if (size > v->amtu || VN_IPALIGN + nbytes + 8 > v->buf_size) {
        return size;                    /* too big for the ring: drop */
    }
    d = vn_desc(v, idx);
    if (d[VD_STATE] != VIO_DESC_FREE && d[VD_STATE] != VIO_DESC_DONE) {
        return 0;                       /* ring full: the net layer waits */
    }
    /*
     * The guest may read the ring and the buffers in place (ldc_mapin): its
     * DONE must come before we reuse the buffer, and the descriptor must be
     * complete before it reads READY.
     */
    smp_rmb();
    b = vn_buf(v, idx);
    memset(b, 0, VN_IPALIGN + nbytes + 8);
    memcpy(b + VN_IPALIGN, buf, size);
    memset(d, 0, VN_DESC_SIZE);
    stl_be_p(d + VD_NBYTES, nbytes);
    stl_be_p(d + VD_NCOOKIES, 1);
    stq_be_p(d + VD_COOKIE0, vn_buf_cookie(v, idx));
    stq_be_p(d + VD_COOKIE0 + 8, (VN_IPALIGN + nbytes + 7) & ~7u);
    d[VD_ACK] = 0;
    smp_wmb();
    d[VD_STATE] = VIO_DESC_READY;
    v->rx_next = (idx + 1) % VN_NUM_DESC;
    if (v->peer_stopped) {
        vn_send_dring_data(v, idx, -1);
        v->peer_stopped = false;
    }
    return size;
}

/* ---- the channel ---------------------------------------------------------- */

static void vn_data(Sun4vVnet *v, uint8_t *m, size_t len)
{
    uint16_t env = lduw_be_p(m + 2);

    if (v->phase != VN_DONE || len < VIO_MSG_LEN) {
        return;
    }
    if (env == VIO_DRING_DATA) {
        if (m[1] == VIO_SUBTYPE_INFO) {
            uint64_t seq = ldq_be_p(m + 8);

            if (seq != v->next_rxseq) {
                VN_TRACE(v, "sequence number %" PRIu64 ", expected %" PRIu64,
                         seq, v->next_rxseq);
                vn_reset(v);
                return;
            }
            v->next_rxseq++;
            vn_guest_tx(v, m);
        } else if (m[1] == VIO_SUBTYPE_ACK) {
            vn_guest_ack(v, m);
        } else {
            VN_TRACE(v, "ring message NACKed by the guest");
            v->peer_stopped = true;
        }
    }
}

static void vn_msg(void *opaque, Sun4vLdcEndpoint *ep, const uint8_t *in,
                   size_t len)
{
    Sun4vVnet *v = opaque;
    g_autofree uint8_t *m = NULL;
    uint32_t sid;
    uint16_t env;

    if (len < 8) {
        return;
    }
    m = g_memdup2(in, MAX(len, (size_t)VIO_MSG_LEN));
    sid = ldl_be_p(m + 4);
    env = lduw_be_p(m + 2);
    if (v->peer_sid && sid != v->peer_sid &&
        !(m[0] == VIO_TYPE_CTRL && env == VIO_VER_INFO)) {
        VN_TRACE(v, "session id 0x%x, expected 0x%x", sid, v->peer_sid);
        vn_reset(v);
        return;
    }
    if (m[0] == VIO_TYPE_CTRL) {
        switch (env) {
        case VIO_VER_INFO:
            vn_ver(v, m, len);
            break;
        case VIO_ATTR_INFO:
            vn_attr(v, m, len);
            break;
        case VIO_DRING_REG:
            vn_dring_reg(v, m, len);
            break;
        case VIO_RDX:
            vn_rdx(v, m, len);
            break;
        case VNET_PHYSLINK_INFO:
            /* the guest's ACK of one of our updates */
            break;
        case VNET_MCAST_INFO:
            /* the switch delivers everything the backend receives */
            if (m[1] == VIO_SUBTYPE_INFO) {
                m[1] = VIO_SUBTYPE_ACK;
                stl_be_p(m + 4, v->local_sid);
                vn_send(v, m, len);
            }
            break;
        default:
            VN_TRACE(v, "control message 0x%x/%u ignored", env, m[1]);
        }
    } else if (m[0] == VIO_TYPE_DATA) {
        vn_data(v, m, len);
    }
}

static void vn_link_reset(void *opaque, Sun4vLdcEndpoint *ep)
{
    Sun4vVnet *v = opaque;

    VN_TRACE(v, "link reset");
    vn_reset(v);
}

static const Sun4vLdcPeerOps vn_ops = {
    .msg = vn_msg,
    .reset = vn_link_reset,
};

bool sun4v_vnet_attach(Sun4vVnet *v, Sun4vHv *hv, uint32_t ldc_id,
                       uint32_t tx_ino, uint32_t rx_ino)
{
    v->hv = hv;
    v->ep = sun4v_ldc_add_endpoint(hv, ldc_id, tx_ino, rx_ino, &vn_ops, v);
    if (!v->ep) {
        return false;
    }
    v->region_cookie = sun4v_ldc_export(v->ep, v->region, v->region_bytes);
    if (v->region_cookie == UINT64_MAX) {
        return false;
    }
    vn_reset(v);
    return true;
}

/* ---- the device ----------------------------------------------------------- */

/* set_link: tell the guest, if it asked to be told (VIO 1.5) */
static void vn_link_status_changed(NetClientState *nc)
{
    Sun4vVnet *v = qemu_get_nic_opaque(nc);

    if (v->plink && v->phase == VN_DONE) {
        vn_send_physlink(v);
    }
}

static NetClientInfo vn_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = vn_can_receive,
    .receive = vn_receive,
    .link_status_changed = vn_link_status_changed,
};

static void vn_realize(DeviceState *dev, Error **errp)
{
    Sun4vVnet *v = SUN4V_VNET(dev);

    if (v->mtu < 1500 || v->mtu > 9000) {
        error_setg(errp, "mtu must be 1500..9000");
        return;
    }
    if (v->proto_minor > 6) {
        error_setg(errp, "proto-minor must be 0..6");
        return;
    }
    qemu_macaddr_default_if_unset(&v->conf.macaddr);
    v->frame_max = v->mtu + 14 + VN_VLAN_TAGSZ;
    v->buf_size = MAX(VN_BUF_MIN,
                      ROUND_UP(VN_IPALIGN + v->frame_max + 8, 64));
    /* exported memory is whole 8 KB pages at an 8 KB boundary: the guest may
     * map it in (sun4v_ldc_export) */
    v->region_bytes = ROUND_UP(VN_BUF_OFF + (size_t)VN_NUM_DESC * v->buf_size,
                               8192);
    v->region = qemu_memalign(8192, v->region_bytes);
    memset(v->region, 0, v->region_bytes);
    vn_reset(v);
    v->nic = qemu_new_nic(&vn_net_info, &v->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, v);
    qemu_format_nic_info_str(qemu_get_queue(v->nic), v->conf.macaddr.a);
}

static void vn_unrealize(DeviceState *dev)
{
    Sun4vVnet *v = SUN4V_VNET(dev);

    if (v->nic) {
        qemu_del_nic(v->nic);
        v->nic = NULL;
    }
    qemu_vfree(v->region);
    v->region = NULL;
}

static const Property vn_properties[] = {
    DEFINE_NIC_PROPERTIES(Sun4vVnet, conf),
    DEFINE_PROP_UINT32("cfg-handle", Sun4vVnet, cfg_handle,
                       SUN4V_VNET_AUTO_HANDLE),
    DEFINE_PROP_UINT32("proto-minor", Sun4vVnet, proto_minor, 6),
    DEFINE_PROP_UINT32("mtu", Sun4vVnet, mtu, 1500),
};

static void vn_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = vn_realize;
    dc->unrealize = vn_unrealize;
    dc->desc = "sun4v-ldom virtual network device";
    device_class_set_props(dc, vn_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo vn_info = {
    .name = TYPE_SUN4V_VNET,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(Sun4vVnet),
    .class_init = vn_class_init,
};

static void vn_register_types(void)
{
    type_register_static(&vn_info);
}

type_init(vn_register_types)
