#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds osrt-audit-glibc2.28 (and, with ETC2=1, osrt-etc2-build-glibc2.28):
# the armhf runtime linked against glibc 2.28 with a static C++ runtime, for
# firmware with an older userland or C++ library (ArkOS, muOS, KNULLI
# reporting a missing CXXABI_1.3.15). The launcher picks it when the normal
# osrt-audit cannot start. Adapted from dcrt's tools/build_glibc228.sh.
#
# Needs: zig 0.14 ($ZIG, default "zig"), cmake, curl, and the armhf (or any
# arch) headers for SDL2, GLES/EGL/KHR under $INCLUDE_ROOT (default
# /usr/include). zlib is built from source and linked statically.
# Usage: tools/build-glibc228.sh [build dir]   (default build-glibc228)
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
out=$(realpath -m "${1:-build-glibc228}")
inc=${INCLUDE_ROOT:-/usr/include}
export ZIG="${ZIG:-zig}"
zlib_ver=1.3.1
zlib_sha=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
sys=$out/sysroot
mkdir -p "$sys/usr/include" "$sys/usr/lib"

# Third-party headers only, so zig's own glibc 2.28 headers stay in charge.
# Multiarch copies (SDL's _real_SDL_config.h) are merged in.
for d in SDL2 GLES2 GLES3 KHR EGL; do
  rm -rf "$sys/usr/include/$d"
  cp -rL "$inc/$d" "$sys/usr/include/$d"
  if [ -d "$inc/arm-linux-gnueabihf/$d" ]; then
    cp -rL "$inc/arm-linux-gnueabihf/$d/." "$sys/usr/include/$d/"
  fi
done

# Static zlib, compiled by the same zig toolchain.
if [ ! -f "$sys/usr/lib/libz.a" ]; then
  src=$out/zlib-$zlib_ver
  if [ ! -d "$src" ]; then
    curl -fsSL -o "$out/zlib.tar.gz" \
      "https://github.com/madler/zlib/releases/download/v$zlib_ver/zlib-$zlib_ver.tar.gz"
    echo "$zlib_sha  $out/zlib.tar.gz" | sha256sum -c -
    tar xzf "$out/zlib.tar.gz" -C "$out"
  fi
  cmake -S "$src" -B "$out/zlib-build" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$here/cmake/armhf-glibc228.cmake" \
        -DCMAKE_INSTALL_PREFIX="$out/zlib-install" >/dev/null
  cmake --build "$out/zlib-build" -j --target zlibstatic
  cp "$out/zlib-build/libz.a" "$sys/usr/lib/libz.a"
  cp "$src/zlib.h" "$out/zlib-build/zconf.h" "$sys/usr/include/"
fi

targets=osrt-audit
encoder=OFF
if [ "${ETC2:-0}" = 1 ]; then
  targets="osrt-audit osrt-etc2-build"
  encoder=ON
fi
cmake -S "$here" -B "$out" -DCMAKE_TOOLCHAIN_FILE="$here/cmake/armhf-glibc228.cmake" \
      -DCMAKE_BUILD_TYPE=Release -DOSRT_SYSROOT="$sys" \
      -DOSRT_ZLIB_LIBRARY="$sys/usr/lib/libz.a" \
      -DOSRT_SDL2_INCLUDE_DIR="$sys/usr/include/SDL2" \
      -DOSRT_GLES_INCLUDE_DIR="$sys/usr/include" \
      -DOSRT_ETC2_ENCODER=$encoder
# shellcheck disable=SC2086
cmake --build "$out" -j --target $targets

# zig's libc++ carries DWARF; keep the symbol table for crash reports.
for t in $targets; do
  $ZIG objcopy --strip-debug "$out/$t" "$out/$t-glibc2.28"
  # Refuse a binary that asks for more than glibc 2.28.
  max=$(objdump -T "$out/$t-glibc2.28" | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1)
  echo "$t-glibc2.28: highest symbol version $max"
  case $max in
    GLIBC_2.[0-9]|GLIBC_2.1[0-9]|GLIBC_2.2[0-8]) ;;
    *) echo "needs $max, more than GLIBC_2.28" >&2; exit 1 ;;
  esac
  if objdump -p "$out/$t-glibc2.28" | grep -q 'NEEDED.*libstdc++'; then
    echo "$t-glibc2.28 still needs libstdc++" >&2
    exit 1
  fi
done

# Notices for what is linked in statically: zig's libc++, libc++abi and
# libunwind (Apache-2.0 WITH LLVM-exception) and zlib.
lib=$($ZIG env | sed -n 's/.*"lib_dir": *"\(.*\)".*/\1/p')
for l in libcxx libcxxabi libunwind; do
  cp "$lib/$l/LICENSE.TXT" "$out/$l-LICENSE.txt"
done
cp "$out/zlib-$zlib_ver/LICENSE" "$out/zlib-LICENSE.txt"
