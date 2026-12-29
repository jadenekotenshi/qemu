/*
 * LEMU BBS: a command line for the guest on a serial port
 *
 *   -chardev bbs,id=b,dir=/host/folder -serial chardev:b
 *   -serial bbs:/host/folder
 *
 * The guest's terminal program gets a "lemu> " prompt, like a BBS. From
 * there it moves files to and from the host folder with ZMODEM, YMODEM,
 * XMODEM and Kermit, and logs in to other computers with telnet and ssh:
 * a network for guests that have none. Terminal programs can also dial
 * telnet hosts with ATDT, like with a modem. A guest with TCP/IP gets
 * a real network, with SLIP or PPP (bbs-ip.c).
 *
 * The session runs in a thread of its own and works on the line like a
 * program on a terminal (bbs-shell.c). This file only moves the bytes
 * between the serial port and two queues, and does the flow control.
 * Lowering DTR hangs up.
 *
 * RTS/CTS (on by default): the BBS sends nothing while the guest holds
 * RTS low, and lowers CTS while its input queue is almost full. A guest
 * that never raises RTS is not held. XON/XOFF (off by default): the
 * guest's XOFF stops the BBS until XON, and the BBS sends XOFF and XON
 * for its input queue. Not during XMODEM and YMODEM: their data holds
 * these bytes.
 *
 * The modem escape: while a command runs, +++ with a second of quiet
 * before and after (S2 and S12) stops it, or leaves telnet and ssh for
 * the prompt. The three characters are held back until it is clear
 * whether they are the escape or data.
 *
 * With baud=on the BBS sends to the guest at the speed the guest set on
 * its serial port (9600 until it sets one), so text comes like on a
 * real line. What the guest sends is not slowed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "qemu/option.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "chardev/char-serial.h"
#include "bbs.h"

#define BBS_IN_SIZE     65536
#define BBS_OUT_SIZE    8192
#define BBS_IN_HIGH     (BBS_IN_SIZE * 3 / 4)   /* stop the guest here */
#define BBS_IN_LOW      (BBS_IN_SIZE / 4)       /* and let it go here */

/* Host timers fire late: the line may run this far behind the BBS */
#define BBS_PACE_AHEAD  (2 * SCALE_MS)

#define XON             0x11
#define XOFF            0x13

typedef struct BbsRing {
    uint8_t *buf;
    uint32_t size, head, len;
} BbsRing;

typedef struct BbsChardev {
    Chardev parent;

    Bbs bbs;
    QemuThread thread;
    bool running;

    QemuMutex lock;
    QemuCond cond;              /* input came, output went, hangup, quit */
    BbsRing in;                 /* from the guest */
    BbsRing out;                /* to the guest */
    QEMUBH *bh;                 /* pushes the output out */
    int tiocm;
    bool hangup;
    bool quit;
    bool wake;                  /* a read must not wait */

    /* Flow control */
    int flow;                   /* BBS_FLOW_* in use now */
    bool rts_seen;              /* the guest raised RTS: RTS low stops us */
    bool xoff;                  /* the guest sent XOFF */
    bool in_full;               /* the input queue is past BBS_IN_HIGH */
    bool xoff_sent;             /* so we sent XOFF to the guest */
    uint8_t ctl;                /* XON or XOFF to send first, or 0 */

    /* The modem escape */
    QEMUTimer *esc_timer;       /* the quiet after the third character */
    int esc_char;               /* -1: off */
    int esc_guard;              /* the quiet it needs, in ms */
    int64_t esc_last;           /* when the guest's last byte came */
    int esc_held;               /* escape characters held back */
    bool esc_hit;               /* the escape came, after esc_left bytes */
    uint32_t esc_left;

    /* baud=on: the line to the guest runs at the guest's speed */
    bool pace;
    int64_t char_ns;            /* one character on the line */
    int64_t tx_line;            /* virtual ns: the line has sent all */
    QEMUTimer *pace_timer;
} BbsChardev;

#define TYPE_CHARDEV_BBS "chardev-bbs"
DECLARE_INSTANCE_CHECKER(BbsChardev, BBS_CHARDEV, TYPE_CHARDEV_BBS)

static uint32_t ring_push(BbsRing *r, const uint8_t *buf, uint32_t len)
{
    uint32_t done = 0;

    while (done < len && r->len < r->size) {
        uint32_t tail = (r->head + r->len) % r->size;
        uint32_t n = MIN(len - done, MIN(r->size - r->len, r->size - tail));

        memcpy(r->buf + tail, buf + done, n);
        r->len += n;
        done += n;
    }
    return done;
}

static uint32_t ring_pop(BbsRing *r, uint8_t *buf, uint32_t len)
{
    uint32_t done = 0;

    while (done < len && r->len) {
        uint32_t n = MIN(len - done, MIN(r->len, r->size - r->head));

        memcpy(buf + done, r->buf + r->head, n);
        r->head = (r->head + n) % r->size;
        r->len -= n;
        done += n;
    }
    return done;
}

static void ring_clear(BbsRing *r)
{
    r->head = r->len = 0;
}

/* Flow control, with the lock held */

/* Does the guest hold our output? */
static bool bbs_held(BbsChardev *d)
{
    if (d->xoff) {
        return true;
    }
    return (d->flow & BBS_FLOW_RTSCTS) && d->rts_seen &&
           !(d->tiocm & CHR_TIOCM_RTS);
}

/* The input queue filled or emptied: tell the guest with XOFF or XON */
static bool bbs_in_check(BbsChardev *d)
{
    if (!d->in_full && d->in.len > BBS_IN_HIGH) {
        d->in_full = true;
        if (d->flow & BBS_FLOW_XONXOFF) {
            d->ctl = XOFF;
            d->xoff_sent = true;
            return true;
        }
    } else if (d->in_full && d->in.len < BBS_IN_LOW) {
        d->in_full = false;
        if (d->xoff_sent) {
            d->ctl = XON;
            d->xoff_sent = false;
            return true;
        }
    }
    return false;
}

static void bbs_flow_reset(BbsChardev *d)
{
    d->xoff = d->in_full = d->xoff_sent = false;
    d->ctl = 0;
}

/* The modem escape, with the lock held */

/* Not the escape after all: the held characters are data */
static void bbs_esc_release(BbsChardev *d)
{
    for (; d->esc_held; d->esc_held--) {
        uint8_t c = d->esc_char;

        ring_push(&d->in, &c, 1);
    }
}

static void bbs_esc_reset(BbsChardev *d)
{
    d->esc_held = 0;
    d->esc_hit = false;
    d->esc_left = 0;
}

/* A byte from the guest, at @now */
static void bbs_in_put(BbsChardev *d, uint8_t c, int64_t now)
{
    int64_t quiet = now - d->esc_last;

    d->esc_last = now;
    if (d->esc_char >= 0) {
        if (c == d->esc_char && !d->esc_hit &&
            (d->esc_held ? d->esc_held < 3 && quiet < d->esc_guard
                         : quiet >= d->esc_guard)) {
            d->esc_held++;
            timer_mod(d->esc_timer, now + d->esc_guard);
            return;
        }
        bbs_esc_release(d);
    }
    ring_push(&d->in, &c, 1);
}

/* The quiet after the last held character */
static void bbs_esc_timer(void *opaque)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    if (d->esc_held == 3) {
        d->esc_held = 0;
        d->esc_hit = true;
        d->esc_left = d->in.len;
    } else {
        bbs_esc_release(d);
    }
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

/* Main loop side */

/* How many of @n bytes the line takes now, with the lock held */
static int bbs_pace(BbsChardev *d, int n)
{
    int64_t now, t;

    if (!d->pace) {
        return n;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    t = MAX(d->tx_line, now);
    if (t > now + BBS_PACE_AHEAD) {
        timer_mod(d->pace_timer, t - BBS_PACE_AHEAD);
        return 0;
    }
    return MIN(n, (now + BBS_PACE_AHEAD - t) / d->char_ns + 1);
}

/* @n bytes went on the line, with the lock held */
static void bbs_paced(BbsChardev *d, int n)
{
    if (d->pace) {
        d->tx_line = MAX(d->tx_line, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) +
                     n * d->char_ns;
    }
}

static void bbs_flush(BbsChardev *d)
{
    Chardev *chr = CHARDEV(d);
    uint8_t buf[256];

    for (;;) {
        int n = qemu_chr_be_can_write(chr);

        if (n <= 0) {
            break;
        }
        qemu_mutex_lock(&d->lock);
        if (d->ctl) {
            /* XON and XOFF go out first, even while we are held */
            buf[0] = d->ctl;
            d->ctl = 0;
            n = 1;
            bbs_paced(d, 1);
        } else if (bbs_held(d) || !d->out.len) {
            n = 0;
        } else {
            n = ring_pop(&d->out, buf, bbs_pace(d, MIN(n, sizeof(buf))));
            if (n) {
                bbs_paced(d, n);
                qemu_cond_broadcast(&d->cond);
            }
        }
        qemu_mutex_unlock(&d->lock);
        if (!n) {
            break;
        }
        qemu_chr_be_write(chr, buf, n);
    }
}

static void bbs_bh(void *opaque)
{
    bbs_flush(opaque);
}

/*
 * The guest took bytes. Refill later, not from inside its read of the
 * receive register: else the FIFO is never empty, the guest's interrupt
 * handler never ends, and its tty layer gets no time to lower RTS.
 */
static void bbs_chr_accept_input(Chardev *chr)
{
    qemu_bh_schedule(BBS_CHARDEV(chr)->bh);
}

/*
 * The guest wrote: queue it for the session, drop what does not fit.
 * With XON/XOFF, take those two out of the data.
 */
static int bbs_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    BbsChardev *d = BBS_CHARDEV(chr);
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    bool was, kick;

    qemu_mutex_lock(&d->lock);
    was = d->xoff;
    for (int i = 0; i < len; i++) {
        /* Not 0x91 and 0x93: they are in UTF-8 text */
        if (buf[i] == XOFF && (d->flow & BBS_FLOW_XONXOFF)) {
            d->xoff = true;
        } else if (buf[i] == XON && (d->flow & BBS_FLOW_XONXOFF)) {
            d->xoff = false;
        } else {
            bbs_in_put(d, buf[i], now);
        }
    }
    kick = was && !d->xoff;
    kick |= bbs_in_check(d);
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
    if (kick) {
        /* Not from here: we are inside the serial port's transmit */
        qemu_bh_schedule(d->bh);
    }
    return len;
}

static int bbs_chr_ioctl(Chardev *chr, int cmd, void *arg)
{
    BbsChardev *d = BBS_CHARDEV(chr);
    bool kick = false;
    int v;

    switch (cmd) {
    case CHR_IOCTL_SERIAL_GET_TIOCM:
        /* Always a carrier: the line is wired straight to the BBS */
        qemu_mutex_lock(&d->lock);
        v = CHR_TIOCM_DSR | CHR_TIOCM_CAR |
            (d->tiocm & (CHR_TIOCM_DTR | CHR_TIOCM_RTS));
        if (!(d->flow & BBS_FLOW_RTSCTS) || !d->in_full) {
            v |= CHR_TIOCM_CTS;
        }
        qemu_mutex_unlock(&d->lock);
        *(int *)arg = v;
        return 0;
    case CHR_IOCTL_SERIAL_SET_TIOCM:
        v = *(int *)arg;
        qemu_mutex_lock(&d->lock);
        if ((d->tiocm & CHR_TIOCM_DTR) && !(v & CHR_TIOCM_DTR)) {
            /* DTR fell: hang up, like a modem */
            d->hangup = true;
            ring_clear(&d->in);
            ring_clear(&d->out);
            bbs_flow_reset(d);
            bbs_esc_reset(d);
            d->rts_seen = false;
            qemu_cond_broadcast(&d->cond);
        }
        if (v & CHR_TIOCM_RTS) {
            kick = !(d->tiocm & CHR_TIOCM_RTS);
            d->rts_seen = true;
        }
        d->tiocm = v;
        qemu_mutex_unlock(&d->lock);
        if (kick) {
            qemu_bh_schedule(d->bh);
        }
        return 0;
    case CHR_IOCTL_SERIAL_SET_PARAMS: {
        QEMUSerialSetParams *p = arg;
        /* start bit, data, parity, stop bits */
        int bits = 1 + p->data_bits + (p->parity != 'N') + p->stop_bits;

        if (p->speed > 0) {
            qemu_mutex_lock(&d->lock);
            d->char_ns = NANOSECONDS_PER_SECOND * bits / p->speed;
            qemu_mutex_unlock(&d->lock);
            qemu_bh_schedule(d->bh);
        }
        return 0;
    }
    case CHR_IOCTL_SERIAL_SET_BREAK:
        return 0;
    default:
        return -ENOTSUP;
    }
}

/* Session side */

static int bbs_io_read(void *opaque, uint8_t *buf, int len, int ms)
{
    BbsChardev *d = opaque;
    int64_t end = ms > 0 ? bbs_now_ms() + ms : 0;
    int r;

    qemu_mutex_lock(&d->lock);
    for (;;) {
        if (d->quit) {
            r = BBS_QUIT;
            break;
        }
        if (d->hangup) {
            r = BBS_HANGUP;
            break;
        }
        if (d->esc_hit && !d->esc_left) {
            /* After the bytes that came before it */
            d->esc_hit = false;
            r = BBS_ESCAPE;
            break;
        }
        if (d->in.len) {
            r = ring_pop(&d->in, buf, d->esc_hit ? MIN(len, d->esc_left)
                                                 : len);
            if (d->esc_hit) {
                d->esc_left -= r;
            }
            if (bbs_in_check(d)) {
                qemu_bh_schedule(d->bh);
            }
            break;
        }
        if (ms == 0 || d->wake) {
            d->wake = false;
            r = BBS_TIMEOUT;
            break;
        }
        if (ms < 0) {
            qemu_cond_wait(&d->cond, &d->lock);
        } else {
            int64_t left = end - bbs_now_ms();

            if (left <= 0) {
                r = BBS_TIMEOUT;
                break;
            }
            qemu_cond_timedwait(&d->cond, &d->lock, left);
        }
    }
    qemu_mutex_unlock(&d->lock);
    return r;
}

static int bbs_io_write(void *opaque, const uint8_t *buf, int len)
{
    BbsChardev *d = opaque;
    int r = 0;

    qemu_mutex_lock(&d->lock);
    while (len > 0) {
        uint32_t n;

        if (d->quit) {
            r = BBS_QUIT;
            break;
        }
        if (d->hangup) {
            r = BBS_HANGUP;
            break;
        }
        n = ring_push(&d->out, buf, len);
        if (n) {
            buf += n;
            len -= n;
            qemu_bh_schedule(d->bh);
        } else {
            qemu_cond_wait(&d->cond, &d->lock);
        }
    }
    qemu_mutex_unlock(&d->lock);
    return r;
}

static void bbs_io_drop_output(void *opaque)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    ring_clear(&d->out);
    qemu_mutex_unlock(&d->lock);
}

static void bbs_io_wake(void *opaque)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    d->wake = true;
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

static void bbs_io_reset(void *opaque)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    d->hangup = false;
    ring_clear(&d->in);
    bbs_esc_reset(d);
    qemu_mutex_unlock(&d->lock);
}

static void bbs_io_escape(void *opaque, int c, int guard_ms)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    if (c != d->esc_char || guard_ms != d->esc_guard) {
        /* What is held back is data, the escape that came is old */
        bbs_esc_release(d);
        d->esc_hit = false;
        d->esc_left = 0;
        d->esc_char = c;
        d->esc_guard = guard_ms;
    }
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

static void bbs_io_flow(void *opaque, int flow)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    if (!(flow & BBS_FLOW_XONXOFF)) {
        /* Let go of a guest we stopped, and take no XOFF from it */
        if (d->xoff_sent) {
            d->ctl = XON;
            d->xoff_sent = false;
        }
        d->xoff = false;
    } else if (d->in_full && !(d->flow & BBS_FLOW_XONXOFF)) {
        d->ctl = XOFF;
        d->xoff_sent = true;
    }
    d->flow = flow;
    qemu_mutex_unlock(&d->lock);
    qemu_bh_schedule(d->bh);
}

static const BbsOps bbs_chardev_ops = {
    .read = bbs_io_read,
    .write = bbs_io_write,
    .drop_output = bbs_io_drop_output,
    .reset = bbs_io_reset,
    .wake = bbs_io_wake,
    .flow = bbs_io_flow,
    .escape = bbs_io_escape,
};

static void *bbs_thread(void *opaque)
{
    BbsChardev *d = opaque;

    bbs_main(&d->bbs);
    return NULL;
}

static bool bbs_chr_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    BbsChardev *d = BBS_CHARDEV(chr);
    ChardevBbs *opts = backend->u.bbs.data;

    if (opts->dir) {
        if (!g_file_test(opts->dir, G_FILE_TEST_IS_DIR)) {
            error_setg(errp, "bbs: %s is not a folder", opts->dir);
            return false;
        }
        d->bbs.root = g_canonicalize_filename(opts->dir, NULL);
#ifndef _WIN32
        d->bbs.root_real = realpath(d->bbs.root, NULL);
        if (!d->bbs.root_real) {
            error_setg_errno(errp, errno, "bbs: %s", opts->dir);
            return false;
        }
#else
        d->bbs.root_real = g_strdup(d->bbs.root);
#endif
    }
    d->bbs.net = !opts->has_net || opts->net;
    if (opts->hostfwd && !d->bbs.net) {
        error_setg(errp, "bbs: hostfwd needs net=on");
        return false;
    }
    d->bbs.ssh_keys = opts->has_ssh_keys && opts->ssh_keys;
    d->bbs.flow_opt = 0;
    if (!opts->has_rtscts || opts->rtscts) {
        d->bbs.flow_opt |= BBS_FLOW_RTSCTS;
    }
    if (opts->has_xonxoff && opts->xonxoff) {
        d->bbs.flow_opt |= BBS_FLOW_XONXOFF;
    }
    d->bbs.flow = d->flow = d->bbs.flow_opt;
    d->pace = opts->has_baud && opts->baud;
    d->char_ns = NANOSECONDS_PER_SECOND * 10 / 9600;    /* 9600 8N1 */
    d->bbs.ops = &bbs_chardev_ops;
    d->bbs.opaque = d;

    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    d->in.size = BBS_IN_SIZE;
    d->in.buf = g_malloc(BBS_IN_SIZE);
    d->out.size = BBS_OUT_SIZE;
    d->out.buf = g_malloc(BBS_OUT_SIZE);
    d->bh = qemu_bh_new(bbs_bh, d);
    d->esc_timer = timer_new_ms(QEMU_CLOCK_REALTIME, bbs_esc_timer, d);
    d->esc_char = -1;
    d->pace_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, bbs_bh, d);
    d->bbs.label = chr->label ? chr->label : "bbs";
    d->bbs.ipnet = bbs_net_new(&d->bbs, opts->hostfwd);
    qemu_thread_create(&d->thread, "bbs", bbs_thread, d,
                       QEMU_THREAD_JOINABLE);
    d->running = true;
    qemu_chr_be_event(chr, CHR_EVENT_OPENED);
    return true;
}

static void bbs_finalize(Object *obj)
{
    BbsChardev *d = BBS_CHARDEV(obj);

    if (d->running) {
        qemu_mutex_lock(&d->lock);
        d->quit = true;
        qemu_cond_broadcast(&d->cond);
        qemu_mutex_unlock(&d->lock);
        bbs_net_quit(d->bbs.ipnet);
        qemu_thread_join(&d->thread);
        bbs_net_free(d->bbs.ipnet);
        qemu_bh_delete(d->bh);
        timer_free(d->esc_timer);
        timer_free(d->pace_timer);
        qemu_cond_destroy(&d->cond);
        qemu_mutex_destroy(&d->lock);
        g_free(d->in.buf);
        g_free(d->out.buf);
    }
    g_free(d->bbs.root);
#ifndef _WIN32
    free(d->bbs.root_real);
#else
    g_free(d->bbs.root_real);
#endif
    g_free(d->bbs.cwd);
}

static void bbs_chr_parse(QemuOpts *opts, ChardevBackend *backend,
                          Error **errp)
{
    ChardevBbs *bbs;
    const char *dir = qemu_opt_get(opts, "dir");
    const char *fwd;
    QemuOptsIter iter;
    strList **tail;

    backend->type = CHARDEV_BACKEND_KIND_BBS;
    bbs = backend->u.bbs.data = g_new0(ChardevBbs, 1);
    qemu_chr_parse_common(opts, qapi_ChardevBbs_base(bbs));
    bbs->dir = g_strdup(dir);
    tail = &bbs->hostfwd;
    bbs->has_net = qemu_opt_get(opts, "net");
    bbs->net = qemu_opt_get_bool(opts, "net", true);
    bbs->has_ssh_keys = qemu_opt_get(opts, "ssh-keys");
    bbs->ssh_keys = qemu_opt_get_bool(opts, "ssh-keys", false);
    bbs->has_rtscts = qemu_opt_get(opts, "rtscts");
    bbs->rtscts = qemu_opt_get_bool(opts, "rtscts", true);
    bbs->has_xonxoff = qemu_opt_get(opts, "xonxoff");
    bbs->xonxoff = qemu_opt_get_bool(opts, "xonxoff", false);
    bbs->has_baud = qemu_opt_get(opts, "baud");
    bbs->baud = qemu_opt_get_bool(opts, "baud", false);
    qemu_opt_iter_init(&iter, opts, "hostfwd");
    while ((fwd = qemu_opt_iter_next(&iter))) {
        QAPI_LIST_APPEND(tail, g_strdup(fwd));
    }
}

static void bbs_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_parse = bbs_chr_parse;
    cc->chr_open = bbs_chr_open;
    cc->chr_write = bbs_chr_write;
    cc->chr_accept_input = bbs_chr_accept_input;
    cc->chr_ioctl = bbs_chr_ioctl;
}

static const TypeInfo bbs_type = {
    .name = TYPE_CHARDEV_BBS,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(BbsChardev),
    .instance_finalize = bbs_finalize,
    .class_init = bbs_class_init,
};

static void bbs_register_types(void)
{
    type_register_static(&bbs_type);
}

type_init(bbs_register_types);
