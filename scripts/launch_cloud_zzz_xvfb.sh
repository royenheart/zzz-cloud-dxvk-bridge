#!/usr/bin/env bash
# Launch official Cloud Zenless Zone Zero PC micro-client inside an isolated headless Xvfb 1920x1080 display
# secured with a private 0600 Xauthority cookie.
#
# Runner resolution (ZZZ_CLOUD_RUNNER=auto|wine11|proton, default: auto):
#   1. Portable Wine 11 wow64 + DXVK 2.7.1 + DXVK video bridge (recommended, passes Cloud ZZZ GPU probe)
#   2. GE-Proton fallback (auto-discovered from Bottles or Steam compatibility tools)
#
# Usage:
#   ./launch_cloud_zzz_xvfb.sh start   # Start authenticated Xvfb + Cloud ZZZ client
#   ./launch_cloud_zzz_xvfb.sh stop    # Safely stop Cloud ZZZ wineserver + verified Xvfb process
#   ./launch_cloud_zzz_xvfb.sh status  # Show Xvfb, runner, and client process status

set -euo pipefail

DISPLAY_NUM="${OD_X11_DISPLAY:-:99}"
if [[ ! "$DISPLAY_NUM" =~ ^:[0-9]+$ ]]; then
  echo "ERROR: Invalid OD_X11_DISPLAY format (expected :<number>): $DISPLAY_NUM" >&2
  exit 2
fi

RUNNER_MODE="${ZZZ_CLOUD_RUNNER:-auto}"
case "$RUNNER_MODE" in
  auto|wine11|proton) ;;
  *)
    echo "ERROR: Invalid ZZZ_CLOUD_RUNNER (expected auto|wine11|proton): $RUNNER_MODE" >&2
    exit 2
    ;;
esac

DATA_DIR="${ZZZ_CLOUD_DIR:-$HOME/.local/share/zzz-cloud}"
APP_DIR="${DATA_DIR}/app"
COMPAT_DIR="${DATA_DIR}/compatdata"
PROTON_PREFIX_DIR="${COMPAT_DIR}/pfx"
WINE11_PREFIX_DIR="${ZZZ_CLOUD_WINEPREFIX:-${DATA_DIR}/pfx-wine11}"
EXE_PATH="${APP_DIR}/Zenless Zone Zero Cloud.exe"
XVFB_PID_FILE="${DATA_DIR}/xvfb.pid"
XAUTH_FILE="${OD_X11_XAUTHORITY:-${DATA_DIR}/xvfb.Xauthority}"
LOCK_FILE="${DATA_DIR}/xvfb.lock"
LAUNCH_LOG="${DATA_DIR}/xvfb_launch.log"

mkdir -p "$DATA_DIR"

find_wine11_dir() {
  if [ -n "${WINE11_DIR:-}" ] && [ -x "${WINE11_DIR}/bin/wine" ]; then
    echo "$WINE11_DIR"
    return 0
  fi
  local candidate
  for candidate in \
    "${DATA_DIR}"/wine-*-amd64-wow64 \
    "${DATA_DIR}/wine-11.23-amd64-wow64"; do
    if [ -x "${candidate}/bin/wine" ]; then
      echo "$candidate"
    fi
  done | sort -V | tail -n 1
}

find_proton_dir() {
  if [ -n "${PROTON_DIR:-}" ] && [ -x "${PROTON_DIR}/files/bin/wine64" ]; then
    echo "$PROTON_DIR"
    return 0
  fi
  local candidate
  for candidate in \
    "$HOME/.var/app/com.usebottles.bottles/data/bottles/runners"/ge-proton* \
    "$HOME/.steam/root/compatibilitytools.d"/GE-Proton* \
    "$HOME/.local/share/Steam/compatibilitytools.d"/GE-Proton*; do
    if [ -x "${candidate}/files/bin/wine64" ]; then
      echo "$candidate"
    fi
  done | sort -V | tail -n 1
}

resolve_hw_vulkan_icds() {
  if [ -n "${VK_DRIVER_FILES:-}" ] || [ -n "${VK_ICD_FILENAMES:-}" ]; then
    return 0
  fi
  local icds=()
  local f base
  # Prefer discrete NVIDIA ICD first when present, followed by Intel/AMD hardware ICDs;
  # explicitly exclude software rasterizers (lvp_icd) which Cloud ZZZ rejects.
  for f in \
    /usr/share/vulkan/icd.d/nvidia_icd*.json \
    /usr/share/vulkan/icd.d/intel_icd*.json \
    /usr/share/vulkan/icd.d/radeon_icd*.json \
    /usr/share/vulkan/icd.d/*.json; do
    [ -f "$f" ] || continue
    base="$(basename "$f")"
    case "$base" in
      lvp_icd*|virtio_icd*) continue ;;
    esac
    local seen=0 existing
    if [ "${#icds[@]}" -gt 0 ]; then
      for existing in "${icds[@]}"; do
        if [ "$existing" = "$f" ]; then
          seen=1
          break
        fi
      done
    fi
    if [ "$seen" -eq 0 ]; then
      icds+=("$f")
    fi
  done
  if [ "${#icds[@]}" -gt 0 ]; then
    local IFS=':'
    echo "${icds[*]}"
  fi
}

is_wine11_bridge_installed() {
  local sys32="${WINE11_PREFIX_DIR}/drive_c/windows/system32"
  local manifest="${DATA_DIR}/bridge_install.manifest"
  [ -f "$manifest" ] || return 1
  [ -f "${sys32}/d3d11.dll" ] || return 1
  [ -f "${sys32}/d3d11_dxvk.dll" ] || return 1
  [ -f "${sys32}/dxgi.dll" ] || return 1
  [ -f "${sys32}/d3d9.dll" ] || return 1
  [ -f "${APP_DIR}/avcodec-61.dll" ] || return 1
  [ -f "${APP_DIR}/avcodec_orig-61.dll" ] || return 1

  local exp_orig="" exp_bridge="" exp_shim="" exp_dxvk="" k v
  while IFS='=' read -r k v; do
    case "$k" in
      orig_avcodec_sha256) exp_orig="$v" ;;
      bridge_avcodec_sha256) exp_bridge="$v" ;;
      shim_d3d11_sha256) exp_shim="$v" ;;
      dxvk_d3d11_sha256) exp_dxvk="$v" ;;
    esac
  done < "$manifest"

  [ -n "$exp_orig" ] && [ -n "$exp_bridge" ] && [ -n "$exp_shim" ] && [ -n "$exp_dxvk" ] || return 1
  [ "$(sha256sum "${APP_DIR}/avcodec_orig-61.dll" | awk '{print $1}')" = "$exp_orig" ] || return 1
  [ "$(sha256sum "${APP_DIR}/avcodec-61.dll" | awk '{print $1}')" = "$exp_bridge" ] || return 1
  [ "$(sha256sum "${sys32}/d3d11.dll" | awk '{print $1}')" = "$exp_shim" ] || return 1
  [ "$(sha256sum "${sys32}/d3d11_dxvk.dll" | awk '{print $1}')" = "$exp_dxvk" ] || return 1
}

resolve_runner() {
  local w11 proton
  w11="$(find_wine11_dir || true)"
  proton="$(find_proton_dir || true)"
  if [ "$RUNNER_MODE" = "wine11" ]; then
    if [ -n "$w11" ]; then
      printf 'wine11|%s\n' "$w11"
      return 0
    fi
    return 1
  fi
  if [ "$RUNNER_MODE" = "proton" ]; then
    if [ -n "$proton" ]; then
      printf 'proton|%s\n' "$proton"
      return 0
    fi
    return 1
  fi
  # auto: prefer portable Wine 11 ONLY when the complete DXVK + avcodec bridge is installed
  if [ -n "$w11" ] && is_wine11_bridge_installed; then
    printf 'wine11|%s\n' "$w11"
    return 0
  fi
  if [ -n "$proton" ]; then
    printf 'proton|%s\n' "$proton"
    return 0
  fi
  return 1
}

proc_start_ticks() {
  local pid="$1"
  if [ ! -r "/proc/${pid}/stat" ]; then
    return 1
  fi
  # Field 22 in /proc/<pid>/stat after the closing ')' of comm is process start time in clock ticks
  awk -F') ' '{ split($2, f, " "); print f[20] }' "/proc/${pid}/stat" 2>/dev/null
}

is_matching_xvfb() {
  local pid="$1"
  local expected_ticks="${2:-}"
  if [[ ! "$pid" =~ ^[1-9][0-9]*$ ]]; then
    return 1
  fi
  if [ ! -r "/proc/${pid}/cmdline" ] || [ ! -r "/proc/${pid}/stat" ]; then
    return 1
  fi
  local cmdline
  cmdline="$(tr '\0' ' ' < "/proc/${pid}/cmdline" 2>/dev/null || true)"
  if [[ "$cmdline" != *Xvfb* ]] || [[ "$cmdline" != *" ${DISPLAY_NUM} "* ]]; then
    return 1
  fi
  if [ -n "$expected_ticks" ]; then
    local actual_ticks
    actual_ticks="$(proc_start_ticks "$pid" || true)"
    if [ "$actual_ticks" != "$expected_ticks" ]; then
      return 1
    fi
  fi
  return 0
}

ensure_xauth_cookie() {
  umask 077
  touch "$XAUTH_FILE"
  chmod 600 "$XAUTH_FILE"
  if ! xauth -f "$XAUTH_FILE" list "$DISPLAY_NUM" 2>/dev/null | grep -q "MIT-MAGIC-COOKIE-1"; then
    local cookie
    cookie="$(mcookie)"
    xauth -f "$XAUTH_FILE" add "$DISPLAY_NUM" . "$cookie"
  fi
}

cmd="${1:-start}"

case "$cmd" in
  start)
    exec 9>"$LOCK_FILE"
    flock -w 10 9

    RUNNER_INFO="$(resolve_runner || true)"
    if [ -z "$RUNNER_INFO" ]; then
      echo "ERROR: No runner found for ZZZ_CLOUD_RUNNER=${RUNNER_MODE}. Install Wine 11 wow64 into ${DATA_DIR} or GE-Proton." >&2
      exit 1
    fi
    RUNNER_KIND="${RUNNER_INFO%%|*}"
    RUNNER_DIR="${RUNNER_INFO#*|}"

    if [ ! -f "$EXE_PATH" ]; then
      echo "ERROR: Cloud ZZZ executable not found at: $EXE_PATH" >&2
      exit 1
    fi
    if [ "$RUNNER_KIND" = "wine11" ] && ! is_wine11_bridge_installed; then
      echo "ERROR: Incomplete DXVK/avcodec bridge installation for ${WINE11_PREFIX_DIR}. Run scripts/build_and_install.sh first." >&2
      exit 1
    fi
    ensure_xauth_cookie

    xvfb_running=0
    if [ -f "$XVFB_PID_FILE" ]; then
      read -r old_pid old_ticks < "$XVFB_PID_FILE" || true
      if is_matching_xvfb "${old_pid:-}" "${old_ticks:-}"; then
        xvfb_running=1
      else
        rm -f "$XVFB_PID_FILE"
      fi
    fi

    if [ "$xvfb_running" -eq 0 ]; then
      if [ -S "/tmp/.X11-unix/X${DISPLAY_NUM#:}" ] || ss -xl 2>/dev/null | grep -Fq "/tmp/.X11-unix/X${DISPLAY_NUM#:}"; then
        echo "ERROR: X11 socket already exists for ${DISPLAY_NUM} but is not owned by this script." >&2
        exit 1
      fi
      xvfb_pid=""
      cleanup_untracked_xvfb() {
        if [ -n "${xvfb_pid:-}" ] && kill -0 "$xvfb_pid" 2>/dev/null; then
          kill "$xvfb_pid" 2>/dev/null || true
          wait "$xvfb_pid" 2>/dev/null || true
        fi
      }
      trap cleanup_untracked_xvfb EXIT ERR
      Xvfb "$DISPLAY_NUM" -noreset -screen 0 1920x1080x24 -auth "$XAUTH_FILE" +extension RANDR +extension GLX 9>&- >/dev/null 2>&1 &
      xvfb_pid=$!
      ready=0
      for _ in $(seq 1 50); do
        if ! kill -0 "$xvfb_pid" 2>/dev/null; then
          break
        fi
        if [ -S "/tmp/.X11-unix/X${DISPLAY_NUM#:}" ]; then
          ready=1
          break
        fi
        sleep 0.1
      done
      if [ "$ready" -ne 1 ]; then
        echo "ERROR: Xvfb failed to start on ${DISPLAY_NUM}" >&2
        exit 1
      fi
      ticks="$(proc_start_ticks "$xvfb_pid" || true)"
      printf '%s %s\n' "$xvfb_pid" "$ticks" > "$XVFB_PID_FILE"
      trap - EXIT ERR
    fi

    # Xvfb defaults to 0.00 Hz RANDR refresh rate, which triggers integer divide-by-zero in
    # DXVK DxgiSwapChain::Present() computeRefreshPeriod(). Configure a 60 Hz RANDR mode.
    if command -v xrandr >/dev/null 2>&1; then
      DISPLAY="$DISPLAY_NUM" XAUTHORITY="$XAUTH_FILE" \
        xrandr --newmode "1920x1080_60.00" 173.00 1920 2048 2248 2576 1080 1083 1088 1120 -hsync +vsync >/dev/null 2>&1 || true
      DISPLAY="$DISPLAY_NUM" XAUTHORITY="$XAUTH_FILE" \
        xrandr --addmode screen "1920x1080_60.00" >/dev/null 2>&1 || true
      DISPLAY="$DISPLAY_NUM" XAUTHORITY="$XAUTH_FILE" \
        xrandr --output screen --mode "1920x1080_60.00" >/dev/null 2>&1 || true
    fi

    VK_ICD_RESOLVED="$(resolve_hw_vulkan_icds || true)"
    if [ "$RUNNER_KIND" = "wine11" ]; then
      env_args=(
        "DISPLAY=${DISPLAY_NUM}"
        "XAUTHORITY=${XAUTH_FILE}"
        "WINEPREFIX=${WINE11_PREFIX_DIR}"
        "WINEDLLOVERRIDES=${WINEDLLOVERRIDES:-d3d11=n;d3d11_dxvk=n;dxgi=n;d3d9=n;avcodec-61=n;avcodec_orig-61=n;mscoree,mshtml=}"
        "WINEDEBUG=${WINEDEBUG:--all}"
        "DXVK_CONFIG=${DXVK_CONFIG:-dxgi.forceRefreshRate = 60}"
        "QTWEBENGINE_DISABLE_SANDBOX=1"
        "QTWEBENGINE_CHROMIUM_FLAGS=--no-sandbox --disable-gpu-sandbox"
      )
      if [ -n "$VK_ICD_RESOLVED" ]; then
        env_args+=("VK_ICD_FILENAMES=${VK_ICD_RESOLVED}")
      fi
      (
        cd "$APP_DIR"
        env "${env_args[@]}" "${RUNNER_DIR}/bin/wine" "$EXE_PATH" 9>&- >>"$LAUNCH_LOG" 2>&1 &
      )
      echo "Started Cloud ZZZ on DISPLAY=${DISPLAY_NUM} XAUTHORITY=${XAUTH_FILE} using wine11 (${RUNNER_DIR}, prefix=${WINE11_PREFIX_DIR})"
    else
      mkdir -p "$COMPAT_DIR"
      env_args=(
        "DISPLAY=${DISPLAY_NUM}"
        "XAUTHORITY=${XAUTH_FILE}"
        "QTWEBENGINE_DISABLE_SANDBOX=1"
        "QTWEBENGINE_CHROMIUM_FLAGS=--no-sandbox --disable-gpu-sandbox"
      )
      if [ -n "$VK_ICD_RESOLVED" ]; then
        env_args+=("VK_ICD_FILENAMES=${VK_ICD_RESOLVED}")
      fi
      if [ ! -d "$PROTON_PREFIX_DIR" ]; then
        env_args+=(
          "STEAM_COMPAT_CLIENT_INSTALL_PATH=${DATA_DIR}"
          "STEAM_COMPAT_DATA_PATH=${COMPAT_DIR}"
        )
        (
          cd "$APP_DIR"
          env "${env_args[@]}" "${RUNNER_DIR}/proton" run "$EXE_PATH" 9>&- >>"$LAUNCH_LOG" 2>&1 &
        )
      else
        env_args+=("WINEPREFIX=${PROTON_PREFIX_DIR}")
        (
          cd "$APP_DIR"
          env "${env_args[@]}" "${RUNNER_DIR}/files/bin/wine64" "$EXE_PATH" 9>&- >>"$LAUNCH_LOG" 2>&1 &
        )
      fi
      echo "Started Cloud ZZZ on DISPLAY=${DISPLAY_NUM} XAUTHORITY=${XAUTH_FILE} using proton (${RUNNER_DIR}, prefix=${PROTON_PREFIX_DIR})"
    fi
    ;;

  stop)
    exec 9>"$LOCK_FILE"
    flock -w 10 9

    WINE11_RESOLVED="$(find_wine11_dir || true)"
    if [ -n "$WINE11_RESOLVED" ] && [ -x "${WINE11_RESOLVED}/bin/wineserver" ] && [ -d "$WINE11_PREFIX_DIR" ]; then
      WINEPREFIX="$WINE11_PREFIX_DIR" "${WINE11_RESOLVED}/bin/wineserver" -k 2>/dev/null || true
    fi
    PROTON_RESOLVED="$(find_proton_dir || true)"
    if [ -n "$PROTON_RESOLVED" ] && [ -x "${PROTON_RESOLVED}/files/bin/wineserver" ] && [ -d "$PROTON_PREFIX_DIR" ]; then
      WINEPREFIX="$PROTON_PREFIX_DIR" "${PROTON_RESOLVED}/files/bin/wineserver" -k 2>/dev/null || true
    fi
    if [ -f "$XVFB_PID_FILE" ]; then
      read -r pid ticks < "$XVFB_PID_FILE" || true
      if is_matching_xvfb "${pid:-}" "${ticks:-}"; then
        kill "$pid" 2>/dev/null || true
      fi
      rm -f "$XVFB_PID_FILE"
    fi
    echo "Stopped Cloud ZZZ and Xvfb (${DISPLAY_NUM})"
    ;;

  status)
    echo "DISPLAY=${DISPLAY_NUM}"
    echo "XAUTHORITY=${XAUTH_FILE}"
    RUNNER_INFO="$(resolve_runner || true)"
    if [ -n "$RUNNER_INFO" ]; then
      echo "RUNNER=${RUNNER_INFO%%|*} (${RUNNER_INFO#*|})"
    else
      echo "RUNNER=NONE"
    fi
    if [ -f "$XVFB_PID_FILE" ]; then
      read -r pid ticks < "$XVFB_PID_FILE" || true
      if is_matching_xvfb "${pid:-}" "${ticks:-}"; then
        echo "Xvfb: RUNNING (pid=${pid})"
      else
        echo "Xvfb: STOPPED (stale pid file)"
      fi
    else
      echo "Xvfb: STOPPED"
    fi
    pgrep -af "Zenless Zone Zero Cloud" || echo "Client: STOPPED"
    ;;

  *)
    echo "Usage: $0 {start|stop|status}" >&2
    exit 2
    ;;
esac
