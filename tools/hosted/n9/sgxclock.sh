# SGX clock check on the N9 (2026-12-03), run on the phone with no GL client running (the 808 stopped):
#   sgxclock.sh check            what Linux says (sgx_fck rate and parent), what CM_CLKSEL_SGX holds, and the SGX's
#                                real clock: its HWPerf cycle counter (clocks/16) against the host clock
#                                while targetprobe draws; prints MISMATCH when the real clock is not Linux's
#   sgxclock.sh parent NAME...   the same per sgx_fck parent (needs /tmp/sgxclk.ko, tools/hosted/n9/sgxclk)
#   sgxclock.sh raw VALUE...     the same per raw CM_CLKSEL_SGX value (measurement only: Linux keeps its own idea)
# Each line also has targetprobe's frame times (ms, wall). Restores the clock it found.
# Background: patch 0006 (the composite mux's latch pulsed bit 0 of the register: odd values never reached it).
R=/mnt/q/root; TI=/opt/ti335x; Q=/sys/module/pvrsrvkm_omap3630_sgx530_125/parameters/qdiag; REG=0x48004B40
E="MESA_LOADER_DRIVER_OVERRIDE=pvr LD_LIBRARY_PATH=$TI/lib LIBGL_DRIVERS_PATH=$TI/lib/dri DRMNAME_AS=tilcdc DMAHEAP_AS=default_cma_region LD_PRELOAD=$TI/drmname-shim.so"
measure() {         # $1 label
  echo 10 > $Q                                   # HWPerf on: the kernel's reader enables it, but only with the SGX
  env $E chroot $R /q/glserver/targetprobe /dev/dri/card0 3 > /dev/null 2>&1     # awake (a few frames), then off
  echo 0 > $Q
  env $E chroot $R /q/glserver/hwperf 4 > /tmp/sgxclock.hwp 2>/dev/null &
  HP=$!; sleep 0.3
  T=$(env $E chroot $R /q/glserver/targetprobe /dev/dri/card0 60 2>/dev/null | awk '/per frame/{printf "%s %s ", $1, $3}')
  wait $HP
  REAL=$(grep HWT /tmp/sgxclock.hwp | awk 'NR==3{u0=$2;c0=$3} {u=$2;c=$3} END{if(u>u0&&c>c0) printf "%.1f", (c-c0)*16/(u-u0)}')
  LIN=$(cat /sys/kernel/debug/clk/sgx_fck/clk_rate)
  M=$(awk -v r="$REAL" -v l="$LIN" 'BEGIN{d=r-l/1e6; if(r==""||d>2||d<-2) print "MISMATCH"; else print "ok"}')
  echo "$1: linux $LIN from $(cat /sys/kernel/debug/clk/sgx_fck/clk_parent), reg $(devmem $REG 32), real ${REAL:-?} MHz $M | $T"
}
OLD=$(devmem $REG 32)
case $1 in
check) measure check;;
parent) shift; for P in "$@"; do rmmod sgxclk 2>/dev/null; insmod /tmp/sgxclk.ko parent=$P || continue; measure "$P"; done
        rmmod sgxclk 2>/dev/null;;
raw) shift; for V in "$@"; do devmem $REG 32 $V; measure "value $V"; done;;
*) sed -n 2,9p "$0"; exit 2;;
esac
devmem $REG 32 $OLD
