#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds playfile.exe (src/n95apps/playfile/playfile.cpp) into build/n95apps/ against the S60 3rd FP1 (9.2) SDK (clang + ld.lld +
# elf2e32_next, tools/clang/symbian-clang.sh); the
# MMF client API is binary compatible on later phones. Install: sydb push build/n95apps/playfile.exe 'c:\sys\bin\playfile.exe'
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-playfile"
mkdir -p "$OUT" "$OBJ"
# the SDK's MMF headers include with backslashes and mixed case (<Mmf\Common\MmfBase.h>): compile, link each header
# the compiler misses under its literal name to the real file (case-insensitive), repeat
SHIM="$OBJ/bs"; mkdir -p "$SHIM"
SC_EXCEPTIONS=1 sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__ -I"$SHIM"
for i in $(seq 60); do
  if "$SC_CLANG" -c "${SC_CXXFLAGS[@]}" -O2 -o "$OBJ/playfile.o" "$HERE/playfile.cpp" 2> "$OBJ/cc.err"; then break; fi
  miss=$(grep -o "fatal error: '[^']*' file not found" "$OBJ/cc.err" | sed "s/fatal error: '//; s/' file not found//" | head -1)
  [ -n "$miss" ] || { cat "$OBJ/cc.err"; exit 1; }
  real=$(python3 -I -c 'import os,sys
root,want=sys.argv[1],sys.argv[2].replace(chr(92),"/").lower()
for d,_,fs in os.walk(root):
    for f in fs:
        p=os.path.join(d,f)
        if os.path.relpath(p,root).lower()==want: print(p); sys.exit()' "$SDK/include" "$miss")
  [ -n "$real" ] || { cat "$OBJ/cc.err"; exit 1; }
  mkdir -p "$(dirname "$SHIM/$miss")"; ln -sf "$real" "$SHIM/$miss"
done
sc_exe playfile "$HERE/playfile.cpp" "$HERE/../devagent/startup.s" "$OUT" "$OBJ" 0xe0001dc6 \
  --caps MultimediaDD+UserEnvironment+ReadUserData --heap 0x1000,0x200000 --stack 0x8000 \
  -- euser mediaclientaudio scppnwdl drtaeabi dfpaeabi
