#!/usr/bin/env bash
# Build and install (or --uninstall) the DXVK d3d11.dll capability shim and LGPL FFmpeg 7.0
# avcodec-61.dll bridge into an isolated Wine 11 + DXVK prefix for official Cloud ZZZ on Linux.
#
# Never modifies any miHoYo-signed binaries:
#   - Prefix system32: installs dxgi.dll, d3d9.dll, d3d11_dxvk.dll (official DXVK), and d3d11.dll (shim)
#   - App directory:   copies verified original LGPL avcodec-61.dll -> avcodec_orig-61.dll (and backup)
#                      and installs the thin avcodec-61.dll bridge
#
# Usage:
#   ./build_and_install.sh              # Build and atomically install bridge
#   ./build_and_install.sh --uninstall  # Restore original avcodec-61.dll and remove bridge files

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BRIDGE_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DATA_DIR="${ZZZ_CLOUD_DIR:-$HOME/.local/share/zzz-cloud}"
APP_DIR="${DATA_DIR}/app"
PFX_DIR="${ZZZ_CLOUD_WINEPREFIX:-${DATA_DIR}/pfx-wine11}"
SYS32="${PFX_DIR}/drive_c/windows/system32"
BUILD_DIR="${DATA_DIR}/dxvk_bridge_build"
FFINC="${DATA_DIR}/ffmpeg_n7.0_inc"
ORIG_AVCODEC="${DATA_DIR}/avcodec-61.dll.orig"
MANIFEST_FILE="${DATA_DIR}/bridge_install.manifest"
LOCK_FILE="${DATA_DIR}/xvfb.lock"

MODE="install"
case "${1:-}" in
  ""|--install) MODE="install" ;;
  --uninstall|--restore) MODE="uninstall" ;;
  *)
    echo "Usage: $0 [--install|--uninstall]" >&2
    exit 2
    ;;
esac

mkdir -p "$DATA_DIR"
exec 9>"$LOCK_FILE"
flock -w 15 9

require_stopped_runtime() {
  if pgrep -f "Zenless Zone Zero Cloud" >/dev/null 2>&1; then
    echo "ERROR: Cloud ZZZ client is currently running. Stop it first (launch_cloud_zzz_xvfb.sh stop)." >&2
    exit 1
  fi
  if [ -d "$PFX_DIR" ]; then
    local ws_state
    ws_state="$(python3 - "$PFX_DIR" <<'PY'
import fcntl, os, socket, struct, sys

pfx = sys.argv[1]
try:
    st = os.stat(pfx)  # follows symlinks
except OSError:
    print("stopped")
    raise SystemExit(0)

srv_dir = f"/tmp/.wine-{os.getuid()}/server-{st.st_dev:x}-{st.st_ino:x}"
lock_path = os.path.join(srv_dir, "lock")
sock_path = os.path.join(srv_dir, "socket")

if os.path.exists(lock_path):
    try:
        fd = os.open(lock_path, os.O_RDONLY)
        try:
            flock_data = struct.pack("hhqqii", fcntl.F_WRLCK, os.SEEK_SET, 0, 0, 0, 0)
            res = fcntl.fcntl(fd, fcntl.F_GETLK, flock_data)
            l_type = struct.unpack("hhqqii", res)[0]
            if l_type != fcntl.F_UNLCK:
                print("active")
                raise SystemExit(0)
        finally:
            os.close(fd)
    except OSError:
        pass

if os.path.exists(sock_path):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(0.5)
    try:
        s.connect(sock_path)
        print("active")
        raise SystemExit(0)
    except OSError:
        pass
    finally:
        s.close()

print("stopped")
PY
)"
    if [ "$ws_state" = "active" ]; then
      echo "ERROR: Wine server is still active for ${PFX_DIR}. Stop it first before modifying prefix DLLs." >&2
      exit 1
    fi
  fi
}

classify_avcodec_dll() {
  local dll_path="$1"
  if [ ! -f "$dll_path" ]; then
    echo "missing"
    return 0
  fi
  python3 - "$dll_path" <<'PY'
import re, subprocess, sys

path = sys.argv[1]
try:
    out = subprocess.check_output(['objdump', '-p', path], text=True, errors='ignore')
except Exception:
    print('invalid')
    raise SystemExit(0)

if re.search(r'avcodec_orig-61', out, re.IGNORECASE):
    print('wrapper')
    raise SystemExit(0)

if re.search(r'\bavcodec_open2\b', out) and '[Ordinal/Name Pointer] Table' in out:
    print('original')
    raise SystemExit(0)

print('invalid')
PY
}

sha256_of() {
  sha256sum "$1" | awk '{print $1}'
}

find_dxvk_dir() {
  if [ -n "${DXVK_DIR:-}" ] && [ -f "${DXVK_DIR}/d3d11.dll" ] && [ -f "${DXVK_DIR}/dxgi.dll" ]; then
    echo "$DXVK_DIR"
    return 0
  fi
  local candidate
  for candidate in \
    "$HOME/.var/app/com.usebottles.bottles/data/bottles/runners"/ge-proton*/files/lib/wine/dxvk/x86_64-windows \
    "$HOME/.steam/root/compatibilitytools.d"/GE-Proton*/files/lib/wine/dxvk/x86_64-windows \
    "$HOME/.local/share/Steam/compatibilitytools.d"/GE-Proton*/files/lib/wine/dxvk/x86_64-windows; do
    if [ -f "${candidate}/d3d11.dll" ] && [ -f "${candidate}/dxgi.dll" ] && [ -f "${candidate}/d3d9.dll" ]; then
      echo "$candidate"
    fi
  done | sort -V | tail -n 1
}

FF_HEADERS=(
  libavutil/avutil.h libavutil/attributes.h libavutil/buffer.h
  libavutil/channel_layout.h libavutil/common.h libavutil/cpu.h libavutil/dict.h
  libavutil/error.h libavutil/frame.h libavutil/hwcontext.h libavutil/hwcontext_d3d11va.h
  libavutil/intfloat.h libavutil/log.h libavutil/macros.h libavutil/mathematics.h
  libavutil/mem.h libavutil/pixfmt.h libavutil/rational.h libavutil/samplefmt.h
  libavutil/version.h
  libavcodec/avcodec.h libavcodec/codec.h libavcodec/codec_desc.h libavcodec/codec_id.h
  libavcodec/codec_par.h libavcodec/defs.h libavcodec/packet.h libavcodec/version_major.h
  libavcodec/version.h
)

headers_complete() {
  [ -f "${FFINC}/.complete" ] || return 1
  [ -s "${FFINC}/libavutil/avconfig.h" ] || return 1
  local f
  for f in "${FF_HEADERS[@]}"; do
    [ -s "${FFINC}/${f}" ] || return 1
  done
  return 0
}

ensure_ffmpeg_n7_headers() {
  if headers_complete; then
    return 0
  fi
  local tmp_inc="${FFINC}.tmp.$$"
  local old_inc="${FFINC}.old.$$"
  rm -rf "$tmp_inc" "$old_inc"
  mkdir -p "${tmp_inc}/libavcodec" "${tmp_inc}/libavutil"
  local base="https://raw.githubusercontent.com/FFmpeg/FFmpeg/n7.0"
  local f
  for f in "${FF_HEADERS[@]}"; do
    if ! curl -fsSL --max-time 20 -o "${tmp_inc}/${f}" "${base}/${f}" || [ ! -s "${tmp_inc}/${f}" ]; then
      rm -rf "$tmp_inc"
      echo "ERROR: Failed to download FFmpeg n7.0 header: ${f}" >&2
      exit 1
    fi
  done
  cat > "${tmp_inc}/libavutil/avconfig.h" <<'EOF'
#ifndef AVUTIL_AVCONFIG_H
#define AVUTIL_AVCONFIG_H
#define AV_HAVE_BIGENDIAN 0
#define AV_HAVE_FAST_UNALIGNED 1
#endif
EOF
  printf 'ffmpeg-n7.0 count=%d\n' "${#FF_HEADERS[@]}" > "${tmp_inc}/.complete"
  if [ -d "$FFINC" ]; then
    mv "$FFINC" "$old_inc"
  fi
  mv "$tmp_inc" "$FFINC"
  rm -rf "$old_inc"
}

if [ "$MODE" = "uninstall" ]; then
  require_stopped_runtime
  if [ -d "$APP_DIR" ]; then
    cur_app_kind="$(classify_avcodec_dll "${APP_DIR}/avcodec-61.dll")"
    if [ "$cur_app_kind" = "original" ]; then
      # Never downgrade an updated vendor original with an older backup.
      rm -f "${APP_DIR}/avcodec_orig-61.dll"
      echo "Original avcodec-61.dll is already in place (kept untouched)"
    else
      orig_source=""
      if [ "$(classify_avcodec_dll "$ORIG_AVCODEC")" = "original" ]; then
        orig_source="$ORIG_AVCODEC"
      elif [ "$(classify_avcodec_dll "${APP_DIR}/avcodec_orig-61.dll")" = "original" ]; then
        orig_source="${APP_DIR}/avcodec_orig-61.dll"
      fi
      if [ -n "$orig_source" ]; then
        cp -a "$orig_source" "${APP_DIR}/avcodec-61.dll.restore.$$"
        mv -f "${APP_DIR}/avcodec-61.dll.restore.$$" "${APP_DIR}/avcodec-61.dll"
        rm -f "${APP_DIR}/avcodec_orig-61.dll"
        echo "Restored original LGPL avcodec-61.dll from ${orig_source}"
      else
        echo "ERROR: No verified original avcodec-61.dll found to restore!" >&2
        exit 1
      fi
    fi
  fi
  if [ -d "$SYS32" ]; then
    rm -f "${SYS32}/d3d11_dxvk.dll" "${SYS32}/d3d11.dll" "${SYS32}/dxgi.dll" "${SYS32}/d3d9.dll"
    echo "Removed DXVK/shim DLLs from ${SYS32} (run 'WINEPREFIX=${PFX_DIR} <wine> wineboot -u' to restore Wine builtins)"
  fi
  rm -f "$MANIFEST_FILE"
  exit 0
fi

# --- Install Mode ---
require_stopped_runtime

if [ ! -f "${APP_DIR}/avcodec-61.dll" ]; then
  echo "ERROR: Cloud ZZZ app directory not found at ${APP_DIR}" >&2
  exit 1
fi
if [ ! -d "$SYS32" ]; then
  echo "ERROR: Wine prefix not initialized at ${PFX_DIR} (run wineboot --init first)" >&2
  exit 1
fi

DXVK_RESOLVED="$(find_dxvk_dir || true)"
if [ -z "$DXVK_RESOLVED" ]; then
  echo "ERROR: Could not locate DXVK x86_64-windows directory (d3d11.dll/dxgi.dll/d3d9.dll). Set DXVK_DIR explicitly." >&2
  exit 1
fi

mkdir -p "$BUILD_DIR"
ensure_ffmpeg_n7_headers

# Resolve and validate the untouched original LGPL avcodec-61.dll (never back up a wrapper!)
app_avc_kind="$(classify_avcodec_dll "${APP_DIR}/avcodec-61.dll")"
orig_bak_kind="$(classify_avcodec_dll "$ORIG_AVCODEC")"
alias_kind="$(classify_avcodec_dll "${APP_DIR}/avcodec_orig-61.dll")"

if [ "$app_avc_kind" = "original" ]; then
  # Fresh install OR app update replaced avcodec-61.dll with a newer original
  cp -a "${APP_DIR}/avcodec-61.dll" "${ORIG_AVCODEC}.tmp.$$"
  mv -f "${ORIG_AVCODEC}.tmp.$$" "$ORIG_AVCODEC"
elif [ "$app_avc_kind" = "wrapper" ]; then
  if [ "$orig_bak_kind" = "original" ]; then
    : # Existing verified backup is intact
  elif [ "$alias_kind" = "original" ]; then
    echo "WARN: Recovering missing ${ORIG_AVCODEC} from verified ${APP_DIR}/avcodec_orig-61.dll" >&2
    cp -a "${APP_DIR}/avcodec_orig-61.dll" "${ORIG_AVCODEC}.tmp.$$"
    mv -f "${ORIG_AVCODEC}.tmp.$$" "$ORIG_AVCODEC"
  else
    echo "ERROR: ${APP_DIR}/avcodec-61.dll is already a bridge wrapper, and neither ${ORIG_AVCODEC} nor ${APP_DIR}/avcodec_orig-61.dll contains a verified original payload. Refusing to overwrite!" >&2
    exit 1
  fi
else
  echo "ERROR: ${APP_DIR}/avcodec-61.dll is not a valid FFmpeg 7.0 PE DLL (kind=${app_avc_kind})." >&2
  exit 1
fi

# Generate avcodec-61.def dynamically from the verified original DLL's export table
python3 - "$ORIG_AVCODEC" "${BUILD_DIR}/avcodec-61.def" <<'PY'
import pathlib, re, subprocess, sys

orig_dll, out_def = sys.argv[1], sys.argv[2]
out = subprocess.check_output(['objdump', '-p', orig_dll], text=True, errors='ignore')
bridged = {
    'avcodec_open2',
    'avcodec_close',
    'avcodec_is_open',
    'avcodec_send_packet',
    'avcodec_receive_frame',
    'avcodec_flush_buffers',
    'avcodec_free_context',
}
in_tbl = False
exports = []
for ln in out.splitlines():
    if '[Ordinal/Name Pointer] Table' in ln:
        in_tbl = True
        continue
    if in_tbl:
        if not ln.strip():
            if exports:
                break
            continue
        # Support both Binutils <=2.42 ('[   0] name') and 2.43+ ('[   0] +base[ 1] 0000 name')
        m = re.match(r'\s*\[\s*\d+\]\s+(?:\+base\[\s*\d+\]\s+[0-9a-fA-F]+\s+)?(\S+)\s*$', ln)
        if m:
            exports.append(m.group(1))
if not exports:
    raise SystemExit('Failed to parse exports from original avcodec-61.dll')
missing = sorted(bridged - set(exports))
if missing:
    raise SystemExit(f'Original avcodec-61.dll missing expected bridged exports: {missing}')
lines = ['LIBRARY avcodec-61.dll', 'EXPORTS']
for name in exports:
    if name in bridged:
        lines.append(f'    {name} = bridge_{name}')
    else:
        lines.append(f'    {name} = avcodec_orig-61.{name}')
pathlib.Path(out_def).write_text('\n'.join(lines) + '\n', encoding='utf-8')
print(f'Generated {out_def} with {len(exports)} exports ({len(bridged)} bridged)')
PY

# Compile both PE64 DLLs into build dir
uvx --from ziglang python-zig cc -target x86_64-windows-gnu -shared -O2 \
  "${BRIDGE_ROOT}/src/d3d11_dxvk_shim.c" \
  "${BRIDGE_ROOT}/src/d3d11.def" \
  -o "${BUILD_DIR}/d3d11.dll.new.$$"
mv -f "${BUILD_DIR}/d3d11.dll.new.$$" "${BUILD_DIR}/d3d11.dll"

uvx --from ziglang python-zig cc -target x86_64-windows-gnu -shared -O2 \
  -I"${FFINC}" \
  "${BRIDGE_ROOT}/src/avcodec_bridge.c" \
  "${BUILD_DIR}/avcodec-61.def" \
  -o "${BUILD_DIR}/avcodec-61.dll.new.$$"
mv -f "${BUILD_DIR}/avcodec-61.dll.new.$$" "${BUILD_DIR}/avcodec-61.dll"

# Stage all target replacements on the destination filesystems with rollback on failure
ROLLBACK_DIR="${BUILD_DIR}/rollback.$$"
mkdir -p "$ROLLBACK_DIR"
TARGETS=(
  "${SYS32}/dxgi.dll"
  "${SYS32}/d3d9.dll"
  "${SYS32}/d3d11_dxvk.dll"
  "${SYS32}/d3d11.dll"
  "${APP_DIR}/avcodec_orig-61.dll"
  "${APP_DIR}/avcodec-61.dll"
)
SOURCES=(
  "${DXVK_RESOLVED}/dxgi.dll"
  "${DXVK_RESOLVED}/d3d9.dll"
  "${DXVK_RESOLVED}/d3d11.dll"
  "${BUILD_DIR}/d3d11.dll"
  "${ORIG_AVCODEC}"
  "${BUILD_DIR}/avcodec-61.dll"
)

rollback_install() {
  local i dst bak existed restore_failed=0
  for i in "${!TARGETS[@]}"; do
    dst="${TARGETS[$i]}"
    rm -f "${dst}.staging.$$" || true
    if [ -f "${ROLLBACK_DIR}/${i}.existed" ]; then
      existed="$(cat "${ROLLBACK_DIR}/${i}.existed" 2>/dev/null || echo "")"
      bak="${ROLLBACK_DIR}/${i}.bak"
      if [ "$existed" = "1" ]; then
        if [ ! -f "$bak" ] || ! mv -f "$bak" "$dst"; then
          restore_failed=1
        fi
      elif [ "$existed" = "0" ]; then
        if ! rm -f "$dst"; then
          restore_failed=1
        fi
      fi
    fi
  done
  if [ "$restore_failed" -eq 0 ]; then
    rm -rf "$ROLLBACK_DIR"
  else
    echo "WARN: Partial rollback failure; preserved backup directory at ${ROLLBACK_DIR}" >&2
  fi
}
trap rollback_install ERR

for i in "${!TARGETS[@]}"; do
  dst="${TARGETS[$i]}"
  src="${SOURCES[$i]}"
  if [ -f "$dst" ]; then
    cp -a "$dst" "${ROLLBACK_DIR}/${i}.bak"
    echo "1" > "${ROLLBACK_DIR}/${i}.existed"
  else
    echo "0" > "${ROLLBACK_DIR}/${i}.existed"
  fi
  cp -a "$src" "${dst}.staging.$$"
  [ -s "${dst}.staging.$$" ]
done

for i in "${!TARGETS[@]}"; do
  dst="${TARGETS[$i]}"
  mv -f "${dst}.staging.$$" "$dst"
done

trap - ERR
rm -rf "$ROLLBACK_DIR"

# Write installation manifest atomically
{
  echo "dxvk_source=${DXVK_RESOLVED}"
  echo "orig_avcodec_sha256=$(sha256_of "$ORIG_AVCODEC")"
  echo "bridge_avcodec_sha256=$(sha256_of "${APP_DIR}/avcodec-61.dll")"
  echo "shim_d3d11_sha256=$(sha256_of "${SYS32}/d3d11.dll")"
  echo "dxvk_d3d11_sha256=$(sha256_of "${SYS32}/d3d11_dxvk.dll")"
} > "${MANIFEST_FILE}.tmp.$$"
mv -f "${MANIFEST_FILE}.tmp.$$" "$MANIFEST_FILE"

echo "Installed DXVK (${DXVK_RESOLVED}) + d3d11 shim into ${SYS32} and avcodec-61 bridge into ${APP_DIR}"
