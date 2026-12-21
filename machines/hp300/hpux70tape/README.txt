HP-UX 7.0 installed from tapes, on QEMU's HP 9000/370 (68030 and 68882, 32 MB, 98550 colour graphics 1280x1024, HP-HIL keyboard and mouse, SCSI disk, 98643 LAN)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The boot ROM runs its self-test, then HP-UX 7.0 boots to Console Login in a few seconds. Log in as root: there is no password.
This is a new install, made in QEMU from HP's tapes: the 7.03 install cartridge (5959-1599), the 7.0 core media 1 of 2 (24998-13353), the Windows/9000 media, and the 7.0 bundle tapes 1 and 2 (98594-10041, 98594-10042) for what core media 2 had. All filesets are loaded, with the multi-user licence (uname says 7.0 B): X11 (HP's X11R3 with hpwm, mwm, hpterm, xterm, xclock, and the Motif programming files), Windows/9000, Starbase and its demos, the C compiler (no FORTRAN or Pascal compiler, only the FORTRAN run-time libraries), NFS, ARPA and NS networking, accounting, diagnostics, the native language files and the manual pages. The kernel has the LAN and NFS (the installer's kernel is /SYSBCKUP). The disk is an HP 97548S (663 MB) with about 400 MB free.
The other HP-UX 7.0 kit, hpux70-hp9k370-lemu, is a 1989 disk from a real machine, with FrameMaker 2.1X. This one has no FrameMaker.
X11: log in as root on the console and type xinit. It starts hpwm, xclock and an hpterm (see /.xinitrc). Click in a window to give it the keyboard. Exit that hpterm to end X.
Windows/9000, HP's window system from before X11: log in on the console and type wmstart (not inside X). The demos are built in /usr/lib/hpwindows/demo, which is in root's PATH: wclock &, crabs &, life, calc, wcal (a calendar), zot, lens, editicon and fontedit. A graphics window for qix: wcreate -w graphics -l 880,60 -s 360,300 qix; wqix qix &. Their sources are in /usr/lib/hpwindows/demosrc. wmstop ends Windows/9000.
Starbase, HP's 2D and 3D graphics library: its demos are built in /usr/lib/starbase/demos. Log in on the console, cd /usr/lib/starbase/demos (the demos read their data from DATA there), then type shuttle, liberty, xwing, logo, boxes or example, or interp_cgm DATA/cowtping.cgm for a CGM picture. They draw on the whole screen: root's .profile sets SB_OUTDEV=/dev/crt and SB_OUTDRIVER=hp98550. Ctrl-C stops xwing. The makefile there also links interp_cgm with the 98550 driver (HP's is makefile.orig). In X11 a demo can also draw in a window: xwcreate -geometry 560x448 sb, then shuttle /dev/screen/sb hp98550 (in QEMU the colours stay X11's).
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
GFX=none ./run.sh: no window, the console is the serial port in the terminal. Windows: set GFX=none, then run.cmd.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the serial port; Ctrl-A C switches to the QEMU monitor and back. quit there stops QEMU at once.
Network is QEMU user mode NAT: HP-UX is 10.0.2.15 (hostname hpux7), the host side is 10.0.2.2. telnet localhost 7123. ftp localhost 7121 needs a user with a password (root has none: set one with passwd, or use telnet). There is no DNS: use addresses.
The clock is kept: HP-UX reads the battery clock at boot (time zone PST8PDT).
The tty's erase key is # and its kill key is @, as in 1989: on the console and over telnet root's .profile sets Backspace and Ctrl-U.
Shut down with /etc/shutdown -h 0 as root (it may ask whether to send a message: answer n), wait for "halted", then close the window or type quit in the monitor. /etc/shutdown -r 0 reboots.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
