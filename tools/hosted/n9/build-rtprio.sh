#!/usr/bin/env bash
# Cross-build tools/hosted/n9/rtprio.c (thread scheduling policy; measurement) for the N9, static: build/n9/rtprio
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
clang --target=arm-linux-gnueabihf -march=armv7-a -mfloat-abi=hard --sysroot=$ROOT/build/n9/sysroot -fuse-ld=lld -O2 \
	-static -o build/n9/rtprio tools/hosted/n9/rtprio.c
ls -l build/n9/rtprio
