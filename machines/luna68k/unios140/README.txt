OMRON UniOS-U 1.40 (UNIX System V, 1990) on QEMU's OMRON LUNA-68K: 68030, 16 MB, 1280x1024 in 256 colors, SCSI disk, CMC Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The LUNA boots by itself, checks its file systems each time and shows "Console Login:" after about 20 seconds.
Log in as root: there is no password. Wait for the prompt before you type a command.

X11: type startx. It starts a terminal window and the window manager uwm. The pointer must be over a window to type in it. exit in the terminal leaves X11.
startx is a small script of this kit: see /usr/local/bin/startx. X11 started by hand needs >& /dev/null at the end, else the next shutdown hangs, which is a bug of UniOS.
Windows: Ctrl with the middle button moves a window, Ctrl with the left button brings it to the front. The right button on the background shows the menu: hold it. A new window may first show only its corner: click to put it there. ~/.uwmrc has these keys.
SimCity: type simcity in the terminal. It is Micropolis Legacy in /usr1/SimCity, https://github.com/tenox7/micropolis-legacy.
Web: type archaic & in the terminal. Archaic shows today's web pages, which WRP makes into pictures on this computer: get WRP from https://github.com/tenox7/wrp and start it first, here, with wrp -l 127.0.0.1:8080. Click in the line at the top, type an address and press Return. Ctrl-Q ends it. https://github.com/tenox7/archaic
More programs: ls /usr/bin/X11, e.g. /usr/bin/X11/xclock &. The CAD demos of this disk are in /usr/demo.
The keyboard is Japanese: the key right of ; types a colon.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.

Network is QEMU user mode NAT on 200.10.10.0/24, the addresses of this disk's /etc/hosts: UniOS is td2, 200.10.10.2. This computer is td1, 200.10.10.1.
From this computer: telnet localhost 2368. There is no "login:": type demo after the first lines, then su. root logs in only in the window. Port 2370 is rsh, for demo. Both ports listen on this computer only.
From UniOS to this computer: telnet 200.10.10.1 PORT. From UniOS to other computers, also on the Internet: UniOS has no DNS, so use IP addresses, or put names in /etc/hosts.
NFS works: /etc/biod 4; /etc/mount SERVER:/FOLDER /mnt (make /mnt first, and put SERVER in /etc/hosts). The server must have NFS version 2.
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
