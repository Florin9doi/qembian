#!/usr/bin/env bash
# Cross-build tools/hosted/n9/targetprobe.c (cost of one frame per kind of render target; measurement only) for the
# N9's GPU chroot. Output: build/n9/targetprobe (push it to /mnt/q/bundle/glserver/).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot
T="--target=arm-linux-gnueabihf -march=armv7-a -mfpu=neon -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld"
export PKG_CONFIG_SYSROOT_DIR=$SR PKG_CONFIG_LIBDIR=$SR/usr/lib/arm-linux-gnueabihf/pkgconfig:$SR/usr/share/pkgconfig:$SR/usr/lib/pkgconfig
clang $T -O2 -o build/n9/targetprobe tools/hosted/n9/targetprobe.c $(pkg-config --cflags --libs epoxy gbm)
ls -l build/n9/targetprobe
