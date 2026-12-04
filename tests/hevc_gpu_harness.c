/*
 * End-to-end 1920x1080 HEVC -> D3D11VA bridge -> DXVK NV12 Texture2DArray ->
 * CopySubresourceRegion -> R8_UNORM + R8G8_UNORM TEXTURE2DARRAY SRV ->
 * HLSL NV12-to-RGBA Pixel Shader -> RenderTargetView -> Staging Readback harness.
 *
 * Also verifies:
 * - Installed DLL paths via GetModuleFileNameA (never build-directory copies)
 * - ID3D11VideoDevice CheckVideoDecoderFormat (HEVC=1, H264=1, AV1=0)
 * - avcodec_is_open(), repeated avcodec_open2() idempotency, EAGAIN frame unref
 * - Valid AVFrame.hw_frames_ctx via av_hwframe_transfer_data()
 * - Strict frame count (all access units decoded), dimensions, GPU sync, and >=30 FPS
 * - Retained-frame pool exhaustion (>16 held frames) surviving avcodec_close() teardown
 */

#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>

static const GUID kIID_ID3D11VideoDevice =
    {0x10ec4d5b, 0x975a, 0x4689, {0xb9, 0xe4, 0xd0, 0xaa, 0xc3, 0x0f, 0xe3, 0x33}};
static const GUID kProfile_HEVC_Main =
    {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
static const GUID kProfile_H264_VLD =
    {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID kProfile_AV1 =
    {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};

typedef struct ID3DBlobMinimal ID3DBlobMinimal;
typedef struct ID3DBlobMinimalVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ID3DBlobMinimal*, REFIID, void**);
    ULONG   (STDMETHODCALLTYPE *AddRef)(ID3DBlobMinimal*);
    ULONG   (STDMETHODCALLTYPE *Release)(ID3DBlobMinimal*);
    LPVOID  (STDMETHODCALLTYPE *GetBufferPointer)(ID3DBlobMinimal*);
    SIZE_T  (STDMETHODCALLTYPE *GetBufferSize)(ID3DBlobMinimal*);
} ID3DBlobMinimalVtbl;
struct ID3DBlobMinimal { const ID3DBlobMinimalVtbl *lpVtbl; };

typedef HRESULT (WINAPI *PFN_D3DCompile)(
    LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
    const void *pDefines, void *pInclude, LPCSTR pEntrypoint, LPCSTR pTarget,
    UINT Flags1, UINT Flags2, ID3DBlobMinimal **ppCode, ID3DBlobMinimal **ppErrorMsgs);

static const char kVS_HLSL[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    VSOut o;\n"
    "    float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
    "    o.pos = float4(p, 0.0, 1.0);\n"
    "    o.uv = float2((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5);\n"
    "    return o;\n"
    "}\n";

static const char kPS_HLSL[] =
    "Texture2DArray<float>  texY  : register(t0);\n"
    "Texture2DArray<float2> texUV : register(t1);\n"
    "SamplerState           samp  : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target {\n"
    "    float  y  = texY.Sample(samp, float3(i.uv, 0.0)).r;\n"
    "    float2 uv = texUV.Sample(samp, float3(i.uv, 0.0)).rg;\n"
    "    float yd = (y - 16.0 / 255.0) * (255.0 / 219.0);\n"
    "    float ud = (uv.x - 128.0 / 255.0) * (255.0 / 224.0);\n"
    "    float vd = (uv.y - 128.0 / 255.0) * (255.0 / 224.0);\n"
    "    float r = saturate(yd + 1.402 * vd);\n"
    "    float g = saturate(yd - 0.344136 * ud - 0.714136 * vd);\n"
    "    float b = saturate(yd + 1.772 * ud);\n"
    "    return float4(r, g, b, 1.0);\n"
    "}\n";

static int check_color(const char *label, int r, int g, int b, int er, int eg, int eb, int tol) {
    int ok = (abs(r - er) <= tol) && (abs(g - eg) <= tol) && (abs(b - eb) <= tol);
    printf("  [%s] GPU-Shaded RGB=(%d,%d,%d) expected=(%d,%d,%d) -> %s\n",
           label, r, g, b, er, eg, eb, ok ? "PASS" : "FAIL");
    return ok;
}

static int normalize_and_assert_module_path(HMODULE mod, const char *expected_path, const char *label) {
    char actual[MAX_PATH];
    DWORD n = GetModuleFileNameA(mod, actual, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        fprintf(stderr, "GetModuleFileNameA(%s) failed\n", label);
        return 0;
    }
    char norm_exp[MAX_PATH];
    DWORD m = GetFullPathNameA(expected_path, MAX_PATH, norm_exp, NULL);
    if (m == 0 || m >= MAX_PATH) {
        fprintf(stderr, "GetFullPathNameA(%s=%s) failed\n", label, expected_path);
        return 0;
    }
    if (_stricmp(actual, norm_exp) != 0) {
        fprintf(stderr, "MODULE PATH MISMATCH (%s): loaded=%s expected=%s\n", label, actual, norm_exp);
        return 0;
    }
    printf("  Verified installed %s: %s\n", label, actual);
    return 1;
}

static uint8_t* read_all_file(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_size = (size_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <hevc_annexb_path> <d3d11_dll_path> <avcodec_dll_path> <avutil_dll_path>\n",
                argv[0]);
        return 2;
    }

    /* Add the installed app directory to the DLL search path so PE export forwarders
       (avcodec-61.dll -> avcodec_orig-61.dll) resolve cleanly without copying build DLLs. */
    char app_dir[MAX_PATH];
    if (GetFullPathNameA(argv[3], MAX_PATH, app_dir, NULL) > 0) {
        char *slash = strrchr(app_dir, '\\');
        if (slash) {
            *slash = '\0';
            SetDllDirectoryA(app_dir);
        }
    }

    HMODULE h_d3d11 = LoadLibraryExA(argv[2], NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE h_avc = LoadLibraryExA(argv[3], NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE h_avu = LoadLibraryExA(argv[4], NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE h_d3dc = LoadLibraryA("d3dcompiler_47.dll");
    if (!h_d3d11 || !h_avc || !h_avu || !h_d3dc) {
        fprintf(stderr, "LoadLibrary failed: d3d11=%p avc=%p avu=%p d3dcompiler=%p\n",
                h_d3d11, h_avc, h_avu, h_d3dc);
        return 1;
    }

    if (!normalize_and_assert_module_path(h_d3d11, argv[2], "d3d11.dll") ||
        !normalize_and_assert_module_path(h_avc, argv[3], "avcodec-61.dll") ||
        !normalize_and_assert_module_path(h_avu, argv[4], "avutil-59.dll")) {
        return 1;
    }

    typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(
        IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
        ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    PFN_D3D11CreateDevice pD3D11CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(h_d3d11, "D3D11CreateDevice");
    PFN_D3DCompile pD3DCompile = (PFN_D3DCompile)GetProcAddress(h_d3dc, "D3DCompile");

    typedef const AVCodec* (*PFN_find)(enum AVCodecID);
    typedef AVCodecContext* (*PFN_alloc_ctx)(const AVCodec*);
    typedef int (*PFN_open2)(AVCodecContext*, const AVCodec*, AVDictionary**);
    typedef int (*PFN_close)(AVCodecContext*);
    typedef int (*PFN_is_open)(AVCodecContext*);
    typedef int (*PFN_send)(AVCodecContext*, const AVPacket*);
    typedef int (*PFN_recv)(AVCodecContext*, AVFrame*);
    typedef void (*PFN_free_ctx)(AVCodecContext**);
    typedef AVPacket* (*PFN_pkt_alloc)(void);
    typedef void (*PFN_pkt_free)(AVPacket**);

    typedef AVBufferRef* (*PFN_hwdev_alloc)(enum AVHWDeviceType);
    typedef int (*PFN_hwdev_init)(AVBufferRef*);
    typedef AVBufferRef* (*PFN_hwfrm_alloc)(AVBufferRef*);
    typedef int (*PFN_hwfrm_init)(AVBufferRef*);
    typedef int (*PFN_hwfrm_xfer)(AVFrame*, const AVFrame*, int);
    typedef AVBufferRef* (*PFN_buf_ref)(AVBufferRef*);
    typedef void (*PFN_buf_unref)(AVBufferRef**);
    typedef AVFrame* (*PFN_frm_alloc)(void);
    typedef void (*PFN_frm_free)(AVFrame**);
    typedef void (*PFN_frm_unref)(AVFrame*);

    PFN_find p_find = (PFN_find)GetProcAddress(h_avc, "avcodec_find_decoder");
    PFN_alloc_ctx p_alloc_ctx = (PFN_alloc_ctx)GetProcAddress(h_avc, "avcodec_alloc_context3");
    PFN_open2 p_open2 = (PFN_open2)GetProcAddress(h_avc, "avcodec_open2");
    PFN_close p_close = (PFN_close)GetProcAddress(h_avc, "avcodec_close");
    PFN_is_open p_is_open = (PFN_is_open)GetProcAddress(h_avc, "avcodec_is_open");
    PFN_send p_send = (PFN_send)GetProcAddress(h_avc, "avcodec_send_packet");
    PFN_recv p_recv = (PFN_recv)GetProcAddress(h_avc, "avcodec_receive_frame");
    PFN_free_ctx p_free_ctx = (PFN_free_ctx)GetProcAddress(h_avc, "avcodec_free_context");
    PFN_pkt_alloc p_pkt_alloc = (PFN_pkt_alloc)GetProcAddress(h_avc, "av_packet_alloc");
    PFN_pkt_free p_pkt_free = (PFN_pkt_free)GetProcAddress(h_avc, "av_packet_free");

    PFN_hwdev_alloc p_hwdev_alloc = (PFN_hwdev_alloc)GetProcAddress(h_avu, "av_hwdevice_ctx_alloc");
    PFN_hwdev_init p_hwdev_init = (PFN_hwdev_init)GetProcAddress(h_avu, "av_hwdevice_ctx_init");
    PFN_hwfrm_alloc p_hwfrm_alloc = (PFN_hwfrm_alloc)GetProcAddress(h_avu, "av_hwframe_ctx_alloc");
    PFN_hwfrm_init p_hwfrm_init = (PFN_hwfrm_init)GetProcAddress(h_avu, "av_hwframe_ctx_init");
    PFN_hwfrm_xfer p_hwfrm_xfer = (PFN_hwfrm_xfer)GetProcAddress(h_avu, "av_hwframe_transfer_data");
    PFN_buf_ref p_buf_ref = (PFN_buf_ref)GetProcAddress(h_avu, "av_buffer_ref");
    PFN_buf_unref p_buf_unref = (PFN_buf_unref)GetProcAddress(h_avu, "av_buffer_unref");
    PFN_frm_alloc p_frm_alloc = (PFN_frm_alloc)GetProcAddress(h_avu, "av_frame_alloc");
    PFN_frm_free p_frm_free = (PFN_frm_free)GetProcAddress(h_avu, "av_frame_free");
    PFN_frm_unref p_frm_unref = (PFN_frm_unref)GetProcAddress(h_avu, "av_frame_unref");

    if (!pD3D11CreateDevice || !pD3DCompile || !p_find || !p_alloc_ctx || !p_open2 ||
        !p_close || !p_is_open || !p_send || !p_recv || !p_free_ctx || !p_pkt_alloc ||
        !p_pkt_free || !p_hwdev_alloc || !p_hwdev_init || !p_hwfrm_alloc || !p_hwfrm_init ||
        !p_hwfrm_xfer || !p_buf_ref || !p_buf_unref || !p_frm_alloc || !p_frm_free || !p_frm_unref) {
        fprintf(stderr, "Missing required symbol: d3d11=%p d3dc=%p find=%p alloc=%p open2=%p close=%p is_open=%p send=%p recv=%p free=%p pkt_a=%p pkt_f=%p hwdev_a=%p hwdev_i=%p hwfrm_a=%p hwfrm_i=%p xfer=%p\n",
                pD3D11CreateDevice, pD3DCompile, p_find, p_alloc_ctx, p_open2, p_close, p_is_open,
                p_send, p_recv, p_free_ctx, p_pkt_alloc, p_pkt_free, p_hwdev_alloc, p_hwdev_init,
                p_hwfrm_alloc, p_hwfrm_init, p_hwfrm_xfer);
        return 1;
    }

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    HRESULT hr = pD3D11CreateDevice(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        &fl, 1, D3D11_SDK_VERSION, &dev, NULL, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        fprintf(stderr, "D3D11CreateDevice failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    ID3D11VideoDevice *vdev = NULL;
    hr = ID3D11Device_QueryInterface(dev, &kIID_ID3D11VideoDevice, (void **)&vdev);
    if (FAILED(hr) || !vdev) {
        fprintf(stderr, "QI ID3D11VideoDevice failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    BOOL hevc_ok = FALSE, h264_ok = FALSE, av1_ok = TRUE;
    hr = ID3D11VideoDevice_CheckVideoDecoderFormat(vdev, &kProfile_HEVC_Main, DXGI_FORMAT_NV12, &hevc_ok);
    if (FAILED(hr) || !hevc_ok) {
        fprintf(stderr, "CheckVideoDecoderFormat(HEVC, NV12) failed: hr=0x%08lx ok=%d\n", (unsigned long)hr, hevc_ok);
        return 1;
    }
    hr = ID3D11VideoDevice_CheckVideoDecoderFormat(vdev, &kProfile_H264_VLD, DXGI_FORMAT_NV12, &h264_ok);
    if (FAILED(hr) || !h264_ok) {
        fprintf(stderr, "CheckVideoDecoderFormat(H264, NV12) failed: hr=0x%08lx ok=%d\n", (unsigned long)hr, h264_ok);
        return 1;
    }
    hr = ID3D11VideoDevice_CheckVideoDecoderFormat(vdev, &kProfile_AV1, DXGI_FORMAT_NV12, &av1_ok);
    if (FAILED(hr) || av1_ok) {
        fprintf(stderr, "CheckVideoDecoderFormat(AV1, NV12) should be FALSE: hr=0x%08lx ok=%d\n", (unsigned long)hr, av1_ok);
        return 1;
    }
    /* Verify ID3D11VideoDevice::GetVideoDecoderConfig returns ConfigBitstreamRaw=1 (HEVC) and 2 (H.264) */
    D3D11_VIDEO_DECODER_DESC vdesc;
    memset(&vdesc, 0, sizeof(vdesc));
    vdesc.Guid = kProfile_HEVC_Main;
    vdesc.SampleWidth = 1920;
    vdesc.SampleHeight = 1080;
    vdesc.OutputFormat = DXGI_FORMAT_NV12;
    D3D11_VIDEO_DECODER_CONFIG vcfg;
    hr = ID3D11VideoDevice_GetVideoDecoderConfig(vdev, &vdesc, 0, &vcfg);
    if (FAILED(hr) || vcfg.ConfigBitstreamRaw != 1) {
        fprintf(stderr, "GetVideoDecoderConfig(HEVC) invalid: hr=0x%08lx raw=%u\n",
                (unsigned long)hr, vcfg.ConfigBitstreamRaw);
        return 1;
    }
    vdesc.Guid = kProfile_H264_VLD;
    hr = ID3D11VideoDevice_GetVideoDecoderConfig(vdev, &vdesc, 0, &vcfg);
    if (FAILED(hr) || vcfg.ConfigBitstreamRaw != 2) {
        fprintf(stderr, "GetVideoDecoderConfig(H264) invalid: hr=0x%08lx raw=%u\n",
                (unsigned long)hr, vcfg.ConfigBitstreamRaw);
        return 1;
    }
    printf("STEP 1 PASS: ID3D11VideoDevice CheckVideoDecoderFormat HEVC=1(raw=1) H264=1(raw=2) AV1=0\n");

    AVBufferRef *hwdev_ref = p_hwdev_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    AVHWDeviceContext *hwdev = (AVHWDeviceContext *)hwdev_ref->data;
    AVD3D11VADeviceContext *d3d_hw = (AVD3D11VADeviceContext *)hwdev->hwctx;
    d3d_hw->device = dev;
    d3d_hw->device_context = ctx;
    ID3D11Device_AddRef(dev);
    ID3D11DeviceContext_AddRef(ctx);
    if (p_hwdev_init(hwdev_ref) < 0) {
        fprintf(stderr, "av_hwdevice_ctx_init failed\n");
        return 1;
    }

    AVBufferRef *hwfrm_ref = p_hwfrm_alloc(hwdev_ref);
    AVHWFramesContext *hwfrm = (AVHWFramesContext *)hwfrm_ref->data;
    hwfrm->format = AV_PIX_FMT_D3D11;
    hwfrm->sw_format = AV_PIX_FMT_NV12;
    hwfrm->width = 1920;
    hwfrm->height = 1080;
    hwfrm->initial_pool_size = 17;
    AVD3D11VAFramesContext *d3d_frm = (AVD3D11VAFramesContext *)hwfrm->hwctx;
    d3d_frm->BindFlags = D3D11_BIND_DECODER;
    if (p_hwfrm_init(hwfrm_ref) < 0) {
        fprintf(stderr, "av_hwframe_ctx_init failed\n");
        return 1;
    }

    const AVCodec *codec = p_find(AV_CODEC_ID_HEVC);
    AVCodecContext *cctx = p_alloc_ctx(codec);
    cctx->width = 1920;
    cctx->height = 1080;
    cctx->hw_device_ctx = p_buf_ref(hwdev_ref);
    if (p_open2(cctx, codec, NULL) < 0) {
        fprintf(stderr, "avcodec_open2(HEVC) failed\n");
        return 1;
    }
    if (!p_is_open(cctx)) {
        fprintf(stderr, "avcodec_is_open() returned 0 after open!\n");
        return 1;
    }
    if (p_open2(cctx, codec, NULL) != 0) {
        fprintf(stderr, "Repeated avcodec_open2() was not idempotent!\n");
        return 1;
    }
    /* Verify EAGAIN unrefs caller's previous output frame */
    AVFrame *eagain_chk = p_frm_alloc();
    eagain_chk->width = 123;
    eagain_chk->pts = 999;
    int eret = p_recv(cctx, eagain_chk);
    if (eret != AVERROR(EAGAIN) || eagain_chk->width != 0) {
        fprintf(stderr, "EAGAIN receive failed to unref frame: ret=%d width=%d\n", eret, eagain_chk->width);
        return 1;
    }
    p_frm_free(&eagain_chk);
    printf("STEP 2 PASS: hwdevice/hwframe init + avcodec_is_open + idempotent open2 + EAGAIN unref\n");

    /* Renderer-owned 1x1 NV12 texture + R8_UNORM / R8G8_UNORM TEXTURE2DARRAY SRVs (exact D3D11PlainRenderer contract) */
    D3D11_TEXTURE2D_DESC rdesc;
    memset(&rdesc, 0, sizeof(rdesc));
    rdesc.Width = 1920;
    rdesc.Height = 1080;
    rdesc.MipLevels = 1;
    rdesc.ArraySize = 1;
    rdesc.Format = DXGI_FORMAT_NV12;
    rdesc.SampleDesc.Count = 1;
    rdesc.Usage = D3D11_USAGE_DEFAULT;
    rdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *render_nv12 = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &rdesc, NULL, &render_nv12);
    if (FAILED(hr) || !render_nv12) {
        fprintf(stderr, "CreateTexture2D(renderer NV12) failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_y_desc;
    memset(&srv_y_desc, 0, sizeof(srv_y_desc));
    srv_y_desc.Format = DXGI_FORMAT_R8_UNORM;
    srv_y_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    srv_y_desc.Texture2DArray.MipLevels = 1;
    srv_y_desc.Texture2DArray.ArraySize = 1;
    ID3D11ShaderResourceView *srv_y = NULL;
    hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)render_nv12, &srv_y_desc, &srv_y);
    if (FAILED(hr) || !srv_y) {
        fprintf(stderr, "CreateShaderResourceView(R8_UNORM TEXTURE2DARRAY) failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_uv_desc = srv_y_desc;
    srv_uv_desc.Format = DXGI_FORMAT_R8G8_UNORM;
    ID3D11ShaderResourceView *srv_uv = NULL;
    hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)render_nv12, &srv_uv_desc, &srv_uv);
    if (FAILED(hr) || !srv_uv) {
        fprintf(stderr, "CreateShaderResourceView(R8G8_UNORM TEXTURE2DARRAY) failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    /* Real GPU RenderTargetView + HLSL NV12 Texture2DArray -> RGBA Pixel Shader */
    D3D11_TEXTURE2D_DESC rt_desc;
    memset(&rt_desc, 0, sizeof(rt_desc));
    rt_desc.Width = 1920;
    rt_desc.Height = 1080;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rgba_rt = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &rt_desc, NULL, &rgba_rt);
    if (FAILED(hr) || !rgba_rt) {
        fprintf(stderr, "CreateTexture2D(RGBA RT) failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }
    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rgba_rt, NULL, &rtv);
    if (FAILED(hr) || !rtv) {
        fprintf(stderr, "CreateRenderTargetView failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    D3D11_TEXTURE2D_DESC stage_desc = rt_desc;
    stage_desc.Usage = D3D11_USAGE_STAGING;
    stage_desc.BindFlags = 0;
    stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *rgba_stage = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &stage_desc, NULL, &rgba_stage);
    if (FAILED(hr) || !rgba_stage) {
        fprintf(stderr, "CreateTexture2D(RGBA staging) failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    ID3DBlobMinimal *vs_blob = NULL, *ps_blob = NULL, *err_blob = NULL;
    hr = pD3DCompile(kVS_HLSL, sizeof(kVS_HLSL) - 1, "vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vs_blob, &err_blob);
    if (FAILED(hr) || !vs_blob) {
        fprintf(stderr, "D3DCompile VS failed: 0x%08lx (%s)\n", (unsigned long)hr,
                err_blob ? (const char *)err_blob->lpVtbl->GetBufferPointer(err_blob) : "no msg");
        return 1;
    }
    if (err_blob) { err_blob->lpVtbl->Release(err_blob); err_blob = NULL; }
    hr = pD3DCompile(kPS_HLSL, sizeof(kPS_HLSL) - 1, "ps", NULL, NULL, "main", "ps_5_0", 0, 0, &ps_blob, &err_blob);
    if (FAILED(hr) || !ps_blob) {
        fprintf(stderr, "D3DCompile PS failed: 0x%08lx (%s)\n", (unsigned long)hr,
                err_blob ? (const char *)err_blob->lpVtbl->GetBufferPointer(err_blob) : "no msg");
        return 1;
    }
    if (err_blob) { err_blob->lpVtbl->Release(err_blob); err_blob = NULL; }

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    hr = ID3D11Device_CreateVertexShader(dev, vs_blob->lpVtbl->GetBufferPointer(vs_blob),
                                         vs_blob->lpVtbl->GetBufferSize(vs_blob), NULL, &vs);
    if (FAILED(hr) || !vs) { fprintf(stderr, "CreateVertexShader failed: 0x%08lx\n", (unsigned long)hr); return 1; }
    hr = ID3D11Device_CreatePixelShader(dev, ps_blob->lpVtbl->GetBufferPointer(ps_blob),
                                        ps_blob->lpVtbl->GetBufferSize(ps_blob), NULL, &ps);
    if (FAILED(hr) || !ps) { fprintf(stderr, "CreatePixelShader failed: 0x%08lx\n", (unsigned long)hr); return 1; }
    vs_blob->lpVtbl->Release(vs_blob);
    ps_blob->lpVtbl->Release(ps_blob);

    D3D11_SAMPLER_DESC sdesc;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sdesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    ID3D11SamplerState *sampler = NULL;
    hr = ID3D11Device_CreateSamplerState(dev, &sdesc, &sampler);
    if (FAILED(hr) || !sampler) { fprintf(stderr, "CreateSamplerState failed: 0x%08lx\n", (unsigned long)hr); return 1; }

    D3D11_VIEWPORT vp = {0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f};
    ID3D11ShaderResourceView *srvs[2] = {srv_y, srv_uv};
    printf("STEP 3 PASS: NV12 TEXTURE2DARRAY SRVs + HLSL NV12->RGBA pixel shader pipeline created\n");

    size_t bs_len = 0;
    uint8_t *bs = read_all_file(argv[1], &bs_len);
    if (!bs) {
        fprintf(stderr, "Failed to read HEVC bitstream: %s\n", argv[1]);
        return 1;
    }

    size_t au_starts[256];
    int au_count = 0;
    for (size_t i = 0; i + 5 < bs_len && au_count < 255; ++i) {
        if (bs[i] == 0x00 && bs[i + 1] == 0x00 && bs[i + 2] == 0x00 && bs[i + 3] == 0x01 &&
            ((bs[i + 4] >> 1) & 0x3F) == 35) {
            au_starts[au_count++] = i;
        }
    }
    if (au_count != 20) {
        fprintf(stderr, "Expected exactly 20 HEVC AUD access units, found %d\n", au_count);
        return 1;
    }
    au_starts[au_count] = bs_len;

    LARGE_INTEGER freq, t_warm = {0}, t_end = {0};
    QueryPerformanceFrequency(&freq);

    AVPacket *pkt = p_pkt_alloc();
    AVFrame *frm = p_frm_alloc();
    AVFrame *prev_frm = p_frm_alloc(); /* Hold previous frame during decode (ping-pong slice reuse) */
    int decoded = 0;
    int measured_frames = 0;
    int saw_nonzero_slice = 0;
    int color_verified = 0;
    int hw_xfer_verified = 0;

    for (int pass = 0; pass <= au_count; ++pass) {
        int sret;
        if (pass < au_count) {
            pkt->data = bs + au_starts[pass];
            pkt->size = (int)(au_starts[pass + 1] - au_starts[pass]);
            pkt->pts = pass;
            sret = p_send(cctx, pkt);
        } else {
            sret = p_send(cctx, NULL);
        }
        if (sret < 0 && !(pass == au_count && sret == AVERROR_EOF)) {
            fprintf(stderr, "avcodec_send_packet[%d] failed: %d\n", pass, sret);
            return 1;
        }
        while (1) {
            int rret = p_recv(cctx, frm);
            if (pass < au_count && rret == AVERROR(EAGAIN)) break;
            if (pass == au_count && rret == AVERROR_EOF) break;
            if (rret < 0) {
                fprintf(stderr, "avcodec_receive_frame unexpected error (pass=%d): %d\n", pass, rret);
                return 1;
            }
            if (frm->format != AV_PIX_FMT_D3D11 || !frm->data[0] || !frm->hw_frames_ctx ||
                frm->width != 1920 || frm->height != 1080) {
                fprintf(stderr, "Invalid decoded frame: fmt=%d %dx%d data0=%p hw_frames_ctx=%p\n",
                        frm->format, frm->width, frm->height, frm->data[0], frm->hw_frames_ctx);
                return 1;
            }
            if (cctx->codec_type != AVMEDIA_TYPE_VIDEO || cctx->width != 1920 || cctx->height != 1080) {
                fprintf(stderr, "Public AVCodecContext state stale: type=%d %dx%d\n",
                        cctx->codec_type, cctx->width, cctx->height);
                return 1;
            }
            ID3D11Texture2D *src_tex = (ID3D11Texture2D *)frm->data[0];
            UINT slice_idx = (UINT)(intptr_t)frm->data[1];
            if (slice_idx > 0) saw_nonzero_slice = 1;

            /* Exact D3D11PlainRenderer GPU path: CopySubresourceRegion -> bind SRVs -> Draw NV12->RGBA PS */
            ID3D11DeviceContext_CopySubresourceRegion(
                ctx, (ID3D11Resource *)render_nv12, 0, 0, 0, 0, (ID3D11Resource *)src_tex, slice_idx, NULL);
            ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
            ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
            ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
            ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
            ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
            ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &sampler);
            ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, srvs);
            ID3D11DeviceContext_Draw(ctx, 3, 0);
            ID3D11ShaderResourceView *null_srvs[2] = {NULL, NULL};
            ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, null_srvs);

            if (decoded == 2) {
                /* Read back GPU-shaded RGBA render target and verify all 4 quadrants */
                ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)rgba_stage, (ID3D11Resource *)rgba_rt);
                D3D11_MAPPED_SUBRESOURCE mapped;
                hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)rgba_stage, 0, D3D11_MAP_READ, 0, &mapped);
                if (FAILED(hr)) {
                    fprintf(stderr, "Map RGBA staging failed: 0x%08lx\n", (unsigned long)hr);
                    return 1;
                }
                const uint8_t *base = (const uint8_t *)mapped.pData;
                UINT pitch = mapped.RowPitch;
                int pts[4][2] = {{480, 270}, {1440, 270}, {480, 810}, {1440, 810}};
                int exp[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}};
                const char *names[4] = {"TopLeft-Red", "TopRight-Green", "BotLeft-Blue", "BotRight-Yellow"};
                int all_ok = 1;
                for (int q = 0; q < 4; ++q) {
                    const uint8_t *px = base + (size_t)pts[q][1] * pitch + (size_t)pts[q][0] * 4;
                    if (!check_color(names[q], px[0], px[1], px[2], exp[q][0], exp[q][1], exp[q][2], 25)) all_ok = 0;
                }
                ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)rgba_stage, 0);
                if (!all_ok) return 1;
                color_verified = 1;

                /* Verify standard FFmpeg av_hwframe_transfer_data() works via frame->hw_frames_ctx */
                AVFrame *sw_xfer = p_frm_alloc();
                int xret = p_hwfrm_xfer(sw_xfer, frm, 0);
                if (xret < 0 || sw_xfer->format != AV_PIX_FMT_NV12 || sw_xfer->width != 1920 || sw_xfer->height != 1080) {
                    fprintf(stderr, "av_hwframe_transfer_data failed: ret=%d fmt=%d %dx%d\n",
                            xret, sw_xfer->format, sw_xfer->width, sw_xfer->height);
                    return 1;
                }
                p_frm_free(&sw_xfer);
                hw_xfer_verified = 1;

                /* Start steady-state throughput timer after warmup & validation readback */
                QueryPerformanceCounter(&t_warm);
            } else if (decoded > 2) {
                measured_frames++;
            }

            decoded++;
            /* Swap prev_frm and frm so the previously decoded slice stays held during the next decode */
            p_frm_unref(prev_frm);
            AVFrame *tmp = prev_frm;
            prev_frm = frm;
            frm = tmp;
        }
    }
    p_frm_free(&prev_frm);

    /* Synchronize final GPU render completion before stopping timer */
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)rgba_stage, (ID3D11Resource *)rgba_rt);
    D3D11_MAPPED_SUBRESOURCE sync_map;
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)rgba_stage, 0, D3D11_MAP_READ, 0, &sync_map);
    if (FAILED(hr)) { fprintf(stderr, "Final GPU sync map failed: 0x%08lx\n", (unsigned long)hr); return 1; }
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)rgba_stage, 0);
    QueryPerformanceCounter(&t_end);

    double elapsed = (double)(t_end.QuadPart - t_warm.QuadPart) / (double)freq.QuadPart;
    double fps = elapsed > 0.0 ? (measured_frames / elapsed) : 0.0;
    printf("STEP 4 PASS: Decoded & GPU-shaded %d/20 1080p HEVC frames (steady-state %d frames in %.3fs = %.1f FPS), nonzero_slice=%d, color_verified=%d, hw_xfer=%d\n",
           decoded, measured_frames, elapsed, fps, saw_nonzero_slice, color_verified, hw_xfer_verified);

    if (decoded != 20 || !saw_nonzero_slice || !color_verified || !hw_xfer_verified || fps < 30.0) {
        fprintf(stderr, "STEP 4 ASSERTION FAILED: decoded=%d/20 fps=%.1f nonzero=%d color=%d xfer=%d\n",
                decoded, fps, saw_nonzero_slice, color_verified, hw_xfer_verified);
        return 1;
    }

    /* STEP 5: Pool exhaustion (>16 simultaneously retained frames) + unique (tex, slice) + per-frame content check after avcodec_close */
    p_close(cctx);
    if (p_is_open(cctx) != 0) {
        fprintf(stderr, "avcodec_is_open() should be 0 after avcodec_close()!\n");
        return 1;
    }
    p_free_ctx(&cctx);

    AVCodecContext *cctx2 = p_alloc_ctx(codec);
    cctx2->width = 1920;
    cctx2->height = 1080;
    cctx2->hw_device_ctx = p_buf_ref(hwdev_ref);
    if (p_open2(cctx2, codec, NULL) < 0) {
        fprintf(stderr, "Second avcodec_open2 failed\n");
        return 1;
    }

    AVFrame *retained[20];
    int held = 0;
    for (int i = 0; i < 20; ++i) retained[i] = p_frm_alloc();
    for (int pass = 0; pass <= au_count; ++pass) {
        int sret;
        if (pass < au_count) {
            pkt->data = bs + au_starts[pass];
            pkt->size = (int)(au_starts[pass + 1] - au_starts[pass]);
            pkt->pts = pass;
            sret = p_send(cctx2, pkt);
        } else {
            sret = p_send(cctx2, NULL);
        }
        if (sret < 0 && !(pass == au_count && sret == AVERROR_EOF)) {
            fprintf(stderr, "pass2 send[%d] failed: %d\n", pass, sret);
            return 1;
        }
        while (1) {
            AVFrame *dst_slot = (held < 20) ? retained[held] : frm;
            int rret = p_recv(cctx2, dst_slot);
            if (pass < au_count && rret == AVERROR(EAGAIN)) break;
            if (pass == au_count && rret == AVERROR_EOF) break;
            if (rret < 0) { fprintf(stderr, "pass2 recv[%d] failed: %d\n", pass, rret); return 1; }
            if (held >= 20) {
                fprintf(stderr, "pass2 received more than 20 frames\n");
                return 1;
            }
            held++;
        }
    }
    if (held != 20) {
        fprintf(stderr, "Expected 20 retained frames for pool exhaustion test, got %d\n", held);
        return 1;
    }
    /* Assert all 20 retained frames hold pairwise-unique (texture, slice) pairs */
    for (int i = 0; i < held; ++i) {
        for (int j = i + 1; j < held; ++j) {
            if (retained[i]->data[0] == retained[j]->data[0] && retained[i]->data[1] == retained[j]->data[1]) {
                fprintf(stderr, "SLICE ALIASING DETECTED between retained[%d] and retained[%d]!\n", i, j);
                return 1;
            }
        }
    }
    /* Close and free decoder context WHILE all 20 frames are still retained */
    p_close(cctx2);
    p_free_ctx(&cctx2);

    /* Verify EVERY retained frame still transfers cleanly AND preserves its unique moving marker after teardown */
    AVFrame *post_close = p_frm_alloc();
    for (int k = 0; k < held; ++k) {
        p_frm_unref(post_close);
        if (p_hwfrm_xfer(post_close, retained[k], 0) < 0) {
            fprintf(stderr, "Retained frame %d failed av_hwframe_transfer_data after avcodec_close!\n", k);
            return 1;
        }
        int mx = 116 + k * 40;
        int my = 56;
        int other_k = (k + 1) % held;
        int ox = 116 + other_k * 40;
        uint8_t y_own = post_close->data[0][(size_t)my * (size_t)post_close->linesize[0] + (size_t)mx];
        uint8_t y_other = post_close->data[0][(size_t)my * (size_t)post_close->linesize[0] + (size_t)ox];
        if (y_own < 200 || y_other > 120) {
            fprintf(stderr, "Retained frame %d content mismatch after teardown: own_marker_Y=%u (exp>=200) other_Y=%u (exp<=120)\n",
                    k, y_own, y_other);
            return 1;
        }
    }
    p_frm_free(&post_close);
    for (int i = 0; i < 20; ++i) p_frm_free(&retained[i]);
    printf("STEP 5 PASS: Pool exhaustion (20 unique retained frames >16 slices) preserved distinct per-frame content after avcodec_close()\n");

    pkt->data = NULL;
    pkt->size = 0;
    p_pkt_free(&pkt);
    p_frm_free(&frm);
    p_buf_unref(&hwfrm_ref);
    p_buf_unref(&hwdev_ref);
    free(bs);

    ID3D11SamplerState_Release(sampler);
    ID3D11PixelShader_Release(ps);
    ID3D11VertexShader_Release(vs);
    ID3D11Texture2D_Release(rgba_stage);
    ID3D11RenderTargetView_Release(rtv);
    ID3D11Texture2D_Release(rgba_rt);
    ID3D11ShaderResourceView_Release(srv_uv);
    ID3D11ShaderResourceView_Release(srv_y);
    ID3D11Texture2D_Release(render_nv12);
    ID3D11VideoDevice_Release(vdev);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);

    printf("ALL HEVC GPU HARNESS CHECKS PASSED!\n");
    return 0;
}
