OPENSTEP 4.2 for Intel on a PC (Pentium II, 512 MB, VESA graphics, IDE disk, Intel PRO/100B network, Sound Blaster 16)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The options that OPENSTEP needs are in run.sh: without mouse-throttle and cascade-drop the mouse jumps and clicks by itself and the keyboard and mouse stop, and without chip-model=on the network card receives nothing. machines/pc/OPENSTEP.md in the QEMU source has the reasons.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Network is QEMU user mode NAT: the guest gets 10.0.2.15, and QEMU answers its bootparam, NetInfo and time requests, so the network step of the boot takes about 20 seconds and not minutes. telnet localhost 42486 reaches it, but it refuses root over telnet: make a user with UserManager in /NextAdmin first.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.

To install it yourself, you need the OPENSTEP 4.2 CD and its Install Disk and Driver Disk floppies as images.
1. Make an empty disk: qemu-img create -f qcow2 os42.qcow2 4G
2. CD=/full/path/cd.iso FLOPPY=/full/path/install.img ./run.sh (Windows: set ISO=C:\path\cd.iso, set FLOPPY=C:\path\install.img, then run.cmd)
3. When it asks for the Device Drivers disk, type change fd0 /full/path/driver.img at the (qemu) prompt, then press Return in the window. Type 7, 7 and 6 for EIDE and ATAPI Device Controller, for the CD and again for the hard disk, then 1 to go on.
4. When it asks for a restart, type eject fd0 at the (qemu) prompt first.
5. In Configure, add the Intel EtherExpress PRO/100B, and the Sound Blaster 16 by hand: port 0x220, IRQ 5, DMA 1 and 5. Take Default VGA Adapter as the display.
6. For colour and up to 2560x1600: install User Patch 4 as root, then choose VESA VBE 2.0 Display Driver in Configure. Its list of modes is empty until the next restart.
Shut down: Log Out in the Workspace menu, then Power; type quit at the (qemu) prompt when the screen says it is safe to turn off the computer.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
