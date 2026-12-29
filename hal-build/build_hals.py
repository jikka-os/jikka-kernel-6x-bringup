#!/usr/bin/env python3
import concurrent.futures
import glob
import os
import subprocess
import sys

R = "/home/jica/lineage-24.0"
OUT = "/home/jica/jikka-kernel-6x/hal-build"
OBJ = os.path.join(OUT, "obj")
BIN = os.path.join(OUT, "out")
os.makedirs(OBJ, exist_ok=True)
os.makedirs(BIN, exist_ok=True)

CLANG_DIR = sorted(glob.glob(f"{R}/prebuilts/clang/host/linux-x86/clang-r*"))[-1]
CC = f"{CLANG_DIR}/bin/clang"
CXX = f"{CLANG_DIR}/bin/clang++"
LIBRT = sorted(glob.glob(f"{CLANG_DIR}/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a"))[-1]

INTER = f"{R}/out/soong/.intermediates"
VLIB = f"{R}/out/target/product/samurai/vendor/lib64"
SLIB = f"{R}/out/target/product/samurai/system/lib64"

def find_one(pattern):
    m = sorted(glob.glob(pattern, recursive=True))
    if not m:
        raise RuntimeError(f"Not found: {pattern}")
    return m[0]

CRT_BEGIN_SO = find_one(f"{INTER}/bionic/libc/crtbegin_so/*arm64*/**/crtbegin_so.o")
CRT_END_SO = find_one(f"{INTER}/bionic/libc/crtend_so/*arm64*/**/crtend_so.o")
CRT_BEGIN_DYN = find_one(f"{INTER}/bionic/libc/crtbegin_dynamic/*arm64*/**/crtbegin_dynamic.o")
CRT_END_DYN = find_one(f"{INTER}/bionic/libc/crtend_android/*arm64*/**/crtend_android.o")
LIBC_SO = find_one(f"{INTER}/bionic/libc/libc/*arm64*shared*/libc.so")
LIBM_SO = find_one(f"{INTER}/bionic/libm/libm/*arm64*shared*/libm.so")
LIBDL_SO = find_one(f"{INTER}/bionic/libdl/libdl/*arm64*shared*/libdl.so")

LIBARECT = find_one(f"{INTER}/frameworks/native/libs/arect/libarect/*arm64*static*/libarect.a")
LIBAIDLCOMMON = find_one(f"{INTER}/hardware/interfaces/common/support/libaidlcommonsupport/*arm64*static*/libaidlcommonsupport.a")
LIBMATH = find_one(f"{INTER}/frameworks/native/libs/math/libmath/*arm64*static*/libmath.a")

def so(name):
    for d in (VLIB, SLIB):
        p = os.path.join(d, f"{name}.so")
        if os.path.exists(p):
            return p
    raise RuntimeError(f"Missing .so: {name}")

COMMON_INC = [
    f"-isystem{R}/external/libcxx/include",
    f"-isystem{R}/external/libcxxabi/include",
    f"-isystem{R}/bionic/libc/include",
    f"-isystem{R}/bionic/libc/kernel/uapi",
    f"-isystem{R}/bionic/libc/kernel/uapi/asm-arm64",
    f"-isystem{R}/bionic/libc/kernel/android/uapi",
    f"-isystem{R}/bionic/libc/kernel/android/scsi",
    f"-I{R}/external/libdrm",
    f"-I{R}/external/libdrm/include/drm",
    f"-I{R}/hardware/libhardware/include",
    f"-I{R}/system/core/include",
    f"-I{R}/system/core/libcutils/include",
    f"-I{R}/system/core/libutils/include",
    f"-I{R}/system/core/libsync/include",
    f"-I{R}/system/logging/liblog/include",
    f"-I{R}/system/libbase/include",
    f"-I{R}/system/libhidl/base/include",
    f"-I{R}/system/libhidl/transport/include",
    f"-I{R}/system/libhwbinder/include",
    f"-I{R}/system/memory/libdmabufheap/include",
    f"-I{R}/frameworks/native/libs/arect/include",
    f"-I{R}/frameworks/native/libs/math/include",
    f"-I{R}/frameworks/native/libs/nativebase/include",
    f"-I{R}/frameworks/native/libs/nativewindow/include",
    f"-I{R}/frameworks/native/libs/ui/include",
    f"-I{R}/frameworks/native/libs/ui/include_types",
    f"-I{R}/frameworks/native/libs/ui/include_private",
    f"-I{R}/frameworks/native/libs/gralloc/types/include",
    f"-I{R}/frameworks/native/libs/binder/ndk/include_cpp",
    f"-I{R}/frameworks/native/libs/binder/ndk/include_ndk",
    f"-I{R}/frameworks/native/libs/binder/ndk/include_platform",
    f"-I{R}/hardware/interfaces/common/support/include",
    f"-I{INTER}/hardware/interfaces/graphics/allocator/4.0/android.hardware.graphics.allocator@4.0_genc++_headers/gen",
    f"-I{INTER}/hardware/interfaces/graphics/mapper/4.0/android.hardware.graphics.mapper@4.0_genc++_headers/gen",
    f"-I{INTER}/hardware/interfaces/graphics/common/1.2/android.hardware.graphics.common@1.2_genc++_headers/gen",
    f"-I{INTER}/hardware/interfaces/graphics/common/1.1/android.hardware.graphics.common@1.1_genc++_headers/gen",
    f"-I{INTER}/hardware/interfaces/graphics/common/1.0/android.hardware.graphics.common@1.0_genc++_headers/gen",
    f"-I{INTER}/system/libhidl/transport/base/1.0/android.hidl.base@1.0_genc++_headers/gen",
    f"-I{INTER}/system/libhidl/transport/manager/1.0/android.hidl.manager@1.0_genc++_headers/gen",
    f"-I{INTER}/system/libhidl/transport/manager/1.1/android.hidl.manager@1.1_genc++_headers/gen",
    f"-I{INTER}/system/libhidl/transport/manager/1.2/android.hidl.manager@1.2_genc++_headers/gen",
    f"-I{INTER}/hardware/interfaces/graphics/composer/aidl/android.hardware.graphics.composer3-V5-ndk-source/gen/include",
    f"-I{INTER}/hardware/interfaces/graphics/common/aidl/android.hardware.graphics.common-V7-ndk-source/gen/include",
    f"-I{INTER}/hardware/interfaces/common/aidl/android.hardware.common-V2-ndk-source/gen/include",
    f"-I{INTER}/hardware/interfaces/common/fmq/aidl/android.hardware.common.fmq-V1-ndk-source/gen/include",
    f"-I{INTER}/hardware/interfaces/drm/aidl/android.hardware.drm-V2-ndk-source/gen/include",
    f"-I{INTER}/hardware/interfaces/drm/common/aidl/android.hardware.drm.common-V1-ndk-source/gen/include",
    f"-I{R}/system/libfmq/include",
    f"-I{R}/system/libfmq/base",
    f"-I{R}/frameworks/native/headers/media_plugin",
    f"-I{R}/frameworks/native/include",
]

BASE_FLAGS = [
    "--target=aarch64-linux-android37",
    "-nostdlibinc",
    "-O2",
    "-fPIC",
    "-DANDROID",
    "-D__ANDROID_VENDOR__",
    "-DANDROID_API_LEVEL=37",
    "-D_FILE_OFFSET_BITS=64",
    "-D_GNU_SOURCE=1",
    "-Wno-unused-parameter",
    "-Wno-sign-compare",
    "-Wno-error",
]

def compile_one(src, obj_path, extra_flags):
    is_cpp = src.endswith((".cc", ".cpp"))
    compiler = CXX if is_cpp else CC
    cmd = [compiler] + BASE_FLAGS + (["-std=gnu++20", "-fno-exceptions", "-fno-rtti"] if is_cpp else ["-std=gnu11"]) + COMMON_INC + extra_flags + ["-c", src, "-o", obj_path]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"FAIL {src}:\n{r.stderr}")
    return obj_path

def compile_all(tag, root, srcs, extra_flags):
    os.makedirs(os.path.join(OBJ, tag), exist_ok=True)
    jobs = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        for s in srcs:
            full = os.path.join(root, s)
            o = os.path.join(OBJ, tag, s.replace("/", "_") + ".o")
            jobs.append(ex.submit(compile_one, full, o, extra_flags))
        return [j.result() for j in jobs]

def link_target(out_path, objs, libs, shared=True, soname=None):
    cmd = [
        CXX, "--target=aarch64-linux-android37", "-nostdlib",
        "-Wl,-z,noexecstack", "-Wl,--no-undefined",
    ]
    if shared:
        cmd += ["-shared", f"-Wl,-soname,{soname or os.path.basename(out_path)}", CRT_BEGIN_SO]
    else:
        cmd += ["-fPIE", "-pie", "-Wl,--dynamic-linker=/system/bin/linker64", CRT_BEGIN_DYN]
    cmd += objs + libs + [so("libc++"), LIBRT, LIBC_SO, LIBM_SO, LIBDL_SO]
    cmd += [CRT_END_SO if shared else CRT_END_DYN, "-o", out_path]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"LINK FAIL {out_path}:\n{r.stderr}")
    print(f"BUILT {out_path} ({os.path.getsize(out_path)} bytes)")

# 1. libminigbm_gralloc_msm.so
MG = f"{R}/external/minigbm"
mg_flags = [f"-I{MG}", f"-I{MG}/cros_gralloc", "-DDRV_MSM", "-DHAS_DMABUF_SYSTEM_HEAP", "-DQCOM_DISABLE_COMPRESSED_NV12"]
mg_core = [
    "amdgpu.c", "backend_mock.c", "dma_heap.c", "drv.c", "drv_array_helpers.c",
    "drv_helpers.c", "dumb_driver.c", "i915.c", "mediatek.c",
    "rockchip.c", "vc4.c", "virtgpu.c", "virtgpu_cross_domain.c", "virtgpu_virgl.c", "xe.c",
    "cros_gralloc/cros_gralloc_buffer.cc",
    "cros_gralloc/cros_gralloc_driver.cc",
    "cros_gralloc/cros_gralloc_helpers.cc",
]
mg_objs = compile_all("minigbm_msm", MG, mg_core, mg_flags) + [compile_one("/home/jica/jikka-kernel-6x/hal-build/msm_jikka.c", os.path.join(OBJ, "minigbm_msm", "msm_jikka.c.o"), mg_flags)]
mg_objs += compile_all("dmabufheap", f"{R}/system/memory/libdmabufheap", ["BufferAllocator.cpp"], [f"-I{R}/system/memory/libdmabufheap/include"])
mg_so = os.path.join(BIN, "libminigbm_gralloc_msm.so")
link_target(mg_so, mg_objs, [
    LIBARECT, so("libcutils"), so("libdrm"),
    so("libgralloctypes"), so("liblog"), so("libnativewindow"), so("libsync"), so("libbase"),
], shared=True)

# 2. android.hardware.graphics.allocator@4.0-service.minigbm_msm
alloc_srcs = [
    "cros_gralloc/gralloc4/CrosGralloc4Allocator.cc",
    "cros_gralloc/gralloc4/CrosGralloc4AllocatorService.cc",
    "cros_gralloc/gralloc4/CrosGralloc4Utils.cc",
]
alloc_objs = compile_all("minigbm_alloc4", MG, alloc_srcs, mg_flags)
alloc_bin = os.path.join(BIN, "android.hardware.graphics.allocator@4.0-service.minigbm_msm")
link_target(alloc_bin, alloc_objs, [
    mg_so, LIBARECT,
    so("android.hardware.graphics.allocator@4.0"),
    so("android.hardware.graphics.mapper@4.0"),
    so("libgralloctypes"), so("libhidlbase"), so("libbase"), so("libutils"),
    so("libcutils"), so("libdrm"), so("liblog"), so("libnativewindow"), so("libsync"),
], shared=False)

# 3. android.hardware.graphics.mapper@4.0-impl.minigbm_msm.so
map_srcs = [
    "cros_gralloc/gralloc4/CrosGralloc4Mapper.cc",
    "cros_gralloc/gralloc4/CrosGralloc4Utils.cc",
]
map_objs = compile_all("minigbm_map4", MG, map_srcs, mg_flags)
map_so = os.path.join(BIN, "android.hardware.graphics.mapper@4.0-impl.minigbm_msm.so")
link_target(map_so, map_objs, [
    mg_so, LIBARECT,
    so("android.hardware.graphics.mapper@4.0"),
    so("libgralloctypes"), so("libhidlbase"), so("libbase"), so("libutils"),
    so("libcutils"), so("libdrm"), so("liblog"), so("libnativewindow"), so("libsync"),
], shared=True)

# 3b. gralloc.minigbm_msm.so (gralloc0 perform() for Turnip DRM format modifier query!)
g0_objs = compile_all("minigbm_g0", MG, ["cros_gralloc/gralloc0/gralloc0.cc"], mg_flags)
g0_so = os.path.join(BIN, "gralloc.minigbm_msm.so")
link_target(g0_so, g0_objs, [
    mg_so,
    so("libcutils"), so("libdrm"), so("libhardware"), so("liblog"), so("libsync"),
], shared=True)

# 4. android.hardware.composer.hwc3-service.drm
HWC = f"{R}/external/drm_hwcomposer"
hwc_flags = [
    f"-I{HWC}",
    f"-I{HWC}/include",
    f"-I{R}/external/libdrm/android",
    "-std=gnu++17",
    "-DUSE_IMAPPER4_METADATA_API",
    '-DLOG_TAG="drmhwc"',
    "-include", "cmath",
    "-include", "vector",
]
hwc_srcs = [
    "bufferinfo/BufferInfoGetter.cpp",
    "bufferinfo/BufferInfoMapperMetadata.cpp",
    "bufferinfo/GrallocBufferCache.cpp",
    "bufferinfo/GrallocBufferHandle.cpp",
    "bufferinfo/legacy/BufferInfoLibdrm.cpp",
    "compositor/CompositionPlanner.cpp",
    "compositor/FlatteningController.cpp",
    "compositor/FlatteningEventAtomReporter.cpp",
    "compositor/GenericCompositionPlanner.cpp",
    "compositor/GenericLayerMapperCompositionPlanner.cpp",
    "compositor/HdcpController.cpp",
    "compositor/LayerToPlaneJoiningPlan.cpp",
    "compositor/mapper/CursorLayerMapper.cpp",
    "compositor/mapper/ForceClientCompositionLayerMapper.cpp",
    "compositor/mapper/LayerCachingMapper.cpp",
    "compositor/mapper/LeftoverLayerMapper.cpp",
    "compositor/mapper/UnderlayMapper.cpp",
    "drm/DrmAtomicStateManager.cpp",
    "drm/DrmColorOp.cpp",
    "drm/DrmConnector.cpp",
    "drm/DrmCrtc.cpp",
    "drm/DrmDevice.cpp",
    "drm/DrmDisplayPipeline.cpp",
    "drm/DrmEncoder.cpp",
    "drm/DrmFbImporter.cpp",
    "drm/DrmHwc.cpp",
    "drm/DrmMode.cpp",
    "drm/DrmPlane.cpp",
    "drm/DrmProperty.cpp",
    "drm/ResourceManager.cpp",
    "drm/UEventListener.cpp",
    "drm/VSyncWorker.cpp",
    "backend/BackendManager.cpp",
    "backend/ClientBackend.cpp",
    "backend/GenericBackend.cpp",
    "hwc/HwcBufferCache.cpp",
    "hwc/HwcDisplay.cpp",
    "hwc/HwcDisplayConfigs.cpp",
    "hwc/HwcLayer.cpp",
    "stats/Stats.cpp",
    "stats/StatsPoller.cpp",
    "stats/CompositionStatsAtomReporter.cpp",
    "stats/CountActiveDisplaysReporter.cpp",
    "stats/DisplayConfigurationResultReporter.cpp",
    "stats/DisplayHotplugConnectModeDetectedAtomReporter.cpp",
    "stats/DisplayRefreshRatesChangedAtomReporter.cpp",
    "utils/BacklightController.cpp",
    "utils/ColorUtil.cpp",
    "utils/SysfsBacklightController.cpp",
    "utils/fd.cpp",
    "utils/properties.cpp",
    "hwc3/Composer.cpp",
    "hwc3/ComposerClient.cpp",
    "hwc3/DrmHwcThree.cpp",
    "hwc3/service.cpp",
]
hwc_objs = compile_all("drm_hwc3", HWC, hwc_srcs, hwc_flags)
hwc_bin = os.path.join(BIN, "android.hardware.composer.hwc3-service.drm")
link_target(hwc_bin, hwc_objs, [
    LIBAIDLCOMMON, LIBMATH,
    so("android.hardware.graphics.composer3-V5-ndk"),
    so("android.hardware.graphics.common-V7-ndk"),
    so("android.hardware.graphics.mapper@4.0"),
    so("libgralloctypes"),
    so("libbinder_ndk"), so("libbase"), so("libcutils"), so("libdrm"),
    so("libhardware"), so("libhidlbase"), so("liblog"), so("libsync"),
    so("libui"), so("libutils"),
], shared=False)

print("ALL 4 MAINLINE ANDROID 17 GRAPHICS HALS BUILT SUCCESSFULLY!")
