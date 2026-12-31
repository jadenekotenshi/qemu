NEWS-OS 4.1C (1991) on QEMU's Sony NEWS NWS-1250 laptop: 68030 and 68882, 12 MB, LCD of 1120x780 in black and white, SCSI disk, LANCE Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The machine starts from Sony's ROMs (in rom) and boots NEWS-OS to a login in about 10 to 20 seconds.
This is a 4.3BSD with Sony's additions, the release for the 68030 machines, installed in QEMU from Sony's floppy and tapes with all packages. Log in as root: there is no password.
Sony's desktop: type sxdm, then log in as root in the NEWS window (Return, Return). The menus of the session window start the tools: sxfiler (files), sxedit (editor), sxmail, sxcal (calendar), sxbitmap and sxparam (settings).
Plain X11R4 with twm: type startx. Motif's window manager is mwm.
C, Fortran 77 and Pascal compilers (cc, f77, pc), lisp, make, vi, troff and the BSD games in /usr/games. Manuals: man in English; in Japanese after setenv LANG ja_JP.SJIS, in the window of jterm &. Sony's demos, with their sources: /usr/sony/demo.
The clock shows 14 seconds less than your computer: Sony's time zone files count leap seconds.
SimCity (Micropolis): type simcity & in a terminal of X11. twm waits for a click that puts the empty first window of the game on the screen. Its files are in /usr/SimCity.
Archaic, a web browser: type archaic & there. It shows the web of today through WRP (https://github.com/tenox7/wrp): start wrp on this computer first. Archaic looks for it at 192.168.1.10:8080, which is this computer.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
SERIAL=1 ./run.sh: no window, a login in the terminal. Windows: set SERIAL=1, then run.cmd.
FD=file.img ./run.sh: a 1.44 MB floppy (/dev/rfd00a). Windows: set FD=file.img, then run.cmd.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: NEWS-OS is 192.168.1.243 (hostname newsos41c), the host side is 192.168.1.10 (host in /etc/hosts), and the gateway and the DNS are 192.168.1.1. NEWS-OS reaches the Internet.
From this computer: telnet localhost 32923, or rsh port 32914. Both ports listen on this computer only.
The clock is 28 years back, because NEWS-OS 4.1C does not know the year 2000. The days of the week are right.
There is no sound.
shutdown -x now as root ends NEWS-OS and QEMU. shutdown -h now stops at the prompt of the ROM, NEWS>: bo there boots again. Do not just close the window: the disk is checked at the next boot, and new files can be lost.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
