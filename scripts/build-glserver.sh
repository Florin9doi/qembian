#!/usr/bin/env bash
# Build the host GL server of the hosted EKA2 board: src/hosted/glserver (syborg_gl.c from the QEMU board,
# unchanged, against a QEMU shim). Needs what the QEMU board's GL needs: epoxy, glib, the syvg library
# (scripts/build-syvg.sh -> build/syvg/libsyvg.a). Output: build/hosted/glserver/glserver
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"
[ -f build/syvg/libsyvg.a ] || scripts/build-syvg.sh
O="${GLSERVER_OUT:-build/hosted/glserver}"     # GLSERVER_OUT: another output directory (tests)
# GLSERVER_DIAG=0: a release build (SYGL_DIAG=0: no statistics, trace, skips or debug hooks; syborg_gl.c). Default 1.
DIAG="${GLSERVER_DIAG:-1}"
mkdir -p "$O"
HW=src/qemu-syborg/hw/arm
SRCS=(src/hosted/glserver/glserver.c src/hosted/glserver/*.h "$HW"/syborg_gl*.c "$HW"/syborg_gl*.h src/hosted/glserver/shim/qemu_shim.h
      src/hosted/include/board/syborg_glchan.h)
# an empty or non-executable output counts as missing, and the link goes to a temporary file renamed on success.
# Bug 2026-11-13: a link interrupted mid-way left a 0-byte glserver newer than every source; every later run took it
# for up to date and failed with "Permission denied" (tests/build_glserver_test.py).
if [ ! -s "$O/glserver" ] || [ ! -x "$O/glserver" ] || \
   [ "$(cat "$O/.diag" 2>/dev/null)" != "$DIAG" ] || \
   [ -n "$(find "${SRCS[@]}" build/syvg/libsyvg.a -newer "$O/glserver" 2>/dev/null)" ]; then
  trap 'rm -f "$O/glserver.tmp.$$"' EXIT
  # syborg_gl.c includes syvg.h and vg2_fn.h from its own directory in the QEMU tree (build-qemu-modern.sh
  # copies them there): here they come from src/syvg
  # --kms (a phone's own panel): built when gbm and libdrm are there
  KMS_CFLAGS= KMS_LIBS=
  if pkg-config --exists gbm libdrm; then
    KMS_CFLAGS="-DGLSERVER_KMS $(pkg-config --cflags gbm libdrm)"; KMS_LIBS="$(pkg-config --libs gbm libdrm)"
  fi
  ${CC:-gcc} -O2 -g -std=gnu11 -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
    -Isrc/hosted/glserver/shim -I"$HW" -Isrc/syvg -Isrc/hosted/include/board \
    $(pkg-config --cflags glib-2.0 epoxy) $KMS_CFLAGS -DSYGL_DIAG="$DIAG" \
    -o "$O/glserver.tmp.$$" src/hosted/glserver/glserver.c build/syvg/libsyvg.a \
    $(pkg-config --libs glib-2.0 epoxy) $KMS_LIBS -lstdc++ -lm -lpthread
  mv -f "$O/glserver.tmp.$$" "$O/glserver"
  echo "$DIAG" > "$O/.diag"
fi
ls -l "$O/glserver"
