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
 * telnet hosts with ATDT, like with a modem.
 *
 * The session runs in a thread of its own and works on the line like a
 * program on a terminal (bbs-shell.c). This file only moves the bytes
 * between the serial port and two queues. Lowering DTR hangs up.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/option.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "chardev/char-serial.h"
#include "bbs.h"

#define BBS_IN_SIZE     65536
#define BBS_OUT_SIZE    8192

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

/* Main loop side */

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
        n = ring_pop(&d->out, buf, MIN(n, sizeof(buf)));
        if (n) {
            qemu_cond_broadcast(&d->cond);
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

static void bbs_chr_accept_input(Chardev *chr)
{
    bbs_flush(BBS_CHARDEV(chr));
}

/* The guest wrote: queue it for the session, drop what does not fit */
static int bbs_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    BbsChardev *d = BBS_CHARDEV(chr);

    qemu_mutex_lock(&d->lock);
    ring_push(&d->in, buf, len);
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
    return len;
}

static int bbs_chr_ioctl(Chardev *chr, int cmd, void *arg)
{
    BbsChardev *d = BBS_CHARDEV(chr);
    int v;

    switch (cmd) {
    case CHR_IOCTL_SERIAL_GET_TIOCM:
        /* Always a carrier: the line is wired straight to the BBS */
        *(int *)arg = CHR_TIOCM_CTS | CHR_TIOCM_DSR | CHR_TIOCM_CAR |
                      (d->tiocm & (CHR_TIOCM_DTR | CHR_TIOCM_RTS));
        return 0;
    case CHR_IOCTL_SERIAL_SET_TIOCM:
        v = *(int *)arg;
        qemu_mutex_lock(&d->lock);
        if ((d->tiocm & CHR_TIOCM_DTR) && !(v & CHR_TIOCM_DTR)) {
            /* DTR fell: hang up, like a modem */
            d->hangup = true;
            ring_clear(&d->in);
            ring_clear(&d->out);
            qemu_cond_broadcast(&d->cond);
        }
        d->tiocm = v;
        qemu_mutex_unlock(&d->lock);
        return 0;
    case CHR_IOCTL_SERIAL_SET_PARAMS:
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
        if (d->in.len) {
            r = ring_pop(&d->in, buf, len);
            break;
        }
        if (ms == 0) {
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

static void bbs_io_reset(void *opaque)
{
    BbsChardev *d = opaque;

    qemu_mutex_lock(&d->lock);
    d->hangup = false;
    ring_clear(&d->in);
    qemu_mutex_unlock(&d->lock);
}

static const BbsOps bbs_chardev_ops = {
    .read = bbs_io_read,
    .write = bbs_io_write,
    .drop_output = bbs_io_drop_output,
    .reset = bbs_io_reset,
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
    d->bbs.ssh_keys = opts->has_ssh_keys && opts->ssh_keys;
    d->bbs.ops = &bbs_chardev_ops;
    d->bbs.opaque = d;

    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    d->in.size = BBS_IN_SIZE;
    d->in.buf = g_malloc(BBS_IN_SIZE);
    d->out.size = BBS_OUT_SIZE;
    d->out.buf = g_malloc(BBS_OUT_SIZE);
    d->bh = qemu_bh_new(bbs_bh, d);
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
        qemu_thread_join(&d->thread);
        qemu_bh_delete(d->bh);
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

    backend->type = CHARDEV_BACKEND_KIND_BBS;
    bbs = backend->u.bbs.data = g_new0(ChardevBbs, 1);
    qemu_chr_parse_common(opts, qapi_ChardevBbs_base(bbs));
    bbs->dir = g_strdup(dir);
    bbs->has_net = qemu_opt_get(opts, "net");
    bbs->net = qemu_opt_get_bool(opts, "net", true);
    bbs->has_ssh_keys = qemu_opt_get(opts, "ssh-keys");
    bbs->ssh_keys = qemu_opt_get_bool(opts, "ssh-keys", false);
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
