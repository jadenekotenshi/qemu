#!/bin/sh
# Build the IA-64 EFI/SAL/PAL firmware (roms/ia64-firmware) and copy it to
# pc-bios/ia64-firmware.bin, which LEMU ships and installs.
#
# The firmware needs an IA-64 cross compiler. Fedora packages one, so this
# builds in a fedora:44 container with Docker; nothing is installed on the host.
#
#   sh machines/ia64/build-firmware.sh
set -eu
src=$(cd "$(dirname "$0")/../.." && pwd -P)
image=${IA64_FW_IMAGE:-fedora:44}

docker run --rm -v "$src:/src" -w /src/roms/ia64-firmware "$image" sh -ec '
	dnf -q -y --setopt=install_weak_deps=False install \
		binutils-ia64-linux-gnu gcc-ia64-linux-gnu make python3 diffutils \
		>/dev/null
	ia64-linux-gnu-gcc --version | head -1
	make -j"$(nproc)" CROSS=ia64-linux-gnu-
'
cp "$src/roms/ia64-firmware/ia64-firmware.bin" "$src/pc-bios/ia64-firmware.bin"
ls -l "$src/pc-bios/ia64-firmware.bin"
