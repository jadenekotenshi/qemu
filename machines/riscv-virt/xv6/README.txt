xv6 for RISC-V, MIT's teaching Unix, with TCP/IP, a screen and the Archaic web browser, on QEMU's RISC-V virt machine (64-bit, 3 CPUs, 128 MB)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
xv6 starts in a second and shows the shell, $. There is no login. The shell is in the window and in the terminal at the same time.
MIT's own xv6, unchanged: ./run-mit.sh or run-mit.cmd. It has no network and no screen: use the terminal. Ctrl-A x stops it.
Commands: ls shows them all. cat README, echo hi > f, wc f, mkdir d, grep xv6 README, ls | wc. There is no editor, no ps and no man.
Ctrl-P lists the processes. Ctrl-D in the shell starts a new shell.
To stop, close the window or press Ctrl-A x in the terminal. xv6 has no shutdown command. Its file system has a log: nothing breaks.

Web: archaic is a web browser. It needs WRP, a small proxy, on your computer: https://github.com/tenox7/wrp, for example docker run --rm -p 8080:8080 tenox7/wrp
Then type archaic in xv6. It looks for WRP at 10.0.2.2:8080, which is your computer's port 8080. Elsewhere: archaic HOST:PORT (a number, xv6 has no DNS). Ctrl-Q quits Archaic.
Network: 10.0.2.15 on QEMU user mode NAT. init sets it at the start. ifconfig shows it. ifconfig net0 ADDRESS netmask MASK gateway ADDRESS changes it.
tcpecho answers what you send: type tcpecho in xv6, then telnet 127.0.0.1 10907 on your computer.
Mouse: the pointer is absolute, and the window never grabs it. Only Archaic uses it.

usertests -q runs xv6's own tests in about 3 minutes. The lines "usertrap(): unexpected scause" in it belong to the tests. The end must be ALL TESTS PASSED.

Your own xv6: kernel and fs.img are the files that xv6's make writes (kernel/kernel and fs.img). Copy yours over kernel-mit and fs-mit.img and start ./run-mit.sh.

What is in it
- kernel, fs.img: pandax381/xv6-riscv-net by YAMAMOTO Masaya (commit 449c80d671, 2025-08-22: xv6 with the TCP/IP stack microps and virtio-net, https://github.com/pandax381/xv6-riscv-net), with changes for this kit: the screen (ramfb, 1024 x 768) with a text console, a keyboard and a mouse driver (virtio-input), the system calls gfx and waitio, TCP repairs (source ports, reset, closed connections, the order of segments on more than one CPU), a default gateway and larger kernel stacks. The patch: https://github.com/tenox7/lemu, machines/riscv-virt/xv6/xv6-riscv-lemu.patch.
- kernel-mit, fs-mit.img: mit-pdos/xv6-riscv (commit fa2ddcb, 2026-10-30, https://github.com/mit-pdos/xv6-riscv), no changes.
- archaic: https://github.com/tenox7/archaic.
- LICENSE-xv6: the licence of xv6 (MIT). Built with GCC 14.2.
An idle VM uses about 2% of a host core.
xv6 has no X11.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-riscv64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-riscv64 --version names the commit.
