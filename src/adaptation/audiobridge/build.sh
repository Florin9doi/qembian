#!/usr/bin/env bash
# Builds our PCM16 hardware device over the host bridge (src/adaptation/audiobridge, docs/hostbridge/audio.md) against
# the S60 3rd FP1 (9.2) SDK with GCC 14.2 symbianelf + elf2e32_next (the flow of src/adaptation/hwrmbridge/build.sh),
# into build/adaptation/audiobridge/:
#   rawhwdevice.dll   ECom plug-in, dll uid 0x102065A6 (interface 0x101F4AA8, implementation 0x1020659D "P16, P16")
#   rawhwdevice.rsc   the registration (not needed in the 808's ROM: its ECom SPI keeps the firmware's)
# The file name and dll uid are the 808's own, so ECom loads ours from ROFS3 ([[rom.rofs_add]], H-audio-hostbridge)
# before the core image's XIP original. It talks to hostbridge.ldd through hostbridge_inline.h (euser only), so it
# does not depend on hostbridge.dll being in the ROM. CMMFDataBuffer::NewL comes from mmfserverbaseclasses.dll; the 9.2
# SDK has no import library for it, the Symbian^3 SDK's has the same ordinal the 808 uses (52, as rawhwdevice imports).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3SDK="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
GNUPOC="${GNUPOC:-$HOME/work/gnupoc-package/tools}"
LIBDIR="$SDK/release/armv5/lib"
MMFDSO="$S3SDK/release/armv5/lib/mmfserverbaseclasses.dso"
OUT="$ROOT/build/adaptation/audiobridge"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
# the SDK's MMF headers include with mixed case (<E32Base.h>): link each header the compiler misses under its literal
# name to the real file (case-insensitive), repeat (as src/n95apps/playfile/build.sh)
SHIM="$OBJ/shim"; mkdir -p "$SHIM"
compile() { "$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" \
  -I"$SHIM" -o "$OBJ/$CNAME.o" "$HERE/src/$CNAME.cpp"; }
build_obj() {	# build_obj NAME (src/NAME.cpp -> obj/NAME.o)
CNAME=$1
for i in $(seq 40); do
  if compile 2> "$OBJ/cc.err"; then break; fi
  miss=$(grep -oE 'fatal error: [^:]+: No such file' "$OBJ/cc.err" | sed -E 's/fatal error: (.*): No such file/\1/' | head -1)
  [ -n "$miss" ] || { cat "$OBJ/cc.err"; exit 1; }
  real=$(python3 -I -c 'import os,sys
root,want=sys.argv[1],sys.argv[2].replace(chr(92),"/").lower()
for d,_,fs in os.walk(root):
    for f in fs:
        p=os.path.join(d,f)
        if os.path.relpath(p,root).lower()==want: print(p); sys.exit()' "$SDK/include" "$miss")
  [ -n "$real" ] || { cat "$OBJ/cc.err"; exit 1; }
  mkdir -p "$SHIM/$(dirname "$miss")"; ln -sf "$real" "$SHIM/$miss"
done
grep -i "warning" "$OBJ/cc.err" || true
}
build_obj pcmdevice
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"; ln -sf "$MMFDSO" "$LIBS/mmfserverbaseclasses.dso"; ln -sf "$MMFDSO" "$LIBS/mmfserverbaseclasses{000a0000}.dso"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "AUDIOBRIDGE { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
LINK="rawhwdevice{000a0000}[102065a6].dll"
dsos=()
for d in euser ecom scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$LINK" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/pcmdevice.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "${dsos[@]}" "$MMFDSO" "$SUPCXX" "$LIBGCC" -o "$OBJ/rawhwdevice.elf"
# writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
rw=$("$GCC-size" -A "$OBJ/rawhwdevice.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
[ "$rw" -eq 0 ] || { echo "rawhwdevice: $rw bytes of writable static data (make it const)"; exit 1; }
"$E2E" --elfinput="$OBJ/rawhwdevice.elf" --output="$OUT/rawhwdevice.dll" --targettype=PLUGIN --linkas="$LINK" \
  --uid1=0x10000079 --uid2=0x10009D8D --uid3=0x102065A6 --sid=0x102065A6 --vid=0x0 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/audiobridge.def" --dso="$OBJ/rawhwdevice.dso" \
  --libpath="$LIBS" --compressionmethod=none >"$OBJ/e2e.log" 2>&1 || { cat "$OBJ/e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/e2e.log" || true
cpp -P -I"$SDK/include" "$HERE/rss/rawhwdevice.rss" -o "$OBJ/rawhwdevice.rpp"
PATH="$PATH:$GNUPOC/petran-1.1.0/e32uid" "$GNUPOC/rcomp-7.0.1/src/rcomp" -o"$OUT/rawhwdevice.rsc" \
  -s"$OBJ/rawhwdevice.rpp" -u < /dev/null >/dev/null
# aamdaif.dll is not built here: it replaces an XIP module, see aamdaif/group/module.toml (tools/recovered/build.py)
ls -la "$OUT"/rawhwdevice.dll "$OUT"/rawhwdevice.rsc
