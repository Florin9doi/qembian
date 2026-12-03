#!/usr/bin/env bash
# Cross-build tools/hosted/n9/cpuclk.c (the CPU's real clock; measurement only) for the N9's chroot: build/n9/cpuclk
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot
clang --target=arm-linux-gnueabihf -march=armv7-a -mcpu=cortex-a8 -marm -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld \
	-O2 -o build/n9/cpuclk tools/hosted/n9/cpuclk.c
ls -l build/n9/cpuclk
