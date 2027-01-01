/*
 * Motorola 88000 disassembler
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "disas/dis-asm.h"
#include "qemu/bitops.h"
#include "cpu.h"

typedef disassemble_info DisasContext;

static int times_4(DisasContext *dc, int x)
{
    return x * 4;
}

/* Include the auto-generated decoder.  */
#include "decode-insns.c.inc"

static const char * const cr_names[64] = {
    "pid", "psr", "epsr", "ssbr", "sxip", "snip", "sfip", "vbr",
    "dmt0", "dmd0", "dma0", "dmt1", "dmd1", "dma1", "dmt2", "dmd2",
    "dma2", "sr0", "sr1", "sr2", "sr3",
};

static const char * const fcr_names[64] = {
    "fpecr", "fphs1", "fpls1", "fphs2", "fpls2", "fppt", "fprh", "fprl",
    "fpit", [62] = "fpsr", "fpcr",
};

static const char * const cnd_names[32] = {
    [1] = "gt0", [2] = "eq0", [3] = "ge0",
    [12] = "lt0", [13] = "ne0", [14] = "le0",
};

static const char * const cmp_names[32] = {
    [2] = "eq", "ne", "gt", "le", "lt", "ge", "hi", "ls", "lo", "hs",
};

#define output(mnemonic, format, ...)                                   \
    (info->fprintf_func(info->stream, "%-10s" format, mnemonic,         \
                        ##__VA_ARGS__), true)

static const char *creg(char *buf, const char * const *names, const char *pfx,
                        int n)
{
    if (names[n]) {
        return names[n];
    }
    sprintf(buf, "%s%d", pfx, n);
    return buf;
}

static uint32_t target_of(disassemble_info *info, int offset)
{
    info->target = (uint32_t)(info->target + offset);
    return info->target;
}

#define INSN_RRI(name, asm)                                             \
static bool trans_##name##_i(disassemble_info *info, arg_rri *a)        \
{                                                                       \
    return output(asm, "r%d, r%d, 0x%x", a->d, a->a, a->i);             \
}
#define INSN_RRR(name, asm)                                             \
static bool trans_##name(disassemble_info *info, arg_rrr *a)            \
{                                                                       \
    return output(asm, "r%d, r%d, r%d", a->d, a->a, a->b);              \
}
#define INSN_ARITH(name)                                                \
static bool trans_##name(disassemble_info *info, arg_arith *a)          \
{                                                                       \
    static const char * const op[] = {                                  \
        #name, #name ".co", #name ".ci", #name ".cio"                   \
    };                                                                  \
    return output(op[a->ci * 2 + a->co], "r%d, r%d, r%d",               \
                  a->d, a->a, a->b);                                    \
}
#define INSN_BF(name)                                                   \
static bool trans_##name##_i(disassemble_info *info, arg_bf *a)         \
{                                                                       \
    return output(#name, "r%d, r%d, %d<%d>", a->d, a->a, a->w, a->o);   \
}
#define INSN_MEM(name, asm)                                             \
static bool trans_##name##_i(disassemble_info *info, arg_mem_i *a)      \
{                                                                       \
    return output(asm, "r%d, r%d, 0x%x", a->d, a->a, a->i);             \
}                                                                       \
static bool trans_##name(disassemble_info *info, arg_mem_r *a)          \
{                                                                       \
    return output(a->u ? asm ".usr" : asm, "r%d, r%d%s%d%s",            \
                  a->d, a->a, a->s ? "[r" : ", r", a->b,                \
                  a->s ? "]" : "");                                     \
}
#define INSN_FP3(name)                                                  \
static bool trans_##name(disassemble_info *info, arg_fp *a)             \
{                                                                       \
    char op[16];                                                        \
    sprintf(op, #name ".%c%c%c", "sdxx"[a->td], "sdxx"[a->t1],          \
            "sdxx"[a->t2]);                                             \
    return output(op, "r%d, r%d, r%d", a->d, a->a, a->b);               \
}
#define INSN_FP2(name)                                                  \
static bool trans_##name(disassemble_info *info, arg_fp *a)             \
{                                                                       \
    char op[16];                                                        \
    sprintf(op, #name ".%c%c", "sdxx"[a->td], "sdxx"[a->t2]);           \
    return output(op, "r%d, r%d", a->d, a->b);                          \
}

INSN_MEM(xmem_bu, "xmem.bu")
INSN_MEM(xmem, "xmem")
INSN_MEM(ld_hu, "ld.hu")
INSN_MEM(ld_bu, "ld.bu")
INSN_MEM(ld_d, "ld.d")
INSN_MEM(ld, "ld")
INSN_MEM(ld_h, "ld.h")
INSN_MEM(ld_b, "ld.b")
INSN_MEM(st_d, "st.d")
INSN_MEM(st, "st")
INSN_MEM(st_h, "st.h")
INSN_MEM(st_b, "st.b")
INSN_MEM(lda_d, "lda.d")
INSN_MEM(lda, "lda")
INSN_MEM(lda_h, "lda.h")
INSN_MEM(lda_b, "lda.b")

INSN_RRI(and, "and")
INSN_RRI(and_u, "and.u")
INSN_RRI(mask, "mask")
INSN_RRI(mask_u, "mask.u")
INSN_RRI(xor, "xor")
INSN_RRI(xor_u, "xor.u")
INSN_RRI(or, "or")
INSN_RRI(or_u, "or.u")
INSN_RRI(addu, "addu")
INSN_RRI(subu, "subu")
INSN_RRI(divu, "divu")
INSN_RRI(mul, "mul")
INSN_RRI(add, "add")
INSN_RRI(sub, "sub")
INSN_RRI(div, "div")
INSN_RRI(cmp, "cmp")

INSN_RRR(and, "and")
INSN_RRR(and_c, "and.c")
INSN_RRR(xor, "xor")
INSN_RRR(xor_c, "xor.c")
INSN_RRR(or, "or")
INSN_RRR(or_c, "or.c")
INSN_ARITH(addu)
INSN_ARITH(subu)
INSN_RRR(divu, "divu")
INSN_RRR(mul, "mul")
INSN_ARITH(add)
INSN_ARITH(sub)
INSN_RRR(div, "div")
INSN_RRR(cmp, "cmp")

INSN_BF(clr)
INSN_BF(set)
INSN_BF(ext)
INSN_BF(extu)
INSN_BF(mak)
INSN_RRR(clr, "clr")
INSN_RRR(set, "set")
INSN_RRR(ext, "ext")
INSN_RRR(extu, "extu")
INSN_RRR(mak, "mak")
INSN_RRR(rot, "rot")

INSN_FP3(fadd)
INSN_FP3(fsub)
INSN_FP3(fmul)
INSN_FP3(fdiv)
INSN_FP3(fcmp)
INSN_FP2(flt)
INSN_FP2(int)
INSN_FP2(nint)
INSN_FP2(trnc)

static bool trans_rot_i(disassemble_info *info, arg_bf *a)
{
    return output("rot", "r%d, r%d, <%d>", a->d, a->a, a->o);
}

static bool trans_ff1(disassemble_info *info, arg_rrr *a)
{
    return output("ff1", "r%d, r%d", a->d, a->b);
}

static bool trans_ff0(disassemble_info *info, arg_rrr *a)
{
    return output("ff0", "r%d, r%d", a->d, a->b);
}

static bool trans_ldcr(disassemble_info *info, arg_ldcr *a)
{
    char buf[8];

    return output("ldcr", "r%d, %s", a->d, creg(buf, cr_names, "cr", a->n));
}

static bool trans_stcr(disassemble_info *info, arg_stcr *a)
{
    char buf[8];

    return output("stcr", "r%d, %s", a->a, creg(buf, cr_names, "cr", a->n));
}

static bool trans_xcr(disassemble_info *info, arg_xcr *a)
{
    char buf[8];

    return output("xcr", "r%d, r%d, %s", a->d, a->a,
                  creg(buf, cr_names, "cr", a->n));
}

static bool trans_fldcr(disassemble_info *info, arg_fldcr *a)
{
    char buf[8];

    return output("fldcr", "r%d, %s", a->d,
                  creg(buf, fcr_names, "fcr", a->n));
}

static bool trans_fstcr(disassemble_info *info, arg_fstcr *a)
{
    char buf[8];

    return output("fstcr", "r%d, %s", a->a,
                  creg(buf, fcr_names, "fcr", a->n));
}

static bool trans_fxcr(disassemble_info *info, arg_fxcr *a)
{
    char buf[8];

    return output("fxcr", "r%d, r%d, %s", a->d, a->a,
                  creg(buf, fcr_names, "fcr", a->n));
}

static bool trans_rte(disassemble_info *info, arg_rte *a)
{
    return output("rte", "");
}

static bool trans_br(disassemble_info *info, arg_br *a)
{
    info->insn_type = dis_branch;
    return output(a->n ? "br.n" : "br", "0x%08x", target_of(info, a->i));
}

static bool trans_bsr(disassemble_info *info, arg_br *a)
{
    info->insn_type = dis_jsr;
    return output(a->n ? "bsr.n" : "bsr", "0x%08x", target_of(info, a->i));
}

static bool do_bb(disassemble_info *info, arg_bb *a, const char *op)
{
    info->insn_type = dis_condbranch;
    if (cmp_names[a->bit]) {
        return output(op, "%d, r%d, 0x%08x    ; %s", a->bit, a->a,
                      target_of(info, a->i), cmp_names[a->bit]);
    }
    return output(op, "%d, r%d, 0x%08x", a->bit, a->a, target_of(info, a->i));
}

static bool trans_bb0(disassemble_info *info, arg_bb *a)
{
    return do_bb(info, a, a->n ? "bb0.n" : "bb0");
}

static bool trans_bb1(disassemble_info *info, arg_bb *a)
{
    return do_bb(info, a, a->n ? "bb1.n" : "bb1");
}

static bool trans_bcnd(disassemble_info *info, arg_bcnd *a)
{
    char buf[8];

    info->insn_type = dis_condbranch;
    return output(a->n ? "bcnd.n" : "bcnd", "%s, r%d, 0x%08x",
                  creg(buf, cnd_names, "", a->m), a->a,
                  target_of(info, a->i));
}

static bool trans_jmp(disassemble_info *info, arg_jmp *a)
{
    return output(a->n ? "jmp.n" : "jmp", "r%d", a->b);
}

static bool trans_jsr(disassemble_info *info, arg_jmp *a)
{
    return output(a->n ? "jsr.n" : "jsr", "r%d", a->b);
}

static bool trans_tb0(disassemble_info *info, arg_trapb *a)
{
    return output("tb0", "%d, r%d, %d", a->bit, a->a, a->vec);
}

static bool trans_tb1(disassemble_info *info, arg_trapb *a)
{
    return output("tb1", "%d, r%d, %d", a->bit, a->a, a->vec);
}

static bool trans_tcnd(disassemble_info *info, arg_tcnd *a)
{
    char buf[8];

    return output("tcnd", "%s, r%d, %d", creg(buf, cnd_names, "", a->m),
                  a->a, a->vec);
}

static bool trans_tbnd(disassemble_info *info, arg_rrr *a)
{
    return output("tbnd", "r%d, r%d", a->a, a->b);
}

static bool trans_tbnd_i(disassemble_info *info, arg_rri *a)
{
    return output("tbnd", "r%d, 0x%x", a->a, a->i);
}

int print_insn_m88k(bfd_vma addr, disassemble_info *info)
{
    bfd_byte buffer[4];
    uint32_t insn;
    int status;

    status = info->read_memory_func(addr, buffer, 4, info);
    if (status != 0) {
        info->memory_error_func(status, addr, info);
        return -1;
    }
    insn = bfd_getb32(buffer);

    info->insn_type = dis_nonbranch;
    info->target = addr;
    if (!decode(info, insn)) {
        output(".word", "0x%08x", insn);
    }
    return 4;
}
