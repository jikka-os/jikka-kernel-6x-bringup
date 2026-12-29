# JikkaOS Mainline Linux 6.17 Bringup — Realme X2 Pro (`RMX1931` / `samurai`)

Companion HALs, ramdisk setup, and bringup tooling for [jikka-os/android_kernel_realme_sm8150_mainline](https://github.com/jikka-os/android_kernel_realme_sm8150_mainline) running Android 17 (LineageOS 24.0 / JikkaOS) on mainline Linux 6.17 (`boot-120`).

## Contents
- `camhal/` — Custom Android Camera HAL3 (`camera_jikka_camss.cpp`, `build.sh`, `ApertureAuxOverlay.apk`) for Qualcomm SM8150 `qcom-camss` + V4L2/Media-Controller supporting all 4 main lenses (`1x` `s5kgw1` 3-trio C-PHY, `0.5x` `imx319`, `2x` `s5k3m5sx`, Front `imx471`), `RAW16` ZSL for LMC8.4, and `ANDROID_JPEG_ORIENTATION` pixel rotation.
- `hal-build/` — Mainline Android 17 graphics HAL build script (`build_hals.py`) and patched `minigbm` backend (`msm_jikka.c` with `DRM_FORMAT_R16` / `HAL_PIXEL_FORMAT_RAW16` support).
- `watchdog/` — Ramdisk early-init & overlayfs staging script (`jikka_setup.sh`) and USB watchdog daemon (`watchdog.c`).
- `qsee-bridge/` — QSEECOM/ION userspace & kernel bridge sources.
- `tools/` — Turnip Vulkan smoke test (`vk_smoke.c`) and Bluetooth HAL helpers (`bt-hal/`).

## Verified Daily-Driver Features (`boot-120`)
- `SELinux: Enforcing`, `0` UFS errors, `s2idle` suspend/resume + USB wakeup stability
- All 4 main cameras in LineageOS Aperture (`.5` | `1x` | `2` + Front, Gallery preview, upright JPEG orientation) + LMC8.4 `RAW16` live viewfinder
- Goodix optical UDFPS enrollment & unlock (`233 ms`), HBM & brightness restoration
- Jio 4G LTE data (`IPA_MTU=2000`) + VoLTE RX/TX calls, Wi-Fi, Bluetooth (`WCN3990`), Stereo speakers + DMIC + Dolby Atmos, Haptics (`aw8697`), 27 SLPI sensors, Widevine L1 DRM, Chrome/WebView
