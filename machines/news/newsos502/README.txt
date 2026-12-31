NEWS-OS 5.0.2U (1993) on QEMU's Sony NEWS NWS-3260 laptop: MIPS R3000A, 16 MB, LCD of 1120x780 in black and white, SCSI disk, LANCE Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The machine starts from Sony's ROMs (in rom) and boots NEWS-OS to a login in about 10 to 20 seconds.
This is a System V Release 4, installed in QEMU from Sony's tapes. Log in as root in the window on the screen: there is no password (Return, Return). It starts X11R5 with Motif: mwm, terminals, a clock and an icon box.
The MIPS C compiler (cc, in /usr/ccs/bin and /usr/ucb), make, vi, ksh, the PBM picture tools and tcpdump. Manuals: man.
Sony's kernel has a bug that can stop a pipe for ever when a program writes much to it. /stand/unix has a fix of a few instructions; Sony's own kernel is /stand/unix.orig.
Go to / before the shutdown command (cd /): elsewhere it refuses.
SimCity (Micropolis): type simcity & in a terminal of X11. Its files are in /usr/SimCity.
Archaic, a web browser: type archaic & there. It shows the web of today through WRP (https://github.com/tenox7/wrp): start wrp on this computer first. Archaic looks for it at 192.168.1.10:8080, which is this computer.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
SERIAL=1 ./run.sh: no window, a login in the terminal. Windows: set SERIAL=1, then run.cmd.
FD=file.img ./run.sh: a 1.44 MB floppy (/dev/rfd00a). Windows: set FD=file.img, then run.cmd.
More RAM: ./run.sh -m 48 (4 to 48 MB).
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: NEWS-OS is 192.168.1.242 (hostname newsos502), the host side is 192.168.1.10 (host in /etc/hosts), and the gateway and the DNS are 192.168.1.1. NEWS-OS reaches the Internet.
From this computer: telnet localhost 32823, or rsh port 32814. Both ports listen on this computer only.
The clock is 28 years back, because NEWS-OS 5.0.2U does not know the year 2000. The days of the week are right.
There is no sound.
shutdown -y -i0 -g0 as root ends NEWS-OS and QEMU. Do not just close the window: the disk is checked at the next boot, and new files can be lost.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit.
