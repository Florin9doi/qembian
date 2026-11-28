#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Build the SE PVR2DIF.dll replacement (H-p1i-pvr2dif-stub): no imports, 15 exports; clang + ld.lld +
# elf2e32_next (tools/clang/symbian-clang.sh) (the P1i's and the P990i's
# PVR2DIF.dll both export 15).
#   src/semc/pvr2dif/build.sh [DEVICE]   (default se-p1i)
#   output: build/roms/<DEVICE>/<fw>/pvr2dif/PVR2DIF.dll (model.toml rofs_replace)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
. "$ROOT/tools/clang/symbian-clang.sh"
DEV="${1:-se-p1i}"
OUT="$(SYBORG_DEVICE="$DEV" python3 -I "$ROOT/tools/device.py" paths dir)/pvr2dif"; OBJ="$OUT/obj"; mkdir -p "$OBJ"
sc_cc "$OBJ/pvr2dif.o" "$HERE/pvr2dif.c" --target=arm-none-eabi -march=armv5te -marm -mfloat-abi=soft -O2 -fno-common \
  -ffreestanding -fno-pic -Wall
sc_cc "$OBJ/startup.o" "$HERE/startup.s" --target=arm-none-eabi -march=armv5te -marm
{ echo "PVR2DIF { global:"; grep -o 'pvr2dif_[a-z_0-9]*' "$HERE/pvr2dif.def" | sed 's/$/;/'; echo "local: *; };"; } > "$OBJ/pvr2dif.vers"
link="PVR2DIF{000a0000}.dll"
sc_link dll "$OBJ/pvr2dif.elf" "$link" _E32Dll --exports "$OBJ/pvr2dif.vers" "$OBJ/startup.o" "$OBJ/pvr2dif.o" --
# the real PVR2DIF's header: uid1 DLL, uid2/uid3 0, vid 0x7000000f, All -TCB (docs/research/p1i-pvr2d.md)
sc_e32 "$OBJ/pvr2dif.elf" "$OUT/PVR2DIF.dll" --targettype=DLL --linkas="$link" \
  --uid1=0x10000079 --uid2=0 --uid3=0 --sid=0 --vid=0x7000000f --capability="All-TCB" \
  --definput="$HERE/pvr2dif.def" --dso="$OBJ/PVR2DIF.dso"
echo "pvr2dif: $OUT/PVR2DIF.dll $(stat -c %s "$OUT/PVR2DIF.dll") bytes"
