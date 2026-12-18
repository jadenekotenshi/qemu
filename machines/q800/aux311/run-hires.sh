#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 3.1.1 as run.sh starts it, on a big screen: LEMU's NuBus video card (nubus-lemufb)
# in slot C, 1600x1200 with millions of colours. The built-in video has no monitor, so
# the card is the only screen. AUX_W and AUX_H set another size. It has its own PRAM,
# pram-hires.img.
AUX_PRAM=pram-hires.img
export AUX_PRAM
exec "$(dirname "$0")/run.sh" -M q800,builtin-video=off \
	-device nubus-lemufb,width="${AUX_W:-1600}",height="${AUX_H:-1200}" "$@"
