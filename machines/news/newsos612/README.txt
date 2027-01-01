NEWS-OS 6.1.2 (1996) on QEMU's Sony NEWS NWS-4000 workstation: MIPS R4600, 64 MB, Power 9100 screen of 1280x1024 in 256 to 16.7 million colours, SCSI disk, SONIC Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The machine starts from a boot ROM made for LEMU and boots NEWS-OS to a login in about 10 to 20 seconds.
This is a System V Release 4.2. No installation disk of it is known: this system comes from the disk of a real NWS-4000, with everything of its owner removed. Log in as root in the NEWS window: there is no password (Return, Return).
Sony's desktop: hold the right mouse button down for the menus. Tools: sxfiler (files), sxedit (editor), sxmail, sxcal (calendar), sxbitmap, sxparam and sxsetup (settings).
More colours: write /dev/fb0 depth:16 or /dev/fb0 depth:24 in /etc/X0.screens, then init 6. Now it is 256 colours.
Japanese: write LANG=ja_JP.SJIS in /etc/sysinfo, then init 6. Now it is LANG=C, English.
There is no C compiler on this disk. ksh, vi and Sony's demos (/usr/sony/demo) are here.
The boot ROM of the NWS-4000 is lost. The one here (rom/nws4000-monitor.bin) was written for LEMU from scratch; its source is in LEMU's machines/news/monitor. The licence on the disk is tied to the machine-id in run.sh: without it the system does not start.
SimCity (Micropolis): type simcity & in a terminal (right mouse button: Application, Terminal Emulator). Its files are in /usr/SimCity.
Archaic, a web browser: type archaic & there. It shows the web of today through WRP (https://github.com/tenox7/wrp): start wrp on this computer first. Archaic looks for it at 192.168.1.10:8080, which is this computer.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
SERIAL=1 ./run.sh: no window, a login in the terminal (it asks for the name of the terminal: vt100). Windows: set SERIAL=1, then run.cmd.
FD=file.img ./run.sh: a 1.44 MB floppy (/dev/rfloppy/c0d0u0p0; eject fd takes it out). Windows: set FD=file.img, then run.cmd.
More RAM: ./run.sh -m 256 (16 to 256 MB).
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: NEWS-OS is 192.168.1.247 (hostname newsos612), the host side is 192.168.1.10 (host in /etc/hosts), and the gateway and the DNS are 192.168.1.1. NEWS-OS reaches the Internet.
From this computer: telnet localhost 32863, or rsh port 32864. Both ports listen on this computer only.
There is no sound.
init 0 as root ends NEWS-OS and QEMU. init 6 boots it again. Do not just close the window: the disk is checked at the next boot, and new files can be lost.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit.
