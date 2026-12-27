/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vmmouse - seamless VMware mouse for QNX 4 Photon
 *
 * Reads the pointer from the VMware mouse (the backdoor at I/O port
 * 0x5658, offered by VMware, QEMU and LEMU) in absolute mode and gives it
 * to Photon as raw pointer events with absolute screen coordinates, the
 * way Input does. The pointer follows the host pointer with no grab.
 *
 *   vmmouse -q || exit     (is there a VMware mouse?)
 *   Input kbd fd -d/dev/kbd &   (keyboard only: no PS/2 mouse)
 *   vmmouse &
 *
 * It waits for Photon and attaches again when Photon restarts.
 * It opens a pointer region, as Input does for a mouse: without one,
 * Photon's ph script sees no pointer at login and runs inputtrap, which
 * leaves the keyboard dead.
 * SIGTERM gives the mouse back to the PS/2 port.
 *
 * Build: cc -T1 -Otax -o vmmouse vmmouse.c -l photon3r  (-T1: I/O privilege)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <Ph.h>

#define VMW_MAGIC       0x564D5868UL
#define VMW_PORT        0x5658
#define VMW_GETVERSION  10
#define VMM_DATA        39
#define VMM_STATUS      40
#define VMM_COMMAND     41

#define VMM_READ_ID     0x45414552UL
#define VMM_DISABLE     0x000000f5UL
#define VMM_REQ_ABS     0x53424152UL
#define VMM_VERSION     0x3442554aUL

#define VMM_LEFT        0x20
#define VMM_RIGHT       0x10
#define VMM_MIDDLE      0x08
#define VMM_RELATIVE    0x00010000UL

/* in eax,dx with eax = magic, ebx = arg, ecx = command */
unsigned long vmw_call(unsigned long magic, unsigned long arg,
                       unsigned long cmd, unsigned long port);
#pragma aux vmw_call = \
    "in eax, dx" \
    parm [eax] [ebx] [ecx] [edx] \
    value [eax] \
    modify exact [eax ebx ecx edx];

/* VMM_DATA for 4 words: they come back in eax, ebx, ecx, edx */
void vmw_data4(unsigned long *out);
#pragma aux vmw_data4 = \
    "mov eax, 564D5868h" \
    "mov ebx, 4" \
    "mov ecx, 39" \
    "mov edx, 5658h" \
    "in eax, dx" \
    "mov [edi], eax" \
    "mov [edi+4], ebx" \
    "mov [edi+8], ecx" \
    "mov [edi+12], edx" \
    parm [edi] \
    modify exact [eax ebx ecx edx];

static int verbose;
static int ig = 1;                      /* Photon input group */
static PhRect_t screen;                 /* its graphics rectangle */

/* --- the VMware mouse ----------------------------------------------- */

static int vmm_present(void)
{
    unsigned long v;

    v = vmw_call(VMW_MAGIC, ~VMW_MAGIC, VMW_GETVERSION, VMW_PORT);
    return v != 0xffffffffUL && v != VMW_MAGIC;
}

static int vmm_enable(void)
{
    unsigned long st = 0, id;
    int tries;

    vmw_call(VMW_MAGIC, VMM_READ_ID, VMM_COMMAND, VMW_PORT);
    for (tries = 0; tries < 100; tries++) {
        st = vmw_call(VMW_MAGIC, 0, VMM_STATUS, VMW_PORT);
        if ((st & 0xffff0000UL) == 0xffff0000UL)
            return -1;
        if ((st & 0xffff) >= 1)
            break;
        delay(10);
    }
    if ((st & 0xffff) < 1)
        return -1;
    id = vmw_call(VMW_MAGIC, 1, VMM_DATA, VMW_PORT);
    if (id != VMM_VERSION)
        return -1;
    vmw_call(VMW_MAGIC, VMM_REQ_ABS, VMM_COMMAND, VMW_PORT);
    return 0;
}

static void vmm_disable(void)
{
    vmw_call(VMW_MAGIC, VMM_DISABLE, VMM_COMMAND, VMW_PORT);
}

/* --- Photon --------------------------------------------------------- */

static int ph_attach(void)
{
    static struct _Ph_ctrl *ph;

    if (ph != NULL) {
        PhDetach(ph);
        ph = NULL;
    }
    ph = PhAttach(NULL, NULL);
    return ph != NULL ? 0 : -1;
}

/*
 * The rectangle of the graphics driver. A phditto (or Phindows) session
 * adds a graphics region of its own to the input group, from a phrelay, and
 * PhWindowQueryVisible() may give that one instead. A relay region also
 * takes pointer and keyboard events; the driver's region does not.
 */
static int driver_rect(PhRect_t *r)
{
    PhRid_t rids[32];
    PhRegion_t reg;
    PhRect_t rect;
    int n, i;

    n = PhQueryRids(0, 0, ig, Ph_GRAFX_REGION, 0, 0, NULL, rids, 32);
    for (i = 0; i < n; i++) {
        if (PhRegionQuery(rids[i], &reg, &rect, NULL, 0) == -1 ||
            (reg.flags & (Ph_PTR_REGION | Ph_KBD_REGION)))
            continue;
        r->ul.x = reg.origin.x + rect.ul.x;
        r->ul.y = reg.origin.y + rect.ul.y;
        r->lr.x = reg.origin.x + rect.lr.x;
        r->lr.y = reg.origin.y + rect.lr.y;
        return 0;
    }
    return -1;
}

static int ph_screen(void)
{
    PhRect_t r;

    if (driver_rect(&r) == -1 &&
        PhWindowQueryVisible(Ph_QUERY_GRAPHICS, 0, ig, &r) == -1) {
        if (verbose)
            fprintf(stderr, "vmmouse: PhWindowQueryVisible: %s\n",
                    strerror(errno));
        return -1;
    }
    if (verbose && memcmp(&r, &screen, sizeof r))
        fprintf(stderr, "vmmouse: screen %d,%d-%d,%d\n",
                r.ul.x, r.ul.y, r.lr.x, r.lr.y);
    screen = r;
    return 0;
}

/*
 * A pointer region in the input group, so that phin -TP finds a pointer.
 * It senses and stops no events. It goes away with the Photon channel.
 */
static int ph_region(void)
{
    PhRegion_t reg;
    PhRect_t rect;
    PhRid_t igr, rid;

    memset(&reg, 0, sizeof reg);
    reg.parent = Ph_ROOT_RID;
    if (PhQueryRids(0, 0, ig, Ph_INPUTGROUP_REGION, 0, 0, NULL, &igr, 1) == 1)
        reg.parent = igr;
    reg.flags = Ph_PTR_REGION;
    reg.input_group = ig;
    rect = screen;
    rid = PhRegionOpen(Ph_REGION_PARENT | Ph_REGION_FLAGS |
                       Ph_REGION_INPUT_GROUP | Ph_REGION_ORIGIN |
                       Ph_REGION_RECT | Ph_REGION_EV_SENSE |
                       Ph_REGION_EV_OPAQUE, &reg, &rect, NULL);
    if (rid == 0 || rid == (PhRid_t)-1) {
        if (verbose)
            fprintf(stderr, "vmmouse: PhRegionOpen: %s\n", strerror(errno));
        return -1;
    }
    if (verbose)
        fprintf(stderr, "vmmouse: pointer region %ld in %ld\n",
                (long)rid, (long)reg.parent);
    return 0;
}

/* a raw pointer event, as Input and PhMoveCursorAbs() send it */
static int ph_pointer(int x, int y, int z, unsigned short buttons)
{
    PhEvent_t ev;
    PhRect_t rect;
    PhRawPtrEvent_t raw;

    memset(&ev, 0, sizeof ev);
    memset(&raw, 0, sizeof raw);
    ev.type = Ph_EV_RAW;
    ev.subtype = Ph_EV_RAW_PTR;
    ev.emitter.rid = Ph_DEV_RID;
    ev.input_group = ig;
    ev.flags = Ph_EVENT_INCLUSIVE;
    ev.num_rects = 1;
    ev.data_len = sizeof raw;
    rect.ul.x = rect.lr.x = x;
    rect.ul.y = rect.lr.y = y;
    raw.button_state = buttons;
    raw.flags = z ? Ph_PTR_FLAG_Z_REL : Ph_PTR_FLAG_Z_NONE;
    raw.num_coord = 1;
    raw.coord[0].x = x;
    raw.coord[0].y = y;
    raw.coord[0].z = z;
    return PhEventEmit(&ev, &rect, &raw);
}

/* --- main loop ------------------------------------------------------ */

static void quit(int sig)
{
    vmm_disable();
    exit(0);
}

static void poll_mouse(void)
{
    static unsigned short last_b = 0xffff;
    static int last_x = -1, last_y = -1;
    unsigned long st, w[4];
    unsigned short b;
    int x, y, z, guard = 0;
    long w1, h1;

    while (guard++ < 64) {
        st = vmw_call(VMW_MAGIC, 0, VMM_STATUS, VMW_PORT);
        if ((st & 0xffff0000UL) == 0xffff0000UL) {
            /* the mouse was reset (a VM reset, or the PS/2 driver) */
            if (vmm_enable() < 0)
                return;
            continue;
        }
        if ((st & 0xffff) < 4)
            return;
        vmw_data4(w);
        if (w[0] & VMM_RELATIVE) {
            vmw_call(VMW_MAGIC, VMM_REQ_ABS, VMM_COMMAND, VMW_PORT);
            continue;
        }
        b = 0;
        if (w[0] & VMM_LEFT)   b |= Ph_BUTTON_SELECT;
        if (w[0] & VMM_MIDDLE) b |= Ph_BUTTON_ADJUST;
        if (w[0] & VMM_RIGHT)  b |= Ph_BUTTON_MENU;
        w1 = screen.lr.x - screen.ul.x;
        h1 = screen.lr.y - screen.ul.y;
        x = screen.ul.x + (int)(((long)(w[1] & 0xffff) * w1 + 0x7fff) / 0xffffL);
        y = screen.ul.y + (int)(((long)(w[2] & 0xffff) * h1 + 0x7fff) / 0xffffL);
        z = (signed char)w[3];
        if (b == last_b && x == last_x && y == last_y && !z)
            continue;
        if (verbose > 1)
            fprintf(stderr, "vmmouse: %d,%d z %d buttons %x\n", x, y, z, b);
        /*
         * PhEventEmit() can say -1 (ENOMSG) for an event that was given;
         * a Photon that went away shows in ph_screen().
         */
        if (ph_pointer(x, y, z, b) == -1 && errno != ENOMSG && verbose)
            fprintf(stderr, "vmmouse: PhEventEmit: %s\n", strerror(errno));
        last_b = b;
        last_x = x;
        last_y = y;
    }
}

int main(int argc, char *argv[])
{
    int probe = 0, c, ms = 10, ticks = 0;

    while ((c = getopt(argc, argv, "g:p:qv")) != -1) {
        switch (c) {
        case 'g': ig = atoi(optarg); break;
        case 'p': ms = atoi(optarg); break;
        case 'q': probe = 1; break;
        case 'v': verbose++; break;
        default:
            fprintf(stderr,
                "use: vmmouse [-q] [-v] [-g input_group] [-p poll_ms]\n"
                " -q  only check for the VMware mouse (exit 0 if there)\n");
            return 1;
        }
    }

    if (!vmm_present()) {
        if (!probe)
            fprintf(stderr, "vmmouse: no VMware backdoor\n");
        return 1;
    }
    if (vmm_enable() < 0) {
        if (!probe)
            fprintf(stderr, "vmmouse: the VMware mouse does not answer\n");
        return 1;
    }
    if (probe) {
        vmm_disable();
        return 0;
    }

    signal(SIGTERM, quit);
    signal(SIGINT, quit);
    signal(SIGHUP, quit);

    for (;;) {
        /* wait for Photon */
        while (ph_attach() == -1 || ph_screen() == -1)
            sleep(1);
        ph_region();
        if (verbose)
            fprintf(stderr, "vmmouse: attached to Photon\n");
        for (;;) {
            poll_mouse();
            if (++ticks * ms >= 1000) {     /* the mode may change */
                ticks = 0;
                if (ph_screen() == -1)
                    break;
            }
            delay(ms);
        }
        if (verbose)
            fprintf(stderr, "vmmouse: lost Photon\n");
        sleep(1);
    }
}
