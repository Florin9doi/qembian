#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/glsec.exe (hostile tests of the syborg-gl boundary, no capabilities) against the
# S60 3rd FP1 (Symbian 9.2) SDK; it uses only EUSER calls that Symbian^3/Belle export at the same
# ordinals. clang + ld.lld + elf2e32_next (tools/clang/symbian-clang.sh).
# Usage: tools/probes/glsec/build-clang.sh [--dump]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3="${SYMBIAN3_SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0}/epoc32"
. "$ROOT/tools/clang/symbian-clang.sh"
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__ -DWGP_BUILD=\"${WGP_BUILD:-dev}\" -idirafter "$S3/include"
sc_exe glsec "$HERE/glsec.cpp" "$HERE/startup.s" "$ROOT/build/n95apps" "$ROOT/build/n95apps/obj-glsec" 0xE0001DBE \
  -- euser scppnwdl drtaeabi dfpaeabi
[ "${1:-}" = "--dump" ] && "$SC_ELF2E32" --dump=hsi --e32input="$ROOT/build/n95apps/glsec.exe"
true
