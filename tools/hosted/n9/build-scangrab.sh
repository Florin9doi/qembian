#!/bin/bash
# Cross-build tools/hosted/n9/scangrab.c for the N9 (the same toolchain and sysroot as build-glserver.sh).
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd); cd "$ROOT"
SR=$ROOT/build/n9/sysroot; mkdir -p build/n9/tools
clang --target=arm-linux-gnueabihf -march=armv7-a -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld -O2 \
    -I$SR/usr/include/libdrm tools/hosted/n9/scangrab.c -o build/n9/tools/scangrab -ldrm
echo build/n9/tools/scangrab
