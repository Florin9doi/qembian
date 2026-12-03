#!/usr/bin/env bash
# Build the sgxclk measurement module against the N9 kernel's build tree (build/n9/kbuild). Output: build/n9/sgxclk.ko
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"; cd "$ROOT"
D=build/n9/sgxclk-mod; mkdir -p $D; cp tools/hosted/n9/sgxclk/sgxclk.c tools/hosted/n9/sgxclk/Makefile $D/
make -C build/n9/linux O=$ROOT/build/n9/kbuild ARCH=arm LLVM=1 M=$ROOT/$D modules >/dev/null
cp $D/sgxclk.ko build/n9/sgxclk.ko; ls -l build/n9/sgxclk.ko
