#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 3.1.1 as run.sh starts it, on the Apple Portrait Display (the built-in video): an
# upright gray monitor, 640x870 with 256 grays. It has its own PRAM, pram-portrait.img: a
# change of monitor sets the Mac back to Black & White, so each monitor keeps its own depth.
AUX_VIDEO=builtin
AUX_SCREEN=640x870x8
AUX_PRAM=pram-portrait.img
export AUX_VIDEO AUX_SCREEN AUX_PRAM
exec "$(dirname "$0")/run.sh" "$@"
