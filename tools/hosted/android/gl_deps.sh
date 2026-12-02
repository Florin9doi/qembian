#!/usr/bin/env bash
# What the app's GL server (android-hosted/app/src/main/cpp/hostedgl.c) links against, built with the NDK for each
# ABI the APK carries (arm64-v8a, armeabi-v7a) at the app's minSdk (29, Android 10: libraries built for a newer API
# may call what Android 10's libc lacks): the Android glib (android/native/build.sh deps), libsyvg.a (build.sh syvg)
# and the epoxy shim headers that map epoxy's names to the NDK's EGL/GLES (android/native/gen_epoxy_shim.py, over
# glserver.c too). Output: build/android-hosted/deps/<abi>/{prefix,syvg,include}. Steps already done are skipped (the
# shim is always regenerated). The QEMU app's build/android (arm64, API 30) is not touched.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"; cd "$ROOT"
NDK="${ANDROID_NDK:-$HOME/Android/Sdk/ndk/28.2.13676358}"
TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
for abi in ${ABIS:-arm64-v8a armeabi-v7a}; do
    out="$ROOT/build/android-hosted/deps/$abi"
    ANDROID_ABI=$abi ANDROID_API=29 ANDROID_OUT="$out" ANDROID_NO_PIXMAN=1 android/native/build.sh deps
    ANDROID_ABI=$abi ANDROID_API=29 ANDROID_OUT="$out" android/native/build.sh syvg
    python3 android/native/gen_epoxy_shim.py "$TC/sysroot/usr/include" "$out/include" \
        src/qemu-syborg/hw/arm/syborg*.[ch] src/syvg/*.cpp src/syvg/*.h src/hosted/glserver/glserver.c
    echo "gl_deps: $out ready"
done
