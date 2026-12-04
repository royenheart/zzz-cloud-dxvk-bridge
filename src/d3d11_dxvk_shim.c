/*
 * Thin DXVK d3d11.dll compatibility shim for Linux Wine/Proton streaming clients.
 *
 * Wraps all 4 DXVK D3D11 device-creation exports (preserving DXVK 2.7.1 ordinals
 * 18, 22, 23, 24 and exact 10-argument D3D11CoreCreateDevice ABI) and forwards
 * them to sibling d3d11_dxvk.dll (official DXVK) while:
 * 1. Pinning this DLL for process lifetime before publishing any vtable hooks.
 * 2. Implementing the 5 stubbed ID3D11VideoDevice decoder capability queries
 *    for HEVC Main (ConfigBitstreamRaw=1) and H.264 VLD NoFGT (ConfigBitstreamRaw=2)
 *    on DXGI_FORMAT_NV12.
 * 3. Adding a safe CreateTexture2D fallback when D3D11_BIND_DECODER is rejected
 *    on DXGI_FORMAT_NV12 surfaces (stripping BIND_DECODER and keeping SHADER_RESOURCE).
 *
 * Preserves 100% COM object identity (no outer COM wrapper objects).
 */

#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <string.h>

static const GUID kIID_ID3D11Device =
    {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};

static const GUID kIID_ID3D11VideoDevice =
    {0x10ec4d5b, 0x975a, 0x4689, {0xb9, 0xe4, 0xd0, 0xaa, 0xc3, 0x0f, 0xe3, 0x33}};

static const GUID kDXVA_NoEncrypt =
    {0x1b81beD0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};

/* HEVC Main: 5b11d51b-2f4c-4452-bcc3-09f2a1160cc0 */
static const GUID kProfile_HEVC_Main =
    {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};

/* H.264 VLD NoFGT: 1b81be68-a0c7-11d3-b984-00c04f2e73c5 */
static const GUID kProfile_H264_VLD_NoFGT =
    {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateTexture2D)(
    ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);

/* Exact 10-argument DXVK 2.7.1 / Windows D3D11CoreCreateDevice ABI */
typedef HRESULT (WINAPI *PFN_D3D11CoreCreateDevice)(
    IDXGIFactory*, IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*);

typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

typedef HRESULT (WINAPI *PFN_D3D11CreateDeviceAndSwapChain)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

typedef HRESULT (WINAPI *PFN_D3D11On12CreateDevice)(
    IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown *const *, UINT, UINT,
    ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);

#define MAX_PATCHED_VTBLS 16

typedef struct PatchedDevVtbl {
    const ID3D11DeviceVtbl *vtbl;
    PFN_CreateTexture2D orig_create_tex2d;
} PatchedDevVtbl;

static CRITICAL_SECTION g_init_lock;
static HINSTANCE g_self_hinst = NULL;
static BOOL g_self_pinned = FALSE;
static HMODULE g_dxvk_mod = NULL;
static PFN_D3D11CoreCreateDevice g_orig_D3D11CoreCreateDevice = NULL;
static PFN_D3D11CreateDevice g_orig_D3D11CreateDevice = NULL;
static PFN_D3D11CreateDeviceAndSwapChain g_orig_D3D11CreateDeviceAndSwapChain = NULL;
static PFN_D3D11On12CreateDevice g_orig_D3D11On12CreateDevice = NULL;

static PatchedDevVtbl g_dev_vtbls[MAX_PATCHED_VTBLS];
static volatile LONG g_dev_vtbl_count = 0;
static const ID3D11VideoDeviceVtbl *g_vid_vtbls[MAX_PATCHED_VTBLS];
static LONG g_vid_vtbl_count = 0;

static BOOL is_hevc_profile(const GUID *g) {
    return g && (memcmp(g, &kProfile_HEVC_Main, sizeof(GUID)) == 0);
}

static BOOL is_h264_profile(const GUID *g) {
    return g && (memcmp(g, &kProfile_H264_VLD_NoFGT, sizeof(GUID)) == 0);
}

static BOOL is_supported_profile(const GUID *g) {
    return is_hevc_profile(g) || is_h264_profile(g);
}

static UINT STDMETHODCALLTYPE shim_GetVideoDecoderProfileCount(ID3D11VideoDevice *self) {
    (void)self;
    return 2;
}

static HRESULT STDMETHODCALLTYPE shim_GetVideoDecoderProfile(
    ID3D11VideoDevice *self, UINT Index, GUID *pDecoderProfile
) {
    (void)self;
    if (!pDecoderProfile) return E_INVALIDARG;
    if (Index == 0) {
        *pDecoderProfile = kProfile_HEVC_Main;
        return S_OK;
    }
    if (Index == 1) {
        *pDecoderProfile = kProfile_H264_VLD_NoFGT;
        return S_OK;
    }
    return E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE shim_CheckVideoDecoderFormat(
    ID3D11VideoDevice *self, const GUID *pDecoderProfile, DXGI_FORMAT Format, BOOL *pSupported
) {
    (void)self;
    if (!pDecoderProfile || !pSupported) return E_INVALIDARG;
    BOOL ok = (Format == DXGI_FORMAT_NV12) && is_supported_profile(pDecoderProfile);
    *pSupported = ok;
    fprintf(stderr, "[dxvk_video_shim] CheckVideoDecoderFormat(%08lx-..., fmt=%u) -> %d\n",
            (unsigned long)pDecoderProfile->Data1, (unsigned)Format, (int)ok);
    fflush(stderr);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shim_GetVideoDecoderConfigCount(
    ID3D11VideoDevice *self, const D3D11_VIDEO_DECODER_DESC *pDesc, UINT *pCount
) {
    (void)self;
    if (!pDesc || !pCount) return E_INVALIDARG;
    *pCount = (pDesc->OutputFormat == DXGI_FORMAT_NV12 && is_supported_profile(&pDesc->Guid)) ? 1 : 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shim_GetVideoDecoderConfig(
    ID3D11VideoDevice *self, const D3D11_VIDEO_DECODER_DESC *pDesc, UINT Index, D3D11_VIDEO_DECODER_CONFIG *pConfig
) {
    (void)self;
    if (!pDesc || !pConfig || Index != 0) return E_INVALIDARG;
    if (pDesc->OutputFormat != DXGI_FORMAT_NV12 || !is_supported_profile(&pDesc->Guid)) return E_INVALIDARG;
    memset(pConfig, 0, sizeof(*pConfig));
    pConfig->guidConfigBitstreamEncryption = kDXVA_NoEncrypt;
    pConfig->guidConfigMBcontrolEncryption = kDXVA_NoEncrypt;
    pConfig->guidConfigResidDiffEncryption = kDXVA_NoEncrypt;
    /* Per DXVA2/FFmpeg 7.0 dxva2.c: HEVC requires ConfigBitstreamRaw=1; H.264 uses 2 (short slice headers). */
    pConfig->ConfigBitstreamRaw = is_hevc_profile(&pDesc->Guid) ? 1 : 2;
    return S_OK;
}

static PFN_CreateTexture2D find_orig_create_tex2d(const ID3D11DeviceVtbl *vtbl) {
    LONG count = InterlockedCompareExchange(&g_dev_vtbl_count, 0, 0);
    for (LONG i = 0; i < count; ++i) {
        if (g_dev_vtbls[i].vtbl == vtbl) return g_dev_vtbls[i].orig_create_tex2d;
    }
    return count > 0 ? g_dev_vtbls[0].orig_create_tex2d : NULL;
}

static HRESULT STDMETHODCALLTYPE shim_CreateTexture2D(
    ID3D11Device *self,
    const D3D11_TEXTURE2D_DESC *pDesc,
    const D3D11_SUBRESOURCE_DATA *pInitialData,
    ID3D11Texture2D **ppTexture2D
) {
    PFN_CreateTexture2D orig = self ? find_orig_create_tex2d(self->lpVtbl) : NULL;
    if (!orig) return E_FAIL;
    HRESULT hr = orig(self, pDesc, pInitialData, ppTexture2D);
    if (FAILED(hr) && pDesc && pDesc->Format == DXGI_FORMAT_NV12 && (pDesc->BindFlags & D3D11_BIND_DECODER)) {
        D3D11_TEXTURE2D_DESC alt = *pDesc;
        alt.BindFlags = (alt.BindFlags & ~D3D11_BIND_DECODER) | D3D11_BIND_SHADER_RESOURCE;
        hr = orig(self, &alt, pInitialData, ppTexture2D);
        fprintf(stderr, "[dxvk_video_shim] CreateTexture2D NV12 fallback (stripped BIND_DECODER) -> hr=0x%08lx\n",
                (unsigned long)hr);
        fflush(stderr);
    }
    return hr;
}

static HMODULE load_sibling_dxvk(void) {
    if (g_self_hinst) {
        char path[MAX_PATH];
        DWORD len = GetModuleFileNameA(g_self_hinst, path, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            char *slash = strrchr(path, '\\');
            if (!slash) slash = strrchr(path, '/');
            if (slash && (size_t)(slash - path) + sizeof("\\d3d11_dxvk.dll") <= MAX_PATH) {
                strcpy(slash + 1, "d3d11_dxvk.dll");
                HMODULE h = LoadLibraryA(path);
                if (h) return h;
            }
        }
    }
    return LoadLibraryA("d3d11_dxvk.dll");
}

static BOOL ensure_dxvk_loaded(void) {
    EnterCriticalSection(&g_init_lock);
    if (!g_dxvk_mod) {
        g_dxvk_mod = load_sibling_dxvk();
        if (g_dxvk_mod) {
            g_orig_D3D11CoreCreateDevice =
                (PFN_D3D11CoreCreateDevice)GetProcAddress(g_dxvk_mod, "D3D11CoreCreateDevice");
            g_orig_D3D11CreateDevice =
                (PFN_D3D11CreateDevice)GetProcAddress(g_dxvk_mod, "D3D11CreateDevice");
            g_orig_D3D11CreateDeviceAndSwapChain =
                (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(g_dxvk_mod, "D3D11CreateDeviceAndSwapChain");
            g_orig_D3D11On12CreateDevice =
                (PFN_D3D11On12CreateDevice)GetProcAddress(g_dxvk_mod, "D3D11On12CreateDevice");
        }
    }
    BOOL ok = (g_dxvk_mod != NULL && g_orig_D3D11CreateDevice != NULL);
    LeaveCriticalSection(&g_init_lock);
    return ok;
}

/* Pin this shim for process lifetime so patched DXVK vtables can never dangle. */
static BOOL ensure_self_pinned_locked(void) {
    if (g_self_pinned) return TRUE;
    HMODULE pinned = NULL;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            (LPCSTR)&ensure_self_pinned_locked,
            &pinned)) {
        g_self_pinned = TRUE;
        return TRUE;
    }
    fprintf(stderr, "[dxvk_video_shim] ERROR: Failed to pin shim DLL; refusing to patch vtables\n");
    fflush(stderr);
    return FALSE;
}

static void patch_dxvk_vtables(ID3D11Device *dev) {
    if (!dev) return;
    EnterCriticalSection(&g_init_lock);

    if (!ensure_self_pinned_locked()) {
        LeaveCriticalSection(&g_init_lock);
        return;
    }

    ID3D11DeviceVtbl *dvtbl = (ID3D11DeviceVtbl *)dev->lpVtbl;
    BOOL dev_known = FALSE;
    for (LONG i = 0; i < g_dev_vtbl_count; ++i) {
        if (g_dev_vtbls[i].vtbl == dvtbl) {
            dev_known = TRUE;
            break;
        }
    }
    if (!dev_known && dvtbl && dvtbl->CreateTexture2D != shim_CreateTexture2D &&
        g_dev_vtbl_count < MAX_PATCHED_VTBLS) {
        DWORD old_prot = 0;
        if (VirtualProtect(dvtbl, sizeof(*dvtbl), PAGE_READWRITE, &old_prot)) {
            LONG idx = g_dev_vtbl_count;
            g_dev_vtbls[idx].vtbl = dvtbl;
            g_dev_vtbls[idx].orig_create_tex2d = dvtbl->CreateTexture2D;
            InterlockedExchange(&g_dev_vtbl_count, idx + 1);
            dvtbl->CreateTexture2D = shim_CreateTexture2D;
            DWORD tmp = 0;
            VirtualProtect(dvtbl, sizeof(*dvtbl), old_prot, &tmp);
        }
    }

    ID3D11VideoDevice *vdev = NULL;
    HRESULT hr = ID3D11Device_QueryInterface(dev, &kIID_ID3D11VideoDevice, (void **)&vdev);
    if (SUCCEEDED(hr) && vdev) {
        ID3D11VideoDeviceVtbl *vtbl = (ID3D11VideoDeviceVtbl *)vdev->lpVtbl;
        BOOL vid_known = FALSE;
        for (LONG i = 0; i < g_vid_vtbl_count; ++i) {
            if (g_vid_vtbls[i] == vtbl) {
                vid_known = TRUE;
                break;
            }
        }
        if (!vid_known && vtbl && vtbl->CheckVideoDecoderFormat != shim_CheckVideoDecoderFormat &&
            g_vid_vtbl_count < MAX_PATCHED_VTBLS) {
            DWORD old_prot = 0;
            if (VirtualProtect(vtbl, sizeof(*vtbl), PAGE_READWRITE, &old_prot)) {
                vtbl->GetVideoDecoderProfileCount = shim_GetVideoDecoderProfileCount;
                vtbl->GetVideoDecoderProfile = shim_GetVideoDecoderProfile;
                vtbl->CheckVideoDecoderFormat = shim_CheckVideoDecoderFormat;
                vtbl->GetVideoDecoderConfigCount = shim_GetVideoDecoderConfigCount;
                vtbl->GetVideoDecoderConfig = shim_GetVideoDecoderConfig;
                DWORD tmp = 0;
                VirtualProtect(vtbl, sizeof(*vtbl), old_prot, &tmp);
                g_vid_vtbls[g_vid_vtbl_count++] = vtbl;
                fprintf(stderr, "[dxvk_video_shim] Patched DXVK ID3D11VideoDeviceVtbl successfully!\n");
                fflush(stderr);
            }
        }
        ID3D11VideoDevice_Release(vdev);
    }

    LeaveCriticalSection(&g_init_lock);
}

static void patch_from_outputs(
    IDXGISwapChain **ppSwapChain,
    ID3D11Device **ppDevice,
    ID3D11DeviceContext **ppImmediateContext
) {
    if (ppDevice && *ppDevice) {
        patch_dxvk_vtables(*ppDevice);
    } else if (ppImmediateContext && *ppImmediateContext) {
        ID3D11Device *tmp_dev = NULL;
        ID3D11DeviceContext_GetDevice(*ppImmediateContext, &tmp_dev);
        if (tmp_dev) {
            patch_dxvk_vtables(tmp_dev);
            ID3D11Device_Release(tmp_dev);
        }
    } else if (ppSwapChain && *ppSwapChain) {
        ID3D11Device *tmp_dev = NULL;
        if (SUCCEEDED(IDXGISwapChain_GetDevice(*ppSwapChain, &kIID_ID3D11Device, (void **)&tmp_dev)) && tmp_dev) {
            patch_dxvk_vtables(tmp_dev);
            ID3D11Device_Release(tmp_dev);
        }
    }
}

HRESULT WINAPI shim_D3D11CoreCreateDevice(
    IDXGIFactory *pFactory, IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType,
    HMODULE Software, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels,
    UINT FeatureLevels, UINT SDKVersion, ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel
) {
    if (!ensure_dxvk_loaded() || !g_orig_D3D11CoreCreateDevice) return E_FAIL;
    HRESULT hr = g_orig_D3D11CoreCreateDevice(
        pFactory, pAdapter, DriverType, Software, Flags, pFeatureLevels,
        FeatureLevels, SDKVersion, ppDevice, pFeatureLevel);
    if (SUCCEEDED(hr)) patch_from_outputs(NULL, ppDevice, NULL);
    return hr;
}

HRESULT WINAPI shim_D3D11CreateDevice(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext
) {
    if (!ensure_dxvk_loaded()) return E_FAIL;
    HRESULT hr = g_orig_D3D11CreateDevice(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
        ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr)) patch_from_outputs(NULL, ppDevice, ppImmediateContext);
    return hr;
}

HRESULT WINAPI shim_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc, IDXGISwapChain **ppSwapChain,
    ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext
) {
    if (!ensure_dxvk_loaded() || !g_orig_D3D11CreateDeviceAndSwapChain) return E_FAIL;
    HRESULT hr = g_orig_D3D11CreateDeviceAndSwapChain(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
        pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr)) patch_from_outputs(ppSwapChain, ppDevice, ppImmediateContext);
    return hr;
}

HRESULT WINAPI shim_D3D11On12CreateDevice(
    IUnknown *pDevice, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    IUnknown *const *ppCommandQueues, UINT NumQueues, UINT NodeMask,
    ID3D11Device **ppDevice, ID3D11DeviceContext **ppImmediateContext, D3D_FEATURE_LEVEL *pChosenFeatureLevel
) {
    if (!ensure_dxvk_loaded() || !g_orig_D3D11On12CreateDevice) return E_FAIL;
    HRESULT hr = g_orig_D3D11On12CreateDevice(
        pDevice, Flags, pFeatureLevels, FeatureLevels, ppCommandQueues, NumQueues, NodeMask,
        ppDevice, ppImmediateContext, pChosenFeatureLevel);
    if (SUCCEEDED(hr)) patch_from_outputs(NULL, ppDevice, ppImmediateContext);
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, void *reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
        InitializeCriticalSection(&g_init_lock);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (reserved == NULL && !g_self_pinned) {
            DeleteCriticalSection(&g_init_lock);
        }
    }
    return TRUE;
}
