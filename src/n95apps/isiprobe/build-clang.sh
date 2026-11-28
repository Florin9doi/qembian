#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/isiprobe.exe (ISI messages to the modem over IscApi, see isiprobe.cpp) against the
# S60 3rd FP1 (Symbian 9.2) SDK: clang + ld.lld + elf2e32_next (tools/clang/symbian-clang.sh).
# Usage: src/n95apps/isiprobe/build-clang.sh [--dump]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
OBJ="$ROOT/build/n95apps/obj-isiprobe"; mkdir -p "$OBJ"
# IscApi.dll has no import library in the SDK: make one from iscapi.def (ordinals, docs/devices/nokia-n95-8gb-rm320/n95-isc-isi-protocol.md)
sc_def_dso "$HERE/iscapi.def" "iscapi{000a0000}[1020209f].dll" "$OBJ/iscapi.dso"
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__
sc_exe isiprobe "$HERE/isiprobe.cpp" "$HERE/startup.s" "$ROOT/build/n95apps" "$OBJ" 0xE0001DBC --caps All-TCB \
  -- "$OBJ/iscapi.dso" euser efsrv scppnwdl drtaeabi dfpaeabi
[ "${1:-}" = "--dump" ] && "$SC_ELF2E32" --dump=hsi --e32input="$ROOT/build/n95apps/isiprobe.exe"
true
