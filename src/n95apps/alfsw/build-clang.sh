#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/alfsw.exe against the Symbian^3 SDK: clang + ld.lld + elf2e32_next
# (tools/clang/symbian-clang.sh). SID 0x10282845 (see alfsw.cpp).
# Usage: src/n95apps/alfsw/build-clang.sh [--dump]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
sc_cxxflags "$SDK" symbian_os.hrh -D__EXE__
sc_exe alfsw "$HERE/alfsw.cpp" "$HERE/startup.s" "$ROOT/build/n95apps" "$ROOT/build/n95apps/obj-alfsw" 0xE0001DB5 \
  --sid 0x10282845 --caps all -- euser
[ "${1:-}" = "--dump" ] && "$SC_ELF2E32" --dump=hsi --e32input="$ROOT/build/n95apps/alfsw.exe"
true
