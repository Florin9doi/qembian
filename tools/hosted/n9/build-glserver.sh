#!/usr/bin/env bash
# Cross-build the hosted GL server (src/hosted/glserver, with --kms) for the N9: clang -> armv7 hard-float glibc,
# against the Devuan/Leste sysroot build/n9/sysroot (tools/hosted/n9/mkrootfs.py). Same sources and flags as
# scripts/build-glserver.sh + scripts/build-syvg.sh. Output: build/n9/glserver/glserver (run in the phone's chroot).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
SR=$ROOT/build/n9/sysroot; O=build/n9/glserver; mkdir -p $O
T="--target=arm-linux-gnueabihf -march=armv7-a -mfpu=neon -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld"
export PKG_CONFIG_SYSROOT_DIR=$SR PKG_CONFIG_LIBDIR=$SR/usr/lib/arm-linux-gnueabihf/pkgconfig:$SR/usr/share/pkgconfig
SYVG_OUT=build/n9/syvg SYVG_CXX="clang++ $T" SYVG_AR=llvm-ar scripts/build-syvg.sh >/dev/null
HW=src/qemu-syborg/hw/arm
clang $T -O2 -g -std=gnu11 -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
	-Isrc/hosted/glserver/shim -I"$HW" -Isrc/syvg -Isrc/hosted/include/board \
	$(pkg-config --cflags glib-2.0 epoxy gbm libdrm) -DGLSERVER_KMS \
	-o $O/glserver src/hosted/glserver/glserver.c build/n9/syvg/libsyvg.a \
	$(pkg-config --libs glib-2.0 epoxy gbm libdrm) -lstdc++ -lm -lpthread
file $O/glserver; ls -l $O/glserver
