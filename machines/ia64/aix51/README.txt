AIX 5L Version 5.1 for Itanium (IA-64) on QEMU's HP i2000 workstation (one Itanium CPU, 2 GB, QLogic ISP12160 SCSI disk, ATAPI CD-ROM, IBM 10/100 Mbps Ethernet, ATI Rage 128 Pro graphics, serial console)

Run ./run.sh (macOS 26+ arm64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64).
AIX boots by itself in about 2 minutes. The window then shows the CDE login: log in as root, no password. The terminal is the system console, with its own "Console login:".
Installed: AIX 5L Version 5.1 for IA-64 (5.1.0.0, 2001), from the 4 install CDs, and CDE.
Also installed: the 64 free software packages for AIX 5.1 on IA-64 from github.com/johnsonjh/AIX5-IA64, in /opt/freeware (bin is on the PATH): gcc 3.1.1 (C only), binutils, gmake, bash, mksh, coreutils (sort is gsort), grep, gawk, diffutils, less, nano, elvis, jupp, wget, rsync, openssh, kermit, zip, unzip, xz, top and more. SimCity for X11 is in /usr/SimCity. Notes and known bugs: /opt/freeware/README.md.
Archaic, a web browser for WRP (github.com/tenox7/archaic): run WRP (github.com/tenox7/wrp) on this computer, wrp -l 127.0.0.1:8080, then type archaic in a terminal in CDE. It finds WRP at 10.0.2.2:8080. Source: /usr/local/src/archaic.
Ctrl-A c switches to the QEMU monitor and back. Ctrl-A x stops QEMU at once.
Network is QEMU user mode NAT. The i2000 has IBM's 10/100 Mbps Ethernet PCI Adapter here (AIX ent0), in the place of its Intel 82559, which AIX has no driver for. AIX has the fixed address 10.0.2.15 (hostname aix51), the gateway 10.0.2.2 (this computer) and the DNS server 10.0.2.3. telnet: 127.0.0.1 port 6523, on 127.0.0.1 only.
Click in the window to use the mouse. Ctrl-Alt-G lets it go.
/usr has 1.5 GB free. rootvg has more: chfs -a size=+1048576 /usr adds 512 MB.
To halt, run shutdown -F as root. When AIX says "....Halt completed", press Ctrl-A x.
The CD-ROM drive is empty. To use a CD: in the QEMU monitor, info block shows the drive's name; then change NAME file.iso.
The firmware is LEMU's own EFI firmware (bin/share/qemu/ia64-firmware.bin). firmware-base=auto in run.sh moves it out of the way of the AIX boot loader. nvram.bin keeps its boot options.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-ia64" -mcp-bridge (on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-ia64 --version names the commit. Notes on Itanium in QEMU: machines/ia64/README.md there.
