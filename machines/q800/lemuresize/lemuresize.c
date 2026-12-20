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
#define kScreenActive 15

#define JGNEFilter (*(void **)0x29A)

/* The card's Status call: see hw/display/nubus-lemufb.c */
#define kLemuResizeStatus 0x4c52    /* 'LR' */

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

#define STUB(sym) (stub + ((sym) - sys_stub))

/* Runs in whatever process calls GetNextEvent: uses no A5 globals */
void gne_filter(EventRecord *ev)
{
    ProcessSerialNumber cur, front;
    Boolean same;
    unsigned long depth;
    Handle state;

    if (!pending || busy || ev->what != nullEvent) {
        return;
    }
    if (GetCurrentProcess(&cur) != noErr ||
        GetFrontProcess_(&front) != noErr ||
        SameProcess(&cur, &front, &same) != noErr || !same) {
        return;
    }
    busy = true;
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

/* Ask each LEMU screen whether it should change: give the filter a switch */
static void poll(void)
{
    GDHandle gd;

    for (gd = GetDeviceList(); gd; gd = GetNextDevice(gd)) {
        LemuResizeRec rec;

        if (!TestDeviceAttribute(gd, kScreenDevice) ||
            !TestDeviceAttribute(gd, kScreenActive) ||
            lemu_status(gd, &rec) != noErr || !rec.mode) {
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
    if (Gestalt('dplv', &dm) != noErr || !install_filter()) {
        return 0;   /* no Display Manager */
    }
    AEInstallEventHandler(kCoreEventClass, kAEQuitApplication,
                          NewAEEventHandlerUPP(do_quit), 0, false);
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
