#!/bin/sh
# The N9's storage image (docs/research/n9-hosted-808.md): one ext4 file for MyDocs holding
#   root/    the GPU user space: Maemo Leste daedalus (SGX Mesa, sgx-ddk-um-ti343x) over Devuan, with TI's ti335x
#            libsrv_init + pvrsrvctl (the microkernel for the OMAP3630's SGX530 rev 1.2.5; Leste's are for rev 1.2.1),
#            and at /opt/ti335x TI's whole ti335x user space (Mesa, EGL, GBM, GLES for rev 1.2.5) + drmname-shim.so:
#            what the GL server runs on (2026-12-02: Leste's rev 1.2.1 GLES drew every render target with a wrong
#            layout: one line on the panel, garbage in FBOs)
#   bundle/  the 808 (tools/hosted/n9/bundle.py)
# Built on the PC with mke2fs -d (sparse files stay sparse: the 808's 8 GB E: drive). Output build/n9/n9q.ext4.
# Usage: tools/hosted/n9/mkimage.sh [size, default 2G]
set -eu
ROOT=$(cd "$(dirname "$0")/../../.." && pwd); cd "$ROOT"
N=build/n9; S=$N/img; SIZE=${1:-2G}
TI=$N/dl/ti-sgx-um/1.17.4948957_mesa_glibc-2.35/targetfs/ti335x_linux/lws-generic/release/usr
[ -d "$TI" ] || { echo "mkimage: no $TI (git clone -b 1.17.4948957/mesa/glibc-2.35 https://git.ti.com/git/graphics/omap5-sgx-ddk-um-linux.git)"; exit 1; }
TK=$N/dl/ti-sgx-um/ti-img-sgx_kirkstone_1.17.4948957/targetfs/ti335x
[ -d "$TK" ] || { echo "mkimage: no $TK (git clone -b ti-img-sgx/kirkstone/1.17.4948957 https://git.ti.com/git/graphics/omap5-sgx-ddk-um-linux.git)"; exit 1; }
rm -rf "$S"; mkdir -p "$S"
python3 tools/hosted/n9/mkrootfs.py "$S/root" sgx-ddk-um-ti343x libgbm1 libegl-mesa0 libegl1 libgles2 libgl1-mesa-dri \
	kmscube mesa-utils-bin busybox libepoxy0 libglib2.0-0 e2fsprogs libatomic1 libwayland-client0 libwayland-server0 \
	libzstd1
cp -a "$TI/lib/libsrv_init.so"* "$S/root/usr/lib/arm-linux-gnueabihf/"
cp -a "$TI/bin/pvrsrvctl" "$S/root/usr/bin/pvrsrvctl"
# TI's ti335x stack for the GL server (start.sh: LD_LIBRARY_PATH, LIBGL_DRIVERS_PATH, LD_PRELOAD of the shim)
mkdir -p "$S/root/opt/ti335x"; cp -a "$TK/lib" "$S/root/opt/ti335x/"; rm -rf "$S/root/opt/ti335x/lib/pkgconfig"
SR=$ROOT/build/n9/sysroot
clang --target=arm-linux-gnueabihf -march=armv7-a -mfloat-abi=hard --sysroot=$SR -fuse-ld=lld -O2 -shared -fPIC \
	-I$SR/usr/include/libdrm tools/hosted/n9/drmname-shim.c -o "$S/root/opt/ti335x/drmname-shim.so" -ldl -ldrm
cp -a $N/tools/scangrab "$S/root/usr/bin/" 2>/dev/null || true
# every library the GL server needs must be in the tree (bug 2026-12-02: libepoxy was missing)
for l in $(readelf -d $N/bundle/glserver/glserver | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'); do
	[ -n "$(find "$S/root/lib" "$S/root/usr/lib" -name "$l" | head -1)" ] || { echo "mkimage: $l (needed by the GL server) is not in the tree"; exit 1; }
done
mkdir -p "$S/root/q" "$S/root/run" "$S/root/proc" "$S/root/sys" "$S/root/dev" "$S/root/tmp"
cp -a --sparse=always $N/bundle "$S/bundle"
rm -f $N/n9q.ext4; truncate -s "$SIZE" $N/n9q.ext4
/usr/sbin/mke2fs -q -t ext4 -L qembian -m 0 -d "$S" $N/n9q.ext4
ls -ls $N/n9q.ext4
