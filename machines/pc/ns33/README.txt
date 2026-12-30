NeXTSTEP 3.3 for Intel on a PC (Pentium, 128 MB, Tseng ET4000 graphics, Adaptec AHA-1540B SCSI, AMD PCnet-32 network, Sound Blaster 16)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The options that NeXTSTEP needs are in run.sh: mouse-throttle and cascade-drop for the mouse and the keyboard, and edge-irqs for the Adaptec and the network card. Without cascade-drop or edge-irqs its driver reports AHA timeout.
fw/aha1540b320_330.bin is Adaptec's BIOS 3.20 for port 330h. The disk starts through it, and it reaches only the first 1 GB.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Network is QEMU user mode NAT: the guest gets 10.0.2.15, and QEMU answers its bootparam, NetInfo and time requests, so the network step of the boot takes about 20 seconds and not minutes. telnet localhost 33486 reaches it, but it refuses root over telnet: make a user with UserManager in /NextAdmin first.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.

To install it yourself, you need the NeXTSTEP 3.3 CD and its Boot Disk and Driver Disk floppies as images, and the Adaptec's BIOS.
1. Make an empty disk of 1 GB: qemu-img create -f qcow2 ns33.qcow2 1G. On a bigger disk NeXTSTEP installs but does not start.
2. CD=/full/path/cd.iso FLOPPY=/full/path/boot.img ./run.sh (Windows: set ISO=C:\path\cd.iso, set FLOPPY=C:\path\boot.img, then run.cmd)
3. When it asks for the driver disk, type change fd0 /full/path/driver.img at the (qemu) prompt, then press Return in the window. Choose Adaptec 154x Series for the CD and again for the hard disk.
4. When it asks for a restart, type eject fd0 at the (qemu) prompt first.
5. In Configure, add the drivers by hand: Tseng Labs ET4000 for the display (1024x768 in four greys), AMD PCnet-32 at port 0x300, IRQ 10, and Sound Blaster 16 at port 0x220, IRQ 5, DMA 1 and 7. Move the sound card's second port range away from 0x330, which is the Adaptec's.
Shut down: Log Out in the Workspace menu, then Power; type quit at the (qemu) prompt when the screen says it is safe to turn off the computer.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
