MacMinix 1.5.10.7 (MINIX 1.5 for the Macintosh, Prentice-Hall, 1991) on Mac OS 7.5.3, on QEMU's Quadra 800 (68040, 8 MB, 640x480 screen in 256 colours, SCSI disk)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
MacMinix is Andrew S. Tanenbaum's MINIX 1.5 as a Mac program: the kernel, the memory manager and the file system run inside one Mac application, MacBoot, and the MINIX terminals are Mac windows. The Quadra starts from its ROM (Quadra800.rom, Apple's), Mac OS 7.5.3 starts MacBoot from its Startup Items, and within a minute the TTY 0 window shows a login prompt.
Log in as root, password Geheim, or as ast, password Wachtwoord.
TTY 0 and TTY 1 are two terminals: the Windows menu, or Cmd-0 and Cmd-1 (the Windows key and 0 or 1 on a PC keyboard). The Windows menu also sets the font and its size.
Installed: MacMinix 1.5.10.7 as it came, and nothing else: the ACK C compiler (cc), make, mined, elle, vi, kermit, man, and the source of the kernel, the memory manager, the file system and the commands in /usr/src. The 1.5.10.7 patches are in the MacMinix folder on the Mac disk.
/ is a RAM disk, loaded from the file ROOT at each start: changes there are lost when MacBoot quits. /usr (the file USR, 10 MB) is kept.
Pipelines of three or more commands are very slow (minutes): MacMinix copies each forked process in and out of one memory area. Single commands and pipes of two are fast.
24-bit mode: keep 32-bit addressing off in the Memory control panel, and keep -m 8, the most that 24-bit mode uses. In 32-bit mode MacMinix stops at the first command with a bus error ("Kernel panic: exception in kernel, mm or fs"): its kernel adds a negative 16-bit click offset to a message address without the sign, which only 24-bit mode ignores.
The mouse is seamless: the Mac pointer goes where your pointer is, and the window does not grab it. ./run.sh -M abs-mouse=off (or run.cmd -M abs-mouse=off) gives the old mouse: click in the window to grab it, Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Screen: LEMU's NuBus video card at 640x480 in 256 colours. MAC_W=800 MAC_H=600 ./run.sh starts it at another size (W a multiple of 8). Monitors (more colours) opens only after MacBoot quits: 8 MB is too little for both.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD in a drive at SCSI ID 3.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Network is QEMU user mode NAT. MINIX 1.5 has no network.
Shut down: type sync, log out with Ctrl-D, choose File > Quit in MacBoot, then Special > Shut Down in the Finder: Mac OS shuts down and QEMU exits. MINIX 1.5 has no halt command. Quit MacBoot only after sync, or /usr can break.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
MacMinix 1.5.10.7 as it came, and its manuals: https://files.42718.net/mirror/tenox/os/minix/mac/
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
