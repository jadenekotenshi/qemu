Professional MachTen 2.3 (Tenon Intersystems, 1996) on Mac OS 7.5.3, on QEMU's Quadra 800 (68040, 128 MB, LEMU's NuBus video card at 1920x1080 in 256 colours, SCSI disk, SONIC Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
MachTen is 4.3BSD UNIX on a Mach kernel that runs as a Mac program. The Quadra starts from its ROM (Quadra800.rom, Apple's), Mac OS 7.5.3 starts MachTen from its Startup Items, and within a minute the MachTen Console window shows a login prompt.
Log in as root, no password: in the MachTen Console window, with telnet localhost 23023, or with ftp localhost 23021. Both ports listen on this computer only. The Mac OS Finder stays usable next to MachTen.
Installed: gcc 2.7.2 (cc), gdb, make, flex, yacc, gawk and RCS, NCSA httpd in /usr/local/etc/httpd, and X11R6 in /usr/X11R6 with XMachTen, an X server that draws in a Mac window, and xterm, xv, xearth, xlock and NCSA Mosaic.
Also in /usr/local/bin, which is in root's PATH: bash 2.05b, pico 4.9, ue (MicroEMACS 4.0), less 382, zip 3.0, unzip 5.52, joe 1.0.8, bzip2 1.0.8 and screen 4.0.3. These programs, their source and how they were built: https://files.42718.net/mirror/tenox/os/machten/apps/
X11: log in as root in the MachTen Console window. MachTen opens its own terminal window; press Cmd-T there (the Windows key and T on a PC keyboard) to start XMachTen with olvwm and an xterm. File > Close Window ends X. xinit from telnet does not work.
Resizable screen: drag the edge of the window, or go full screen with Ctrl-Alt-F (Ctrl-Option-F on a Mac, again to go back), and a second later Mac OS takes the window's size (LemuResize in the Extensions folder does it), up to 3840x2160 (4K) in 256 colours. X11 takes the screen's size when it starts, and while it runs the screen keeps that size: close X11, and the screen follows the window. Monitors in Control Panels, Options, lists 26 sizes from 512x342 to 3840x2160. MAC_W and MAC_H set the start size, e.g. MAC_W=1280 MAC_H=1024 ./run.sh (the width a multiple of 8). MAC_RESIZE=off ./run.sh keeps a fixed size. Not with -display cocoa.
Screenshot: Ctrl-Alt-S (Ctrl-Option-S on a Mac) saves the screen as a PNG file on your Desktop (the home folder if there is none), named after the VM and the time.
The mouse is seamless: the Mac pointer goes where your pointer is, in Mac OS, MachTen and X11, and the window does not grab it. ./run.sh -M abs-mouse=off (or run.cmd -M abs-mouse=off) gives the old mouse: click in the window to grab it, Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD in a drive at SCSI ID 3.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT on 192.168.1.0/24: MachTen is 192.168.1.23 (hostname machten), the host side is 192.168.1.10, and QEMU is the gateway and DNS at 192.168.1.1, so MachTen reaches the Internet.
Keep 32-bit addressing on in the Memory control panel: MachTen does not run in 24-bit mode.
Shut down with halt as root: MachTen quits, Mac OS shuts down and QEMU exits.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
