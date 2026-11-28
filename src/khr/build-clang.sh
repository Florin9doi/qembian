#!/usr/bin/env bash
# Opt-in clang build (docs/research/clang-apps.md): writes the same outputs as the default GCC 14 script
# next to it (build.sh / build-*.sh), which is what the project uses.
# Build our Khronos libraries for Symbian^3 phones. EGL and OpenVG run on the host (QEMU, src/syvg:
# docs/devices/nokia-n8-rm596/egl-vg-host-v2.md); these are the guest halves:
#   libEGL.dll   EGL at its SDK ordinals: OpenVG's EGL side forwarded to the host (egl2.inl, with the window
#                glue in eglos.cpp), OpenGL ES 1.x's from sygl (eglmux.cpp routes); every OpenVG/VGU function
#                at private ordinals in its unused slots, as generated stubs (tools/gen-vg2.py, vg2call.cpp);
#                OpenGL ES 1.1 (sygl) and 2.0 (gl2.c, remoted) as before
#   libOpenVG.dll, libOpenVGU.dll, libGLES*.dll   forwarders into libEGL (as Broadcom's to khmangle)
#   (clang + ld.lld + elf2e32_next: tools/clang/symbian-clang.sh)
#   src/khr/build-clang.sh            output: build/roms/<id>/<fw>/khr/*.dll (SYBORG_DEVICE = the device)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
DEV="${SYBORG_DEVICE:-}"
while [ $# -gt 0 ]; do case "$1" in --device) DEV="$2"; shift ;; esac; shift; done
export SYBORG_DEVICE="$DEV"
DPY=(python3 -I "$ROOT/tools/device.py")
DEVDIR="$("${DPY[@]}" paths dir)"
SDK="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
. "$ROOT/tools/clang/symbian-clang.sh"   # clang + ld.lld + elf2e32_next (the SDK as installed)
LIB="$SDK/release/armv5/lib"
OUT="$DEVDIR/khr"; OBJ="$OUT/obj"; mkdir -p "$OBJ"
# the SDK's headers include <VG/...>, <EGL/...>, <KHR/...>; its directories are lower case
mkdir -p "$OBJ/inc"; for d in VG:vg EGL:egl KHR:khr; do ln -sfn "$SDK/include/${d#*:}" "$OBJ/inc/${d%%:*}"; done

ARCH=(--target=arm-none-eabi -march=armv6k -marm -mfloat-abi=softfp -mfpu=vfpv2)
SDKINC=(-I"$OBJ/inc" -I"$SDK/include" -I"$SDK/include/platform" -I"$SDK/include/variant"
  -I"$SDK/include/vg" -I"$SDK/include/egl" -I"$SDK/include/khr" -I"$SDK/include/graphics" -I"$SDK/include/platform/graphics")
# C++ against the SDK (tools/clang/symbian-clang.sh's flags and preinclude), this ABI; our shim headers first
sc_cxxflags "$SDK" symbian_os.hrh -D__DLL__ -D__OPENVGHEADERS_USE_VG_1_1 -I"$HERE/shim" "${SDKINC[@]}"
CXX=("$SC_CLANG" -c "${SC_CXXFLAGS[@]}" "${ARCH[@]}" -O2 -fno-common -fno-unwind-tables -fno-asynchronous-unwind-tables
  -fdata-sections -nostdinc++ -isystem "$("$SC_CLANG" -print-resource-dir)/include")
CC=("$SC_CLANG" -c "${ARCH[@]}" -O2 -std=gnu99 -ffreestanding -fno-builtin -fno-common -fno-pic -fshort-wchar
  -fno-unwind-tables -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections)

# --- OpenVG/VGU: generated stubs, every call to the host (tools/gen-vg2.py; the host side is src/syvg)
python3 -I "$ROOT/tools/gen-vg2.py" "$ROOT/external/oss.FCL.sf.os.graphics/openvg/openvginterface/include/1.1/openvg.h" \
  "$ROOT/external/oss.FCL.sf.os.graphics/openvg/openvginterface/include/1.1/vgu.h" "$OBJ" "$OBJ/vg2host" >/dev/null
"${CC[@]}" -fvisibility=hidden -include "$SC_DIR/clang_symbian.h" -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os.hrh\"" \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__EABI__ -D__GCCE__ -D__OPENVGHEADERS_USE_VG_1_1 "${SDKINC[@]}" \
  -I"$ROOT/src/syvg" -o "$OBJ/vg2_gen.o" "$OBJ/vg2_gen.c"
"${CXX[@]}" -D__OPENVGHEADERS_USE_VG_1_1 -o "$OBJ/vg2call.o" "$HERE/vg2call.cpp"
# the guest copy of OpenVG matrix state: bit-exact with the host RI, so no contracted multiply-adds
# (KHR_VGSHADOW_CHECK=1: every local answer also asked from the host and compared, "VGSHADOW mismatch" in the log)
"${CXX[@]}" -D__OPENVGHEADERS_USE_VG_1_1 -ffp-contract=off ${KHR_VGSHADOW_CHECK:+-DKHR_VGSHADOW_CHECK} \
  -I"$ROOT/src/syvg" -o "$OBJ/vgshadow.o" "$HERE/vgshadow.cpp"
VGOBJS=("$OBJ/vg2_gen.o" "$OBJ/vg2call.o" "$OBJ/vgshadow.o")


# --- generated export tables and forwarders
DEFS="$SDK/include/def/eabi"
# OpenGL ES 1.1 on the host (docs/devices/nokia-n8-rm596/gles1-host.md): its function table and generated
# marshalling, and which function each libGLES export goes to (host halves: committed in src/qemu-syborg)
mkdir -p "$OBJ/sygl"
python3 -I "$ROOT/tools/gen-gles.py" "$SDK/include" "$OBJ/sygl" "$OBJ/sygl"   # host halves: committed in src/qemu-syborg
python3 -I "$HERE/gen_khr.py" "$DEFS" "$OBJ" - "$OBJ/sygl/gles_alias.txt"
# headers for the SF surface update client (not in the SDK): <graphics/surfaceupdateclient.h>, <graphics/suerror.h>
SU="$ROOT/external/oss.FCL.sf.os.graphics/graphicscomposition/surfaceupdate"
mkdir -p "$OBJ/sfinc/graphics"; for h in surfaceupdateclient.h suerror.h; do ln -sfn "$SU/inc/$h" "$OBJ/sfinc/graphics/$h"; done
# TSurfaceConfiguration (REglWindowBase::SetBackgroundSurface; the SDK's w32std.h only declares it)
WS="$ROOT/external/oss.FCL.sf.os.graphics/windowing/windowserver"
ln -sfn "$WS/inc/Graphics/surfaceconfiguration.h" "$OBJ/sfinc/graphics/surfaceconfiguration.h"
ln -sfn "$ROOT/external/oss.FCL.sf.os.graphics/windowing/windowserver/inc/Graphics/openwfc/surfaceconfiguration.inl" "$OBJ/sfinc/graphics/surfaceconfiguration.inl"
# import library for the ROM's surfaceupdateclient.dll (UID3 from the ROM; the SDK has none), from SF's def
sc_def_dso "$SU/eabi/surfaceupdateclientU.def" "surfaceupdateclient{000a0000}[10282ff1].dll" "$OBJ/surfaceupdateclient.dso"

# --- ours
"${CXX[@]}" -I"$OBJ/sfinc" -Wno-deprecated -o "$OBJ/eglos.o" "$HERE/eglos.cpp"
"${CXX[@]}" -o "$OBJ/hostgl.o" "$HERE/hostgl.cpp"
"${CC[@]}" -o "$OBJ/support.o" "$HERE/support.c"

# --- OpenGL ES 1.1 and 2.0: forwarding only, everything on the host (docs/devices/nokia-n8-rm596/gles-host.md)
SYGEN="$OBJ/sygl"; mkdir -p "$SYGEN"
SYC=("${CC[@]}" -cl-single-precision-constant -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast -I"$SYGEN")
SYOBJS=()
for f in gles gles_stubs gles_procs gles_arrays gles_query; do
  src="$HERE/$f.c"; [ -f "$SYGEN/$f.c" ] && src="$SYGEN/$f.c"
  "${SYC[@]}" -fvisibility=default -I"$HERE" -o "$OBJ/$f.o" "$src"; SYOBJS+=("$OBJ/$f.o")   # khr1_*/khr2_*
done
sc_cc "$OBJ/startup.o" "$HERE/startup.s" "${ARCH[@]}"
sc_cc "$OBJ/khr_alias.o" "$OBJ/khr_alias.S" "${ARCH[@]}"

dll() {   # name uid3 deffile objs... -- libs... (import library names or .dso paths)
  local name=$1 uid=$2 def=$3; shift 3
  local objs=(); while [ "$1" != -- ]; do objs+=("$1"); shift; done; shift
  local link="$name{000a0000}[${uid#0x}].dll"
  # only the .def's names are dynamic: the RI's API functions are dllexport'ed by the SDK headers,
  # and extra dynamic symbols make elf2e32_next loop
  { echo "KHR { global:"; grep -o "^\s*[A-Za-z_][A-Za-z0-9_]* @" "$def" | grep -v absent_export | sed 's/ @/;/'; echo "local: *; };"; } > "$OBJ/$name.vers"
  sc_link dll "$OBJ/$name.elf" "$link" _E32Dll --exports "$OBJ/$name.vers" "${objs[@]}" -- "$@"
  sc_e32 "$OBJ/$name.elf" "$OUT/$name.dll" --targettype=DLL --linkas="$link" \
    --uid1=0x10000079 --uid2=0x1000008d --uid3=$uid --sid=$uid --vid=0x0 --capability="All-TCB" \
    --fpu=softvfp --definput="$def" --dso="$OUT/$name.dso" --dlldata
  echo "khr: $OUT/$name.dll $(stat -c %s "$OUT/$name.dll") bytes"
}
dll libEGL 0x10281ab8 "$OBJ/libEGL.def" "$OBJ/startup.o" "${VGOBJS[@]}" "$OBJ/eglos.o" "$OBJ/hostgl.o" \
  "${SYOBJS[@]}" "$OBJ/support.o" "$OBJ/khr_alias.o" -- euser ws32 fbscli surfacemanager libm scppnwdl drtaeabi \
  "$OBJ/surfaceupdateclient.dso"
# forwarders: OpenVG, and OpenGL ES 1.x (libGLES_CM = S60 3rd edition's EGL + GL; libGLESv1_CM = GL)
for v in libOpenVG:0x10281ab9 libOpenVGU:0x10281c47 libGLES_CM:0x101fcabd libGLESv1_CM:0x102836be libGLESv2:0x10285a7a; do
  n=${v%%:*}
  sc_cc "$OBJ/$n.o" "$OBJ/$n.S" "${ARCH[@]}"
  dll $n ${v#*:} "$OBJ/$n.def" "$OBJ/startup.o" "$OBJ/$n.o" "$OBJ/support.o" -- "$OUT/libEGL.dso" euser
done
