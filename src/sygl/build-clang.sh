#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Build the sygl blob (our GLES 1.1 + EGL behind libgles_cm.dll's entry points; docs/research/n95-gles-design.md)
# and the libgles_cm patches that point at it.
#   src/sygl/build-clang.sh [--device ID] [--debug] [--trace]        (device: $SYBORG_DEVICE / the registry default)
# Inputs from the device profile ([gl], models/<id>/gl/): blob address, libgles_cm ordinals, the ROM
# exports the blob calls, the driver identity strings. Output: build/roms/<id>/<fw>/sygl/sygl.bin (raw,
# linked at the blob address), sygl.elf (symbols for gdb), sygl.map; models/<id>/gl/gles-patches.txt
# (regenerated). tools/device.py build puts the blob into the composed ROM when sygl.bin exists.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"   # clang, ld.lld, sc_rt (EABI helpers in place of libgcc)
OPT=(-O2); DEV="${SYBORG_DEVICE:-}"
while [ $# -gt 0 ]; do
  case "$1" in
    --device) DEV="$2"; shift ;;
    --debug) OPT=(-O0 -g) ;;
    --trace) TRACE=1 ;;		# SYGL: trace lines (first 700 EGL/GL calls per thread, draw boxes)
  esac; shift
done
DPY=(python3 -I "$ROOT/tools/device.py")
export SYBORG_DEVICE="$DEV"
DEVDIR="$("${DPY[@]}" paths dir)"
pf() { "${DPY[@]}" file "$1"; }    # a profile file: the firmware overlay's, else the model's
SYGL_BASE=$(printf '0x%x' "$("${DPY[@]}" get gl.blob_addr)")   # free gap in the ROM window, see romcompose --blob
OUT="$DEVDIR/sygl"; GEN="$OUT/gen"
mkdir -p "$GEN"
# the ROM's export addresses (tools/syb_sym.py builds the index once, from the SDK's import libraries)
if [ ! -f "$DEVDIR/symindex.json" ]; then
  S60_SDK_LIB="${S60_SDK_LIB:-$SDK/release/armv5/lib}" python3 -I "$ROOT/tools/syb_sym.py" reindex
fi
# the device's driver identity (apps choose their GL path by these strings: H-gles-identity)
"${DPY[@]}" get gl.identity | python3 -c "
import json, sys
d = json.load(sys.stdin)
for k, m in (('vendor', 'GL_VENDOR'), ('renderer', 'GL_RENDERER'), ('version', 'GL_VERSION'),
             ('egl_vendor', 'EGL_VENDOR'), ('egl_version', 'EGL_VERSION')):
    print('#define SYGL_%s %s' % (m, json.dumps(d[k])))" > "$GEN/identity.h"
# the screen the blit clips to ([board.display]: the N95 320x240, the E90 800x352): its long and short side
"${DPY[@]}" get board.display | python3 -c "
import json, sys
d = json.load(sys.stdin)
w, h = d.get('width', 240), d.get('height', 320)
print('#define SYGL_SCREEN_LONG %d' % max(w, h)); print('#define SYGL_SCREEN_SHORT %d' % min(w, h))" >> "$GEN/identity.h"
[ -n "${TRACE:-}" ] && OPT+=(-DSY_TRACE_MAX=700)

python3 -I "$ROOT/tools/gen-gles-glue.py" --blob-addr $SYGL_BASE \
  --ordinals "$(pf gl/libgles_cm.ordinals)" --imports-list "$(pf gl/n95imports.txt)" \
  --img "$DEVDIR/core-flat.img" --symindex "$DEVDIR/symindex.json" \
  --patches "$(pf gl/gles-patches.txt)" --asm "$GEN/entry.S" --names "$GEN/names.c" \
  --imports "$GEN/n95imports.h" --imports-asm "$GEN/imports.S"

# portable core: C; floats in core registers (Symbian ARMV5 ABI, softfp), arithmetic on the ARM1136 VFP
COMMON=(-c --target=arm-none-eabi -march=armv5te -marm -mfloat-abi=softfp -mfpu=vfpv2 "${OPT[@]}" -ffreestanding
        -fno-builtin -fno-common -fno-pic -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-exceptions
        -cl-single-precision-constant -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter
        -I"$GEN" -I"$HERE")
CFLAGS=("${COMMON[@]}" -std=gnu99 -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast)
# platform layer: C++ against the S60 3rd FP1 SDK headers (as src/n95apps/devagent does), the same float ABI
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__DLL__
CXXFLAGS=("${SC_CXXFLAGS[@]}" -mfloat-abi=softfp -mfpu=vfpv2 -march=armv5te "${OPT[@]}" -fno-unwind-tables
  -fno-asynchronous-unwind-tables -fdata-sections -I"$GEN" -I"$HERE" -Wno-unused-variable)

OBJS=()
for c in egl gl light tex raster hw libc; do
  sc_cc "$GEN/$c.o" "$HERE/$c.c" "${CFLAGS[@]}"; OBJS+=("$GEN/$c.o")
done
sc_cc "$GEN/names.o" "$GEN/names.c" "${CFLAGS[@]}"; OBJS+=("$GEN/names.o")
sc_cc "$GEN/plat.o" "$HERE/plat.cpp" "${CXXFLAGS[@]}"; OBJS+=("$GEN/plat.o")
sc_cc "$GEN/entry.o" "$GEN/entry.S" --target=arm-none-eabi -march=armv5te -marm
sc_cc "$GEN/imports.o" "$GEN/imports.S" --target=arm-none-eabi -march=armv5te -marm
"$SC_LLD" -nostdlib --no-undefined -T "$HERE/sygl.ld" --defsym SYGL_BASE=$SYGL_BASE --gc-sections \
  -u sygl_entry_table -Map "$OUT/sygl.map" -o "$OUT/sygl.elf" \
  "$GEN/entry.o" "${OBJS[@]}" "$GEN/imports.o" "$(sc_rt)"
llvm-objcopy -O binary "$OUT/sygl.elf" "$OUT/sygl.bin"
echo $SYGL_BASE > "$OUT/sygl.addr"
echo "sygl: $(stat -c %s "$OUT/sygl.bin") bytes at $SYGL_BASE -> $OUT/sygl.bin"
