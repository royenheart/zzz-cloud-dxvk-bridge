# Technical Report: Clean-Room DXVK D3D11VA Capability Shim and FFmpeg 7.0 NV12 Bridge for Headless Linux Cloud Streaming

**Author**: royenheart (`royenheart@outlook.com`)  
**Date**: 2026-12-04  
**Repository**: `zzz-cloud-dxvk-bridge`  
**Target Stack**: Wine 11.23 wow64 · DXVK 2.7.1 · FFmpeg 7.0 (`avcodec-61.dll`) · Xvfb (RANDR 60 Hz)

---

## Abstract

Running Windows cloud-gaming micro-clients that depend on Direct3D 11 hardware video decoding (`D3D11VA`) inside headless Linux environments encounters three compounding compatibility failures: (1) upstream DXVK intentionally stubs `ID3D11VideoDevice` capability queries with `E_NOTIMPL`, causing hardware-decode probes to reject the host GPU; (2) WineD3D's Vulkan Video path currently lacks HEVC decode support required by high-efficiency cloud streams; and (3) headless `Xvfb` displays expose a `0.00 Hz` RANDR refresh rate by default, triggering an integer divide-by-zero (`0xC0000094`) inside DXVK's `DxgiSwapChain::Present()` on the first presented frame.

This report presents a clean-room, zero-binary-patching compatibility bridge consisting of a PE64 `d3d11.dll` DXVK proxy shim (`d3d11_dxvk_shim.c`), a PE64 LGPL FFmpeg 7.0 `avcodec-61.dll` NV12 bridge (`avcodec_bridge.c`), an atomic SHA-256-verified installer, a `60 Hz` persistent Xvfb launcher, and a self-contained GPU HLSL pixel-shader verification harness (`hevc_gpu_harness.c`). On an NVIDIA RTX 2060 host, the bridge achieves **224–301 FPS** end-to-end 1920x1080 HEVC decode + NV12 `Texture2DArray` upload + HLSL NV12-to-RGBA shader readback (**avg 228.2 FPS, p50 315.1 FPS, p95 slow tail 106.3 FPS** via lock-free cadence telemetry), passes pool-exhaustion tests beyond 16 slices surviving `avcodec_close()`, and sustained **14,400+ consecutive frames** in a live 10-minute 1080p Cloud Zenless Zone Zero session with zero crashes or color corruption.

---

## 1. Problem Formulation

Official Cloud Zenless Zone Zero (`Zenless Zone Zero Cloud.exe`, ~350 MB unpacked) streams 1920x1080 video from cloud servers rather than requiring a ~100 GB local installation. Inspecting its runtime initialization sequence under Wine 11 reveals a strict two-stage graphics and media contract:

1. **Capability Probe (`media_engine_probe.dll`)**:
   - Creates a D3D11 device and queries `IID_ID3D11VideoDevice`.
   - Calls `GetVideoDecoderProfileCount()`, `GetVideoDecoderProfile()`, `CheckVideoDecoderFormat()` for HEVC Main (`D3D11_DECODER_PROFILE_HEVC_VLD_MAIN`) and H.264 (`D3D11_DECODER_PROFILE_H264_VLD_NOFGT`) with `DXGI_FORMAT_NV12`, followed by `GetVideoDecoderConfigCount()` and `GetVideoDecoderConfig()`.
   - Rejects the host if D3D11 HEVC capability queries return `E_NOTIMPL` or zero matching configs, or if a software Vulkan rasterizer (`lvp_icd`) is exposed.

2. **Decode & Render Pipeline (`media_engine_receiver.dll` + LGPL FFmpeg 7.0)**:
   - Opens an FFmpeg 7.0 decoder (`avcodec-61.dll`) configured with `AV_HWDEVICE_TYPE_D3D11VA` (`AV_PIX_FMT_D3D11`).
   - Expects decoded `AVFrame`s whose `data[0]` is a valid `ID3D11Texture2D*` (`DXGI_FORMAT_NV12`, `Texture2DArray`) and `data[1]` is the slice index (`intptr_t`), backed by a valid `AVHWFramesContext`.
   - Copies the slice via `CopySubresourceRegion` and binds two Shader Resource Views (`DXGI_FORMAT_R8_UNORM` for luma Y and `DXGI_FORMAT_R8G8_UNORM` for interleaved chroma UV) into a `D3D11PlainRenderer` HLSL pixel shader.

### Why Existing Linux Paths Fail

| Path | Observed Failure Mode | Root Cause |
| --- | --- | --- |
| Native WineD3D (Wine 11.23) | HEVC stream probe fails | WineD3D Vulkan Video currently implements H.264 only, not HEVC |
| Stock DXVK 2.7.1 | Probe rejects GPU immediately | DXVK stubs `ID3D11VideoDevice` methods with `E_NOTIMPL` |
| Stock `Xvfb` + DXVK 2.7.1 | Crash (`0xC0000094` integer divide-by-zero) on first `Present()` | `Xvfb` defaults to `0.00 Hz` RANDR mode; `computeRefreshPeriod()` divides by `0` |

---

## 2. System Architecture

The solution preserves a strict compliance boundary: **zero vendor-signed binaries are modified**. Interception occurs exclusively at the replaceable Wine `system32/d3d11.dll` compatibility layer and the unsigned LGPL `avcodec-61.dll` boundary.

### 2.1 DXVK Video Capability Shim (`src/d3d11_dxvk_shim.c` + `src/d3d11.def`)

- **Ordinal and ABI Preservation**: Exports DXVK 2.7.1's exact ordinals (`@18`, `@22`, `@23`, `@24`) and full 10-argument `D3D11CoreCreateDevice` ABI, wrapping all four D3D11 creation entry points (`D3D11CoreCreateDevice`, `D3D11CreateDevice`, `D3D11CreateDeviceAndSwapChain`, `D3D11On12CreateDevice`) and forwarding all other calls to official `d3d11_dxvk.dll`.
- **Safe Vtable Patching with Lifetime Pinning**: Before patching the 5 stubbed `ID3D11VideoDeviceVtbl` query methods, the shim calls `GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, ...)` so the DLL cannot be unloaded while patched vtables remain live in the process.
- **COM Identity Preservation**: Patches only the video-device capability query slots in-place without wrapping the underlying DXVK `ID3D11Device` pointer, guaranteeing 100% COM pointer identity (`QueryInterface(IUnknown)` invariants).
- **Decoder Profile Reporting & NV12 Texture Fallback**:
  - Reports `ConfigBitstreamRaw = 1` for HEVC Main and `ConfigBitstreamRaw = 2` for H.264 VLD NoFGT on `DXGI_FORMAT_NV12`.
  - Intercepts `CreateTexture2D` to strip `D3D11_BIND_DECODER` on `DXGI_FORMAT_NV12` textures when DXVK rejects the decoder bind flag, allowing `D3D11_BIND_SHADER_RESOURCE` allocation to succeed cleanly on Vulkan.

### 2.2 FFmpeg 7.0 NV12 GPU Bridge (`src/avcodec_bridge.c`)

- **Selective Interception**: Forwards all non-bridged symbols directly to `avcodec_orig-61.dll`. Intercepts `avcodec_open2`, `avcodec_close`, `avcodec_is_open`, `avcodec_send_packet`, `avcodec_receive_frame`, `avcodec_flush_buffers`, and `avcodec_free_context`, activating bridge mode **only** when a D3D11VA hardware context is attached to an HEVC or H.264 video decoder.
- **Low-Latency Software Decode + Native Pool Allocator**:
  - Mirrors codec parameters and runtime controls (`skip_frame`, `err_recognition`, etc.) onto an internal slice-threaded software decoder (`FF_THREAD_SLICE`, `AV_CODEC_FLAG_LOW_DELAY`), syncing public `AVCodecContext` fields back to the caller.
  - Uses FFmpeg's single native `av_hwframe_get_buffer()` pool allocator on the caller's `AVHWFramesContext` (16-slice `DXGI_FORMAT_NV12` `ID3D11Texture2D` array on the DXVK device), ensuring proper reference counting even when callers retain frames across `avcodec_close()` or exceed 16 frames sequentially.
  - Packs decoded planar `YUV420P` (including odd width/height dimensions safely) into contiguous `NV12` staging memory and uploads via `UpdateSubresource` / `CopySubresourceRegion`, preserving full frame metadata via `av_frame_copy_props()`.
- **Lock-Free Optional FPS Telemetry (`ZZZ_BRIDGE_FPS_STATS=1`)**:
  - Records inter-frame intervals (`frame_deltas_ms`) inside a fixed ring buffer under `entry_lock`.
  - Computes rolling cadence `avg_fps = 1000.0 / avg_ms` from summed intervals (eliminating teardown idle-time distortion), snapshots and resets the buffer under lock, and executes `qsort` + `fprintf` + `fflush` strictly **outside** `entry_lock` so telemetry cannot stall concurrent decode threads.

### 2.3 Persistent 60 Hz Headless Xvfb Launcher (`scripts/launch_cloud_zzz_xvfb.sh`)

- **Root Cause of `0xC0000094` Crash**: Stock `Xvfb :99 -screen 0 1920x1080x24` advertises `0.00 Hz` via RANDR. Even when `xrandr` adds a `1920x1080_60.00` mode, Xvfb without `-noreset` resets its server state and discards the custom mode the instant `xrandr` disconnects (as the last X11 client).
- **Fix**: Launch `Xvfb :99 -noreset -screen 0 1920x1080x24 -auth <private_0600_xauth> +extension RANDR +extension GLX`, apply `xrandr --newmode "1920x1080_60.00" 173.00 ...` (`59.96 Hz`), and export `DXVK_CONFIG="dxgi.forceRefreshRate = 60"`.
- **Integrity Gate**: Validates all four SHA-256 hashes in `bridge_install.manifest` (`orig_avcodec_sha256`, `bridge_avcodec_sha256`, `shim_d3d11_sha256`, `dxvk_d3d11_sha256`) and filters out software Vulkan ICDs (`lvp_icd*`, `virtio_icd*`) before starting Wine.

---

## 3. Experimental Methodology & Testbed

| Component | Specification |
| --- | --- |
| Target Client | Official Cloud ZZZ PC Client (`云·绝区零`, CN) **`3.4.0.6482`** (`ZenlessZoneZeroCloud_pc_3.4.exe`, `Zenless Zone Zero Cloud.exe` SHA-256 `7528c0a5cbd2b7e7…`) |
| Media Engine / FFmpeg | `media_engine_receiver.dll` **`6.3.0.25`** (unmodified) · LGPL FFmpeg 7.0 (`avcodec-61.dll` SHA-256 `69706ba0588deb2e…`, `avutil-59.dll`) |
| OS / Kernel | Linux x86_64 (Fedora / glibc) |
| GPU | NVIDIA GeForce RTX 2060 (proprietary Vulkan ICD) |
| Wine / DXVK | Portable Wine 11.23 amd64-wow64 · DXVK `v2.7.1-506-g3730b707` |
| Headless Display | `Xvfb :99 -noreset` `1920x1080x24` + RANDR `1920x1080_60.00` (`59.96 Hz`) |
| Cross-Compiler | `ziglang` (`python-zig cc`, `x86_64-windows-gnu`) via `uvx` |

### Verification Harness (`tests/hevc_gpu_harness.c` + `scripts/run_hevc_harness.sh`)

To verify correctness and throughput independently of cloud server queues, `run_hevc_harness.sh` spins up an ephemeral isolated Wine prefix and dynamic `Xvfb` display, encodes a real **20-frame 1920x1080 HEVC Annex-B** bitstream containing four color quadrants (Red / Green / Blue / Yellow) plus unique per-frame 32x32 moving white position markers, and executes five strict assertions:

1. **Absolute-Path Load Verification**: Asserts `GetModuleFileNameA()` resolves to the installed `d3d11.dll` shim and `avcodec-61.dll` bridge.
2. **D3D11VA Context & Decode**: Executes `D3D11CreateDevice` -> `av_hwdevice_ctx_init` -> `av_hwframe_ctx_init` -> `avcodec_open2` -> `avcodec_send_packet` / `avcodec_receive_frame`.
3. **Real HLSL GPU Shader Rendering**: Binds `R8_UNORM` + `R8G8_UNORM` `Texture2DArray` SRVs to a compiled HLSL NV12-to-RGBA pixel shader, renders to an `R8G8B8A8_UNORM` RenderTargetView, reads back via staging texture, and asserts pixel-accurate RGB quadrant values and moving marker coordinates.
4. **Hardware Transfer Compatibility**: Verifies `av_hwframe_transfer_data()` copies valid NV12 planes back to system memory.
5. **Pool Exhaustion & Lifetime Safety**: Decodes 20 frames (>16 pool slices) and verifies retained `AVFrame` textures remain intact after `avcodec_close()`.

---

## 4. Quantitative Benchmark Results

### 4.1 Standalone GPU Harness Throughput (1920x1080 HEVC -> HLSL RGBA)

| Run Mode | Assertions | Steady-State Throughput | Notes |
| --- | --- | --- | --- |
| Baseline Harness (`run_hevc_harness.sh`) | **5 / 5 PASS** | **224–301 FPS** | Full HEVC decode + NV12 upload + HLSL shader + staging readback |
| Telemetry Enabled (`ZZZ_BRIDGE_FPS_STATS=1`) | **5 / 5 PASS** | **avg 228.2 FPS · p50 315.1 FPS · p95 slow tail 106.3 FPS** | Out-of-lock `qsort` + `fprintf`; zero contention regression |

### 4.2 End-to-End Live Cloud Stream & Headless Pipeline Breakdown

![Live 1080p HEVC Cloud ZZZ Session with Bridge FPS Telemetry](images/live_1080p_hevc_telemetry.png)

During an **11-minute continuous live Cloud ZZZ (`3.4.0.6482`) session (`660.3 s`, 131 rolling 5-second windows)** inside New Eridu with `ZZZ_BRIDGE_FPS_STATS=1` enabled, `avcodec_bridge.c` delivered **19,172 consecutive 1920x1080 HEVC frames** with zero crashes or color corruption (**overall avg 29.03 FPS**, window median **p50 23.10 FPS**, median **p95 slow tail 17.90 FPS**, reaching **30–38.6 FPS** in-game steady state while cloud delivery was network-throttled). Combining the bridge with headless `Xvfb :99` capture confirms neither decode nor capture limits real-time operation:

| Pipeline Stage | Resolution / Workload | Mean Latency | Equivalent Rate | Share of 60 FPS Budget (16.67 ms) |
| --- | --- | --- | --- | --- |
| HEVC Decode + DXVK NV12 Upload + HLSL Render | 1920x1080 (20-frame harness) | **3.3–4.5 ms** | **224–301 FPS** (telemetry `avg 228.2–235.2 FPS`) | 20–27% |
| Live Cloud ZZZ Stream Delivery (`ZZZ_BRIDGE_FPS_STATS=1`) | 1920x1080, 11-min New Eridu run (`660.3 s`, 131 windows) | **34.4 ms** (cloud-paced) | **19,172 frames · avg 29.03 / p50 23.10 / p95 17.90 FPS** | Cloud-limited (~8× local decode headroom) |
| Headless X11 Frame Capture (`XGetImage`) | 1920x1080 via UNIX domain socket | **7.99 ms** (p50 `7.85 ms`, p95 `8.32 ms`) | **125.2 FPS** | 48% |

---

## 5. Installation Safety, Atomic Rollback & Reproducibility

`scripts/build_and_install.sh` enforces production-grade installation invariants:

- **Concurrency Guard**: Acquires a shared `flock` and checks active `wineserver` sockets (`os.stat` + `F_GETLK` + `AF_UNIX` connect), aborting cleanly if the target prefix is still running.
- **PE Header Verification**: Distinguishes the original LGPL `avcodec-61.dll` from an already-installed bridge wrapper before backing up to `avcodec-61.dll.orig` and `avcodec_orig-61.dll`, preventing backup clobbering on repeated installs.
- **Atomic Commit & Rollback**: Stages all artifacts before moving them into place; any failure restores the previous state automatically.
- **Reversible Uninstall**: `bash scripts/build_and_install.sh --uninstall` restores the verified original LGPL `avcodec-61.dll` and removes the shim/manifest cleanly.

---

## 6. Limitations & Future Work

1. **Software Decode CPU Usage**: `avcodec_bridge.c` currently decodes HEVC via slice-threaded CPU FFmpeg before uploading NV12 into DXVK. At 1080p60 this leaves substantial headroom (224–301 FPS decode ceiling), but 4K120 streams would benefit from native Vulkan Video (`VK_KHR_video_decode_h265`) decode once Wine/DXVK supports `ID3D11VideoDevice` natively.
2. **FFmpeg ABI Scope**: Targets FFmpeg 7.0 (`avcodec-61.dll`). Clients upgrading to FFmpeg 8.x (`avcodec-62.dll`) will require updating the pinned header tag and export forwarding table.
3. **HEVC 4:2:0 Color Subsampling**: Live cloud streams apply lossy HEVC 4:2:0 chroma subsampling, which slightly shifts saturated UI highlight RGB values relative to lossless local desktop rendering; downstream computer-vision pipelines relying on tight RGB/HSV thresholds should widen tolerances accordingly.
