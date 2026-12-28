SerenityOS (git master 091b027deb, 2026-12-23, x86_64) on QEMU's PC (i440fx, 4 GB, NVMe disk, virtio-gpu screen, Intel HDA sound, e1000 network, UEFI)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
UEFI starts the SerenityOS kernel from the disk. The desktop comes in about half a minute (longer on slow hosts) and logs in as anon by itself. anon's password is foo; root has no password (su in a Terminal).
Mouse: the pointer is absolute and the window never grabs it. The SerenityOS kernel drives the VMware backdoor (QEMU vmmouse).
The terminal shows the firmware and boot messages only: SerenityOS has no login there. Ctrl-A c switches to the QEMU monitor and back. Ctrl-A x stops QEMU at once.
To halt: the Serenity menu (bottom left) > Exit... > Power off computer > OK. QEMU then ends by itself.
SSH: ssh -p 5522 anon@127.0.0.1, password foo (it listens on 127.0.0.1 only). sshd makes its host keys at the first boot.
The login shell is SerenityOS Shell, not a POSIX shell: run bash for sh scripts. /bin (SerenityOS tools) comes before /usr/local/bin (GNU tools) in PATH.
The disk is 32 GB (4 GB used). Built from source with GCC 16.2, with these ports:
  Development: gcc and g++ 16.2, binutils, make, cmake, ninja, git, gdb, python3, perl, tcc, nasm, pkgconf, m4, bison, flex, libtool, patchelf.
  Tools: bash, vim, nano, mc, less, coreutils, grep, sed, gawk, findutils, diffutils, patch, file, tar, gzip, xz, bzip2, zstd, curl, rsync, jq, tree, which, lua, sqlite.
  Libraries: SDL2 (with image, mixer, ttf and net), openssl, glib, ncurses, readline, zlib, and their dependencies.
SerenityOS has no stable ABI: build programs for it inside the VM, or with a cross toolchain from the same SerenityOS source (Meta/serenity.sh, Ports/*/package.sh).
Changes to SerenityOS 091b027deb in this build: LibC posix_spawn ignores signal 0, SIGKILL and SIGSTOP in POSIX_SPAWN_SETSIGDEF (else cmake, through libuv, cannot start programs); the native gcc gets a specs file so that g++ links libgcc_s; port fixes for GCC 16, OpenSSL 4 and a macOS build host.
1 CPU: QEMU gives 2, but SerenityOS uses only the first. Its kernel option smp=on panics in this build.
Network: e1000 on QEMU user mode NAT. SerenityOS gets 10.0.2.15 by DHCP, the gateway 10.0.2.2 (the host) and the DNS server 10.0.2.3.
The firmware is OVMF (EDK II, bin/share/qemu/edk2-x86_64-code.fd). It keeps no settings: the disk's EFI partition holds EFI/BOOT/BOOTX64.EFI (the kernel) and cmdline.txt.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-x86_64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-x86_64 --version names the commit.
SerenityOS: https://github.com/SerenityOS/serenity (BSD 2-clause).
