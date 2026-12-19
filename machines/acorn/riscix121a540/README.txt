RISC iX 1.21 on an Acorn A540 (ARM3, 8 MB, VIDC1a video and sound, AKA31 SCSI card with a 270 MB disc, AKA25 Ethernet card)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The A540 starts RISC OS 3.10 from its ROM (riscos310.rom), which runs the boot file on the SCSI disc (hd.qcow2); that loads RISCiXFS from $.!RISCiX and boots the RISC iX kernel. Multi-user RISC iX is up at the "riscix login:" prompt in under a minute. Hold Shift while it starts to stay in RISC OS instead.
Log in as root, password "password" (on the console; root is not allowed over telnet).
X11: type x at the login: prompt for the X login (xdm, 640x480 in colour), then choose a Motif or MIT session. Logging out of the session returns to the console.
Network: QEMU's user network. The A540 is 10.0.2.15 (interface et0), the gateway 10.0.2.2, the name server 10.0.2.3. Telnet to it from this machine with: telnet 127.0.0.1 2323
Shut down with /usr/sbin/shutdown -h now or reboot: RISC iX goes back to RISC OS, which boots it again; close the window when the disc activity has stopped (after "syncing disks... done").
The SCSI card's ROM is aka31.rom (SCSIFS); cmos.bin keeps the settings (*Configure): monitor type 1 (multisync), mode 27, SCSIFS drive 4 as the boot drive, and RISCiXFS's Device sd0, Unit 0, Partition 0 (the root file system).
The ARM3 runs at a fixed pace (-icount): RISC OS times the processor when it starts and would otherwise see a nonsense speed.
