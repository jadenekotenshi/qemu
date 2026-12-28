/*
 * QTest: the flags after bt, bts, btr and btc (x86, TCG)
 *
 * The four set CF to the bit and leave ZF alone. The manuals call OF, SF, AF
 * and PF undefined, but processors leave them alone too, and compiled code
 * relies on it: OpenVMS x86-64 does "dec; bt; lahf; jg". The translator gave
 * a new OF, SF, AF and PF whenever the flags came from an instruction whose
 * condition codes it still kept aside.
 *
 * The program runs in real mode. For each case it executes an instruction
 * that sets the flags and saves them, then executes it again with one of the
 * four after it and saves the flags again. Only CF may differ.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"

#define PROG_PA         0x1000
#define STACK_TOP       0x7000
#define RES_PA          0x7000
#define DONE_PA         0x7ffc

#define CF              0x001
#define STATUS_FLAGS    0x8d5   /* OF, SF, ZF, AF, PF and CF */

#define BX_VALUE        0x5a5a

/* What sets the flags: on %ax, 16 bits */
static const struct {
    const char *name;
    uint16_t ax;
    uint8_t insn[3];
    int len;
} setters[] = {
    { "dec",  0x8000, { 0x48 }, 1 },
    { "inc",  0x7fff, { 0x40 }, 1 },
    { "add",  0x7fff, { 0x05, 0x01, 0x00 }, 3 },        /* add $1, %ax */
    { "sub",  0x8000, { 0x2d, 0x01, 0x00 }, 3 },        /* sub $1, %ax */
    { "cmp",  0x1234, { 0x39, 0xc0 }, 2 },              /* cmp %ax, %ax */
    { "and",  0x8001, { 0x21, 0xc0 }, 2 },              /* and %ax, %ax */
    { "shl",  0x4000, { 0xd1, 0xe0 }, 2 },              /* shl $1, %ax */
    { "neg",  0x8000, { 0xf7, 0xd8 }, 2 },
};

/* On %bx; the bit number is in %cx or an immediate */
static const struct {
    const char *name;
    uint8_t reg_op;
    uint8_t imm_modrm;
} bit_ops[] = {
    { "bt",  0xa3, 0xe3 },
    { "bts", 0xab, 0xeb },
    { "btr", 0xb3, 0xf3 },
    { "btc", 0xbb, 0xfb },
};

static void emit(GByteArray *prog, const uint8_t *insn, int len)
{
    g_byte_array_append(prog, insn, len);
}

#define EMIT(prog, ...) do {                            \
    const uint8_t insn_[] = { __VA_ARGS__ };            \
    emit(prog, insn_, sizeof(insn_));                   \
} while (0)

static void emit_set_flags(GByteArray *prog, int i, int bit)
{
    EMIT(prog, 0xb8, setters[i].ax & 0xff, setters[i].ax >> 8); /* mov ax */
    EMIT(prog, 0xbb, BX_VALUE & 0xff, BX_VALUE >> 8);           /* mov bx */
    EMIT(prog, 0xb9, bit, 0x00);                                /* mov cx */
    emit(prog, setters[i].insn, setters[i].len);
}

static void emit_save_flags(GByteArray *prog, int addr)
{
    EMIT(prog, 0x9c);                                   /* pushf */
    EMIT(prog, 0x8f, 0x06, addr & 0xff, addr >> 8);     /* popw addr */
}

/* ROM: the reset vector jumps to 0000:PROG_PA */
static char *write_rom(void)
{
    g_autofree uint8_t *rom = g_malloc0(64 * KiB);
    char *path = NULL;
    int fd;

    rom[0xfff0] = 0xea;
    rom[0xfff1] = PROG_PA & 0xff;
    rom[0xfff2] = PROG_PA >> 8;
    fd = g_file_open_tmp("x86-bt-flags-XXXXXX.bin", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

static void test_flags(void)
{
    g_autofree char *rom = write_rom();
    g_autoptr(GByteArray) prog = g_byte_array_new();
    QTestState *qts = qtest_initf("-machine pc -accel tcg -nodefaults "
                                  "-bios %s -S", rom);
    int i, op, imm, bit, res = RES_PA;

    EMIT(prog, 0xfa, 0x31, 0xc0, 0x8e, 0xd8, 0x8e, 0xd0); /* cli; ds, ss = 0 */
    EMIT(prog, 0xbc, STACK_TOP & 0xff, STACK_TOP >> 8);   /* mov $.., %sp */
    for (i = 0; i < ARRAY_SIZE(setters); i++) {
        for (op = 0; op < ARRAY_SIZE(bit_ops); op++) {
            for (imm = 0; imm < 2; imm++) {
                for (bit = 0; bit < 2; bit++) {
                    emit_set_flags(prog, i, bit);
                    emit_save_flags(prog, res);
                    emit_set_flags(prog, i, bit);
                    if (imm) {
                        EMIT(prog, 0x0f, 0xba, bit_ops[op].imm_modrm, bit);
                    } else {
                        EMIT(prog, 0x0f, bit_ops[op].reg_op, 0xcb);
                    }
                    emit_save_flags(prog, res + 2);
                    res += 4;
                }
            }
        }
    }
    EMIT(prog, 0xc7, 0x06, DONE_PA & 0xff, DONE_PA >> 8, 0x01, 0x00);
    EMIT(prog, 0xf4, 0xeb, 0xfd);                       /* 1: hlt; jmp 1b */
    g_assert_cmpint(PROG_PA + prog->len, <, STACK_TOP - 0x100);
    g_assert_cmpint(res, <=, DONE_PA);
    qtest_memwrite(qts, PROG_PA, prog->data, prog->len);
    qtest_writew(qts, DONE_PA, 0);

    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    for (i = 0; i < 500 && qtest_readw(qts, DONE_PA) != 1; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(qtest_readw(qts, DONE_PA), ==, 1);

    res = RES_PA;
    for (i = 0; i < ARRAY_SIZE(setters); i++) {
        for (op = 0; op < ARRAY_SIZE(bit_ops); op++) {
            for (imm = 0; imm < 2; imm++) {
                for (bit = 0; bit < 2; bit++) {
                    uint16_t before = qtest_readw(qts, res) & STATUS_FLAGS;
                    uint16_t after = qtest_readw(qts, res + 2) & STATUS_FLAGS;

                    g_test_message("%s, %s %s, bit %d: 0x%03x -> 0x%03x",
                                   setters[i].name, bit_ops[op].name,
                                   imm ? "imm" : "reg", bit, before, after);
                    g_assert_cmphex(after, ==, (before & ~CF) |
                                    ((BX_VALUE >> bit) & 1));
                    res += 4;
                }
            }
        }
    }
    qtest_quit(qts);
    unlink(rom);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg") && qtest_has_machine("pc")) {
        qtest_add_func("/x86/bt/flags", test_flags);
    }
    return g_test_run();
}
