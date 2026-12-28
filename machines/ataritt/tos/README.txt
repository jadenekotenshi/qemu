TOS 3.06 on an Atari TT030, in LEMU (QEMU): the "ultimate" TT
=============================================================

An Atari TT030: 68030 with 68882 FPU, 10 MB ST-RAM, 256 MB TT-RAM,
TOS 3.06, a Crazy Dots II colour graphics card (Tseng ET4000) next to
the TT's own screen, and a 640 MB SCSI disk, with the Geneva
multitasking AES, the NeoDesk 4 desktop,
NVDI 5, STinG networking on an EtherNEC, and many GEM applications:
desktop publishing, word processing, graphics, a web browser,
terminals and compilers.

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with
glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
You need nothing else.


Start
-----

- The NeoDesk desktop comes after about 20 seconds.
- Do not click while the AUTO programs load: Geneva then does not load.
- The mouse is seamless: once the desktop is up, the pointer moves in
  and out of the window with no grab, and GEM's pointer follows it.
  Before the desktop, and in programs with a mouse handler of their own
  (games), click in the window to grab the mouse; Ctrl-Alt-G
  (Ctrl-Option-G on a Mac) lets it go. If seamless gets in the way, turn
  it off: MOUSE=grab ./run.sh (Windows: set MOUSE=grab, then run.cmd).
- Geneva's menus open while the mouse button is held down: press on the
  menu title, move to the item, let go.
- Keys go to the program that owns the menu bar: click in a window of
  the program first.
- TOS has no shut down. Wait until the disk is quiet (a second after the
  last save), then close the window, or type quit in the terminal (the
  QEMU monitor).
- Extra QEMU options are passed through, e.g.
  ./run.sh -display vnc=127.0.0.1:1
- macOS: if the binary is blocked, run xattr -cr . in this folder.


Screen
------

  ./run.sh        run.cmd        the Crazy Dots II colour card, 2 windows
  ./run.sh high   run.cmd high   TT high, 1280x960 mono
  ./run.sh mid    run.cmd mid    TT medium, 640x480, 16 colours
  ./run.sh low    run.cmd low    TT low, 320x480, 256 colours

- The Crazy Dots II is a TKR VME card: a Tseng ET4000 and a
  HiColor/TrueColor DAC, driven by NVDI 5. The real card has 1 MB; this one has
  2 MB (-M ataritt,vme-video-mb=2), for 1280x1024 and 1600x1200 in 256
  colours and 1024x768 in 32K, which the real card cannot show. GEM runs on the card (the first
  window). The second window is the TT's own screen, with the boot
  text.
- With the card, the NVDI resolution menu shows for 5 seconds at each
  boot: pick colours and size, or wait for the last choice. Left Shift
  skips it. Modes: 1024x768, 1152x864, 1280x768, 1280x800, 1280x1024
  and 1600x1200 in 256 colours, 1024x768 and 1280x1024 in 16, 800x600
  and 1024x768 in 32K and 65K, 640x480 in 16M, 640x400 mono. It starts
  in 1152x864, 256 colours. C:\NVDITOOL.S\VMG4000\VMG-4000.PRG makes
  more (2 MB is the limit; 16M colours stay at 640x480). NVDI and
  VMG-4000 are patched for 2 MB (they had 1 MB in their code).
- C:\AUTO\CD2CHECK.PRG turns the card's programs on or off and sets
  Geneva's start resolution to the mode run.sh asks for (-M
  ataritt,rez=). Its source: machines/ataritt/tos/cd2check.S in LEMU.
- NeoDesk keeps a desktop for each screen size: TTLOW.INF, TTMED.INF,
  else DEFAULT.INF (C:\NEODESK4; Settings > INF Files).
- Control Panel > Color Setup (C:\CPX\COLOR.CPX) is patched: on the
  card the original crashed when it closed.


Disk
----

tos.qcow2 has 3 partitions. The hard disk driver is CBHD 5.02 by
Claus Brod and Steffen Engel, freeware (C:\CBHD, with the CBHDConf
setup program and the SCSI Driver source), with XHDI and the SCSI
Driver interface; the old AHDI 5 driver (C:\SHDRIVER.SYS) is not used.
CBHD looks at the ACSI and SCSI buses at each boot.

- C: (128 MB) the system: CBHD 5.02, NVDI 5, STinG 1.26, Geneva,
  NeoDesk 4, XCONTROL with CPXs, ST-Guide, TaskMan, NeoDesk CLI
  (its font: C:\NEODESK4\CFG_CLI.PRG, line Font, then reboot),
  network tools (C:\NET: ping, traceroute, telnet, FTP server),
  SoftPC 1.4a with MS-DOS 5 (C:\SOFTPC, needs a color mode, see
  Known problems).
- D: (256 MB) applications (some are German only):
  - Calamus SL (DMC, 1992; D:\CALAMUS) and PageStream 2.2 (D:\PGS),
    desktop publishing
  - Papyrus 5 (D:\PAPYRUS), Signum!4 4.1 (D:\SIGNUM, German) and
    Tempus Word 1.0 (D:\TEMPUS, German), word processors
  - Everest (D:\EVEREST) and QED (D:\QED), text editors
  - Works (D:\WORKS): word processor, spreadsheet, database
  - LDW Power 2.0 (D:\LDW), spreadsheet; X-Act 3.03 (D:\XACT,
    German), charts
  - dBMAN 5.20 (D:\DBMAN) and Phoenix 5.4 (D:\PHOENIX), databases
  - Photoline (D:\PHOTLINE) and Arabesque (D:\ARABESQ), graphics
  - Avant Vektor Pro 2.0 (D:\AVANT, German) and Kandinsky 2.51
    (D:\KANDINSK), drawing; Convector TT (D:\CONVECT, German),
    bitmaps to vectors
  - GEM-View 3.18 (D:\GEMVIEW), picture viewer and converter
    (shareware, not registered)
  - Chronos TT 1.0 (D:\CHRONOS), 3D key frame animation
  - Migraph OCR (D:\MIGOCR), text recognition
  - DynaCADD 2.0 TT (D:\DCADD), Technobox Drafter/2 (D:\TBDRAFT) and
    ST-CAD 1.63 (D:\STCAD, German), CAD
  - DA's Layout (D:\DALAYOUT), layout
  - Didot Professional 4.2 (D:\DIDOT), desktop publishing; Type Art
    1.04 (D:\TYPEART, German), font editor
  - Cranach Studio 1.10 (D:\CRANACH, German), image editing; DA's
    Picture 1.04 (D:\DAPICT), DA's Repro CD 1.40 (D:\DAREPRO),
    Retouche Pro CD (D:\RETOUCHE, German), True Image 1.70
    (D:\TRUIMAGE), Megapaint Pro 6 (D:\MEGPAINT, German), Crack Art
    1.25 TT (D:\CRACKART), Becker Design 1.0 (D:\BDESIGN, German),
    Artis 4 (D:\ARTIS4, German), graphics
  - 1st Word Plus 3.20TT (D:\1STWORD) and Protext 5.5 (D:\PROTEXT),
    word processors; Timeworks Publisher 1.1 (D:\PUBLISH)
  - Technobox CAD/1 1.53 (D:\TBCAD1, German) and Platon 2.01
    (D:\PLATON, German), CAD
  - CAB 2.7 (D:\CAB), web browser
  - Archaic 0.15 (D:\ARCHAIC), today's web sites through WRP (see Network)
  - Connect 95 (D:\CONNECT), terminal
  - KK Commander (D:\KKCMD), file manager
  - ST-Guide (D:\STGUIDE), hypertext help
  - D:\TOOLS: arc, lharc, zip, gzip, zoo, unarj, SysInfo
  - D:\INSTALL: install archives (Kobold 3.5 is there, not installed)
- E: (256 MB) programming: Pure C, Devpac 3.1, GFA-BASIC 3.6, AHCC;
  Euler 3.04 (E:\EULER), numerical math; 3D: POV-Ray 3.0 with the
  POVBOARD front end and the demo scenes (E:\POVRAY), Phoenix
  Renderer (E:\PHOENIXR), InShape (E:\INSHAPE, needs a color mode).
  E:\NEOCLI: the NeoDesk CLI source with the Font setting
  (BUILD.TXT tells how to build it with Pure C).


Drive H: (a folder of your computer)
------------------------------------

HOST_DIR=/path ./run.sh (Windows: set HOST_DIR=C:\path, then run.cmd)
shows that folder as drive H: in TOS, as Hatari's GEMDOS drive does:
open, copy, change and delete files and folders there, and start
programs from it. It is off by default.

- Names show as 8.3 names in upper case. Longer names are cut, and
  characters TOS does not take become _. Files whose names start with a
  dot are hidden.
- The desktop has an icon for it, Host. Without HOST_DIR, NeoDesk says
  the drive does not exist.


Serial gateway (Modem 1)
------------------------

Modem 1 is the LEMU serial gateway: a "lemu>" prompt on the TT's serial
port, like a BBS or a modem. Its folder for file transfers is files
here (BBS_DIR=/path ./run.sh for another).

- Open D:\CONNECT\CONNECT.PRG. Setup > Port is Modem1, Rts/Cts,
  19200, 8N1. Push Return: the lemu> prompt. help lists the commands.
- ls, cd, cat; sz FILE sends a file to the TT (Connect starts ZMODEM by
  itself); rz, then Terminal > File Transfer in Connect, sends one from
  the TT. Also YMODEM (sb, rb), XMODEM (sx, rx) and Kermit.
- telnet HOST [PORT], ssh USER@HOST, or dial ATDT host:port. Ctrl-]
  leaves telnet and ssh.
- Modem commands (ATZ, ATE, ATV, ATH, ATI, AT&V, S registers, init
  strings) answer OK. +++ with a second of quiet before and after stops
  a command or a transfer; in telnet or ssh it gives OK, then ATO goes
  back and ATH hangs up.
- Terminal > Hang Up drops DTR: the session ends.
- Speed: ZMODEM about 48 KB/s to the TT, 25 KB/s from it.
  BAUD=on ./run.sh makes the gateway send at the speed set in the
  terminal program (Setup > Port), as a real line does.
- Connect 95 is a demo build: Setup > Capture is not there.


Network
-------

- EtherNEC (an NE2000 on the cartridge port) with STinG 1.26
  (C:\STING, ENEC.STX), on QEMU's user networking (NAT).
- The TT is 192.168.1.124/24, the gateway 192.168.1.1, DNS 192.168.1.3.
  run.sh makes QEMU's NAT use this net, whatever your own network is.
  192.168.1.1 also reaches your computer's own 127.0.0.1.
- FWD=tcp:127.0.0.1:2121-:21 ./run.sh forwards your computer's port
  2121 to the TT's FTP server (C:\NET\FTP_SERV). Comma separated.
- Web: CAB 2.7 opens http sites, such as http://info.cern.ch/ and
  http://frogfind.com/. Its cache is D:\CAB\CACHE.
- Archaic (github.com/tenox7/archaic) shows today's web sites, with
  https: it is a client of WRP, the Web Rendering Proxy
  (github.com/tenox7/wrp), which runs on your computer and renders each
  page as a picture. Start WRP on port 8080, for example:
    docker run -d -p 127.0.0.1:8080:8080 tenox7/wrp
  then open D:\ARCHAIC\ARCHAIC.PRG. It finds WRP at 192.168.1.1:8080
  (D:\ARCHAIC\ARCHAIC.INF). Ctrl-Q quits.
- C:\NET\TELNET.PRG (Telnet 1.00) is patched: the original froze the
  whole system on some escape codes of full-screen programs (vi). It is
  a basic VT100 in an 80x24 window. The original is TELNET.ORG.


Known problems
--------------

- C:\GENEVA\GENEVA.CNF holds memory limits for many programs: keep
  them. Programs that do not multitask show Geneva's "Sleep All" dialog
  first.
- Calamus takes all memory but what D:\CALAMUS\CALAMUS.SET leaves to
  TOS (4 MB ST-RAM, 128 MB TT-RAM).
- NVDI's WDIALOG and COPS do not work under Geneva: use XCONTROL.ACC.
- Pure C: the first Make after a start can say "Create error": Make
  again.
- DynaCADD asks at its first start to go on with an old session:
  answer No.
- ST-CAD says that font 5003 is not installed: OK, it works without.
- Geneva gives every program at most 48 MB: with 256 MB TT-RAM and no
  limit, many old programs stop with "not enough memory" (-39).
- C:\AUTO\FOLDR200.PRG gives GEMDOS more memory blocks: POV-Ray needs
  it.
- Didot: its tool icons need a long click (hold the button down).
- POV-Ray: POVBOARD (E:\POVRAY\POVBOARD) runs the text-only renderer
  POV3_FR\POV3_FPU.TTP; the picture is a TGA file. The GEM build
  (POV3G821) needs TOS2GEM in AUTO, which makes DA's Picture hang, and
  it stops at "Parsing..." in TT high anyway.
- InShape runs in TT medium (./run.sh mid). Crack Art wants ST low
  resolution (320x200), which this TT does not start in. SoftPC starts
  in TT medium, but has no PC hard disk file yet: the MS-DOS 5 files
  are in C:\SOFTPC\DOS5, not installed.
- These do not work in TT high (not tried in colour): Artis 4 (crashes
  after its setup box), Technobox CAD/1, Platon (empty menu bar),
  Timeworks Publisher (no font widths without an old GDOS printer
  driver).
- 1st Word Plus 3.20TT was made for TT medium (./run.sh mid).
- No floppy drive and no sound yet.


LEMU
----

The Atari TT machine in LEMU (-M ataritt) has ports of Hatari's device
logic: the MFPs, the keyboard processor (IKBD), TT video, the clock and
NVRAM, the NCR5380 SCSI; the EtherNEC and the Crazy Dots II are LEMU's.
Notes: machines/ataritt in the QEMU source.

AI agents (macOS, Linux): in this folder,
  claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge
(on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or
bin/linux-aarch64) lets an agent such as Claude Code see the screen and
use the keyboard, mouse and serial ports of the running VM. See MCP.md
in the QEMU source.

QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see
bin/COPYING). qemu-system-m68k --version names the commit.
TOS and the programs on the disk belong to their owners.
