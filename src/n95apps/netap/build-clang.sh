#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds netap.exe (src/n95apps/netap/netap.cpp) into build/n95apps/: the LAN access point for syborg-net and a
# connection test. Symbian^3 SDK headers and import libraries (CommDb, ESock); toolchain as eglprobe
# (clang + ld.lld + elf2e32_next, tools/clang/symbian-clang.sh; C++ exceptions: netap.cpp uses TRAP).
# Install on a running phone: sydb push build/n95apps/netap.exe 'c:\sys\bin\netap.exe'
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
S3="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-netap"
SC_EXCEPTIONS=1 sc_cxxflags "$S3" symbian_os.hrh -D__EXE__ -I"$S3/include/platform" -I"$S3/include/mw" \
  -I"$S3/include/platform/mw" -I"$S3/include/app" \
  -fms-extensions -Wno-microsoft-extra-qualification   # cmdefconnvalues.h: `bool T::operator==` in its class (GCC: -fpermissive)
# netap.exe (own SID) and netallow.exe: the same program with SysAp's SID 0x100058F3, the only writer of
# CenRep 0x101F876C key 1 (network connection allowed; docs/hacks.md H-net-offline-allowed): `netallow allow 1`
for v in netap:0xe0001dc4 netallow:0x100058f3; do
  sc_exe "${v%%:*}" "$HERE/netap.cpp" "$HERE/../devagent/startup.s" "$OUT" "$OBJ" "${v#*:}" --uid2 0x100039ce \
    --caps All-TCB --heap 0x1000,0x100000 --stack 0x8000 \
    -- euser esock insock commdb centralrepository cmmanager connmon etel etelmm etelpckt scppnwdl drtaeabi dfpaeabi
done
