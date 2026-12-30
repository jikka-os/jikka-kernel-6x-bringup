#!/dev/busybox sh
BB=/dev/busybox
exec >/dev/jikka_setup.log 2>&1
set -x

# === PHASE 1 (<15ms, right as second_stage starts, AFTER selinux_setup finished!) ===
$BB mkdir -p /dev/jikka /dev/ovl/upper /dev/ovl/work

# Mount non-destructive RAM overlayfs over /vendor (ZERO writes to /vendor partition!)
if ! $BB grep -q " /vendor overlay " /proc/mounts; then
  $BB mount -t overlay overlay -o lowerdir=/vendor,upperdir=/dev/ovl/upper,workdir=/dev/ovl/work /vendor
fi

# Instantly remove conflicting 4.14 binaries in RAM overlayfs (<1ms, zero init race!)
$BB rm -f /vendor/bin/cnss-daemon /vendor/bin/qrtr-ns /vendor/bin/msm_irqbalance \
          /vendor/bin/time_daemon /vendor/bin/pm-service /vendor/bin/pm-proxy \
          /vendor/bin/sscrpcd /vendor/bin/dpmd /vendor/bin/sensors.qti.orig \
          /vendor/lib/libacdbloader.so /vendor/lib64/libacdbloader.so 2>/dev/null || true

# Write jikka-mainline.rc FIRST so init ALWAYS sees sys.use_memfd & vendor.minigbm.debug!
$BB cat > /vendor/etc/init/jikka-mainline.rc <<'RCEOF'
on early-init
    setprop sys.use_memfd false
    setprop persist.graphics.egl angle
    setprop debug.angle.backend vulkan
    setprop debug.hwui.renderer skiagl
    setprop debug.renderengine.backend skiavkthreaded
    setprop vendor.hwc.drm.device /dev/dri/card0
    setprop vendor.camera.aux.packagelist org.codeaurora.snapcam,org.lineageos.aperture,com.android.camera,com.android.camera2
    setprop persist.vendor.camera.expose.aux 1

on init
    setprop sys.use_memfd false
    setprop debug.renderengine.backend skiavkthreaded
    chmod 0666 /dev/ashmem
    chmod 0666 /dev/qseecom
    chmod 0666 /dev/dma_heap/system
    chmod 0666 /dev/sg1
    chmod 0666 /dev/dri/card0
    chmod 0666 /dev/dri/renderD128
    chmod 0666 /dev/uio0
    chmod 0666 /dev/uio1
    chmod 0666 /dev/wlan
    chmod 0666 /sys/kernel/boot_slpi/boot
    chmod 0666 /sys/kernel/boot_slpi/ssr
    chmod 0666 /sys/class/leds/vibrator/activate
    chmod 0666 /sys/class/leds/vibrator/brightness
    chmod 0666 /sys/class/leds/vibrator/duration
    chmod 0666 /sys/class/leds/vibrator/gain
    chmod 0666 /sys/class/leds/vibrator/vmax
    chmod 0666 /sys/class/leds/vibrator/seq
    chmod 0666 /sys/class/leds/vibrator/loop
    chmod 0666 /sys/class/leds/vibrator/state
    chmod 0666 /sys/class/leds/vibrator/index
    chmod 0666 /sys/class/leds/vibrator/ignore_store

on post-fs-data
    setprop sys.use_memfd false
    setprop persist.graphics.egl angle
    setprop debug.angle.backend vulkan
    setprop debug.hwui.renderer skiagl
    setprop debug.renderengine.backend skiavkthreaded
    start jikka-slpi-init

service jikka-slpi-init /dev/busybox sh /vendor/bin/hw/jikka-slpi-init.sh
    class early_hal
    user root
    group root
    oneshot
    disabled

service vendor.sensors /dev/busybox sh -c "while [ ! -c /dev/fastrpc-sdsp ]; do /dev/busybox sleep 0.5; done; exec /vendor/bin/hexagonrpcd -f /dev/fastrpc-sdsp -d sdsp -R /vendor/dsp -s"
    class early_hal
    user root
    group system wakelock
    capabilities BLOCK_SUSPEND
    shutdown critical

service vendor.bluetooth-default /vendor/bin/hw/android.hardware.bluetooth-service.default
    class hal
    user root
    group bluetooth net_bt net_bt_admin
    capabilities BLOCK_SUSPEND NET_ADMIN

service jikka-boot-bl /dev/busybox sh -c "/dev/busybox sleep 0.5; echo 650 > /sys/class/backlight/panel0-backlight/brightness 2>/dev/null || true"
    class late_start
    user root
    group root
    oneshot
    disabled

on property:init.svc.bootanim=running
    start jikka-boot-bl

service jikka-radio-init /dev/busybox sh /vendor/bin/hw/jikka-radio-init.sh
    class late_start
    user root
    group root
    oneshot
    disabled

service jikka-audio-init /dev/busybox sh /vendor/bin/hw/jikka-audio-init.sh
    class late_start
    user root
    group root
    oneshot
    disabled

on property:sys.boot_completed=1
    stop dpmd
    stop time_daemon
    stop vendor.per_mgr
    stop vendor.per_proxy
    stop vendor.dataqti
    stop vendor.adsprpcd
    stop vendor.adsprpcd_audiopd
    start jikka-radio-init
RCEOF
$BB chmod 644 /vendor/etc/init/jikka-mainline.rc

# Silence legacy QTI/Oplus services that depend on downstream 4.14 kernel drivers
# or crash-loop / spam logcat on mainline 6.17
$BB rm -f /vendor/etc/init/vendor.lineage.livedisplay-service.oplus.rc \
          /vendor/etc/init/vendor.display.color@1.0-service.rc \
          /vendor/etc/init/vendor.qti.media.c2@1.0-service.rc \
          /vendor/etc/init/android.hardware.bluetooth@1.0-service-qti.rc \
          /vendor/etc/init/imsrcsd.rc

# Disable Goodix HVX CDSP offload so authImage uses pure CPU/TZ matching (avoids SM8150 XPU 05c6:900e crashdump)
$BB rm -f /vendor/lib64/libhvx_proxy_stub.so /odm/lib64/libhvx_proxy_stub.so 2>/dev/null || true

# Mainline Linux 6.17 runs in-kernel QRTR NS and ath10k_snoc handles WLFW QMI directly;
# disable conflicting or legacy 4.14 daemons (qrtr-ns, cnss-daemon, msm_irqbalance, time_daemon, per_mgr)
if [ -f /vendor/etc/init/vendor.sensors.sscrpcd.rc ]; then
  $BB sed -i '/^service vendor\.sensors /a \    disabled' /vendor/etc/init/vendor.sensors.sscrpcd.rc
fi
if [ -f /vendor/etc/init/hw/init.qcom.rc ]; then
  $BB sed -i '/^service vendor\.qrtr-ns /a \    disabled' /vendor/etc/init/hw/init.qcom.rc
  $BB sed -i '/^service cnss-daemon /a \    disabled' /vendor/etc/init/hw/init.qcom.rc
  $BB sed -i '/^service vendor\.msm_irqbalance /a \    disabled' /vendor/etc/init/hw/init.qcom.rc
  $BB sed -i '/^service time_daemon /a \    disabled' /vendor/etc/init/hw/init.qcom.rc
  $BB sed -i '/^service vendor\.per_mgr /a \    disabled' /vendor/etc/init/hw/init.qcom.rc
  $BB sed -i '/^service vendor\.per_proxy /a \    disabled' /vendor/etc/init/hw/init.qcom.rc
  $BB sed -i 's/clkgate_enable 1/clkgate_enable 0/g; s/clkscale_enable 1/clkscale_enable 0/g; s/auto_hibern8 5000/auto_hibern8 0/g' /vendor/etc/init/hw/init.qcom.rc
fi
if [ -f /vendor/etc/init/hw/init.target.power.rc ]; then
  $BB sed -i 's/clkgate_enable 1/clkgate_enable 0/g; s/clkscale_enable 1/clkscale_enable 0/g; s/auto_hibern8 5000/auto_hibern8 0/g' /vendor/etc/init/hw/init.target.power.rc
fi
if [ -f /vendor/etc/powerhint.json ]; then
  $BB sed -i 's|/sys/class/devfreq/soc:qcom,gpubw/min_freq|/dev/null|g; s|/sys/devices/platform/soc/1d84000.ufshc/clkgate_enable|/dev/null_ufs_disabled|g' /vendor/etc/powerhint.json
  $BB chmod 644 /vendor/etc/powerhint.json
fi

# Replace QTI display init .rc services with DRM-gated mainline drm_hwcomposer + minigbm_msm
$BB cat > /vendor/bin/hw/jikka-wait-drm.sh <<'WEOF'
#!/dev/busybox sh
while [ ! -c /dev/dri/card0 ] || [ ! -c /dev/dri/renderD128 ]; do
    /dev/busybox sleep 1
done
/dev/busybox chmod 0666 /dev/dri/card0 /dev/dri/renderD128
exec "$@"
WEOF
$BB chmod 755 /vendor/bin/hw/jikka-wait-drm.sh

$BB cat > /vendor/etc/init/android.hardware.graphics.composer@2.4-service.rc <<'RCEOF'
service vendor.hwcomposer-2-4 /dev/busybox sh /vendor/bin/hw/jikka-wait-drm.sh /vendor/bin/hw/android.hardware.graphics.composer@2.4-service
    class hal animation
    user root
    group graphics drmrpc
    seclabel u:r:hal_graphics_composer_default:s0
    capabilities SYS_NICE
RCEOF

$BB cat > /vendor/etc/init/vendor.qti.hardware.display.allocator-service.rc <<'RCEOF'
service vendor.qti.hardware.display.allocator /dev/busybox sh /vendor/bin/hw/jikka-wait-drm.sh /vendor/bin/hw/vendor.qti.hardware.display.allocator-service
    class hal animation
    user root
    group graphics drmrpc
    seclabel u:r:hal_graphics_allocator_default:s0
    capabilities SYS_NICE
RCEOF

$BB cat > /vendor/bin/hw/jikka-wait-slpi.sh <<'SEOF'
#!/dev/busybox sh
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    [ -c /dev/fastrpc-sdsp ] && break
    /dev/busybox sleep 1
done
/dev/busybox sleep 2
exec "$@"
SEOF
$BB chmod 755 /vendor/bin/hw/jikka-wait-slpi.sh

$BB cat > /vendor/etc/init/android.hardware.sensors@2.1-service.samurai.rc <<'RCEOF'
service vendor.sensors-hal-2-1-samurai /dev/busybox sh /vendor/bin/hw/jikka-wait-slpi.sh /vendor/bin/hw/android.hardware.sensors@2.1-service.samurai
    class hal
    user system
    group system wakelock context_hub input
    writepid /dev/cpuset/system-background/tasks
    capabilities BLOCK_SUSPEND
    rlimit rtprio 10 10
RCEOF
$BB chmod 644 /vendor/etc/init/android.hardware.sensors@2.1-service.samurai.rc

$BB cat > /vendor/bin/hw/jikka-slpi-init.sh <<'SLPIEOF'
#!/dev/busybox sh
BB=/dev/busybox
exec >/dev/jikka_slpi_init.log 2>&1
set -x
for i in 1 2 3 4 5 6 7 8 9 10; do
  [ -f /vendor/firmware_mnt/image/slpi.mdt ] && break
  $BB sleep 1
done
for f in /vendor/firmware_mnt/image/*; do
  b=$($BB basename "$f")
  [ -e "/vendor/firmware/$b" ] || $BB ln -sf "$f" "/vendor/firmware/$b"
done
for m in qcom_glink_smem.ko qcom_common.ko qcom_pil_info.ko qcom_q6v5.ko qcom_q6v5_pas.ko fastrpc.ko; do
  [ -f "/dev/jikka/modules/$m" ] && $BB insmod "/dev/jikka/modules/$m" || true
done
$BB sleep 1
for target in slpi cdsp; do
  for r in /sys/class/remoteproc/remoteproc*; do
    if [ "$(cat $r/name 2>/dev/null)" = "$target" ]; then
      echo enabled > "$r/recovery" 2>/dev/null || true
      if [ "$(cat $r/state 2>/dev/null)" = "offline" ]; then
        echo start > "$r/state" || true
        $BB sleep 1
      fi
    fi
  done
done
for i in 1 2 3 4 5 6; do
  [ -c /dev/fastrpc-sdsp ] && [ -c /dev/cdsprpc-smd ] && break
  $BB sleep 1
done
$BB chmod 0666 /dev/fastrpc-* /dev/*rpc-smd 2>/dev/null || true
$BB chown system:system /dev/cdsprpc-smd /dev/adsprpc-smd /dev/sdsprpc-smd 2>/dev/null || true
/system/bin/chcon u:object_r:vendor_xdsp_device:s0 /dev/cdsprpc-smd 2>/dev/null || true
/system/bin/chcon u:object_r:vendor_qdsp_device:s0 /dev/adsprpc-smd 2>/dev/null || true
/system/bin/chcon u:object_r:vendor_dsp_device:s0 /dev/sdsprpc-smd 2>/dev/null || true
echo "jikka-slpi-init: DONE" > /dev/kmsg
SLPIEOF
$BB chmod 755 /vendor/bin/hw/jikka-slpi-init.sh

$BB rm -f /vendor/etc/init/vendor.sensors.sscrpcd.rc 2>/dev/null || true
$BB rm -f /vendor/etc/init/vppservice.rc 2>/dev/null || true

$BB rm -f /vendor/etc/init/android.hardware.bluetooth-service.default.rc 2>/dev/null || true

$BB cat > /vendor/bin/hw/jikka-radio-init.sh <<'REOF'
#!/dev/busybox sh
BB=/dev/busybox
exec >/dev/jikka_radio_init.log 2>&1
set -x

# Wait for firmware_mnt and rmt_storage/tftp_server/pd-mapper
for i in 1 2 3 4 5 6 7 8 9 10; do
  [ -f /vendor/firmware_mnt/image/modem.mdt ] && break
  $BB sleep 1
done

for f in /vendor/firmware_mnt/image/*; do
  b=$($BB basename "$f")
  [ -e "/vendor/firmware/$b" ] || $BB ln -sf "$f" "/vendor/firmware/$b"
done
for b in crbtfw21.tlv crnv21.bin apbtfw11.tlv apnv11.bin; do
  [ -f "/vendor/bt_firmware/image/$b" ] && $BB ln -sf "/vendor/bt_firmware/image/$b" "/vendor/firmware/qca/$b" || true
done
[ -f "/vendor/bt_firmware/image/crbtfw21.tlv" ] && $BB ln -sf "/vendor/bt_firmware/image/crbtfw21.tlv" "/vendor/firmware/qca/crbtfw01.tlv" || true
[ -f "/vendor/bt_firmware/image/crnv21.bin" ] && $BB ln -sf "/vendor/bt_firmware/image/crnv21.bin" "/vendor/firmware/qca/crnv01.bin" || true

for m in qcom_glink_smem.ko qcom_common.ko qcom_pil_info.ko qcom_q6v5.ko qcom_q6v5_pas.ko fastrpc.ko rmnet.ko ipa.ko ath10k_snoc.ko pwrseq-core.ko pwrseq-qcom-wcn.ko btbcm.ko btqca.ko hci_uart.ko; do
  [ -f "/dev/jikka/modules/$m" ] && $BB insmod "/dev/jikka/modules/$m" || true
done
# Prevent SM8150 IPA runtime autosuspend deadlock in __gsi_channel_stop (freezes mobile data)
echo on > /sys/bus/platform/devices/1e40000.ipa/power/control 2>/dev/null || true

$BB sleep 2
$BB chmod 0666 /dev/fastrpc-* /dev/*rpc-smd /dev/wlan /sys/kernel/boot_slpi/* /sys/kernel/oppo_display/* 2>/dev/null || true
$BB chmod 0755 /sys/class/leds /sys/devices/platform/soc/8c0000.geniqup/89c000.i2c/i2c-1/1-005a /sys/devices/platform/soc/8c0000.geniqup/89c000.i2c/i2c-1/1-005a/leds/vibrator 2>/dev/null || true
for vf in activate brightness duration f0 gain ignore_store index loop seq state trigger vmax; do
  [ -f "/sys/class/leds/vibrator/$vf" ] && $BB chmod 0666 "/sys/class/leds/vibrator/$vf" 2>/dev/null || true
done
/system/bin/chcon -R u:object_r:sysfs_vibrator:s0 /sys/devices/platform/soc/8c0000.geniqup/89c000.i2c/i2c-1/1-005a/leds/vibrator 2>/dev/null || true
/system/bin/chcon u:object_r:sysfs_vibrator:s0 /sys/class/leds/vibrator 2>/dev/null || true

# Wait up to 10s for rpmhpd state_synced=1 before booting modem
for i in 1 2 3 4 5 6 7 8 9 10; do
  [ "$(cat /sys/bus/platform/devices/18200000.rsc:power-controller/state_synced 2>/dev/null)" = "1" ] && break
  $BB sleep 1
done

# Start modem, adsp, slpi, and cdsp remoteprocs (spaced by 1s to avoid power rail spikes)
# Keep modem recovery=disabled: SM8150 qcom_scm_pas_shutdown(4) hangs forever in TrustZone EL3
# holding qcom_scm_lock, which deadlocks UFS FBE (blk_crypto_get_keyslot) and hangs the OS.
for target in modem adsp slpi cdsp; do
  for r in /sys/class/remoteproc/remoteproc*; do
    if [ "$(cat $r/name 2>/dev/null)" = "$target" ]; then
      if [ "$target" != "modem" ]; then
        echo enabled > "$r/recovery" 2>/dev/null || true
      fi
      if [ "$(cat $r/state 2>/dev/null)" = "offline" ]; then
        echo start > "$r/state" || true
        $BB sleep 1
      fi
    fi
  done
done

# Wait up to 6s for /dev/fastrpc-sdsp and /dev/cdsprpc-smd after slpi/cdsp boot and grant permissions
for i in 1 2 3 4 5 6; do
  [ -c /dev/fastrpc-sdsp ] && [ -c /dev/cdsprpc-smd ] && break
  $BB sleep 1
done
$BB chmod 0666 /dev/fastrpc-* /dev/*rpc-smd 2>/dev/null || true
$BB chown system:system /dev/cdsprpc-smd /dev/adsprpc-smd /dev/sdsprpc-smd 2>/dev/null || true
/system/bin/chcon u:object_r:vendor_xdsp_device:s0 /dev/cdsprpc-smd 2>/dev/null || true
/system/bin/chcon u:object_r:vendor_qdsp_device:s0 /dev/adsprpc-smd 2>/dev/null || true
/system/bin/chcon u:object_r:vendor_dsp_device:s0 /dev/sdsprpc-smd 2>/dev/null || true
# CDSP is booted early in jikka-slpi-init before late_start, so fps_hal & vendor.fps_hal.samurai
# initialize cleanly on first start without racing system_server for IBiometricsFingerprint@2.3.

# Wait up to 8s for rmnet_ipa0 to appear after modem boots, then restart netmgrd so rmnet_data0..10 come up hands-free
for i in 1 2 3 4 5 6 7 8; do
  [ -d /sys/class/net/rmnet_ipa0 ] && break
  $BB sleep 1
done
if [ -d /sys/class/net/rmnet_ipa0 ]; then
  ip link set rmnet_ipa0 up 2>/dev/null || true
  setprop ctl.restart vendor.netmgrd || true
fi

# Restart vendor.power so it picks up cleaned powerhint.json, and restart audio HAL if soundcard came up
setprop ctl.restart vendor.power || true
if [ -c /dev/snd/controlC0 ]; then
  setprop ctl.restart vendor.audio-hal || true
  setprop ctl.restart audioserver || true
fi

# Restart vendor.sensors.qti only if needed (never restart sensors-hal-2-1-samurai after system_server connects!)
start vendor.sensors || true
$BB sleep 2
setprop ctl.restart vendor.sensors.qti || true

# Keep USB NCM debug link up after netd starts
ip addr replace 172.16.42.1/24 dev usb0 2>/dev/null || true
ip link set usb0 up 2>/dev/null || true
ip rule add to 172.16.42.0/24 lookup main pref 1 2>/dev/null || true
ip rule add from 172.16.42.0/24 lookup main pref 1 2>/dev/null || true
iptables -I INPUT -i usb0 -j ACCEPT 2>/dev/null || true
iptables -I OUTPUT -o usb0 -j ACCEPT 2>/dev/null || true

start jikka-audio-init || true
echo "jikka-radio-init: DONE" > /dev/kmsg
REOF
$BB cat > /vendor/bin/hw/jikka-audio-init.sh <<'AEOF'
#!/dev/busybox sh
BB=/dev/busybox
exec >/dev/jikka_audio_init.log 2>&1
set -x
# Wait up to 10s for adsp remoteproc to be running before loading slimbus/audio modules
for i in 1 2 3 4 5 6 7 8 9 10; do
  adsp_up=0
  for r in /sys/class/remoteproc/remoteproc*; do
    if [ "$(cat $r/name 2>/dev/null)" = "adsp" ] && [ "$(cat $r/state 2>/dev/null)" = "running" ]; then
      adsp_up=1
      break
    fi
  done
  [ "$adsp_up" = "1" ] && break
  $BB sleep 1
done
$BB sleep 2
for m in snd-timer.ko snd-pcm.ko snd-compress.ko snd-soc-core.ko regmap-slimbus.ko slim-qcom-ngd-ctrl.ko wcd934x.ko gpio-wcd934x.ko snd-soc-wcd-mbhc.ko snd-soc-wcd-classh.ko snd-soc-wcd934x.ko snd-soc-max98927.ko snd-q6dsp-common.ko q6core.ko q6afe.ko q6afe-clocks.ko q6afe-dai.ko q6adm.ko q6asm.ko q6routing.ko q6asm-dai.ko q6voice-common.ko q6mvm.ko q6cvp.ko q6cvs.ko q6voice.ko q6voice-dai.ko soundwire-bus.ko snd-soc-qcom-sdw.ko snd-soc-qcom-common.ko snd-soc-rl6231.ko snd-soc-rt5663.ko snd-soc-sdm845.ko; do
  [ -f "/dev/jikka/modules/$m" ] && $BB insmod "/dev/jikka/modules/$m" || true
done
for i in 1 2 3 4 5 6 7 8 9 10; do
  [ -c /dev/snd/controlC0 ] && break
  $BB sleep 1
done
if [ -c /dev/snd/controlC0 ]; then
  setprop ctl.restart vendor.audio-hal || true
  setprop ctl.restart audioserver || true
fi
# Restart full IMS/RIL stack after netmgrd & modem have settled (before switching to Enforcing)
# so Jio 4G data + VoLTE IMS register automatically on cold boot
setprop ctl.restart vendor.imsqmidaemon || true
$BB sleep 1
setprop ctl.restart vendor.imsdatadaemon || true
$BB sleep 1
setprop ctl.restart vendor.ims_rtp_daemon || true
$BB sleep 1
setprop ctl.restart vendor.qcrild || true
$BB sleep 2
$BB kill -9 $(pidof org.codeaurora.ims 2>/dev/null) 2>/dev/null || true
# Re-apply UFS PM settings after Android post-boot scripts run (before switching to Enforcing)
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/rpm_lvl 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/auto_hibern8 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/clkgate_enable 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/clkscale_enable 2>/dev/null || true
echo on > /sys/bus/platform/devices/1e40000.ipa/power/control 2>/dev/null || true
# JikkaOS Performance + Efficiency Tuning (safe runtime tunables — never hot-swap live UFS scheduler)
echo 1 > /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || true
echo 2000 > /sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us 2>/dev/null || true
echo 0 > /sys/devices/system/cpu/cpufreq/policy4/schedutil/rate_limit_us 2>/dev/null || true
echo 0 > /sys/devices/system/cpu/cpufreq/policy7/schedutil/rate_limit_us 2>/dev/null || true
for q in /sys/block/sd*/queue; do
  [ -d "$q" ] || continue
  echo 128 > "$q/read_ahead_kb" 2>/dev/null || true
  echo 0 > "$q/iostats" 2>/dev/null || true
done
echo 0 > /proc/sys/vm/page-cluster 2>/dev/null || true
echo 60 > /proc/sys/vm/vfs_cache_pressure 2>/dev/null || true
echo 5 > /proc/sys/vm/dirty_background_ratio 2>/dev/null || true
echo 15 > /proc/sys/vm/dirty_ratio 2>/dev/null || true
echo bbr > /proc/sys/net/ipv4/tcp_congestion_control 2>/dev/null || true
# Faster GPU devfreq response (10ms < 11.1ms 90Hz frame) + Energy-Aware uclamp isolation
echo 10 > /sys/class/devfreq/2c00000.gpu/polling_interval 2>/dev/null || true
echo 35 > /dev/cpuctl/top-app/cpu.uclamp.min 2>/dev/null || true
echo 25 > /dev/cpuctl/background/cpu.uclamp.max 2>/dev/null || true
echo 35 > /dev/cpuctl/system-background/cpu.uclamp.max 2>/dev/null || true
# Restore unlocked 675 MHz GPU max_freq after init.qcom.power.rc balanced default
echo 675000000 > /sys/class/kgsl/kgsl-3d0/max_gpuclk 2>/dev/null || true
# Stop legacy vppservice if started by another vendor rc
setprop ctl.stop vendor.vppservice 2>/dev/null || true
$BB killall -9 vppservice 2>/dev/null || true
# RealmeParts FPS overlay, GPU clock, OTG switch, and VOOC status permissions + SELinux labels
$BB chmod 0444 /sys/devices/platform/soc/ae00000.qcom,mdss_mdp/drm/card0/sde-crtc-0/measured_fps 2>/dev/null || true
/system/bin/chcon u:object_r:sysfs_fps:s0 /sys/devices/platform/soc/ae00000.qcom,mdss_mdp/drm/card0/sde-crtc-0/measured_fps 2>/dev/null || true
$BB chown system:system /sys/class/kgsl/kgsl-3d0/max_gpuclk /sys/class/kgsl/kgsl-3d0/throttling 2>/dev/null || true
$BB chmod 0664 /sys/class/kgsl/kgsl-3d0/max_gpuclk /sys/class/kgsl/kgsl-3d0/throttling 2>/dev/null || true
$BB chown system:system /sys/class/power_supply/usb/otg_switch 2>/dev/null || true
$BB chmod 0666 /sys/class/power_supply/usb/otg_switch 2>/dev/null || true
/system/bin/chcon u:object_r:sysfs_usb_supply:s0 /sys/class/power_supply/usb/otg_switch 2>/dev/null || true
$BB chmod 0444 /sys/class/power_supply/battery/voocchg_ing 2>/dev/null || true
$BB chown system:system /sys/class/power_supply/battery/cool_down /sys/class/power_supply/battery/mmi_charging_enable 2>/dev/null || true
$BB chmod 0666 /sys/class/power_supply/battery/cool_down /sys/class/power_supply/battery/mmi_charging_enable 2>/dev/null || true
# Load patched SELinux policy in a single write() and switch to Enforcing
/system/bin/chcon u:object_r:gpu_device:s0 /dev/dri/renderD128 2>/dev/null || true
if [ -f /dev/jikka/hals/jikka_precompiled_sepolicy ]; then
  $BB dd if=/dev/jikka/hals/jikka_precompiled_sepolicy of=/sys/fs/selinux/load bs=4M 2>/dev/null || true
  for mp in /system/product/bin/magiskpolicy /debug_ramdisk/magiskpolicy /sbin/magiskpolicy; do
    if [ -x "$mp" ]; then
      "$mp" --live --magisk 2>/dev/null || true
      for r in /data/adb/modules/*/sepolicy.rule; do
        [ -f "$r" ] && "$mp" --live --apply "$r" 2>/dev/null || true
      done
      break
    fi
  done
  echo 1 > /sys/fs/selinux/enforce 2>/dev/null || true
fi
echo "jikka-audio-init: DONE" > /dev/kmsg
AEOF
$BB chmod 755 /vendor/bin/hw/jikka-audio-init.sh
$BB chmod 755 /vendor/bin/hw/jikka-radio-init.sh
$BB chmod 644 /vendor/etc/init/android.hardware.graphics.composer@2.4-service.rc \
              /vendor/etc/init/vendor.qti.hardware.display.allocator-service.rc \
              /vendor/etc/init/jikka-mainline.rc

# === PHASE 2: Unpack stage-22.tar, install VINTF + libion.so + /dev/qseecom BEFORE servicemanager & qseecomd start! ===
i=0; while [ ! -f /dev/jikka_stage.tar ] && [ $i -lt 1000 ]; do $BB usleep 10000; i=$((i+1)); done
$BB tar -xf /dev/jikka_stage.tar -C /dev/jikka/
$BB rm -f /dev/jikka_stage.tar

$BB rm -f /vendor/etc/vintf/manifest/android.hardware.graphics.composer-qti-display.xml \
          /vendor/etc/vintf/manifest/vendor.qti.hardware.display.allocator-service.xml \
          /vendor/etc/vintf/manifest/android.hardware.graphics.mapper-impl-qti-display.xml \
          /vendor/etc/vintf/manifest/vendor.lineage.livedisplay-service.oplus-*.xml
$BB cp /dev/jikka/hals/hwc3-drm.xml /vendor/etc/vintf/manifest/hwc3-drm.xml
$BB cp /dev/jikka/hals/android.hardware.graphics.allocator@4.0.xml /vendor/etc/vintf/manifest/android.hardware.graphics.allocator@4.0.xml
$BB cp /dev/jikka/hals/android.hardware.graphics.mapper@4.0.xml /vendor/etc/vintf/manifest/android.hardware.graphics.mapper@4.0.xml
$BB cat > /vendor/etc/vintf/manifest/bluetooth-service-default.xml <<'VEOF'
<manifest version="1.0" type="device">
    <hal format="aidl">
        <name>android.hardware.bluetooth</name>
        <fqname>IBluetoothHci/default</fqname>
    </hal>
</manifest>
VEOF
# Strip legacy HIDL android.hardware.bluetooth@1.0, disabled media.c2, and broken imsrcsd/uceservice from vendor manifest
if [ -f /vendor/etc/vintf/manifest.xml ]; then
  $BB awk '/<hal format="hidl">/{buf=$0; in_hal=1; next} in_hal{buf=buf"\n"$0; if(/<\/hal>/){if(buf !~ /<name>(android\.hardware\.(bluetooth|media\.c2)|com\.qualcomm\.qti\.uceservice)<\/name>/) print buf; in_hal=0; buf=""} next} {print}' /vendor/etc/vintf/manifest.xml > /dev/jikka/manifest.xml.tmp && $BB mv /dev/jikka/manifest.xml.tmp /vendor/etc/vintf/manifest.xml
fi
$BB chmod 644 /vendor/etc/vintf/manifest.xml /vendor/etc/vintf/manifest/*.xml

$BB cp /dev/jikka/hals/libion.so /vendor/lib64/libion.so
$BB chmod 644 /vendor/lib64/libion.so
$BB insmod /dev/jikka/modules/qcom_qseecom_char.ko || true
$BB insmod /dev/jikka/modules/msm_subsys_compat.ko || true
$BB insmod /dev/jikka/modules/oplus_supervooc.ko || true
$BB ln -sf /dev/null /dev/subsys_modem
$BB chmod 0666 /dev/qseecom /dev/dma_heap/system /dev/sg* 2>/dev/null || true

# === PHASE 3: Install mainline minigbm_msm, hwc3-service.drm, Turnip Vulkan & firmware ===
$BB cp /dev/jikka/hals/libminigbm_gralloc_msm.so /vendor/lib64/libminigbm_gralloc_msm.so
$BB chmod 644 /vendor/lib64/libminigbm_gralloc_msm.so
$BB rm -f /vendor/lib64/hw/android.hardware.graphics.mapper@3.0-impl-qti-display.so \
          /vendor/lib64/hw/android.hardware.graphics.mapper@4.0-impl-qti-display.so \
          /vendor/lib/hw/android.hardware.graphics.mapper@3.0-impl-qti-display.so \
          /vendor/lib/hw/android.hardware.graphics.mapper@4.0-impl-qti-display.so \
          /vendor/lib64/hw/gralloc.qcom.so
$BB cp /dev/jikka/hals/android.hardware.graphics.mapper@4.0-impl.minigbm_msm.so /vendor/lib64/hw/android.hardware.graphics.mapper@4.0-impl.so
$BB chmod 644 /vendor/lib64/hw/android.hardware.graphics.mapper@4.0-impl.so
if [ -f /dev/jikka/hals/gralloc.minigbm_msm.so ]; then
  $BB cp /dev/jikka/hals/gralloc.minigbm_msm.so /vendor/lib64/hw/gralloc.qcom.so
  $BB cp /dev/jikka/hals/gralloc.minigbm_msm.so /vendor/lib64/hw/gralloc.default.so
  $BB chmod 644 /vendor/lib64/hw/gralloc.qcom.so /vendor/lib64/hw/gralloc.default.so
fi

$BB cp /dev/jikka/hals/android.hardware.graphics.allocator@4.0-service.minigbm_msm /vendor/bin/hw/vendor.qti.hardware.display.allocator-service
$BB chmod 755 /vendor/bin/hw/vendor.qti.hardware.display.allocator-service

$BB cp /dev/jikka/hals/android.hardware.composer.hwc3-service.drm /vendor/bin/hw/android.hardware.graphics.composer@2.4-service
$BB chmod 755 /vendor/bin/hw/android.hardware.graphics.composer@2.4-service
$BB cp /system/lib64/android.hardware.graphics.composer3-V5-ndk.so /vendor/lib64/android.hardware.graphics.composer3-V5-ndk.so
$BB chmod 644 /vendor/lib64/android.hardware.graphics.composer3-V5-ndk.so

$BB cp /dev/jikka/hals/libvulkan_freedreno.so /vendor/lib64/hw/vulkan.adreno.so
$BB chmod 644 /vendor/lib64/hw/vulkan.adreno.so
if [ -f /dev/jikka/hals/libvulkan_freedreno_32.so ]; then
  $BB mkdir -p /vendor/lib/hw
  $BB cp /dev/jikka/hals/libvulkan_freedreno_32.so /vendor/lib/hw/vulkan.adreno.so
  $BB chmod 644 /vendor/lib/hw/vulkan.adreno.so
fi
chcon u:object_r:same_process_hal_file:s0 \
  /vendor/lib64/libminigbm_gralloc_msm.so \
  /vendor/lib64/libion.so \
  /vendor/lib64/android.hardware.graphics.composer3-V5-ndk.so \
  /vendor/lib64/hw/android.hardware.graphics.mapper@4.0-impl.so \
  /vendor/lib64/hw/gralloc.qcom.so \
  /vendor/lib64/hw/gralloc.default.so \
  /vendor/lib64/hw/vulkan.adreno.so \
  /vendor/lib/hw/vulkan.adreno.so 2>/dev/null || true
chcon u:object_r:vendor_file:s0 /vendor/bin/hexagonrpcd /vendor/bin/hw/jikka-*.sh /vendor/bin/hw/android.hardware.bluetooth-service.default 2>/dev/null || true
if [ -f /dev/jikka/hals/hexagonrpcd ]; then
  $BB cp /dev/jikka/hals/hexagonrpcd /vendor/bin/hexagonrpcd
  $BB chmod 755 /vendor/bin/hexagonrpcd
fi
if [ -f /dev/jikka/hals/android.hardware.bluetooth-service.default ]; then
  $BB cp /dev/jikka/hals/android.hardware.bluetooth-service.default /vendor/bin/hw/android.hardware.bluetooth-service.default
  $BB chmod 755 /vendor/bin/hw/android.hardware.bluetooth-service.default
fi

$BB mkdir -p /vendor/firmware/qcom /vendor/firmware/qca /vendor/firmware/ath10k/WCN3990/hw1.0
$BB cp -a /dev/jikka/firmware/* /vendor/firmware/
$BB cp /dev/jikka/firmware/a630_sqe.fw /dev/jikka/firmware/a640_gmu.bin /dev/jikka/firmware/a640_zap.* /vendor/firmware/qcom/

# === PHASE 4: Hands-free mainline Display + Adreno 640 GPU + Goodix FP + SLPI fastrpc + Camera bring-up ===
for m in drm_exec.ko gpu-sched.ko drm_gpuvm.ko drm_dp_aux_bus.ko mdt_loader.ko ubwc_config.ko panel-samsung-sofef03f.ko goodix_optical_fp.ko msm.ko \
         qcom_glink_smem.ko qcom_common.ko qcom_pil_info.ko qcom_q6v5.ko qcom_q6v5_pas.ko fastrpc.ko \
         camcc-sm8150.ko i2c-qcom-cci.ko qcom_pm8008.ko qcom-pm8008-regulator.ko \
         mc.ko videodev.ko v4l2-async.ko v4l2-fwnode.ko \
         videobuf2-common.ko videobuf2-v4l2.ko videobuf2-memops.ko videobuf2-dma-sg.ko \
         imx319.ko jikka_cam_sensors.ko qcom-camss.ko oplus_supervooc.ko; do
  [ -f "/dev/jikka/modules/$m" ] && $BB insmod /dev/jikka/modules/$m || true
done
if [ -f /dev/jikka/camera.qcom.so ]; then
  $BB cp /dev/jikka/camera.qcom.so /vendor/lib64/hw/camera.qcom.so
  $BB chmod 644 /vendor/lib64/hw/camera.qcom.so
  /system/bin/chcon u:object_r:same_process_hal_file:s0 /vendor/lib64/hw/camera.qcom.so 2>/dev/null || true
fi
if [ -f /dev/jikka/ApertureAuxOverlay.apk ]; then
  $BB mkdir -p /vendor/overlay
  $BB cp /dev/jikka/ApertureAuxOverlay.apk /vendor/overlay/ApertureAuxOverlay.apk
  $BB chmod 644 /vendor/overlay/ApertureAuxOverlay.apk
  /system/bin/chcon u:object_r:vendor_overlay_file:s0 /vendor/overlay/ApertureAuxOverlay.apk 2>/dev/null || true
fi
if [ -f /dev/jikka/Aperture.apk ]; then
  $BB mkdir -p /vendor/app/Aperture
  $BB cp /dev/jikka/Aperture.apk /vendor/app/Aperture/Aperture.apk
  $BB chmod 755 /vendor/app/Aperture
  $BB chmod 644 /vendor/app/Aperture/Aperture.apk
  /system/bin/chcon -R u:object_r:vendor_app_file:s0 /vendor/app/Aperture 2>/dev/null || true
fi
# Silence noisy downstream/verbose logcat spammers
/system/bin/setprop log.tag.libperfmgr E 2>/dev/null || true
/system/bin/setprop log.tag.drmhwc E 2>/dev/null || true
/system/bin/setprop log.tag.sensors-hal S 2>/dev/null || true
/system/bin/setprop log.tag.Region E 2>/dev/null || true
# Prevent SM8150 UFS Auto-Hibern8 / clkgate / RPM wake timeouts after long s2idle
$BB sed -i 's/clkgate_enable 1/clkgate_enable 0/g; s/clkscale_enable 1/clkscale_enable 0/g; s/auto_hibern8 5000/auto_hibern8 0/g' /vendor/etc/init/hw/init.qcom.rc /vendor/etc/init/hw/init.target.power.rc 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/rpm_lvl 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/auto_hibern8 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/clkgate_enable 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/1d84000.ufshc/clkscale_enable 2>/dev/null || true
echo on > /sys/bus/platform/devices/1e40000.ipa/power/control 2>/dev/null || true
$BB chmod 0666 /dev/media* /dev/video* /dev/v4l-subdev* 2>/dev/null || true
$BB chmod 0666 /dev/dri/card0 /dev/dri/renderD128 /dev/fastrpc-* /dev/goodix_fp /proc/fp_id 2>/dev/null || true
/system/bin/chcon u:object_r:gpu_device:s0 /dev/dri/renderD128 2>/dev/null || true
/system/bin/chcon u:object_r:fingerprint_device:s0 /dev/goodix_fp 2>/dev/null || true
$BB chmod 0666 /sys/class/backlight/*/brightness /sys/class/backlight/*/bl_power /sys/kernel/oppo_display/* 2>/dev/null || true

# === PHASE 5: Permissions for UIO rmtfs/oembackup + netmgr/powerhint patches (after init .rc parsed) ===
$BB chmod 0666 /dev/uio* 2>/dev/null || true
if [ -f /vendor/etc/data/netmgr_config.xml ]; then
  $BB sed -i 's|<data name="rmnet_perf" type="int"> 2 </data>|<data name="rmnet_perf" type="int"> 0 </data>|g; s|<data name="dataformat_dl_data_aggregation_protocol" type="int"> 8 </data>|<data name="dataformat_dl_data_aggregation_protocol" type="int"> 5 </data>|g; s|<data name="dataformat_ul_data_aggregation_protocol" type="int"> 8 </data>|<data name="dataformat_ul_data_aggregation_protocol" type="int"> 5 </data>|g; s|<data name="dataformat_dl_gro_enabled" type="int"> 1 </data>|<data name="dataformat_dl_gro_enabled" type="int"> 0 </data>|g; s|<data name="dataformat_ul_gso_enabled" type="int"> 1 </data>|<data name="dataformat_ul_gso_enabled" type="int"> 0 </data>|g' /vendor/etc/data/netmgr_config.xml
  $BB chmod 644 /vendor/etc/data/netmgr_config.xml
fi
if [ -f /vendor/etc/powerhint.json ]; then
  $BB sed -i 's|/sys/class/devfreq/soc:qcom,gpubw/min_freq|/dev/null|g; s|/sys/devices/platform/soc/1d84000.ufshc/clkgate_enable|/dev/null_ufs_disabled|g' /vendor/etc/powerhint.json
  $BB chmod 644 /vendor/etc/powerhint.json
fi
# Remap audio PCM IDs and MAX98927 mixer control names for mainline 6.17 sdm845/max98927
# (done in Phase 5 after init has parsed /vendor/etc/init/*.rc; audio-hal reloads in jikka-audio-init)
if [ -f /vendor/etc/audio_platform_info.xml ]; then
  $BB sed -i \
    -e 's/name="USECASE_AUDIO_PLAYBACK_LOW_LATENCY" type="out" id="13"/name="USECASE_AUDIO_PLAYBACK_LOW_LATENCY" type="out" id="1"/' \
    -e 's/name="USECASE_AUDIO_PLAYBACK_ULL" type="out" id="17"/name="USECASE_AUDIO_PLAYBACK_ULL" type="out" id="1"/' \
    -e 's/name="USECASE_AUDIO_RECORD_LOW_LATENCY" type="in" id="17"/name="USECASE_AUDIO_RECORD_LOW_LATENCY" type="in" id="1"/' \
    -e 's/name="USECASE_AUDIO_PLAYBACK_VOIP" type="out" id="16"/name="USECASE_AUDIO_PLAYBACK_VOIP" type="out" id="0"/' \
    -e 's/name="USECASE_AUDIO_RECORD_VOIP" type="in" id="16"/name="USECASE_AUDIO_RECORD_VOIP" type="in" id="0"/' \
    -e 's/name="USECASE_VOICEMMODE2_CALL" type="in" id="19"/name="USECASE_VOICEMMODE2_CALL" type="in" id="3"/' \
    -e 's/name="USECASE_VOICEMMODE2_CALL" type="out" id="19"/name="USECASE_VOICEMMODE2_CALL" type="out" id="3"/' \
    /vendor/etc/audio_platform_info.xml
  $BB chmod 644 /vendor/etc/audio_platform_info.xml
fi
if [ -f /vendor/etc/mixer_paths.xml ]; then
  $BB sed -i \
    -e 's/QUAT_MI2S_RX Audio Mixer MultiMedia5/QUAT_MI2S_RX Audio Mixer MultiMedia2/g' \
    -e 's/QUAT_MI2S_RX Audio Mixer MultiMedia8/QUAT_MI2S_RX Audio Mixer MultiMedia2/g' \
    -e 's/SLIMBUS_6_RX Audio Mixer MultiMedia1/SLIMBUS_0_RX Audio Mixer MultiMedia1/g' \
    -e 's/SLIMBUS_6_RX Audio Mixer MultiMedia5/SLIMBUS_0_RX Audio Mixer MultiMedia2/g' \
    -e 's/SLIMBUS_6_RX Audio Mixer MultiMedia8/SLIMBUS_0_RX Audio Mixer MultiMedia2/g' \
    -e 's/SLIMBUS_0_RX Audio Mixer MultiMedia5/SLIMBUS_0_RX Audio Mixer MultiMedia2/g' \
    -e 's/MultiMedia1 Mixer SLIM_0_TX/MultiMedia1 Mixer SLIMBUS_0_TX/g' \
    -e 's/MultiMedia1 Mixer SLIM_1_TX/MultiMedia1 Mixer SLIMBUS_0_TX/g' \
    -e 's/MultiMedia8 Mixer SLIM_0_TX/MultiMedia2 Mixer SLIMBUS_0_TX/g' \
    -e 's/MultiMedia8 Mixer SLIM_1_TX/MultiMedia2 Mixer SLIMBUS_0_TX/g' \
    -e 's/QUAT_MI2S_RX_Voice Mixer Voip/QUAT_MI2S_RX Audio Mixer MultiMedia1/g' \
    -e 's/SLIM_6_RX_Voice Mixer Voip/SLIMBUS_0_RX Audio Mixer MultiMedia1/g' \
    -e 's/Voip_Tx Mixer SLIM_0_TX_Voip/MultiMedia1 Mixer SLIMBUS_0_TX/g' \
    -e 's/Voip_Tx Mixer SLIM_1_TX_Voip/MultiMedia1 Mixer SLIMBUS_0_TX/g' \
    -e 's/value="AIF4_PB"/value="AIF1_PB"/g' \
    -e 's/AIF3_CAP Mixer SLIM TX1/AIF1_CAP Mixer SLIM TX1/g' \
    -e 's/name="Left Speaker Volume" value="5"/name="SpkrLeft Speaker Volume" value="3"/g' \
    -e 's/name="Right Speaker Volume" value="5"/name="SpkrRight Speaker Volume" value="3"/g' \
    -e 's/name="Left Speaker Volume"/name="SpkrLeft Speaker Volume"/g' \
    -e 's/name="Right Speaker Volume"/name="SpkrRight Speaker Volume"/g' \
    -e 's/name="Left Digital Gain" value="56"/name="SpkrLeft Digital Volume" value="48"/g' \
    -e 's/name="Right Digital Gain" value="56"/name="SpkrRight Digital Volume" value="48"/g' \
    -e 's/name="Left Digital Gain"/name="SpkrLeft Digital Volume"/g' \
    -e 's/name="Right Digital Gain"/name="SpkrRight Digital Volume"/g' \
    -e 's/name="Left Channel Enable"/name="SpkrLeft Channel Enable"/g' \
    -e 's/name="Right Channel Enable"/name="SpkrRight Channel Enable"/g' \
    -e 's|<ctl name="Boost Output Voltage" value="\([^"]*\)" />|<ctl name="SpkrLeft Boost Output Voltage" value="\1" />\n        <ctl name="SpkrRight Boost Output Voltage" value="\1" />|g' \
    /vendor/etc/mixer_paths.xml
  $BB chmod 644 /vendor/etc/mixer_paths.xml
fi

echo "jikka_setup: HANDS-FREE overlay+vintf+qseecom+drm+gpu+hals+uio READY!" > /dev/kmsg
