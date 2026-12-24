IRIX 5.3 on LEMU's SGI Indy (IP24: R4400 at 150 MHz, 128 MB, Newport 24-bit graphics at 1280x1024, SCSI disk and CD-ROM, Ethernet, HAL2 sound)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Boot: it starts by itself. The login window comes up in less than a minute.
Log in as root, no password: type root and press Return, or double-click the root icon. No account has a password.
Desktop: Indigo Magic (4Dwm). Double-click Console for a shell. The Toolchest at the top left holds the menus.
Compilers: GCC 3.4.6 for C, C++, Fortran 77, Objective-C and Ada (gcc, g++, g77, gnatmake), and SGI's own C 3.19 (cc), with the IRIX and X11 headers and libraries. "ld: WARNING 84" from gcc does no harm.
GNU tools: bash 4.0.44, make 3.82 (gmake), binutils 2.22, coreutils 5.2.1, sed 4.2.1, gawk 3.1.5, m4 1.4.16, bison 2.3, diffutils 2.8.1, gettext and texinfo, from tgcware (Tom G. Christensen's packages for IRIX), in /usr/tgcware. They come after IRIX's own in PATH, so ls, make and rm are still SGI's. root's shell is csh: type bash for bash.
SGI's programs: IRIS Showcase 3.3 (showcase), IRIS Explorer 2.2.2, MediaMail 3.2 and jot. The 3D demos are in /usr/demos/bin: in a shell, cd /usr/demos/bin and then ./atlantis, ./flight, ./newton, ./powerflip, ./ideas or ./buttonfly.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
CD: CD=file.iso ./run.sh (Windows: set CDISO=file.iso, then run.cmd) puts a CD in the drive, and IRIX mounts it on /CDROM. Later, eject in a shell opens the tray, and change scsi0-cd4 file.iso raw in the QEMU monitor puts in another CD.
No window: NOGRAPHIC=1 ./run.sh gives the console in the terminal. At the PROM's menu, type 1. Ctrl-A C switches to the QEMU monitor.
Network is QEMU user mode NAT: IRIX is 10.0.2.15 (hostname IRIS), the gateway is 10.0.2.2, DNS is 10.0.2.3. telnet localhost 45323 reaches IRIX. It listens on this computer only, but root has no password: any user of this computer can log in.
Shut down with System > System Shutdown in the Toolchest: tick "Power off the system", then click Ok. Without the tick IRIX stops at "Okay to power off the system now", and you close the QEMU window then. In a shell: shutdown -y -g0 -i0 -p. system_powerdown in the QEMU monitor presses the Indy's power button. QEMU ends when IRIX is down. Do not close the window while IRIX runs.
irix53.qcow2 is the disk (6 GB, 5.2 GB free in /usr). nvram.bin keeps the PROM's settings, the Ethernet address and the clock. ip24prom.bin is SGI's PROM.
Not there yet: the video input and camera, ISDN and the parallel port.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
The Indy's device models are C ports of those in IRIS by Dominik Behr (https://github.com/techomancer/iris, BSD 3-clause license, bin/LICENSE-IRIS.txt).
QEMU source: https://github.com/tenox7/lemu (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit. Notes: machines/indy/README.md.
