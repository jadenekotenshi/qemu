QNX 1.1 (Quantum Software Systems, 1983), the free demonstration disk, on QEMU's ISA PC, made to look like an IBM PC (640 KB, CGA, two floppy drives)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
This is the demo floppy that Quantum gave away. Its screen says: make as many copies of this diskette as you wish, for demonstration only. It is the only QNX 1.1 disk that we know of.
QNX boots from the floppy in a few seconds. At Login: type demo.
A menu opens. F1 to F9 choose a line. 0 and Enter leave a text, F10 leaves a submenu. F3, Inside the QNX Operating System, has the most: multi-tasking, messages between tasks with pictures, file structure, benchmarks.
The demo has no shell prompt and no other user. For a QNX 1 with a shell and a C compiler, see qnx12xt-lemu (QNX 1.2).
F9 copies the disk. First type change fd1 FILE.img raw in the QEMU monitor (the terminal that started run.sh); FILE.img is a 360 KB file, such as a copy of qnx11.img. F9 asks how many 320K floppy drives you have: 2. It formats the second disk, then copies.
To stop, quit QEMU. There is no shutdown.
The demo always runs tasks in the background (the counter of games at the top right), so it uses one host core all the time.
qnx11.img is the original floppy with 9 bytes changed in its boot sector: the boot loader set no stack of its own, and the kernel that it loads overwrote the stack of QEMU's BIOS. Now it puts the stack at 1000:fe00.
The PC parts come from LEMU: isa-pcspk.xt-switches (the system board switches at port 0x62), isa-vga.cga-crtc (keeps 80x25 text when software programs the CGA's 6845), isa-fdc.fixed-rate (the PC floppy adapter has no data rate register), and a floppy controller that reads a sector past EOT as a real uPD765 does: QNX 1.1 reads the 9th sector of each track that way.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
