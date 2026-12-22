/*
 * Run in 256 Colors: start a game that needs 256 colours from any depth.
 *
 * Some games, such as Pirates! Gold, quit with no message when the screen
 * is in thousands or millions of colours. Run in 256 Colors sets the main
 * screen to 256 colours, starts the game and waits for it to quit, then
 * sets the depth back. Its 'STR ' 129 can name another depth in bits
 * (1, 2, 4, 16 or 32): 4 for a game that needs 16 colours.
 *
 * The game is the application dropped on Run in 256 Colors, or, on a
 * double-click, the application named in its 'STR ' 128 resource, in the
 * same folder (Pirates! Gold by default). Rename it as you like.
 *
 * The Display Manager redraws the windows of the process that changes the
 * depth, so both changes are made while this program is the front process.
 * At Shut Down or Restart it gets a quit event: then it sets the depth back
 * at once and quits, so that the shut down does not wait for it.
 *
 * Build: build.sh (Retro68 in Docker).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <Quickdraw.h>
#include <Events.h>
#include <Fonts.h>
#include <Windows.h>
#include <Menus.h>
#include <TextEdit.h>
#include <Dialogs.h>
#include <AppleEvents.h>
#include <Processes.h>
#include <Resources.h>
#include <Files.h>
#include <string.h>

/* Not in Retro68's Multiversal Interfaces */
#ifndef gdDevType
#define gdDevType 0
#endif
#ifndef launchNoFileFlags
#define launchNoFileFlags 0x0800
#endif
pascal OSErr GetFrontProcess(ProcessSerialNumber *psn)
    M68K_INLINE(0x70FF, 0x2F00, 0x3F3C, 0x0039, 0xA88F);

#define COLOR (1 << gdDevType)

static FSSpec target;
static short depth = 8;
static Boolean have_target, got_event, quit_req;

static pascal OSErr do_oapp(const AppleEvent *ae, AppleEvent *reply, long ref)
{
    got_event = true;
    return noErr;
}

static pascal OSErr do_odoc(const AppleEvent *ae, AppleEvent *reply, long ref)
{
    AEDescList list;
    AEKeyword kw;
    DescType type;
    Size size;
    FInfo fi;

    got_event = true;
    if (AEGetParamDesc((AppleEvent *)ae, keyDirectObject, typeAEList, &list) != noErr) {
        return noErr;
    }
    if (AEGetNthPtr(&list, 1, typeFSS, &kw, &type, &target, sizeof(target),
                    &size) == noErr &&
        FSpGetFInfo(&target, &fi) == noErr && fi.fdType == 'APPL') {
        have_target = true;
    }
    AEDisposeDesc(&list);
    return noErr;
}

static pascal OSErr do_quit(const AppleEvent *ae, AppleEvent *reply, long ref)
{
    got_event = true;
    quit_req = true;
    return noErr;
}

/* The application named in 'STR ' 128, in this program's folder */
static Boolean default_target(void)
{
    ProcessSerialNumber me;
    ProcessInfoRec info;
    FSSpec self;
    StringHandle name;
    Str255 n;

    name = GetString(128);
    if (!name) {
        return false;
    }
    memcpy(n, *name, (*name)[0] + 1);
    memset(&info, 0, sizeof(info));
    info.processInfoLength = sizeof(info);
    info.processAppSpec = &self;
    if (GetCurrentProcess(&me) != noErr ||
        GetProcessInformation(&me, &info) != noErr) {
        return false;
    }
    return FSMakeFSSpec(self.vRefNum, self.parID, n, &target) == noErr;
}

/* The depth in bits from 'STR ' 129, or 8 (256 colours) */
static short want_depth(void)
{
    StringHandle s = GetString(129);
    short d = 0;
    int i;

    if (!s) {
        return 8;
    }
    for (i = 1; i <= (*s)[0]; i++) {
        if ((*s)[i] < '0' || (*s)[i] > '9') {
            return 8;
        }
        d = d * 10 + (*s)[i] - '0';
    }
    switch (d) {
    case 1: case 2: case 4: case 8: case 16: case 32:
        return d;
    }
    return 8;
}

static void idle(void)
{
    EventRecord ev;

    if (WaitNextEvent(everyEvent, &ev, 30, NULL) &&
        ev.what == kHighLevelEvent) {
        AEProcessAppleEvent(&ev);
    }
}

/* Wait until this program is the front process: at most 5 s */
static void come_front(void)
{
    ProcessSerialNumber me, front;
    Boolean same = false;
    unsigned long end = TickCount() + 300;

    GetCurrentProcess(&me);
    SetFrontProcess(&me);
    while (TickCount() < end) {
        idle();
        if (GetFrontProcess(&front) == noErr &&
            SameProcess(&me, &front, &same) == noErr && same) {
            break;
        }
    }
    idle();
}

static void set_depth(GDHandle gd, short depth, short flags)
{
    if (HasDepth(gd, depth, COLOR, flags)) {
        SetDepth(gd, depth, COLOR, flags);
    }
}

int main(void)
{
    GDHandle gd;
    short old_depth, old_flags;
    Boolean changed = false;
    LaunchParamBlockRec lp;
    ProcessSerialNumber psn;
    ProcessInfoRec info;
    unsigned long end;

    InitGraf(&qd.thePort);
    InitFonts();
    InitWindows();
    InitMenus();
    TEInit();
    InitDialogs(NULL);
    InitCursor();
    AEInstallEventHandler(kCoreEventClass, kAEOpenApplication,
                          NewAEEventHandlerUPP(do_oapp), 0, false);
    AEInstallEventHandler(kCoreEventClass, kAEOpenDocuments,
                          NewAEEventHandlerUPP(do_odoc), 0, false);
    AEInstallEventHandler(kCoreEventClass, kAEQuitApplication,
                          NewAEEventHandlerUPP(do_quit), 0, false);
    end = TickCount() + 120;
    while (!got_event && TickCount() < end) {
        idle();
    }
    if (!have_target && !default_target()) {
        SysBeep(10);
        return 0;
    }

    depth = want_depth();
    gd = GetMainDevice();
    old_depth = (**(**gd).gdPMap).pixelSize;
    old_flags = TestDeviceAttribute(gd, gdDevType) ? COLOR : 0;
    if (old_depth != depth || old_flags != COLOR) {
        set_depth(gd, depth, COLOR);
        changed = (**(**gd).gdPMap).pixelSize == depth;
    }

    memset(&lp, 0, sizeof(lp));
    lp.launchBlockID = extendedBlock;
    lp.launchEPBLength = extendedBlockLen;
    lp.launchControlFlags = launchContinue | launchNoFileFlags;
    lp.launchAppSpec = &target;
    if (LaunchApplication(&lp) == noErr) {
        psn = lp.launchProcessSN;
        do {
            idle();
            memset(&info, 0, sizeof(info));
            info.processInfoLength = sizeof(info);
        } while (!quit_req && GetProcessInformation(&psn, &info) == noErr);
    } else {
        SysBeep(10);
    }

    /* Set the depth back, unless someone changed it meanwhile */
    if (changed && (**(**gd).gdPMap).pixelSize == depth) {
        come_front();
        set_depth(gd, old_depth, old_flags);
    }
    return 0;
}
