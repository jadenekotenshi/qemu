PC/IX 1.0 (IBM and INTERACTIVE Systems, 1984) on QEMU's ISA PC, made to look like an IBM PC XT 5160 (640 KB, CGA, IBM/Xebec 10 MB fixed disk)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
PC/IX is UNIX System III for the IBM PC XT, ported by INTERACTIVE Systems Corporation. It was IBM's first Unix for the PC. It was installed here from its 19 floppies.
At boot PC/IX asks for the date: Enter date [[MM]DD]hhmm[YY]. The XT has no clock. PC/IX knows no year after 1999: give a year with the same calendar, 98 for 2026. Example: 1204153098 is 4 December, 15:30.
Log in as root, no password. The console is the QEMU window: CGA text, 80x25, in colour.
COM1: telnet localhost 10023 gives a second login (tty0 in PC/IX).
COM2 is the LEMU serial gateway, a BBS inside QEMU. In PC/IX type connect lemu, then Enter, for its lemu> prompt; help lists its commands. telnet HOST and ssh USER@HOST log in to other computers. cat FILE shows a text file from the share folder next to run.sh; to keep it in PC/IX, record it with connect's transcript: Ctrl-V u Enter, t/tmp/FILE, then cat FILE, then Ctrl-V u Enter, t- to stop. Ctrl-V u Enter, then d, leaves connect. The gateway's ZMODEM, XMODEM and Kermit need programs that PC/IX does not have.
Installed: all of PC/IX 1.0. The core system, Programming (cc, as, ld, adb, lex, yacc, lint, m4, and the kernel kit in /usr/sys), Communications (uucp, connect), SCCS, Text Processing (nroff, mm, tbl, man), Special Purpose (troff, eqn), System Accounting and Games (/usr/games: wump, fortune, quiz, bj, back, craps, fish, hangman, moo, ttt and more).
INed, INTERACTIVE's full-screen editor: e FILE. Its commands are on the Alt keys: Alt+D saves and exits. /usr/lib/INed/help has its help files.
The shell is the System III Bourne shell. Interrupt is DEL, not Ctrl-C. echo turns \n into a new line.
No network: PC/IX has none, but the gateway on COM2 reaches other computers. UUCP works over the serial port.
The disk is 10 MB: 306 cylinders, 4 heads, 17 sectors (Xebec type 0), the biggest that PC/IX knows. About 4 MB is free.
The terminal holds the QEMU monitor: change fd0 file.img inserts a 360 KB floppy, /dev/fd0 and /dev/rfd0 in PC/IX.
Before quitting QEMU, run /priv/shutdown and wait for Shutdown completed - no errors at the bottom of the screen.
QEMU halts the CPU while PC/IX is idle, so an idle VM uses about 1% of a host core.
The XT parts come from LEMU: the xt-hdc device (the IBM/Xebec fixed disk adapter at 0x320, IRQ 5, DMA 3; fw/ is IBM's BIOS 62X0822 for it), isa-pcspk.xt-switches (the XT's system board switches at port 0x62), isa-vga.cga-crtc (keeps 80x25 text when PC/IX programs the CGA's 6845) and isa-fdc.fixed-rate (the XT floppy adapter has no data rate register).
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
