#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds build/n95apps/ehprobe.exe (ehprobe.cpp: Leave/TRAP through the clang EH runtime) against the S60 3rd FP1
# SDK with C++ exceptions: clang + ld.lld + elf2e32_next (tools/clang/symbian-clang.sh). Its startup is the
# SDK's own (eexe.lib is an RVCT object): ours is devagent's startup.s, which runs E32Main via DaRunThread.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
SC_EXCEPTIONS=1 sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__
sc_exe ehprobe "$HERE/ehprobe.cpp" "$ROOT/src/n95apps/devagent/startup.s" "$ROOT/build/n95apps" \
  "$ROOT/build/n95apps/obj-ehprobe" 0xE0001DC7 --stack 0x8000 -- euser efsrv scppnwdl drtaeabi dfpaeabi
