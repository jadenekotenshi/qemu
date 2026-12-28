/*
 * OpenGL for guest programs, run by the host's OpenGL
 *
 * A library in the guest takes the place of its libGL.  It packs the calls of
 * a program into buffers and hands these over with a system call that the
 * machine takes for itself (hw/mips/sgi_hostcall.c).  This file answers: it
 * keeps the contexts and drawables of all programs, and has a thread that
 * owns them.  The guest's CPU goes on while that thread draws.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * The parts that come from IRIS are under this licence:
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/processor.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "system/system.h"
#include "trace.h"
#include "hostgl-int.h"

/* The operations: args[0] of a call */
enum {
    OP_HELLO = 0x10000,
    OP_CREATE,
    OP_MAKECURRENT,
    OP_SWAP,
    OP_DESTROY,
    OP_GETSTRING,
    OP_RELEASE,
    OP_FINISH,
    OP_BATCH,
    OP_PBUFFER,
    OP_DRAWABLE_GONE,
    OP_SWAP_INTERVAL,
    OP_VIDEO_SYNC,
    OP_GLX_STRING,
    OP_GOODBYE,
    OP_PRESENT_STATS,
    OP_BATCH_ASYNC,             /* a buffer that nobody waits for */
    OP_FRONT_BUFFERS,           /* the library knows front from back */
    OP_PRESENT_LATER,           /* a flush of what is on the screen */
    OP_INDEX_FRAMES,            /* no: the guest shows these itself */
};

/* HELLO's second answer: the guest's library must speak the same */
#define PROTOCOL            2

#define MAX_BATCH           (16 * MiB)
/* The display that GLX_SGI_video_sync counts, and the most often that a
 * program's flushes reach the screen */
#define FRAME_NS            (NANOSECONDS_PER_SECOND / 60)
/* The longest that a program is told to sleep */
#define MAX_WAIT_NS         (10 * NANOSECONDS_PER_SECOND)
/* A thread that waits stays awake for so long: most answers come sooner */
#define SPIN_NS             (30 * SCALE_US)
#define QUEUE_LEN           16
#define SWAP_SLOTS          7

/* The seventh slot of a swap */
#define PLACE_ON_SCREEN     1
#define PLACE_FRONT         2
#define PLACE_INDEX         4
#define PLACE_FLUSH         16

/* What HostGLCall.stage says: how far a call got */
enum { STAGE_START, STAGE_BATCH, STAGE_WRITES };

typedef struct HostGLRead {
    uint64_t addr;
    uint8_t *data;
    size_t len, done;
} HostGLRead;

typedef struct HostGLWrite {
    uint64_t addr;
    uint8_t *data;
    size_t len, done;
} HostGLWrite;

/* A share group: the contexts that see the same drawables */
typedef struct Group {
    uint32_t owner;
    int members;
    GHashTable *draws;
} Group;

typedef struct Ctx {
    uint32_t id, owner;
    void *handle;
    Group *group;
    bool viewport_set;
    ClientSide cs;
} Ctx;

/* A program */
typedef struct Client {
    uint32_t id;
    Ctx *current;
    uint32_t draw, read;
    unsigned swap_interval;
    bool fronts;
    int64_t flush_shown;
    bool flush_waits;
    uint64_t flush[SWAP_SLOTS];
} Client;

typedef enum WorkKind { WORK_CALL, WORK_BATCH, WORK_FLUSH, WORK_RESET } WorkKind;

typedef struct Work {
    WorkKind kind;
    uint32_t client;
    HostGLCall *call;
    uint8_t *data;
    size_t len;
    uint64_t slots[SWAP_SLOTS];
} Work;

/* A semaphore whose waiter looks for a moment before it sleeps */
typedef struct Signal {
    unsigned sent, taken;
    QemuSemaphore sem;
} Signal;

static struct {
    bool started;

    /* From the CPU's thread to ours */
    Work queue[QUEUE_LEN];
    unsigned head, tail;
    QemuSemaphore room;
    Signal work;
    Signal have_read;

    /* From our thread to the CPU's */
    Signal answer;
    HostGLRead *want;           /* NULL: the call is answered */

    /* Buffers that nobody waits for: how many were sent, and are done */
    unsigned async_sent, async_done;
    GHashTable *async_last;     /* of each client, the last one's number */

    /* The rest belongs to our thread */
    bool usable, broken;
    GHashTable *clients, *ctxs;
    uint32_t next_client, next_ctx, next_pbuffer, next_texture;
    Ctx *current;
    Exec *exec;
    int64_t epoch;
} svc;

const HostGLBackend *hostgl_backend;
HostGLApi gl;
bool hostgl_has_imaging;

uint32_t hostgl_texture_name(void)
{
    return --svc.next_texture;
}

/* ---- Signals between the two threads ----------------------------------- */

static void signal_init(Signal *s)
{
    qemu_sem_init(&s->sem, 0);
}

static void signal_send(Signal *s)
{
    qatomic_store_release(&s->sent, s->sent + 1);
    qemu_sem_post(&s->sem);
}

/* False if @until, a time in ns or -1, came first */
static bool signal_wait(Signal *s, int64_t until)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    int64_t spin = now + SPIN_NS;

    while (qatomic_load_acquire(&s->sent) == s->taken) {
        now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (until >= 0 && now >= until) {
            return false;
        }
        if (now < spin) {
            cpu_relax();
        } else if (until < 0) {
            break;
        } else {
            int ms = DIV_ROUND_UP(until - now, SCALE_MS);

            if (qemu_sem_timedwait(&s->sem, ms) == 0) {
                s->taken++;
                return true;
            }
        }
    }
    qemu_sem_wait(&s->sem);
    s->taken++;
    return true;
}

/* ---- A call's memory --------------------------------------------------- */

static void read_clear(void *opaque)
{
    HostGLRead *r = opaque;

    g_free(r->data);
}

static void write_clear(void *opaque)
{
    HostGLWrite *w = opaque;

    g_free(w->data);
}

void hostgl_call_init(HostGLCall *call, const uint64_t args[8])
{
    memset(call, 0, sizeof(*call));
    memcpy(call->args, args, sizeof(call->args));
}

void hostgl_call_free(HostGLCall *call)
{
    g_clear_pointer(&call->reads, g_array_unref);
    g_clear_pointer(&call->writes, g_array_unref);
    g_clear_pointer(&call->batch, g_free);
}

/* The next read of the call: one that it did before, or a new one */
static HostGLRead *call_next_read(HostGLCall *call, uint64_t addr, size_t len)
{
    HostGLRead *r, fresh = { .addr = addr, .len = len };

    if (!call->reads) {
        call->reads = g_array_new(false, false, sizeof(HostGLRead));
        g_array_set_clear_func(call->reads, read_clear);
    }
    if (call->next_read < call->reads->len) {
        r = &g_array_index(call->reads, HostGLRead, call->next_read);
        if (r->addr == addr && r->len == len) {
            return r;
        }
        g_array_set_size(call->reads, call->next_read);
    }
    fresh.data = g_malloc(len + PIXEL_PAD);
    memset(fresh.data + len, 0, PIXEL_PAD);
    g_array_append_val(call->reads, fresh);
    return &g_array_index(call->reads, HostGLRead, call->next_read);
}

static uint8_t *call_read_done(HostGLCall *call, HostGLRead *r)
{
    if (r->done < r->len) {
        call->fault = r->addr + r->done;
        call->fault_write = false;
        return NULL;
    }
    call->next_read++;
    return r->data;
}

/* In the CPU's thread, which is the only one that can reach the memory */
static void read_guest(HostGLRead *r, const HostGLMem *mem)
{
    while (r->done < r->len) {
        size_t n = mem->read(mem->opaque, r->addr + r->done,
                             r->data + r->done, r->len - r->done);

        if (!n) {
            break;
        }
        r->done += n;
    }
}

static uint8_t *cpu_read(HostGLCall *call, const HostGLMem *mem,
                         uint64_t addr, size_t len)
{
    HostGLRead *r = call_next_read(call, addr, len);

    read_guest(r, mem);
    return call_read_done(call, r);
}

/* In our thread: the CPU's does it, and waits for us again */
const uint8_t *hostgl_read(HostGLCall *call, uint64_t addr, size_t len)
{
    HostGLRead *r;

    if (!call) {
        warn_report_once("hostgl: a program did not wait for a buffer that "
                         "needs its memory");
        return NULL;
    }
    r = call_next_read(call, addr, len);
    if (r->done < r->len) {
        svc.want = r;
        signal_send(&svc.answer);
        signal_wait(&svc.have_read, -1);
    }
    return call_read_done(call, r);
}

/* The last read is now the caller's */
static uint8_t *call_steal_read(HostGLCall *call)
{
    HostGLRead *r = &g_array_index(call->reads, HostGLRead,
                                   call->next_read - 1);

    return g_steal_pointer(&r->data);
}

void hostgl_command_done(HostGLCall *call)
{
    if (call->reads && call->reads->len) {
        g_array_set_size(call->reads, 0);
    }
    call->next_read = 0;
}

/*
 * Writes that overlap are done in their order: the CPU's thread takes them
 * one by one, and a page that is missing stops it at that write.
 */
void hostgl_write(HostGLCall *call, uint64_t addr, uint8_t *data, size_t len)
{
    HostGLWrite w = { .addr = addr, .data = data, .len = len };

    if (!call) {
        g_free(data);
        return;
    }
    if (!call->writes) {
        call->writes = g_array_new(false, false, sizeof(HostGLWrite));
        g_array_set_clear_func(call->writes, write_clear);
    }
    g_array_append_val(call->writes, w);
}

static bool write_guest(HostGLCall *call, const HostGLMem *mem)
{
    for (; call->writes && call->next_write < call->writes->len;
         call->next_write++) {
        HostGLWrite *w = &g_array_index(call->writes, HostGLWrite,
                                        call->next_write);

        while (w->done < w->len) {
            size_t n = mem->write(mem->opaque, w->addr + w->done,
                                  w->data + w->done, w->len - w->done);

            if (!n) {
                call->fault = w->addr + w->done;
                call->fault_write = true;
                return false;
            }
            w->done += n;
        }
    }
    return true;
}

/* ---- Contexts ---------------------------------------------------------- */

static Client *client_get(uint32_t id)
{
    return g_hash_table_lookup(svc.clients, GUINT_TO_POINTER(id));
}

static Ctx *ctx_get(uint32_t id, uint32_t owner)
{
    Ctx *ctx = g_hash_table_lookup(svc.ctxs, GUINT_TO_POINTER(id));

    return ctx && ctx->owner == owner ? ctx : NULL;
}

/* False: it can't be, and none is current */
static bool ctx_make_current(Ctx *ctx)
{
    if (svc.current == ctx) {
        return true;
    }
    svc.current = NULL;
    if (!hostgl_backend->make_current(ctx ? ctx->handle : NULL)) {
        return false;
    }
    svc.current = ctx;
    return true;
}

/* The client's drawables, bound again after something else was */
static void client_rebind(Client *c)
{
    Ctx *ctx = c->current;

    if (ctx && svc.current == ctx) {
        draw_bind(draw_get(ctx->group->draws, c->draw),
                  draw_get(ctx->group->draws, c->read), ctx->cs.fronts,
                  ctx->cs.draw_buffer, ctx->cs.read_buffer);
    }
}

/* We may last have worked for another program */
static void client_select(Client *c)
{
    if (c->current && svc.current != c->current) {
        ctx_make_current(c->current);
        client_rebind(c);
    }
}

/* The host's functions: once, with the first context current */
static bool load_api(void)
{
    static const char imaging[] = "GL_ARB_imaging";
    const char *ext;

#define X(ret, name, args)                                                  \
    gl.name = hostgl_backend->lookup("gl" #name);                           \
    if (!gl.name) {                                                         \
        warn_report("hostgl: the host's OpenGL has no gl" #name);           \
        return false;                                                       \
    }
    HOSTGL_API(X)
#undef X
    ext = gl.GetString(GL_EXTENSIONS);
    hostgl_has_imaging = ext && strstr(ext, imaging);
    trace_hostgl_host(hostgl_backend->name, gl.GetString(GL_VENDOR),
                      gl.GetString(GL_RENDERER), gl.GetString(GL_VERSION));
    return true;
}

static uint32_t next_id(uint32_t *next)
{
    /*
     * Bit 31 stays clear: the guest would see such a number sign-extended in
     * one place and not in another.
     */
    *next = *next >= INT32_MAX ? 1 : *next + 1;
    return *next;
}

static Ctx *ctx_new(Client *c, uint32_t share_id)
{
    Ctx *share = ctx_get(share_id, c->id);
    void *handle;
    Ctx *ctx;

    if (svc.broken) {
        return NULL;
    }
    handle = hostgl_backend->create_context(share ? share->handle : NULL);
    if (!handle) {
        return NULL;
    }
    if (!svc.usable) {
        svc.usable = hostgl_backend->make_current(handle) && load_api();
        svc.current = NULL;
        if (!svc.usable) {
            svc.broken = true;
            hostgl_backend->make_current(NULL);
            hostgl_backend->destroy_context(handle);
            return NULL;
        }
    }
    ctx = g_new0(Ctx, 1);
    ctx->id = next_id(&svc.next_ctx);
    ctx->owner = c->id;
    ctx->handle = handle;
    if (share) {
        ctx->group = share->group;
    } else {
        ctx->group = g_new0(Group, 1);
        ctx->group->owner = c->id;
        ctx->group->draws = g_hash_table_new(NULL, NULL);
    }
    ctx->group->members++;
    client_side_init(&ctx->cs, c->fronts);
    g_hash_table_insert(svc.ctxs, GUINT_TO_POINTER(ctx->id), ctx);
    return ctx;
}

static void ctx_destroy(Ctx *ctx)
{
    Client *c = client_get(ctx->owner);
    Group *g = ctx->group;

    if (c && c->current == ctx) {
        c->current = NULL;
    }
    ctx_make_current(NULL);
    client_side_free(&ctx->cs);
    hostgl_backend->destroy_context(ctx->handle);
    if (--g->members == 0) {
        /* the OpenGL objects are gone with the last context */
        GHashTableIter it;
        void *d;

        g_hash_table_iter_init(&it, g->draws);
        while (g_hash_table_iter_next(&it, NULL, &d)) {
            draw_forget(d);
        }
        g_hash_table_destroy(g->draws);
        g_free(g);
    }
    g_hash_table_remove(svc.ctxs, GUINT_TO_POINTER(ctx->id));
    g_free(ctx);
}

static void client_drop(Client *c)
{
    g_autoptr(GList) ctxs = g_hash_table_get_values(svc.ctxs);
    GList *l;

    for (l = ctxs; l; l = l->next) {
        Ctx *ctx = l->data;

        if (ctx->owner == c->id) {
            ctx_destroy(ctx);
        }
    }
    trace_hostgl_goodbye(c->id);
    g_hash_table_remove(svc.clients, GUINT_TO_POINTER(c->id));
}

static void drop_all(void)
{
    g_autoptr(GList) clients = g_hash_table_get_values(svc.clients);
    GList *l;

    for (l = clients; l; l = l->next) {
        client_drop(l->data);
    }
}

static void client_drawable_gone(Client *c, uint32_t id)
{
    GHashTableIter it;
    void *p;

    g_hash_table_iter_init(&it, svc.ctxs);
    while (g_hash_table_iter_next(&it, NULL, &p)) {
        Ctx *ctx = p;
        Draw *d;

        if (ctx->owner != c->id) {
            continue;
        }
        d = draw_get(ctx->group->draws, id);
        if ((d || ctx->cs.accum.buffers) && ctx_make_current(ctx)) {
            accum_drop(&ctx->cs.accum, id);
            if (d) {
                g_hash_table_remove(ctx->group->draws, GUINT_TO_POINTER(id));
                draw_free(d);
            }
        }
    }
    if (c->current) {
        ctx_make_current(c->current);
        client_rebind(c);
    }
}

/* ---- The operations, in our thread -------------------------------------- */

/* Answers the call that the CPU's thread waits for: @call is then its own */
static void answer(HostGLCall *call, HostGLAnswer a, uint64_t v0, uint64_t v1)
{
    call->answer = a;
    call->v0 = v0;
    call->v1 = v1;
    svc.want = NULL;
    signal_send(&svc.answer);
}

static void answer_string(HostGLCall *call, uint64_t addr, uint64_t size,
                          const char *s)
{
    size_t n = MIN(strlen(s), size - 1);
    uint8_t *data = g_malloc(n + 1);

    memcpy(data, s, n);
    data[n] = 0;
    hostgl_write(call, addr, data, n + 1);
    answer(call, HOSTGL_OK, 0, 0);
}

/* @n numbers of 8 bytes from args[1], or false when that is answered */
static bool get_slots(HostGLCall *call, uint64_t *slots, int n)
{
    const uint8_t *p = hostgl_read(call, call->args[1], n * 8);
    int i;

    if (!p) {
        answer(call, HOSTGL_NEED_PAGE, 0, 0);
        return false;
    }
    for (i = 0; i < n; i++) {
        slots[i] = ldq_be_p(p + i * 8);
    }
    return true;
}

static bool client_run(Client *c, HostGLCall *call, const uint8_t *buf,
                       size_t len, size_t *at, uint64_t *last)
{
    Exec *x = svc.exec;

    if (!c->current || svc.current != c->current) {
        return true;
    }
    x->call = call;
    x->cs = &c->current->cs;
    x->draws = c->current->group->draws;
    x->current_draw = c->draw;
    x->current_read = c->read;
    return exec_run(x, buf, len, at, last);
}

static void op_batch(Client *c, HostGLCall *call)
{
    if (call->stage == STAGE_START) {
        uint64_t s[2];

        if (!get_slots(call, s, 2)) {
            return;
        }
        if (s[1] > MAX_BATCH || s[1] % 8) {
            answer(call, HOSTGL_ERROR, EFAULT, 0);
            return;
        }
        if (!s[1] || !c->current) {
            answer(call, HOSTGL_OK, 0, 0);
            return;
        }
        if (!hostgl_read(call, s[0], s[1])) {
            answer(call, HOSTGL_NEED_PAGE, 0, 0);
            return;
        }
        call->batch = call_steal_read(call);
        call->batch_len = s[1];
        call->stage = STAGE_BATCH;
        hostgl_command_done(call);
    }
    if (!client_run(c, call, call->batch, call->batch_len, &call->batch_at,
                    &call->last)) {
        answer(call, HOSTGL_NEED_PAGE, 0, 0);
        return;
    }
    answer(call, HOSTGL_OK, call->last, 0);
}

/*
 * A frame for the screen.  If the window can't be drawn over from here (no
 * place on the screen, or something lies on it), the program gets the frame
 * and shows it through X.  @call is NULL for a flush.
 */
static void swap(Client *c, HostGLCall *call, const uint64_t s[SWAP_SLOTS])
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME), wait = 0;
    Ctx *ctx = c->current;
    Draw *d = ctx ? draw_get(ctx->group->draws, c->draw) : NULL;
    Frame f = {
        .w = CLAMP((int32_t)s[1], 0, MAX_DIM),
        .h = CLAMP((int32_t)s[2], 0, MAX_DIM),
        .abgr = s[3],
        .x = (int32_t)s[4],
        .y = (int32_t)s[5],
        .placed = (s[6] & PLACE_ON_SCREEN) && !(s[6] & PLACE_INDEX),
        .front = s[6] & PLACE_FRONT,
        .keep_front = c->fronts,
    };
    bool flush = s[6] & (PLACE_FRONT | PLACE_FLUSH);
    bool drawn;

    if (!d || svc.current != ctx) {
        if (call) {
            answer(call, HOSTGL_ERROR, EINVAL, 0);
        }
        return;
    }
    /*
     * A swap waits for the monitor, and with GLX_SGI_swap_control for some
     * frames more: programs count on it for their speed.  This one is due
     * that long after the window's last one, and the program is told how
     * long to sleep.  It sleeps in ticks of 10 ms, so a swap may come late:
     * then the next one is still due on time.
     */
    if (!flush && c->swap_interval) {
        int64_t frames = MIN(FRAME_NS * c->swap_interval, MAX_WAIT_NS);

        d->due += frames;
        if (now - d->due > FRAME_NS || d->due - now > 2 * frames) {
            d->due = now;
        }
        wait = MAX(d->due - now, 0);
    }

    drawn = draw_flip(d, &f);
    if (call && (!drawn || (f.placed && d->presents))) {
        /* the CPU goes on while we wait for the host's GPU */
        answer(call, HOSTGL_OK, 1, wait);
        call = NULL;
    }
    if (drawn && !draw_present(d, &f) && call) {
        size_t len;
        uint8_t *frame = draw_hand_back(d, &f, &len);

        if (!s[0]) {
            g_free(frame);
            answer(call, HOSTGL_ERROR, EFAULT, 0);
        } else {
            hostgl_write(call, s[0], frame, len);
            answer(call, HOSTGL_OK, 0, wait);
        }
    } else if (call) {
        answer(call, HOSTGL_OK, 1, wait);
    }
    trace_hostgl_swap(c->id, d->id, f.w, f.h, f.x, f.y, s[6], d->presents,
                      (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - now) / 1000);

    /*
     * The window has another size now, and so has the next frame.  After a
     * flush the program still wants what it has drawn.
     */
    if (!f.front && (f.w != d->w || f.h != d->h) && f.w && f.h) {
        draw_ensure(ctx->group->draws, d->id, f.w, f.h, d->samples);
    }
    client_rebind(c);
}

static void show_flush(Client *c)
{
    c->flush_shown = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    c->flush_waits = false;
    client_select(c);
    swap(c, NULL, c->flush);
}

/*
 * SGI's IRIS GL library flushes after each thing that it draws into the front
 * buffer, thousands of times each second.  The screen shows 60 of them.
 */
static void flush_later(Client *c, const uint64_t s[SWAP_SLOTS])
{
    memcpy(c->flush, s, sizeof(c->flush));
    if (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) >= c->flush_shown + FRAME_NS) {
        show_flush(c);
    } else {
        c->flush_waits = true;
    }
}

/* Show the flushes that are due; the time of the next one, or -1 */
static int64_t show_due(void)
{
    int64_t now = 0, next = -1;
    GHashTableIter it;
    void *p;

    g_hash_table_iter_init(&it, svc.clients);
    while (g_hash_table_iter_next(&it, NULL, &p)) {
        Client *c = p;
        int64_t due = c->flush_shown + FRAME_NS;

        if (!c->flush_waits) {
            continue;
        }
        now = now ? now : qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (due <= now) {
            show_flush(c);
        } else {
            next = next < 0 ? due : MIN(next, due);
        }
    }
    return next;
}

static void op_make_current(Client *c, HostGLCall *call)
{
    GHashTable *draws;
    uint32_t draw, read;
    uint64_t s[5];
    Draw *d;
    Ctx *ctx;
    int w, h;

    if (!get_slots(call, s, 5)) {
        return;
    }
    ctx = ctx_get(s[0], c->id);
    draw = s[1];
    read = (uint32_t)s[2] ? s[2] : draw;
    w = CLAMP((int32_t)s[3], 1, MAX_DIM);
    h = CLAMP((int32_t)s[4], 1, MAX_DIM);
    if (!ctx || !ctx_make_current(ctx)) {
        answer(call, HOSTGL_ERROR, EINVAL, 0);
        return;
    }
    draws = ctx->group->draws;
    d = draw_get(draws, draw);
    /* a pbuffer keeps its size and what is in it */
    if (!d || !(draw & PBUFFER_ID)) {
        d = draw_ensure(draws, draw, w, h, d ? d->samples : 0);
    }
    if (!draw_get(draws, read)) {
        draw_ensure(draws, read, w, h, 0);
    }
    c->current = ctx;
    c->draw = draw;
    c->read = read;
    client_rebind(c);
    if (d->samples > 1) {
        gl.Enable(GL_MULTISAMPLE);
    } else {
        gl.Disable(GL_MULTISAMPLE);
    }
    if (!ctx->viewport_set) {
        ctx->viewport_set = true;
        gl.Viewport(0, 0, w, h);
    }
    trace_hostgl_make_current(c->id, ctx->id, draw, read, w, h);
    answer(call, HOSTGL_OK, 0, 0);
}

static void op_pbuffer(Client *c, HostGLCall *call)
{
    uint64_t s[3];
    int w, h, samples;
    uint32_t id;

    if (!get_slots(call, s, 3)) {
        return;
    }
    w = s[0];
    h = s[1];
    samples = CLAMP((int32_t)s[2], 0, 16);
    if (!c->current || w < 1 || w > MAX_DIM || h < 1 || h > MAX_DIM ||
        svc.next_pbuffer >= PBUFFER_ID - 2) {
        answer(call, HOSTGL_ERROR, EINVAL, 0);
        return;
    }
    id = PBUFFER_ID | ++svc.next_pbuffer;
    draw_ensure(c->current->group->draws, id, w, h, samples);
    client_rebind(c);
    answer(call, HOSTGL_OK, id, 0);
}

static void op_video_sync(HostGLCall *call)
{
    int64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - svc.epoch;
    int64_t now = elapsed / FRAME_NS;
    uint64_t s[3];
    uint32_t div;

    if (!get_slots(call, s, 3)) {
        return;
    }
    div = s[1];
    if (s[0] && div) {
        /* the next retrace that the program asks for, and when it comes */
        int64_t want = (now / div + 1) * div + (uint32_t)s[2] % div;
        int64_t wait = MIN(want * FRAME_NS - elapsed, MAX_WAIT_NS);

        answer(call, HOSTGL_OK, (uint32_t)want & INT32_MAX, MAX(wait, 0));
        return;
    }
    answer(call, HOSTGL_OK, now & INT32_MAX, 0);
}

/*
 * What a program is told is ours to say: it must not see extensions that the
 * guest's library has no functions for, or take us for a board of SGI's.
 */
static const char extensions[] =
    "GL_ARB_multitexture GL_EXT_abgr GL_EXT_blend_color GL_EXT_blend_logic_op "
    "GL_EXT_blend_minmax GL_EXT_blend_subtract GL_EXT_copy_texture "
    "GL_EXT_packed_pixels GL_EXT_polygon_offset GL_EXT_subtexture "
    "GL_EXT_texture GL_EXT_texture3D GL_EXT_texture_object "
    "GL_EXT_vertex_array GL_SGIS_generate_mipmap GL_SGIS_multisample "
    "GL_SGIS_multitexture GL_SGIS_point_parameters "
    "GL_SGIS_texture_border_clamp GL_SGIS_texture_edge_clamp "
    "GL_SGIS_texture_lod GL_SGIX_flush_raster GL_SGIX_texture_multi_buffer";
static const char imaging_extensions[] =
    " GL_EXT_convolution GL_EXT_histogram GL_SGI_color_matrix "
    "GL_SGI_color_table";
static const char glx_extensions[] =
    "GLX_EXT_visual_info GLX_EXT_visual_rating GLX_SGIS_multisample "
    "GLX_SGIX_fbconfig GLX_SGIX_pbuffer GLX_SGIX_swap_group "
    "GLX_SGI_make_current_read GLX_SGI_swap_control GLX_SGI_video_sync";

static void op_string(Client *c, HostGLCall *call)
{
    bool glx = call->args[0] == OP_GLX_STRING;
    g_autofree char *all = NULL;
    const char *str = NULL;
    uint64_t s[3];

    if (!get_slots(call, s, 3)) {
        return;
    }
    if (glx) {
        str = s[0] == 0 ? glx_extensions : s[0] == 1 ? "SGI" : "1.2";
    } else if (c->current) {
        switch (s[0]) {
        case GL_VENDOR:
            str = "LEMU";
            break;
        case GL_RENDERER:
            str = "LEMU host OpenGL";
            break;
        case GL_VERSION:
            str = "1.1 LEMU";
            break;
        case GL_EXTENSIONS:
            str = all = g_strconcat(extensions, hostgl_has_imaging ?
                                    imaging_extensions : "", NULL);
            break;
        }
    }
    if (!str || !s[1] || !s[2]) {
        answer(call, HOSTGL_ERROR, EINVAL, 0);
        return;
    }
    answer_string(call, s[1], s[2], str);
}

static void op_hello(HostGLCall *call)
{
    Client *c;

    if (call->args[1] != PROTOCOL) {
        warn_report_once("hostgl: the guest's OpenGL library speaks protocol "
                         "%" PRId64 ", this is %d", call->args[1], PROTOCOL);
        answer(call, HOSTGL_OK, 0, PROTOCOL);
        return;
    }
    c = g_new0(Client, 1);
    c->swap_interval = 1;
    c->id = next_id(&svc.next_client);
    g_hash_table_insert(svc.clients, GUINT_TO_POINTER(c->id), c);
    trace_hostgl_hello(c->id);
    answer(call, HOSTGL_OK, c->id, PROTOCOL);
}

static void run_call(HostGLCall *call)
{
    uint64_t op = call->args[0], s[SWAP_SLOTS];
    Client *c;
    Ctx *ctx;

    if (op == OP_HELLO) {
        op_hello(call);
        return;
    }
    c = client_get(call->args[2]);
    if (!c) {
        answer(call, HOSTGL_ERROR, EINVAL, 0);
        return;
    }
    client_select(c);
    if (c->flush_waits && op != OP_BATCH) {
        /* it is of the drawable as it is now */
        show_flush(c);
    }
    switch (op) {
    case OP_BATCH:
        op_batch(c, call);
        break;
    case OP_SWAP:
        if (get_slots(call, s, SWAP_SLOTS)) {
            swap(c, call, s);
        }
        break;
    case OP_CREATE:
        if (get_slots(call, s, 1)) {
            ctx = ctx_new(c, s[0]);
            if (c->current) {
                ctx_make_current(c->current);
                client_rebind(c);
            }
            answer(call, HOSTGL_OK, ctx ? ctx->id : 0, 0);
        }
        break;
    case OP_DESTROY:
        if (get_slots(call, s, 1)) {
            ctx = ctx_get(s[0], c->id);
            if (ctx) {
                ctx_destroy(ctx);
            }
            answer(call, HOSTGL_OK, 0, 0);
        }
        break;
    case OP_MAKECURRENT:
        op_make_current(c, call);
        break;
    case OP_RELEASE:
        c->current = NULL;
        answer(call, HOSTGL_OK, 0, 0);
        break;
    case OP_FINISH:
        if (c->current) {
            gl.Finish();
        }
        answer(call, HOSTGL_OK, 0, 0);
        break;
    case OP_PBUFFER:
        op_pbuffer(c, call);
        break;
    case OP_DRAWABLE_GONE:
        if (get_slots(call, s, 1)) {
            client_drawable_gone(c, s[0]);
            answer(call, HOSTGL_OK, 0, 0);
        }
        break;
    case OP_SWAP_INTERVAL:
        if (get_slots(call, s, 1)) {
            c->swap_interval = MIN((uint32_t)s[0], 600);
            answer(call, HOSTGL_OK, 0, 0);
        }
        break;
    case OP_VIDEO_SYNC:
        op_video_sync(call);
        break;
    case OP_GETSTRING:
    case OP_GLX_STRING:
        op_string(c, call);
        break;
    case OP_FRONT_BUFFERS:
        c->fronts = true;
        answer(call, HOSTGL_OK, 1, 0);
        break;
    case OP_PRESENT_STATS:
        answer(call, HOSTGL_OK, 0, 0);
        break;
    case OP_GOODBYE:
        client_drop(c);
        answer(call, HOSTGL_OK, 0, 0);
        break;
    default:
        answer(call, HOSTGL_ERROR, EINVAL, 0);
        break;
    }
}

static void *service_thread(void *opaque)
{
    int64_t until = -1;

#ifdef CONFIG_DARWIN
    /* the guest's CPU waits for our answers: not on an efficiency core */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (;;) {
        Client *c;
        Work w;

        if (!signal_wait(&svc.work, until)) {
            until = show_due();
            continue;
        }
        w = svc.queue[svc.tail++ % QUEUE_LEN];
        qemu_sem_post(&svc.room);
        switch (w.kind) {
        case WORK_CALL:
            run_call(w.call);
            break;
        case WORK_BATCH:
            c = client_get(w.client);
            if (c) {
                size_t at = 0;
                uint64_t last;

                client_select(c);
                if (!client_run(c, NULL, w.data, w.len, &at, &last)) {
                    /* a command that can't run: the rest is lost */
                    warn_report_once("hostgl: a buffer was cut short");
                }
            }
            g_free(w.data);
            qatomic_store_release(&svc.async_done, svc.async_done + 1);
            break;
        case WORK_FLUSH:
            c = client_get(w.client);
            if (c) {
                client_select(c);
                flush_later(c, w.slots);
            }
            break;
        case WORK_RESET:
            drop_all();
            signal_send(&svc.answer);
            break;
        }
        until = show_due();
    }
    return NULL;
}

/* ---- The CPU's thread --------------------------------------------------- */

static void enqueue(const Work *w)
{
    qemu_sem_wait(&svc.room);
    svc.queue[svc.head++ % QUEUE_LEN] = *w;
    signal_send(&svc.work);
}

static void hostgl_exit(Notifier *n, void *data)
{
    hostgl_reset();
}

static void hostgl_start(void)
{
    static Notifier exit_notifier = { .notify = hostgl_exit };
    QemuThread thread;

    svc.clients = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    svc.ctxs = g_hash_table_new(NULL, NULL);
    svc.async_last = g_hash_table_new(NULL, NULL);
    svc.exec = exec_new();
    svc.epoch = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    qemu_sem_init(&svc.room, QUEUE_LEN);
    signal_init(&svc.work);
    signal_init(&svc.have_read);
    signal_init(&svc.answer);
    svc.started = true;
    qemu_thread_create(&thread, "hostgl", service_thread, NULL,
                       QEMU_THREAD_DETACHED);
    qemu_add_exit_notifier(&exit_notifier);
}

/* A buffer that nobody waits for, or a flush */
static bool send_async(HostGLCall *call, const HostGLMem *mem)
{
    bool batch = call->args[0] == OP_BATCH_ASYNC;
    int i, n = batch ? 2 : SWAP_SLOTS;
    Work w = {
        .kind = batch ? WORK_BATCH : WORK_FLUSH,
        .client = call->args[2],
    };
    const uint8_t *p;

    p = cpu_read(call, mem, call->args[1], n * 8);
    if (!p) {
        return false;
    }
    for (i = 0; i < n; i++) {
        w.slots[i] = ldq_be_p(p + i * 8);
    }
    call->answer = HOSTGL_OK;
    call->v0 = 1;
    if (batch) {
        call->v0 = 0;
        w.len = w.slots[1];
        if (!w.len) {
            return true;
        }
        if (w.len > MAX_BATCH || w.len % 8) {
            call->answer = HOSTGL_ERROR;
            call->v0 = EFAULT;
            return true;
        }
        if (!cpu_read(call, mem, w.slots[0], w.len)) {
            return false;
        }
        w.data = call_steal_read(call);
        svc.async_sent++;
        g_hash_table_insert(svc.async_last, GUINT_TO_POINTER(w.client),
                            GUINT_TO_POINTER(svc.async_sent));
    }
    enqueue(&w);
    return true;
}

/*
 * A call that comes again after a missing page: what it was reading then, as
 * far as it goes now.  Our thread only hears of it when it has all of it.
 */
static bool resume_read(HostGLCall *call, const HostGLMem *mem)
{
    HostGLRead *r;

    if (!call->reads || !call->reads->len) {
        return true;
    }
    r = &g_array_index(call->reads, HostGLRead, call->reads->len - 1);
    read_guest(r, mem);
    call->fault = r->addr + r->done;
    call->fault_write = false;
    return r->done == r->len;
}

/* Does the client have buffers on their way? */
static bool client_is_busy(uint32_t client)
{
    void *last;

    return g_hash_table_lookup_extended(svc.async_last,
                                        GUINT_TO_POINTER(client), NULL,
                                        &last) &&
           (int)(GPOINTER_TO_UINT(last) -
                 qatomic_load_acquire(&svc.async_done)) > 0;
}

HostGLAnswer hostgl_call(HostGLCall *call, const HostGLMem *mem)
{
    uint64_t op = call->args[0];

    if (!svc.started) {
        hostgl_start();
    }
    call->next_read = 0;
    if (call->stage == STAGE_WRITES) {
        /* it has run: only the results are left */
    } else if (!resume_read(call, mem)) {
        return HOSTGL_NEED_PAGE;
    } else if (op == OP_BATCH_ASYNC || op == OP_PRESENT_LATER) {
        if (!send_async(call, mem)) {
            return HOSTGL_NEED_PAGE;
        }
        return call->answer;
    } else {
        Work w = { .kind = WORK_CALL, .call = call };

        if (op != OP_HELLO && client_is_busy(call->args[2])) {
            /* the guest may run something else while it waits */
            return HOSTGL_NOT_YET;
        }
        enqueue(&w);
        for (;;) {
            signal_wait(&svc.answer, -1);
            if (!svc.want) {
                break;
            }
            read_guest(svc.want, mem);
            signal_send(&svc.have_read);
        }
        if (call->answer == HOSTGL_NEED_PAGE) {
            return call->answer;
        }
        if (op == OP_GOODBYE) {
            g_hash_table_remove(svc.async_last,
                                GUINT_TO_POINTER((uint32_t)call->args[2]));
        }
        call->stage = STAGE_WRITES;
    }
    return write_guest(call, mem) ? call->answer : HOSTGL_NEED_PAGE;
}

void hostgl_reset(void)
{
    if (svc.started) {
        Work w = { .kind = WORK_RESET };

        enqueue(&w);
        signal_wait(&svc.answer, -1);
        g_hash_table_remove_all(svc.async_last);
    }
}

bool hostgl_init(void)
{
    if (!hostgl_backend) {
        const HostGLBackend *b = hostgl_native_backend();

        if (!b || !b->init()) {
            return false;
        }
        hostgl_backend = b;
    }
    return true;
}

void hostgl_set_display(HostGLPresent *present, void *opaque)
{
    hostgl_present_opaque = opaque;
    hostgl_present = present;
}
