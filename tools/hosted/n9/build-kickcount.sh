#!/usr/bin/env bash
# Cross-build tools/hosted/n9/kickcount.c (LD_PRELOAD bridge-call counter, measurement only) for the N9's GPU chroot.
# Output: build/n9/kickcount.so (push it to /mnt/q/bundle/glserver/ and add it to LD_PRELOAD).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot
clang --target=arm-linux-gnueabihf -march=armv7-a -mfpu=neon -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld -O2 -shared \
	-fPIC tools/hosted/n9/kickcount.c -o build/n9/kickcount.so -ldl
ls -l build/n9/kickcount.so
