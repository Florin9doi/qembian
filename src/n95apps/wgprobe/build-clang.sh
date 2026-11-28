#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/wgprobe.exe against the S60 3rd FP1 (Symbian 9.2) SDK, so import
# ordinals match the N95's 9.2 DLLs: clang + ld.lld + elf2e32_next (tools/clang/symbian-clang.sh).
# Usage: src/n95apps/wgprobe/build-clang.sh [--dump]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__ -DWGP_BUILD=\"${WGP_BUILD:-dev}\"
sc_exe wgprobe "$HERE/wgprobe.cpp" "$HERE/startup.s" "$ROOT/build/n95apps" "$ROOT/build/n95apps/obj-wgprobe" 0xE0001DB6 \
  -- euser ws32 scppnwdl drtaeabi dfpaeabi
[ "${1:-}" = "--dump" ] && "$SC_ELF2E32" --dump=hsi --e32input="$ROOT/build/n95apps/wgprobe.exe"
true
