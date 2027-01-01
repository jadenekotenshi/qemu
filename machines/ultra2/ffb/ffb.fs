\
\ FCode for LEMU's Creator3D (hw/display/sun_ffb.c)
\
\ Adapted from ../../sun4m/cgsix/cgsix.fs, which is adapted from OpenBIOS'
\ cgthree.fs (C) Copyright 2013 Mark Cave-Ayland: GPL-2.0-only, and so is this.
\ SPDX-License-Identifier: GPL-2.0-only
\ build.sh makes pc-bios/QEMU,ffb.bin from it.
\
\ The console is in 24-bit colour, as the drivers of NetBSD, OpenBSD and Linux
\ expect to find it, and draws with the font, rectangle and scroll operations
\ of the FBC. The properties are those of a real card, a 501-4788 in an Ultra 60.
\

fcode-version3

h# 400000 constant ffb-off-dac
h# 600000 constant ffb-off-fbc
h# 1000000 constant ffb-off-8r

-1 value ffb-dac
-1 value ffb-fbc
-1 value fb-addr
\ The size of the mode the card starts in: two placeholders that QEMU
\ fills in when it loads the image (ffb_patch_fcode() in sun_ffb.c)
h# 5a5a5a01 value ffb-w
h# 5a5a5a02 value ffb-h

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
  \ window 0: the 24 bits of buffer A, not through a colour table
  h# 4000 h# 3200 dac!
  h# 4000 h# 3240 dac!
  h# 3f h# 3153 dac!
  \ one window ID for each pixel in the X planes, no overlay, not blanked
  h# 1001 dac@ h# f00 and h# 1001 dac!
  \ no cursor
  h# 100 ffb-dac 8 + rl! 3 ffb-dac h# c + rl!
  \ the timing generator, with the video on
  h# 23 h# 6000 dac!
;

h# ffffff constant white
h# 0 constant black
h# b44164 constant sun-blue

\ What an operation needs, as a driver may have left it otherwise
: fbc-setup ( fbc -- )
  h# 254 fbc!
  h# 869aff h# 200 fbc!
  h# 838383 h# 258 fbc!
  h# ffffffff h# 290 fbc!
;

: fbc-start ( w h x y -- )
  h# 60 fbc! h# 64 fbc! h# 70 fbc! h# 74 fbc!
;

: fill ( w h x y colour -- )
  h# 208 fbc! h# 8 h# 300 fbc! fbc-start
;

: init-fbc ( -- )
  \ every plane of A and B to 0, the X planes with them
  h# 60087aaa fbc-setup
  h# ff h# 294 fbc!
  h# 800 h# 800 h# 0 h# 0 black fill
;

\ Buffer A alone, without the X planes
: text-setup ( -- ) h# 2000706a fbc-setup ;

: >x ( column -- x ) char-width * window-left + ;
: >y ( line -- y ) char-height * window-top + ;

: paper ( -- colour ) inverse-screen? if black else white then ;

\ Lines or columns of the text window to the background
: clear-lines ( n line -- )
  >r #columns char-width * swap char-height * window-left r> >y paper fill
;

: clear-columns ( n column -- )
  >r char-width * char-height r> >x line# >y paper fill
;

: at-xy ( x y -- ) h# 10 lshift or h# 314 fbc! ;

: ffb-draw-character ( char -- )
  text-setup
  inverse? if white black else black white then
  h# 20c fbc! h# 208 fbc!
  char-width h# 318 fbc!
  h# 10000 h# 31c fbc!
  column# >x line# >y at-xy
  >font char-height h# 0 do     ( addr )
    dup c@ h# 18 lshift
    fontbytes h# 1 > if over h# 1 + c@ h# 10 lshift or then
    h# 320 fbc!
    fontbytes +
  loop drop
;

\ The logo is 1 bit per pixel, in lines of whole bytes
: ffb-draw-logo ( line# addr width height -- )
  text-setup
  white h# 20c fbc! sun-blue h# 208 fbc!
  h# 8 h# 318 fbc!
  h# 8 h# 31c fbc!
  h# 0 do                       ( line# addr width )
    rot dup >y i + window-left swap at-xy
    rot rot                     ( line# addr width )
    dup h# 0 do                 ( line# addr width )
      over c@ h# 18 lshift h# 320 fbc!
      swap h# 1 + swap
    h# 8 +loop
  loop
  drop drop drop
;

\ A copy: from line or column to the other, in the order that is safe
: scroll-lines ( n from to -- )
  h# b h# 300 fbc!
  >y h# 68 fbc! window-left h# 6c fbc!
  >r #columns char-width * swap char-height * window-left r> >y fbc-start
;

: scroll-columns ( n from to -- )
  h# b h# 300 fbc!
  >x h# 6c fbc! line# >y h# 68 fbc!
  >r char-width * char-height r> >x line# >y fbc-start
;

: ffb-delete-lines ( n -- )
  text-setup
  #lines line# - min >r
  #lines line# - r@ - dup if dup line# r@ + line# scroll-lines then drop
  r@ #lines r> - clear-lines
;

: ffb-insert-lines ( n -- )
  text-setup
  #lines line# - min >r
  #lines line# - r@ - dup if dup line# line# r@ + scroll-lines then drop
  r> line# clear-lines
;

: ffb-delete-characters ( n -- )
  text-setup
  #columns column# - min >r
  #columns column# - r@ - dup if dup column# r@ + column# scroll-columns then drop
  r@ #columns r> - clear-columns
;

: ffb-insert-characters ( n -- )
  text-setup
  #columns column# - min >r
  #columns column# - r@ - dup if dup column# column# r@ + scroll-columns then drop
  r> column# clear-columns
;

: ffb-erase-screen ( -- )
  text-setup ffb-w ffb-h h# 0 h# 0 paper fill
;

: invert ( w h x y -- )
  text-setup h# 8a8a8a h# 258 fbc! h# 8 h# 300 fbc! fbc-start
;

: ffb-toggle-cursor ( -- )
  char-width char-height column# >x line# >y invert
;

: ffb-invert-screen ( -- ) ffb-w ffb-h h# 0 h# 0 invert ;

: ffb-blink-screen ( -- ) ffb-invert-screen ffb-invert-screen ;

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

    fb-addr to frame-buffer-adr
    default-font set-font
    frame-buffer-adr encode-int " address" property

    \ for the sizes of the text; what draws is replaced
    ffb-w ffb-h ffb-w char-width / ffb-h char-height / fb8-install
    ffb-w #columns char-width * - 2 / to window-left
    ['] ffb-draw-character to draw-character
    ['] ffb-draw-logo to draw-logo
    ['] ffb-delete-lines to delete-lines
    ['] ffb-insert-lines to insert-lines
    ['] ffb-delete-characters to delete-characters
    ['] ffb-insert-characters to insert-characters
    ['] ffb-erase-screen to erase-screen
    ['] ffb-toggle-cursor to toggle-cursor
    ['] ffb-invert-screen to invert-screen
    ['] ffb-blink-screen to blink-screen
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
  h# 4c encode-int " v_freq" property
  h# 0 encode-int " monitor_mode" property
  my-space h# 1c0 - 2/ encode-int " upa-portid" property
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
