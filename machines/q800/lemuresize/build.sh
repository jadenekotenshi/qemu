#!/bin/sh
# Build LEMU Resize with Retro68 in Docker (the image ghcr.io/autc04/retro68,
# amd64; Docker on Apple silicon runs it with Rosetta). It writes
# LemuResize.bin (MacBinary) here: copy it into the Mac's Extensions folder,
# e.g. hcopy -m LemuResize.bin ':System Folder:Extensions:' (the VM off).
# And LemuResizeAUX.bin, the same as an application, for A/UX: see README.md.
cd "$(dirname "$0")" || exit 1
docker run --rm --platform linux/amd64 -v "$PWD":/src -w /src \
	ghcr.io/autc04/retro68:latest sh -c '
	cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=/Retro68-build/toolchain/m68k-apple-macos/cmake/retro68.toolchain.cmake >/dev/null &&
	cmake --build build' || exit 1
cp build/LemuResize.bin build/LemuResizeAUX.bin . && rm -rf build &&
	ls -l LemuResize.bin LemuResizeAUX.bin
