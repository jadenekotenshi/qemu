NEWS-OS 3.2 (December 1988) on QEMU's Sony NEWS PWS-1560 workstation: 68030 and 68882, 16 MB, POP-COLOR screen of 1024x768 in 256 colours, SCSI disk, LANCE Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The machine starts from Sony's ROMs (in rom) and boots NEWS-OS to a login in about 10 to 20 seconds.
This is the system that Sony shipped in December 1988, a 4.3BSD, installed in QEMU from Sony's tape with all packages. Log in as root: there is no password.
X11R2: type xinit. It opens an xterm. What you type goes to the window under the pointer, so put the pointer in the xterm first. There is no window manager: uwm & starts one. Then a new window waits for a click that says where it goes, and the middle button over the empty screen opens a menu. Try ico &, xclock &, xcalc &, muncher &, plaid & and puzzle &.
X10R4, the older X from before X11, is here too: log in, type X10, then xinit. X11 switches back. This X server was made for a screen 816 pixels wide: the pictures of its pointers show at the right edge.
C, Fortran 77 and Pascal compilers (cc, f77, pc), lisp, make, vi, troff and the BSD games in /usr/games. Manuals: man in English, man -j in Japanese (type jterm & in X11: a terminal that shows Japanese). Sony's demos: /usr/sony/demo.
X10, the Japanese manuals, the documents and the dictionaries are on the partition /usr2, with links from /usr.
With SERIAL=1 use only shutdown -x now: reboot and shutdown -h now end in a panic, because Sony's kernel wants a screen there.
SimCity (Micropolis): type uwm & and then simcity & in the xterm. Click once: that puts the empty first window of the game on the screen. Its files are in /usr/SimCity.
Archaic, a web browser: type archaic & there. It shows the web of today through WRP (https://github.com/tenox7/wrp): start wrp on this computer first. Archaic looks for it at 192.168.1.10:8080, which is this computer.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
SERIAL=1 ./run.sh: no window, a login in the terminal. Windows: set SERIAL=1, then run.cmd.
FD=file.img ./run.sh: a 1.44 MB floppy (/dev/rfh0a). Windows: set FD=file.img, then run.cmd.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: NEWS-OS is 192.168.1.245 (hostname newsos32), the host side is 192.168.1.10 (host in /etc/hosts), and the gateway and the DNS are 192.168.1.1. NEWS-OS reaches the Internet. NEWS-OS 3.2 has no DNS: it reads only /etc/hosts.
From this computer: telnet localhost 33123, or rsh port 33114. Both ports listen on this computer only.
The clock is 28 years back, because NEWS-OS 3.2 does not know the year 2000. The days of the week are right.
There is no sound.
shutdown -x now as root ends NEWS-OS and QEMU. shutdown -h now stops at the prompt of the ROM, NEWS>: bo there boots again. Do not just close the window: the disk is checked at the next boot, and new files can be lost.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
