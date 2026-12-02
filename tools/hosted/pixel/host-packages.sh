#!/bin/sh
# tools/hosted/pixel/host-packages.sh: the Linux packages the bundle's services need on the phone, installed when missing.
# Run as root on the phone; install.sh and deploy.sh (every deploy) call it. Idempotent: apk runs only when something
# is missing. Bug camera-pkgs-never-installed (Pixel 2026-12-01): the camera packages were only in install.sh, which a
# deploy never runs, so the Pixel had no `cam`/GStreamer and the 808's camera showed its error screen.
#   CAMERA_PKGS=0: skip the camera's packages
# The camera service (tools/hostbridge/services/camera.py LIBCAMERA_TOOLS/ELEMENTS, docs/hostbridge/camera.md "Pixel"):
# libcamera's `cam`, GStreamer with libcamerasrc, PIL for the JPEG. Not fatal: without them the service reports no
# camera and the 808's camera app shows its own error screen (hostbridge.log says what is missing).
CAMERA_APK="libcamera-tools libcamera-gstreamer gstreamer-tools gst-plugins-base py3-pillow"
command -v apk >/dev/null || { echo "host-packages: no apk (not postmarketOS/Alpine): install by hand: $CAMERA_APK"; exit 0; }
need=
if [ "${CAMERA_PKGS:-1}" = 1 ]; then
    for p in $CAMERA_APK; do
        apk info -e "$p" >/dev/null 2>&1 || need="$need $p"
    done
fi
if [ -z "$need" ]; then
    echo "host-packages: all present"
    exit 0
fi
echo "host-packages: installing$need"
apk add $need || echo "host-packages: not installed:$need (the 808's camera will say it is not available)"
exit 0
