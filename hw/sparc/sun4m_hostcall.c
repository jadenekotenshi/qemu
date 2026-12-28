/*
 * Calls of user programs that the sun4m machines answer themselves
 *
 * A library in the guest makes software trap 0x4c ("ta 0x4c", TT_HOSTCALL)
 * to reach a service of the host.  %g1 is the service: 3000 is OpenGL
 * (hw/display/hostgl), 3009 a self-test.  %o0 to %o5 are its arguments.
 * The answer is in %o0 and %o1, and %g1 is 0, or 1 for an error, with the
 * errno in %o0.  The guest's kernel never sees these traps.  Without this,
 * Solaris ends a program that makes the trap with SIGILL.
 *
 * The program's memory is reached through its page tables as they stand.
 * If a page is not there, the call says so (ENEEDPAGE), and the library
 * touches the page, which makes the kernel bring it in, and makes the same
 * call again.
 *
 * The same as hw/mips/sgi_hostcall.c, which was ported from IRIS
 * (https://github.com/techomancer/iris), Copyright (c) 2026, Dominik Behr.
 * The licence notice is in hw/display/hostgl/service.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include "cpu.h"
#include "accel/tcg/probe.h"
#include "exec/target_page.h"
#include "exec/tlb-flags.h"
#include "hw/display/hostgl.h"
#include "hw/sparc/sun4m_hostcall.h"
#include "system/reset.h"

#define HOSTCALL_GL         3000
#define HOSTCALL_SELFTEST   3009

/* %o0 of a call that failed: outside the errno values of SunOS and Solaris */
#define ENEEDPAGE           0x3000  /* %o1: the page, bit 0 set for a write */
#define ENOTYET             0x3001

#define SUN4M_PAGE          4096
#define SELFTEST_MAX        (64 * MiB)

enum { SELFTEST_PING, SELFTEST_SUM, SELFTEST_FILL };

/*
 * Calls that have answered ENEEDPAGE and wait for the program to make them
 * again.  A program that was killed never does: the oldest makes room.
 */
#define MAX_PENDING         16

typedef struct Pending {
    bool used;
    uint64_t age;
    uint32_t context;
    HostGLCall call;
} Pending;

static Pending pending[MAX_PENDING];
static uint64_t pending_age;

/* One call at a time: with more than one CPU, each has a thread of its own */
static QemuMutex hostcall_lock;

/*
 * How many bytes from @addr on, inside its page, the program can use, and
 * where they are.  0 if its page tables don't have the page, or not for this
 * access: a user program reaches no page of the kernel this way.
 */
static size_t guest_page(CPUSPARCState *env, uint64_t addr, size_t len,
                         MMUAccessType access, void **host)
{
    size_t n;
    int flags;

    /*
     * The library passes addresses in slots of 64 bits, and a pointer of a
     * 32-bit program above 2 GB, where Solaris has the stack and the shared
     * libraries, comes sign-extended.
     */
    addr = (uint32_t)addr;
    n = MIN(len, SUN4M_PAGE - (addr & (SUN4M_PAGE - 1)));
    *host = NULL;
    flags = probe_access_flags(env, addr, n, access, MMU_USER_IDX, true,
                               host, 0);
    return *host && !(flags & (TLB_INVALID_MASK | TLB_MMIO)) ? n : 0;
}

static size_t guest_read(void *opaque, uint64_t addr, void *buf, size_t len)
{
    void *host;
    size_t n = guest_page(opaque, addr, len, MMU_DATA_LOAD, &host);

    memcpy(buf, host, n);
    return n;
}

static size_t guest_write(void *opaque, uint64_t addr, const void *buf,
                          size_t len)
{
    void *host;
    size_t n = guest_page(opaque, addr, len, MMU_DATA_STORE, &host);

    memcpy(host, buf, n);
    return n;
}

static void set_answer(CPUSPARCState *env, uint64_t v0, uint64_t v1,
                       bool error)
{
    env->regwptr[WREG_O0] = v0;
    env->regwptr[WREG_O1] = v1;
    env->gregs[1] = error;
}

static void need_page(CPUSPARCState *env, uint64_t addr, bool write)
{
    set_answer(env, ENEEDPAGE, (addr & ~(uint64_t)(SUN4M_PAGE - 1)) | write,
               true);
}

/* The context of the program: the MMU's context register */
static uint32_t guest_context(CPUSPARCState *env)
{
    return env->mmuregs[2];
}

/*
 * A self-test that waits for a page goes on from there when it is called
 * again: a large buffer never is in memory all at once.
 */
static struct {
    bool used;
    uint32_t context;
    uint64_t args[8];
    uint64_t done, sum;
} selftest_waits;

static void selftest(CPUSPARCState *env, const uint64_t args[8])
{
    uint32_t context = guest_context(env);
    uint64_t addr = args[1], len = args[2], sum = 0;
    uint8_t buf[SUN4M_PAGE];
    size_t n;
    int i;

    if (args[0] == SELFTEST_PING) {
        for (i = 1; i < 6 && args[i]; i++) {
        }
        set_answer(env, 0x1215, i - 1, false);
        return;
    }
    if (args[0] > SELFTEST_FILL || len > SELFTEST_MAX) {
        set_answer(env, EINVAL, 0, true);
        return;
    }
    if (selftest_waits.used && selftest_waits.context == context &&
        !memcmp(selftest_waits.args, args, sizeof(selftest_waits.args))) {
        addr += selftest_waits.done;
        len -= selftest_waits.done;
        sum = selftest_waits.sum;
    }
    selftest_waits.used = false;
    memset(buf, args[3], sizeof(buf));
    for (; len; len -= n, addr += n) {
        bool write = args[0] == SELFTEST_FILL;

        n = MIN(len, SUN4M_PAGE - (addr & (SUN4M_PAGE - 1)));
        if (write ? !guest_write(env, addr, buf, n) :
                    !guest_read(env, addr, buf, n)) {
            need_page(env, addr, write);
            selftest_waits.used = true;
            selftest_waits.context = context;
            memcpy(selftest_waits.args, args, sizeof(selftest_waits.args));
            selftest_waits.done = addr - args[1];
            selftest_waits.sum = sum;
            return;
        }
        for (i = 0; !write && i < n; i++) {
            sum += buf[i];
        }
    }
    set_answer(env, args[0] == SELFTEST_FILL ? args[2] : sum, 0, false);
}

static Pending *pending_find(uint32_t context, const uint64_t args[8])
{
    int i;

    for (i = 0; i < MAX_PENDING; i++) {
        if (pending[i].used && pending[i].context == context &&
            !memcmp(pending[i].call.args, args, sizeof(pending[i].call.args))) {
            return &pending[i];
        }
    }
    return NULL;
}

static void pending_drop(Pending *p)
{
    hostgl_call_free(&p->call);
    p->used = false;
}

static void pending_add(uint32_t context, const HostGLCall *call)
{
    Pending *p = &pending[0];
    int i;

    for (i = 0; i < MAX_PENDING && p->used; i++) {
        if (!pending[i].used || pending[i].age < p->age) {
            p = &pending[i];
        }
    }
    if (p->used) {
        pending_drop(p);
    }
    p->used = true;
    p->age = ++pending_age;
    p->context = context;
    p->call = *call;
}

static void opengl(CPUSPARCState *env, const uint64_t args[8])
{
    HostGLMem mem = {
        .opaque = env,
        .read = guest_read,
        .write = guest_write,
    };
    uint32_t context = guest_context(env);
    Pending *p = pending_find(context, args);
    HostGLCall fresh, *call = &fresh;
    HostGLAnswer answer;

    if (p) {
        call = &p->call;
    } else {
        hostgl_call_init(call, args);
    }
    answer = hostgl_call(call, &mem);
    switch (answer) {
    case HOSTGL_OK:
    case HOSTGL_ERROR:
        set_answer(env, call->v0, call->v1, answer == HOSTGL_ERROR);
        break;
    case HOSTGL_NOT_YET:
        set_answer(env, ENOTYET, 0, true);
        break;
    case HOSTGL_NEED_PAGE:
        need_page(env, call->fault, call->fault_write);
        if (!p) {
            pending_add(context, call);
        }
        return;
    }
    if (p) {
        pending_drop(p);
    } else {
        hostgl_call_free(call);
    }
}

/* The CPU is at "ta 0x4c" in user mode: is the call for us? */
static bool hostcall(CPUSPARCState *env)
{
    uint32_t number = env->gregs[1];
    uint64_t args[8] = { 0 };
    int i;

    if (number != HOSTCALL_GL && number != HOSTCALL_SELFTEST) {
        return false;
    }
    for (i = 0; i < 6; i++) {
        args[i] = env->regwptr[WREG_O0 + i];
    }
    qemu_mutex_lock(&hostcall_lock);
    if (number == HOSTCALL_GL) {
        opengl(env, args);
    } else {
        selftest(env, args);
    }
    qemu_mutex_unlock(&hostcall_lock);
    return true;
}

static void hostcall_reset(void *opaque)
{
    int i;

    for (i = 0; i < MAX_PENDING; i++) {
        if (pending[i].used) {
            pending_drop(&pending[i]);
        }
    }
    selftest_waits.used = false;
    hostgl_reset();
}

void sun4m_hostcall_init(SPARCCPU *cpu)
{
    static bool registered;

    if (!registered) {
        registered = true;
        qemu_mutex_init(&hostcall_lock);
        qemu_register_reset(hostcall_reset, NULL);
    }
    cpu->hostcall = hostcall;
}
