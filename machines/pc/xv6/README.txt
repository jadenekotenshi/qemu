xv6 for x86-64, MIT's teaching Unix in its 64-bit PC port, on QEMU's PC (2 CPUs, 512 MB, VGA text screen, two IDE disks)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
xv6 starts in a second and shows the shell, $. There is no login. The shell is in the window and in the terminal at the same time.
Commands: ls shows them all. cat README, echo hi > f, wc f, mkdir d, grep xv6 README, ls | wc. There is no editor, no ps and no man.
Ctrl-P lists the processes. Ctrl-D in the shell starts a new shell.
To stop, close the window or press Ctrl-A x in the terminal. xv6 has no shutdown command. Its file system has a log: nothing breaks.
usertests runs xv6's own tests in about a minute, once on each new disk. The lines "trap 14" and "allocuvm out of memory" in it belong to the tests. The end must be ALL TESTS PASSED.
This xv6 has no network and no X11. xv6 with TCP/IP and a web browser: xv6-riscv64-lemu.

Your own xv6: xv6.img and fs.img are the files that make writes. Copy yours over them.

What is in it
- jserv/xv6-x86_64 (commit 117208b, 2023-07-22), https://github.com/jserv/xv6-x86_64: Brian Swetland's 64-bit port of MIT's xv6, kept up by Jim Huang. MIT itself has only a 32-bit x86 xv6 (no longer developed) and a RISC-V one.
- Changes, in the Makefile only: the programs have no debug data, because a file of xv6 has at most 70 KB, and one warning of newer GCCs is off. The patch: https://github.com/tenox7/lemu, machines/pc/xv6/xv6-x86_64.patch.
- LICENSE-xv6: the licence of xv6 (MIT). Built with GCC 14.2.
An idle VM uses about 1% of a host core.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-x86_64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-x86_64 --version names the commit.
