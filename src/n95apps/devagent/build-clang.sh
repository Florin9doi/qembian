#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Builds the sydb agent pair against the S60 3rd FP1 (Symbian 9.2) SDK (clang + ld.lld +
# elf2e32_next, tools/clang/symbian-clang.sh; the SDK as installed):
#   build/n95apps/devagent.exe  All-TCB, links WSERV/apparc/avkon (agent, serial unit 1)
#   build/n95apps/dafs.exe      All,     links EUSER/EFSRV only (\sys mover, agent self-update)
#   build/n95apps/boothook.exe  All-TCB, links EUSER only, SID = EStart's (boot hook, installed on C: as
#                               HALSettings.exe or LanguageSelection.exe, docs/agent-autostart.md)
#   build/n95apps/oracle.exe    All-TCB, real-phone boot recorder started by the hook (docs/real-phone-tracing.md)
#   build/n95apps/sisinst.exe   All-TCB, installs a .sis/.sisx answering and logging the installer's dialogs
#                               (`sydb sis install`); links sishelper.dll through sishelper.def
# Usage: src/n95apps/devagent/build-clang.sh [--debug]   (--debug: -O0 -g, keeps the ELF for gdb)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"
OUT="$ROOT/build/n95apps"
OBJ="$OUT/obj-devagent"
mkdir -p "$OUT" "$OBJ"
OPT=(-O2)
[ "${1:-}" = "--debug" ] && OPT=(-O0 -g)
sc_cxxflags "$SDK" symbian_os_v9.2.hrh -D__EXE__
sc_cc "$OBJ/startup.o" "$HERE/startup.s" --target=arm-none-eabi -march=armv5t -marm -Wno-deprecated

build() {   # name uid3[:sid] caps libs...
  local name=$1 uid=${2%%:*} sid=${2#*:} caps=$3; shift 3
  local link="$name{000a0000}[${uid#0x}].exe"
  sc_cc "$OBJ/$name.o" "$HERE/$name.cpp" "${SC_CXXFLAGS[@]}" "${OPT[@]}"
  sc_link exe "$OBJ/$name.elf" "$link" _E32Startup "$OBJ/startup.o" "$OBJ/$name.o" -- "$@"
  sc_e32 "$OBJ/$name.elf" "$OUT/$name.exe" --targettype=EXE --linkas="$link" \
    --uid1=0x1000007a --uid2=0x00000000 --uid3=$uid --sid=$sid --vid=0x0 \
    --capability="$caps" --fpu=softvfp --heap=0x1000,0x400000 --stack=0x8000
  ls -la "$OUT/$name.exe"
}
build devagent 0xE0001DB7 "All-TCB" euser efsrv ws32 apgrfx apparc avkon viewcli scppnwdl drtaeabi dfpaeabi
build dafs 0xE0001DB8 "All" euser efsrv scppnwdl drtaeabi dfpaeabi
build boothook 0xE0001DB9:0x10272C04 "All-TCB" euser scppnwdl drtaeabi dfpaeabi
build oracle 0xE0001DBA "All-TCB" euser efsrv hal scppnwdl drtaeabi dfpaeabi
# sishelper.dll (UID3 0x101F7293) has no import library in the 9.2 SDK: make one from our two-entry DEF
sc_def_dso "$HERE/sishelper.def" "sishelper{000a0000}[101f7293].dll" "$OBJ/sishelper.dso"
build sisinst 0xE0001DBB "All-TCB" euser efsrv "$OBJ/sishelper.dso" scppnwdl drtaeabi dfpaeabi
# dbset: force a DBMS column (the N-Gage gamepurchase.db; dbset.cpp)
build dbset 0xE0001DC0 "All-TCB" euser efsrv edbms scppnwdl drtaeabi dfpaeabi
