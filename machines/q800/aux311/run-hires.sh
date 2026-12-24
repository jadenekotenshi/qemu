#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 3.1.1 as run.sh starts it, on a big screen: LEMU's NuBus video card at 1600x1200
# with millions of colours. AUX_W and AUX_H set another size. It has its own PRAM,
# pram-hires.img. The screen takes the window's size, as in run.sh: in millions of
# colours up to about 2630x1480.
AUX_W=${AUX_W:-1600}
AUX_H=${AUX_H:-1200}
AUX_PRAM=pram-hires.img
export AUX_W AUX_H AUX_PRAM
exec "$(dirname "$0")/run.sh" "$@"
