OpenBSD 8.0 (October 2026) on QEMU's OMRON LUNA-88K: Motorola 88100, 64 MB, 1280x1024 in 256 colors, SCSI disk, Ethernet

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The LUNA boots by itself and shows "login:" after about 40 seconds. The first start takes about a minute: OpenBSD makes its own ssh keys.
Log in as root, password luna88k. passwd changes it.

X11: type startx. It starts a terminal window and the window manager fvwm. A click on the background shows its menu, with Exit at the end. If the question after Exit is empty, move the mouse.
More programs: ls /usr/X11R6/bin, e.g. xcalc &. The C compiler is cc. help and man afterboot tell you more about OpenBSD.
There are no ready-made packages of OpenBSD 8.0 for this CPU.
The keyboard is Japanese: the key right of ; types a colon, and ( is Shift-8.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.

Network is QEMU user mode NAT with DHCP: DNS and https from OpenBSD to the Internet work. This computer is 10.0.2.2.
From this computer: ssh -p 2389 root@localhost. The port listens on this computer only.

Stop: shutdown -p now. That also ends QEMU. Do not just close the window: new files can be lost.
To start fast, this disk does not link the libraries and the kernel in a new random order at each start, as OpenBSD normally does. To have that again (the start then takes 3 minutes): rm /etc/rc.conf.local; mv /usr/share/relink/kernel.off /usr/share/relink/kernel
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The ROM keeps its settings in nvram.bin. Do not delete it: the LUNA would stop at the prompt 0>. There, b sd(0,0,0)boot starts OpenBSD.
There is no sound. The Windows binaries are not tested.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m88k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and mouse of the running VM. The keyboard layout is ja. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m88k --version names the commit. The machine was written with the help of the drivers of NetBSD and OpenBSD, and of MAME's LUNA drivers by Patrick Mackinlay.
