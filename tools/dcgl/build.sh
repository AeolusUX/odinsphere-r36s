#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds dcgl: dcgl-server (aarch64) and the 32-bit stand-in
# libSDL2-2.0.so.0 (armhf) that streams dcrt's GL calls to it. Used on muOS
# for PowerVR devices (A133P), which have no 32-bit GPU driver.
# Needs zig 0.14 ($ZIG, default "zig") and python3; nothing else, since both
# sides load SDL and GL at run time.
# Usage: tools/dcgl/build.sh [out dir]   (default build-dcgl)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath -m "${1:-build-dcgl}")
ZIG=${ZIG:-zig}
mkdir -p "$out/gen"
python3 "$here/gen.py" "$out/gen"
warn="-Wall -Wno-unused-function"
$ZIG cc -target aarch64-linux-gnu.2.28 -O2 -s $warn -I"$out/gen" -I"$here" \
  -o "$out/dcgl-server" "$here/server.c" -ldl
$ZIG cc -target arm-linux-gnueabihf.2.28 -mcpu=cortex_a7 -O2 -s $warn -fPIC -shared -fvisibility=hidden \
  -I"$out/gen" -I"$here" -Wl,-soname,libdcglshim.so \
  -o "$out/libSDL2-2.0.so.0" "$here/client.c" -ldl -lpthread
file "$out/dcgl-server" "$out/libSDL2-2.0.so.0" 2>/dev/null || ls -l "$out"
