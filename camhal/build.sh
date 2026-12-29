#!/bin/bash
set -e
CLANG=/home/jica/lineage-24.0/prebuilts/clang/host/linux-x86/clang-r596125/bin/clang++
CXX_INC=/home/jica/lineage-24.0/prebuilts/clang/host/linux-x86/clang-r596125/include/c++/v1
SYSROOT=/home/jica/lineage-24.0/out/soong/ndk/sysroot
CRT=/home/jica/lineage-24.0/out/soong/.intermediates/bionic/libc/libc/android_arm64_armv8-2a-dotprod_shared/obj/shared_library/bionic/libc/arch-common/bionic
PROD=/home/jica/lineage-24.0/out/target/product/samurai

$CLANG --target=aarch64-linux-android35 \
  --sysroot="$SYSROOT" \
  -O2 -fPIC -shared -std=c++20 -nostdlib \
  -I"$CXX_INC" \
  -I/home/jica/lineage-24.0/hardware/libhardware/include \
  -I/home/jica/lineage-24.0/system/core/libcutils/include \
  -I/home/jica/lineage-24.0/system/media/camera/include \
  -I/home/jica/lineage-24.0/system/core/include \
  -I/home/jica/lineage-24.0/external/libjpeg-turbo \
  -I/home/jica/lineage-24.0/external/minigbm/cros_gralloc \
  "$CRT/crtbegin_so.o" \
  /home/jica/jikka-kernel-6x/camhal/camera_jikka_camss.cpp \
  "$CRT/crtend_so.o" \
  -L"$SYSROOT/usr/lib/aarch64-linux-android/35" \
  -L"$PROD/system/lib64" \
  -L"$PROD/vendor/lib64" \
  -lcamera_metadata -ljpeg -llog -lc++ -lc -lm -ldl \
  -Wl,-soname,camera.qcom.so \
  -o /home/jica/jikka-kernel-6x/camhal/camera.qcom.so

ls -lh /home/jica/jikka-kernel-6x/camhal/camera.qcom.so
