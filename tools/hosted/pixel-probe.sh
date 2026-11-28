#!/bin/sh
# Pixel 3a probe (docs/hosted-eka2/pixel-3a-native-plan.md, step 0): collects what the boot-into-Symbian image
# needs from the phone's current Linux: kernel and its config, display (DRM card, connector, modes), GPU (driver,
# firmware files, Mesa GBM/EGL/GLES libraries), input devices (touch, power, volume), partitions and boot setup.
# Changes nothing on the phone. Needs only a POSIX sh with cat/ls/grep/find (busybox on pmOS is enough).
# Run as root for the kernel log lines (doas sh pixel-probe.sh); without root those lines are skipped.
#   sh pixel-probe.sh            -> writes ./pixel-probe-report.txt, bring that file back
OUT=${1:-pixel-probe-report.txt}
exec > "$OUT" 2>&1

sec() { echo; echo "=== $*"; }
show() { [ -e "$1" ] && { echo "--- $1"; cat "$1" 2>/dev/null; } }

sec "kernel"
uname -a
show /proc/cmdline
show /etc/os-release
echo "cpus: $(grep -c ^processor /proc/cpuinfo)"
grep -E '^(CPU part|CPU variant|Features)' /proc/cpuinfo | sort | uniq -c

sec "kernel config (what our image and process need)"
if [ -r /proc/config.gz ]; then
    zcat /proc/config.gz | grep -E '^CONFIG_(COMPAT|SECCOMP_FILTER|ARMV8_DEPRECATED|SWP_EMULATION|CP15_BARRIER_EMULATION|MEMFD_CREATE|DRM|DRM_MSM|DRM_MSM_DPU|DRM_MSM_DSI|DRM_PANEL_[A-Z0-9_]*|DRM_FBDEV_EMULATION|INPUT_EVDEV|INPUT_UINPUT|RMI4_[A-Z0-9_]*|TOUCHSCREEN_[A-Z0-9_]*|INPUT_PM8941_PWRKEY|KEYBOARD_GPIO|SND_SOC_QCOM|USB_CONFIGFS[A-Z0-9_]*|BLK_DEV_INITRD|DEVTMPFS[A-Z0-9_]*|FW_LOADER[A-Z0-9_]*|MODULES)='
else
    echo "no /proc/config.gz"; ls /boot 2>/dev/null
fi
echo "--- loaded modules"; cat /proc/modules 2>/dev/null | cut -d' ' -f1 | sort | tr '\n' ' '; echo

sec "display (DRM)"
ls -l /dev/dri 2>/dev/null
for c in /sys/class/drm/card*; do
    [ -e "$c/device/driver" ] && echo "$c driver: $(basename "$(readlink "$c/device/driver")")"
done
for c in /sys/class/drm/card*-*; do
    [ -d "$c" ] || continue
    echo "$c status=$(cat "$c/status" 2>/dev/null) enabled=$(cat "$c/enabled" 2>/dev/null) dpms=$(cat "$c/dpms" 2>/dev/null)"
    echo "  modes: $(cat "$c/modes" 2>/dev/null | tr '\n' ' ')"
done
ls /sys/class/backlight 2>/dev/null && for b in /sys/class/backlight/*; do echo "$b max=$(cat "$b/max_brightness") now=$(cat "$b/brightness")"; done
ls -l /dev/fb* 2>/dev/null

sec "GPU firmware files"
find /lib/firmware -iname 'a6*' -o -iname '*zap*' -o -iname '*gmu*' 2>/dev/null | head -20
sec "Mesa / GBM / EGL / GLES libraries"
for p in /usr/lib /usr/lib64 /lib; do
    ls "$p"/libgbm.so* "$p"/libEGL.so* "$p"/libGLESv2.so* "$p"/libdrm.so* "$p"/libdrm_freedreno.so* 2>/dev/null
    ls "$p"/dri 2>/dev/null | grep -i -E 'msm|freedreno|kms_swrast|swrast|libgallium'
    ls "$p"/libgallium*.so 2>/dev/null
done
command -v apk >/dev/null && apk info -e mesa-egl mesa-gles mesa-gbm mesa-dri-gallium libdrm 2>/dev/null

sec "input devices"
cat /proc/bus/input/devices 2>/dev/null
ls -l /dev/input 2>/dev/null

sec "storage and boot"
cat /proc/partitions
ls -l /dev/disk/by-partlabel 2>/dev/null | sed 's/.*\(by-partlabel\)\?  *//' | grep -E 'boot|userdata|system|vendor|dtbo|super|vbmeta'
df -h / 2>/dev/null
echo "--- init: $(readlink /sbin/init 2>/dev/null || echo /sbin/init)"
ls /etc/runlevels/default 2>/dev/null | tr '\n' ' '; echo
show /proc/sys/abi/swp
show /proc/sys/abi/cp15_barrier

sec "kernel log: display, GPU, touch, firmware (root only)"
if [ "$(id -u)" = 0 ]; then
    dmesg | grep -i -E 'msm|adreno|a6xx|gpu|dsi|dpu|panel|drm|rmi4|synaptics|touch|firmware|pwrkey|resin' | head -150
else
    echo "not root: skipped"
fi

echo; echo "probe done: $(date)"
