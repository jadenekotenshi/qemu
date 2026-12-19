RISC iX 1.21 on an Acorn R140 (ARM2, 4 MB, VIDC1a video and sound, the internal ST506 controller with two 64 MB discs, AKA25 Ethernet card)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The R140 starts RISC OS 3.10 from its ROM (riscos310.rom), which runs the boot file on the first ST506 disc (st0.qcow2); that loads RISCiXFS from $.!RISCiX and boots the RISC iX kernel. Multi-user RISC iX is up at the "riscix login:" prompt in about a minute and a half. Hold Shift while it starts to stay in RISC OS instead.
The discs: st0 holds RISC OS (ADFS, the first 4 MB), RISC iX's partition table, the root file system (st0a, with /usr/lib as /usr.lib) and swap (st0b); st1 holds /usr (st1a). Each is 1024 cylinders, 8 heads, 32 sectors of 256 bytes, as the HD63463 takes at most 8 heads.
Log in as root, password "password" (on the console; root is not allowed over telnet).
X11: type x at the login: prompt for the X login (xdm, 640x480 in colour), then choose a Motif or MIT session. Logging out of the session returns to the console.
Network: QEMU's user network. The R140 is 10.0.2.15 (interface et0), the gateway 10.0.2.2, the name server 10.0.2.3. Telnet to it from this machine with: telnet 127.0.0.1 2323
Shut down with /usr/sbin/shutdown -h now or reboot: RISC iX goes back to RISC OS, which boots it again; close the window when the disc activity has stopped (after "syncing disks... done").
cmos.bin keeps the settings (*Configure): monitor type 1 (multisync), mode 27, ADFS drive 4 as the boot drive, and RISCiXFS's Device st0, Unit 0, Partition 0 (the root file system).
The ARM2 runs at a fixed pace (-icount): RISC OS times the processor when it starts and would otherwise see a nonsense speed.
