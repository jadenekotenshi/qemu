/*
 * Logical domain channels (LDC) of the "sun4v-ldom" machine
 *
 * Implements the LDC API group (hypervisor API chapter "Logical Domain
 * Channel services"): the transmit and receive queues, the export map table,
 * the interrupt sources of the endpoints, and the link layer of the peer that
 * lives inside QEMU.  See sun4v_ldc.h for the model.
 *
 * Queue semantics follow the API: entries are 64 bytes, head and tail are
 * byte offsets, the transmit tail may only move forward and the receive head
 * only toward the tail.  The peer consumes the guest's transmit queue as soon
 * as the tail moves (the head follows at once), and what it sends is placed
 * in the guest's receive queue, or held in a pending list while that is full.
 *
 * Shared memory (ldc_set_map_table): the guest exports pages through a table
 * of 16-byte entries; a cookie names an entry and an offset, and the peer
 * reads it directly (sun4v_ldc_cookie_rw).  The guest-side ldc_copy, ldc_mapin,
 * ldc_unmap and ldc_revoke refer to pages exported by the peer (the virtual
 * switch exports its descriptor ring and buffers).  ldc_copy copies from or to
 * them.  ldc_mapin makes a page guest memory: the exported QEMU memory is
 * also a RAM region at a real address of a window above the guest's RAM, and
 * ldc_mapin returns that address and the permissions (read, write); the MMU
 * (hv_native.c) accepts such an address in a TTE only while the page is
 * mapped in, and ldc_unmap ends that.  The real hypervisor does the same with
 * a window of its own (LDC_MAPIN_BASERA, hcall_ldc_mapin / ldc_map_addr_api);
 * ldc_revoke is "not supported" there, as it is here.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "exec/cputlb.h"
#include "hw/core/cpu.h"
#include "hw/sparc/sun4v_hv.h"
#include "hw/sparc/sun4v_md.h"
#include "hw/sparc/sun4v_ldc.h"

#define ARG(env, n)     ((env)->regwptr[WREG_O0 + (n)])
#define RET(env, n, v)  ((env)->regwptr[WREG_O0 + (n)] = (v))

#define LDC_TRACE(ep, fmt, ...) \
    do { \
        if ((ep)->hv->ldc_debug) { \
            fprintf(stderr, "ldc[0x%x]: " fmt "\n", (ep)->id, ## __VA_ARGS__); \
        } \
    } while (0)

/* export map table entry: word 0 = rpfn<55:13> perms<10:4> pgszc<3:0> */
#define LDC_MTE_SIZE        16
#define LDC_MTE_PGSZC_MASK  0xfULL
#define LDC_MTE_RA_MASK     0x00ffffffffffe000ULL
#define LDC_MTE_R           (1ULL << 4)
#define LDC_MTE_W           (1ULL << 5)
#define LDC_MTE_CPR         (1ULL << 9)     /* ldc_copy may read the page */
#define LDC_MTE_CPW         (1ULL << 10)    /* ldc_copy may write the page */
#define LDC_MTE_PERMS       (0x7fULL << 4)
#define LDC_MAX_MAP_ENTRIES (1ULL << 30)

#define LDC_COOKIE_PGSZC_SHIFT  60
#define LDC_COOKIE_MASK         ((1ULL << LDC_COOKIE_PGSZC_SHIFT) - 1)

/* page size code -> shift: 8K 64K 512K 4M 32M 256M 2G 16G */
static const uint8_t ldc_pgshift[8] = { 13, 16, 19, 22, 25, 28, 31, 34 };

/*
 * The window of real addresses that ldc_mapin hands out: where the real
 * hypervisor puts its own (ldc.h LDC_MAPIN_BASERA), 256 GB, far above any
 * guest RAM.  An exported region gets a piece of it when it is exported.
 */
#define LDC_MAPIN_BASERA    (0x10ULL << 34)
#define LDC_MAPIN_RASIZE    (1ULL << 34)
#define LDC_MAP_R           1       /* ldc_mapin perms: CPU read ... */
#define LDC_MAP_W           2       /* ... and write */

/* ---- endpoints ---------------------------------------------------------- */

static Sun4vLdcEndpoint *ldc_ep(Sun4vHv *hv, uint64_t id)
{
    unsigned int i;

    if (!hv->ldc) {
        return NULL;
    }
    for (i = 0; i < hv->ldc->nep; i++) {
        if (hv->ldc->ep[i].id == id) {
            return &hv->ldc->ep[i];
        }
    }
    return NULL;
}

static bool ldc_rx_level(Sun4vHv *hv, void *opaque)
{
    Sun4vLdcEndpoint *ep = opaque;

    return ep->rx.entries && ep->rx.head != ep->rx.tail;
}

/* the transmit interrupt reports link events, which this model never has */
static bool ldc_tx_level(Sun4vHv *hv, void *opaque)
{
    return false;
}

Sun4vLdcEndpoint *sun4v_ldc_add_endpoint(Sun4vHv *hv, uint32_t id,
                                         uint32_t tx_ino, uint32_t rx_ino,
                                         const Sun4vLdcPeerOps *ops,
                                         void *peer)
{
    Sun4vLdcEndpoint *ep;

    if (!hv->ldc) {
        hv->ldc = g_new0(Sun4vLdc, 1);
        qemu_mutex_init(&hv->ldc->map_lock);
    }
    if (hv->ldc->nep >= SUN4V_LDC_MAXEP || ldc_ep(hv, id)) {
        return NULL;
    }
    ep = &hv->ldc->ep[hv->ldc->nep];
    ep->hv = hv;
    ep->id = id;
    ep->ops = ops;
    ep->peer = peer;
    ep->modes = 1 << LDC_MODE_UNRELIABLE;
    ep->pending = g_queue_new();
    ep->tx_intr = sun4v_hv_intr_register_cookie(hv, SUN4V_MD_CHANNEL_DEVICES_CFG,
                                                tx_ino, ldc_tx_level, ep);
    ep->rx_intr = sun4v_hv_intr_register_cookie(hv, SUN4V_MD_CHANNEL_DEVICES_CFG,
                                                rx_ino, ldc_rx_level, ep);
    if (ep->tx_intr < 0 || ep->rx_intr < 0) {
        g_queue_free(ep->pending);
        memset(ep, 0, sizeof(*ep));
        return NULL;
    }
    hv->ldc->nep++;
    return ep;
}

static void ldc_pending_purge(Sun4vLdcEndpoint *ep)
{
    g_queue_free_full(ep->pending, g_free);
    ep->pending = g_queue_new();
}

/* the link starts afresh: no version, no handshake, no half-built message */
static void ldc_link_reset(Sun4vLdcEndpoint *ep)
{
    ep->ver_done = false;
    ep->up = false;
    ep->mode = 0;
    ep->seq = 0;
    ep->peer_seq = 0;
    ep->frag_len = 0;
    ep->in_frag = false;
    ldc_pending_purge(ep);
    if (ep->ops && ep->ops->reset) {
        ep->ops->reset(ep->peer, ep);
    }
}

void sun4v_ldc_reset(Sun4vHv *hv)
{
    unsigned int i;

    if (!hv->ldc) {
        return;
    }
    qemu_mutex_lock(&hv->ldc->map_lock);
    hv->ldc->nmapped = 0;               /* the guest starts afresh */
    qemu_mutex_unlock(&hv->ldc->map_lock);
    for (i = 0; i < hv->ldc->nep; i++) {
        Sun4vLdcEndpoint *ep = &hv->ldc->ep[i];

        memset(&ep->tx, 0, sizeof(ep->tx));
        memset(&ep->rx, 0, sizeof(ep->rx));
        ep->map_ra = 0;
        ep->map_entries = 0;
        ldc_link_reset(ep);
    }
}

/* ---- receive queue of the guest ----------------------------------------- */

static bool ldc_rx_has_room(Sun4vLdcEndpoint *ep)
{
    uint32_t size = ep->rx.entries * SUN4V_LDC_PKT;

    return ep->rx.entries && ((ep->rx.tail + SUN4V_LDC_PKT) % size) != ep->rx.head;
}

/* move what is pending into the receive queue while it has room */
static void ldc_rx_flush(Sun4vLdcEndpoint *ep)
{
    bool added = false;

    while (!g_queue_is_empty(ep->pending) && ldc_rx_has_room(ep)) {
        uint8_t *pkt = g_queue_pop_head(ep->pending);
        uint32_t size = ep->rx.entries * SUN4V_LDC_PKT;

        address_space_write(&address_space_memory, ep->rx.base + ep->rx.tail,
                            MEMTXATTRS_UNSPECIFIED, pkt, SUN4V_LDC_PKT);
        ep->rx.tail = (ep->rx.tail + SUN4V_LDC_PKT) % size;
        g_free(pkt);
        added = true;
    }
    if (added) {
        sun4v_hv_intr_update(ep->hv, ep->rx_intr);
    }
}

/* a packet for the guest */
static void ldc_push(Sun4vLdcEndpoint *ep, const uint8_t pkt[SUN4V_LDC_PKT])
{
    if (!ep->rx.entries) {
        LDC_TRACE(ep, "no receive queue, packet dropped");
        return;
    }
    if (ep->hv->ldc_debug) {
        fprintf(stderr, "ldc[0x%x]: -> guest type %02x/%02x/%02x env %02x "
                "seq %u\n", ep->id, pkt[0], pkt[1], pkt[2], pkt[3],
                ldl_be_p(pkt + 4));
    }
    g_queue_push_tail(ep->pending, g_memdup2(pkt, SUN4V_LDC_PKT));
    ldc_rx_flush(ep);
}

void sun4v_ldc_allow_reliable(Sun4vLdcEndpoint *ep)
{
    ep->modes |= 1 << LDC_MODE_RELIABLE;
}

bool sun4v_ldc_send(Sun4vLdcEndpoint *ep, const void *msg, size_t len)
{
    const uint8_t *p = msg;
    size_t off = 0;
    bool rel = ep->mode == LDC_MODE_RELIABLE;
    size_t maxn = rel ? SUN4V_LDC_PAYLOAD_REL : SUN4V_LDC_PAYLOAD;

    if (!ep->rx.entries) {
        return false;
    }
    do {
        uint8_t pkt[SUN4V_LDC_PKT] = { 0 };
        size_t n = MIN(len - off, maxn);

        pkt[0] = LDC_TYPE_DATA;
        pkt[1] = LDC_STYPE_INFO;
        pkt[3] = n | (off == 0 ? LDC_ENV_START : 0) |
                 (off + n == len ? LDC_ENV_STOP : 0);
        stl_be_p(pkt + 4, ++ep->seq);
        if (rel) {
            stl_be_p(pkt + LDC_ACKID_OFF, ep->peer_seq);
            memcpy(pkt + LDC_PAYLOAD_OFF_REL, p + off, n);
        } else {
            memcpy(pkt + LDC_PAYLOAD_OFF, p + off, n);
        }
        ldc_push(ep, pkt);
        off += n;
    } while (off < len);
    return true;
}

/* ---- the peer's end of the link layer ----------------------------------- */

static void ldc_send_ctrl(Sun4vLdcEndpoint *ep, uint8_t stype, uint8_t ctrl,
                          uint8_t env, uint16_t major, uint16_t minor)
{
    uint8_t pkt[SUN4V_LDC_PKT] = { 0 };

    pkt[0] = LDC_TYPE_CTRL;
    pkt[1] = stype;
    pkt[2] = ctrl;
    pkt[3] = env;
    /* version, RTS and RTR packets carry seqid 0 (LDC_INIT_SEQID) */
    if (ctrl == LDC_CTRL_VER) {
        stw_be_p(pkt + LDC_PAYLOAD_OFF, major);
        stw_be_p(pkt + LDC_PAYLOAD_OFF + 2, minor);
    }
    ldc_push(ep, pkt);
}

static void ldc_ctrl_in(Sun4vLdcEndpoint *ep, const uint8_t *pkt)
{
    uint8_t stype = pkt[1], ctrl = pkt[2], env = pkt[3];

    switch (ctrl) {
    case LDC_CTRL_VER:
        if (stype != LDC_STYPE_INFO) {
            LDC_TRACE(ep, "unexpected VER subtype %u", stype);
            return;
        } else {
            unsigned int major = lduw_be_p(pkt + LDC_PAYLOAD_OFF);
            unsigned int minor = lduw_be_p(pkt + LDC_PAYLOAD_OFF + 2);

            LDC_TRACE(ep, "VER INFO v%u.%u", major, minor);
            if (ep->ver_done) {
                /* the guest renegotiates: everything above starts afresh */
                ldc_link_reset(ep);
            }
            if (major == 1) {
                /* the only version of the driver is 1.0 */
                ldc_send_ctrl(ep, LDC_STYPE_ACK, LDC_CTRL_VER, 0, 1, 0);
                ep->ver_done = true;
            } else if (major > 1) {
                ldc_send_ctrl(ep, LDC_STYPE_NACK, LDC_CTRL_VER, 0, 1, 0);
            } else {
                ldc_send_ctrl(ep, LDC_STYPE_NACK, LDC_CTRL_VER, 0, 0, 0);
            }
        }
        break;
    case LDC_CTRL_RTS:
        LDC_TRACE(ep, "RTS mode %u", env);
        if (!ep->ver_done || stype != LDC_STYPE_INFO) {
            return;
        }
        if (env >= 8 || !(ep->modes & (1 << env))) {
            LDC_TRACE(ep, "mode %u is not supported, RTS refused", env);
            ldc_send_ctrl(ep, LDC_STYPE_NACK, LDC_CTRL_RTS, env, 0, 0);
            return;
        }
        ep->mode = env;
        ep->seq = 0;
        ldc_send_ctrl(ep, LDC_STYPE_INFO, LDC_CTRL_RTR, env, 0, 0);
        break;
    case LDC_CTRL_RDX:
        LDC_TRACE(ep, "RDX: channel up");
        if (ep->ver_done && ep->mode) {
            ep->up = true;
        }
        break;
    default:
        LDC_TRACE(ep, "ignored ctrl %u/%u", ctrl, stype);
    }
}

static void ldc_data_in(Sun4vLdcEndpoint *ep, const uint8_t *pkt)
{
    unsigned int len = pkt[3] & LDC_ENV_LEN_MASK;
    bool rel = ep->mode == LDC_MODE_RELIABLE;
    unsigned int maxn = rel ? SUN4V_LDC_PAYLOAD_REL : SUN4V_LDC_PAYLOAD;
    unsigned int off = rel ? LDC_PAYLOAD_OFF_REL : LDC_PAYLOAD_OFF;

    if (!ep->up) {
        LDC_TRACE(ep, "data before the handshake is complete, dropped");
        return;
    }
    if (len > maxn) {
        LDC_TRACE(ep, "bad payload length %u", len);
        return;
    }
    ep->peer_seq = ldl_be_p(pkt + 4);
    if (pkt[3] & LDC_ENV_START) {
        ep->frag_len = 0;
        ep->in_frag = true;
    }
    if (!ep->in_frag || ep->frag_len + len > sizeof(ep->frag)) {
        LDC_TRACE(ep, "fragment without a start or too long, dropped");
        ep->in_frag = false;
        ep->frag_len = 0;
        return;
    }
    memcpy(ep->frag + ep->frag_len, pkt + off, len);
    ep->frag_len += len;
    if (pkt[3] & LDC_ENV_STOP) {
        size_t n = ep->frag_len;

        ep->in_frag = false;
        ep->frag_len = 0;
        if (rel) {
            /*
             * Reliable mode: the guest looks the acked seqid up in its own
             * transmit queue, so acknowledge the last packet of the write.
             */
            uint8_t ack[SUN4V_LDC_PKT] = { 0 };

            ack[0] = LDC_TYPE_DATA;
            ack[1] = LDC_STYPE_ACK;
            stl_be_p(ack + 4, ++ep->seq);
            stl_be_p(ack + LDC_ACKID_OFF, ep->peer_seq);
            ldc_push(ep, ack);
        }
        if (ep->ops && ep->ops->msg) {
            ep->ops->msg(ep->peer, ep, ep->frag, n);
        }
    }
}

/* one packet from the guest's transmit queue */
static void ldc_peer_in(Sun4vLdcEndpoint *ep, const uint8_t *pkt)
{
    if (ep->hv->ldc_debug) {
        fprintf(stderr, "ldc[0x%x]: <- guest type %02x/%02x/%02x env %02x "
                "seq %u\n", ep->id, pkt[0], pkt[1], pkt[2], pkt[3],
                ldl_be_p(pkt + 4));
    }
    switch (pkt[0]) {
    case LDC_TYPE_CTRL:
        ldc_ctrl_in(ep, pkt);
        break;
    case LDC_TYPE_DATA:
        if (pkt[1] == LDC_STYPE_INFO) {
            ldc_data_in(ep, pkt);
        }
        break;
    default:
        LDC_TRACE(ep, "ignored packet type 0x%x", pkt[0]);
    }
}

/* ---- shared memory ------------------------------------------------------ */

int sun4v_ldc_cookie_rw(Sun4vLdcEndpoint *ep, uint64_t cookie, void *buf,
                        size_t len, bool write)
{
    Sun4vHv *hv = ep->hv;
    uint8_t *p = buf;

    while (len) {
        unsigned int pgszc = cookie >> LDC_COOKIE_PGSZC_SHIFT;
        unsigned int shift;
        uint64_t idx, off, mte, ra, pgsize, n;

        if (pgszc >= ARRAY_SIZE(ldc_pgshift)) {
            return HV_EBADPGSZ;
        }
        shift = ldc_pgshift[pgszc];
        pgsize = 1ULL << shift;
        idx = (cookie & LDC_COOKIE_MASK) >> shift;
        off = cookie & (pgsize - 1);
        if (idx >= ep->map_entries) {
            LDC_TRACE(ep, "cookie 0x%" PRIx64 ": index %" PRIu64 " beyond the "
                      "map table (%" PRIu64 " entries)", cookie, idx,
                      ep->map_entries);
            return HV_ENOMAP;
        }
        mte = address_space_ldq_be(&address_space_memory,
                                   ep->map_ra + idx * LDC_MTE_SIZE,
                                   MEMTXATTRS_UNSPECIFIED, NULL);
        if (!(mte & LDC_MTE_PERMS)) {
            LDC_TRACE(ep, "cookie 0x%" PRIx64 ": entry %" PRIu64 " is invalid "
                      "(0x%" PRIx64 ")", cookie, idx, mte);
            return HV_ENOMAP;
        }
        if ((mte & LDC_MTE_PGSZC_MASK) != pgszc) {
            LDC_TRACE(ep, "cookie 0x%" PRIx64 ": page size code %u, entry "
                      "says %u", cookie, pgszc,
                      (unsigned int)(mte & LDC_MTE_PGSZC_MASK));
            return HV_EBADPGSZ;
        }
        /*
         * The exporter grants copy access (shadow maps) or direct access
         * (direct maps) by the way it binds the memory; a peer inside QEMU
         * reaches the memory in either case, so either permission serves.
         */
        if (!(mte & (write ? (LDC_MTE_CPW | LDC_MTE_W)
                           : (LDC_MTE_CPR | LDC_MTE_R)))) {
            LDC_TRACE(ep, "cookie 0x%" PRIx64 ": entry 0x%" PRIx64 " does not "
                      "allow %s", cookie, mte, write ? "writing" : "reading");
            return HV_ENOACCESS;
        }
        ra = (mte & LDC_MTE_RA_MASK) & ~(pgsize - 1);
        n = MIN(len, pgsize - off);
        if (!sun4v_hv_ra_ok(hv, ra + off, n)) {
            LDC_TRACE(ep, "cookie 0x%" PRIx64 ": real address 0x%" PRIx64
                      " is outside the memory", cookie, ra + off);
            return HV_ENORADDR;
        }
        if (write) {
            address_space_write(&address_space_memory, ra + off,
                                MEMTXATTRS_UNSPECIFIED, p, n);
        } else {
            address_space_read(&address_space_memory, ra + off,
                               MEMTXATTRS_UNSPECIFIED, p, n);
        }
        p += n;
        len -= n;
        cookie += n;
    }
    return HV_EOK;
}

uint64_t sun4v_ldc_export(Sun4vLdcEndpoint *ep, void *host, size_t len)
{
    const uint64_t pgsize = 1ULL << SUN4V_LDC_EXP_PGSHIFT;
    uint64_t npages = DIV_ROUND_UP(len, pgsize);
    Sun4vLdc *ldc = ep->hv->ldc;

    if (ep->nexp >= SUN4V_LDC_MAXEXP || !len) {
        return UINT64_MAX;
    }
    if (ep->hv->ldc_mapin) {
        g_autofree char *name = g_strdup_printf("sun4v-ldc-%u-export%u",
                                                ep->id, ep->nexp);

        assert(!((uintptr_t)host & (pgsize - 1)));
        qemu_mutex_lock(&ldc->map_lock);
        if (ldc->win_next + npages * pgsize > LDC_MAPIN_RASIZE) {
            qemu_mutex_unlock(&ldc->map_lock);
            return UINT64_MAX;
        }
        ep->exp[ep->nexp].ra = LDC_MAPIN_BASERA + ldc->win_next;
        ldc->win_next += npages * pgsize;
        qemu_mutex_unlock(&ldc->map_lock);
        memory_region_init_ram_ptr(&ep->exp[ep->nexp].mr, NULL, name,
                                   npages * pgsize, host);
        memory_region_add_subregion(get_system_memory(),
                                    ep->exp[ep->nexp].ra,
                                    &ep->exp[ep->nexp].mr);
        ep->exp[ep->nexp].mapped = true;
    }
    ep->exp[ep->nexp].idx0 = ep->next_exp_idx;
    ep->exp[ep->nexp].host = host;
    ep->exp[ep->nexp].len = len;
    ep->nexp++;
    ep->next_exp_idx += npages;
    return ep->exp[ep->nexp - 1].idx0 << SUN4V_LDC_EXP_PGSHIFT;
}

/*
 * ldc_copy(id, flags, cookie, raddr, length) -> status, length done: copy
 * between a local buffer and memory the peer exports (flags 0 = from the
 * exporter, 1 = to it).  The exported memory is the QEMU memory the peer
 * registered with sun4v_ldc_export().
 */
static void ldc_copy(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    uint64_t flags = ARG(env, 1), cookie = ARG(env, 2);
    uint64_t raddr = ARG(env, 3), len = ARG(env, 4);
    uint64_t idx, off, pos, n;
    unsigned int i;

    if (flags > 1) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if ((raddr | len | cookie) & 7) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!sun4v_hv_ra_ok(ep->hv, raddr, len)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    if ((cookie >> LDC_COOKIE_PGSZC_SHIFT) != 0) {
        RET(env, 0, HV_EBADPGSZ);               /* exports are 8K pages */
    } else {
        idx = (cookie & LDC_COOKIE_MASK) >> SUN4V_LDC_EXP_PGSHIFT;
        off = cookie & ((1ULL << SUN4V_LDC_EXP_PGSHIFT) - 1);
        for (i = 0; i < ep->nexp; i++) {
            uint64_t npages = DIV_ROUND_UP(ep->exp[i].len,
                                           1ULL << SUN4V_LDC_EXP_PGSHIFT);

            if (idx < ep->exp[i].idx0 || idx >= ep->exp[i].idx0 + npages) {
                continue;
            }
            pos = ((idx - ep->exp[i].idx0) << SUN4V_LDC_EXP_PGSHIFT) + off;
            n = pos >= ep->exp[i].len ? 0 : MIN(len, ep->exp[i].len - pos);
            if (n) {
                if (flags == 0) {
                    address_space_write(&address_space_memory, raddr,
                                        MEMTXATTRS_UNSPECIFIED,
                                        ep->exp[i].host + pos, n);
                } else {
                    address_space_read(&address_space_memory, raddr,
                                       MEMTXATTRS_UNSPECIFIED,
                                       ep->exp[i].host + pos, n);
                }
            }
            LDC_TRACE(ep, "copy %s cookie 0x%" PRIx64 " %" PRIu64 " of %"
                      PRIu64 " bytes", flags ? "out" : "in", cookie, n, len);
            RET(env, 1, n);
            RET(env, 0, HV_EOK);
            return;
        }
        LDC_TRACE(ep, "copy: cookie 0x%" PRIx64 " names no exported memory",
                  cookie);
        RET(env, 0, HV_ENOMAP);
    }
}

/* ---- ldc_mapin / ldc_unmap ---------------------------------------------- */

/* the CPU hook: the permissions of the window page at @ra, 0: not mapped in */
unsigned int sun4v_ldc_ra_extra(void *opaque, uint64_t ra)
{
    Sun4vHv *hv = opaque;
    unsigned int i, perms = 0;

    if (!hv->ldc || ra < LDC_MAPIN_BASERA) {
        return 0;
    }
    /* called from any vCPU thread, without the BQL */
    qemu_mutex_lock(&hv->ldc->map_lock);
    if (ra < LDC_MAPIN_BASERA + hv->ldc->win_next) {
        for (i = 0; i < hv->ldc->nmapped; i++) {
            if (hv->ldc->mapped[i].ra == ra) {
                perms = LDC_MAP_R | LDC_MAP_W;
                break;
            }
        }
    }
    qemu_mutex_unlock(&hv->ldc->map_lock);
    return perms;
}

/* the guest's translations of window pages are void: drop what the TLB holds */
static void ldc_mapin_flush(Sun4vHv *hv)
{
    unsigned int i;

    for (i = 0; i < SUN4V_HV_MAXCPUS; i++) {
        if (hv->cpu[i]) {
            tlb_flush(env_cpu(hv->cpu[i]));
        }
    }
}

/*
 * ldc_mapin(id, cookie) -> status, raddr, perms: make the page the cookie
 * names guest memory.  Errors as hcall_ldc_mapin: not supported when there is
 * no window, ENOMAP for a cookie of no exported page, EBADPGSZ (exports are 8K
 * pages), ETOOMANY when the table of mapped pages is full.  A page mapped in
 * twice has one address and a reference count.
 */
static void ldc_mapin(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    Sun4vHv *hv = ep->hv;
    uint64_t cookie = ARG(env, 1);
    uint64_t pgsize = 1ULL << SUN4V_LDC_EXP_PGSHIFT;
    uint64_t idx, off, page_ra;
    unsigned int i, nmapped;

    if (!hv->ldc_mapin) {
        RET(env, 0, HV_ENOTSUPPORTED);
        return;
    }
    if ((cookie >> LDC_COOKIE_PGSZC_SHIFT) != 0) {
        RET(env, 0, HV_EBADPGSZ);
        return;
    }
    idx = (cookie & LDC_COOKIE_MASK) >> SUN4V_LDC_EXP_PGSHIFT;
    off = cookie & (pgsize - 1);
    for (i = 0; i < ep->nexp; i++) {
        uint64_t npages = DIV_ROUND_UP(ep->exp[i].len, pgsize);

        if (ep->exp[i].mapped && idx >= ep->exp[i].idx0 &&
            idx < ep->exp[i].idx0 + npages) {
            break;
        }
    }
    if (i == ep->nexp) {
        LDC_TRACE(ep, "mapin: cookie 0x%" PRIx64 " names no exported page",
                  cookie);
        RET(env, 0, HV_ENOMAP);
        return;
    }
    page_ra = ep->exp[i].ra + ((idx - ep->exp[i].idx0) << SUN4V_LDC_EXP_PGSHIFT);
    qemu_mutex_lock(&hv->ldc->map_lock);
    for (i = 0; i < hv->ldc->nmapped; i++) {
        if (hv->ldc->mapped[i].ra == page_ra) {
            break;
        }
    }
    if (i == hv->ldc->nmapped) {
        if (i == SUN4V_LDC_MAXMAPIN) {
            qemu_mutex_unlock(&hv->ldc->map_lock);
            RET(env, 0, HV_ETOOMANY);
            return;
        }
        hv->ldc->mapped[i].ra = page_ra;
        hv->ldc->mapped[i].refs = 0;
        hv->ldc->nmapped++;
    }
    hv->ldc->mapped[i].refs++;
    nmapped = hv->ldc->nmapped;
    qemu_mutex_unlock(&hv->ldc->map_lock);
    LDC_TRACE(ep, "mapin cookie 0x%" PRIx64 " -> real address 0x%" PRIx64
              " (%u mapped)", cookie, page_ra + off, nmapped);
    RET(env, 1, page_ra + off);
    RET(env, 2, LDC_MAP_R | LDC_MAP_W);
    RET(env, 0, HV_EOK);
}

/*
 * ldc_unmap(raddr) -> status: the page mapped in at @raddr is no longer
 * guest memory.  ENORADDR outside the window, ENOMAP for a page that is not
 * mapped in (hcall_ldc_unmap).  The guest has demapped its own mappings first
 * (it is told to); the TLB is flushed in any case, and a later access to the
 * page misses and finds it gone.
 */
static void ldc_unmap(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t ra = ARG(env, 0) & ~((1ULL << SUN4V_LDC_EXP_PGSHIFT) - 1);
    unsigned int i;
    bool gone = false;

    if (!hv->ldc || !hv->ldc_mapin || ra < LDC_MAPIN_BASERA ||
        ra >= LDC_MAPIN_BASERA + hv->ldc->win_next) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    qemu_mutex_lock(&hv->ldc->map_lock);
    for (i = 0; i < hv->ldc->nmapped; i++) {
        if (hv->ldc->mapped[i].ra == ra) {
            break;
        }
    }
    if (i == hv->ldc->nmapped) {
        qemu_mutex_unlock(&hv->ldc->map_lock);
        RET(env, 0, HV_ENOMAP);
        return;
    }
    if (--hv->ldc->mapped[i].refs == 0) {
        hv->ldc->mapped[i] = hv->ldc->mapped[--hv->ldc->nmapped];
        gone = true;
    }
    qemu_mutex_unlock(&hv->ldc->map_lock);
    if (gone) {
        ldc_mapin_flush(hv);
    }
    RET(env, 0, HV_EOK);
}

/* ---- hypercalls --------------------------------------------------------- */

static bool ldc_q_geometry(Sun4vHv *hv, uint64_t base, uint64_t n, int *status)
{
    if (n < 2 || (n & (n - 1)) || n > SUN4V_LDC_MAXQ) {
        *status = HV_EINVAL;
    } else if (base & (n * SUN4V_LDC_PKT - 1)) {
        *status = HV_EBADALIGN;
    } else if (!sun4v_hv_ra_ok(hv, base, n * SUN4V_LDC_PKT)) {
        *status = HV_ENORADDR;
    } else {
        return true;
    }
    return false;
}

/* ldc_tx_qconf(id, base, nentries) */
static void ldc_tx_qconf(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    uint64_t base = ARG(env, 1), n = ARG(env, 2);
    int status;

    if (n == 0) {
        ep->tx.entries = 0;
    } else if (!ldc_q_geometry(ep->hv, base, n, &status)) {
        RET(env, 0, status);
        return;
    } else {
        ep->tx.base = base;
        ep->tx.entries = n;
    }
    ep->tx.head = ep->tx.tail = 0;
    LDC_TRACE(ep, "tx_qconf base 0x%" PRIx64 " entries %" PRIu64, base, n);
    RET(env, 0, HV_EOK);
}

/* ldc_rx_qconf(id, base, nentries): the link restarts */
static void ldc_rx_qconf(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    uint64_t base = ARG(env, 1), n = ARG(env, 2);
    int status;

    if (n == 0) {
        ep->rx.entries = 0;
    } else if (!ldc_q_geometry(ep->hv, base, n, &status)) {
        RET(env, 0, status);
        return;
    } else {
        ep->rx.base = base;
        ep->rx.entries = n;
    }
    ep->rx.head = ep->rx.tail = 0;
    LDC_TRACE(ep, "rx_qconf base 0x%" PRIx64 " entries %" PRIu64, base, n);
    ldc_link_reset(ep);
    sun4v_hv_intr_update(ep->hv, ep->rx_intr);
    RET(env, 0, HV_EOK);
}

/* ldc_{tx,rx}_qinfo(id) -> base, nentries */
static void ldc_qinfo(Sun4vLdcQueue *q, CPUSPARCState *env)
{
    RET(env, 0, HV_EOK);
    RET(env, 1, q->entries ? q->base : 0);
    RET(env, 2, q->entries);
}

/* ldc_{tx,rx}_get_state(id) -> head, tail, state */
static void ldc_get_state(Sun4vLdcQueue *q, CPUSPARCState *env)
{
    if (!q->entries) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    RET(env, 1, q->head);
    RET(env, 2, q->tail);
    RET(env, 3, LDC_CHANNEL_UP);        /* the peer is always there */
    RET(env, 0, HV_EOK);
}

/* ldc_tx_set_qtail(id, tail): hand the new packets to the peer */
static void ldc_tx_set_qtail(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    uint64_t tail = ARG(env, 1);
    uint32_t size = ep->tx.entries * SUN4V_LDC_PKT;
    uint32_t head = ep->tx.head, cur = ep->tx.tail;
    bool ok;

    if (tail & (SUN4V_LDC_PKT - 1)) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!ep->tx.entries || tail >= size) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    /* the tail may only advance: tail > cur, or wrapped round to before head */
    if (cur >= head) {
        ok = tail > cur || tail < head;
    } else {
        ok = tail > cur && tail < head;
    }
    if (!ok) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    while (head != tail) {
        uint8_t pkt[SUN4V_LDC_PKT];

        address_space_read(&address_space_memory, ep->tx.base + head,
                           MEMTXATTRS_UNSPECIFIED, pkt, sizeof(pkt));
        head = (head + SUN4V_LDC_PKT) % size;
        ep->tx.head = head;
        ldc_peer_in(ep, pkt);
    }
    ep->tx.head = ep->tx.tail = tail;
    RET(env, 0, HV_EOK);
}

/* ldc_rx_set_qhead(id, head): the guest consumed packets */
static void ldc_rx_set_qhead(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    uint64_t head = ARG(env, 1);
    uint32_t size = ep->rx.entries * SUN4V_LDC_PKT;
    uint32_t h = ep->rx.head, t = ep->rx.tail;
    bool ok;

    if (head & (SUN4V_LDC_PKT - 1)) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!ep->rx.entries || head >= size) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (h < t) {
        ok = head > h && head <= t;
    } else {
        ok = head > h || head <= t;
    }
    if (!ok) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    ep->rx.head = head;
    ldc_rx_flush(ep);
    RET(env, 0, HV_EOK);
}

/* ldc_rx_get_state also pulls in what was waiting for room */
static void ldc_rx_get_state(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    ldc_rx_flush(ep);
    ldc_get_state(&ep->rx, env);
}

/* ldc_set_map_table(id, base, nentries) */
static void ldc_set_map_table(Sun4vLdcEndpoint *ep, CPUSPARCState *env)
{
    uint64_t base = ARG(env, 1), n = ARG(env, 2);

    if (n == 0) {
        ep->map_ra = 0;
        ep->map_entries = 0;
        RET(env, 0, HV_EOK);
        return;
    }
    if (base & 63) {
        RET(env, 0, HV_EBADALIGN);
    } else if (n < 2 || (n & (n - 1)) || n >= LDC_MAX_MAP_ENTRIES) {
        RET(env, 0, HV_EINVAL);
    } else if (!sun4v_hv_ra_ok(ep->hv, base, n * LDC_MTE_SIZE)) {
        RET(env, 0, HV_ENORADDR);
    } else {
        ep->map_ra = base;
        ep->map_entries = n;
        LDC_TRACE(ep, "map table at 0x%" PRIx64 ", %" PRIu64 " entries", base, n);
        RET(env, 0, HV_EOK);
    }
}

void sun4v_ldc_hcall(Sun4vHv *hv, CPUSPARCState *env, uint64_t fn)
{
    Sun4vLdcEndpoint *ep = ldc_ep(hv, ARG(env, 0));

    if (fn == HV_FN_LDC_UNMAP) {        /* takes a real address, no channel */
        ldc_unmap(hv, env);
        return;
    }
    if (!ep) {
        RET(env, 0, HV_ECHANNEL);
        return;
    }
    switch (fn) {
    case HV_FN_LDC_TX_QCONF:
        ldc_tx_qconf(ep, env);
        break;
    case HV_FN_LDC_TX_QINFO:
        ldc_qinfo(&ep->tx, env);
        break;
    case HV_FN_LDC_TX_GET_STATE:
        ldc_get_state(&ep->tx, env);
        break;
    case HV_FN_LDC_TX_SET_QTAIL:
        ldc_tx_set_qtail(ep, env);
        break;
    case HV_FN_LDC_RX_QCONF:
        ldc_rx_qconf(ep, env);
        break;
    case HV_FN_LDC_RX_QINFO:
        ldc_qinfo(&ep->rx, env);
        break;
    case HV_FN_LDC_RX_GET_STATE:
        ldc_rx_get_state(ep, env);
        break;
    case HV_FN_LDC_RX_SET_QHEAD:
        ldc_rx_set_qhead(ep, env);
        break;
    case HV_FN_LDC_SET_MAP_TABLE:
        ldc_set_map_table(ep, env);
        break;
    case HV_FN_LDC_GET_MAP_TABLE:
        RET(env, 0, HV_EOK);
        RET(env, 1, ep->map_ra);
        RET(env, 2, ep->map_entries);
        break;
    case HV_FN_LDC_COPY:
        ldc_copy(ep, env);
        break;
    case HV_FN_LDC_MAPIN:
        ldc_mapin(ep, env);
        break;
    case HV_FN_LDC_REVOKE:
        /* not implemented by the real hypervisor either (hcall_ldc_revoke);
         * the peers of this model never map the guest's pages anyway */
        RET(env, 0, HV_ENOTSUPPORTED);
        break;
    default:
        RET(env, 0, HV_EBADTRAP);
    }
}
