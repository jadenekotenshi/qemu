#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Make the source archive of the guest library for IRIX 5.3: iris-guest-tools at the
# commit that irix53.patch is for, the patch, and the files in new/, in one flat folder.
# usage: mksrc.sh OUT.tar     (then in IRIX: tar xf OUT.tar; cd hostgl; sh build.sh)
set -e
[ $# -eq 1 ] || { echo "usage: $0 OUT.tar" >&2; exit 1; }
url=https://github.com/atomchild411/iris-guest-tools.git
commit=89253f840ca74939b02d76bcab41f4297c321575
here=$(cd "$(dirname "$0")" && pwd)
out=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
git clone -q "$url" "$t/up"
git -C "$t/up" checkout -q "$commit"
mkdir "$t/hostgl"
cp "$t"/up/gl/*.[ch] "$t"/up/irisgl/*.[ch] "$t/up/hostcall/hostcall_trap32.s" "$t/hostgl/"
(cd "$t/hostgl" && patch -s -p1 < "$here/irix53.patch")
cp -R "$here"/new/* "$here/build.sh" "$here/install.sh" "$here/LICENSE" "$t/hostgl/"
COPYFILE_DISABLE=1 tar --format ustar -C "$t" -cf "$out" hostgl
