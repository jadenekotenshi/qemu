NEWS-OS 4.2.1R (1993) on QEMU's Sony NEWS NWS-5000X workstation: MIPS R4400, 64 MB, DSC-32 screen of 1280x1024 in 256 colours, SCSI disk, SONIC Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The machine starts from Sony's ROMs (in rom) and boots NEWS-OS to a login in about half a minute.
This is a 4.3BSD with Sony's additions, installed in QEMU from Sony's CD-ROM with all packages. Log in as root in the NEWS window: there is no password (Return, Return).
Sony's desktop: the session window has menus that start the tools. Hold the mouse button down to keep a menu open. Tools: sxfiler (files), sxedit (editor), sxmail, sxcal (calendar), sxbitmap and sxparam (settings).
Plain X11R5: /usr/sony/etc/dmset -n asks for a reboot and then gives a text login on the screen; startx there starts twm. /usr/sony/etc/dmset brings the NEWS window back.
Sony's C compiler (cc), and in /usr/unsupported/bin the free software that Sony packed: gcc, g++, gmake, bash, perl, emacs and tex. The BSD games are in /usr/games. Manuals: man in English; in Japanese after setenv LANG ja_JP.SJIS, in the window of jterm &. Sony's demos, with their sources: /usr/sony/demo.
eject fd does nothing here: Sony's driver for this machine does not send it to the drive.
SimCity (Micropolis): type simcity & in a terminal (in the session window: Application, Terminal Emulator). Its files are in /usr/SimCity.
Archaic, a web browser: type archaic & there. It shows the web of today through WRP (https://github.com/tenox7/wrp): start wrp on this computer first. Archaic looks for it at 192.168.1.10:8080, which is this computer.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
SERIAL=1 ./run.sh: no window, a login in the terminal (press Return after about 30 seconds). Windows: set SERIAL=1, then run.cmd.
FD=file.img ./run.sh: a 1.44 MB floppy (/dev/rfd00a). Windows: set FD=file.img, then run.cmd.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: NEWS-OS is 192.168.1.246 (hostname newsos421), the host side is 192.168.1.10 (host in /etc/hosts), and the gateway and the DNS are 192.168.1.1. NEWS-OS reaches the Internet.
From this computer: telnet localhost 33223, or rsh port 33214. Both ports listen on this computer only.
The clock is 28 years back, because NEWS-OS 4.2.1R does not know the year 2000. The days of the week are right.
The time zone is US Eastern. For another one: /etc/chzone -l PST8PDT (the names are in /etc/zoneinfo).
There is no sound.
halt -x as root ends NEWS-OS and QEMU. halt stops at the prompt of the ROM: bo there boots again. Do not just close the window: the disk is checked at the next boot, and new files can be lost.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit.
