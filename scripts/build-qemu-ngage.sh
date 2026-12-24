#!/usr/bin/env bash
# Build a separate qemu-system-arm with the N-Gage (EKA1) bring-up board, docs/eka1-ngage.md.
#   scripts/build-qemu-ngage.sh [clean]
# Own tree (build/qemu-ngage/) from the pinned QEMU tarball, so the bring-up never rebuilds the
# shared Syborg binary (build/qemu-modern/). Only src/qemu-ngage/ is copied in; no Syborg files.
# Output: build/qemu-ngage/build/qemu-system-arm, and build/qemu-ngage/build-i386/qemu-system-i386 for the
# x86 Communicators (Nokia 9000, -M nokia9000; 9110, -M nokia9110; src/qemu-ngage/hw/i386/), only boards of ours in it.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"
VER=11.1.3
B=build/qemu-ngage
SRC=$B/qemu-$VER
mkdir -p "$B" build/logs
[ -f "downloads/qemu-$VER.tar.xz" ] || scripts/fetch.sh
if [ "${1:-}" = clean ] || [ ! -d "$SRC" ]; then
  rm -rf "$SRC" "$B/build"
  tar -C "$B" -xJf "downloads/qemu-$VER.tar.xz"
fi
cp src/qemu-ngage/hw/arm/ngage*.[ch] src/qemu-ngage/hw/arm/semc_simcard.[ch] src/qemu-ngage/hw/arm/nokia9500*.[ch] src/qemu-ngage/hw/arm/nokia7710*.[ch] src/qemu-ngage/hw/arm/nokia6630*.[ch] src/qemu-ngage/hw/arm/nokiae70*.[ch] src/qemu-ngage/hw/arm/p910i*.[ch] src/qemu-ngage/hw/arm/p800*.[ch] src/qemu-ngage/hw/arm/nokia9210*.[ch] src/qemu-ngage/hw/arm/nokia5500*.[ch] src/qemu-ngage/hw/arm/siemens_sx1*.[ch] src/qemu-ngage/hw/arm/nokia6708*.[ch] src/qemu-ngage/hw/arm/nokia770.[ch] src/qemu-ngage/hw/arm/nokia770_*.[ch] src/qemu-ngage/hw/arm/nokian800*.[ch] src/qemu-ngage/hw/arm/r380*.[ch] src/qemu-ngage/hw/arm/moto_paragon*.[ch] src/c55x/c55x*.[ch] "$SRC/hw/arm/"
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
sed -i "/CONFIG_NGAGE/d" "$SRC/hw/arm/meson.build"
FILES=$( (cd src/qemu-ngage/hw/arm && ls ngage*.c semc_simcard.c nokia9500*.c nokia7710*.c nokia6630*.c nokiae70*.c p910i*.c p800*.c nokia9210*.c nokia5500*.c siemens_sx1*.c nokia6708*.c nokia770.c nokia770_*.c nokian800*.c r380*.c moto_paragon*.c; cd ../../../c55x && ls c55x*.c) | sed "s/.*/'&'/" | paste -sd, -)
sed -i "1a arm_common_ss.add(when: 'CONFIG_NGAGE', if_true: files($FILES))" "$SRC/hw/arm/meson.build"
mkdir -p "$B/build"; cd "$B/build"
if [ ! -f build.ninja ]; then
  "../qemu-$VER/configure" --target-list=arm-softmmu --disable-docs --disable-werror \
    --disable-plugins --disable-opengl 2>&1 \
    | tee "$ROOT/build/logs/qemu-ngage-configure.log" | tail -3
fi
if ! ninja qemu-system-arm > "$ROOT/build/logs/qemu-ngage-build.log" 2>&1; then
  grep -E 'error|FAILED' "$ROOT/build/logs/qemu-ngage-build.log" | head -20
  echo "build failed: build/logs/qemu-ngage-build.log" >&2; exit 1
fi
grep -E 'ngage\.c.*warning' "$ROOT/build/logs/qemu-ngage-build.log" || true
ls -l qemu-system-arm

# ---- qemu-system-i386: the Nokia 9000 (x86 PDA side) ----
cd "$ROOT"
cp src/qemu-ngage/hw/i386/nokia9*.c "$SRC/hw/i386/"
# the IR link (nokia9_irport.c) is the ARM phones' own (ngage_irlink.c, docs/eka1-ngage.md "Infrared")
cp src/qemu-ngage/hw/arm/ngage_irlink.[ch] "$SRC/hw/i386/"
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
sed -i "/CONFIG_NOKIA9000/d" "$SRC/hw/i386/meson.build"
# --without-default-devices ignores "default y": the board is switched on in the target's device list
grep -q 'CONFIG_NOKIA9000=y' "$SRC/configs/devices/i386-softmmu/default.mak" ||
  echo 'CONFIG_NOKIA9000=y' >> "$SRC/configs/devices/i386-softmmu/default.mak"
FILES=$( (cd src/qemu-ngage/hw/i386 && ls nokia9*.c; echo ngage_irlink.c) | sed "s/.*/'&'/" | paste -sd, -)
sed -i "/^i386_ss = ss.source_set()/a i386_ss.add(when: 'CONFIG_NOKIA9000', if_true: files($FILES))" "$SRC/hw/i386/meson.build"
mkdir -p "$B/build-i386"; cd "$B/build-i386"
if [ ! -f build.ninja ]; then
  "../qemu-$VER/configure" --target-list=i386-softmmu --without-default-devices --disable-docs \
    --disable-werror --disable-plugins --disable-opengl --disable-kvm 2>&1 \
    | tee "$ROOT/build/logs/qemu-ngage-i386-configure.log" | tail -3
fi
if ! ninja qemu-system-i386 > "$ROOT/build/logs/qemu-ngage-i386-build.log" 2>&1; then
  grep -E 'error|FAILED' "$ROOT/build/logs/qemu-ngage-i386-build.log" | head -20
  echo "build failed: build/logs/qemu-ngage-i386-build.log" >&2; exit 1
fi
grep -E 'nokia9[0-9]*\.c.*warning' "$ROOT/build/logs/qemu-ngage-i386-build.log" || true
ls -l qemu-system-i386
