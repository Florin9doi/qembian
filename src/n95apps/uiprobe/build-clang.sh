#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds uiprobe (docs/ui-probe.md) against the S60 3rd FP1 (9.2) SDK, clang + ld.lld + elf2e32_next
# (tools/clang/symbian-clang.sh; the SDK as installed):
#   build/n95apps/uiprobe.dll   ECom plugin DLL (uid2 0x10009D8D, uid3 0xE0001DD0), capabilities All-TCB
#                               (as CONE: a DLL needs every capability of each process it is loaded
#                               into, and may link only to DLLs that have all of its own; All killed
#                               akncapserver at boot, -46: CONE.DLL lacks TCB)
#   build/n95apps/uiprobe.rsc   its ECom registration (C:\resource\plugins\uiprobe.rsc)
# `sydb install` / `sydb update-agent` put both on the phone.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GNUPOC="${GNUPOC:-$HOME/work/gnupoc-package/tools}"
. "$ROOT/tools/clang/symbian-clang.sh"
OUT="$ROOT/build/n95apps"
OBJ="$OUT/obj-uiprobe"
mkdir -p "$OUT" "$OBJ"
# the Windows SDK's headers include each other in the wrong case (<LineBreak.h> for linebreak.h): on a
# case-sensitive file system each missing one is linked, under the name asked for, into a shim directory
SHIM="$OBJ/caseshim"; mkdir -p "$SHIM"
SC_EXCEPTIONS=1 sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__DLL__ -I"$SHIM"   # Avkon headers TRAP in inlines
for _ in $(seq 60); do
  if "$SC_CLANG" -c "${SC_CXXFLAGS[@]}" -O2 -o "$OBJ/uiprobe.o" "$HERE/uiprobe.cpp" 2>"$OBJ/cc.log"; then break; fi
  miss=$(grep -o "fatal error: '[^']*' file not found" "$OBJ/cc.log" | sed "s/fatal error: '//; s/' file not found//" | head -1)
  [ -n "$miss" ] || { cat "$OBJ/cc.log"; exit 1; }
  hit=$(find "$SDK/include" -maxdepth 2 -ipath "$SDK/include/$miss" | head -1)
  [ -n "$hit" ] || { cat "$OBJ/cc.log"; exit 1; }
  mkdir -p "$SHIM/$(dirname "$miss")"; ln -sfn "$hit" "$SHIM/$miss"
done
sc_cc "$OBJ/startup.o" "$HERE/startup.s" --target=arm-none-eabi -march=armv5t -marm
sc_cc "$OBJ/fault.o" "$HERE/fault.s" --target=arm-none-eabi -march=armv5t -marm
LINK="uiprobe{000a0000}[e0001dd0].dll"
echo "UIPROBE { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/uiprobe.vers"
sc_link dll "$OBJ/uiprobe.elf" "$LINK" _E32Dll --exports "$OBJ/uiprobe.vers" "$OBJ/startup.o" "$OBJ/uiprobe.o" "$OBJ/fault.o" -- \
  euser ws32 cone eikcore eikcoctl avkon ecom fbscli egul eikctl scppnwdl drtaeabi dfpaeabi
sc_e32 "$OBJ/uiprobe.elf" "$OUT/uiprobe.dll" --targettype=PLUGIN --linkas="$LINK" \
  --uid1=0x10000079 --uid2=0x10009D8D --uid3=0xE0001DD0 --sid=0xE0001DD0 --vid=0x0 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/uiprobe.def" --dso="$OBJ/uiprobe.dso"
cpp -P -I"$SDK/include" "$HERE/uiprobe.rss" -o "$OBJ/uiprobe.rpp"
PATH="$PATH:$GNUPOC/petran-1.1.0/e32uid" "$GNUPOC/rcomp-7.0.1/src/rcomp" -o"$OUT/uiprobe.rsc" \
  -s"$OBJ/uiprobe.rpp" -u < /dev/null
ls -la "$OUT/uiprobe.dll" "$OUT/uiprobe.rsc"
