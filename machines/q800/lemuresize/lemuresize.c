/*
 * LEMU Resize: the Mac screen follows the size of the host window.
 *
 * A background-only application (type 'appe') for Mac OS 7.5.3 and later,
 * in the Extensions folder. With the LEMU NuBus frame buffer
 * (-device nubus-lemufb,resize=on), QEMU tells the card the size of the
 * host window. Twice a second this asks the card, with a Status call to
 * its driver, whether the screen should change. If so, the card has made
 * a screen mode of that size, and the screen switches to it with the
 * Display Manager, as the Monitors control panel does.
 *
 * The Display Manager redraws the menu bar and the windows for the process
 * that calls it. So the switch is made in the front process, as Monitors
 * runs in the Finder: a GetNextEvent filter (jGNEFilter) does it when the
 * front process gets a null event. A stub in the system heap calls the
 * filter; at quit it stops calling it, so the stub can stay in the chain.
 *
 * Without the Display Manager (A/UX 3.1.1, whose Toolbox is System 7.0.1;
 * System 7.0 and 7.1) the card gives the mode in use the new size in place,
 * and the filter sets the depth again (SetDepth), which reads the size from
 * the card's ROM. That goes through the card's registers, not its driver:
 * A/UX's kernel passes only the Control and Status calls it knows. Then the
 * filter does what the Display Manager would do: the desktop region, the
 * cursor's limits, the screen's ports, QuickDraw's screenBits, the menu
 * bar, and on A/UX the kernel's cursor; then it draws the desktop and the
 * windows again. Each other process gets its screenBits and menu bar when
 * it next calls GetNextEvent. On A/UX this is LemuResizeAUX (type 'APPL',
 * in Startup Items): A/UX starts no 'appe'.
 *
 * Without the Display Manager the Toolbox also starts the card in grays when
 * the 'scrn' resource doesn't describe it at its start size (no entry for
 * it, or Monitors saved it at another size): then LEMU Resize switches it
 * to colour. A screen set up from 'scrn' stays as Monitors left it.
 *
 * Build: build.sh (Retro68 in Docker).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <Quickdraw.h>
#include <Events.h>
#include <Devices.h>
#include <Gestalt.h>
#include <AppleEvents.h>
#include <Processes.h>
#include <Memory.h>
#include <string.h>

/* GDevice attribute bits (Quickdraw.h) */
#define kScreenDevice 13
#define kRAMInit      10    /* gdFlags: set up from the 'scrn' resource */
#define kScreenActive 15
#define kDevType      0     /* gdFlags: colour (1) or grays (0) */

#define JGNEFilter (*(void **)0x29A)

/* The card's Status call: see hw/display/nubus-lemufb.c */
#define kLemuResizeStatus 0x4c52    /* 'LR' */

/* The card's registers, at 0xF00000 in its slot */
#define LFB_REGS     0x00F00000
#define LFB_ID       0x00   /* 'LMFB' */
#define LFB_SIZE     0x1c   /* width << 16 | height */
#define LFB_WANT     0x20   /* ... the size it should have, or 0 */
#define LFB_INPLACE  0x24   /* write: the mode in use takes it */
#define LFB_REG(base, r) (*(volatile unsigned long *)((base) + (r)))

/* AuxDCE: the card's slot, its sResource and its base address */
#define DCE_SLOT(dce)    (((unsigned char *)(dce))[40])
#define DCE_SLOTID(dce)  (((unsigned char *)(dce))[41])
#define DCE_DEVBASE(dce) (*(unsigned long *)((char *)(dce) + 42))

/* Low memory */
#define LM_SCREENROW  (*(short *)0x106)
#define LM_SCRNBASE   (*(Ptr *)0x824)
#define LM_CRSRPIN    (*(Rect *)0x834)
#define LM_MAINDEVICE (*(GDHandle *)0x8A4)
#define LM_WINDOWLIST (*(WindowPeek *)0x9D6)
#define LM_WMGRPORT   (*(GrafPtr *)0x9DE)
#define LM_GRAYRGN    (*(RgnHandle *)0x9EE)
#define LM_WMGRCPORT  (*(CGrafPtr *)0xD2C)
#define LM_CURRENTA5  (*(Ptr *)0x904)
#define LM_UTABLEBASE (*(DCtlHandle **)0x11C)
#define LM_MMU32BIT   (*(unsigned char *)0xCB2)
#define LM_APPLZONE   (*(Ptr *)0x2AA)
#define LM_PORTLIST   (*(short ***)0xD66)   /* count, then the ports */
#define LM_MBARHEIGHT (*(short *)0xBAA)

/*
 * A/UX: the kernel draws the cursor from a page it shares with the
 * Toolbox, at 0x3000 (struct ui_interface, <sys/uinter.h>). The Toolbox
 * sets its screen sizes only when the depth changes, from these.
 */
#define AUX_UI        ((volatile unsigned long *)0x3000)
#define AUX_UI_SMX    4     /* row size in pixels */
#define AUX_UI_SMY    5
#define AUX_UI_SSX    6     /* visible size */
#define AUX_UI_SSY    7
#define LM_CRSRROW    (*(short *)0x8AC)
#define LM_CRSRSCRW   (*(short *)0xC20)
#define LM_CRSRSCRH   (*(short *)0xC22)
#define LM_CRSRDEPTH  (*(short *)0xD60)

typedef struct {
    unsigned long seq;      /* window sizes QEMU has sent */
    unsigned long mode;     /* the Display Manager mode to switch to, or 0 */
    unsigned long depth;    /* its depth mode */
    unsigned short width;
    unsigned short height;
} LemuResizeRec;

/* The Display Manager (Displays.h): _DisplayDispatch */
pascal OSErr DMBeginConfigureDisplays(Handle *displayState)
    = { 0x303C, 0x0206, 0xABEB };
pascal OSErr DMEndConfigureDisplays(Handle displayState)
    = { 0x303C, 0x0207, 0xABEB };
pascal OSErr DMSetDisplayMode(GDHandle theDevice, unsigned long mode,
                              unsigned long *depthMode, unsigned long reserved,
                              Handle displayState)
    = { 0x303C, 0x0A11, 0xABEB };

/* Not in Retro68's interfaces (Processes.h, OSUtils.h) */
pascal OSErr GetFrontProcess_(ProcessSerialNumber *psn)
    = { 0x70FF, 0x2F00, 0x3F3C, 0x0039, 0xA88F };
pascal void FlushInstructionCache_(void) = { 0x7001, 0xA098 };

/*
 * The stub in the system heap: calls the filter while enabled, then the
 * filter that was there before. Position-independent, copied as bytes.
 * The filter: saves the registers, calls gne_filter(event), goes on to
 * the old filter.
 */
extern char sys_stub[], sys_stub_end[], sys_old[], sys_target[], sys_on[],
    sys_rts[];
void gne_stub(void);
void *old_filter;

asm(
    "   .text\n"
    "   .even\n"
    "sys_stub:\n"
    "   btst    #0,(sys_on,%pc)\n"
    "   beq.s   1f\n"
    "   move.l  (sys_target,%pc),-(%sp)\n"
    "   rts\n"
    "1: move.l  (sys_old,%pc),-(%sp)\n"
    "sys_rts:\n"
    "   rts\n"
    "sys_old:    .long 0\n"
    "sys_target: .long 0\n"
    "sys_on:     .byte 0\n"
    "   .even\n"
    "sys_stub_end:\n"
    "\n"
    "gne_stub:\n"
    "   movem.l %d0-%d2/%a0-%a2,-(%sp)\n"
    "   move.l  %a1,-(%sp)\n"
    "   jsr     gne_filter\n"
    "   addq.l  #4,%sp\n"
    "   movem.l (%sp)+,%d0-%d2/%a0-%a2\n"
    "   move.l  old_filter,-(%sp)\n"
    "   rts\n");

static char *stub;          /* the copy in the system heap */
static Boolean quit;

/* A switch for the filter to make: set by main, cleared by the filter */
static volatile Boolean pending, busy;
static GDHandle sw_gd;
static unsigned long sw_mode, sw_depth;
static Boolean in_place;    /* no Display Manager */
static Boolean is_aux;      /* A/UX's Toolbox */
static Boolean resized;     /* a size changed in place */
static Boolean sw_color;    /* the switch is to colour, not to a size */

static unsigned long sw_regs;   /* the card's registers, for the filter */
static void in_place_switch(GDHandle gd, unsigned long regs);
static Boolean fix_qd_globals(void);
static void fix_menu_bar(Boolean draw);
static void color_switch(GDHandle gd);

#define STUB(sym) (stub + ((sym) - sys_stub))

/* Whether the process that runs this is the front one */
static Boolean in_front(void)
{
    ProcessSerialNumber cur, front;
    Boolean same;

    return GetCurrentProcess(&cur) == noErr &&
           GetFrontProcess_(&front) == noErr &&
           SameProcess(&cur, &front, &same) == noErr && same;
}

/*
 * Whether the front window covers all of the screen below the menu bar, as
 * MachTen's X11 (XMachTen) and some games do. They draw into the screen
 * with the size it had when they started, so a switch would scramble them:
 * it waits until such a window is gone. Zoomed windows leave a margin.
 */
static Boolean full_screen_window(GDHandle gd)
{
    WindowPeek w = (WindowPeek)FrontWindow();
    Rect s = (**gd).gdRect, b;

    if (!w || !w->visible || !w->strucRgn || !*w->strucRgn) {
        return false;
    }
    if (gd == LM_MAINDEVICE) {
        s.top += LM_MBARHEIGHT;
    }
    b = (**w->strucRgn).rgnBBox;
    return b.left <= s.left && b.top <= s.top &&
           b.right >= s.right && b.bottom >= s.bottom;
}

/* Runs in whatever process calls GetNextEvent: uses no A5 globals */
void gne_filter(EventRecord *ev)
{
    unsigned long depth;
    Handle state;

    if (busy) {
        return;
    }
    if (resized && fix_qd_globals()) {
        /* This process missed a size change: it gets it now */
        busy = true;
        fix_menu_bar(in_front());
        busy = false;
    }
    if (!pending || ev->what != nullEvent || !in_front()) {
        return;
    }
    if (!in_place && full_screen_window(sw_gd)) {
        return;     /* the switch stays pending: the card offered it once */
    }
    busy = true;
    if (in_place) {
        if (sw_color) {
            color_switch(sw_gd);
            sw_color = false;
        } else {
            in_place_switch(sw_gd, sw_regs);
        }
        pending = false;
        busy = false;
        return;
    }
    depth = sw_depth;   /* the same depth: see the card */
    if (DMBeginConfigureDisplays(&state) == noErr) {
        DMSetDisplayMode(sw_gd, sw_mode, &depth, 0, state);
        DMEndConfigureDisplays(state);
    }
    pending = false;
    busy = false;
}

static Boolean install_filter(void)
{
    long len = sys_stub_end - sys_stub;

    stub = NewPtrSys(len);
    if (!stub) {
        return false;
    }
    BlockMoveData(sys_stub, stub, len);
    old_filter = JGNEFilter ? JGNEFilter : (void *)STUB(sys_rts);
    *(void **)STUB(sys_old) = old_filter;
    *(void **)STUB(sys_target) = (void *)gne_stub;
    *STUB(sys_on) = 1;
    FlushInstructionCache_();
    JGNEFilter = stub;
    return true;
}

static pascal OSErr do_quit(const AppleEvent *ev, AppleEvent *reply,
                            long refcon)
{
    quit = true;
    return noErr;
}

static OSErr lemu_status(GDHandle gd, LemuResizeRec *rec)
{
    CntrlParam pb;

    memset(&pb, 0, sizeof(pb));
    memset(rec, 0, sizeof(*rec));
    pb.ioCRefNum = (**gd).gdRefNum;
    pb.csCode = kLemuResizeStatus;
    *(Ptr *)pb.csParam = (Ptr)rec;
    return PBStatusSync((ParmBlkPtr)&pb);
}

/*
 * Whether the card in this slot (its base address) is the LEMU card: its
 * declaration ROM, at the top of the slot, holds the driver's name. Read
 * directly: A/UX's Toolbox can't take Slot Manager calls (a bad F-line).
 */
static Boolean lemu_card(unsigned long base)
{
    static const char want[] = ".Display_Video_LEMU_FB";
    const unsigned char *top = (const unsigned char *)(base | 0x00ffffff) + 1;
    unsigned long len = *(const unsigned long *)(top - 16);
    const unsigned char *p;

    if (top[-1] != 0x0f ||                          /* fhByteLanes */
        *(const unsigned long *)(top - 6) != 0x5a932bc7 ||  /* fhTstPat */
        len < sizeof(want) || len > 0x10000) {
        return false;
    }
    for (p = top - len; p <= top - sizeof(want); p++) {
        if (*p == '.' && memcmp(p, want, sizeof(want) - 1) == 0) {
            return true;
        }
    }
    return false;
}

/* The registers of a screen on the LEMU card, in 32-bit mode; or 0 */
static unsigned long lemu_regs(GDHandle gd)
{
    static GDHandle seen;
    static unsigned long seen_regs;
    DCtlHandle dce = LM_UTABLEBASE[-((**gd).gdRefNum + 1)];
    unsigned long base;

    if (gd == seen) {
        return seen_regs;
    }
    if (!dce || !*dce || LM_MMU32BIT != 1) {
        return 0;
    }
    base = DCE_DEVBASE(*dce) & 0xff000000;
    if (DCE_SLOT(*dce) < 9 || DCE_SLOT(*dce) > 14 ||
        base != (0xf0000000 | (unsigned long)DCE_SLOT(*dce) << 24)) {
        return 0;
    }
    seen = gd;
    seen_regs = lemu_card(base) &&
                LFB_REG(base | LFB_REGS, LFB_ID) == 0x4c4d4642 ?
                base | LFB_REGS : 0;
    return seen_regs;
}

/* The desktop: the screens' rectangles with round corners */
static void make_gray_rgn(void)
{
    RgnHandle one = NewRgn();
    GDHandle gd;
    GrafPtr save;

    GetPort(&save);
    SetPort(LM_WMGRPORT);
    SetEmptyRgn(LM_GRAYRGN);
    for (gd = GetDeviceList(); gd; gd = GetNextDevice(gd)) {
        if (!TestDeviceAttribute(gd, kScreenDevice) ||
            !TestDeviceAttribute(gd, kScreenActive)) {
            continue;
        }
        OpenRgn();
        FrameRoundRect(&(**gd).gdRect, 16, 16);
        CloseRgn(one);
        UnionRgn(LM_GRAYRGN, one, LM_GRAYRGN);
    }
    DisposeRgn(one);
    SetPort(save);
}

/* A window whose title bar is off the screen comes back on it */
static void windows_on_screen(const Rect *r)
{
    WindowPeek w;

    for (w = LM_WINDOWLIST; w; w = w->nextWindow) {
        Rect b = (**w->strucRgn).rgnBBox;
        short h = b.left, v = b.top;

        if (!w->visible) {
            continue;
        }
        if (h > r->right - 64) {
            h = r->right - 64;
        }
        if (v > r->bottom - 32) {
            v = r->bottom - 32;
        }
        if (h != b.left || v != b.top) {
            /* MoveWindow takes the content's place */
            GrafPtr save;
            Point p = { 0, 0 };

            GetPort(&save);
            SetPort((GrafPtr)w);
            LocalToGlobal(&p);
            SetPort(save);
            MoveWindow((WindowPtr)w, p.h + h - b.left, p.v + v - b.top,
                       false);
        }
    }
}

/*
 * This process's QuickDraw globals: screenBits gets the main screen's
 * size. Each process has its own; false if it had it already.
 */
static Boolean fix_qd_globals(void)
{
    GDHandle gd = LM_MAINDEVICE;
    Ptr a5 = LM_CURRENTA5, p;
    PixMapHandle pm;
    BitMap *sb;
    Rect *r;
    short row;

    if (!gd || !a5 || ((long)a5 & 1)) {
        return false;
    }
    p = *(Ptr *)a5;                 /* &qd.thePort, if it has QuickDraw */
    if (((long)p & 1) || p <= LM_APPLZONE || p >= a5) {
        return false;
    }
    sb = (BitMap *)(p - 122);       /* qd.screenBits */
    pm = (**gd).gdPMap;
    r = &(**gd).gdRect;
    row = (**pm).rowBytes & 0x3fff;
    if (sb->baseAddr != (**pm).baseAddr || sb->bounds.top || sb->bounds.left ||
        (EqualRect(&sb->bounds, r) && sb->rowBytes == row)) {
        return false;
    }
    sb->rowBytes = row;
    sb->bounds = *r;
    return true;
}

/* The ports on the screen (of every process) get its new size */
static void fix_ports(Ptr base, short w, short h)
{
    short **list = LM_PORTLIST;
    GrafPtr *ports;
    short i;

    if (!list || !*list) {
        return;
    }
    ports = (GrafPtr *)(*list + 1);
    for (i = 0; i < **list; i++) {
        GrafPtr port = ports[i];
        BitMap *bm = port ? &port->portBits : NULL;

        if (bm && (bm->rowBytes & 0xc000) == 0xc000) {
            PixMapHandle pm = ((CGrafPtr)port)->portPixMap;

            bm = pm && *pm ? (BitMap *)*pm : NULL;  /* same first fields */
        }
        if (bm && bm->baseAddr == base) {
            bm->bounds.right = bm->bounds.left + w;
            bm->bounds.bottom = bm->bounds.top + h;
        }
    }
}

/* A/UX: the kernel's cursor gets the screen's new size */
static void fix_aux_cursor(void)
{
    volatile unsigned long *ui = AUX_UI;

    if (!is_aux || LM_CRSRDEPTH <= 0 || ui[AUX_UI_SMY] != ui[AUX_UI_SSY] ||
        ui[AUX_UI_SSX] > 8192 || ui[AUX_UI_SSY] > 8192) {
        return;
    }
    ui[AUX_UI_SMX] = LM_CRSRROW * 8 / LM_CRSRDEPTH;
    ui[AUX_UI_SMY] = LM_CRSRSCRH;
    ui[AUX_UI_SSX] = LM_CRSRSCRW;
    ui[AUX_UI_SSY] = LM_CRSRSCRH;
}

/* The menu bar: the menus at the right (Help, Application) move */
static void fix_menu_bar(Boolean draw)
{
    Handle list = GetMenuBar();

    if (list) {
        SetMenuBar(list);
        DisposeHandle(list);
    }
    if (draw) {
        DrawMenuBar();
    }
}

/*
 * The card gives the mode in use the new size; SetDepth reads it from the
 * ROM. Runs in the front process, as gne_filter.
 */
static void in_place_switch(GDHandle gd, unsigned long regs)
{
    short mode = (**gd).gdMode;
    Rect *r = &(**gd).gdRect;
    unsigned long size;
    short w, h, ram_init;

    LFB_REG(regs, LFB_INPLACE) = 1;
    size = LFB_REG(regs, LFB_SIZE);
    w = size >> 16;
    h = size & 0xffff;
    if (r->right - r->left == w && r->bottom - r->top == h) {
        return;
    }
    /*
     * A device set up from the 'scrn' resource (Monitors writes one) keeps
     * its gdRect through SetDepth: SetDepth sees a plain one
     */
    ram_init = (**gd).gdFlags & (1 << kRAMInit);
    (**gd).gdFlags &= ~(1 << kRAMInit);
    SetDepth(gd, mode, 0, 0);
    if (r->right - r->left != w || r->bottom - r->top != h) {
        /* QuickDraw took it for no change: tell it another mode was set */
        (**gd).gdMode = mode == 0x80 ? 0x81 : 0x80;
        SetDepth(gd, mode, 0, 0);
    }
    (**gd).gdFlags |= ram_init;
    if (gd == LM_MAINDEVICE) {
        PixMapHandle pm = (**gd).gdPMap;
        CGrafPtr cp = LM_WMGRCPORT;
        GrafPtr wp = LM_WMGRPORT;

        LM_SCRNBASE = (**pm).baseAddr;
        LM_SCREENROW = (**pm).rowBytes & 0x3fff;
        LM_CRSRPIN = *r;
        fix_qd_globals();
        fix_ports((**pm).baseAddr, w, h);
        fix_aux_cursor();
        wp->portRect = *r;
        RectRgn(wp->visRgn, r);
        if (cp) {
            cp->portRect = *r;
            RectRgn(cp->visRgn, r);
        }
        resized = true;
    }
    make_gray_rgn();
    windows_on_screen(r);
    PaintOne(NULL, LM_GRAYRGN);
    PaintBehind(LM_WINDOWLIST, LM_GRAYRGN);
    CalcVisBehind(LM_WINDOWLIST, LM_GRAYRGN);
    fix_menu_bar(true);
}

/* The screen in colour, as Monitors' Colors button. Runs as gne_filter */
static void color_switch(GDHandle gd)
{
    short mode = (**gd).gdMode;

    SetDepth(gd, mode, 1 << kDevType, 1 << kDevType);
    if (!TestDeviceAttribute(gd, kDevType)) {
        /* QuickDraw took it for no change: tell it another mode was set */
        (**gd).gdMode = mode == 0x80 ? 0x81 : 0x80;
        SetDepth(gd, mode, 1 << kDevType, 1 << kDevType);
    }
    PaintOne(NULL, LM_GRAYRGN);
    PaintBehind(LM_WINDOWLIST, LM_GRAYRGN);
    CalcVisBehind(LM_WINDOWLIST, LM_GRAYRGN);
    fix_menu_bar(true);
}

/*
 * Without the Display Manager the Toolbox starts the card in grays when the
 * 'scrn' resource doesn't describe it at its start size: switch it to
 * colour. A screen set up from 'scrn' (kRAMInit) stays as Monitors left it.
 */
static void start_in_color(void)
{
    GDHandle gd;

    for (gd = GetDeviceList(); gd; gd = GetNextDevice(gd)) {
        if (!TestDeviceAttribute(gd, kScreenDevice) ||
            !TestDeviceAttribute(gd, kScreenActive) ||
            TestDeviceAttribute(gd, kDevType) ||
            TestDeviceAttribute(gd, kRAMInit) ||
            (**gd).gdMode == 0x80 || !lemu_regs(gd)) {
            continue;   /* in colour, from 'scrn', black and white, other */
        }
        sw_gd = gd;
        sw_color = true;
        pending = true;
        return;
    }
}

/* Ask each LEMU screen whether it should change: give the filter a switch */
static void poll(void)
{
    GDHandle gd;

    for (gd = GetDeviceList(); gd; gd = GetNextDevice(gd)) {
        LemuResizeRec rec;
        unsigned long regs, want;

        if (!TestDeviceAttribute(gd, kScreenDevice) ||
            !TestDeviceAttribute(gd, kScreenActive)) {
            continue;
        }
        if (in_place) {
            regs = lemu_regs(gd);
            want = regs ? LFB_REG(regs, LFB_WANT) : 0;
            if (want && want != LFB_REG(regs, LFB_SIZE)) {
                sw_gd = gd;
                sw_regs = regs;
                pending = true;
                return;
            }
            continue;
        }
        if (lemu_status(gd, &rec) != noErr || !rec.mode) {
            continue;
        }
        sw_gd = gd;
        sw_mode = rec.mode;
        sw_depth = rec.depth;
        pending = true;
        return;
    }
}

int main(void)
{
    long dm;
    EventRecord ev;

    InitGraf(&qd.thePort);
    in_place = Gestalt('dplv', &dm) != noErr;
    is_aux = Gestalt('a/ux', &dm) == noErr;
    if (!install_filter()) {
        return 0;
    }
    AEInstallEventHandler(kCoreEventClass, kAEQuitApplication,
                          NewAEEventHandlerUPP(do_quit), 0, false);
    if (in_place) {
        start_in_color();
    }
    while (!quit) {
        if (WaitNextEvent(everyEvent, &ev, 30, NULL) &&
            ev.what == kHighLevelEvent) {
            AEProcessAppleEvent(&ev);
            continue;
        }
        if (!pending) {
            poll();
        }
    }
    *STUB(sys_on) = 0;  /* the stub stays, and calls only the old filter */
    while (busy) {
    }
    return 0;
}
