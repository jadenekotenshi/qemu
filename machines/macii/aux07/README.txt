A/UX 0.7 on QEMU's Macintosh IIx (68030 and 68882, 8 MB, Apple Macintosh II Video Card, SCSI disk)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
A/UX 0.7 is Apple's beta of 1987: UNIX System V.2 with BSD parts, "UNIX/5.2: unixrl". It has no Finder and no windows: the console is a 640x480 text screen on the Macintosh II Video Card.
It starts without the Mac ROM: QEMU loads the kernel, unix (the same file as /unix on the disk), as A/UX 0.7's own booter did.
At start it asks two questions: press Return (no check of the root file system), then type n and press Return (no check of the other file systems). At login: type root, no password. The shell is csh.
The kernel uses 8 MB of RAM; more does nothing.
No network: the IIx has no Ethernet, and QEMU has no NuBus Ethernet card yet.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.
Shut down with /etc/shutdown as root: answer n (wait 1 minute) and n (no message). When it says ENTER RUN LEVEL, close the window. /etc/reboot starts A/UX again.
Run /etc/shutdown from the login shell (csh). An interactive sh ignores its kill signal, and then this beta kernel panics in disp_close and QEMU stops on a double bus fault.
The disk is aux_beta_compacted.img, made for the Shoebill emulator in 2014. Changed for this kit: in /etc/inittab the console getty is on (it was off) and the system starts at run level 2, and /dev/swap is there for ps.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-m68k" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-m68k --version names the commit.
