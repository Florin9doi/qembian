# ptcheck (N9, 2026-12-03): the GL server's --present-thread against --window-bound on the boot replay, on the panel.
# Stops the phone (the replay needs the panel), replays /q/journal/boot.cap with each mode, holds the last frame and
# grabs the panel (scangrab) into /tmp/ptcheck-MODE.ppm. One line per mode:
#   PTCHECK MODE rc RC presents N seconds S
# Usage (root, on the phone): sh ptcheck.sh [BUILD]     (BUILD: /q/glserver/glserver-BUILD, default the deployed one)
# tests/n9_present_thread_test.py runs it (N9_LIVE=1) and compares the grabs.
pidof kn_efile > /dev/null && (cd /mnt/q/bundle && sh start.sh stop)
R=/mnt/q/root; TI=/opt/ti335x; BIN=/q/glserver/glserver${1:+-$1}
for m in window-bound present-thread; do
    L=/tmp/ptcheck-$m.log
    rm -f $L /tmp/ptcheck-$m.ppm
    env MESA_LOADER_DRIVER_OVERRIDE=pvr LD_LIBRARY_PATH=$TI/lib LIBGL_DRIVERS_PATH=$TI/lib/dri \
        LD_PRELOAD=$TI/drmname-shim.so DRMNAME_AS=tilcdc DMAHEAP_AS=default_cma_region REPLAY_HOLD=4 \
        timeout 120 chroot $R $BIN --kms /dev/dri/card0 --dummy-surface --$m --compose-direct --fit --vsync-hz 0 \
        --replay /q/journal/boot.cap > $L 2>&1 &
    P=$!
    while ! grep -q "replay done" $L 2>/dev/null; do kill -0 $P 2>/dev/null || break; sleep 0.5; done
    sleep 1
    chroot $R /usr/bin/scangrab > /tmp/ptcheck-$m.ppm 2>/dev/null
    wait $P
    rc=$?
    n=$(sed -n 's/.*all: \([0-9]*\) presents in \([0-9.]*\) s.*/\1 seconds \2/p' $L)
    echo "PTCHECK $m rc $rc presents ${n:-0 seconds 0}"
done
