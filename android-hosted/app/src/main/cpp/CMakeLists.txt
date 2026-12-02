# libhostedjni.so: starts and watches the phone program (libsymbian.so / libsymbian32.so) for the app (Native.kt)
# libhostedgl.so: the board's GL server as a thread of the app (hostedgl.c, Gl.kt): glserver.c + syborg_gl.c against
# the Android glib, epoxy shim and syvg that tools/hosted/android/gl_deps.sh builds per ABI
cmake_minimum_required(VERSION 3.22)
project(hostedjni C)
add_library(hostedjni SHARED hostedjni.c)
target_compile_options(hostedjni PRIVATE -Wall -Wextra -Werror)
target_link_libraries(hostedjni log)

get_filename_component(QROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
set(ABLD "${QROOT}/build/android-hosted/deps/${ANDROID_ABI}")   # per ABI, API 29 (gl_deps.sh)
foreach(f "${ABLD}/syvg/libsyvg.a" "${ABLD}/prefix/lib/libglib-2.0.a" "${ABLD}/include/epoxy/gl.h")
    if(NOT EXISTS "${f}")
        message(FATAL_ERROR "no ${f}: run tools/hosted/android/gl_deps.sh")
    endif()
endforeach()
add_library(hostedgl SHARED hostedgl.c)
target_compile_definitions(hostedgl PRIVATE SYBORG_NO_FFMPEG)
target_compile_options(hostedgl PRIVATE -std=gnu11 -O2 -Wno-unused-function -Wno-unused-variable
    -Wno-unused-but-set-variable -Wno-unused-parameter -Wno-sign-compare)
target_include_directories(hostedgl PRIVATE "${ABLD}/include" "${QROOT}/src/hosted/glserver"
    "${QROOT}/src/hosted/glserver/shim" "${QROOT}/src/qemu-syborg/hw/arm" "${QROOT}/src/syvg"
    "${QROOT}/src/hosted/include/board" "${ABLD}/prefix/include/glib-2.0" "${ABLD}/prefix/lib/glib-2.0/include")
target_link_libraries(hostedgl "${ABLD}/syvg/libsyvg.a" "${ABLD}/prefix/lib/libglib-2.0.a"
    "${ABLD}/prefix/lib/libintl.a" "${ABLD}/prefix/lib/libpcre2-8.a" c++_static c++abi EGL GLESv1_CM GLESv3 android
    log m atomic)
