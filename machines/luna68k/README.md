# OMRON LUNA-68K

`qemu-system-m68k -M luna68k`: the OMRON LUNA SX-9100 of 1989, a UNIX
workstation with a 68030 at 20 MHz, a 1280x1024 screen with 256 colors, SCSI
and Ethernet. It runs UniOS-U 1.40, OMRON's UNIX System V, with X11 and TCP/IP.

Four CPUs run their own firmware: the 68030, a 68000 on the I/O board, a 68020
on the graphics board, which is the console's terminal, and a 68020 on the
Ethernet board (CMC).

## Start

The ROM chips are not in this tree. Put the files of MAME's ROM sets `luna`
and `luna_68k_cmc` in one folder and give it with `-L`:
`0283__ac__8117__1.05.ic88`, `8145__h__3.24.ic108`, `8145__l__3.24.ic100`,
`jaw-2500__rom0__v1.21.rom0`, `jaw-2500__rom1__v1.21.rom1`, `8112_v1_1.ic54`.

    qemu-system-m68k -M luna68k,nvram=nvram.bin -m 16 -L roms \
        -drive if=scsi,bus=0,unit=6,file=unios140.img,format=raw \
        -nic user,model=lance,net=200.10.10.0/24,host=200.10.10.1,hostfwd=tcp:127.0.0.1:2368-200.10.10.2:23

`unios140/` has the scripts of the portable kit luna68k-unios140-lemu, and
`release/mkrelease.sh` packs it.

The machine boots from the disk with SCSI ID 6. UniOS needs about 20 seconds
to the login.

| Option of `-M luna68k` | |
|---|---|
| `nvram=FILE` | keeps the settings of the ROM and the graphics board; made at the first stop |
| `autoboot=off` | the ROM stays at its prompt |
| `diag=on` | the ROM tests the machine first |
| `serial-console=on` | the ROM and the kernel talk on the serial port, also with `-nographic`. The login of UniOS stays on the screen. |

`-m` is 4 to 256, in steps of 4. Only 16 is tested. The serial ports are `-serial`
0 and 1; 2 is the one of the graphics board, where its firmware talks.

## UniOS

- Log in as `root`. Type the next command only when you see the prompt:
  text that you type during the login stays in the line, unseen.
- Stop: `cd /; /etc/shutdown -y -g0 -i0`. That turns the machine off.
  Start again: `cd /; sync; /etc/uadmin 2 1`. Both work only on the console:
  leave X11 first.
- X11: `/usr/bin/X11/xinit /usr/bin/X11/kterm -- /usr/bin/X11/Xsx :0 >& /dev/null`.
  The pointer must be over a window to type there. The kit has this as `startx`.
- X11 is Release 3 with 256 colors (PseudoColor, 8 planes). Color pictures come out
  slanted if their width is not a multiple of 32: a bug of OMRON's, in Xlib and the
  server. Archaic and Micropolis Legacy have a way around it.
- `uwm` takes every click in a window, and the program gets none. The `.uwmrc` of the
  kit gives `uwm` only the clicks with Ctrl.
- Without `>& /dev/null`, the next shutdown hangs, and then the kernel panics
  ("iinactive"). That is a bug of UniOS: X11 sets the console to "append", so
  the login shell keeps `/dev/console` locked while it waits for a command.
  Log out and in again before the shutdown, and it works too.
- The keyboard is Japanese: `:` is the key right of `;`. For the MCP tools the
  layout is `ja`.
- The clock is right: UniOS takes the year 2027.

## Network

- UniOS has no DHCP. Its address is in `/etc/hosts`: the host name of the disk
  is `td2`, 200.10.10.2. The `-nic` line above gives it a NAT network with
  these numbers. For another network, change the address in `/etc/hosts`.
- UniOS has no default route. For computers behind the NAT:
  `/etc/route add default 200.10.10.1 1`, also as the last line of
  `/etc/rc.local`. It has no DNS either.
- inetd has telnet, ftp, rsh and rlogin. There is no `ping` in UniOS.
- telnet shows no `login:`. Type the user name after the first lines. `root`
  may log in only on the console: take another user, then `su`.
- ftp takes only users with a password. It has only the active mode, which
  slirp does not pass: a server outside refuses the PORT command of UniOS.
- Measured with ftp: about 900 KB/s.

## Not there

- The serial ports and the GPIB of the Ethernet board, the floppy controller
  and the printer port.
- The drawing pipeline of the graphics board, but for the clearing of a box.
  The console and the X server of UniOS do not need more.
- A SCSI command that runs during `savevm`. The guest does it again.

## Notes

- The CPUs take turns in one thread. While more than one of them has work, a
  turn is 2 ms. The boards sleep when their firmware has nothing to do, so an
  idle UniOS needs about 3% of a host CPU.
- exec() of UniOS gives the user a new stack page without a PFLUSH. The 68030
  forgets the old one in time, as it has only 22 translations, so here it has
  only 22 too (`atc_limit`).
- The delay loop of the ROM counts 16 of its 32 bits, which was long enough for
  the real CPU. The machine puts a loop with all 32 in its place when it loads
  the ROM: or else the ROM measures its speed wrong and stops at times.
- RUN LED off (bit 24 of 78000000) is the power off. Bit 21 there is the
  level 1 interrupt: the kernel asks itself for its network input with it.

Test: `tests/qtest/luna68k-test.c`. Written with the help of MAME's
`luna_68k.cpp` and `luna_68k_cmc.cpp`.
