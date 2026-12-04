# zzz-cloud-dxvk-bridge

A clean-room Linux compatibility-layer DLL bridge (`d3d11.dll` + `avcodec-61.dll`) and headless Xvfb launcher enabling the official Windows Cloud Zenless Zone Zero (`云·绝区零`) micro-client to decode and render 1920x1080 HEVC/H.264 streams under **Wine 11 + DXVK 2.7.1 + Xvfb**, without modifying any vendor-signed binaries.

For full architectural analysis, root-cause diagnostics, experimental methodology, and measured benchmarks, see the **[Technical Report](docs/TECHNICAL_REPORT.md)**.

## Why This Exists

1. **DXVK `ID3D11VideoDevice` stubbing**: The Cloud ZZZ streaming probe checks `ID3D11VideoDevice::CheckVideoDecoderFormat` for `HEVC Main` / `H.264` on `DXGI_FORMAT_NV12` before connecting, then decodes via LGPL FFmpeg 7.0 (`avcodec-61.dll`) into `AV_PIX_FMT_D3D11` NV12 textures consumed by an HLSL `Texture2DArray` (`R8_UNORM` + `R8G8_UNORM`) renderer. Upstream DXVK stubs `ID3D11VideoDevice` (`E_NOTIMPL`), while Wine 11 WineD3D currently lacks HEVC Vulkan Video decode.
2. **Headless Xvfb 0 Hz divide-by-zero in DXVK**: Default `Xvfb` reports a `0.00 Hz` RANDR mode, causing an integer divide-by-zero (`0xC0000094`) inside DXVK 2.7.1 `DxgiSwapChain::Present()` on the first frame unless a `60 Hz` RANDR mode is persisted via `Xvfb -noreset` + `xrandr` + `dxgi.forceRefreshRate = 60`.

## Architecture Overview

```text
Cloud ZZZ (Wine 11 wow64, unmodified vendor binaries)
  ├─► D3D11CreateDevice / D3D11CoreCreateDevice
  │     └─► src/d3d11_dxvk_shim.c (d3d11.dll, preserves DXVK 2.7.1 ordinals @18/@22/@23/@24)
  │           ├─► Forwards to official DXVK (d3d11_dxvk.dll)
  │           ├─► Self-pins & patches 5 stubbed ID3D11VideoDeviceVtbl capability queries
  │           └─► CreateTexture2D fallback stripping D3D11_BIND_DECODER on NV12
  │
  └─► LGPL FFmpeg 7.0 D3D11VA decode (avcodec-61.dll)
        └─► src/avcodec_bridge.c (forwards all other exports to avcodec_orig-61.dll)
              ├─► Intercepts D3D11VA HEVC/H.264 video decoders only
              ├─► Decodes in low-latency slice-threaded SW mode (FF_THREAD_SLICE, LOW_DELAY)
              ├─► Packs into NV12 (odd-dimension safe) & uploads to 16-slice DXVK Texture2DArray
              └─► Returns refcounted AV_PIX_FMT_D3D11 AVFrames (optional lock-free FPS stats)
```

## Tested Client & Stack Matrix

Verified end-to-end (live 1080p HEVC stream + 5/5 GPU HLSL harness) against the following exact versions:

| Component | Verified Version / Build | Notes |
| --- | --- | --- |
| Cloud ZZZ PC Client (`云·绝区零`, CN) | **`3.4.0.6482`** (`ZenlessZoneZeroCloud_pc_3.4.exe`) | `Zenless Zone Zero Cloud.exe` (`72,250,648` B, SHA-256 `7528c0a5cbd2b7e7…`) |
| Cloud Media Engine Receiver | **`6.3.0.25`** (`media_engine_receiver.dll`) | Unmodified vendor-signed binary |
| Bundled FFmpeg Decoder | **FFmpeg 7.0** (`avcodec-61.dll` / `avutil-59.dll`) | Original LGPL `avcodec-61.dll` (`3,722,240` B, SHA-256 `69706ba0588deb2e…`) |
| Wine Runner | **Wine 11.23** (`wine-11.23-amd64-wow64`) | Isolated wow64 prefix (`pfx-wine11`) |
| DXVK | **`v2.7.1-506-g3730b707`** (`x86_64-windows`) | Export ordinals `@18/@22/@23/@24` preserved |
| Headless X11 Server | `Xvfb` (`-noreset`, `1920x1080x24`, `59.96 Hz` RANDR) | Paired with `DXVK_CONFIG="dxgi.forceRefreshRate = 60"` |
| GPU / OS | NVIDIA GeForce RTX 2060 · Linux x86_64 | Proprietary Vulkan ICD (`lvp_icd` excluded) |

> **Version compatibility note**: Newer Cloud ZZZ minor updates that continue shipping FFmpeg 7.0 (`avcodec-61.dll`) and DXVK 2.7.x-compatible D3D11VA probing should work out of the box. If a future client upgrades FFmpeg's soname (e.g. `avcodec-62.dll`), the pinned FFmpeg header tag and export forwarding table in `src/avcodec_bridge.c` will need updating.

## Key Verified Benchmarks (1920x1080 HEVC)

![Live 1080p HEVC Cloud ZZZ Screenshot with Measured Telemetry](docs/images/live_1080p_hevc_telemetry.png)

Measured on Linux x86_64 with NVIDIA RTX 2060 (DXVK 2.7.1 / Vulkan) and Wine 11.23 wow64; full methodology and breakdown in [docs/TECHNICAL_REPORT.md](docs/TECHNICAL_REPORT.md):

| Benchmark | Workload | Measured Result |
| --- | --- | --- |
| End-to-End GPU Harness (`run_hevc_harness.sh`) | 20-frame 1080p HEVC Annex-B -> NV12 upload -> HLSL NV12->RGBA Pixel Shader -> RTV readback | **224–301 FPS** steady-state, pixel-accurate 4-quadrant colors, 5/5 assertions PASS |
| Lock-Free Bridge Telemetry (`ZZZ_BRIDGE_FPS_STATS=1`, Harness) | Per-frame receive cadence in `avcodec_bridge.c` (out-of-lock `qsort` + reporting) | **avg 228.2–235.2 FPS / p50 311.0–315.1 FPS / p95 slow tail 106.3–120.6 FPS** |
| Live Cloud ZZZ Stream (`Xvfb :99`, 60 Hz, 11 min) | Continuous 1080p HEVC New Eridu session (`660.3 s`, 131 × 5s cadence windows) | **19,172 frames delivered**, **avg 29.03 FPS / p50 23.10 / p95 tail 17.90** (in-game steady `30–38.6 FPS` under cloud-throttled network), zero crashes |
| X11 Frame Capture (`XGetImage` over UNIX socket) | 1920x1080 capture from `Xvfb :99` | **avg 7.99 ms / p50 7.85 ms / p95 8.32 ms (125.2 FPS)** |

## Prerequisites

- Unpacked official Cloud ZZZ PC client in `~/.local/share/zzz-cloud/app/` (override via `ZZZ_CLOUD_DIR`).
- Portable Wine 11 wow64 in `~/.local/share/zzz-cloud/` (override via `WINE11_DIR`) with an initialized Wine prefix at `~/.local/share/zzz-cloud/pfx-wine11` (`WINEPREFIX=~/.local/share/zzz-cloud/pfx-wine11 <wine> wineboot --init`, override via `ZZZ_CLOUD_WINEPREFIX`).
- Official DXVK `x86_64-windows` DLLs (`d3d11.dll`, `dxgi.dll`, `d3d9.dll`), auto-discovered from Bottles/Steam GE-Proton or passed via `DXVK_DIR`.
- Host tools: `uvx` (invokes `ziglang` `python-zig cc` for PE64 cross-compilation), `objdump`, `python3`, `curl` (fetches pinned FFmpeg `n7.0` headers once), `Xvfb`, `xrandr`, `xauth`, `mcookie`, and `ffmpeg` with `libx265` (for the verification harness).

## Quick Start

```bash
# 1. Cross-compile and atomically install the DXVK shim + FFmpeg 7.0 NV12 bridge
bash scripts/build_and_install.sh

# 2. Verify end-to-end 1080p HEVC decode -> NV12 GPU upload -> HLSL RGBA shader output
bash scripts/run_hevc_harness.sh

# 2b. Optional: enable lock-free rolling avg/p50/p95 cadence FPS stats
ZZZ_BRIDGE_FPS_STATS=1 bash scripts/run_hevc_harness.sh

# 3. Launch Cloud ZZZ inside isolated 1920x1080@60Hz Xvfb (:99) with private Xauthority
bash scripts/launch_cloud_zzz_xvfb.sh start
bash scripts/launch_cloud_zzz_xvfb.sh status
bash scripts/launch_cloud_zzz_xvfb.sh stop

# 4. Uninstall and restore the original LGPL avcodec-61.dll
bash scripts/build_and_install.sh --uninstall
```

## Security & Compliance Boundary

- **Zero modification of vendor-signed binaries**: Never modifies `Zenless Zone Zero Cloud.exe`, `media_engine_probe.dll`, `media_engine_receiver.dll`, or `GameSDKRuntime.dll`.
- **Atomic installation & SHA-256 verification**: `build_and_install.sh` serializes via `flock`, refuses to overwrite while `wineserver` is active, backs up `avcodec-61.dll`, rolls back on error, and writes a 4-artifact SHA-256 `bridge_install.manifest` verified by `launch_cloud_zzz_xvfb.sh` prior to every launch.
- **No anti-cheat or CAPTCHA bypass**: Pure graphics/video compatibility layer for Linux Wine/DXVK.

## Related Work

- Linux headless automation & hybrid CPU+CUDA OCR fork for OneDragon: [`royenheart/ZenlessZoneZero-OneDragon@feat/linux-cdp-headless`](https://github.com/royenheart/ZenlessZoneZero-OneDragon/tree/feat/linux-cdp-headless)

## License

MIT License (see [LICENSE](LICENSE)). Interoperates with user-provided DXVK (zlib) and FFmpeg 7.0 (LGPL).
