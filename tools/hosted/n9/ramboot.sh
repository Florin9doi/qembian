#!/bin/sh
# RAM-boot a kernel on the N9 and record everything (docs/research/n9-hosted-808.md, S1). Run as root:
#   sudo tools/hosted/n9/ramboot.sh [KERNEL [THEN_KERNEL]]
# THEN_KERNEL: a second flasher waits for the NOLO that follows the first kernel's reset (~4 s window) and boots it
# before Harmattan can overwrite RAM (used to read the dead kernel's ramoops log with the "safe" kernel).
# Phone: on, cable in, USB mode "Sync and connect". Writes build/n9/runs/<time>/: flasher.log, usb.log (USB devices
# and network interfaces every 0.5 s for 120 s), probe.txt if our kernel's USB network (gadget 0525:a4a1) answers.
set -u
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
K=${1:-$ROOT/build/n9/out/zImage-n9}; K2=${2:-}
RUNS=$ROOT/build/n9/runs; [ -w $RUNS ] || RUNS=$ROOT/build/n9/runs-$(id -un)
RUN=$RUNS/$(date +%Y%m%d-%H%M%S); mkdir -p $RUN
FL=$ROOT/build/n9/flasher/root/usr/bin/flasher
# cdc_phonet grabs the phone's phonet interface (Sync mode AND NOLO) and the flasher then fails "busy".
# "blacklist" only stops alias loads; "install ... /bin/false" stops every load. Undo: rm the file.
# root only: as a user (udev rule 99-n9-qembian.rules gives USB access) these steps are skipped
R=; [ "$(id -u)" = 0 ] && R=1
[ -n "$R" ] && echo "install cdc_phonet /bin/false" > /etc/modprobe.d/n9-no-phonet.conf
[ -n "$R" ] && modprobe -r cdc_phonet 2>/dev/null
echo "kernel $K $(md5sum < $K)" > $RUN/info.txt
# a listener left by an interrupted run holds the port: end it; ours ends with this script (trap)
pkill -f 'qembian-n9-netconsole' 2>/dev/null
# kernel log live (netconsole UDP 6666; firewalld may drop it, the dmesg.txt polling below is the fallback)
python3 -I -c '
import socket,sys
s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.bind(("0.0.0.0",6666)); s.settimeout(250)
f=open(sys.argv[1],"ab")
try:
    while True: f.write(s.recv(4096)); f.flush()
except Exception: pass' $RUN/netconsole.log qembian-n9-netconsole &
NC=$!
trap 'kill $NC $MON 2>/dev/null' EXIT INT TERM
( t0=$(date +%s.%N); end=$(( $(date +%s) + ${K2:+120+}120 )); IF=
  while [ $(date +%s) -lt $end ]; do
	now=$(date +%s.%N)
	printf '%6.1f usb: %s | net: %s | phonet: %s\n' "$(echo "$now - $t0" | bc)" \
		"$(lsusb | grep -iE '0421|0525' | sed 's/Bus //;s/Device //' | tr '\n' ';')" \
		"$(ip -br -4 addr | awk '{print $1"="$3}' | tr '\n' ' ')" "$(lsmod | grep -c '^cdc_phonet')"
	[ -n "$R" ] && lsmod | grep -q '^cdc_phonet' && modprobe -r cdc_phonet 2>/dev/null
	lsusb | grep -q '0525:a4a1' || IF=
	if [ -z "$IF" ] && lsusb | grep -q '0525:a4a1'; then
		for n in /sys/class/net/*; do
			[ "$(cat $n/device/../idVendor 2>/dev/null)" = 0525 ] && IF=$(basename $n) && GT=$(date +%s)
		done
		[ -n "$IF" ] && echo "gadget interface $IF" >> $RUN/info.txt
	fi
	if [ -n "$IF" ]; then
		# the phone's DHCP should give the PC 172.16.9.2; set it ourselves only if nothing did within 8 s
		if [ -n "$R" ] && ! ip -4 addr show $IF 2>/dev/null | grep -q 172.16.9.2 && [ $(( $(date +%s) - GT )) -ge 8 ]; then
			ip addr add 172.16.9.2/24 dev $IF 2>>$RUN/info.txt && ip link set $IF up && echo "set address by hand" >> $RUN/info.txt
		fi
		for f in dmesg.txt probe.txt watchdogs.txt; do
			curl -s -m 4 http://172.16.9.1/$f -o $RUN/$f.new && [ -s $RUN/$f.new ] && mv $RUN/$f.new $RUN/$f
			rm -f $RUN/$f.new
		done
		for f in pstore.txt; do [ -s $RUN/$f ] || curl -s -m 4 http://172.16.9.1/$f -o $RUN/$f; done
	fi
	sleep 0.5
  done ) > $RUN/usb.log 2>&1 &
MON=$!
# the phone already runs one of our kernels: reboot it over telnet; the flasher below catches the NOLO that follows
if lsusb | grep -q '0525:a4a1'; then
	echo "== phone runs our kernel: rebooting it over telnet" | tee -a $RUN/flasher.log
	( sleep 2; python3 -I $ROOT/tools/hosted/n9/n9sh.py 'sync; reboot -f' 3 >/dev/null 2>&1 ) &
fi
$FL -k $K -l -b 2>&1 | grep -v 'Device identifier' | tee -a $RUN/flasher.log
if [ -n "$K2" ]; then
	echo "== waiting for the phone's next NOLO to boot $K2" | tee -a $RUN/flasher.log
	echo "then $K2 $(md5sum < $K2)" >> $RUN/info.txt
	# the first NOLO is still on USB for a moment after "Success": wait until it has left, or the second flasher
	# grabs it and fails ("Sending request 0x04 failed"); then retry until a load succeeds (max ~3 min)
	while lsusb | grep -q '0421:0105'; do sleep 0.2; done
	t=$(( $(date +%s) + 180 ))
	while [ $(date +%s) -lt $t ]; do
		lsusb | grep -q '0421:0105' || { sleep 0.2; continue; }
		$FL -k $K2 -l -b 2>&1 | grep -v 'Device identifier' | tee $RUN/flasher2.try
		cat $RUN/flasher2.try >> $RUN/flasher.log
		grep -q '^Success' $RUN/flasher2.try && break
		echo "== retrying" | tee -a $RUN/flasher.log
		while lsusb | grep -q '0421:0105'; do sleep 0.2; done
	done
fi
wait $MON; kill $NC 2>/dev/null
[ -n "$R" ] && chown -R $(stat -c %u:%g $ROOT) $RUN
echo "== run saved in $RUN"; ls -la $RUN
