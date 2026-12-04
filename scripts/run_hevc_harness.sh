#!/usr/bin/env bash
# End-to-end 1920x1080 HEVC decode + DXVK NV12 Texture2DArray + HLSL NV12->RGBA pixel shader
# verification harness. Isolates ALL generated artifacts, Wine prefix, and Xvfb display in a
# unique per-run directory so concurrent runs never conflict and production sessions are untouched.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BRIDGE_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DATA_DIR="${ZZZ_CLOUD_DIR:-$HOME/.local/share/zzz-cloud}"
APP_DIR="${DATA_DIR}/app"
PFX_DIR="${ZZZ_CLOUD_WINEPREFIX:-${DATA_DIR}/pfx-wine11}"
SYS32="${PFX_DIR}/drive_c/windows/system32"
BUILD_DIR="${DATA_DIR}/dxvk_bridge_build"
FFINC="${DATA_DIR}/ffmpeg_n7.0_inc"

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

WINE11_RESOLVED="$(find_wine11_dir || true)"
WINE_BIN="${ZZZ_CLOUD_WINE_BIN:-${WINE11_RESOLVED:+${WINE11_RESOLVED}/bin/wine}}"
WS_BIN="${ZZZ_CLOUD_WINESERVER_BIN:-${WINE11_RESOLVED:+${WINE11_RESOLVED}/bin/wineserver}}"
FFMPEG_BIN="${FFMPEG_BIN:-$(command -v ffmpeg || echo "$HOME/bin/ffmpeg")}"

if [ -z "$WINE_BIN" ] || [ ! -x "$WINE_BIN" ]; then
  echo "ERROR: Wine 11 binary not found (set ZZZ_CLOUD_WINE_BIN or WINE11_DIR)" >&2
  exit 1
fi
if [ -z "$WS_BIN" ] || [ ! -x "$WS_BIN" ]; then
  echo "ERROR: Wine 11 wineserver not found (set ZZZ_CLOUD_WINESERVER_BIN or WINE11_DIR)" >&2
  exit 1
fi
if [ ! -x "$FFMPEG_BIN" ]; then
  echo "ERROR: ffmpeg binary not found (set FFMPEG_BIN)" >&2
  exit 1
fi

# Verify installed bridge DLLs exist in target prefix & app directory before testing
for req in \
  "${SYS32}/d3d11.dll" \
  "${SYS32}/d3d11_dxvk.dll" \
  "${SYS32}/dxgi.dll" \
  "${APP_DIR}/avcodec-61.dll" \
  "${APP_DIR}/avcodec_orig-61.dll" \
  "${APP_DIR}/avutil-59.dll"; do
  if [ ! -f "$req" ]; then
    echo "ERROR: Missing installed bridge file: ${req}. Run build_and_install.sh first." >&2
    exit 1
  fi
done

resolve_hw_vulkan_icds() {
  if [ -n "${VK_DRIVER_FILES:-}" ] || [ -n "${VK_ICD_FILENAMES:-}" ]; then
    return 0
  fi
  local icds=()
  local f base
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

pick_free_display() {
  local n
  for n in $(seq 180 240); do
    if [ -e "/tmp/.X${n}-lock" ] || [ -S "/tmp/.X11-unix/X${n}" ]; then
      continue
    fi
    if ss -xl 2>/dev/null | grep -Fq "/tmp/.X11-unix/X${n}"; then
      continue
    fi
    echo ":${n}"
    return 0
  done
  return 1
}

mkdir -p "$BUILD_DIR"
RUN_DIR="$(mktemp -d "${BUILD_DIR}/harness_run.XXXXXX")"
HARNESS_BIN_DIR="${RUN_DIR}/bin"
HARNESS_PFX="${RUN_DIR}/pfx"
XAUTH_TMP="${RUN_DIR}/xauth"
HEVC_PATH="${RUN_DIR}/quadrants_1080p.h265"
mkdir -p "$HARNESS_BIN_DIR" "$HARNESS_PFX"

XVFB_PID=""
cleanup() {
  if [ -d "$HARNESS_PFX" ]; then
    WINEPREFIX="$HARNESS_PFX" "$WS_BIN" -k 2>/dev/null || true
  fi
  if [ -n "${XVFB_PID:-}" ]; then
    kill "$XVFB_PID" 2>/dev/null || true
    wait "$XVFB_PID" 2>/dev/null || true
  fi
  rm -rf "$RUN_DIR"
}
trap cleanup EXIT

# 1. Generate synthetic 20-frame 1920x1080 4-quadrant HEVC Annex-B bitstream with a per-frame
#    moving 32x32 white marker at x=100+n*40, y=40 so retention tests detect any slice aliasing.
"$FFMPEG_BIN" -y -loglevel error \
  -f lavfi -i "color=c=red:s=960x540:d=0.4:r=50" \
  -f lavfi -i "color=c=lime:s=960x540:d=0.4:r=50" \
  -f lavfi -i "color=c=blue:s=960x540:d=0.4:r=50" \
  -f lavfi -i "color=c=yellow:s=960x540:d=0.4:r=50" \
  -f lavfi -i "color=c=white:s=32x32:d=0.4:r=50" \
  -filter_complex "[0:v][1:v]hstack=inputs=2[top];[2:v][3:v]hstack=inputs=2[bot];[top][bot]vstack=inputs=2[bg];[bg][4:v]overlay=x='100+(n-1)*40':y=40:shortest=1,format=yuv420p" \
  -c:v libx265 -preset ultrafast -x265-params "log-level=error:bframes=0:keyint=5:aud=1" \
  -f hevc "$HEVC_PATH"

# 2. Compile Windows PE64 harness into per-run isolated bin dir (no build DLLs beside the EXE)
uvx --from ziglang python-zig cc -target x86_64-windows-gnu -O2 \
  -I"${FFINC}" \
  "${BRIDGE_ROOT}/tests/hevc_gpu_harness.c" \
  -o "${HARNESS_BIN_DIR}/hevc_gpu_harness.exe"

# 3. Allocate free X11 display and wait for authenticated readiness
DISPLAY_NUM="$(pick_free_display || true)"
if [ -z "$DISPLAY_NUM" ]; then
  echo "ERROR: Could not find a free X11 display in :180..:240" >&2
  exit 1
fi

touch "$XAUTH_TMP"
chmod 600 "$XAUTH_TMP"
xauth -f "$XAUTH_TMP" add "$DISPLAY_NUM" . "$(mcookie)"

Xvfb "$DISPLAY_NUM" -screen 0 1920x1080x24 -auth "$XAUTH_TMP" +extension RANDR +extension GLX >/dev/null 2>&1 &
XVFB_PID=$!

xvfb_ready=0
for _ in $(seq 1 50); do
  if ! kill -0 "$XVFB_PID" 2>/dev/null; then
    break
  fi
  if [ -S "/tmp/.X11-unix/X${DISPLAY_NUM#:}" ]; then
    if command -v xdpyinfo >/dev/null 2>&1; then
      if DISPLAY="$DISPLAY_NUM" XAUTHORITY="$XAUTH_TMP" xdpyinfo >/dev/null 2>&1; then
        xvfb_ready=1
        break
      fi
    else
      xvfb_ready=1
      break
    fi
  fi
  sleep 0.1
done
if [ "$xvfb_ready" -ne 1 ]; then
  echo "ERROR: Ephemeral Xvfb failed to become ready on ${DISPLAY_NUM}" >&2
  exit 1
fi

# Initialize isolated harness prefix and link the installed DXVK DLLs for transitive imports
WINEPREFIX="$HARNESS_PFX" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=" \
  DISPLAY="$DISPLAY_NUM" XAUTHORITY="$XAUTH_TMP" \
  "$WINE_BIN" wineboot --init >/dev/null 2>&1
WINEPREFIX="$HARNESS_PFX" "$WS_BIN" -w 2>/dev/null || true

HARNESS_SYS32="${HARNESS_PFX}/drive_c/windows/system32"
for dll in dxgi.dll d3d9.dll d3d11_dxvk.dll d3d11.dll; do
  if [ -f "${SYS32}/${dll}" ]; then
    ln -sf "${SYS32}/${dll}" "${HARNESS_SYS32}/${dll}"
  fi
done

env_args=(
  "DISPLAY=${DISPLAY_NUM}"
  "XAUTHORITY=${XAUTH_TMP}"
  "WINEPREFIX=${HARNESS_PFX}"
  "DXVK_LOG_LEVEL=${DXVK_LOG_LEVEL:-warn}"
  "WINEDEBUG=${WINEDEBUG:--all}"
  "WINEDLLOVERRIDES=d3d11=n;d3d11_dxvk=n;dxgi=n;d3d9=n;avcodec-61=n;avcodec_orig-61=n;mscoree,mshtml="
)

VK_ICD_AUTO="$(resolve_hw_vulkan_icds || true)"
if [ -n "$VK_ICD_AUTO" ]; then
  env_args+=("VK_ICD_FILENAMES=${VK_ICD_AUTO}")
  if [[ "$VK_ICD_AUTO" == *nvidia_icd* ]] && [ -z "${__NV_PRIME_RENDER_OFFLOAD:-}" ]; then
    env_args+=("__NV_PRIME_RENDER_OFFLOAD=1")
  fi
fi

(
  cd "$APP_DIR"
  env "${env_args[@]}" \
    "$WINE_BIN" "${HARNESS_BIN_DIR}/hevc_gpu_harness.exe" \
    "Z:${HEVC_PATH}" \
    "Z:${SYS32}/d3d11.dll" \
    "Z:${APP_DIR}/avcodec-61.dll" \
    "Z:${APP_DIR}/avutil-59.dll"
)
