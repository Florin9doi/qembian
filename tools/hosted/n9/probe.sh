#!/bin/sh
# qembian N9 probe: what the host profile and the GL server need (read-only).
s() { echo; echo "=== $*"; }
s kernel; uname -a; cat /proc/cmdline; cat /proc/cpuinfo | head -20; free; cat /proc/meminfo | head -5
s dmesg-errors; dmesg | grep -iE "error|fail|timeout|unable|not found|deferred" | head -80
s display; ls -l /dev/dri /dev/fb* 2>&1; cat /sys/class/drm/*/status 2>/dev/null; for c in /sys/class/drm/card*-*; do echo "$c: $(cat $c/status 2>/dev/null) $(cat $c/modes 2>/dev/null | tr '\n' ' ')"; done; cat /sys/class/graphics/fb0/virtual_size 2>/dev/null
dmesg | grep -iE "dss|dsi|omapdrm|panel|drm" | head -40
s gpu; ls /lib/modules/*/ 2>&1 | head; find / -name "pvrsrvkm*.ko" 2>/dev/null; dmesg | grep -iE "sgx|pvr" | head -20
s input; cat /proc/bus/input/devices
s i2c; for d in /sys/bus/i2c/devices/*; do echo "$d $(cat $d/name 2>/dev/null) $(basename $(readlink $d/driver 2>/dev/null) 2>/dev/null)"; done
s power; for p in /sys/class/power_supply/*; do echo "$p:"; cat $p/uevent 2>/dev/null; done
s backlight; ls /sys/class/backlight/ /sys/class/leds/ 2>&1
s watchdog; ls -l /dev/watchdog* 2>&1; cat /sys/class/watchdog/*/identity /sys/class/watchdog/*/timeout 2>/dev/null
s net; ifconfig -a; ls /sys/class/net
s phonet-modem; dmesg | grep -iE "ssi|hsi|modem|phonet|cmt" | head -20
s storage; cat /proc/partitions; dmesg | grep -iE "mmc" | head -20
s sound; cat /proc/asound/cards 2>&1
s irq; cat /proc/interrupts
s full-dmesg; dmesg
