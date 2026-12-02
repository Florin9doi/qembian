#!/bin/sh
# Keep the N9 in our kernel (docs/research/n9-hosted-808.md): whenever the phone shows up in NOLO (0421:0105, e.g. ~4 s
# after a reset or a crash) or in Harmattan's "Sync and connect" (0421:051a), load and boot our kernel into RAM at once.
# Without it a reset falls through to Harmattan, which only comes back by hand. Runs as the user (udev rule
# 99-n9-qembian.rules). Log: build/n9/catcher.log. Stop: touch build/n9/catcher.stop
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
K=${1:-$ROOT/build/n9/out/zImage-n9}; FL=$ROOT/build/n9/flasher/root/usr/bin/flasher; LOG=$ROOT/build/n9/catcher.log
rm -f $ROOT/build/n9/catcher.stop
echo "$(date +%T) catcher up, kernel $K" >> $LOG
while [ ! -e $ROOT/build/n9/catcher.stop ]; do
	if lsusb | grep -qE '0421:(0105|051a)'; then
		echo "$(date +%T) phone in $(lsusb | grep -oE '0421:0(105|51a)'): booting our kernel" >> $LOG
		$FL -k "$K" -l -b 2>&1 | grep -v 'Device identifier' | tail -3 >> $LOG
		sleep 20
	fi
	sleep 0.3
done
echo "$(date +%T) catcher stopped" >> $LOG
