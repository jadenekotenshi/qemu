AIX 5L Version 5.1 for Itanium (IA-64) on QEMU's HP i2000 workstation (one Itanium CPU, 2 GB, QLogic ISP12160 SCSI disk, ATAPI CD-ROM, serial console)

Run ./run.sh (macOS 26+ arm64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64).
The terminal is the system console. AIX boots by itself in about 2 minutes. Log in as root, no password, at "Console login:". The QEMU window shows only the firmware text and the AIX boot codes.
Installed: AIX 5L Version 5.1 for IA-64 (5.1.0.0, 2001), from the 4 install CDs.
Ctrl-A c switches to the QEMU monitor and back. Ctrl-A x stops QEMU at once.
No network: AIX 5.1 for IA-64 has no driver for the i2000's Intel 82559 network chip.
/usr has only 16 MB free. To install more, make it bigger first, e.g. chfs -a size=+1048576 /usr (512 MB).
To halt, run shutdown -F as root. When AIX says "....Halt completed", press Ctrl-A x.
The CD-ROM drive is empty. To use a CD: in the QEMU monitor, info block shows the drive's name; then change NAME file.iso.
The firmware is LEMU's own EFI firmware (bin/share/qemu/ia64-firmware.bin). firmware-base=auto in run.sh moves it out of the way of the AIX boot loader. nvram.bin keeps its boot options.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-ia64" -mcp-bridge (on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-ia64 --version names the commit. Notes on Itanium in QEMU: machines/ia64/README.md there.
