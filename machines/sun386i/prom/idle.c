/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM: let an idle SunOS stop the processor.
 *
 * SunOS 4.0 has no hlt.  Its idle loop is
 *
 *      idleflag = 1; spl0(); nop; idleflag = 0; goto swtch2;
 *
 * and swtch2 looks at whichqs, the run queues, and comes back.  The real
 * machine burns its cycles there; an emulator burns the host's.  When the
 * kernel reports its progress to the PROM, this looks for the loop in the
 * kernel's memory and points the call of spl0 to idle_hook, which stops the
 * processor until the next interrupt.  The kernel on the disk stays as it is.
 * A kernel with other code there keeps its loop.
 */
#include "prom.h"

#define TEXT_START      0xfc01b000
#define TEXT_END        0xfc0b0000

void (*idle_spl0)(void);
u32 *idle_whichqs;
u8 *idle_qrunflag;

static int bytes_are(const u8 *p, u32 val, int n)
{
    for (; n--; val >>= 8) {
        if (*p++ != (u8)val) {
            return 0;
        }
    }
    return 1;
}

static u8 *branch_target(u8 *p)
{
    return p + 5 + *(int *)(p + 1);
}

void idle_install(void)
{
    u8 *p, *t;

    if (idle_spl0) {
        return;
    }
    for (p = (u8 *)TEXT_START; p < (u8 *)TEXT_END; p++) {
        if (p[0] != 0xc6 || p[1] != 0x05 || p[6] != 1 || p[7] != 0xe8 ||
            !bytes_are(p + 12, 0x05c690, 3) || p[19] != 0 || p[20] != 0xe9 ||
            *(u32 *)(p + 2) != *(u32 *)(p + 15)) {
            continue;
        }
        t = branch_target(p + 20);
        if (!bytes_are(t, 0x35bc0f, 3) ||               /* bsf whichqs */
            !bytes_are(p - 41, 0x05f6, 2) || p[-35] != 1) {
            return;                                     /* test qrunflag */
        }
        idle_whichqs = *(u32 **)(t + 3);
        idle_qrunflag = *(u8 **)(p - 39);
        idle_spl0 = (void (*)(void))branch_target(p + 7);
        *(u32 *)(p + 8) = (u32)idle_hook - (u32)(p + 12);
        return;
    }
}
