#!/usr/bin/env bash
# Build the EKA1 / Communicator boards for the browser (WebAssembly) and assemble the static site, docs/web.md.
#   scripts/build-qemu-wasm.sh [TARGET...]      TARGET: i386 (Nokia 9000/9110, default), arm (the ARM phones)
#   scripts/build-qemu-wasm.sh site             only re-copy the page files (src/qemu-ngage/web/site/)
#   scripts/build-qemu-wasm.sh dockerfile       only prepare the tree and the toolchain's Dockerfile (CI builds
#                                               the image itself, with its layer cache: .github/workflows/web.yml)
# Its own patched QEMU tree in build/qemu-wasm/: the same tree steps as the native scripts/build-qemu-ngage.sh
# (a copy: a board, patch or Kconfig change there must be made here too), plus src/qemu-ngage/web/web-ui.c
# (screen + keys for the page). Compiled with Emscripten in the container image
# qembian-emsdk:wasm64, made from QEMU's own tests/docker/dockerfiles/emsdk-wasm64-cross.docker (built here
# when missing; docker, else podman with $CONTAINER=podman). QEMU's TCG interpreter (no JIT in wasm).
# Output: build/web/site/ (index.html, js/, data/ (our reply tables), qemu/qemu-system-*.{js,wasm}), servable as
# static files (GitHub Pages).
# No firmware goes in: the page asks for the phone's ROM dump and keeps it in the browser.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"
B=build/qemu-wasm
SITE=build/web/site
IMAGE=${QEMBIAN_EMSDK_IMAGE:-qembian-emsdk:wasm64}
ENGINE=${CONTAINER:-docker}
mkdir -p "$B" build/logs "$SITE/qemu"

site() {
  cp -r src/qemu-ngage/web/site/. "$SITE/"
  # our modem reply tables (written for the boards): only those a model names in js/models.js ('data/NAME')
  mkdir -p "$SITE/data"
  for f in $(grep "files:" src/qemu-ngage/web/site/js/models.js | grep -o "'data/[A-Za-z0-9._-]*'" | tr -d "'" | sort -u); do
    cp "src/qemu-ngage/${f#data/}" "$SITE/$f"
  done
  echo "site: $SITE"
}
if [ "${1:-}" = site ]; then site; exit 0; fi
TARGETS=("${@:-i386}")

# ---- the QEMU tree: pinned tarball, our boards, patches/qemu-ngage, Kconfig / meson entries (idempotent) ----
VER=11.1.3
SRC=$B/qemu-$VER
mkdir -p "$B"
TAR=downloads/qemu-$VER.tar.xz
if [ ! -f "$TAR" ]; then      # only this tarball (CI has no use for the rest of sources.lock)
  read -r _ _ url sum < <(grep "^file qemu-$VER.tar.xz " sources.lock)
  mkdir -p downloads
  curl -fSL --retry 5 -o "$TAR" "$url"
  echo "$sum  $TAR" | sha256sum -c --quiet
fi
[ -d "$SRC" ] || tar -C "$B" -xJf "$TAR"

# A meson.build edit only when its text changes: a new mtime makes every build dir regenerate (slow)
meson_edit() {   # meson_edit FILE SED-SCRIPT...
  local f=$1 t; shift
  t=$(mktemp); cp "$f" "$t"
  for e in "$@"; do sed -i "$e" "$t"; done
  if cmp -s "$f" "$t"; then rm -f "$t"; else cat "$t" > "$f"; rm -f "$t"; fi
}

# A board file is copied only when its content differs, so an unchanged one is not recompiled
put() {          # put SRC... DIR
  local d=${!#} f
  for f in "${@:1:$#-1}"; do cmp -s "$f" "$d/${f##*/}" || cp "$f" "$d/"; done
}

# ---- ARM boards ----
put src/qemu-ngage/hw/arm/ngage*.[ch] src/qemu-ngage/hw/arm/semc_simcard.[ch] src/qemu-ngage/hw/arm/nokia9500*.[ch] src/qemu-ngage/hw/arm/nokia7710*.[ch] src/qemu-ngage/hw/arm/nokia6630*.[ch] src/qemu-ngage/hw/arm/p910i*.[ch] src/qemu-ngage/hw/arm/p800*.[ch] src/qemu-ngage/hw/arm/nokia9210*.[ch] src/qemu-ngage/hw/arm/siemens_sx1*.[ch] src/qemu-ngage/hw/arm/r380*.[ch] "$SRC/hw/arm/"
# ngage-only QEMU changes (patches/qemu-ngage/*.patch); each is applied once per tree
for p in patches/qemu-ngage/*.patch; do
  [ -e "$p" ] || continue
  m="$SRC/.applied-$(basename "$p")"
  [ -f "$m" ] && continue
  patch -d "$SRC" -p1 --forward -s < "$p" && touch "$m"
done
grep -q 'config NGAGE' "$SRC/hw/arm/Kconfig" || cat >> "$SRC/hw/arm/Kconfig" <<'K'

config NGAGE
    bool
    default y
    depends on TCG && ARM
    select PFLASH_CFI01
    select OMAP
K
FILES=$(cd src/qemu-ngage/hw/arm && ls ngage*.c semc_simcard.c nokia9500*.c nokia7710*.c nokia6630*.c p910i*.c p800*.c nokia9210*.c siemens_sx1*.c r380*.c | sed "s/.*/'&'/" | paste -sd, -)
meson_edit "$SRC/hw/arm/meson.build" "/CONFIG_NGAGE/d" "1a arm_common_ss.add(when: 'CONFIG_NGAGE', if_true: files($FILES))"

# ---- x86 Communicators: Nokia 9000 (-M nokia9000), 9110 (-M nokia9110) ----
put src/qemu-ngage/hw/i386/nokia9*.c "$SRC/hw/i386/"
# the IR link (nokia9_irport.c) is the ARM phones' own (ngage_irlink.c, docs/eka1-ngage.md "Infrared")
put src/qemu-ngage/hw/arm/ngage_irlink.[ch] "$SRC/hw/i386/"
grep -q 'config NOKIA9000' "$SRC/hw/i386/Kconfig" || cat >> "$SRC/hw/i386/Kconfig" <<'K'

config NOKIA9000
    bool
    default y
    depends on I386
    select ISA_BUS
    select I8259
    select I8254
    select MC146818RTC
    select SERIAL_ISA
    select PFLASH_CFI01
K
# --without-default-devices ignores "default y": the board is switched on in the target's device list
grep -q 'CONFIG_NOKIA9000=y' "$SRC/configs/devices/i386-softmmu/default.mak" ||
  echo 'CONFIG_NOKIA9000=y' >> "$SRC/configs/devices/i386-softmmu/default.mak"
FILES=$( (cd src/qemu-ngage/hw/i386 && ls nokia9*.c; echo ngage_irlink.c) | sed "s/.*/'&'/" | paste -sd, -)
meson_edit "$SRC/hw/i386/meson.build" "/CONFIG_NOKIA9000/d" \
  "/^i386_ss = ss.source_set()/a i386_ss.add(when: 'CONFIG_NOKIA9000', if_true: files($FILES))"
cmp -s src/qemu-ngage/web/web-ui.c "$SRC/ui/web-ui.c" || cp src/qemu-ngage/web/web-ui.c "$SRC/ui/web-ui.c"
grep -q "web-ui.c" "$SRC/ui/meson.build" ||
  echo "system_ss.add(when: 'CONFIG_SOFTMMU', if_true: files('web-ui.c'))" >> "$SRC/ui/meson.build"

# the toolchain: QEMU's own emsdk Dockerfile; zlib.net keeps only its latest release, so the pinned zlib
# comes from zlib's GitHub releases
sed 's|https://zlib.net/zlib-$ZLIB_VERSION.tar.xz|https://github.com/madler/zlib/releases/download/v$ZLIB_VERSION/zlib-$ZLIB_VERSION.tar.xz|' \
  "$SRC/tests/docker/dockerfiles/emsdk-wasm64-cross.docker" > "$B/emsdk-wasm64.docker"
if [ "${1:-}" = dockerfile ]; then echo "$B/emsdk-wasm64.docker (context $SRC/tests/docker)"; exit 0; fi
if ! $ENGINE image inspect "$IMAGE" >/dev/null 2>&1; then
  echo "building the toolchain image $IMAGE (once; long)"
  DOCKER_BUILDKIT=1 $ENGINE build -t "$IMAGE" -f "$B/emsdk-wasm64.docker" \
    "$SRC/tests/docker" > build/logs/emsdk-image.log 2>&1 ||
    { tail -20 build/logs/emsdk-image.log; exit 1; }
fi

# Emscripten link settings [inferred: sizes picked for one 486 / ARM9 guest, not measured]:
#  PROXY_TO_PTHREAD  QEMU's main loop in a worker, the page's thread stays free for the canvas and keys
#  MODULARIZE        the page makes the module (site/js/app.js), with its arguments and files
#  --profiling-funcs keeps function names in the .wasm: readable stacks in the browser console (a few % size)
LDFLAGS="-sPROXY_TO_PTHREAD=1 -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=256MB -sSTACK_SIZE=4MB
 -sDEFAULT_PTHREAD_STACK_SIZE=2MB -sPTHREAD_POOL_SIZE=8 -sMODULARIZE=1
 -sENVIRONMENT=web,worker -sFORCE_FILESYSTEM=1 -sEXIT_RUNTIME=1
 -sEXPORTED_RUNTIME_METHODS=FS,HEAPU8 -sEXPORTED_FUNCTIONS=_main,_web_key,_web_pointer,_web_frame_done --profiling-funcs"
LDFLAGS=$(echo $LDFLAGS)

for t in "${TARGETS[@]}"; do
  case "$t" in
    i386) extra="--without-default-devices" ;;
    arm)  extra="" ;;
    *) echo "unknown target $t (i386, arm)" >&2; exit 1 ;;
  esac
  bd=$B/build-$t
  # the link flags are fixed at configure time: a change of them configures afresh
  if [ -f "$bd/build.ninja" ] && [ "$(cat "$bd/.ldflags" 2>/dev/null)" != "$LDFLAGS" ]; then rm -rf "$bd"; fi
  mkdir -p "$bd"
  echo "$LDFLAGS" > "$bd/.ldflags"
  $ENGINE run --rm -u "$(id -u):$(id -g)" -v "$ROOT:$ROOT" -w "$ROOT/$bd" -e HOME=/tmp "$IMAGE" bash -c "
    set -e
    if [ ! -f build.ninja ]; then
      emconfigure ../qemu-$VER/configure --static --cpu=wasm64 --enable-tcg-interpreter --disable-tools \
        --disable-docs --disable-werror --disable-plugins --target-list=$t-softmmu $extra \
        --extra-ldflags='$LDFLAGS'
    fi
    ninja qemu-system-$t.js" > "build/logs/qemu-wasm-$t.log" 2>&1 ||
    { grep -E 'error|FAILED' "build/logs/qemu-wasm-$t.log" | head -20
      echo "build failed: build/logs/qemu-wasm-$t.log" >&2; exit 1; }
  for f in "$bd"/qemu-system-$t.js "$bd"/qemu-system-$t.wasm "$bd"/qemu-system-$t.worker.js; do
    if [ -f "$f" ]; then cp "$f" "$SITE/qemu/"; fi
  done
  ls -l "$SITE/qemu/qemu-system-$t".*
done
site
