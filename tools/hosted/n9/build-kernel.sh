#!/bin/sh
# Build the N9 RAM-boot kernel (docs/research/n9-hosted-808.md, S1): openpvrsgx tree in build/n9/linux,
# objects in build/n9/kbuild, result build/n9/out/zImage-n9 (zImage + appended omap3-n9-qembian.dtb, initramfs inside).
# Usage: tools/hosted/n9/build-kernel.sh [full|safe] [jobs]   (safe: no display/touch/GPU, output zImage-n9-safe)
set -eu
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
N9=$ROOT/build/n9; SRC=$N9/linux; OUT=$N9/out; HERE=$ROOT/tools/hosted/n9
V=${1:-full}; J=${2:-$(nproc)}
case $V in full) SUF=; OBJ=$N9/kbuild;; safe) SUF=-safe; OBJ=$N9/kbuild-safe;; *) echo "variant full|safe"; exit 2;; esac
M="make -C $SRC O=$OBJ ARCH=arm LLVM=1 -j$J"
mkdir -p $OBJ $OUT
# our kernel patches (platform/hosts/nokia-n9/patches/*.patch), applied once to the source tree (a stack)
$HERE/apply-patches.sh $SRC $ROOT/platform/hosts/nokia-n9/patches
# every platform/hosts/nokia-n9/*.dts is built; each gives its own image zImage-n9[-safe][-<dts suffix>]
DTS=$(cd $ROOT/platform/hosts/nokia-n9 && ls *.dts | sed 's/\.dts$//')
for d in $DTS; do
	cp $ROOT/platform/hosts/nokia-n9/$d.dts $SRC/arch/arm/boot/dts/ti/omap/
	grep -q "$d.dtb" $SRC/arch/arm/boot/dts/ti/omap/Makefile || \
		sed -i "s/\tomap3-n9.dtb \\\\/\tomap3-n9.dtb \\\\\n\t$d.dtb \\\\/" $SRC/arch/arm/boot/dts/ti/omap/Makefile
done
gen_list() {	# initramfs list: busybox, init, probe, and the SGX modules once built
	sed -e "s#@BUSYBOX@#$N9/dl/busybox-armv7l#" -e "s#@DIR@#$HERE#" $HERE/initramfs.list.in > $N9/initramfs$SUF.list
	# full: the GPU module, loaded by init (/lib/modules/auto). safe: display/panel/touch/GPU with dependencies in
	# /lib/modules/manual + load order, loaded by hand (n9-load)
	echo "dir /lib/modules/auto 755 0 0" >> $N9/initramfs$SUF.list
	echo "dir /lib/modules/manual 755 0 0" >> $N9/initramfs$SUF.list
	if [ $V = full ]; then
		for k in $(find $OBJ/drivers/gpu/drm/pvrsgx -name 'pvrsrvkm_omap3630_*.ko' 2>/dev/null); do
			echo "file /lib/modules/auto/$(basename $k) $k 644 0 0" >> $N9/initramfs$SUF.list
		done
	elif [ -e $OBJ/vmlinux ]; then
		: > $N9/modorder$SUF.txt
		for m in omapdrm panel_dsi_cm atmel_mxt_ts $(cd $OBJ && find drivers/gpu/drm/pvrsgx -name 'pvrsrvkm_omap3630_*.ko' -printf '%f\n' | sed 's/\.ko$//'); do
			for k in $($HERE/modset.py $OBJ $m); do
				grep -q "/$(basename $k) " $N9/initramfs$SUF.list || echo "file /lib/modules/manual/$(basename $k) $k 644 0 0" >> $N9/initramfs$SUF.list
				echo "$m $(basename $k)" >> $N9/modorder$SUF.txt
			done
		done
		echo "file /lib/modules/manual/order.txt $N9/modorder$SUF.txt 644 0 0" >> $N9/initramfs$SUF.list
	fi
}
gen_list
$M omap2plus_defconfig
FR=$ROOT/platform/hosts/nokia-n9/kernel.config; [ $V = safe ] && FR="$FR $ROOT/platform/hosts/nokia-n9/kernel-safe.config"
$SRC/scripts/kconfig/merge_config.sh -m -O $OBJ $OBJ/.config $FR
sed -i "s#^CONFIG_INITRAMFS_SOURCE=.*#CONFIG_INITRAMFS_SOURCE=\"$N9/initramfs$SUF.list\"#" $OBJ/.config
$M olddefconfig
# report options of the fragment that did not survive (missing dependency or renamed)
cat $FR | grep -E '^CONFIG_' | grep -v INITRAMFS_SOURCE | while IFS= read -r l; do
	grep -qxF "$l" $OBJ/.config || echo "config: NOT SET AS ASKED: $l"; done
$M zImage dtbs modules
gen_list; $M zImage		# second pass: the SGX modules into the initramfs
for d in $DTS; do
	x=${d#omap3-n9-qembian}
	cat $OBJ/arch/arm/boot/zImage $OBJ/arch/arm/boot/dts/ti/omap/$d.dtb > $OUT/zImage-n9$SUF$x
	ls -la $OUT/zImage-n9$SUF$x
done; grep -c '^file' $N9/initramfs$SUF.list
