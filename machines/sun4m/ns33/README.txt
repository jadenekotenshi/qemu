NeXTSTEP 3.3 for SPARC on a SPARCstation 20 (SuperSPARC-II, 512 MB, CG14 graphics in 24 bit colour, SCSI disk, Lance network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Sun's OpenBoot 2.25 starts the disk by itself. It keeps its settings in nvram.bin. It counts 448 MB, as the CG14 takes one memory slot.
The option that NeXTSTEP needs is in run.sh: without irq-latency-us=250 it hangs, often while it installs. If it still hangs, change it to 500. machines/sun4m/README.md in the QEMU source has the reasons.
The screen is 1280x1024. RES=1600x1280 ./run.sh gives another size, such as 1152x900 or 1600x1280 (Windows: set RES=1600x1280, then run.cmd).
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Network is QEMU user mode NAT: the guest gets 10.0.2.15, and QEMU answers its bootparam, NetInfo and time requests, so the network step of the boot takes about 20 seconds and not minutes. telnet localhost 33420 reaches it, but it refuses root over telnet: make a user with UserManager in /NextAdmin first.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
The terminal holds the QEMU monitor. quit there stops QEMU at once.

To install it yourself, you need the NeXTSTEP 3.3 RISC CD as an image.
1. Make an empty disk: qemu-img create -f qcow2 ns33.qcow2 2G. NeXTSTEP 3.3 makes partitions of at most 2 GB.
2. CD=/full/path/cd.iso ./run.sh (Windows: set ISO=C:\path\cd.iso, then run.cmd)
3. At the ok prompt (Stop-A, or type sendkey stop-a at the (qemu) prompt), type boot cdrom.
4. After the installer's restart the disk starts by itself.
If you make a new nvram.bin (8192 zero bytes), the PROM turns its diagnostic switch on and tries to start from the network. Type setenv diag-switch? false at the ok prompt once.
Shut down: Log Out in the Workspace menu, then Power; type quit at the (qemu) prompt when the screen says it is safe to turn off the computer.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-sparc" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-sparc --version names the commit.
