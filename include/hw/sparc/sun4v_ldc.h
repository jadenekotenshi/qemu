/*
 * Logical domain channels (LDC) of the "sun4v-ldom" machine
 *
 * The hypervisor API group LDC (0x101): every channel endpoint of the guest
 * has a transmit and a receive queue of 64-byte packets in guest memory, an
 * export map table for shared memory, and two interrupt sources (cookie mode,
 * see the vintr_* calls) named by the MD "channel-endpoint" node.  The other
 * end of every channel is not a second domain but an object inside QEMU (the
 * virtual disk server, later the virtual switch); it plugs in through
 * Sun4vLdcPeerOps and sees whole messages.
 *
 * Link layer, as the Solaris LDC driver speaks it in unreliable mode (and, for
 * the endpoints that allow it, reliable mode: the data sits at offset 16
 * after an ackid, 48 bytes a packet, and every message the guest sends is
 * acknowledged with a DATA/ACK packet carrying its seqid): the
 * guest opens the channel with VER INFO; the peer answers VER ACK, the guest
 * sends RTS and the peer answers RTR, the guest sends RDX and the channel is
 * up.  Data messages are cut into 56-byte payloads (offset 8 of the packet),
 * the envelope byte carrying the length and the START (0x40) / STOP (0x80)
 * fragment flags.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_LDC_H
#define HW_SPARC_SUN4V_LDC_H

#include "hw/sparc/sun4v_hv.h"
#include "system/memory.h"
#include "qemu/thread.h"

#define SUN4V_LDC_MAXEP         16
#define SUN4V_LDC_PKT           64      /* bytes of a queue entry / packet */
#define SUN4V_LDC_PAYLOAD       56      /* data bytes of an unreliable packet */
#define SUN4V_LDC_PAYLOAD_REL   48      /* data bytes of a reliable packet */
#define SUN4V_LDC_MAXMSG        4096    /* longest reassembled message */
#define SUN4V_LDC_MAXQ          (1u << 16)  /* entries of a queue, at most */
#define SUN4V_LDC_MAXEXP        4       /* memory regions a peer exports */
#define SUN4V_LDC_MAXMAPIN      1024    /* pages the guest can have mapped in */
#define SUN4V_LDC_EXP_PGSHIFT   13      /* exported memory is named in 8K pages */

/* packet header: type, subtype, ctrl, env, be32 seqid, payload at offset 8 */
#define LDC_TYPE_CTRL           0x01
#define LDC_TYPE_DATA           0x02
#define LDC_TYPE_ERR            0x10
#define LDC_STYPE_INFO          0x01
#define LDC_STYPE_ACK           0x02
#define LDC_STYPE_NACK          0x04
#define LDC_CTRL_VER            0x01
#define LDC_CTRL_RTS            0x02
#define LDC_CTRL_RTR            0x03
#define LDC_CTRL_RDX            0x04
#define LDC_ENV_LEN_MASK        0x3f
#define LDC_ENV_START           0x40
#define LDC_ENV_STOP            0x80
#define LDC_MODE_UNRELIABLE     1
#define LDC_MODE_RELIABLE       3
#define LDC_PAYLOAD_OFF         8       /* unreliable: data at 8 */
#define LDC_PAYLOAD_OFF_REL     16      /* reliable: ackid at 12, data at 16 */
#define LDC_ACKID_OFF           12

/* channel_state of ldc_{tx,rx}_get_state */
#define LDC_CHANNEL_DOWN        0
#define LDC_CHANNEL_UP          1

typedef struct Sun4vLdcEndpoint Sun4vLdcEndpoint;

typedef struct Sun4vLdcPeerOps {
    /* a complete message arrived from the guest */
    void (*msg)(void *opaque, Sun4vLdcEndpoint *ep, const uint8_t *msg,
                size_t len);
    /* the guest (re)configured its receive queue: the link starts afresh */
    void (*reset)(void *opaque, Sun4vLdcEndpoint *ep);
} Sun4vLdcPeerOps;

typedef struct Sun4vLdcQueue {
    uint64_t base;                      /* real address */
    uint32_t entries;                   /* 0 = not configured */
    uint32_t head, tail;                /* byte offsets */
} Sun4vLdcQueue;

struct Sun4vLdcEndpoint {
    Sun4vHv *hv;
    uint32_t id;
    int tx_intr, rx_intr;               /* indices in hv->intr */
    Sun4vLdcQueue tx, rx;
    uint64_t map_ra;                    /* export map table */
    uint64_t map_entries;

    const Sun4vLdcPeerOps *ops;
    void *peer;

    /* link layer of the peer side */
    bool ver_done;
    bool up;                            /* RDX received: data may flow */
    uint8_t mode;
    uint8_t modes;                      /* bit per LDC_MODE_* the peer accepts */
    uint32_t seq;                       /* seqid of the last data packet sent */
    uint32_t peer_seq;                  /* seqid of the last data packet got */
    uint8_t frag[SUN4V_LDC_MAXMSG];
    size_t frag_len;
    bool in_frag;

    /* packets that did not fit the guest's receive queue yet */
    GQueue *pending;

    /* memory the peer exports to the guest (read with ldc_copy) */
    struct {
        uint64_t idx0;                  /* first map table index */
        uint8_t *host;
        size_t len;
        MemoryRegion mr;                /* the memory as guest pages ... */
        uint64_t ra;                    /* ... at this real address (mapin) */
        bool mapped;
    } exp[SUN4V_LDC_MAXEXP];
    unsigned int nexp;
    uint64_t next_exp_idx;
};

typedef struct Sun4vLdc {
    Sun4vLdcEndpoint ep[SUN4V_LDC_MAXEP];
    unsigned int nep;
    uint64_t win_next;                  /* next free real address of the window */
    struct {
        uint64_t ra;                    /* 8 KB page of the window */
        unsigned int refs;              /* ldc_mapin calls not yet unmapped */
    } mapped[SUN4V_LDC_MAXMAPIN];
    unsigned int nmapped;
    /*
     * win_next, mapped[] and nmapped are read by the CPU hook
     * (sun4v_ldc_ra_extra) from the vCPU threads, without the BQL, while a
     * hypercall on another vCPU changes them: under this lock (taken after
     * the BQL, never before it).
     */
    QemuMutex map_lock;
} Sun4vLdc;

/*
 * Add endpoint @id with its two interrupt sources (devino @tx_ino and
 * @rx_ino of channel-devices).  Returns NULL when @id is taken or a table is
 * full.  Endpoints live as long as the hypervisor does.
 */
Sun4vLdcEndpoint *sun4v_ldc_add_endpoint(Sun4vHv *hv, uint32_t id,
                                         uint32_t tx_ino, uint32_t rx_ino,
                                         const Sun4vLdcPeerOps *ops,
                                         void *peer);

/*
 * Let the endpoint accept reliable-mode channels (Domain Services use them):
 * the guest then expects every data message to be acknowledged, which the
 * endpoint does by itself.
 */
void sun4v_ldc_allow_reliable(Sun4vLdcEndpoint *ep);

/* Send a message to the guest (fragmented as needed); false = link not up */
bool sun4v_ldc_send(Sun4vLdcEndpoint *ep, const void *msg, size_t len);

/*
 * Export @len bytes of QEMU memory at @host to the guest, the way a peer
 * domain exports pages with its map table: the guest reads and writes it with
 * ldc_copy, or maps it in with ldc_mapin (hv->ldc_mapin: the memory is then
 * also guest pages in a window of real addresses, and ldc_mapin returns the
 * address of the page; without it ldc_mapin is not supported and the guest
 * falls back to copying).
 * Returns the LDC cookie address of the first byte (consecutive addresses
 * cover the region), or UINT64_MAX when the endpoint cannot export more.
 * The memory must stay valid as long as the endpoint exists, start at an
 * 8 KB boundary and be allocated in whole 8 KB pages (@len is rounded up).
 */
uint64_t sun4v_ldc_export(Sun4vLdcEndpoint *ep, void *host, size_t len);

/*
 * Copy @len bytes between @buf and the guest memory the exporter's map table
 * names with LDC cookie address @cookie (the way ldc_copy does for a peer
 * domain); @write copies buf into guest memory.  Returns 0 or a HV_E* status.
 */
int sun4v_ldc_cookie_rw(Sun4vLdcEndpoint *ep, uint64_t cookie, void *buf,
                        size_t len, bool write);

/*
 * CPU hook (CPUSPARCState.hv_ra_extra, opaque = the Sun4vHv): the permissions
 * (bit 0 read, bit 1 write) of the window page at the 8 KB aligned real
 * address @ra, 0 when the guest has not mapped it in.
 */
unsigned int sun4v_ldc_ra_extra(void *opaque, uint64_t ra);

/* Domain reset: unconfigure every queue and map table, forget link state */
void sun4v_ldc_reset(Sun4vHv *hv);

/* FAST_TRAP functions HV_FN_LDC_* */
void sun4v_ldc_hcall(Sun4vHv *hv, CPUSPARCState *env, uint64_t fn);

#endif
