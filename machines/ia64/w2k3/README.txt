Windows Server 2003 Enterprise Edition SP1 for Itanium on QEMU's Itanium 2 virtual PC (itanium2-vpc: one Itanium 2 CPU, 2 GB, LSI 53C895A SCSI disk, VGA, Intel e1000 network, USB keyboard and tablet)

Run ./run.sh (macOS 26+ arm64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64).
Windows starts in the QEMU window in about 1 minute. At "Press Ctrl-Alt-Delete", press Ctrl-Alt-Del in the window, or type sendkey ctrl-alt-delete in the QEMU monitor. Log in as Administrator, password Lemu-2003. The computer name is W2K3IA64.
The terminal shows the firmware text and holds the QEMU monitor: Ctrl-A c switches to it and back. Ctrl-A x stops QEMU at once.
The mouse is a USB tablet, so the pointer follows the host mouse without a grab.
Network is QEMU user mode NAT. Windows gets 10.0.2.15 by DHCP, the gateway 10.0.2.2 (the host) and the DNS server 10.0.2.3. 127.0.0.1 port 6689 goes to Remote Desktop, once you turn it on (My Computer, Properties, Remote).
Shut down from the Start menu. QEMU then ends by itself.
Windows Server 2003 runs only on itanium2-vpc: it has no driver for the SAS controller of QEMU's rx2660.
The CD-ROM drive is empty. To use a CD: in the QEMU monitor, info block shows the drive's name; then change NAME file.iso.
The firmware is LEMU's own EFI firmware (bin/share/qemu/ia64-firmware.bin). nvram.bin keeps its boot options.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-ia64" -mcp-bridge (on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-ia64 --version names the commit. Notes on Itanium in QEMU: machines/ia64/README.md there.
