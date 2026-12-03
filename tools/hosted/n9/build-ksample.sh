#!/usr/bin/env bash
# Cross-build tools/hosted/n9/ksample.c (system-wide CPU sampler with kernel call chains; measurement only) for the
# N9 (static: runs outside the chroot as root): build/n9/ksample
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot
# syscall names from the N9 kernel's table (common/eabi rows: number name)
awk '$1 ~ /^[0-9]+$/ && ($2 == "common" || $2 == "eabi") {print $1, $3}' build/n9/linux/arch/arm/tools/syscall.tbl | \
	awk 'BEGIN{print "static const char *SysName[] = {"} {printf "  [%d] = \"%s\",\n", $1, $2} END{print "};"}' \
	> build/n9/ksample-sysnames.h
clang --target=arm-linux-gnueabihf -march=armv7-a -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld -O2 -static -I build/n9 \
	-o build/n9/ksample tools/hosted/n9/ksample.c
ls -l build/n9/ksample
