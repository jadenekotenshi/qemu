#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NetBSD/atari 6.1.4 on the Atari TT030 with a Crazy Dots II colour card (2 MB): its
# screen is a second window. Log in as root and type startcd2 for X on it, 1600 x 1200
# in 256 colours. ./run.sh starts the TT without the card. Options as for run.sh.
exec "$(dirname "$0")/run.sh" crazydots "$@"
