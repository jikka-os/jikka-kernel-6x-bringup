#!/usr/bin/env bash
# JikkaOS Mainline 6.17 Daily Driver Automated Regression & Stress Test Suite
# Target: Realme X2 Pro (RMX1931 / 2a580689) over USB-ECM TCP shell (172.16.42.1:2323)
set -uo pipefail

HOST="${JIKKA_HOST:-172.16.42.1}"
PORT="${JIKKA_PORT:-2323}"
STRESS_MODE=0
[ "${1:-}" = "--stress" ] && STRESS_MODE=1

PASS=0
FAIL=0
WARN=0

pass() { echo "[PASS] $*"; PASS=$((PASS + 1)); }
fail() { echo "[FAIL] $*"; FAIL=$((FAIL + 1)); }
warn() { echo "[WARN] $*"; WARN=$((WARN + 1)); }

run_remote() {
  local script="$1"
  { printf '%s\n' "$script"; sleep 2; } | nc -w 12 "$HOST" "$PORT" 2>/dev/null | tr -d '\r'
}

echo "================================================================"
echo " JikkaOS Mainline 6.17 Daily Driver Verification Suite"
echo " Target: $HOST:$PORT (stress=$STRESS_MODE)"
echo "================================================================"

if ! ping -c 1 -W 2 "$HOST" >/dev/null 2>&1; then
  fail "Device unreachable at $HOST (check USB-ECM enx021122334456 or /dev/ttyACM*)"
  exit 1
fi
pass "Device reachable at $HOST"

OUT=$(run_remote '
echo "UNAME=$(uname -r)"
echo "SELINUX=$(getenforce 2>/dev/null)"
echo "BOOT=$(getprop sys.boot_completed 2>/dev/null)"
UFS=/sys/devices/platform/soc/1d84000.ufshc
for f in rpm_lvl spm_lvl auto_hibern8 clkgate_enable; do
  echo "UFS_${f}=$(cat $UFS/$f 2>/dev/null)"
done
for r in /sys/class/remoteproc/remoteproc*; do
  [ -d "$r" ] || continue
  n=$(cat "$r/name" 2>/dev/null)
  s=$(cat "$r/state" 2>/dev/null)
  rec=$(cat "$r/recovery" 2>/dev/null)
  echo "RPROC_${n}=${s}:${rec}"
done
echo "UFS_ERRS=$(dmesg | grep -icE "ufshcd.*(err|fail|timeout|reset)" || true)"
echo "RCU_STALLS=$(dmesg | grep -icE "rcu_preempt detected stalls|blocked for more than" || true)"
echo "DPU_ERRS=$(dmesg | grep -icE "dpu_encoder_frame_done_timeout|dsi_wait4cmd.*timeout|sofef03f.*fail" || true)"
echo "WIFI_ERRS=$(dmesg | grep -icE "ath10k.*(timeout|failed to install key|could not suspend)" || true)"
echo "Q6ADM_ERRS=$(dmesg | grep -icE "q6adm.*err|q6asm.*err" || true)"
echo "D_TASKS=$(ps -eo stat,wchan,comm | awk "\$1 ~ /D/ && \$2 ~ /scm|blk_crypto|jbd2/ {c++} END {print c+0}")"
echo "HVX_STUB=$( [ -e /vendor/lib64/libhvx_proxy_stub.so ] && echo PRESENT || echo HIDDEN )"
echo "APERTURE_SYS=$( [ -f /vendor/app/Aperture/Aperture.apk ] && echo PRESENT || echo MISSING )"
echo "VPPSERVICE=$( pidof vppservice >/dev/null 2>&1 && echo RUNNING || echo STOPPED )"
echo "FPS_HAL=$( ps -A | grep -c "fingerprint@2.3-service.samurai" || true )"
echo "CAM_HAL=$( ps -A | grep -c "camera.provider" || true )"
echo "SNDCARD=$( cat /proc/asound/cards 2>/dev/null | grep -c "sm8150" || true )"
echo "WLAN0_IP=$( ip -4 addr show wlan0 2>/dev/null | awk "/inet /{print \$2; exit}" )"
echo "IPA_MTU=$( cat /sys/class/net/rmnet_ipa0/mtu 2>/dev/null || echo 0 )"
echo "RMNET_UP=$( ip -br addr show 2>/dev/null | grep -cE "^rmnet_data[0-9]+@.* (10\.|100\.|2[0-9a-f]{3}:)" || true )"
echo "HBM=$( cat /sys/kernel/oppo_display/hbm 2>/dev/null || echo 0 )"
echo "FPPRESS=$( cat /sys/kernel/oppo_display/notify_fppress 2>/dev/null || echo 0 )"
MAX_T=0
for z in /sys/class/thermal/thermal_zone*; do
  v=$(cat "$z/temp" 2>/dev/null || echo 0)
  case "$v" in [0-9]*) [ "$v" -gt "$MAX_T" ] && [ "$v" -lt 120000 ] && MAX_T="$v" ;; esac
done
echo "MAX_TEMP_MC=$MAX_T"
echo "SOFEF_PREPS_BEFORE=$(dmesg | grep -c "sofef03f_prepare: enabling supplies" || true)"
')

getv() { printf '%s\n' "$OUT" | awk -F= -v k="$1" '$1==k {print substr($0, length(k)+2); exit}'; }

echo "Kernel: $(getv UNAME)"

# 1. Boot & SELinux
[ "$(getv BOOT)" = "1" ] && pass "sys.boot_completed=1" || fail "sys.boot_completed=$(getv BOOT)"
[ "$(getv SELINUX)" = "Enforcing" ] && pass "SELinux=Enforcing" || fail "SELinux=$(getv SELINUX)"

# 2. UFS PM & Errors
for f in rpm_lvl spm_lvl auto_hibern8 clkgate_enable; do
  val=$(getv "UFS_${f}")
  if [ "$val" = "0" ]; then
    pass "UFS $f=0"
  else
    fail "UFS $f=$val (expected 0 to prevent s2idle BKOPS -110 timeout)"
  fi
done
[ "$(getv UFS_ERRS)" = "0" ] && pass "0 UFS errors in dmesg" || fail "UFS errors in dmesg: $(getv UFS_ERRS)"

# 3. Remoteprocs & Modem TrustZone Deadlock Guard
for rp in modem adsp slpi cdsp; do
  val=$(getv "RPROC_${rp}")
  state="${val%%:*}"
  rec="${val##*:}"
  if [ "$state" = "running" ]; then
    pass "remoteproc $rp is running (recovery=$rec)"
  else
    fail "remoteproc $rp state=$state (recovery=$rec)"
  fi
  if [ "$rp" = "modem" ]; then
    if [ "$rec" = "disabled" ]; then
      pass "modem recovery=disabled (prevents SM8150 TZ qcom_scm_pas_shutdown EL3 deadlock)"
    else
      fail "modem recovery=$rec (MUST be disabled on SM8150!)"
    fi
  fi
done

# 4. Kernel Stall / Lockup Checks
[ "$(getv RCU_STALLS)" = "0" ] && pass "0 RCU stalls / hung tasks" || fail "RCU stalls detected: $(getv RCU_STALLS)"
[ "$(getv D_TASKS)" = "0" ] && pass "0 tasks blocked in scm/blk_crypto/jbd2" || fail "Blocked tasks in scm/blk_crypto/jbd2: $(getv D_TASKS)"
[ "$(getv DPU_ERRS)" = "0" ] && pass "0 DPU/DSI/sofef03f errors" || fail "DPU/DSI/sofef03f errors: $(getv DPU_ERRS)"
[ "$(getv WIFI_ERRS)" = "0" ] && pass "0 ath10k Wi-Fi WMI/suspend errors" || warn "ath10k Wi-Fi errors in dmesg: $(getv WIFI_ERRS)"
[ "$(getv Q6ADM_ERRS)" = "0" ] && pass "0 Q6ADM/Q6ASM audio errors" || fail "Q6ADM/Q6ASM errors: $(getv Q6ADM_ERRS)"

# 5. Subsystems (FP, Camera, Audio, Network, Bloat)
[ "$(getv HVX_STUB)" = "HIDDEN" ] && pass "libhvx_proxy_stub.so hidden (CPU/TZ FP matching safe)" || fail "libhvx_proxy_stub.so PRESENT (risk of 05c6:900e crashdump!)"
[ "$(getv FPS_HAL)" -ge 1 ] 2>/dev/null && pass "vendor.fps_hal.samurai running" || fail "vendor.fps_hal.samurai NOT running"
[ "$(getv CAM_HAL)" -ge 1 ] 2>/dev/null && pass "Camera HAL3 provider running" || fail "Camera HAL3 provider NOT running"
[ "$(getv APERTURE_SYS)" = "PRESENT" ] && pass "Aperture.apk installed as system app in /vendor/app" || fail "Aperture.apk missing from /vendor/app"
[ "$(getv SNDCARD)" -ge 1 ] 2>/dev/null && pass "sm8150-tavil-snd-card registered" || fail "Soundcard missing"
[ "$(getv VPPSERVICE)" = "STOPPED" ] && pass "vppservice disabled (no 97% CPU spin)" || fail "vppservice is RUNNING"
[ "$(getv IPA_MTU)" = "2000" ] && pass "rmnet_ipa0 MTU=2000 (4G data MTU 1500 safe)" || fail "rmnet_ipa0 MTU=$(getv IPA_MTU)"
[ "$(getv RMNET_UP)" -ge 1 ] 2>/dev/null && pass "Cellular rmnet_data interface UP ($(getv RMNET_UP))" || warn "No rmnet_data UP (check SIM/signal)"
[ -n "$(getv WLAN0_IP)" ] && pass "Wi-Fi wlan0 connected ($(getv WLAN0_IP))" || warn "Wi-Fi wlan0 has no IPv4"

# 6. Thermals & HBM
MAX_T=$(getv MAX_TEMP_MC)
if [ "${MAX_T:-0}" -lt 65000 ]; then
  pass "Max thermal safe ($((MAX_T / 1000)).$(((MAX_T % 1000) / 100))°C)"
else
  warn "High thermal: ${MAX_T} mC"
fi
[ "$(getv HBM)" = "0" ] && [ "$(getv FPPRESS)" = "0" ] && pass "Display HBM/fppress clean (0/0)" || warn "HBM=$(getv HBM) FPPRESS=$(getv FPPRESS)"

# 7. Seamless 60 Hz <-> 90 Hz Display Mode Switching Test
PREPS_BEFORE=$(getv SOFEF_PREPS_BEFORE)
SW_OUT=$(run_remote '
runcon u:r:su:s0 /system/bin/sh -c "
  input keyevent KEYCODE_WAKEUP
  sleep 1
  dumpsys display | grep -m1 supportedRefreshRates
  settings put system peak_refresh_rate 90
  settings put system min_refresh_rate 90
  sleep 1
  M1=\$(dumpsys display | grep -m1 mActiveModeId=)
  settings put system min_refresh_rate 60
  settings put system peak_refresh_rate 60
  sleep 1
  M2=\$(dumpsys display | grep -m1 mActiveModeId=)
  settings put system peak_refresh_rate 90
  settings put system min_refresh_rate 90
  sleep 1
  M3=\$(dumpsys display | grep -m1 mActiveModeId=)
  settings put system peak_refresh_rate 90
  settings put system min_refresh_rate 60
  echo MODES=\$M1\|\$M2\|\$M3
" > /data/local/tmp/dd_sw.out 2>&1 < /dev/null
cat /data/local/tmp/dd_sw.out
echo "SOFEF_PREPS_AFTER=$(dmesg | grep -c "sofef03f_prepare: enabling supplies" || true)"
echo "SEAMLESS_90=$(dmesg | grep -c "sofef03f: seamless switch -> 90Hz OK" || true)"
echo "SEAMLESS_60=$(dmesg | grep -c "sofef03f: seamless switch -> 60Hz OK" || true)"
')

echo "$SW_OUT" | grep -q "89.999" && echo "$SW_OUT" | grep -q "59.999" \
  && pass "Display exposes both 90 Hz and 60 Hz modes" \
  || fail "Missing 90 Hz or 60 Hz in supportedRefreshRates"

S90=$(printf '%s\n' "$SW_OUT" | awk -F= '$1=="SEAMLESS_90"{print $2; exit}')
S60=$(printf '%s\n' "$SW_OUT" | awk -F= '$1=="SEAMLESS_60"{print $2; exit}')
if [ "${S90:-0}" -ge 1 ] && [ "${S60:-0}" -ge 1 ]; then
  pass "Live seamless panel DCS switches verified (90Hz=$S90, 60Hz=$S60)"
else
  fail "Seamless panel DCS switches incomplete (90Hz=${S90:-0}, 60Hz=${S60:-0})"
fi

echo "================================================================"
echo " SUMMARY: PASS=$PASS  WARN=$WARN  FAIL=$FAIL"
echo "================================================================"
[ "$FAIL" -eq 0 ]
