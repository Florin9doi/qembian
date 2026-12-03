#!/usr/bin/env bash
# Cross-build tools/hosted/n9/planeprobe.c (does the display controller scale the guest screen to the panel?;
# measurement only). Output: build/n9/planeprobe.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot
T="--target=arm-linux-gnueabihf -march=armv7-a -mfpu=neon -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld"
export PKG_CONFIG_SYSROOT_DIR=$SR PKG_CONFIG_LIBDIR=$SR/usr/lib/arm-linux-gnueabihf/pkgconfig:$SR/usr/share/pkgconfig:$SR/usr/lib/pkgconfig
clang $T -O2 -o build/n9/planeprobe tools/hosted/n9/planeprobe.c $(pkg-config --cflags --libs libdrm)
ls -l build/n9/planeprobe
