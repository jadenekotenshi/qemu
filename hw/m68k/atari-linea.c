/*
 * TOS's mouse pointer, read from its Line-A variables, for lemu's mouse
 * tools: the TT video and the Crazy Dots II on the VME bus report it as
 * the cursor of their screen, so the tools move the pointer in a closed
 * loop (see QemuCursorState).
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * GCURX and GCURY in the Line-A variables are where the pointer's
 * hotspot is, in the pixels of the screen GEM runs on; the VDI's mouse
 * code (and NVDI's, also on a graphics card) keeps them up to date, also
 * while it hides the pointer (M_HID_CT above 0): for a moment as GEM
 * draws, or for good in a program that draws a pointer of its own, such
 * as Signum!, so the pointer counts as shown then too.  Nothing tells
 * where the variables are, so look for them as Hatari does: the block in
 * the first MB of ST-RAM where the screen's size, planes and bytes per
 * line are those of the screen.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "hw/m68k/atari.h"
#include "system/address-spaces.h"
#include "system/memory.h"

#define LA_GCURX        (-0x25a)
#define LA_GCURY        (-0x258)
#define LA_V_REZ_HZ     (-0x00c)
#define LA_V_REZ_VT     (-0x004)
#define LA_BYTES_LIN    (-0x002)
#define LA_PLANES       0x000
#define LA_WIDTH        0x002
#define LA_BLOCK        (0x25a + LA_WIDTH + 2)  /* GCURX to WIDTH */
#define LA_SCAN_END     0x100000
#define LA_SCAN_MS      1000                    /* at most this often */

/* @v: the variables' block, LA_BLOCK bytes from GCURX */
static bool la_ok(int width, int height, int planes, const uint8_t *v)
{
    const uint8_t *b = v + 0x25a;
    int pl = lduw_be_p(b + LA_PLANES);
    int hz = lduw_be_p(b + LA_V_REZ_HZ), vt = lduw_be_p(b + LA_V_REZ_VT);
    int bl = lduw_be_p(b + LA_BYTES_LIN);
    int16_t x = lduw_be_p(b + LA_GCURX), y = lduw_be_p(b + LA_GCURY);

    if (planes ? pl != planes : pl < 1 || pl > 32) {
        return false;
    }
    return hz == width && vt == height &&
           bl == lduw_be_p(b + LA_WIDTH) && bl == hz * pl / 8 &&
           x >= 0 && x < hz && y >= 0 && y < vt;
}

static bool la_read(uint32_t a, uint8_t *v, int len)
{
    return address_space_read(&address_space_memory, a,
                              MEMTXATTRS_UNSPECIFIED, v,
                              len) == MEMTX_OK;
}

/* Where the Line-A variables are now (their base), or 0 */
static uint32_t la_find(AtariLineA *la, int width, int height, int planes)
{
    uint8_t v[LA_BLOCK];
    int64_t now;

    if (la->base && la_read(la->base - 0x25a, v, sizeof(v)) &&
        la_ok(width, height, planes, v)) {
        return la->base;
    }
    la->base = 0;
    now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (now >= la->next_ms) {
        g_autofree uint8_t *ram = g_malloc(LA_SCAN_END);
        uint32_t a;

        la->next_ms = now + LA_SCAN_MS;
        if (la_read(0, ram, LA_SCAN_END)) {
            for (a = 0x400; a + LA_BLOCK <= LA_SCAN_END; a += 2) {
                if (la_ok(width, height, planes, ram + a)) {
                    la->base = a + 0x25a;
                    break;
                }
            }
        }
    }
    return la->base;
}

void atari_linea_reset(AtariLineA *la)
{
    la->base = 0;
    la->next_ms = 0;
}

/*
 * The cursor box is the pixel of the hotspot (two with doubled pixels),
 * and says so (exact); one shape, as Line-A does not tell the VDI's
 * mouse form from NVDI's or the AES's own.
 */
bool atari_linea_cursor(AtariLineA *la, int width, int height, int planes,
                        int xs, int ys, QemuCursorState *cs)
{
    uint32_t base;
    uint8_t v[4];

    if (width <= 0 || height <= 0) {
        return false;
    }
    base = la_find(la, width, height, planes);
    if (!base || !la_read(base + LA_GCURX, v, sizeof(v))) {
        return false;
    }
    cs->visible = true;
    cs->x = (int16_t)lduw_be_p(v) * xs;
    cs->y = (int16_t)lduw_be_p(v + 2) * ys;
    cs->w = xs;
    cs->h = ys;
    cs->shape = 1;
    cs->exact = true;
    return true;
}
