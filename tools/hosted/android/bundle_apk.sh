#!/usr/bin/env bash
# tools/hosted/android/bundle_apk.sh: the release APK with the 808 firmware inside, for private sharing (it carries
# proprietary firmware: never commit it, never publish it). Builds the firmware pack and both phone programs, then
# assembleRelease -PbundleRom; the app imports the pack on its first start (Firmware.kt AssetSource).
#   bundle_apk.sh [--rebuild]   -> build/android-hosted/qembian-808-rom.apk
# The phone programs (a64 and 32-bit kn_efile) are the ones already built (the tested ones) unless --rebuild or missing.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$ROOT"
A64=build/hosted/htest/a64/nokia-808-rm807/t/kn_efile; A32=build/hosted/htest/dev/nokia-808-rm807/t/kn_efile
[ "${1:-}" = --rebuild ] || [ ! -f "$A64" ] && python3 tools/hosted/htest.py --arch a64 --rom nokia-808-rm807 --build-only kn_efile
[ "${1:-}" = --rebuild ] || [ ! -f "$A32" ] && python3 tools/hosted/htest.py --arch arm --rom nokia-808-rm807 --build-only kn_efile
ls -l "$A64" "$A32"
# the app's ROM: the camera-hostbridge variant (our camera plug-in). The stock camera stack dies without hardware in
# its start-up window and leaves the window server in landscape (docs/hostbridge/sensors.md "landscape stuck"; a
# friend's phone 2026-12-02: the menu drawn turned, its bottom cut off)
python3 tools/hosted/android/firmware_pack.py --variant camera-hostbridge --out build/android-hosted/pack/nokia-808-rm807
(cd android-hosted && ./gradlew -q assembleRelease -PbundleRom=../build/android-hosted/pack)
OUT=build/android-hosted/qembian-808-rom.apk
cp android-hosted/app/build/outputs/apk/release/app-release.apk "$OUT"
# the next plain build must not keep the firmware: rebuild without it
(cd android-hosted && ./gradlew -q assembleRelease)
ls -l "$OUT"
