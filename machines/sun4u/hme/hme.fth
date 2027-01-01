\ SPDX-License-Identifier: MIT
\ Copyright (C) 2026 Hans Christian Winther-Sorensen
\
\ FCode for a Happy Meal Ethernet card (sunhme, pci108e,1001) in a PCI slot:
\ the device node with the name and the properties that the drivers look for,
\ and the card's own Ethernet address, from the Vital Product Data in its ROM.
\
\ Sun's OpenBoot has a driver for the hme on the Ultra 5/10's board only. A
\ card brings its own FCode; without it the node is a bare `ethernet`, which
\ Solaris has no driver for, with no address of its own.
\
\ Written from the PCI bus binding to IEEE 1275 and from what the
\ open drivers read (NetBSD's and OpenBSD's if_hme_pci.c, Linux's sunhme.c,
\ illumos' hme.c). It holds none of Sun's FCode. It has no open, read and
\ write: the card is there for the operating system, not to boot from.

\ The VPD lies past the image, at 0800: QEMU writes it there with the address
\ of the NIC, and its offset into the header, in the form that Sun's cards
\ have it: 90, the length (0009, big-endian), "NA", 06, the address, 79.
tokenizer[ h# 108e h# 1001 h# 020000 ]tokenizer pci-header

fcode-version2
hex

headerless

02000010 constant bar0		\ the registers
7020 constant /regs
02000030 constant rom-bar	\ the expansion ROM
10000 constant /rom

-1 value rom
6 buffer: mac

: config-l@  ( reg -- l )  my-space + " config-l@" $call-parent  ;
: config-l!  ( l reg -- )  my-space + " config-l!" $call-parent  ;

: map-rom  ( -- )
   0 0 my-space rom-bar or /rom " map-in" $call-parent  to rom
   4 config-l@ ffff and 2 or  4 config-l!	\ memory space on
   30 config-l@ 1 or  30 config-l!		\ the ROM's decoder on
;
: unmap-rom  ( -- )
   30 config-l@ 1 invert and  30 config-l!
   4 config-l@ ffff and 2 invert and  4 config-l!
   rom /rom " map-out" $call-parent  -1 to rom
;

: rom-b@  ( off -- b )  rom + rb@  ;
: rom-w@  ( off -- w )  dup rom-b@  swap 1+ rom-b@  bwjoin  ;

: vpd-off  ( -- off )  18 rom-w@ 8 + rom-w@  ;
: vpd-ok?  ( off -- ok? )
   dup rom-b@ 90 =
   over 3 + rom-b@ ascii N = and
   over 4 + rom-b@ ascii A = and
   swap 5 + rom-b@ 6 = and
;
: mac-property  ( -- )
   map-rom
   vpd-off dup vpd-ok? if
      6 0 do  dup 6 + i + rom-b@  mac i + c!  loop
      mac 6 encode-bytes " local-mac-address" property
   then drop
   unmap-rom
;

" SUNW,hme" encode-string " name" property
" network" encode-string " device_type" property
d# 48 encode-int " address-bits" property
4000 encode-int " max-frame-size" property
c0 encode-int " hm-rev" property

my-address my-space encode-phys  0 encode-int encode+  0 encode-int encode+
0 0 my-space bar0 or encode-phys encode+  0 encode-int encode+  /regs encode-int encode+
0 0 my-space rom-bar or encode-phys encode+  0 encode-int encode+  /rom encode-int encode+
" reg" property

mac-property

fcode-end
pci-header-end
