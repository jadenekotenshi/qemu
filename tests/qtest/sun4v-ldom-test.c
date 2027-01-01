/*
 * QTest: the sun4v-ldom machine's hypervisor console, MMU and virtual disk
 *
 * Each case boots a small firmware of its own (an ELF file linked where
 * openbios-sun4v is) that calls the hypervisor and stores what it gets
 * back in RAM, where the test reads it.
 *
 * console-no-client: the console on a socket chardev that no client has
 * connected to. cons_putchar and cons_write must take the output and
 * drop it (EOK), as a UART with nothing on the line does: answering
 * EWOULDBLOCK made the firmware retry for ever, so a guest did not boot
 * until a client connected.
 *
 * ctx0-indexes: with the primary context 0 at TL 0, QEMU uses the
 * context 0 softmmu indexes (MMU_KERNEL_CTX0_IDX, and MMU_USER_CTX0_IDX
 * for the as-if-user ASIs). The native MMU must treat them as it treats
 * the other primary indexes: a non-faulting load through the secondary
 * context (ASI_SNF) sees the secondary context's page, and an as-if-user
 * load of a privileged page takes a data access exception (privilege
 * violation, fault type 5).
 *
 * vdisk-*: the firmware makes the hypervisor calls the test puts in its
 * mailbox, so the test is the client of a virtual disk's channel. The disk
 * server answers GET_VTOC by reading the image synchronously, which polls the
 * main loop's bottom halves. Each round has such a request wait for a read
 * in flight, and sends one more message while the read finishes: the
 * server's bottom half for that message then runs inside the GET_VTOC. It
 * must not run that request a second time or free it (vdisk-label-op), not
 * even when it refuses a message and the connection starts over
 * (vdisk-label-op-nack).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

/* The firmware: linked at FW_VADDR, loaded at real address 0 */
#define FW_VADDR        0xffc00000ULL
#define FW_SIZE         0x10000
#define CODE            (0x400 / 4)     /* power-on reset enters at + 0x20 */
#define TBA             0x8000          /* trap table, 0x200 entries x 2 */

/* RAM the firmware writes: real address RAM_BASE + offset */
#define RAM_BASE        0x20000
#define RAM_TRAPLOG     0x000           /* the trap types taken, in order */
#define RAM_RES         0x100           /* the loads' values */
#define RAM_STATUS      0x200           /* the hypervisor calls' %o0 */
#define RAM_DONE        0x300
#define RAM_FA          0x400           /* MMU fault status area */
#define RAM_BUF         0x500           /* cons_write's buffer */
#define RAM_MB          0x600           /* the mailbox */

/*
 * The mailbox: MB_GO starts the calls and is 0 when they are over. A call
 * with function 0 is skipped; one with an address in MB_WAIT is made when the
 * doubleword there no longer is MB_WAITVAL.
 */
#define MB_GO           (RAM_MB + 0x00)
#define MB_CALLS        2
#define MB_CALL(k)      (RAM_MB + 0x80 + 0x80 * (k))
#define MB_FN           0x00
#define MB_WAIT         0x08
#define MB_WAITVAL      0x10
#define MB_ARG          0x20            /* four */
#define MB_RES          0x40            /* two */

/* Pages of the MMU case, each holding its value at its start */
#define PAGE_P          0x100000        /* privileged, context 0 */
#define PAGE_C0         0x200000        /* VA_S in context 0 */
#define PAGE_C5         0x300000        /* VA_S in context 5 */
#define VALUE_P         0x111
#define VALUE_C0        0x222
#define VALUE_C5        0x555
#define VA_P            0x40000000
#define VA_S            0x50000000
#define MARKER          0x7ff           /* left in place by a load that traps */

/* Registers */
#define G0  0
#define G1  1
#define G2  2
#define G3  3
#define G4  4
#define G5  5
#define O0  8
#define O1  9
#define O2  10
#define O3  11
#define O5  13
#define L0  16
#define L1  17
#define L2  18
#define L6  22
#define L7  23

/* ASIs */
#define ASI_AIUP        0x10
#define ASI_REAL        0x14
#define ASI_MMU         0x21
#define ASI_S           0x81
#define ASI_SNF         0x83

/* Hypervisor calls */
#define FAST_TRAP       0x80
#define MMU_MAP_ADDR    0x83
#define CORE_TRAP       0xff
#define API_SET_VERSION 0x00
#define MMU_MAP_PERM    0x25
#define MMU_FA_CONF     0x26
#define MMU_ENABLE      0x27
#define CONS_PUTCHAR    0x61
#define CONS_WRITE      0x63
#define LDC_TX_QCONF    0xe0
#define LDC_TX_SET_QTAIL 0xe3
#define LDC_RX_QCONF    0xe4
#define LDC_RX_GET_STATE 0xe6
#define LDC_RX_SET_QHEAD 0xe7
#define LDC_SET_MAP_TABLE 0xea
#define GRP_LDC         0x101
#define MAP_D           1
#define MAP_ID          3

#define HV_EOK          0
#define TT_DFAULT       0x30
#define FT_PRIVILEGE    5
#define FA_DATA         0x40

/* TTE bits: CP, CV, P, X, W; size 0 = 8 KB, 3 = 4 MB */
#define TTE_CODE        0x7c3
#define TTE_PRIV_W      0x740
#define TTE_W           0x640

#define NOP             0x01000000
#define DONE            0x81f00000
#define BA_SELF         0x10800000

typedef enum FwKind {
    FW_CONSOLE,
    FW_MMU,
    FW_MAILBOX,
} FwKind;

static uint32_t sethi(uint32_t v, int rd)
{
    return (rd << 25) | (4 << 22) | (v >> 10);
}

static uint32_t arith_imm(int op3, int rs1, int imm, int rd)
{
    return (2u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (1 << 13) |
           (imm & 0x1fff);
}

#define or_imm(rs1, imm, rd)    arith_imm(0x02, rs1, imm, rd)
#define add_imm(rs1, imm, rd)   arith_imm(0x00, rs1, imm, rd)
#define mov_imm(imm, rd)        or_imm(G0, imm, rd)

static uint32_t or_reg(int rs1, int rs2, int rd)
{
    return (2u << 30) | (rd << 25) | (0x02 << 19) | (rs1 << 14) | rs2;
}

static uint32_t sllx(int rs1, int cnt, int rd)
{
    return (2u << 30) | (rd << 25) | (0x25 << 19) | (rs1 << 14) | (1 << 13) |
           (1 << 12) | cnt;
}

static uint32_t sub_reg(int rs1, int rs2, int rd)
{
    return (2u << 30) | (rd << 25) | (0x04 << 19) | (rs1 << 14) | rs2;
}

/* brz rs1, . + 4 * disp */
static uint32_t brz(int rs1, int disp)
{
    return (1 << 25) | (3 << 22) | (((disp >> 14) & 3) << 20) | (1 << 19) |
           (rs1 << 14) | (disp & 0x3fff);
}

/* ba . + 4 * disp */
static uint32_t ba(int disp)
{
    return (8 << 25) | (2 << 22) | (disp & 0x3fffff);
}

/* wrpr rs1, 0, %pr */
static uint32_t wrpr(int rs1, int pr)
{
    return (2u << 30) | (pr << 25) | (0x32 << 19) | (rs1 << 14) | (1 << 13);
}

#define PR_TT           3
#define PR_TBA          5
#define PR_TL           7

static uint32_t rdpr(int pr, int rd)
{
    return (2u << 30) | (rd << 25) | (0x2a << 19) | (pr << 14);
}

/* ld/st with an ASI, [rs1 + %g0] */
static uint32_t mem_asi(int op3, int rd, int rs1, int asi)
{
    return (3u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (asi << 5);
}

#define ldxa(rs1, asi, rd)      mem_asi(0x1b, rd, rs1, asi)
#define stxa(rd, rs1, asi)      mem_asi(0x1e, rd, rs1, asi)

/* ldx [rs1], rd */
static uint32_t ldx(int rs1, int rd)
{
    return (3u << 30) | (rd << 25) | (0x0b << 19) | (rs1 << 14) | (1 << 13);
}

/* ta imm (the 8-bit trap number of a privileged sun4v guest) */
static uint32_t ta(int imm)
{
    return (2u << 30) | (8 << 25) | (0x3a << 19) | (1 << 13) | imm;
}

typedef struct Prog {
    uint32_t *w;
    int n;
} Prog;

static void emit(Prog *p, uint32_t insn)
{
    g_assert_cmpint(p->n, <, TBA / 4);
    p->w[p->n++] = insn;
}

/* store reg at RAM_BASE + off, a real address (%l1 holds RAM_BASE) */
static void store_ram(Prog *p, int reg, int off)
{
    emit(p, add_imm(L1, off, G5));
    emit(p, stxa(reg, G5, ASI_REAL));
}

/* load reg from RAM_BASE + off */
static void load_ram(Prog *p, int off, int reg)
{
    emit(p, add_imm(L1, off, G5));
    emit(p, ldxa(G5, ASI_REAL, reg));
}

/* rd = 1 << 63 | page | bits */
static void tte(Prog *p, uint32_t page, int bits, int rd)
{
    emit(p, mov_imm(1, G1));
    emit(p, sllx(G1, 63, G1));
    if (page) {
        emit(p, sethi(page, G2));
        emit(p, or_reg(G1, G2, G1));
    }
    emit(p, or_imm(G1, bits, rd));
}

/* fast trap function fn; its status goes to RAM_STATUS slot k */
static void fast_trap(Prog *p, int fn, int k)
{
    emit(p, mov_imm(fn, O5));
    emit(p, ta(FAST_TRAP));
    store_ram(p, O0, RAM_STATUS + 8 * k);
}

/* mmu_map_perm_addr(va, 0, tte, flags) */
static void map_perm(Prog *p, uint32_t va, uint32_t page, int bits, int flags,
                     int k)
{
    if (va) {
        emit(p, sethi(va, O0));
    } else {
        emit(p, mov_imm(0, O0));
    }
    emit(p, mov_imm(0, O1));
    tte(p, page, bits, O2);
    emit(p, mov_imm(flags, O3));
    fast_trap(p, MMU_MAP_PERM, k);
}

/* Make the calls of the mailbox, for ever */
static void mailbox(Prog *p)
{
    int loop, skip, go, k, i;

    /* api_set_version(LDC, 1, 0) */
    emit(p, mov_imm(GRP_LDC, O0));
    emit(p, mov_imm(1, O1));
    emit(p, mov_imm(0, O2));
    emit(p, mov_imm(API_SET_VERSION, O5));
    emit(p, ta(CORE_TRAP));
    store_ram(p, O0, RAM_STATUS + 8 * 2);
    emit(p, mov_imm(1, G1));
    store_ram(p, G1, RAM_DONE);

    loop = p->n;
    load_ram(p, MB_GO, G1);
    emit(p, brz(G1, loop - p->n));
    emit(p, NOP);
    for (k = 0; k < MB_CALLS; k++) {
        load_ram(p, MB_CALL(k) + MB_FN, O5);
        skip = p->n;
        emit(p, NOP);                           /* brz O5, the next call */
        emit(p, NOP);
        for (i = 0; i < 4; i++) {
            load_ram(p, MB_CALL(k) + MB_ARG + 8 * i, O0 + i);
        }
        load_ram(p, MB_CALL(k) + MB_WAITVAL, G3);
        load_ram(p, MB_CALL(k) + MB_WAIT, G2);
        go = p->n;
        emit(p, NOP);                           /* brz G2, the trap */
        emit(p, NOP);
        emit(p, ldxa(G2, ASI_REAL, G4));
        emit(p, sub_reg(G4, G3, G4));
        emit(p, brz(G4, -2));
        emit(p, NOP);
        p->w[go] = brz(G2, p->n - go);
        emit(p, ta(FAST_TRAP));
        store_ram(p, O0, MB_CALL(k) + MB_RES);
        store_ram(p, O1, MB_CALL(k) + MB_RES + 8);
        p->w[skip] = brz(O5, p->n - skip);
    }
    store_ram(p, G0, MB_GO);
    emit(p, ba(loop - p->n));
    emit(p, NOP);
}

static char *write_fw(FwKind kind)
{
    g_autofree uint32_t *w = g_new0(uint32_t, FW_SIZE / 4);
    Prog p = { w, CODE };
    char *path = NULL;
    int fd, i, next;
    uint8_t ehdr[64] = { 0 }, phdr[56] = { 0 };

    /* Power-on reset at + 0x20: ba CODE */
    w[8] = (8 << 25) | (2 << 22) | (CODE - 8);
    w[9] = NOP;

    emit(&p, wrpr(G0, PR_TL));
    emit(&p, sethi(RAM_BASE, L1));
    emit(&p, or_reg(L1, G0, L7));               /* trap log at RAM_TRAPLOG */

    /* api_set_version(CORE, 1, 1) */
    emit(&p, mov_imm(1, O0));
    emit(&p, mov_imm(1, O1));
    emit(&p, mov_imm(1, O2));
    emit(&p, mov_imm(API_SET_VERSION, O5));
    emit(&p, ta(CORE_TRAP));
    store_ram(&p, O0, RAM_STATUS);

    /* mmu_fault_area_conf(RAM_FA) */
    emit(&p, add_imm(L1, RAM_FA, O0));
    fast_trap(&p, MMU_FA_CONF, 1);

    if (kind == FW_MAILBOX) {
        mailbox(&p);
    } else if (kind == FW_CONSOLE) {
        /* cons_putchar('A') */
        emit(&p, mov_imm('A', O0));
        fast_trap(&p, CONS_PUTCHAR, 2);

        /* cons_write("BC", 2): status in slot 3, bytes written in slot 4 */
        emit(&p, mov_imm(0x4243, G1));
        emit(&p, sllx(G1, 48, G1));
        store_ram(&p, G1, RAM_BUF);
        emit(&p, add_imm(L1, RAM_BUF, O0));
        emit(&p, mov_imm(2, O1));
        emit(&p, mov_imm(CONS_WRITE, O5));
        emit(&p, ta(FAST_TRAP));
        store_ram(&p, O0, RAM_STATUS + 8 * 3);
        store_ram(&p, O1, RAM_STATUS + 8 * 4);
    } else {
        /* The code and the trap table: VA = RA, one 4 MB page */
        map_perm(&p, 0, 0, TTE_CODE, MAP_ID, 2);

        /* Each page holds its value */
        emit(&p, mov_imm(VALUE_P, G1));
        emit(&p, sethi(PAGE_P, G2));
        emit(&p, stxa(G1, G2, ASI_REAL));
        emit(&p, mov_imm(VALUE_C0, G1));
        emit(&p, sethi(PAGE_C0, G2));
        emit(&p, stxa(G1, G2, ASI_REAL));
        emit(&p, mov_imm(VALUE_C5, G1));
        emit(&p, sethi(PAGE_C5, G2));
        emit(&p, stxa(G1, G2, ASI_REAL));

        /* VA_P: a privileged page; VA_S: PAGE_C0 in context 0 */
        map_perm(&p, VA_P, PAGE_P, TTE_PRIV_W, MAP_D, 3);
        map_perm(&p, VA_S, PAGE_C0, TTE_W, MAP_D, 4);

        /* mmu_map_addr(VA_S, 5, PAGE_C5, D) */
        emit(&p, sethi(VA_S, O0));
        emit(&p, mov_imm(5, O1));
        tte(&p, PAGE_C5, TTE_W, O2);
        emit(&p, mov_imm(MAP_D, O3));
        emit(&p, ta(MMU_MAP_ADDR));
        store_ram(&p, O0, RAM_STATUS + 8 * 5);

        /* secondary context 5, primary context 0 (as at reset) */
        emit(&p, mov_imm(5, G1));
        emit(&p, mov_imm(0x10, G2));
        emit(&p, stxa(G1, G2, ASI_MMU));

        emit(&p, sethi(TBA, G2));
        emit(&p, wrpr(G2, PR_TBA));

        /* mmu_enable(1, next) */
        next = p.n + 4;
        emit(&p, mov_imm(1, O0));
        emit(&p, mov_imm(next * 4, O1));
        emit(&p, mov_imm(MMU_ENABLE, O5));
        emit(&p, ta(FAST_TRAP));
        g_assert_cmpint(p.n, ==, next);
        store_ram(&p, O0, RAM_STATUS + 8 * 6);

        /* TL 0, primary context 0: the context 0 indexes */
        emit(&p, sethi(VA_S, L0));
        emit(&p, sethi(VA_P, L2));
        emit(&p, ldxa(L0, ASI_SNF, O0));        /* secondary: VALUE_C5 */
        store_ram(&p, O0, RAM_RES);
        emit(&p, ldxa(L0, ASI_S, O0));          /* secondary: VALUE_C5 */
        store_ram(&p, O0, RAM_RES + 8);
        emit(&p, ldxa(L0, ASI_AIUP, O0));       /* not privileged: VALUE_C0 */
        store_ram(&p, O0, RAM_RES + 16);
        emit(&p, mov_imm(MARKER, O0));
        emit(&p, ldxa(L2, ASI_AIUP, O0));       /* privileged: traps */
        store_ram(&p, O0, RAM_RES + 24);
        emit(&p, ldx(L2, O0));                  /* kernel: VALUE_P */
        store_ram(&p, O0, RAM_RES + 32);
    }

    emit(&p, mov_imm(1, G1));
    store_ram(&p, G1, RAM_DONE);
    emit(&p, BA_SELF);
    emit(&p, NOP);

    /*
     * Every trap, at TL 0 and TL > 0: log its type at %l7 (the trap does
     * not change windows; the globals change with GL) and go on after the
     * instruction that trapped
     */
    for (i = 0; i < 0x400; i++) {
        uint32_t *e = &w[TBA / 4 + 8 * i];

        e[0] = rdpr(PR_TT, L6);
        e[1] = stxa(L6, L7, ASI_REAL);
        e[2] = add_imm(L7, 8, L7);
        e[3] = DONE;
        e[4] = NOP;
    }
    for (i = 0; i < FW_SIZE / 4; i++) {
        w[i] = cpu_to_be32(w[i]);
    }

    /* ELF64, big endian, SPARC V9, one PT_LOAD at FW_VADDR */
    memcpy(ehdr, "\x7f" "ELF\x02\x02\x01", 7);
    stw_be_p(ehdr + 16, 2);                     /* ET_EXEC */
    stw_be_p(ehdr + 18, 43);                    /* EM_SPARCV9 */
    stl_be_p(ehdr + 20, 1);
    stq_be_p(ehdr + 24, FW_VADDR + 0x20);
    stq_be_p(ehdr + 32, sizeof(ehdr));          /* e_phoff */
    stw_be_p(ehdr + 52, sizeof(ehdr));
    stw_be_p(ehdr + 54, sizeof(phdr));
    stw_be_p(ehdr + 56, 1);
    stw_be_p(ehdr + 58, 64);                    /* e_shentsize */
    stl_be_p(phdr, 1);                          /* PT_LOAD */
    stl_be_p(phdr + 4, 7);                      /* RWX */
    stq_be_p(phdr + 8, 0x1000);                 /* p_offset */
    stq_be_p(phdr + 16, FW_VADDR);
    stq_be_p(phdr + 24, FW_VADDR);
    stq_be_p(phdr + 32, FW_SIZE);
    stq_be_p(phdr + 40, FW_SIZE);
    stq_be_p(phdr + 48, 0x1000);

    fd = g_file_open_tmp("sun4v-ldom-fw-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, ehdr, sizeof(ehdr)), ==, sizeof(ehdr));
    g_assert_cmpint(write(fd, phdr, sizeof(phdr)), ==, sizeof(phdr));
    g_assert_cmpint(lseek(fd, 0x1000, SEEK_SET), ==, 0x1000);
    g_assert_cmpint(write(fd, w, FW_SIZE), ==, FW_SIZE);
    close(fd);
    return path;
}

/* Waits up to 10 s for the firmware to get to its end */
static void wait_done(QTestState *qts)
{
    int i;

    for (i = 0; i < 10000; i++) {
        if (qtest_readq(qts, RAM_BASE + RAM_DONE)) {
            return;
        }
        g_usleep(1000);
    }
    g_error("the firmware did not finish in 10 s (status %" PRIx64 " %"
            PRIx64 " %" PRIx64 ")", qtest_readq(qts, RAM_BASE + RAM_STATUS),
            qtest_readq(qts, RAM_BASE + RAM_STATUS + 8),
            qtest_readq(qts, RAM_BASE + RAM_STATUS + 16));
}

static uint64_t status(QTestState *qts, int k)
{
    return qtest_readq(qts, RAM_BASE + RAM_STATUS + 8 * k);
}

static uint64_t res(QTestState *qts, int k)
{
    return qtest_readq(qts, RAM_BASE + RAM_RES + 8 * k);
}

static uint64_t traplog(QTestState *qts, int k)
{
    return qtest_readq(qts, RAM_BASE + RAM_TRAPLOG + 8 * k);
}

/*
 * The console on a listening socket with no client: the output is
 * dropped and both calls answer EOK
 */
static void test_console_no_client(void)
{
    g_autofree char *fw = write_fw(FW_CONSOLE);
    g_autofree char *tmpdir = g_dir_make_tmp("sun4v-ldom-test-XXXXXX", NULL);
    g_autofree char *sock = g_strdup_printf("%s/console", tmpdir);
    QTestState *qts;

    g_assert(tmpdir);
    qts = qtest_initf("-machine sun4v-ldom -accel tcg -nodefaults -m 256 "
                      "-bios %s -chardev socket,id=con,path=%s,server=on,"
                      "wait=off -serial chardev:con", fw, sock);
    wait_done(qts);
    g_assert_cmphex(status(qts, 0), ==, HV_EOK);        /* api_set_version */
    g_assert_cmphex(status(qts, 1), ==, HV_EOK);        /* fault area */
    g_assert_cmphex(status(qts, 2), ==, HV_EOK);        /* cons_putchar */
    g_assert_cmphex(status(qts, 3), ==, HV_EOK);        /* cons_write */
    g_assert_cmphex(status(qts, 4), ==, 2);             /* bytes taken */
    g_assert_cmphex(traplog(qts, 0), ==, 0);
    qtest_quit(qts);
    unlink(sock);
    rmdir(tmpdir);
    unlink(fw);
}

/* The context 0 indexes: ASI_SNF through the secondary context, AIUP */
static void test_ctx0_indexes(void)
{
    g_autofree char *fw = write_fw(FW_MMU);
    QTestState *qts = qtest_initf("-machine sun4v-ldom -accel tcg -nodefaults "
                                  "-m 256 -bios %s", fw);
    int k;

    wait_done(qts);
    for (k = 0; k <= 6; k++) {
        if (status(qts, k) != HV_EOK) {
            g_test_message("hypervisor call %d: status %" PRId64, k,
                           status(qts, k));
        }
        g_assert_cmphex(status(qts, k), ==, HV_EOK);
    }
    g_assert_cmphex(res(qts, 0), ==, VALUE_C5);         /* ASI_SNF */
    g_assert_cmphex(res(qts, 1), ==, VALUE_C5);         /* ASI_S */
    g_assert_cmphex(res(qts, 2), ==, VALUE_C0);         /* ASI_AIUP */
    g_assert_cmphex(res(qts, 3), ==, MARKER);           /* AIUP, privileged */
    g_assert_cmphex(res(qts, 4), ==, VALUE_P);          /* ldx */
    g_assert_cmphex(traplog(qts, 0), ==, TT_DFAULT);
    g_assert_cmphex(traplog(qts, 1), ==, 0);
    g_assert_cmphex(qtest_readq(qts, RAM_BASE + RAM_FA + FA_DATA), ==,
                    FT_PRIVILEGE);
    g_assert_cmphex(qtest_readq(qts, RAM_BASE + RAM_FA + FA_DATA + 8), ==,
                    VA_P);
    qtest_quit(qts);
    unlink(fw);
}

/* ---- the virtual disk --------------------------------------------------- */

/* Real addresses of what the client shares with the disk server */
#define TXQ             0x400000
#define TXQ_ENTRIES     8192
#define RXQ             0x500000
#define RXQ_ENTRIES     64
#define MAP_TABLE       0x600000
#define MAP_ENTRIES     256             /* of 8 KB pages from SHM */
#define SHM             0x800000
#define PKT             64

/* Cookies: byte offsets in the pages from SHM */
#define RING            0
#define RING_LEN        8
#define DSIZE           64
#define VTOC_BUF        0x4000
#define VTOC_LEN        336
#define DATA_BUF        0x10000
#define DATA_LEN        0x100000        /* the most a request may ask for */

#define VDISK_LDC       1               /* the channel of the first disk */
#define VDISK_SIZE      (16 * 1024 * 1024)
#define VDISK_ROUNDS    50
/* Empty packets behind a message, to keep the hypervisor call busy */
#define FILLER          (TXQ_ENTRIES - 16)

#define VD_OP_BREAD     1
#define VD_OP_GET_VTOC  6
#define DESC_READY      2
#define DESC_DONE       4
#define VIO_ACK         2
#define VIO_NACK        4
#define VIO_DRING_DATA  0x42

typedef struct Vdisk {
    QTestState *qts;
    char *fw, *img;
    uint32_t tx, rx;                    /* our ends of the queues, in bytes */
    uint32_t pktseq;
    uint64_t seq;                       /* of the last DRING_DATA sent ... */
    uint64_t acked;                     /* ... and of the last one answered */
} Vdisk;

/* the mailbox's call k */
static void mb_call(QTestState *qts, int k, int fn, uint64_t a0, uint64_t a1,
                    uint64_t a2)
{
    uint64_t base = RAM_BASE + MB_CALL(k);

    qtest_writeq(qts, base + MB_WAIT, 0);
    qtest_writeq(qts, base + MB_ARG, a0);
    qtest_writeq(qts, base + MB_ARG + 8, a1);
    qtest_writeq(qts, base + MB_ARG + 16, a2);
    qtest_writeq(qts, base + MB_FN, fn);
}

/* have the firmware make the calls, and wait for up to 30 s */
static void mb_go(QTestState *qts)
{
    int i, k;

    qtest_writeq(qts, RAM_BASE + MB_GO, 1);
    for (i = 0; qtest_readq(qts, RAM_BASE + MB_GO); i++) {
        g_assert_cmpint(i, <, 300000);
        g_usleep(100);
    }
    for (k = 0; k < MB_CALLS; k++) {
        if (qtest_readq(qts, RAM_BASE + MB_CALL(k) + MB_FN)) {
            g_assert_cmphex(qtest_readq(qts, RAM_BASE + MB_CALL(k) + MB_RES),
                            ==, HV_EOK);
            qtest_writeq(qts, RAM_BASE + MB_CALL(k) + MB_FN, 0);
        }
    }
}

static void hcall(QTestState *qts, int fn, uint64_t a0, uint64_t a1,
                  uint64_t a2)
{
    mb_call(qts, 0, fn, a0, a1, a2);
    mb_go(qts);
}

/* put a packet in the transmit queue; the tail is set later */
static void tx_put(Vdisk *d, uint8_t type, uint8_t ctrl, uint8_t env,
                   const uint8_t *data, size_t len)
{
    uint8_t pkt[PKT] = { type, 1, ctrl, env };

    if (type == 2) {
        stl_be_p(pkt + 4, ++d->pktseq);
    }
    memcpy(pkt + 8, data, len);
    qtest_memwrite(d->qts, TXQ + d->tx, pkt, PKT);
    d->tx = (d->tx + PKT) % (TXQ_ENTRIES * PKT);
}

/* a VIO message, in one packet */
static void tx_msg(Vdisk *d, const uint8_t *msg, size_t len)
{
    tx_put(d, 2, 0, len | 0xc0, msg, len);
}

/* the next packet from the server, waited for up to 30 s */
static void rx_get(Vdisk *d, uint8_t pkt[PKT])
{
    int i;

    for (i = 0; ; i++) {
        hcall(d->qts, LDC_RX_GET_STATE, VDISK_LDC, 0, 0);
        /* the queue is empty as long as the entry at our head is */
        qtest_memread(d->qts, RXQ + d->rx, pkt, PKT);
        if (pkt[0]) {
            break;
        }
        g_assert_cmpint(i, <, 30000);
        g_usleep(1000);
    }
    qtest_memset(d->qts, RXQ + d->rx, 0, PKT);
    d->rx = (d->rx + PKT) % (RXQ_ENTRIES * PKT);
    hcall(d->qts, LDC_RX_SET_QHEAD, VDISK_LDC, d->rx, 0);
}

/* a control message of the VIO handshake and its ACK */
static void vio_ctrl(Vdisk *d, uint16_t env, uint8_t *msg, size_t len)
{
    uint8_t pkt[PKT];

    msg[0] = 1;
    msg[1] = 1;
    stw_be_p(msg + 2, env);
    stl_be_p(msg + 4, 0x1234);
    tx_msg(d, msg, len);
    hcall(d->qts, LDC_TX_SET_QTAIL, VDISK_LDC, d->tx, 0);
    rx_get(d, pkt);
    g_assert_cmpint(pkt[8], ==, 1);
    g_assert_cmpint(pkt[9], ==, VIO_ACK);
    g_assert_cmphex(lduw_be_p(pkt + 10), ==, env);
}

/* queues, link and VIO handshake: the server is then ready for requests */
static void vdisk_connect(Vdisk *d)
{
    uint8_t ver[8] = { 0, 1, 0, 0 }, none[1] = { 0 }, pkt[PKT];
    uint8_t m[56];

    d->tx = d->rx = d->pktseq = 0;
    d->seq = d->acked = 0;
    qtest_memset(d->qts, TXQ, 0, TXQ_ENTRIES * PKT);
    qtest_memset(d->qts, RXQ, 0, RXQ_ENTRIES * PKT);
    hcall(d->qts, LDC_TX_QCONF, VDISK_LDC, TXQ, TXQ_ENTRIES);
    hcall(d->qts, LDC_RX_QCONF, VDISK_LDC, RXQ, RXQ_ENTRIES);
    hcall(d->qts, LDC_SET_MAP_TABLE, VDISK_LDC, MAP_TABLE, MAP_ENTRIES);

    tx_put(d, 1, 1, 0, ver, sizeof(ver));       /* VER 1.0 */
    tx_put(d, 1, 2, 1, none, 0);                /* RTS, unreliable mode */
    tx_put(d, 1, 4, 1, none, 0);                /* RDX */
    hcall(d->qts, LDC_TX_SET_QTAIL, VDISK_LDC, d->tx, 0);
    rx_get(d, pkt);
    g_assert_cmpint(pkt[1], ==, 2);             /* VER ACK */
    rx_get(d, pkt);
    g_assert_cmpint(pkt[2], ==, 3);             /* RTR */

    memset(m, 0, sizeof(m));                    /* VER 1.1, a disk */
    stw_be_p(m + 8, 1);
    stw_be_p(m + 10, 1);
    m[12] = 3;
    vio_ctrl(d, 1, m, 56);
    memset(m, 0, sizeof(m));                    /* ATTR: descriptor rings */
    m[8] = 3;
    stl_be_p(m + 12, 512);
    stq_be_p(m + 32, DATA_LEN / 512);
    vio_ctrl(d, 2, m, 56);
    memset(m, 0, sizeof(m));                    /* DRING_REG */
    stl_be_p(m + 16, RING_LEN);
    stl_be_p(m + 20, DSIZE);
    stl_be_p(m + 28, 1);
    stq_be_p(m + 32, RING);
    stq_be_p(m + 40, RING_LEN * DSIZE);
    vio_ctrl(d, 3, m, 48);
    memset(m, 0, sizeof(m));                    /* RDX */
    vio_ctrl(d, 5, m, 56);
    qtest_memset(d->qts, TXQ, 0, d->tx);        /* empty packets again */
}

/* ring element i: a request with its buffer */
static void desc_ready(Vdisk *d, int i, uint8_t op, uint64_t buf, uint64_t len)
{
    uint8_t e[DSIZE] = { DESC_READY };

    e[0x10] = op;
    e[0x11] = 0xff;                             /* the whole disk */
    stl_be_p(e + 0x14, 0xffffffff);             /* status, to be written */
    stq_be_p(e + 0x20, len);
    stl_be_p(e + 0x28, 1);
    stq_be_p(e + 0x30, buf);
    stq_be_p(e + 0x38, len);
    qtest_memwrite(d->qts, SHM + RING + i * DSIZE, e, DSIZE);
}

/* the elements from start to end are ready */
static void tx_dring_data(Vdisk *d, uint32_t start, uint32_t end)
{
    uint8_t m[56] = { 2, 1, 0, VIO_DRING_DATA };

    stl_be_p(m + 4, 0x1234);
    stq_be_p(m + 8, ++d->seq);
    stq_be_p(m + 16, 1);
    stl_be_p(m + 24, start);
    stl_be_p(m + 28, end);
    tx_msg(d, m, sizeof(m));
}

/* the answer to the next DRING_DATA in order */
static void rx_dring_data(Vdisk *d, uint8_t subtype)
{
    uint8_t pkt[PKT];

    rx_get(d, pkt);
    g_assert_cmpint(pkt[8], ==, 2);
    g_assert_cmpint(pkt[9], ==, subtype);
    g_assert_cmphex(ldq_be_p(pkt + 16), ==, ++d->acked);
}

static void check_done(Vdisk *d, int i, uint64_t len)
{
    uint8_t e[DSIZE];

    qtest_memread(d->qts, SHM + RING + i * DSIZE, e, DSIZE);
    g_assert_cmpint(e[0], ==, DESC_DONE);
    g_assert_cmpint(ldl_be_p(e + 0x14), ==, 0);
    g_assert_cmpint(ldq_be_p(e + 0x20), ==, len);
}

/* block n starts with its number */
static void check_data(Vdisk *d)
{
    int i;

    for (i = 0; i < DATA_LEN; i += DATA_LEN / 8) {
        g_assert_cmphex(qtest_readq(d->qts, SHM + DATA_BUF + i), ==,
                        0x5600000000000000ULL + i / 512);
        qtest_writeq(d->qts, SHM + DATA_BUF + i, 0);
    }
}

/*
 * Two calls in a row: the messages up to the transmit tail @first, and, as
 * soon as the server has taken ring element @elem, the rest with FILLER
 * empty packets behind it. The server's thread starts the read of the first
 * call and then cannot get the BQL before the second call is through its
 * packets. By then the read has finished, after the bottom half for the
 * second call's message was scheduled.
 */
static void send_pair(Vdisk *d, uint32_t first, int elem)
{
    uint32_t size = TXQ_ENTRIES * PKT, last = d->tx;

    d->tx = (d->tx + FILLER * PKT) % size;
    mb_call(d->qts, 0, LDC_TX_SET_QTAIL, VDISK_LDC, first, 0);
    mb_call(d->qts, 1, LDC_TX_SET_QTAIL, VDISK_LDC, d->tx, 0);
    qtest_writeq(d->qts, RAM_BASE + MB_CALL(1) + MB_WAITVAL,
                 (uint64_t)DESC_READY << 56);
    qtest_writeq(d->qts, RAM_BASE + MB_CALL(1) + MB_WAIT,
                 SHM + RING + elem * DSIZE);
    mb_go(d->qts);
    /* the queue is all empty packets again: at most 4 messages, before last */
    if (last >= 4 * PKT) {
        qtest_memset(d->qts, TXQ + last - 4 * PKT, 0, 4 * PKT);
    } else {
        qtest_memset(d->qts, TXQ, 0, 4 * PKT);
        qtest_memset(d->qts, TXQ + size - 4 * PKT, 0, 4 * PKT);
    }
}

static void vdisk_start(Vdisk *d)
{
    g_autofree uint8_t *buf = g_malloc0(VDISK_SIZE);
    int fd, i;

    memset(d, 0, sizeof(*d));
    for (i = 0; i < VDISK_SIZE / 512; i++) {
        stq_be_p(buf + 512 * i, 0x5600000000000000ULL + i);
    }
    fd = g_file_open_tmp("sun4v-ldom-disk-XXXXXX", &d->img, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, buf, VDISK_SIZE), ==, VDISK_SIZE);
    close(fd);

    d->fw = write_fw(FW_MAILBOX);
    d->qts = qtest_initf("-machine sun4v-ldom -accel tcg -nodefaults -m 256 "
                         "-bios %s -blockdev driver=file,node-name=d0,"
                         "filename=%s -device sun4v-vdisk,drive=d0,"
                         "cfg-handle=0", d->fw, d->img);
    wait_done(d->qts);
    for (i = 0; i <= 2; i++) {
        g_assert_cmphex(status(d->qts, i), ==, HV_EOK);
    }
    for (i = 0; i < MAP_ENTRIES; i++) {         /* every permission, 8 KB */
        qtest_writeq(d->qts, MAP_TABLE + 16 * i, (SHM + 0x2000 * i) | 0x7f0);
        qtest_writeq(d->qts, MAP_TABLE + 16 * i + 8, 0);
    }
}

static void vdisk_end(Vdisk *d)
{
    qtest_quit(d->qts);
    unlink(d->fw);
    unlink(d->img);
    g_free(d->fw);
    g_free(d->img);
}

/* a message arrives while the server runs a GET_VTOC behind a read */
static void test_vdisk_label_op(void)
{
    Vdisk d;
    uint32_t first;
    int i;

    vdisk_start(&d);
    vdisk_connect(&d);
    for (i = 0; i < VDISK_ROUNDS; i++) {
        desc_ready(&d, 0, VD_OP_BREAD, DATA_BUF, DATA_LEN);
        desc_ready(&d, 1, VD_OP_GET_VTOC, VTOC_BUF, VTOC_LEN);
        desc_ready(&d, 2, VD_OP_GET_VTOC, VTOC_BUF + 0x200, VTOC_LEN);
        tx_dring_data(&d, 0, 1);
        first = d.tx;
        tx_dring_data(&d, 2, 2);
        send_pair(&d, first, 1);
        rx_dring_data(&d, VIO_ACK);
        rx_dring_data(&d, VIO_ACK);
        check_done(&d, 0, DATA_LEN);
        check_done(&d, 1, VTOC_LEN);
        check_done(&d, 2, VTOC_LEN);
        check_data(&d);
    }
    vdisk_end(&d);
}

/*
 * The same with a message in front of the GET_VTOC that names an element
 * which is not ready: its NACK, sent inside the GET_VTOC, ends the connection
 */
static void test_vdisk_label_op_nack(void)
{
    Vdisk d;
    uint32_t first;
    int i;

    vdisk_start(&d);
    for (i = 0; i < VDISK_ROUNDS; i++) {
        vdisk_connect(&d);
        desc_ready(&d, 0, VD_OP_BREAD, DATA_BUF, DATA_LEN);
        qtest_memset(d.qts, SHM + RING + 1 * DSIZE, 0, DSIZE);
        desc_ready(&d, 2, VD_OP_GET_VTOC, VTOC_BUF, VTOC_LEN);
        desc_ready(&d, 3, VD_OP_GET_VTOC, VTOC_BUF + 0x200, VTOC_LEN);
        tx_dring_data(&d, 0, 0);
        tx_dring_data(&d, 1, 1);
        tx_dring_data(&d, 2, 2);
        first = d.tx;
        tx_dring_data(&d, 3, 3);
        send_pair(&d, first, 2);
        rx_dring_data(&d, VIO_ACK);
        rx_dring_data(&d, VIO_NACK);
        check_done(&d, 0, DATA_LEN);
        check_data(&d);
    }
    vdisk_end(&d);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_machine("sun4v-ldom")) {
        g_test_skip("no sun4v-ldom machine");
        return g_test_run();
    }
    qtest_add_func("sun4v-ldom/console-no-client", test_console_no_client);
    qtest_add_func("sun4v-ldom/ctx0-indexes", test_ctx0_indexes);
    qtest_add_func("sun4v-ldom/vdisk-label-op", test_vdisk_label_op);
    qtest_add_func("sun4v-ldom/vdisk-label-op-nack", test_vdisk_label_op_nack);
    return g_test_run();
}
