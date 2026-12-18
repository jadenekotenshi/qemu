/*
 * Sun SX graphics accelerator ("SUNW,sx"), as fitted to the CG14 in the
 * SPARCstation 20.
 *
 * The SX is a small vector engine with 128 32 bit registers that loads and
 * stores pixels in the video RAM and does simple arithmetic on them.  It
 * is driven in two ways:
 *
 *  - memory instructions (loads and stores) are written to the address
 *    space at 0x8_0000_0000 + the physical address they refer to, so the
 *    instruction word is the *data* of a store to the pixels' address;
 *  - everything else is written to the SX_INSTRUCTIONS register.
 *
 * Instructions are executed immediately and in full, so the queue is
 * always empty.  What is implemented is the subset the NetBSD driver
 * uses: byte, short, word and "quad" loads and stores (plain, plane
 * masked, clamped and select), and the ROP instructions.  The register
 * file layout is that of NetBSD's sxreg.h.
 *
 * Copyright (c) 2026 Jade Nekotenshi
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_SUN_SX "sun-sx"
OBJECT_DECLARE_SIMPLE_TYPE(SunSXState, SUN_SX)

#define SX_REG_SIZE          0x2000
#define SX_NREGS             128
#define SX_WINDOW_SIZE       0x100000000ULL /* all of 32 bit physical space */

#define SX_CONTROL_STATUS    0x00
#define  SX_MT               0x00004000   /* instruction queue is empty */
#define  SX_BZ               0x00008000   /* busy */
#define SX_PLANEMASK         0x10
#define SX_ROP_CONTROL       0x14
#define SX_INSTRUCTIONS      0x20
#define SX_INSTRUCTIONS2     0x24  /* a second port: Solaris 9 fills 32 registers with two */
#define SX_ID                0x28
#define SX_ID_VALUE          0x00000001
#define SX_SOFTRESET         0x30
#define SX_DIRECT_R0         0x100
#define SX_QUEUED_R0         0x300

#define R_ZERO               0
#define R_MASK               2

struct SunSXState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion window;
    uint32_t regs[SX_REG_SIZE / 4]; /* control registers */
    uint32_t r[SX_NREGS];           /* the SX register file */
    uint32_t ld_regs;               /* registers the last load filled */
    uint32_t rop_tail;              /* a ROP whose registers 16.. may be due */
    uint32_t rop_tail_cnt;          /* how many of them */
};

static inline uint32_t *sx_reg(SunSXState *s, unsigned n)
{
    return &s->r[n % SX_NREGS];
}

static void sx_setreg(SunSXState *s, unsigned n, uint32_t v)
{
    if ((n % SX_NREGS) != R_ZERO) {
        s->r[n % SX_NREGS] = v;
    }
}

/* ---- memory instructions ------------------------------------------- */

#define SXM_OP_MASK         0x1
#define SXM_OP_CLAMP        0x2
#define SXM_OP_COND         0x4
#define SXM_OP_SELECT       0x8
#define SXM_OP_LOAD         0xa

static inline unsigned sx_mask_bit(SunSXState *s, unsigned i)
{
    return (s->r[R_MASK] >> (31 - (i & 31))) & 1;
}

/* value as stored in a byte-sized memory element */
static uint8_t sx_store_byte(uint32_t v, unsigned shift, bool clamp)
{
    if (clamp) {
        int32_t sv = (int32_t)v >> shift;

        return sv < 0 ? 0 : sv > 255 ? 255 : sv;
    }
    return (v >> shift) & 0xff;
}

static void sx_mem_insn(SunSXState *s, hwaddr base, uint32_t insn)
{
    unsigned cnt = ((insn >> 23) & 0x1f) + 1;
    unsigned op = (insn >> 19) & 0xf;
    unsigned type = (insn >> 14) & 0x1f;
    unsigned reg = (insn >> 7) & 0x7f;
    hwaddr a = base + (insn & 0x7f);
    unsigned i, k;
    bool load = (op == SXM_OP_LOAD);
    bool select = (op & SXM_OP_SELECT) && !load;
    bool clamp = (op & SXM_OP_CLAMP) && !load;
    bool planemask = (op & SXM_OP_MASK) && !load;
    bool cond = (op & SXM_OP_COND) && !(op & SXM_OP_SELECT) && !load;
    unsigned shift = 8 * (type & 3);
    uint32_t pm = s->regs[SX_PLANEMASK / 4];

    uint8_t buf[128];       /* the bytes the instruction touches, at most */
    unsigned nbytes;
    bool wrote = false;

#define RD(o)    (buf[(o)])
#define WR(o, v) do { buf[(o)] = (v); wrote = true; } while (0)

    trace_sun_sx_mem(a, insn, cnt);

    if ((insn & 0x7f) >= 8 && type == 0x1b) {
        /* the same scatter for whole words: Solaris 9's 24 bit lines */
        unsigned areg = insn & 0x7f;

        for (i = 0; i < cnt; i++) {
            hwaddr ea = base + (int32_t)*sx_reg(s, areg + i);
            uint32_t v;

            if (load) {
                uint8_t w[4];

                address_space_read(&address_space_memory, ea,
                                   MEMTXATTRS_UNSPECIFIED, w, 4);
                sx_setreg(s, reg + i, ldl_be_p(w));
                continue;
            }
            if (select) {
                v = *sx_reg(s, reg + sx_mask_bit(s, i));
            } else {
                if (cond && !(i < 32 && sx_mask_bit(s, i))) {
                    continue;
                }
                v = *sx_reg(s, reg + i);
            }
            if (planemask) {
                uint8_t w[4];

                address_space_read(&address_space_memory, ea,
                                   MEMTXATTRS_UNSPECIFIED, w, 4);
                v = (ldl_be_p(w) & ~pm) | (v & pm);
            }
            {
                uint8_t w[4];

                stl_be_p(w, v);
                address_space_write(&address_space_memory, ea,
                                    MEMTXATTRS_UNSPECIFIED, w, 4);
            }
        }
        return;
    }

    if ((insn & 0x7f) >= 8 && type == 0x00) {
        /*
         * An offset past the alignment bits names the first of a vector of
         * address registers instead (Xsun's line drawing builds one with the
         * Bresenham instruction below): element e works at base + R[offset
         * + e].
         */
        unsigned areg = insn & 0x7f;

        for (i = 0; i < cnt; i++) {
            hwaddr ea = base + (int32_t)*sx_reg(s, areg + i);
            uint8_t v;

            if (load) {
                address_space_read(&address_space_memory, ea,
                                   MEMTXATTRS_UNSPECIFIED, &v, 1);
                sx_setreg(s, reg + i, v);
                continue;
            }
            if (select) {
                v = *sx_reg(s, reg + sx_mask_bit(s, i));
            } else {
                if (cond && !(i < 32 && sx_mask_bit(s, i))) {
                    continue;
                }
                v = *sx_reg(s, reg + i);
            }
            if (planemask) {
                uint8_t old;

                address_space_read(&address_space_memory, ea,
                                   MEMTXATTRS_UNSPECIFIED, &old, 1);
                v = (old & ~pm) | (v & pm);
            }
            address_space_write(&address_space_memory, ea,
                                MEMTXATTRS_UNSPECIFIED, &v, 1);
        }
        return;
    }

    /*
     * Move the whole span with one access instead of one per byte; the
     * address space lookup and the dirty tracking cost far more than the
     * copy. Writes that leave some bytes alone start from the old contents.
     */
    switch (type) {
    case 0x00 ... 0x07:
        nbytes = cnt;
        break;
    case 0x08 ... 0x0f:
    case 0x1b:
        nbytes = 4 * cnt;
        break;
    case 0x1f:
        nbytes = cnt;       /* packed: cnt bytes, four to a register */
        break;
    case 0x18 ... 0x1a:
    case 0x1c ... 0x1e:
        nbytes = 2 * cnt;
        break;
    default:
        nbytes = 0;
        break;
    }
    memset(buf, 0, sizeof(buf));
    if (nbytes && (load || planemask || cond)) {
        if (address_space_read(&address_space_memory, a,
                               MEMTXATTRS_UNSPECIFIED, buf, nbytes) !=
            MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "sun-sx: read of %u bytes at "
                          "0x%" HWADDR_PRIx " failed (insn 0x%08x)\n",
                          nbytes, a, insn);
        }
    }

    switch (type) {
    case 0x00 ... 0x07: /* U/S BYTE_n: one byte per register */
        for (i = 0; i < cnt; i++) {
            if (load) {
                uint32_t v = RD(i);

                if (type & 4) {
                    v = (uint32_t)(int32_t)(int8_t)v;
                }
                sx_setreg(s, reg + i, v << shift);
            } else if (select) {
                uint32_t src = *sx_reg(s, reg + sx_mask_bit(s, i));
                uint8_t v = (src >> shift) & 0xff;

                if (planemask) {
                    v = (RD(i) & ~pm) | (v & pm);
                }
                WR(i, v);
            } else {
                uint8_t v = sx_store_byte(*sx_reg(s, reg + i), shift, clamp);

                if (cond && !(i < 32 && sx_mask_bit(s, i))) {
                    continue;
                }
                if (planemask) {
                    v = (RD(i) & ~pm) | (v & pm);
                }
                WR(i, v);
            }
        }
        break;
    case 0x08 ... 0x0f: /* U/S QUAD_n: four bytes of a word, four registers */
        for (i = 0; i < cnt; i++) {
            for (k = 0; k < 4; k++) {
                unsigned ba = 4 * i + k;
                unsigned rn = reg + 4 * i + k;

                if (load) {
                    uint32_t v = RD(ba);

                    if (type & 4) {
                        v = (uint32_t)(int32_t)(int8_t)v;
                    }
                    sx_setreg(s, rn, v << shift);
                } else if (select) {
                    uint32_t src = *sx_reg(s, reg + sx_mask_bit(s, 4 * i + k));
                    uint8_t v = (src >> shift) & 0xff;

                    if (planemask) {
                        v = (RD(ba) & ~pm) | (v & pm);
                    }
                    WR(ba, v);
                } else {
                    uint8_t v = sx_store_byte(*sx_reg(s, rn), shift, clamp);

                    if (cond && !(4 * i + k < 32 &&
                                  sx_mask_bit(s, 4 * i + k))) {
                        continue;
                    }
                    if (planemask) {
                        v = (RD(ba) & ~pm) | (v & pm);
                    }
                    WR(ba, v);
                }
            }
        }
        break;
    case 0x18 ... 0x1a: /* USHORT_n */
    case 0x1c ... 0x1e: /* SSHORT_n */
        for (i = 0; i < cnt; i++) {
            unsigned ha = 2 * i;

            if (load) {
                uint32_t v = (RD(ha) << 8) | RD(ha + 1);

                if (type & 4) {
                    v = (uint32_t)(int32_t)(int16_t)v;
                }
                sx_setreg(s, reg + i, v << shift);
            } else {
                uint32_t v = *sx_reg(s, reg + i) >> shift;

                WR(ha, v >> 8);
                WR(ha + 1, v);
            }
        }
        break;
    case 0x1b: /* LONG */
        for (i = 0; i < cnt; i++) {
            unsigned wa = 4 * i;

            if (load) {
                sx_setreg(s, reg + i, (RD(wa) << 24) |
                          (RD(wa + 1) << 16) | (RD(wa + 2) << 8) |
                          RD(wa + 3));
            } else if (select || cond) {
                /* LONG elements are whole 32 bit pixels, one mask bit each */
                if (select) {
                    uint32_t v = *sx_reg(s, reg + sx_mask_bit(s, i));

                    if (planemask) {
                        uint32_t old = (RD(wa) << 24) |
                            (RD(wa + 1) << 16) | (RD(wa + 2) << 8) |
                            RD(wa + 3);

                        v = (old & ~pm) | (v & pm);
                    }
                    WR(wa, v >> 24);
                    WR(wa + 1, v >> 16);
                    WR(wa + 2, v >> 8);
                    WR(wa + 3, v);
                } else if (i < 32 && sx_mask_bit(s, i)) {
                    uint32_t v = *sx_reg(s, reg + i);

                    WR(wa, v >> 24);
                    WR(wa + 1, v >> 16);
                    WR(wa + 2, v >> 8);
                    WR(wa + 3, v);
                }
            } else {
                uint32_t v = *sx_reg(s, reg + i);

                if (planemask) {
                    uint32_t old = (RD(wa) << 24) |
                        (RD(wa + 1) << 16) | (RD(wa + 2) << 8) |
                        RD(wa + 3);

                    v = (old & ~pm) | (v & pm);
                }
                WR(wa, v >> 24);
                WR(wa + 1, v >> 16);
                WR(wa + 2, v >> 8);
                WR(wa + 3, v);
            }
        }
        break;
    case 0x1f: {
        /*
         * PACKED: cnt bytes of 8 bit pixels, four to a register, the first
         * byte on top. The registers line up with the 32 bit word the
         * address is in, so byte e sits in lane ((a & 3) + e) % 4 of the
         * register ((a & 3) + e) / 4 words along; a load takes the bytes
         * around the first and last one from memory. Solaris realigns a
         * copy by funnel shifting those registers, so the lanes have to be
         * right at both ends of every chunk (replaying logged window drags
         * through this layout reproduces the source pixels exactly).
         */
        unsigned off = a & 3;

        if (load) {
            uint8_t blk[48];
            unsigned nw = (off + cnt + 3) / 4;

            memset(blk, 0, sizeof(blk));
            address_space_read(&address_space_memory, a - off,
                               MEMTXATTRS_UNSPECIFIED, blk, nw * 4);
            for (i = 0; i < nw; i++) {
                sx_setreg(s, reg + i, ldl_be_p(blk + 4 * i));
            }
            break;
        }
        for (i = 0; i < cnt; i++) {
            unsigned q = off + i;
            unsigned lane = 24 - 8 * (q % 4);
            uint8_t v;

            if (select) {
                v = *sx_reg(s, reg + sx_mask_bit(s, i)) >> lane;
            } else {
                if (cond && !(i < 32 && sx_mask_bit(s, i))) {
                    continue;
                }
                v = *sx_reg(s, reg + q / 4) >> lane;
            }
            if (planemask) {
                v = (RD(i) & ~(pm >> lane)) | (v & (pm >> lane));
            }
            WR(i, v);
        }
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "sun-sx: unimplemented memory data type "
                      "0x%x (insn 0x%08x)\n", type, insn);
        break;
    }
    if (load) {
        s->ld_regs = type == 0x1f ? (cnt + (a & 3) + 3) / 4 : cnt;
    }
    if (wrote) {
        if (address_space_write(&address_space_memory, a,
                                MEMTXATTRS_UNSPECIFIED, buf, nbytes) !=
            MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "sun-sx: write of %u bytes at "
                          "0x%" HWADDR_PRIx " failed (insn 0x%08x)\n",
                          nbytes, a, insn);
        }
    }
#undef RD
#undef WR
}

/* ---- ALU instructions ----------------------------------------------- */

/* registers first .. first + cnt - 1 of a ROP instruction */
static void sx_rop_run(SunSXState *s, uint32_t insn, unsigned first,
                       unsigned cnt)
{
    unsigned mode = (insn >> 21) & 7;
    unsigned sa = (insn >> 14) & 0x7f;
    unsigned d = (insn >> 7) & 0x7f;
    unsigned sb = insn & 0x7f;
    uint8_t rop = s->regs[SX_ROP_CONTROL / 4] & 0xff;
    unsigned i, bit;

    for (i = first; i < first + cnt; i++) {
        uint32_t a = *sx_reg(s, sa + i);
        uint32_t b = *sx_reg(s, sb + i);
        uint32_t out = 0;

        for (bit = 0; bit < 32; bit++) {
            unsigned m;

            switch (mode) {
            case 0: /* mask bits apply to bytes (MSB byte first) */
                m = sx_mask_bit(s, (31 - bit) / 8);
                break;
            case 1: /* mask bits apply to each bit */
                m = (s->r[R_MASK] >> bit) & 1;
                break;
            default: /* per register */
                m = sx_mask_bit(s, i);
                break;
            }
            if ((rop >> ((m << 2) | (((a >> bit) & 1) << 1) |
                         ((b >> bit) & 1))) & 1) {
                out |= 1u << bit;
            }
        }
        sx_setreg(s, d + i, out);
    }
}

/*
 * Xsun builds ROPs as 0x90000000 | ((n - 1) << 24), so a count of 32 is
 * encoded like 16 (the extra count bit is the class bit that is set anyway).
 * The XOR outline it draws while a window is dragged sends one such ROP for
 * a load of 32 registers and means all 32; its PutImage with GXxor sends two
 * ROPs of 16 instead, the second for registers 16 to 31. So a 16 register ROP
 * after a load of more does its 16 at once, and the rest only if the next
 * thing the SX sees is not that second ROP. Doing all 32 at once inverted
 * every second block of 16 pixels twice: images with a transparent part
 * (StarOffice's icons) came out striped.
 */
static void sx_rop_insn(SunSXState *s, uint32_t insn, bool may_widen)
{
    unsigned cnt = ((insn >> 24) & 0xf) + 1;
    unsigned mode = (insn >> 21) & 7;

    trace_sun_sx_alu(insn);

    if (mode > 2) {
        qemu_log_mask(LOG_UNIMP, "sun-sx: unimplemented select insn "
                      "0x%08x\n", insn);
        return;
    }
    sx_rop_run(s, insn, 0, cnt);
    if (may_widen && cnt == 16 && s->ld_regs > 16) {
        s->rop_tail = insn;
        s->rop_tail_cnt = MIN(s->ld_regs, 32) - 16;
    }
}

/*
 * the ROP for registers 16.. of the pending one, with the same mode; at the
 * end of a row it is shorter than 16
 */
static bool sx_rop_second_half(uint32_t tail, uint32_t insn)
{
    const uint32_t fields = (0xfu << 24) | (0x7f << 14) | (0x7f << 7) | 0x7f;

    return (insn & ~fields) == (tail & ~fields) &&
           ((insn >> 14) & 0x7f) == (((tail >> 14) + 16) & 0x7f) &&
           ((insn >> 7) & 0x7f) == (((tail >> 7) + 16) & 0x7f) &&
           (insn & 0x7f) == ((tail + 16) & 0x7f);
}

/*
 * Settle a pending ROP before the SX does anything else: insn is the next
 * instruction, or 0. Returns true when insn is the ROP for the rest itself.
 */
static bool sx_rop_settle(SunSXState *s, uint32_t insn)
{
    uint32_t tail = s->rop_tail;

    if (!tail) {
        return false;
    }
    s->rop_tail = 0;
    if (sx_rop_second_half(tail, insn)) {
        return true;
    }
    sx_rop_run(s, tail, 16, s->rop_tail_cnt);
    return false;
}

/* arithmetic, logic, shift and gather/scatter groups */
static int32_t sx_simm7(unsigned v)
{
    return (int32_t)(v << 25) >> 25;
}

static void sx_vec_insn(SunSXState *s, uint32_t insn)
{
    unsigned grp = insn >> 28;
    unsigned cnt = ((insn >> 24) & 0xf) + 1;
    unsigned mode = (insn >> 21) & 7;
    unsigned sa = (insn >> 14) & 0x7f;
    unsigned d = (insn >> 7) & 0x7f;
    unsigned sb = insn & 0x7f;
    uint32_t imm = sx_simm7(sb);
    unsigned i;

    trace_sun_sx_alu(insn);

    for (i = 0; i < cnt; i++) {
        /* R0 as the first register of a vector reads as zero throughout */
        uint32_t a = sa ? *sx_reg(s, sa + i) : 0;
        uint32_t bv = sb ? *sx_reg(s, sb + i) : 0;
        uint32_t bs = *sx_reg(s, sb);
        uint32_t r;

        switch (grp) {
        case 0xa:
            switch (mode) {
            case 0: r = a + bv; break;
            case 1: r = a + bs; break;
            case 2: r = a + imm; break;
            case 4: r = a - bv; break;
            case 5: r = a - bs; break;
            case 6: r = a - imm; break;
            case 7: r = (int32_t)bv < 0 ? -bv : bv; break;
            default:
                qemu_log_mask(LOG_UNIMP, "sun-sx: unimplemented arithmetic "
                              "0x%08x\n", insn);
                return;
            }
            break;
        case 0xb:
            switch (mode) {
            case 0: r = a & bv; break;
            case 1: r = a & bs; break;
            case 2: r = a & imm; break;
            case 3: r = a ^ bv; break;
            case 4: r = a ^ bs; break;
            case 5: r = a ^ imm; break;
            case 6: r = a | bv; break;
            default: r = a | bs; break;
            }
            break;
        case 0xc: {
            unsigned n;

            switch (mode) {
            case 0: n = bv & 31; r = a >> n; break;
            case 1: n = sb & 31; r = a >> n; break;
            case 2: n = bv & 31; r = (int32_t)a >> n; break;
            case 3: n = sb & 31; r = (int32_t)a >> n; break;
            case 4: n = bv & 31; r = a << n; break;
            case 5: n = sb & 31; r = a << n; break;
            default: {
                /* funnel: the top word of (a:next) << n */
                uint64_t w = ((uint64_t)a << 32) |
                             (sa ? *sx_reg(s, sa + i + 1) : 0);

                n = (mode == 6 ? bs : sb) & 31;
                r = (w << n) >> 32;
                break;
            }
            }
            break;
        }
        default:
            qemu_log_mask(LOG_UNIMP, "sun-sx: unimplemented instruction "
                          "0x%08x\n", insn);
            return;
        }
        sx_setreg(s, d + i, r);
    }
}

static void sx_gather_insn(SunSXState *s, uint32_t insn)
{
    unsigned cnt = ((insn >> 24) & 0xf) + 1;
    unsigned mode = (insn >> 21) & 7;
    unsigned sa = (insn >> 14) & 0x7f;
    unsigned d = (insn >> 7) & 0x7f;
    unsigned sp = insn & 0x7f;
    unsigned i;

    trace_sun_sx_alu(insn);
    if (mode == 1) {
        /*
         * Bresenham pixel addresses, not in NetBSD's sxreg.h: R[sa] is the
         * last address, R[sa + 1] the error term; R[sp] and R[sp + 2] are the
         * address steps for the straight and the diagonal move, R[sp + 1] and
         * R[sp + 3] what the error changes by. d, d + 1... get the next
         * addresses and R[d + cnt] the error to carry on with.
         */
        uint32_t addr = *sx_reg(s, sa);
        int32_t err = *sx_reg(s, sa + 1);
        int32_t step[2] = { *sx_reg(s, sp), *sx_reg(s, sp + 2) };
        int32_t inc[2] = { *sx_reg(s, sp + 1), *sx_reg(s, sp + 3) };

        for (i = 0; i < cnt; i++) {
            int diag = err >= 0;

            addr += step[diag];
            err += inc[diag];
            sx_setreg(s, d + i, addr);
        }
        sx_setreg(s, d + cnt, err);
        return;
    }
    for (i = 0; i < cnt; i++) {
        if (mode == 3) { /* gather: spaced sources, packed result */
            sx_setreg(s, d + i, *sx_reg(s, sa + i * sp));
        } else if (mode == 2) { /* scatter */
            sx_setreg(s, d + i * sp, *sx_reg(s, sa + i));
        } else {
            qemu_log_mask(LOG_UNIMP, "sun-sx: unimplemented misc "
                          "0x%08x\n", insn);
            return;
        }
    }
}

static void sx_alu_insn(SunSXState *s, uint32_t insn)
{
    bool second_half = sx_rop_settle(s, insn);

    switch (insn >> 28) {
    case 0x9:
        sx_rop_insn(s, insn, !second_half);
        break;
    case 0xa ... 0xc:
        sx_vec_insn(s, insn);
        break;
    case 0xe:
        sx_gather_insn(s, insn);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sun-sx: unimplemented instruction "
                      "0x%08x\n", insn);
        break;
    }
}

/* ---- the memory instruction window ---------------------------------- */

static uint64_t sx_window_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void sx_window_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    SunSXState *s = opaque;
    /*
     * the offset into the window is the physical address the instruction
     * works on: video RAM, but also main memory (Solaris' X server keeps
     * pixmaps there and fills them with the SX)
     */
    hwaddr pa = addr;

    if (size == 4 && (val & 0x80000000) && !(val & 0x70000000)) {
        sx_rop_settle(s, 0);
        sx_mem_insn(s, pa, val);
    } else if (size == 4 && (val & 0x80000000)) {
        /* arithmetic written through the memory window */
        sx_alu_insn(s, val);
    } else {
        qemu_log_mask(LOG_UNIMP, "sun-sx: odd window write 0x%" PRIx64
                      " (size %u) at 0x%" HWADDR_PRIx "\n", val, size, addr);
    }
}

static const MemoryRegionOps sx_window_ops = {
    .read = sx_window_read,
    .write = sx_window_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
};

/* ---- control registers ---------------------------------------------- */

static uint64_t sx_read(void *opaque, hwaddr addr, unsigned size)
{
    SunSXState *s = opaque;
    uint32_t val;

    /* the unprivileged register window at +0x1000 mirrors the first page */
    addr &= 0xfff;
    sx_rop_settle(s, 0);

    if (addr >= SX_DIRECT_R0 && addr < SX_DIRECT_R0 + SX_NREGS * 4) {
        val = s->r[(addr - SX_DIRECT_R0) >> 2];
    } else if (addr >= SX_QUEUED_R0 && addr < SX_QUEUED_R0 + SX_NREGS * 4) {
        val = s->r[(addr - SX_QUEUED_R0) >> 2];
    } else {
        val = s->regs[(addr & (SX_REG_SIZE - 1)) >> 2];

        switch (addr & ~3) {
        case SX_CONTROL_STATUS:
            val |= SX_MT;
            val &= ~SX_BZ; /* always idle */
            break;
        case SX_ID:
            val = SX_ID_VALUE;
            break;
        }
    }
    trace_sun_sx_read(addr, size, val);
    return val;
}

static void sx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SunSXState *s = opaque;

    addr &= 0xfff;

    trace_sun_sx_write(addr, size, val);
    if (addr != SX_INSTRUCTIONS && addr != SX_INSTRUCTIONS2) {
        sx_rop_settle(s, 0);
    }
    if (addr >= SX_DIRECT_R0 && addr < SX_DIRECT_R0 + SX_NREGS * 4) {
        sx_setreg(s, (addr - SX_DIRECT_R0) >> 2, val);
    } else if (addr >= SX_QUEUED_R0 && addr < SX_QUEUED_R0 + SX_NREGS * 4) {
        sx_setreg(s, (addr - SX_QUEUED_R0) >> 2, val);
    } else if (addr == SX_INSTRUCTIONS || addr == SX_INSTRUCTIONS2) {
        sx_alu_insn(s, val);
    } else if (addr == SX_SOFTRESET) {
        memset(s->r, 0, sizeof(s->r));
    } else {
        s->regs[(addr & (SX_REG_SIZE - 1)) >> 2] = val;
    }
}

static const MemoryRegionOps sx_ops = {
    .read = sx_read,
    .write = sx_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sx_reset(DeviceState *dev)
{
    SunSXState *s = SUN_SX(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->r, 0, sizeof(s->r));
    s->ld_regs = 0;
    s->rop_tail = 0;
}

static void sx_init(Object *obj)
{
    SunSXState *s = SUN_SX(obj);

    memory_region_init_io(&s->iomem, obj, &sx_ops, s, "sun-sx", SX_REG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    memory_region_init_io(&s->window, obj, &sx_window_ops, s,
                          "sun-sx.window", SX_WINDOW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->window);
}

static const VMStateDescription vmstate_sx = {
    .name = "sun-sx",
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, SunSXState, SX_REG_SIZE / 4),
        VMSTATE_UINT32_ARRAY(r, SunSXState, SX_NREGS),
        VMSTATE_UINT32(ld_regs, SunSXState),
        VMSTATE_UINT32(rop_tail, SunSXState),
        VMSTATE_UINT32(rop_tail_cnt, SunSXState),
        VMSTATE_END_OF_LIST()
    }
};

static void sx_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_sx;
    device_class_set_legacy_reset(dc, sx_reset);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo sx_info = {
    .name = TYPE_SUN_SX,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SunSXState),
    .instance_init = sx_init,
    .class_init = sx_class_init,
};

static void sx_register_types(void)
{
    type_register_static(&sx_info);
}

type_init(sx_register_types)
