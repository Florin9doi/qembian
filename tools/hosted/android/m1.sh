#!/usr/bin/env bash
# tools/hosted/android/m1.sh: build, install and drive the android-hosted app over adb (project android-app M1).
#   m1.sh build       the a64 kn_efile (htest) + the release APK
#   m1.sh install     adb install -r --user current (owner profile only) the release APK (first time: ask the owner)
#   m1.sh push        the firmware pack to the app's import dir (tools/hosted/android/firmware_pack.py --push)
#   m1.sh import|preflight|boot|stop   start the app with that action (the screen must be on and unlocked)
#   m1.sh pull        the app's run dir (serial logs, reports) to build/android-hosted/device/
#   m1.sh facts       what the phone is (model, Android, kernel, page size, ABIs)
# Never changes adb or developer settings (plan.md M1). ANDROID_SERIAL picks the phone.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PKG=org.qembian.hosted
APK="$ROOT/android-hosted/app/build/outputs/apk/release/app-release.apk"
case "${1:-}" in
build)
    python3 "$ROOT/tools/hosted/htest.py" --arch a64 --rom nokia-808-rm807 --build-only kn_efile
    (cd "$ROOT/android-hosted" && ./gradlew -q assembleRelease testDebugUnitTest) ;;
install) adb install -r --user current "$APK" ;;   # owner only: a plain install also put a copy in Samsung Dual Messenger (user 95)
push) python3 "$ROOT/tools/hosted/android/firmware_pack.py" --variant camera-hostbridge --out "$ROOT/build/android-hosted/pack/nokia-808-rm807" --push ;;   # the app's ROM: camera plug-in (no landscape stuck)
import|preflight|boot|stop) adb shell am start -n "$PKG/.MainActivity" --es action "$1" ;;
pull)	# file by file: one unreadable file (0600 logs of app builds before 2026-12-02) must not stop the rest
	D="$ROOT/build/android-hosted/device/run"; mkdir -p "$D"
	for f in $(adb shell ls "/sdcard/Android/data/$PKG/files/run/" | tr -d '\r'); do
		[ -s "$D/$f" ] && [ "${f#serial-}" = "$f" ] && continue
		adb pull "/sdcard/Android/data/$PKG/files/run/$f" "$D/$f" >/dev/null 2>&1 || echo "skipped $f (unreadable)"
	done
	ls "$D" ;;
facts) adb shell 'echo "$(getprop ro.product.manufacturer) $(getprop ro.product.model) ($(getprop ro.product.device)), Android $(getprop ro.build.version.release) (API $(getprop ro.build.version.sdk), $(getprop ro.build.display.id)), kernel $(uname -r), page size $(getconf PAGE_SIZE), ABIs $(getprop ro.product.cpu.abilist)"' ;;
*) sed -n 2,10p "$0"; exit 2 ;;
esac
