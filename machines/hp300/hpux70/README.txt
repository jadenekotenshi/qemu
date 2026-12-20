HP-UX 7.0 on QEMU's HP 9000/370 (68030 and 68882, 32 MB, 98550 colour graphics 1280x1024, HP-HIL keyboard and mouse, SCSI disk, 98643 LAN)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The boot ROM runs its self-test, then HP-UX 7.0 boots to Console Login in a few seconds. Log in as root: there is no password.
Installed: HP-UX 7.0 for the Series 300 with all its filesets: X11 (HP's X11R3 with hpwm, mwm, hpterm, xterm, xclock), Windows/9000 (wmstart), Starbase, the C compiler (the FORTRAN and Pascal run-time libraries, not their compilers), NFS, ARPA and NS networking, the native language files and the manual pages. The disk is the HP-UX7.0FullSys_7958B dump from an HP 7958B HP-IB disk (152 MB), here on SCSI, set up for QEMU: a kernel with the LAN and NFS (the old kernel is /SYSBCKUP), hostname hpux70, network, no date question at boot. The disk is small: about 15 MB are free.
X11: log in as root on the console and type xinit. It starts hpwm, xclock and an hpterm (see /.xinitrc). Exit that hpterm to end X.
FrameMaker 2.1X (Frame Technology, 1990) is on the second disk, frame.qcow2 (/usr/frame, about 100 MB free): type maker in the hpterm (also imaker, viewer and demomaker). Its file system has long file names (newfs -L); the root file system has 14-character names, too short for Frame's font files. The licence file /usr/frame/.fminit2.0/framepasswd is made with the FrameMaker 2.x key generator for this VM's MAC (08:00:09:12:34:56, QEMU's default) and the display names unix:0, :0, local:0 and hpux70:0 (also with .0). This HP build checks a node-locked licence and then always fails it (it took only its licence server), so maker2X.exe has a 1-byte patch at 0x130162 (moveq #-1,d0 to moveq #0,d0); the original is /usr/frame/bin/bin.hp.s300/maker2X.exe.orig.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
GFX=none ./run.sh: no window, the console is the serial port in the terminal. Windows: set GFX=none, then run.cmd.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the serial port; Ctrl-A C switches to the QEMU monitor and back. quit there stops QEMU at once.
Network is QEMU user mode NAT: HP-UX is 10.0.2.15 (hostname hpux70), the host side is 10.0.2.2. telnet localhost 7023. ftp localhost 7021 needs a user with a password (root has none: set one with passwd, or use telnet). There is no DNS: use addresses.
The clock is kept: HP-UX reads the battery clock at boot (time zone PST8PDT).
The tty's erase key is # and its kill key is @, as in 1989: on the console and over telnet root's .profile sets Backspace and Ctrl-U.
Shut down with /etc/shutdown -h 0 as root on the console (over telnet it asks two questions first), then close the window or type quit in the monitor. /etc/shutdown -r 0 reboots.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
