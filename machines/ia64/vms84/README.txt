OpenVMS 8.4 for Integrity (Itanium) on QEMU's HP rx2660 (one Itanium 2 CPU, 4 GB, LSI SAS disk, Broadcom BCM5704 network, serial console)

Run ./run.sh (macOS 26+ arm64, Linux x86_64/aarch64 with glibc 2.34+) or run.cmd (Windows 10+ x64).
The terminal is the VMS console (OPA0). VMS boots by itself in about 2 minutes. Press Enter, then log in as SYSTEM, password ITANIUMVMS84.
Installed: HP OpenVMS I64 V8.4 with TCP/IP Services V5.7, DECwindows Motif V1.7, SSL, Kerberos, CDSA, Availability Manager and WBEM.
No licences (PAKs) are loaded. So VMS allows logins on the console only, and the layered products do not run. Load your own PAKs (@SYS$UPDATE:VMSLICENSE), then reboot.
The VMS clock is set to 2013.
Ctrl-A c switches to the QEMU monitor and back. Ctrl-A x stops QEMU at once.
Network: EWA0 (Broadcom BCM5704) on QEMU user mode NAT. TCP/IP Services is installed but not set up: @SYS$MANAGER:TCPIP$CONFIG. QEMU gives 10.0.2.15 by DHCP, the gateway 10.0.2.2 (the host) and the DNS server 10.0.2.3.
Shut down: @SYS$SYSTEM:SHUTDOWN 0 STOP NO YES LATER NO POWER_OFF. QEMU then ends by itself.
The CD-ROM drive is empty. To use a CD: in the QEMU monitor, info block shows the drive's name; then change NAME file.iso.
The firmware is LEMU's own EFI firmware (bin/share/qemu/ia64-firmware.bin). nvram.bin keeps its boot options.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-ia64" -mcp-bridge (on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-ia64 --version names the commit. Notes on Itanium in QEMU: machines/ia64/README.md there.
