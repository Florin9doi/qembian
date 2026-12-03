# frametl (N9, 2026-12-03): one measured menu scroll for the frame timeline (tools/hosted/n9/frametl.py runs it).
# Probes: what frametl.py start switched on ($RUNQ/frametl.probes: any of "kernel server gpu", or "none"). Every probe
# takes CPU from the frame it measures on the N9's one core, so each can run alone (frametl.py overhead compares the
# runs' fps against the release build with nothing on):
#   kernel  kn_efile's SCHEDTRACE/GLTRACE rings (set at start), dumped after the scroll into phone.log
#   server  the measurement GL server's SYBORG_GL_TRACE ring (set at start), dumped at the same trigger
#   gpu     the SGX's HWPerf events: the kernel's reader enables them only with the SGX awake (a Menu open/close
#           draws), then goes off so tools/hosted/n9/hwperf drains the ring (every 10 ms) during the scroll
# The scroll is uibench.sh's (the same keys as every uibench run, its fps report). The dump trigger is phone.shm 0x80
# (kn_efile prints its rings, the GL server writes its ring). Output: /tmp/frametl-LABEL/ (clocks.txt, uibench.txt,
# phone-diag.log, gl-trace.txt, hwperf.txt, summary.txt).
# Usage (root, on the phone): sh frametl.sh LABEL       prints "FRAMETL done DIR" at the end
L=${1:-run}; O=/tmp/frametl-$L; rm -rf $O; mkdir -p $O
R=/mnt/q/root; TI=/opt/ti335x; RUNQ=$R/run/qembian; B=/mnt/q/bundle
Q=/sys/module/pvrsrvkm_omap3630_sgx530_125/parameters/qdiag
E="MESA_LOADER_DRIVER_OVERRIDE=pvr LD_LIBRARY_PATH=$TI/lib LIBGL_DRIVERS_PATH=$TI/lib/dri DRMNAME_AS=tilcdc DMAHEAP_AS=default_cma_region LD_PRELOAD=$TI/drmname-shim.so"
N="chroot $R /usr/bin/n9poke /run/qembian/phone.shm"
SHM=$RUNQ/phone.shm
[ -f $RUNQ/frametl.probes ] || { echo "frametl: the phone was not started by frametl.py start"; exit 1; }
P=$(cat $RUNQ/frametl.probes)
has() { case " $P " in *" $1 "*) return 0;; esac; return 1; }
{
  echo "probes $P"
  echo "build $(cat $RUNQ/frametl.build 2>/dev/null || echo ?)"
  echo "sgx_fck $(cat /sys/kernel/debug/clk/sgx_fck/clk_rate 2>/dev/null) from $(cat /sys/kernel/debug/clk/sgx_fck/clk_parent 2>/dev/null) CM_CLKSEL_SGX $(devmem 0x48004B40 32 2>/dev/null)"
  echo "cpu $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq 2>/dev/null) kHz governor $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
  echo "glserver $(md5sum $B/glserver/glserver | cut -c1-12) kn_efile $(md5sum $B/t/kn_efile | cut -c1-12)"
} > $O/clocks.txt
touch $O/phone-diag.log $O/gl-trace.txt $O/hwperf.txt
HP=
if has gpu && [ -w $Q ]; then
  echo 10 > $Q
  $N tap 27 615 frames 600 > /dev/null 2>&1; $N tap 27 615 frames 600 > /dev/null 2>&1   # Menu open, close: the SGX awake
  echo 0 > $Q
  env $E HWPERF_POLL_MS=10 chroot $R /q/glserver/hwperf 40 > $O/hwperf.txt 2> $O/hwperf.err &
  HP=$!
  sleep 1
fi
sh /tmp/uibench.sh frametl-$L > /dev/null 2>&1
cp /tmp/uibench-frametl-$L.txt $O/uibench.txt 2>/dev/null
[ -n "$HP" ] && kill $HP 2>/dev/null
wait 2>/dev/null
FRESH=-
if has kernel || has server; then
  # the dump: both rings at once (kn_efile PhoneDiag, the GL server's trace file)
  n0=$(grep -c "PHONEDIAG end" $RUNQ/phone.log)
  t0=$(stat -c %Y $RUNQ/gl.trace 2>/dev/null || echo 0)
  v=$(( $(od -An -tu4 -j128 -N4 $SHM | tr -d ' ') + 1 ))
  printf "$(printf '\\%03o\\%03o\\%03o\\%03o' $((v & 255)) $(((v >> 8) & 255)) $(((v >> 16) & 255)) $(((v >> 24) & 255)))" | dd of=$SHM bs=1 seek=128 conv=notrunc 2>/dev/null
  n=0
  while [ "$(grep -c "PHONEDIAG end" $RUNQ/phone.log)" = "$n0" ] && [ $n -lt 100 ]; do usleep 200000; n=$((n + 1)); done
  sleep 1
  awk '/PHONEDIAG begin/{buf=""; on=1} on{buf=buf $0 "\n"} /PHONEDIAG end/{on=0; last=buf} END{printf "%s", last}' $RUNQ/phone.log > $O/phone-diag.log
  has server && cp $RUNQ/gl.trace $O/gl-trace.txt 2>/dev/null
  has server && { [ "$(stat -c %Y $RUNQ/gl.trace 2>/dev/null)" != "$t0" ] && FRESH=fresh || FRESH=STALE; }
fi
echo "frametl: probes $P: $(grep -c '^SCHED ' $O/phone-diag.log) switches, $(grep -c '^GLREQ ' $O/phone-diag.log) GL round trips, $(wc -l < $O/gl-trace.txt) server events (trace file $FRESH), $(grep -c '^HWP ' $O/hwperf.txt) GPU events $(cat $O/hwperf.err 2>/dev/null | tr '\n' ' ')" | tee $O/summary.txt
head -1 $O/uibench.txt 2>/dev/null
echo "FRAMETL done $O"
