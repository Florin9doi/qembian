#!/bin/sh
# Sets up the Pixel 3a (pmOS, systemd) as a qembian host. Run on the phone as root, from this directory:
#   sudo sh install.sh [BUNDLE_DIR]      (BUNDLE_DIR: an unpacked tools/hosted/device-bundle.py bundle)
# - /opt/qembian/current -> the bundle; qembian.service (installed, NOT enabled); qembian-mode in /usr/local/bin
# - logind ignores the power key (the phone's Power/lock)
# - suspend/hibernate masked (suspend drops the USB network and stops the phone; undo: systemctl unmask ...)
# - the camera service's packages (libcamera's `cam`, GStreamer with libcamerasrc, PIL for the JPEG; CAMERA_PKGS=0: not)
# Idempotent. Phosh stays the boot target until `qembian-mode symbian`.
set -e
D=$(cd "$(dirname "$0")" && pwd)
mkdir -p /opt/qembian
[ -n "$1" ] && ln -sfn "$(cd "$1" && pwd)" /opt/qembian/current
install -m 0644 "$D/qembian.service" /etc/systemd/system/qembian.service
install -m 0755 "$D/qembian-mode" /usr/local/bin/qembian-mode
systemctl daemon-reload
# Power and volume belong to the phone: logind must not power off/suspend on them (glserver also grabs them)
mkdir -p /etc/systemd/logind.conf.d
printf '[Login]\nHandlePowerKey=ignore\nHandlePowerKeyLongPress=ignore\nHandleSuspendKey=ignore\n' > /etc/systemd/logind.conf.d/qembian.conf
systemctl kill -s HUP systemd-logind 2>/dev/null || true
systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target >/dev/null
# the services' Linux packages (camera: libcamera's cam, GStreamer with libcamerasrc, PIL); deploy.sh runs it too
sh "$D/host-packages.sh"
/usr/local/bin/qembian-mode status
