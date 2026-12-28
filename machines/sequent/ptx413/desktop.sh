#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The Motif desktop of the running VM (run.sh), in a window of Xephyr, an X
# server. macOS: install XQuartz. Linux: install Xephyr (Debian and Ubuntu:
# xserver-xephyr, Fedora: xorg-x11-server-Xephyr).
# SIZE=1600x1100 ./desktop.sh is a bigger one.
# The screen has 256 colors: SimCity wants that. DEPTH=24 ./desktop.sh has more.
PATH=$PATH:/opt/X11/bin
x=$(command -v Xephyr) || {
	echo "No Xephyr. macOS: install XQuartz (xquartz.org). Linux: install Xephyr." >&2
	exit 1
}
if [ "$(uname -s)" = Darwin ] && ! xdpyinfo > /dev/null 2>&1; then
	# the DISPLAY that launchd gives a shell can be out of date
	export DISPLAY=:0
	open -a XQuartz
	n=0
	until xdpyinfo > /dev/null 2>&1; do
		n=$((n + 1))
		[ $n -gt 30 ] && { echo "XQuartz does not start." >&2; exit 1; }
		sleep 1
	done
fi
d=1
while [ -e /tmp/.X11-unix/X$d ] || [ -e /tmp/.X$d-lock ]; do d=$((d + 1)); done
# the guest connects to this computer's own address, so Xephyr listens on TCP
exec "$x" :$d -screen "${SIZE:-1152x900}x${DEPTH:-8}" -title "DYNIX/ptx desktop" \
 -listen tcp -port 23413 -query 127.0.0.1 -once
