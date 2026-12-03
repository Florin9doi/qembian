#!/usr/bin/env bash
# Cross-build tools/hosted/n9/hwperf.c (the SGX's HWPerf events through TI's libsrv_um; measurement only) for the
# N9's GPU chroot. Output: build/n9/hwperf (push it to /mnt/q/bundle/glserver/; run it with the GL server's env).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot
TI=$ROOT/build/n9/ti335x-stage/opt/ti335x/lib
clang --target=arm-linux-gnueabihf -march=armv7-a -mfpu=neon -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld -O2 \
	tools/hosted/n9/hwperf.c -o build/n9/hwperf -L$TI -lsrv_um -Wl,--allow-shlib-undefined
ls -l build/n9/hwperf
