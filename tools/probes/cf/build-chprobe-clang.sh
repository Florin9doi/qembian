#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/chprobe.exe against the S60 3rd FP1 (Symbian 9.2) SDK (the sensor framework's
# import libraries from the Symbian^3 SDK): clang + ld.lld + elf2e32_next (tools/clang/symbian-clang.sh).
# Usage: tools/probes/cf/build-chprobe-clang.sh [--dump]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3="${SYMBIAN3_SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0}/epoc32"
. "$ROOT/tools/clang/symbian-clang.sh"
SC_EXCEPTIONS=1 sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__ -DWGP_BUILD=\"${WGP_BUILD:-dev}\" -idirafter "$S3/include"
sc_exe chprobe "$HERE/chprobe.cpp" "$HERE/startup.s" "$ROOT/build/n95apps" "$ROOT/build/n95apps/obj-chprobe" 0xE0001DBD --caps All-TCB \
  -- "$S3/release/armv5/lib/sensrvclient.dso" "$S3/release/armv5/lib/sensrvutil.dso" euser scppnwdl drtaeabi dfpaeabi
[ "${1:-}" = "--dump" ] && "$SC_ELF2E32" --dump=hsi --e32input="$ROOT/build/n95apps/chprobe.exe"
true
