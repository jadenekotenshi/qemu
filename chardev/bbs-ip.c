/*
 * LEMU BBS: SLIP and PPP
 *
 * The guest's IP packets come out of SLIP or PPP (serial-ip.c) in the
 * session thread and go to a "user" netdev of the BBS's own: NAT, like
 * -netdev user. The network code runs in the main thread, so the
 * frames cross over in two queues.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-net.h"
#include "qapi/qapi-types-net.h"
#include "net/net.h"
#include "net/slirp.h"
#include "system/system.h"
#include "bbs.h"
#include "serial-ip.h"

/* Packets that wait for the guest. TCP's window stops it before this. */
#define BBS_NET_QUEUE   256

/* The addresses of -netdev user */
static const SerialIpConfig bbs_ip_config = {
    .gateway = { 10, 0, 2, 2 },
    .guest = { 10, 0, 2, 15 },
    .dns = { 10, 0, 2, 3 },
};

struct BbsNet {
    Bbs *b;
    char *id;                   /* of the netdev */
    strList *hostfwd;
    QEMUBH *bh;
    Notifier init_done;
    NetClientState *nc;         /* our end of it, for the main thread */

    QemuMutex lock;
    QemuCond cond;
    GQueue to_net;              /* GBytes */
    GQueue to_guest;
    bool want;                  /* the session waits for the network */
    bool ok;                    /* it runs */
    char *err;                  /* or why not */
    bool up;                    /* the guest is there */
    bool quit;
};

struct BbsIp {
    SerialIp s;
    Bbs *b;
};

/* The network side, in the main thread */

#ifdef CONFIG_SLIRP

typedef struct BbsNetClient {
    NetClientState nc;
    BbsNet *net;
} BbsNetClient;

/* A frame for the guest */
static ssize_t bbs_net_receive(NetClientState *nc, const uint8_t *buf,
                               size_t size)
{
    BbsNet *n = DO_UPCAST(BbsNetClient, nc, nc)->net;
    bool up;

    qemu_mutex_lock(&n->lock);
    up = n->up;
    if (up && n->to_guest.length < BBS_NET_QUEUE) {
        g_queue_push_tail(&n->to_guest, g_bytes_new(buf, size));
    }
    qemu_mutex_unlock(&n->lock);
    if (up) {
        n->b->ops->wake(n->b->opaque);
    }
    return size;
}

static void bbs_net_cleanup(NetClientState *nc)
{
    BbsNet *n = DO_UPCAST(BbsNetClient, nc, nc)->net;

    n->nc = NULL;
    qemu_mutex_lock(&n->lock);
    n->ok = false;
    qemu_mutex_unlock(&n->lock);
}

static NetClientInfo bbs_net_info = {
    .type = NET_CLIENT_DRIVER_NONE,
    .size = sizeof(BbsNetClient),
    .receive = bbs_net_receive,
    .cleanup = bbs_net_cleanup,
};

static bool bbs_net_create(BbsNet *n, Error **errp)
{
    ERRP_GUARD();
    Netdev *nd = g_new0(Netdev, 1);
    NetdevUserHostForwardList **tail = &nd->u.user.hostfwd;
    NetClientState *user;

    nd->id = g_strdup(n->id);
    nd->type = NET_CLIENT_DRIVER_USER;
    nd->u.user.has_ipv6 = true;
    nd->u.user.ipv6 = false;
    nd->u.user.has_mtu = true;
    nd->u.user.mtu = SERIAL_IP_NET_MTU;
    for (strList *l = n->hostfwd; l; l = l->next) {
        NetdevUserHostForward *f = g_new0(NetdevUserHostForward, 1);

        f->str = g_strdup(l->value);
        QAPI_LIST_APPEND(tail, f);
    }
    qmp_netdev_add(nd, errp);
    qapi_free_Netdev(nd);
    if (*errp) {
        return false;
    }
    user = qemu_find_netdev(n->id);
    /* It comes and goes with the session: not in snapshots */
    net_slirp_unregister_savevm(user);
    n->nc = qemu_new_net_client(&bbs_net_info, user, "bbs", n->b->label);
    DO_UPCAST(BbsNetClient, nc, n->nc)->net = n;
    return true;
}

static void bbs_net_delete(BbsNet *n)
{
    if (n->nc) {
        NetClientState *user = n->nc->peer;

        if (user) {
            qemu_del_net_client(user);
        }
        qemu_del_net_client(n->nc);
    }
}

#else

static bool bbs_net_create(BbsNet *n, Error **errp)
{
    error_setg(errp, "this LEMU was built without libslirp");
    return false;
}

static void bbs_net_delete(BbsNet *n)
{
}

#endif

static void bbs_net_bh(void *opaque)
{
    BbsNet *n = opaque;
    GQueue q = G_QUEUE_INIT;
    GBytes *f;
    bool want;

    qemu_mutex_lock(&n->lock);
    want = n->want;
    qemu_mutex_unlock(&n->lock);
    if (want) {
        Error *err = NULL;
        bool ok = n->nc || bbs_net_create(n, &err);

        qemu_mutex_lock(&n->lock);
        n->want = false;
        n->ok = ok;
        g_free(n->err);
        n->err = err ? g_strdup(error_get_pretty(err)) : NULL;
        qemu_cond_broadcast(&n->cond);
        qemu_mutex_unlock(&n->lock);
        error_free(err);
    }

    qemu_mutex_lock(&n->lock);
    q = n->to_net;
    g_queue_init(&n->to_net);
    qemu_mutex_unlock(&n->lock);
    while ((f = g_queue_pop_head(&q))) {
        if (n->nc) {
            size_t size;
            const uint8_t *p = g_bytes_get_data(f, &size);

            qemu_send_packet(n->nc, p, size);
        }
        g_bytes_unref(f);
    }
}

/* With hostfwd, the network starts with the VM */
static void bbs_net_init_done(Notifier *notifier, void *data)
{
    BbsNet *n = container_of(notifier, BbsNet, init_done);
    Error *err = NULL;

    if (!n->nc && !bbs_net_create(n, &err)) {
        error_prepend(&err, "bbs: ");
        error_report_err(err);
        return;
    }
    qemu_mutex_lock(&n->lock);
    n->ok = true;
    qemu_mutex_unlock(&n->lock);
}

BbsNet *bbs_net_new(Bbs *b, strList *hostfwd)
{
    BbsNet *n = g_new0(BbsNet, 1);
    strList **tail = &n->hostfwd;

    n->b = b;
    n->id = g_strdup_printf("%s.net", b->label);
    for (; hostfwd; hostfwd = hostfwd->next) {
        QAPI_LIST_APPEND(tail, g_strdup(hostfwd->value));
    }
    qemu_mutex_init(&n->lock);
    qemu_cond_init(&n->cond);
    g_queue_init(&n->to_net);
    g_queue_init(&n->to_guest);
    n->bh = qemu_bh_new(bbs_net_bh, n);
    if (n->hostfwd) {
        n->init_done.notify = bbs_net_init_done;
        qemu_add_machine_init_done_notifier(&n->init_done);
    }
    return n;
}

/* Before the session thread is joined: it must not wait for us */
void bbs_net_quit(BbsNet *n)
{
    qemu_mutex_lock(&n->lock);
    n->quit = true;
    qemu_cond_broadcast(&n->cond);
    qemu_mutex_unlock(&n->lock);
}

void bbs_net_free(BbsNet *n)
{
    if (n->hostfwd) {
        qemu_remove_machine_init_done_notifier(&n->init_done);
    }
    bbs_net_delete(n);
    qemu_bh_delete(n->bh);
    g_queue_clear_full(&n->to_net, (GDestroyNotify)g_bytes_unref);
    g_queue_clear_full(&n->to_guest, (GDestroyNotify)g_bytes_unref);
    qapi_free_strList(n->hostfwd);
    qemu_cond_destroy(&n->cond);
    qemu_mutex_destroy(&n->lock);
    g_free(n->err);
    g_free(n->id);
    g_free(n);
}

/* The session side */

/* Start the network. Returns NULL, or why it did not start. */
static char *bbs_net_start(BbsNet *n)
{
    char *err = NULL;

    qemu_mutex_lock(&n->lock);
    if (!n->ok) {
        n->want = true;
        qemu_bh_schedule(n->bh);
        while (n->want && !n->quit) {
            qemu_cond_wait(&n->cond, &n->lock);
        }
        if (!n->ok) {
            err = g_strdup(n->err ? n->err : "the network did not start");
        }
    }
    qemu_mutex_unlock(&n->lock);
    return err;
}

static void bbs_net_up(BbsNet *n, bool up)
{
    qemu_mutex_lock(&n->lock);
    n->up = up;
    g_queue_clear_full(&n->to_guest, (GDestroyNotify)g_bytes_unref);
    qemu_mutex_unlock(&n->lock);
}

static GBytes *bbs_net_next(BbsNet *n)
{
    GBytes *f;

    qemu_mutex_lock(&n->lock);
    f = g_queue_pop_head(&n->to_guest);
    qemu_mutex_unlock(&n->lock);
    return f;
}

static void bbs_ip_to_line(void *opaque, const uint8_t *buf, int len)
{
    BbsIp *ip = opaque;

    bbs_write(ip->b, buf, len);
}

static void bbs_ip_to_net(void *opaque, const uint8_t *frame, int len)
{
    BbsIp *ip = opaque;
    BbsNet *n = ip->b->ipnet;

    qemu_mutex_lock(&n->lock);
    g_queue_push_tail(&n->to_net, g_bytes_new(frame, len));
    qemu_mutex_unlock(&n->lock);
    qemu_bh_schedule(n->bh);
}

static const SerialIpOps bbs_ip_ops = {
    .line = bbs_ip_to_line,
    .net = bbs_ip_to_net,
};

/* Returns NULL with a message to the guest if there is no network */
BbsIp *bbs_ip_new(Bbs *b, bool ppp, bool dialed)
{
    g_autofree char *err = bbs_net_start(b->ipnet);
    SerialIpConfig cfg = bbs_ip_config;
    BbsIp *ip;

    if (err) {
        if (dialed) {
            bbs_result(b, BBS_NO_CARRIER);
        } else if (!b->dead) {
            bbs_printf(b, "%s: %s\n", ppp ? "ppp" : "slip", err);
        }
        return NULL;
    }
    if (dialed) {
        bbs_result(b, BBS_CONNECT);
    } else if (ppp) {
        bbs_puts(b, "Start your PPP now, +++ stops it.\n");
    } else {
        const uint8_t *g = cfg.guest, *w = cfg.gateway, *d = cfg.dns;

        bbs_printf(b, "Your address is %d.%d.%d.%d (or any other), the "
                   "gateway %d.%d.%d.%d,\nDNS %d.%d.%d.%d, MTU %d. "
                   "Start your SLIP now, +++ stops it.\n",
                   g[0], g[1], g[2], g[3], w[0], w[1], w[2], w[3],
                   d[0], d[1], d[2], d[3], SERIAL_IP_SLIP_MTU);
    }
    cfg.seed = g_random_int();
    if (b->flow & BBS_FLOW_XONXOFF) {
        cfg.accm = 1u << 0x11 | 1u << 0x13;
    }
    ip = g_new0(BbsIp, 1);
    ip->b = b;
    serial_ip_init(&ip->s, ppp ? SERIAL_IP_PPP : SERIAL_IP_SLIP, &cfg,
                   &bbs_ip_ops, ip, bbs_now_ms());
    return ip;
}

/*
 * Move packets until PPP ends: returns 0 then, BBS_ESCAPE for +++, or a
 * hangup.
 */
int bbs_ip_relay(BbsIp *ip)
{
    Bbs *b = ip->b;
    BbsNet *n = b->ipnet;
    /* SLIP can't hide XON and XOFF in its data */
    bool raw = ip->s.mode == SERIAL_IP_SLIP;
    int r = 0;

    if (raw) {
        bbs_raw(b, true);
    }
    bbs_net_up(n, true);
    while (!ip->s.ended) {
        uint8_t buf[2048];
        GBytes *f;
        int wait;

        while (!b->dead && (f = bbs_net_next(n))) {
            size_t size;
            const uint8_t *p = g_bytes_get_data(f, &size);

            serial_ip_net(&ip->s, p, size);
            g_bytes_unref(f);
        }
        wait = serial_ip_tick(&ip->s, bbs_now_ms());
        if (ip->s.ended) {
            break;
        }
        r = bbs_read(b, buf, sizeof(buf), wait);
        if (r == BBS_TIMEOUT) {
            r = 0;
            continue;
        }
        if (r < 0) {
            break;
        }
        serial_ip_line(&ip->s, buf, r);
        r = 0;
    }
    bbs_net_up(n, false);
    if (raw) {
        bbs_raw(b, false);
    }
    return r;
}

void bbs_ip_free(BbsIp *ip)
{
    serial_ip_close(&ip->s);
    g_free(ip);
}
