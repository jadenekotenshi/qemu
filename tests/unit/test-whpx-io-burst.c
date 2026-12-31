/*
 * Compares the interpreter of WHPX's I/O loops with the host's processor
 *
 * Copyright (c) 2026 Jade Nekotenshi
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#ifndef _WIN32
#include <sys/mman.h>
#endif

#include "../../target/i386/whpx/io-burst.c.inc"

/* Memory of the guest: 64 KB for data and stack, then the code. */
#define DATA 0x10000u
#define CODE 0x20000u

static uint8_t *ram;                    /* below 4 GB, at guest_base */
static uint32_t guest_base;
static bool no_write;
static uint32_t port_value, port_seen;

static bool burst_translate(Burst *b, uint32_t linear, bool write,
                            uint64_t *gpa)
{
    *gpa = linear - guest_base;
    return *gpa < CODE + 4096 && !(write && no_write);
}

static bool burst_fetch_page(Burst *b, uint32_t linear)
{
    memcpy(b->code, ram + (linear - guest_base), 4096);
    b->code_page = linear;
    b->code_valid = true;
    return true;
}

static uint32_t burst_load(Burst *b, uint64_t gpa, int size)
{
    uint32_t v = 0;
    memcpy(&v, ram + gpa, size);
    return v;
}

static void burst_store(Burst *b, uint64_t gpa, uint32_t v, int size)
{
    memcpy(ram + gpa, &v, size);
}

static bool burst_port_ok(Burst *b, uint16_t port, int size)
{
    return port != 0x5658;
}

static uint32_t burst_in(Burst *b, uint16_t port, int size)
{
    port_seen = port | size << 16;
    return port_value;
}

static void burst_out(Burst *b, uint16_t port, uint32_t v, int size)
{
    port_seen = port | size << 16;
    port_value = v;
}

static void setup(Burst *b, const uint8_t *code, int len)
{
    memset(b, 0, sizeof(*b));
    for (int i = 0; i < 6; i++) {
        b->seg[i] = (BurstSeg) { 0, 0xffffffff, true, true, true };
    }
    b->eip = guest_base + CODE;
    b->flags = 2;
    b->io_allowed = true;
    memset(ram + CODE, 0xcc, 32);
    memcpy(ram + CODE, code, len);
}

static void test_ports(void)
{
    /* out dx,al; in ax,dx; loop -5 (the 0x66 belongs to in); in al,0x60 */
    static const uint8_t code[] = { 0xee, 0x66, 0xed, 0xe2, 0xfb, 0xe4, 0x60 };
    Burst b;

    setup(&b, code, sizeof(code));
    b.r[0] = 0x12345678;
    b.r[1] = 2;
    b.r[2] = 0xabcd01f0;
    g_assert(burst_step(&b));
    g_assert_cmphex(port_seen, ==, 0x101f0);
    g_assert_cmphex(port_value, ==, 0x78);
    port_value = 0xdeadbeef;
    g_assert(burst_step(&b));
    g_assert_cmphex(port_seen, ==, 0x201f0);
    g_assert_cmphex(b.r[0], ==, 0x1234beef);
    g_assert(burst_step(&b));
    g_assert_cmphex(b.eip, ==, guest_base + CODE);
    g_assert(burst_step(&b) && burst_step(&b) && burst_step(&b));
    g_assert_cmphex(b.eip, ==, guest_base + CODE + 5);
    g_assert_cmpint(b.r[1], ==, 0);
    b.io_allowed = false;
    g_assert(!burst_step(&b));
    b.io_allowed = true;
    g_assert(burst_step(&b));
    g_assert_cmphex(port_seen, ==, 0x10060);
    g_assert(!burst_step(&b));          /* int3 */

    setup(&b, code, sizeof(code));
    b.r[2] = 0x5658;
    port_seen = 0;
    g_assert(!burst_step(&b));
    g_assert_cmphex(b.eip, ==, guest_base + CODE);
    g_assert_cmphex(port_seen, ==, 0);
}

/* What fails leaves everything as it was. */
static void test_refuses(void)
{
    static const uint8_t code[][8] = {
        { 0x01, 0x03 },                 /* add [ebx],eax */
        { 0x53 },                       /* push ebx */
        { 0xe8, 0x10 },                 /* call */
        { 0xff, 0x03 },                 /* inc dword [ebx] */
        { 0x87, 0x03 },                 /* xchg [ebx],eax */
        { 0xd3, 0x23 },                 /* shl [ebx],cl */
        { 0xf7, 0x1b },                 /* neg [ebx] */
    };
    Burst b, was;

    for (int i = 0; i < ARRAY_SIZE(code); i++) {
        for (int how = 0; how < 3; how++) {
            uint32_t mem = 0x55aa1234, now;

            setup(&b, code[i], 8);
            g_assert(burst_fetch_page(&b, (guest_base + CODE) & ~0xfffu));
            b.r[3] = b.r[4] = guest_base + DATA + 0x100;
            b.r[1] = 3;
            memcpy(ram + DATA + 0x100, &mem, 4);
            no_write = how == 0;
            if (how == 1) {
                b.r[3] = guest_base + DATA + 0xffe;     /* into the next page */
                b.r[4] = b.r[3] + 4;
            } else if (how == 2) {
                b.seg[2].limit = b.seg[3].limit = 0x80;
            }
            was = b;
            g_assert(!burst_step(&b));
            no_write = false;
            g_assert(!memcmp(b.r, was.r, sizeof(b.r)));
            g_assert(b.eip == was.eip && b.flags == was.flags);
            memcpy(&now, ram + DATA + 0x100, 4);
            g_assert_cmphex(now, ==, mem);
        }
    }
}

/* The VGA BIOS and boot loaders. */
static void test_real_mode(void)
{
    static const uint8_t code[] = {
        0x26, 0x88, 0x07,               /* mov es:[bx],al */
        0x8a, 0x46, 0xfe,               /* mov al,[bp-2], in SS */
        0x57,                           /* push di */
        0x66, 0xc3,                     /* ret, 32 bit */
    };
    uint32_t v = 0x1234;
    Burst b;

    setup(&b, code, sizeof(code));
    b.eip = 0;
    for (int i = 0; i < 6; i++) {
        b.seg[i] = (BurstSeg) { guest_base + DATA + i * 0x100, 0xffff,
                                true, true, false };
    }
    b.seg[1].base = guest_base + CODE;
    b.r[0] = 0x5a;
    b.r[3] = 0xffff0010;
    b.r[4] = 0x777700f2;
    b.r[5] = 0xffff0012;
    b.r[7] = 0xaaaa0005;
    ram[DATA + 0x210] = 0x77;
    memcpy(ram + DATA + 0x2f2, &v, 4);
    g_assert(burst_step(&b));
    g_assert_cmphex(ram[DATA + 0x10], ==, 0x5a);
    g_assert(burst_step(&b));
    g_assert_cmphex(b.r[0], ==, 0x77);
    g_assert(burst_step(&b));
    g_assert_cmphex(b.r[4], ==, 0x777700f0);
    g_assert_cmphex(ram[DATA + 0x2f0] | ram[DATA + 0x2f1] << 8, ==, 5);
    b.r[4] = 0x777700f2;
    g_assert(burst_step(&b));
    g_assert_cmphex(b.eip, ==, 0x1234);
    g_assert_cmphex(b.r[4], ==, 0x777700f6);
}

#if defined(__x86_64__)

typedef struct Native {
    uint64_t r[8];
    uint64_t flags;
} Native;

static uint8_t *native;                 /* the function made for each test */

static uint8_t *emit(uint8_t *p, const char *bytes, int n)
{
    memcpy(p, bytes, n);
    return p + n;
}

/*
 * A function for the host's ABI that loads the registers but the stack
 * pointer from *ctx, does the instruction and stores them. ctx is in r15.
 */
static void run_native(const uint8_t *insn, int len, Native *ctx)
{
    static const uint8_t order[7] = { 0, 1, 2, 3, 5, 6, 7 };
    uint8_t *p = native;

    p = emit(p, "\x53\x55\x56\x57\x41\x57", 6);         /* push rbx.. r15 */
#ifdef _WIN32
    p = emit(p, "\x49\x89\xcf", 3);                     /* mov r15,rcx */
#else
    p = emit(p, "\x49\x89\xff", 3);                     /* mov r15,rdi */
#endif
    p = emit(p, "\x41\xff\x77\x40\x9d", 5);             /* push flags; popf */
    for (int i = 0; i < 7; i++) {
        p = emit(p, "\x49\x8b", 2);
        *p++ = 0x47 | order[i] << 3;
        *p++ = order[i] * 8;
    }
    memcpy(p, insn, len);
    p += len;
    for (int i = 0; i < 7; i++) {
        p = emit(p, "\x49\x89", 2);
        *p++ = 0x47 | order[i] << 3;
        *p++ = order[i] * 8;
    }
    p = emit(p, "\x9c\x41\x8f\x47\x40", 5);             /* pushf; pop flags */
    p = emit(p, "\xfc\x41\x5f\x5f\x5e\x5d\x5b\xc3", 8);
    ((void (*)(Native *))native)(ctx);
}

/* One random instruction, the same in 32 and 64 bit code. */
static int make_insn(uint8_t *c, uint32_t *undefined)
{
    static const uint8_t ops[] = {
        0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x80, 0x81, 0x83,
        0xc0, 0xc1, 0xd0, 0xd1, 0xd2, 0xd3, 0xf6, 0xf7, 0xfe, 0xff, 0xc6,
        0xc7, 0x8d, 0x98, 0xa8, 0xa9, 0xb0, 0xb6, 0xb8, 0xbf, 0x90,
    };
    static const uint8_t unary[] = { 0, 2, 3 };
    static const uint8_t shifts[] = { 0, 1, 4, 5, 6, 7 };
    int n = 0, op, imm = 0, mod, rm, reg = g_test_rand_int_range(0, 8);
    bool wide = g_test_rand_int() & 1, two = false, modrm = true;

    *undefined = 0;
    if (wide) {
        c[n++] = 0x66;
    }
    if (g_test_rand_int() & 1) {
        op = g_test_rand_int_range(0, 8) << 3 | g_test_rand_int_range(0, 6);
        if ((op & 7) >= 4) {
            modrm = false;
            imm = op & 1 ? wide ? 2 : 4 : 1;
        } else if ((op >> 3) == 1 || (op >> 3) == 4 || (op >> 3) == 6) {
            *undefined = BF_A;
        }
        if (op == 0x0c || op == 0x0d || op == 0x24 || op == 0x25 ||
            op == 0x34 || op == 0x35) {
            *undefined = BF_A;
        }
    } else if (g_test_rand_int_range(0, 5) == 0) {
        static const uint8_t x[] = { 0xb6, 0xb7, 0xbe, 0xbf };
        op = x[g_test_rand_int_range(0, 4)];
        two = true;
    } else {
        op = ops[g_test_rand_int_range(0, sizeof(ops))];
        switch (op) {
        case 0x80:
        case 0x83:
        case 0xc6:
        case 0xc0:
        case 0xc1:
            imm = 1;
            break;
        case 0x81:
        case 0xc7:
            imm = wide ? 2 : 4;
            break;
        case 0xa8:
        case 0xb0:
        case 0xb6:
            imm = 1;
            modrm = false;
            break;
        case 0xa9:
        case 0xb8:
        case 0xbf:
            imm = wide ? 2 : 4;
            modrm = false;
            break;
        case 0x90:
        case 0x98:
            modrm = false;
            break;
        case 0xfe:
        case 0xff:
            reg &= 1;
            break;
        }
        if (op == 0xc6 || op == 0xc7) {
            reg = 0;
        } else if (op == 0xf6 || op == 0xf7) {
            reg = unary[g_test_rand_int_range(0, 3)];
            imm = reg ? 0 : op == 0xf6 ? 1 : wide ? 2 : 4;
        } else if (op >= 0xc0 && op <= 0xd3) {
            reg = shifts[g_test_rand_int_range(0, 6)];
        }
        if (op == 0x84 || op == 0x85 || op == 0xa8 || op == 0xa9 ||
            ((op == 0xf6 || op == 0xf7) && reg == 0) ||
            ((op == 0x80 || op == 0x81 || op == 0x83) &&
             (reg == 1 || reg == 4 || reg == 6))) {
            *undefined = BF_A;
        }
    }
    if (two) {
        c[n++] = 0x0f;
    }
    c[n++] = op;
    if (modrm) {
        do {                            /* neither ESP nor an address by RIP */
            mod = op == 0x8d ? g_test_rand_int_range(0, 3)
                             : g_test_rand_int_range(0, 4);
            rm = g_test_rand_int_range(0, 8);
        } while ((mod == 0 && rm == 5) || (mod == 3 && rm == 4));
        if (reg == 4 && !(op >= 0x80 && op <= 0x83) && op < 0xc0) {
            reg = 6;
        }
        if (two && reg == 4) {
            reg = 6;
        }
        c[n++] = mod << 6 | reg << 3 | rm;
        if (mod != 3 && rm == 4) {      /* [ebx+ecx*scale] */
            c[n++] = g_test_rand_int_range(0, 4) << 6 | 1 << 3 | 3;
        }
        if (mod == 1) {
            c[n++] = g_test_rand_int();
        } else if (mod == 2) {
            int32_t d = g_test_rand_int_range(-512, 512);
            memcpy(c + n, &d, 4);
            n += 4;
        }
    }
    for (; imm; imm--) {
        c[n++] = g_test_rand_int();
    }
    return n;
}

static void test_against_host(void)
{
    static uint8_t before[0x4000], after[0x4000];
    uint8_t *area = ram + DATA + 0x4000;
    int tried = g_test_quick() ? 300000 : 20000000, done = 0;

    for (int i = 0; i < tried; i++) {
        uint8_t code[16];
        uint32_t undefined, count = 0;
        Native ctx;
        Burst b;
        int len = make_insn(code, &undefined);
        const uint8_t *o = code + (code[0] == 0x66);

        setup(&b, code, len);
        b.flags = 0x202 | (g_test_rand_int() & BF_ARITH);
        for (int k = 0; k < 8; k++) {
            b.r[k] = g_test_rand_int() & 1 ? g_test_rand_int()
                   : guest_base + DATA + 0x6000 +
                     g_test_rand_int_range(-900, 900);
        }
        if (*o >= 0x80 || *o < 0x40 || *o == 0x0f) {
            bool mem = o[*o == 0x0f ? 2 : 1] < 0xc0;
            if (mem) {
                for (int k = 0; k < 8; k++) {
                    b.r[k] = guest_base + DATA + 0x6000 +
                             g_test_rand_int_range(-900, 900);
                }
                if ((o[*o == 0x0f ? 2 : 1] & 7) == 4) {
                    b.r[1] = g_test_rand_int_range(0, 200);
                }
            }
        }
        for (int k = 0; k < 0x4000; k += 4) {
            uint32_t v = (uint32_t)(i * 2654435761u) ^ (k * 40503u);
            memcpy(area + k, &v, 4);
        }
        memcpy(before, area, sizeof(before));
        for (int k = 0; k < 8; k++) {
            ctx.r[k] = b.r[k];
        }
        ctx.flags = b.flags;
        if (*o == 0xc0 || *o == 0xc1) {
            count = o[len - (int)(o - code) - 1] & 31;
        } else if (*o == 0xd2 || *o == 0xd3) {
            count = b.r[1] & 31;
        } else if (*o == 0xd0 || *o == 0xd1) {
            count = 1;
        }
        if (count) {
            int op = (o[1] >> 3) & 7;
            int bits = !(*o & 1) ? 8 : o != code ? 16 : 32;
            undefined = (op >= 4 ? BF_A : 0) | (count > 1 ? BF_O : 0) |
                        (op >= 4 && count >= bits ? BF_C : 0);
        }
        if (!burst_step(&b)) {
            /* only for what crosses a page */
            g_assert_cmpint(o[*o == 0x0f ? 2 : 1], <, 0xc0);
            g_assert(!memcmp(before, area, sizeof(before)));
            continue;
        }
        done++;
        memcpy(after, area, sizeof(after));
        memcpy(area, before, sizeof(before));
        run_native(code, len, &ctx);
        for (int k = 0; k < 8; k++) {
            if (k != 4 && b.r[k] != (uint32_t)ctx.r[k]) {
                g_test_message("register %d: %x, host %x", k, b.r[k],
                               (uint32_t)ctx.r[k]);
                goto wrong;
            }
        }
        if ((b.flags ^ ctx.flags) & BF_ARITH & ~undefined) {
            g_test_message("flags %x, host %x, undefined %x", b.flags,
                           (uint32_t)ctx.flags, undefined);
            goto wrong;
        }
        if (memcmp(after, area, sizeof(after))) {
            g_test_message("memory");
            goto wrong;
        }
        g_assert_cmphex(b.eip, ==, guest_base + CODE + len);
        continue;
wrong:
        for (int k = 0; k < len; k++) {
            g_test_message("%02x", code[k]);
        }
        g_test_fail();
        return;
    }
    g_test_message("%d of %d instructions compared", done, tried);
    g_assert_cmpint(done, >, tried * 9 / 10);
}

/* Conditions: SETcc of the host for all flags */
static void test_conditions(void)
{
    for (int cc = 0; cc < 16; cc++) {
        for (int f = 0; f < 64; f++) {
            uint8_t set[] = { 0x0f, 0x90 | cc, 0xc0 };
            uint8_t jcc[] = { 0x70 | cc, 0x20 };
            uint32_t flags = 2 | (f & 1 ? BF_C : 0) | (f & 2 ? BF_P : 0) |
                             (f & 4 ? BF_A : 0) | (f & 8 ? BF_Z : 0) |
                             (f & 16 ? BF_S : 0) | (f & 32 ? BF_O : 0);
            Native ctx = { .flags = flags };
            Burst b;

            run_native(set, 3, &ctx);
            setup(&b, jcc, 2);
            b.flags = flags;
            g_assert(burst_step(&b));
            g_assert_cmphex(b.eip, ==, guest_base + CODE + 2 +
                                       (ctx.r[0] & 0xff ? 0x20 : 0));
        }
    }
}
#endif

int main(int argc, char **argv)
{
    size_t size = CODE + 8192;

    g_test_init(&argc, &argv, NULL);
    for (uintptr_t at = 0x20000000; !ram && at < 0x70000000; at += 0x1000000) {
#ifdef _WIN32
        ram = VirtualAlloc((void *)at, size, MEM_RESERVE | MEM_COMMIT,
                           PAGE_EXECUTE_READWRITE);
#else
        void *p = mmap((void *)at, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        ram = p == MAP_FAILED ? NULL : p;
        if ((uintptr_t)p >> 32) {
            /* not needed to be low where nothing is run natively */
            guest_base = 0x20000000;
            break;
        }
#endif
    }
    g_assert(ram);
    if (!guest_base) {
        guest_base = (uintptr_t)ram;
    }
    g_test_add_func("/whpx/io-burst/ports", test_ports);
    g_test_add_func("/whpx/io-burst/refuses", test_refuses);
    g_test_add_func("/whpx/io-burst/real-mode", test_real_mode);
#if defined(__x86_64__)
    if ((uintptr_t)ram == guest_base) {
#ifdef _WIN32
        native = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT,
                              PAGE_EXECUTE_READWRITE);
        g_assert(native);
#else
        native = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        g_assert(native != MAP_FAILED);
#endif
        g_test_add_func("/whpx/io-burst/conditions", test_conditions);
        g_test_add_func("/whpx/io-burst/against-host", test_against_host);
    }
#endif
    return g_test_run();
}
