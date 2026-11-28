#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/dsbtest.exe against the S60 3rd FP1 (Symbian 9.2) SDK, so import
# ordinals match the N95's 9.2 DLLs: clang + ld.lld + elf2e32_next (tools/clang/symbian-clang.sh).
# Usage: src/n95apps/dsbtest/build-clang.sh [--dump]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__
sc_exe dsbtest "$HERE/dsbtest.cpp" "$HERE/startup.s" "$ROOT/build/n95apps" "$ROOT/build/n95apps/obj-dsbtest" 0xE0001DB5 \
  -- euser ws32 scdv hal scppnwdl drtaeabi dfpaeabi
[ "${1:-}" = "--dump" ] && "$SC_ELF2E32" --dump=hsi --e32input="$ROOT/build/n95apps/dsbtest.exe"
true
