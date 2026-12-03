# uibench: a repeatable UI run of the hosted 808 on the N9 and what it cost (on the phone; owner 2026-12-02: measure
# with tools, not by hand). the lock key if the screen is dark, the home screen (read from the panel), Menu, four scrolls of the menu
# grid, back; meanwhile: frames presented, exact run time per thread (schedstat), system user/sys/idle, and the hosted
# kernel's counters read from its memory (addresses: CTR="name:0xaddr ..." from `nm` of the deployed kn_efile;
# tools/hosted/n9/uibench.py prints them; SITES=0xaddr of HostedExecTrapSites lists the svcs that still trap).
#   sh uibench.sh [LABEL]       -> /tmp/uibench-LABEL.txt   (MODE=idle: 10 s on the menu grid, no input; SKIPDRAW=MODE;
#                                  KSAMPLE=SECONDS: kernel/thread CPU samples of the run -> /tmp/uibench-LABEL.ks)
L=${1:-run}; OUT=/tmp/uibench-$L.txt
K=$(pidof kn_efile); G=$(for p in $(pidof glserver); do grep -q chan /proc/$p/cmdline 2>/dev/null && echo $p; done | head -1)
SHM=/mnt/q/root/run/qembian/phone.shm
N="chroot /mnt/q/root /usr/bin/n9poke /run/qembian/phone.shm"
pres() { od -An -tu4 -j192 -N4 $SHM | tr -d ' '; }
rd() { dd if=/proc/$K/mem bs=4 skip=$(( $1 / 4 )) count=1 2>/dev/null | od -An -tu4 | tr -d ' '; }
ctr() { for nv in $CTR; do echo "${nv%%:*} $(rd $((${nv##*:})))"; done; }
threads() { for x in $K $G; do for t in /proc/$x/task/*; do read a b c < $t/schedstat; read n < $t/comm; set -- $(cut -d' ' -f14,15 $t/stat); echo "${t##*/} $a $c $b $1 $2 $n"; done; done; }
# a known state: awake, the home screen. Keys cannot tell (Menu toggles, End does not leave the menu): a panel pixel
# does: (64,140) is the blue Contacts icon in the menu grid, the grey clock widget on the home screen
inmenu() { chroot /mnt/q/root /usr/bin/scangrab 2>/dev/null | dd bs=1 skip=$((15 + (140 * 480 + 64) * 3)) count=3 2>/dev/null | od -An -tu1 | awk '{exit !($3 - $1 > 80)}'; }
p0=$(pres); $N tap 27 615 frames 1500 > /dev/null 2>&1
[ "$(pres)" = "$p0" ] && $N key 0xb3 wait 3000 > /dev/null 2>&1
inmenu && $N tap 27 615 wait 1500 > /dev/null 2>&1
inmenu && $N tap 27 615 wait 1500 > /dev/null 2>&1
inmenu && echo "uibench: not on the home screen" > $OUT && exit 1
# the measured run. MODE=idle: the menu grid opened first (not measured), then 10 s with no input (the background
# cost: CPU that is not per frame), then back
[ "$MODE" = idle ] && $N tap 27 615 frames 1500 wait 3000 > /dev/null 2>&1
# SKIPDRAW=1|all|compose|fills|sblend (roadmap step 4a, measurement step): the GL server skips that drawing during the
# measured run (glserver SIGUSR2 with the mode in its SYBORG_GL_DIAG_FILE: 1/all = no layer draws and no OpenVG
# fills, compose = no layer draws, fills = no fills, sblend = no multiply/darken/lighten fills; requests, replies and
# swaps stay), switched back after it. Needs the measurement build (DIAG=1): a release server ignores the signal, and
# the run stops rather than measuring normal drawing under a skip label.
RUNQ=/mnt/q/root/run/qembian
skip() {
  [ -n "$SKIPDRAW" ] || return 0
  m=off; [ "$1" = on ] && { m=$SKIPDRAW; [ "$m" = 1 ] && m=all; }
  echo $m > $RUNQ/gl.diag
  n0=$(grep -c "diagnostic: drawing" $RUNQ/gl.log); kill -USR2 $G; n=0
  while [ "$(grep -c "diagnostic: drawing" $RUNQ/gl.log)" = "$n0" ]; do
    n=$((n + 1)); [ $n -gt 20 ] && { echo "uibench: the GL server did not switch to $m (a release build?)" > $OUT; exit 1; }
    usleep 50000
  done
}
skip on
threads > /tmp/ub.ta; ctr > /tmp/ub.ca; head -1 /proc/stat > /tmp/ub.sa; p0=$(pres); t0=$(cut -d' ' -f1 /proc/uptime)
# KSAMPLE=SECONDS: tools/hosted/n9/ksample (system-wide CPU samples with kernel call chains) over the measured run only
# (the run is ~9.3 s; ksample's own cost, ~5% CPU, is in the numbers), report in /tmp/uibench-LABEL.ks
[ -n "$KSAMPLE" ] && /mnt/q/bundle/ksample $KSAMPLE > /tmp/uibench-$L.ks 2>&1 &
if [ "$MODE" = idle ]; then
  $N wait 10000 > /tmp/ub.poke 2>&1
else
  $N tap 27 615 frames 1500 swipe 180 540 180 120 600 frames 1000 swipe 180 120 180 540 600 frames 1000 \
     swipe 180 540 180 120 600 frames 1000 swipe 180 120 180 540 600 frames 1000 tap 27 615 frames 1200 > /tmp/ub.poke 2>&1
fi
t1=$(cut -d' ' -f1 /proc/uptime); p1=$(pres); head -1 /proc/stat > /tmp/ub.sb; ctr > /tmp/ub.cb; threads > /tmp/ub.tb
[ -n "$KSAMPLE" ] && wait
skip off
[ "$MODE" = idle ] && $N tap 27 615 wait 1500 > /dev/null 2>&1
dt=$(echo "$t1 $t0" | awk '{print $1 - $2}')
{
echo "uibench $L: $((p1 - p0)) frames in $dt s = $(echo "$p1 $p0 $dt" | awk '{printf "%.1f", ($1 - $2) / $3}') fps"
paste /tmp/ub.sa /tmp/ub.sb | awk '{u=$13-$2; n=$14-$3; s=$15-$4; i=$16-$5; w=$17-$6; q=$18-$7+$19-$8; t=u+n+s+i+w+q; printf "cpu: user %.0f%% sys %.0f%% idle %.0f%% (irq+softirq %.0f%%)\n", (u+n)*100/t, s*100/t, (i+w)*100/t, q*100/t}'
# per thread: on the CPU, switches in, runnable but waiting for the CPU (schedstat run_delay), of the CPU time the
# share in the Linux kernel (stime / (utime + stime), clock ticks)
awk -v dt=$dt 'NR==FNR{r[$1]=$2;c[$1]=$3;w[$1]=$4;u[$1]=$5;k[$1]=$6;next} ($1 in r){d=$2-r[$1]; uu=$5-u[$1]; kk=$6-k[$1]; if(d>0) printf "%5.1f%% %6.0f sw/s %5.1f%% runq %3.0f%% sys  %s\n", d/dt/1e7, ($3-c[$1])/dt, ($4-w[$1])/dt/1e7, uu+kk ? kk*100/(uu+kk) : 0, $7}' /tmp/ub.ta /tmp/ub.tb | sort -rn | head -16
awk -v dt=$dt 'NR==FNR{a[$1]=$2;next}{d=$2-a[$1]; if($1 ~ /Hi$/){hi=d; next} if($1 == "GlRequestNs"){r[$1]=d; next} if(d<0)d+=4294967296; r[$1]=d; printf "%-16s %8.0f/s\n", $1, d/dt}
  END{if("GlRequestNs" in r){ns=r["GlRequestNs"]+hi*4294967296;
      printf "GL requests: %.0f%% of the run waiting on the GL server, %.0f us each\n", ns/dt/1e7, r["GlRequests"] ? ns/1000/r["GlRequests"] : 0}}' /tmp/ub.ca /tmp/ub.cb
# the svcs that still trap (vectors_cpu.cpp HostedExecTrapSites: 64 x {pc | Thumb bit, count}), since boot
if [ -n "$SITES" ]; then
  dd if=/proc/$K/mem bs=8 skip=$(( SITES / 8 )) count=64 2>/dev/null > /tmp/ub.sites
  od -An -tx4 -w8 -v /tmp/ub.sites > /tmp/ub.sx; od -An -tu4 -w8 -v /tmp/ub.sites > /tmp/ub.su
  paste /tmp/ub.sx /tmp/ub.su | awk '$1 != "00000000" {print $4, $1}' | sort -rn | head -12 | awk '{printf "trap site %s: %d\n", $2, $1}'
fi
grep -E "^(swipe|frames)" /tmp/ub.poke | awk '{printf "%s ", $8} END{print "fps per step"}'
} > $OUT
cat $OUT
