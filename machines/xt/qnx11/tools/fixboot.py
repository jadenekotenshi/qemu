#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make the QNX 1.1 demo floppy boot on SeaBIOS.

usage: fixboot.py qnx11_demo.img qnx11.img

Its boot sector sets no stack and loads the kernel to 0x600-0x105ff. The IBM
PC has the stack at 0030:0100 then, SeaBIOS has it at 0:7000, in the middle of
the kernel. This sets the stack to 1000:fe00 first, as QNX 1.2 does."""
import sys

d = bytearray(open(sys.argv[1], 'rb').read())
if d[0x9a:0x9f] != bytes.fromhex('ea9ffe0010') or any(d[0x170:0x17a]):
    sys.exit('not the boot sector of the QNX 1.1 demo floppy')
d[0x9b:0x9d] = bytes.fromhex('70ff')            # jmp 1000:ff70, not ff9f
new = bytes.fromhex('8ed0bc00fe')               # mov ss,ax; mov sp,0xfe00
new += b'\xe9' + ((0x9f - (0x170 + len(new) + 3)) & 0xffff).to_bytes(2, 'little')
d[0x170:0x170 + len(new)] = new
open(sys.argv[2], 'wb').write(d)
