/*
 * System calls of IRIX programs that the machine answers itself
 *
 * IRIX leaves the numbers 3000 to 3009 free.  A library in the guest makes
 * such a call to reach a service of the host: 3000 is OpenGL (hw/display/
 * hostgl), 3009 a self-test.  The kernel never sees these calls.
 *
 * The program's memory is reached through the TLB as it stands.  If a page
 * is not there, the call says so (ENEEDPAGE), and the library touches the
 * page, which makes IRIX bring it in, and makes the same call again.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr.  The licence notice is in
 * hw/display/hostgl/service.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "cpu.h"
#include "accel/tcg/probe.h"
#include "exec/target_page.h"
#include "exec/tlb-flags.h"
#include "hw/display/hostgl.h"
#include "hw/mips/sgi_hostcall.h"
#include "system/reset.h"

#define HOSTCALL_GL         3000
#define HOSTCALL_SELFTEST   3009
/* IRIX's indirect system call: the number is the first argument */
#define SYS_SYSCALL         1000

/* v0 of a call that failed: outside IRIX's errno values */
#define ENEEDPAGE           0x3000  /* v1: the page, bit 0 set for a write */
#define ENOTYET             0x3001

#define IRIX_PAGE           4096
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
    uint32_t asid;
    HostGLCall call;
} Pending;

static Pending pending[MAX_PENDING];
static uint64_t pending_age;

/*
 * How many bytes from @addr on, inside its page, the program can use, and
 * where they are.  0 if the TLB doesn't have the page.
 */
static size_t guest_page(CPUMIPSState *env, uint64_t addr, size_t len,
                         MMUAccessType access, void **host)
{
    size_t n = MIN(len, IRIX_PAGE - (addr & (IRIX_PAGE - 1)));
    int flags;

    if (addr >= 0x80000000ull) {
        return 0;
    }
    flags = probe_access_flags(env, addr, n, access,
                               mips_env_mmu_index(env), true, host, 0);
    return *host && !(flags & (TLB_INVALID_MASK | TLB_MMIO)) ? n : 0;
}

static size_t guest_read(void *opaque, uint64_t addr, void *buf, size_t len)
{
    void *host = NULL;
    size_t n = guest_page(opaque, addr, len, MMU_DATA_LOAD, &host);

    if (n) {
        memcpy(buf, host, n);
    }
    return n;
}

static size_t guest_write(void *opaque, uint64_t addr, const void *buf,
                          size_t len)
{
    void *host = NULL;
    size_t n = guest_page(opaque, addr, len, MMU_DATA_STORE, &host);

    if (n) {
        memcpy(host, buf, n);
    }
    return n;
}

static void set_answer(CPUMIPSState *env, uint64_t v0, uint64_t v1, bool error)
{
    env->active_tc.gpr[2] = (target_long)v0;
    env->active_tc.gpr[3] = (target_long)v1;
    env->active_tc.gpr[7] = error;
}

static void need_page(CPUMIPSState *env, uint64_t addr, bool write)
{
    set_answer(env, ENEEDPAGE, (addr & ~(uint64_t)(IRIX_PAGE - 1)) | write,
               true);
}

/*
 * A self-test that waits for a page goes on from there when it is called
 * again: a large buffer never is in the TLB all at once.
 */
static struct {
    bool used;
    uint32_t asid;
    uint64_t args[8];
    uint64_t done, sum;
} selftest_waits;

static void selftest(CPUMIPSState *env, const uint64_t args[8])
{
    uint32_t asid = env->CP0_EntryHi & env->CP0_EntryHi_ASID_mask;
    uint64_t addr = args[1], len = args[2], sum = 0;
    uint8_t buf[IRIX_PAGE];
    size_t n;
    int i;

    if (args[0] == SELFTEST_PING) {
        for (i = 1; i < 8 && args[i]; i++) {
        }
        set_answer(env, 0x1215, i - 1, false);
        return;
    }
    if (args[0] > SELFTEST_FILL || len > SELFTEST_MAX) {
        set_answer(env, EINVAL, 0, true);
        return;
    }
    if (selftest_waits.used && selftest_waits.asid == asid &&
        !memcmp(selftest_waits.args, args, sizeof(selftest_waits.args))) {
        addr += selftest_waits.done;
        len -= selftest_waits.done;
        sum = selftest_waits.sum;
    }
    selftest_waits.used = false;
    memset(buf, args[3], sizeof(buf));
    for (; len; len -= n, addr += n) {
        bool write = args[0] == SELFTEST_FILL;

        n = MIN(len, IRIX_PAGE - (addr & (IRIX_PAGE - 1)));
        if (write ? !guest_write(env, addr, buf, n) :
                    !guest_read(env, addr, buf, n)) {
            need_page(env, addr, write);
            selftest_waits.used = true;
            selftest_waits.asid = asid;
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

static Pending *pending_find(uint32_t asid, const uint64_t args[8])
{
    int i;

    for (i = 0; i < MAX_PENDING; i++) {
        if (pending[i].used && pending[i].asid == asid &&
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

static void pending_add(uint32_t asid, const HostGLCall *call)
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
    p->asid = asid;
    p->call = *call;
}

static void opengl(CPUMIPSState *env, const uint64_t args[8])
{
    HostGLMem mem = {
        .opaque = env,
        .read = guest_read,
        .write = guest_write,
    };
    uint32_t asid = env->CP0_EntryHi & env->CP0_EntryHi_ASID_mask;
    Pending *p = pending_find(asid, args);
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
            pending_add(asid, call);
        }
        return;
    }
    if (p) {
        pending_drop(p);
    } else {
        hostgl_call_free(call);
    }
}

/* The CPU is at a syscall instruction in user mode: is the call for us? */
static bool hostcall(CPUMIPSState *env)
{
    target_ulong *gpr = env->active_tc.gpr;
    uint32_t number = gpr[2];
    uint64_t args[8] = { 0 };
    int i, first = 4;

    if (number == SYS_SYSCALL) {
        number = gpr[4];
        first = 5;
    }
    if (number != HOSTCALL_GL && number != HOSTCALL_SELFTEST) {
        return false;
    }
    for (i = 0; first + i < 12; i++) {
        args[i] = gpr[first + i];
    }
    if (number == HOSTCALL_GL) {
        opengl(env, args);
    } else {
        selftest(env, args);
    }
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

void sgi_hostcall_init(MIPSCPU *cpu)
{
    cpu->hostcall = hostcall;
    qemu_register_reset(hostcall_reset, NULL);
}
