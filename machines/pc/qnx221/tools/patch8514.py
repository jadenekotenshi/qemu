#!/usr/bin/env python3
"""Patch the QNX Windows 2.2 driver qw.8514 for the LEMU ibm8514 card.

usage: patch8514.py qw.8514 OUT [WIDTHxHEIGHT]

Always: images with an even width were sent as words in an 8-bit command
(0x41b1), so half of the pixels were lost: use the 16-bit one (0x53b1) that
the odd widths and the later qw.ati8514 use.

With a size: modes g=2 (16 colours) and g=4 (256 colours) get that size
instead of 1024x768, the drawing map limits go from 1024 to 2048, and lines
can go past pixel 1500.
"""
import re, struct, sys

SIZE = 70949
MODES = 0xfbfd          # 39 bytes for each mode, from g=0
CRTC = 0xfcdf           # 5 records of 17 words, port order as in 0xfcc5


def word(d, off, old, new):
    have = struct.unpack_from('<H', d, off)[0]
    if have != old:
        sys.exit('at %#x: %#x, not %#x: is this the qw.8514 of 70949 bytes?'
                 % (off, have, old))
    struct.pack_into('<H', d, off, new)


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    d = bytearray(open(sys.argv[1], 'rb').read())
    if len(d) != SIZE:
        sys.exit('%s: %d bytes, not %d' % (sys.argv[1], len(d), SIZE))
    word(d, 0xe071, 0x41b1, 0x53b1)
    if len(sys.argv) == 4:
        w, h = map(int, sys.argv[3].split('x'))
        if w % 8 or not 640 <= w <= 2048 or not 480 <= h <= 1984:
            sys.exit('bad size')
        # code: scissors, the first clear, the height of a filled rectangle
        for off, old in ((0x9a7b, 0x43ff), (0xdc07, 0x43ff), (0x9a7f, 0x33ff),
                         (0xdc15, 0x33ff), (0xdc73, 0x3ff), (0xdc81, 0x3ff),
                         (0xda20, 0x3ff)):
            word(d, off, old, old | 0x7ff)
        # lines: the ends were cut at pixel 1500 (6000 quarters)
        for off in (0xd5df, 0xd5e8, 0xd608, 0xd614, 0xd62b, 0xd634, 0xd654,
                    0xd660):
            word(d, off, 6000, 2048 * 4)
        for mode in (2, 4):
            m = MODES + mode * 39 + 6
            word(d, m, 1024, w)
            word(d, m + 2, 768, h)
            c = CRTC + (mode - 1) * 34
            v = h - 1
            word(d, c + 2 * 4, 0x5fb, (v & ~3) << 1 | v & 3)    # V_DISP
            word(d, c + 2 * 8, 0x7f, w // 8 - 1)                # H_DISP
            # free memory below the picture: left, top, right, bottom
            word(d, c + 2 * 13, 0, 0)
            word(d, c + 2 * 14, 768, h)
            word(d, c + 2 * 15, 0x3ff, 0x7ff)
            word(d, c + 2 * 16, 0x3ff, 0x7ff)
        # the help text, same length
        for t in (b'2) 1024x768,', b'4) 1024x768,'):
            i = d.index(t)
            new = (t[:3] + b'%dx%d,' % (w, h)).ljust(len(t))
            if len(new) <= len(t):
                d[i:i + len(t)] = new
            elif len(new) == len(t) + 1 and d[i + len(t):i + len(t) + 1] == b' ':
                d[i:i + len(new)] = new
    open(sys.argv[2], 'wb').write(d)


main()
