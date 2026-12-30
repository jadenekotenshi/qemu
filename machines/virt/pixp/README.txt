PiXP RC1 (Windows XP Professional SP1 for ARM64) on QEMU's ARM64 virt machine (4 CPUs, 2 GB, NVMe disk, UEFI, ramfb screen, Intel 82574L network, Intel HD audio, USB 3 keyboard and tablet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Log in as Administrator, password password. The computer name is PIXP.
Speed: on an Apple Silicon Mac XP runs on the Mac's own CPU (HVF) and starts in about 15 seconds. All other computers, ARM64 Linux and Windows too, emulate the CPU (TCG), which is much slower: about 40 seconds to the login on an M1 Ultra.
Shut down from the Start menu. QEMU then ends by itself.
Screen: 1280x1024. To change it: right-click the desktop, Properties, Settings (up to 2560x1600). There is no 3D acceleration.
The mouse is a USB tablet, so the pointer follows the host mouse without a grab.
Disk: 32 GB, the file grows as it fills. C: (FAT32, 2 GB) holds the boot loader, BOOT.INI and the XP setup files: do not delete or format it. D: (NTFS) holds Windows.
32-bit x86 programs run through WOW64. More programs and games come with PiXP: see C:\NT4APPS and C:\PIXPPORTS.
Internet Explorer 6 has no TLS 1.2, so most https sites do not open.
The clock is the host's local time; the time zone is Pacific.
Network is QEMU user mode NAT. XP gets 10.0.2.15 by DHCP, the gateway 10.0.2.2 (the host) and the DNS server 10.0.2.3. 127.0.0.1 port 6489 goes to Remote Desktop, once you turn it on (My Computer, Properties, Remote).
Hardware: XP has drivers for NVMe, e1000e, xHCI, Intel HD audio and ramfb. It has none for virtio. Keep gic-version=2: with a GICv3 XP does not start under HVF.
The firmware is EDK II (bin/share/qemu/edk2-aarch64-code.fd). efivars.fd keeps its settings.
The QEMU monitor is in the terminal: quit stops QEMU at once, sendkey ctrl-alt-delete sends the keys to XP.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-aarch64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-aarch64 --version names the commit.
PiXP: https://github.com/danifunker/PiXPSP1
