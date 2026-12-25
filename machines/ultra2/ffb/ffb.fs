\
\ FCode for LEMU's Creator3D (hw/display/sun_ffb.c)
\
\ Adapted from ../../sun4m/cgsix/cgsix.fs, which is adapted from OpenBIOS'
\ cgthree.fs (C) Copyright 2013 Mark Cave-Ayland: GPL-2.0-only, and so is this.
\ SPDX-License-Identifier: GPL-2.0-only
\ build.sh makes pc-bios/QEMU,ffb.bin from it.
\
\ The console draws through the 8-bit aperture of the red planes, which the
\ DAC shows through a colour table. The properties are those of a real card,
\ a 501-4788 in an Ultra 60.
\

fcode-version3

h# 400000 constant ffb-off-dac
h# 600000 constant ffb-off-fbc
h# 1000000 constant ffb-off-8r
h# 800 constant ffb-stride

-1 value ffb-dac
-1 value ffb-fbc
-1 value fb-addr
h# 500 value ffb-w
h# 400 value ffb-h

: >phys ( offset -- phys.lo phys.hi )
  my-address + my-space
;

: do-map-in ( offset size -- virt )
  >r >phys r> " map-in" $call-parent
;

: reg, ( encoded offset size -- encoded )
  >r >phys encode-phys encode+
  0 encode-int encode+ r> encode-int encode+
;

\
\ The DAC: an address and a data register
\

: dac! ( data reg# -- )
  ffb-dac rl! ffb-dac 4 + rl!
;

: dac@ ( reg# -- data )
  ffb-dac rl! ffb-dac 4 + rl@
;

: fbc! ( data offset -- )
  ffb-fbc + rl!
;

external

: color! ( r g b c# -- )
  h# 2000 + >r        ( r g b )
  h# 10 lshift swap   ( r b' g )
  8 lshift or or      ( bgr )
  r> dac!
;

headerless

: init-dac ( -- )
  \ window 0: 8 bits of the red planes of buffer A, through colour table 0
  h# 1100 h# 3200 dac!
  h# 1100 h# 3240 dac!
  h# 3f h# 3153 dac!
  \ one window ID for each pixel in the X planes, no overlay, not blanked
  h# 1001 dac@ h# f00 and h# 1001 dac!
  \ no cursor
  h# 100 ffb-dac 8 + rl! 3 ffb-dac h# c + rl!
  \ the timing generator, with the video on
  h# 23 h# 6000 dac!
;

: init-fbc ( -- )
  \ every plane of A and B to 0, the X planes with them
  h# 60087aaa h# 254 fbc!
  h# 869aff h# 200 fbc!
  h# 838383 h# 258 fbc!
  h# ffffffff h# 290 fbc!
  h# ff h# 294 fbc!
  h# 0 h# 208 fbc!
  h# 8 h# 300 fbc!
  h# 0 h# 60 fbc! h# 0 h# 64 fbc!
  h# 800 h# 70 fbc! h# 800 h# 74 fbc!
  \ then buffer A alone, without the X planes
  h# 2000706a h# 254 fbc!
;

: map-regs ( -- )
  ffb-off-dac h# 2000 do-map-in to ffb-dac
  ffb-off-fbc h# 2000 do-map-in to ffb-fbc
  ffb-off-8r h# 400000 do-map-in to fb-addr
;

" SUNW,ffb" device-name
" display" device-type
" SUNW,501-4788" model

: ffb-install ( -- )
  ffb-dac -1 = if
    map-regs
    init-dac
    init-fbc

    \ the palette of Sun's "Writing FCode Programs"
    h# ff h# ff h# ff h# 0  color!    \ Background white
    h# 0  h# 0  h# 0  h# ff color!    \ Foreground black
    h# 64 h# 41 h# b4 h# 1  color!    \ SUN-blue logo

    fb-addr to frame-buffer-adr
    default-font set-font
    frame-buffer-adr encode-int " address" property

    \ fb8 has the width for the length of a line: this puts the text in the
    \ part of it that shows
    ffb-stride ffb-h ffb-w char-width / over char-height / fb8-install
    ffb-w #columns char-width * - 2 / to window-left
  then
;

: ffb-init ( -- )
  0 0 encode-bytes
  h# 0 h# 400 reg,
  h# 400000 h# 200000 reg,
  h# 600000 h# 200000 reg,
  h# 1000000 h# 400000 reg,
  h# 1400000 h# 400000 reg,
  h# 1800000 h# 400000 reg,
  h# 1c00000 h# 400000 reg,
  h# 2000000 h# 1000000 reg,
  h# 3000000 h# 1000000 reg,
  h# 4000000 h# 400000 reg,
  h# 4400000 h# 400000 reg,
  h# 4800000 h# 400000 reg,
  h# 4c00000 h# 400000 reg,
  h# 5000000 h# 1000000 reg,
  h# 6000000 h# 2000000 reg,
  h# 9000000 h# 800000 reg,
  h# 9800000 h# 800000 reg,
  h# a000000 h# 1000000 reg,
  h# b000000 h# 800000 reg,
  h# b800000 h# 800000 reg,
  h# c000000 h# 400000 reg,
  h# c800000 h# 800000 reg,
  h# d000000 h# 800000 reg,
  h# d800000 h# 800000 reg,
  " reg" property

  ffb-w encode-int " width" property
  ffb-h encode-int " height" property
  ffb-w encode-int " linebytes" property
  ffb-w encode-int " awidth" property
  h# 8 encode-int " depth" property
  h# 4c encode-int " v_freq" property
  h# 0 encode-int " monitor_mode" property
  h# 1e encode-int " upa-portid" property
  h# 5 encode-int " interrupts" property
  0 0 encode-bytes " upa-interrupt-slave" property
  h# 33 encode-int " board_type" property
  h# 1 encode-int " ramdac_rev" property
  h# 3241906d encode-int " fbc_reg_id" property
  " ISO8859-1" encode-string " character-set" property

  ['] ffb-install is-install
;

ffb-init

end0
