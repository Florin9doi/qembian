#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds eglprobe.exe (no capabilities) and build/n95apps/eglprobe.sis (unsigned; makesis -c crashes), to be
# started from the application menu of a Symbian^3 phone (real or qembian). Toolchain as devagent (clang + ld.lld +
# elf2e32_next, tools/clang/symbian-clang.sh; S60 3rd FP1 headers); EGL/OpenVG/GLES import libraries from the Symbian^3 SDK.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3LIB="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}/release/armv5/lib"
GNUPOC="${GNUPOC:-$HOME/work/gnupoc-package/tools}"
. "$ROOT/tools/clang/symbian-clang.sh"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-eglprobe"
mkdir -p "$OUT" "$OBJ"
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__
# EGL/OpenVG/GLES from the Symbian^3 SDK (the DLL names, libEGL etc., come from those import libraries)
sc_exe eglprobe "$HERE/eglprobe.cpp" "$HERE/../devagent/startup.s" "$OUT" "$OBJ" 0xE0001DC0 --uid2 0x100039ce \
  --heap 0x1000,0x400000 --stack 0x8000 -- euser efsrv scppnwdl drtaeabi dfpaeabi \
  "$S3LIB/libegl{000a0000}.dso" "$S3LIB/libopenvg{000a0000}.dso" "$S3LIB/libglesv1_cm{000a0000}.dso"
cpp -P -I"$SDK/include" "$HERE/eglprobe_reg.rss" -o "$OBJ/eglprobe_reg.rpp"
PATH="$PATH:$GNUPOC/petran-1.1.0/e32uid" "$GNUPOC/rcomp-7.0.1/src/rcomp" -o"$OUT/eglprobe_reg.rsc" \
  -s"$OBJ/eglprobe_reg.rpp" -u < /dev/null
sed "s#@OUT@#$OUT#g" "$HERE/eglprobe.pkg.in" > "$OBJ/eglprobe.pkg"
rm -f "$OUT/eglprobe.sis"     # makesis does not replace an existing file
(cd "$OBJ" && "$GNUPOC/makesis-4/src/makesis" eglprobe.pkg "$OUT/eglprobe.sis" >/dev/null)   # a leading / reads as an option
ls -la "$OUT/eglprobe.exe" "$OUT/eglprobe.sis"
