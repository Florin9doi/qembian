#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/glprobe1.exe: the smallest GLES 1.1 client of an S60 3rd FP1 phone's libgles_cm.dll
# (glprobe1.cpp). Toolchain as eglprobe/devagent (clang + ld.lld + elf2e32_next,
# tools/clang/symbian-clang.sh; S60 3rd FP1 SDK).
# Run on a booted phone: sydb rerun build/n95apps/glprobe1.exe --wait 10; sydb pull C:\data\glprobe1.txt -
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__
sc_exe glprobe1 "$HERE/glprobe1.cpp" "$HERE/../devagent/startup.s" "$ROOT/build/n95apps" "$ROOT/build/n95apps/obj-glprobe1" \
  0xE0001DC1 --heap 0x1000,0x400000 --stack 0x8000 -- euser efsrv ws32 scppnwdl drtaeabi dfpaeabi libgles_cm
