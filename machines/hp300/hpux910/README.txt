HP-UX 9.10 on QEMU's HP 9000/370 (68030 and 68882, 32 MB, 98550 colour graphics 1280x1024, HP-HIL keyboard and mouse, SCSI disk, 98643 LAN)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The boot ROM runs its self-test, then HP-UX boots and HP VUE shows its login in about a minute. Log in as root: there is no password, press Return.
Installed: HP-UX 9.10 for the Series 300/400, with HP VUE 3.0 and X11R5. The disk is the plain install from archive.org (HPUX9MAME, pawlick3r, 2021), set up here for QEMU: hostname hpux68k, network, VUE at boot.
Apps from the HP-UX 9 Application CDs 1 and 2 (installed with update, all but the languages, X.400 and fax): HP C with ANSI C (cc -Aa), C++ (CC), FORTRAN (f77), Pascal (pc), COBOL (cob, then cobrun: cob -x needs the as10 assembler, which is not on the disk), the debuggers, the X11R5 and Motif 1.2 programmer kit (headers in /usr/include/X11R5 and /usr/include/Motif1.2, libraries in /usr/lib/X11R5 and /usr/lib/Motif1.2), Starbase, SBDL and PHIGS with their demos built (/usr/lib/starbase/demos, sbdl/demos, phigs/demos; the shaded demos and PHIGS need graphics hardware that QEMU does not have), SoftPC 3.1 (MS-DOS 5.00 in a window: run spc), GlancePlus (glance, licensed), ALLBASE/SQL and HP4GL (/HP4GL), OpenMail (starts at boot), SharedX (whiteboard), GFoX (gfox: the font server fs starts at boot), OmniBack, OpenSpool, Remote Watch, OSI (FTAM, OTS), STREAMS, SNAplus, X.25 and RJE (these three need cards that QEMU does not have). ClearCase, RTAP/Plus and PCS are installed but need a licence. X11R5 and Motif are the original ones.
In /usr/local: the GNU for HP-UX 9.00 kit (gcc 2.95.3, gdb, GNU make, bash, Tcl/Tk 8.4, gzip, bzip2, wget and more), GNU Emacs 21.4.1, Perl 5.005_04, nedit 5.5, rsync, zip, unzip and lha. PATH has them after the HP-UX tools, so make, tar and sed are HP's: /usr/local/bin/make is GNU make.
Archaic, a web browser, is in /usr/local/bin, its source in /usr/local/src/archaic: run WRP 4.14.1 or newer (https://github.com/tenox7/wrp) on your computer, then type archaic in an hpterm. It finds WRP at your computer's port 8080 (10.0.2.2:8080). Ctrl-Q quits. Started as root, it updates itself through WRP.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Other consoles: GFX=98544 ./run.sh (monochrome 1024x768), GFX=98543 (4 planes) or GFX=none (no window: the console is the serial port in the terminal, and VUE does not start). Windows: set GFX=none, then run.cmd.
MACHINE=hp9k380 ./run.sh starts the same disk on an HP 9000/380 (68040).
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the serial port; Ctrl-A C switches to the QEMU monitor and back. quit there stops QEMU at once.
Network is QEMU user mode NAT: HP-UX is 10.0.2.15 (hostname hpux68k), the host side is 10.0.2.2. telnet localhost 9123. ftp localhost 9121 needs a user with a password (root has none: set one with passwd, or use telnet). There is no DNS: use addresses.
The clock is kept: HP-UX reads the battery clock at boot (time zone PST8PDT, set in /etc/src.sh).
Shut down with /etc/shutdown -h -y 0 as root, then close the window or type quit in the monitor. /etc/shutdown -r -y 0 reboots.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
