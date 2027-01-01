OMRON UniOS-U 1.40 (UNIX System V, 1990) on QEMU's OMRON LUNA-68K: 68030, 16 MB, 1280x1024 in black and white, SCSI disk, CMC Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The LUNA boots by itself, checks its file systems each time and shows "Console Login:" after about 20 seconds.
Log in as root: there is no password. Wait for the prompt before you type a command.

X11: /usr/bin/X11/xinit /usr/bin/X11/kterm -- /usr/bin/X11/Xsx :0 >& /dev/null
Do not leave out the end, >& /dev/null: without it the next shutdown hangs, which is a bug of UniOS.
The pointer must be over a window to type in it. exit in the first kterm leaves X11.
Window manager: /usr/bin/X11/uwm &. Hold the right button for the menu. Drag with the middle button to move a window. A new window first shows only its corner: click to put it there.
More programs: ls /usr/bin/X11, e.g. /usr/bin/X11/xclock &. The CAD demos of this disk are in /usr/demo.
The keyboard is Japanese: the key right of ; types a colon.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.

Network is QEMU user mode NAT on 200.10.10.0/24, the addresses of this disk's /etc/hosts: UniOS is td2, 200.10.10.2. This computer is td1, 200.10.10.1.
From this computer: telnet localhost 2368. There is no "login:": type demo after the first lines, then su. root logs in only in the window. Port 2370 is rsh, for demo. Both ports listen on this computer only.
From UniOS to this computer: telnet 200.10.10.1 PORT.
From UniOS to other computers, also on the Internet: first, as root, /etc/route add default 200.10.10.1 1. To keep it: echo '/etc/route add default 200.10.10.1 1' >> /etc/rc.local. UniOS has no DNS: use IP addresses, or put names in /etc/hosts.
ftp does not pass the NAT, in both directions: this old ftp opens the data connection the other way round. There is no ping.

Stop: leave X11, then cd /; /etc/shutdown -y -g0 -i0 in the window. That also ends QEMU. Do not just close the window: new files can be lost.
"FILE SYSTEM WAS MODIFIED" for /dev/dsk/0s4 at each start is normal.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The ROM and the graphics board keep their settings in nvram.bin, made at the first stop.
There is no sound. The Windows binaries are not tested.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. The keyboard layout is ja. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit. The machine was written with the help of MAME's LUNA drivers by Patrick Mackinlay.
