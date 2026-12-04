/*
 * LGPL FFmpeg 7.0 avcodec-61.dll compatibility bridge (D3D11VA -> SW decode -> DXVK NV12 Texture2D).
 *
 * Intercepts ONLY D3D11VA-configured HEVC/H.264 video decoder contexts opened via
 * avcodec_open2(). Decodes in low-latency slice-threaded software mode using the
 * unmodified LGPL avcodec_orig-61.dll, packs frames into NV12 (supporting odd
 * dimensions), allocates GPU slices exclusively through FFmpeg's own
 * av_hwframe_get_buffer() on an AVHWFramesContext-backed DXGI_FORMAT_NV12
 * ID3D11Texture2D array (eliminating any dual-allocator aliasing), uploads via
 * UpdateSubresource, copies all frame metadata via av_frame_copy_props(), and
 * keeps the public caller AVCodecContext synchronized.
 */

#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stddef.h>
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
#include <libavutil/pixfmt.h>

_Static_assert(sizeof(AVD3D11VADeviceContext) == 0x38, "AVD3D11VADeviceContext ABI mismatch");
_Static_assert(sizeof(AVD3D11VAFramesContext) == 0x18, "AVD3D11VAFramesContext ABI mismatch");

#define POOL_SLICES 16
#define MAX_BRIDGES 64
#define FPS_STATS_WINDOW_MAX 300

typedef struct NV12Pool {
    int width;
    int height;
    int tex_w;
    int tex_h;
    AVBufferRef *hw_frames_ref;
    uint8_t *staging;
} NV12Pool;

typedef struct BridgeEntry {
    volatile LONG refcount;
    CRITICAL_SECTION entry_lock;
    AVCodecContext *caller_ctx;
    const AVCodec *codec;
    AVCodecContext *sw_ctx;
    AVFrame *sw_frame;
    AVBufferRef *hw_device_ref;
    ID3D11Device *d3d_dev;
    ID3D11DeviceContext *d3d_ctx;
    void (*lock)(void *lock_ctx);
    void (*unlock)(void *lock_ctx);
    void *lock_ctx;
    NV12Pool *pool;
    uint64_t frame_count;
    BOOL fps_stats_enabled;
    LARGE_INTEGER qpc_freq;
    LARGE_INTEGER last_frame_qpc;
    LARGE_INTEGER win_start_qpc;
    double frame_deltas_ms[FPS_STATS_WINDOW_MAX];
    int delta_count;
} BridgeEntry;

static CRITICAL_SECTION g_lock;
static HINSTANCE g_self_hinst = NULL;
static BridgeEntry *g_bridges[MAX_BRIDGES];

typedef unsigned (*PFN_avcodec_version)(void);
typedef int (*PFN_av_codec_is_decoder)(const AVCodec*);
typedef AVCodecContext* (*PFN_avcodec_alloc_context3)(const AVCodec*);
typedef AVCodecParameters* (*PFN_avcodec_parameters_alloc)(void);
typedef void (*PFN_avcodec_parameters_free)(AVCodecParameters**);
typedef int (*PFN_avcodec_parameters_from_context)(AVCodecParameters*, const AVCodecContext*);
typedef int (*PFN_avcodec_parameters_to_context)(AVCodecContext*, const AVCodecParameters*);
typedef int (*PFN_avcodec_open2)(AVCodecContext*, const AVCodec*, AVDictionary**);
typedef int (*PFN_avcodec_close)(AVCodecContext*);
typedef int (*PFN_avcodec_is_open)(AVCodecContext*);
typedef int (*PFN_avcodec_send_packet)(AVCodecContext*, const AVPacket*);
typedef int (*PFN_avcodec_receive_frame)(AVCodecContext*, AVFrame*);
typedef void (*PFN_avcodec_flush_buffers)(AVCodecContext*);
typedef void (*PFN_avcodec_free_context)(AVCodecContext**);

typedef AVFrame* (*PFN_av_frame_alloc)(void);
typedef void (*PFN_av_frame_free)(AVFrame**);
typedef void (*PFN_av_frame_unref)(AVFrame*);
typedef int (*PFN_av_frame_copy_props)(AVFrame*, const AVFrame*);
typedef AVBufferRef* (*PFN_av_buffer_ref)(const AVBufferRef*);
typedef void (*PFN_av_buffer_unref)(AVBufferRef**);
typedef AVBufferRef* (*PFN_av_hwframe_ctx_alloc)(AVBufferRef*);
typedef int (*PFN_av_hwframe_ctx_init)(AVBufferRef*);
typedef int (*PFN_av_hwframe_get_buffer)(AVBufferRef*, AVFrame*, int);

static PFN_avcodec_version p_avcodec_version = NULL;
static PFN_av_codec_is_decoder p_av_codec_is_decoder = NULL;
static PFN_avcodec_alloc_context3 p_avcodec_alloc_context3 = NULL;
static PFN_avcodec_parameters_alloc p_avcodec_parameters_alloc = NULL;
static PFN_avcodec_parameters_free p_avcodec_parameters_free = NULL;
static PFN_avcodec_parameters_from_context p_avcodec_parameters_from_context = NULL;
static PFN_avcodec_parameters_to_context p_avcodec_parameters_to_context = NULL;
static PFN_avcodec_open2 p_avcodec_open2 = NULL;
static PFN_avcodec_close p_avcodec_close = NULL;
static PFN_avcodec_is_open p_avcodec_is_open = NULL;
static PFN_avcodec_send_packet p_avcodec_send_packet = NULL;
static PFN_avcodec_receive_frame p_avcodec_receive_frame = NULL;
static PFN_avcodec_flush_buffers p_avcodec_flush_buffers = NULL;
static PFN_avcodec_free_context p_avcodec_free_context = NULL;

static PFN_av_frame_alloc p_av_frame_alloc = NULL;
static PFN_av_frame_free p_av_frame_free = NULL;
static PFN_av_frame_unref p_av_frame_unref = NULL;
static PFN_av_frame_copy_props p_av_frame_copy_props = NULL;
static PFN_av_buffer_ref p_av_buffer_ref = NULL;
static PFN_av_buffer_unref p_av_buffer_unref = NULL;
static PFN_av_hwframe_ctx_alloc p_av_hwframe_ctx_alloc = NULL;
static PFN_av_hwframe_ctx_init p_av_hwframe_ctx_init = NULL;
static PFN_av_hwframe_get_buffer p_av_hwframe_get_buffer = NULL;

static volatile LONG g_funcs_ready = 0;

static HMODULE load_sibling_or_default(const char *dll_name) {
    if (g_self_hinst) {
        char path[MAX_PATH];
        DWORD len = GetModuleFileNameA(g_self_hinst, path, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            char *slash = strrchr(path, '\\');
            if (!slash) slash = strrchr(path, '/');
            size_t name_len = strlen(dll_name);
            if (slash && (size_t)(slash - path) + 1 + name_len + 1 <= MAX_PATH) {
                memcpy(slash + 1, dll_name, name_len + 1);
                HMODULE h = LoadLibraryA(path);
                if (h) return h;
            }
        }
    }
    return LoadLibraryA(dll_name);
}

static BOOL ensure_funcs(void) {
    if (InterlockedCompareExchange(&g_funcs_ready, 0, 0) == 1) return TRUE;
    EnterCriticalSection(&g_lock);
    if (g_funcs_ready == 0) {
        HMODULE h_avc = load_sibling_or_default("avcodec_orig-61.dll");
        HMODULE h_avu = load_sibling_or_default("avutil-59.dll");
        if (h_avc && h_avu) {
            p_avcodec_version = (PFN_avcodec_version)GetProcAddress(h_avc, "avcodec_version");
            p_av_codec_is_decoder = (PFN_av_codec_is_decoder)GetProcAddress(h_avc, "av_codec_is_decoder");
            p_avcodec_alloc_context3 = (PFN_avcodec_alloc_context3)GetProcAddress(h_avc, "avcodec_alloc_context3");
            p_avcodec_parameters_alloc = (PFN_avcodec_parameters_alloc)GetProcAddress(h_avc, "avcodec_parameters_alloc");
            p_avcodec_parameters_free = (PFN_avcodec_parameters_free)GetProcAddress(h_avc, "avcodec_parameters_free");
            p_avcodec_parameters_from_context =
                (PFN_avcodec_parameters_from_context)GetProcAddress(h_avc, "avcodec_parameters_from_context");
            p_avcodec_parameters_to_context =
                (PFN_avcodec_parameters_to_context)GetProcAddress(h_avc, "avcodec_parameters_to_context");
            p_avcodec_open2 = (PFN_avcodec_open2)GetProcAddress(h_avc, "avcodec_open2");
            p_avcodec_close = (PFN_avcodec_close)GetProcAddress(h_avc, "avcodec_close");
            p_avcodec_is_open = (PFN_avcodec_is_open)GetProcAddress(h_avc, "avcodec_is_open");
            p_avcodec_send_packet = (PFN_avcodec_send_packet)GetProcAddress(h_avc, "avcodec_send_packet");
            p_avcodec_receive_frame = (PFN_avcodec_receive_frame)GetProcAddress(h_avc, "avcodec_receive_frame");
            p_avcodec_flush_buffers = (PFN_avcodec_flush_buffers)GetProcAddress(h_avc, "avcodec_flush_buffers");
            p_avcodec_free_context = (PFN_avcodec_free_context)GetProcAddress(h_avc, "avcodec_free_context");

            p_av_frame_alloc = (PFN_av_frame_alloc)GetProcAddress(h_avu, "av_frame_alloc");
            p_av_frame_free = (PFN_av_frame_free)GetProcAddress(h_avu, "av_frame_free");
            p_av_frame_unref = (PFN_av_frame_unref)GetProcAddress(h_avu, "av_frame_unref");
            p_av_frame_copy_props = (PFN_av_frame_copy_props)GetProcAddress(h_avu, "av_frame_copy_props");
            p_av_buffer_ref = (PFN_av_buffer_ref)GetProcAddress(h_avu, "av_buffer_ref");
            p_av_buffer_unref = (PFN_av_buffer_unref)GetProcAddress(h_avu, "av_buffer_unref");
            p_av_hwframe_ctx_alloc = (PFN_av_hwframe_ctx_alloc)GetProcAddress(h_avu, "av_hwframe_ctx_alloc");
            p_av_hwframe_ctx_init = (PFN_av_hwframe_ctx_init)GetProcAddress(h_avu, "av_hwframe_ctx_init");
            p_av_hwframe_get_buffer = (PFN_av_hwframe_get_buffer)GetProcAddress(h_avu, "av_hwframe_get_buffer");

            BOOL ver_ok = (p_avcodec_version != NULL && ((p_avcodec_version() >> 16) == 61));
            if (ver_ok && p_av_codec_is_decoder && p_avcodec_alloc_context3 &&
                p_avcodec_parameters_alloc && p_avcodec_parameters_free &&
                p_avcodec_parameters_from_context && p_avcodec_parameters_to_context &&
                p_avcodec_open2 && p_avcodec_close && p_avcodec_is_open &&
                p_avcodec_send_packet && p_avcodec_receive_frame &&
                p_avcodec_flush_buffers && p_avcodec_free_context &&
                p_av_frame_alloc && p_av_frame_free && p_av_frame_unref && p_av_frame_copy_props &&
                p_av_buffer_ref && p_av_buffer_unref &&
                p_av_hwframe_ctx_alloc && p_av_hwframe_ctx_init && p_av_hwframe_get_buffer) {
                InterlockedExchange(&g_funcs_ready, 1);
            }
        }
    }
    LeaveCriticalSection(&g_lock);
    return g_funcs_ready == 1;
}

static BOOL is_supported_d3d11_video_decoder(const AVCodec *c) {
    if (!c) return FALSE;
    if (!p_av_codec_is_decoder(c)) return FALSE;
    if (c->type != AVMEDIA_TYPE_VIDEO) return FALSE;
    return (c->id == AV_CODEC_ID_HEVC || c->id == AV_CODEC_ID_H264);
}

static void pool_destroy(NV12Pool *pool) {
    if (!pool) return;
    /* Unref our bridge's reference; FFmpeg's AVBufferPool keeps textures alive for any retained frames. */
    if (pool->hw_frames_ref && p_av_buffer_unref) p_av_buffer_unref(&pool->hw_frames_ref);
    free(pool->staging);
    free(pool);
}

static NV12Pool* pool_create(AVBufferRef *hw_device_ref, int w, int h) {
    if (!hw_device_ref || w <= 0 || h <= 0) return NULL;
    int tw = (w + 1) & ~1;
    int th = (h + 1) & ~1;
    if (tw <= 0 || th <= 0) return NULL;

    NV12Pool *p = (NV12Pool *)calloc(1, sizeof(NV12Pool));
    if (!p) return NULL;
    p->width = w;
    p->height = h;
    p->tex_w = tw;
    p->tex_h = th;
    p->staging = (uint8_t *)calloc(1, (size_t)tw * (size_t)th * 3 / 2);
    if (!p->staging) {
        free(p);
        return NULL;
    }

    AVBufferRef *hw_frames_ref = p_av_hwframe_ctx_alloc(hw_device_ref);
    if (!hw_frames_ref || !hw_frames_ref->data) {
        if (hw_frames_ref) p_av_buffer_unref(&hw_frames_ref);
        free(p->staging);
        free(p);
        return NULL;
    }
    AVHWFramesContext *hwfrm = (AVHWFramesContext *)hw_frames_ref->data;
    hwfrm->format = AV_PIX_FMT_D3D11;
    hwfrm->sw_format = AV_PIX_FMT_NV12;
    hwfrm->width = tw;
    hwfrm->height = th;
    hwfrm->initial_pool_size = POOL_SLICES;
    AVD3D11VAFramesContext *d3d_frm = (AVD3D11VAFramesContext *)hwfrm->hwctx;
    d3d_frm->BindFlags = D3D11_BIND_SHADER_RESOURCE;

    int init_ret = p_av_hwframe_ctx_init(hw_frames_ref);
    if (init_ret < 0 || !d3d_frm->texture) {
        fprintf(stderr, "[avcodec_bridge] av_hwframe_ctx_init NV12 (%dx%d x%d) FAILED ret=%d\n",
                tw, th, POOL_SLICES, init_ret);
        fflush(stderr);
        p_av_buffer_unref(&hw_frames_ref);
        free(p->staging);
        free(p);
        return NULL;
    }

    p->hw_frames_ref = hw_frames_ref;
    fprintf(stderr, "[avcodec_bridge] Allocated NV12 HWFrames pool %dx%d x%d\n", tw, th, POOL_SLICES);
    fflush(stderr);
    return p;
}

static int cmp_double_asc(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static BOOL is_fps_stats_env_enabled(void) {
    char buf[16];
    DWORD n = GetEnvironmentVariableA("ZZZ_BRIDGE_FPS_STATS", buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return FALSE;
    return (buf[0] == '1' || buf[0] == 'y' || buf[0] == 'Y' || buf[0] == 't' || buf[0] == 'T');
}

typedef struct FpsStatsSnapshot {
    double deltas_ms[FPS_STATS_WINDOW_MAX];
    int count;
} FpsStatsSnapshot;

static void emit_fps_stats_snapshot(const FpsStatsSnapshot *snap) {
    if (!snap || snap->count <= 0) return;
    int n = snap->count;
    double sorted[FPS_STATS_WINDOW_MAX];
    double sum_ms = 0.0;
    for (int i = 0; i < n; ++i) {
        sorted[i] = snap->deltas_ms[i];
        sum_ms += sorted[i];
    }
    qsort(sorted, (size_t)n, sizeof(double), cmp_double_asc);
    double cadence_sec = sum_ms / 1000.0;
    double avg_ms = sum_ms / (double)n;
    double p50_ms = sorted[(n - 1) / 2];
    double p95_ms = sorted[((n - 1) * 95) / 100];
    double avg_fps = (avg_ms > 1e-6) ? (1000.0 / avg_ms) : 0.0;
    double p50_fps = (p50_ms > 1e-6) ? (1000.0 / p50_ms) : 0.0;
    double p95_tail_fps = (p95_ms > 1e-6) ? (1000.0 / p95_ms) : 0.0;
    fprintf(stderr,
            "[avcodec_bridge] FPS cadence (n=%d, %.2fs): avg=%.1f p50=%.1f p95_slow_tail=%.1f | dt_ms avg=%.2f p50=%.2f p95=%.2f\n",
            n, cadence_sec, avg_fps, p50_fps, p95_tail_fps, avg_ms, p50_ms, p95_ms);
    fflush(stderr);
}

static BOOL take_fps_snapshot_locked(BridgeEntry *b, FpsStatsSnapshot *out, BOOL force) {
    if (!b || !out || !b->fps_stats_enabled || b->qpc_freq.QuadPart <= 0) return FALSE;
    if (force) {
        if (b->delta_count < 5) return FALSE;
        memcpy(out->deltas_ms, b->frame_deltas_ms, (size_t)b->delta_count * sizeof(double));
        out->count = b->delta_count;
        b->delta_count = 0;
        return TRUE;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (b->last_frame_qpc.QuadPart == 0) {
        b->last_frame_qpc = now;
        b->win_start_qpc = now;
        return FALSE;
    }
    double dt_ms = (double)(now.QuadPart - b->last_frame_qpc.QuadPart) * 1000.0 / (double)b->qpc_freq.QuadPart;
    b->last_frame_qpc = now;
    if (dt_ms > 0.0 && b->delta_count < FPS_STATS_WINDOW_MAX) {
        b->frame_deltas_ms[b->delta_count++] = dt_ms;
    }
    double win_sec = (double)(now.QuadPart - b->win_start_qpc.QuadPart) / (double)b->qpc_freq.QuadPart;
    if (b->delta_count >= FPS_STATS_WINDOW_MAX || (b->delta_count >= 10 && win_sec >= 5.0)) {
        memcpy(out->deltas_ms, b->frame_deltas_ms, (size_t)b->delta_count * sizeof(double));
        out->count = b->delta_count;
        b->delta_count = 0;
        b->win_start_qpc = now;
        return TRUE;
    }
    return FALSE;
}

static void bridge_release(BridgeEntry *b) {
    if (!b) return;
    if (InterlockedDecrement(&b->refcount) == 0) {
        FpsStatsSnapshot snap;
        BOOL has_snap = take_fps_snapshot_locked(b, &snap, TRUE);
        if (b->sw_frame && p_av_frame_free) p_av_frame_free(&b->sw_frame);
        if (b->sw_ctx && p_avcodec_free_context) p_avcodec_free_context(&b->sw_ctx);
        pool_destroy(b->pool);
        if (b->d3d_ctx) ID3D11DeviceContext_Release(b->d3d_ctx);
        if (b->d3d_dev) ID3D11Device_Release(b->d3d_dev);
        if (b->hw_device_ref && p_av_buffer_unref) p_av_buffer_unref(&b->hw_device_ref);
        DeleteCriticalSection(&b->entry_lock);
        free(b);
        if (has_snap) emit_fps_stats_snapshot(&snap);
    }
}

static BridgeEntry* bridge_acquire(AVCodecContext *ctx) {
    if (!ctx) return NULL;
    BridgeEntry *found = NULL;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < MAX_BRIDGES; ++i) {
        if (g_bridges[i] && g_bridges[i]->caller_ctx == ctx) {
            found = g_bridges[i];
            InterlockedIncrement(&found->refcount);
            break;
        }
    }
    LeaveCriticalSection(&g_lock);
    return found;
}

static BridgeEntry* bridge_unregister(AVCodecContext *ctx) {
    if (!ctx) return NULL;
    BridgeEntry *removed = NULL;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < MAX_BRIDGES; ++i) {
        if (g_bridges[i] && g_bridges[i]->caller_ctx == ctx) {
            removed = g_bridges[i];
            g_bridges[i] = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_lock);
    return removed;
}

static void sync_runtime_controls(AVCodecContext *dst, const AVCodecContext *src) {
    if (!dst || !src) return;
    dst->skip_loop_filter = src->skip_loop_filter;
    dst->skip_idct = src->skip_idct;
    dst->skip_frame = src->skip_frame;
    dst->err_recognition = src->err_recognition;
    dst->error_concealment = src->error_concealment;
    dst->debug = src->debug;
}

static void sync_public_context(AVCodecContext *dst, const AVCodecContext *src, const AVCodec *codec) {
    if (!dst || !src) return;
    dst->codec = codec ? codec : src->codec;
    dst->codec_type = src->codec_type;
    dst->codec_id = src->codec_id;
    dst->pix_fmt = AV_PIX_FMT_D3D11;
    dst->sw_pix_fmt = AV_PIX_FMT_NV12;
    dst->width = src->width;
    dst->height = src->height;
    dst->coded_width = src->coded_width;
    dst->coded_height = src->coded_height;
    dst->sample_aspect_ratio = src->sample_aspect_ratio;
    dst->profile = src->profile;
    dst->level = src->level;
    dst->color_primaries = src->color_primaries;
    dst->color_trc = src->color_trc;
    dst->colorspace = src->colorspace;
    dst->color_range = src->color_range;
    dst->chroma_sample_location = src->chroma_sample_location;
    dst->framerate = src->framerate;
    dst->time_base = src->time_base;
    dst->has_b_frames = src->has_b_frames;
    dst->refs = src->refs;
    dst->frame_num = src->frame_num;
}

static void pad_nv12_edges(uint8_t *dst_y, uint8_t *dst_uv, int w, int h, int cw, int ch, int tw, int th) {
    if (w < tw) {
        for (int y = 0; y < h; ++y) {
            uint8_t edge = dst_y[(size_t)y * (size_t)tw + (size_t)(w - 1)];
            memset(dst_y + (size_t)y * (size_t)tw + (size_t)w, edge, (size_t)(tw - w));
        }
    }
    for (int y = h; y < th; ++y) {
        memcpy(dst_y + (size_t)y * (size_t)tw, dst_y + (size_t)(h - 1) * (size_t)tw, (size_t)tw);
    }
    int uv_h = th / 2;
    int uv_w = tw / 2;
    if (cw < uv_w) {
        for (int y = 0; y < ch; ++y) {
            uint8_t *row = dst_uv + (size_t)y * (size_t)tw;
            uint8_t eu = row[2 * (cw - 1)];
            uint8_t ev = row[2 * (cw - 1) + 1];
            for (int x = cw; x < uv_w; ++x) {
                row[2 * x] = eu;
                row[2 * x + 1] = ev;
            }
        }
    }
    for (int y = ch; y < uv_h; ++y) {
        memcpy(dst_uv + (size_t)y * (size_t)tw, dst_uv + (size_t)(ch - 1) * (size_t)tw, (size_t)tw);
    }
}

static BOOL pack_frame_to_nv12(const AVFrame *src, uint8_t *dst, int tw, int th) {
    if (!src || !dst || src->width <= 0 || src->height <= 0 || !src->data[0]) return FALSE;
    int w = src->width < tw ? src->width : tw;
    int h = src->height < th ? src->height : th;
    int cw = (w + 1) / 2;
    int ch = (h + 1) / 2;
    uint8_t *dst_y = dst;
    uint8_t *dst_uv = dst + (size_t)tw * (size_t)th;

    if (src->format == AV_PIX_FMT_NV12) {
        if (!src->data[1]) return FALSE;
        for (int y = 0; y < h; ++y) {
            memcpy(dst_y + (size_t)y * (size_t)tw,
                   src->data[0] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[0],
                   (size_t)w);
        }
        for (int y = 0; y < ch; ++y) {
            memcpy(dst_uv + (size_t)y * (size_t)tw,
                   src->data[1] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[1],
                   (size_t)(cw * 2));
        }
        pad_nv12_edges(dst_y, dst_uv, w, h, cw, ch, tw, th);
        return TRUE;
    }
    if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) {
        if (!src->data[1] || !src->data[2]) return FALSE;
        for (int y = 0; y < h; ++y) {
            memcpy(dst_y + (size_t)y * (size_t)tw,
                   src->data[0] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[0],
                   (size_t)w);
        }
        for (int y = 0; y < ch; ++y) {
            const uint8_t *u = src->data[1] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[1];
            const uint8_t *v = src->data[2] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[2];
            uint8_t *uv = dst_uv + (size_t)y * (size_t)tw;
            for (int x = 0; x < cw; ++x) {
                uv[2 * x] = u[x];
                uv[2 * x + 1] = v[x];
            }
        }
        pad_nv12_edges(dst_y, dst_uv, w, h, cw, ch, tw, th);
        return TRUE;
    }
    if (src->format == AV_PIX_FMT_YUV420P10LE) {
        if (!src->data[1] || !src->data[2]) return FALSE;
        for (int y = 0; y < h; ++y) {
            const uint16_t *sy = (const uint16_t *)(src->data[0] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[0]);
            uint8_t *dy = dst_y + (size_t)y * (size_t)tw;
            for (int x = 0; x < w; ++x) dy[x] = (uint8_t)(sy[x] >> 2);
        }
        for (int y = 0; y < ch; ++y) {
            const uint16_t *su = (const uint16_t *)(src->data[1] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[1]);
            const uint16_t *sv = (const uint16_t *)(src->data[2] + (ptrdiff_t)y * (ptrdiff_t)src->linesize[2]);
            uint8_t *uv = dst_uv + (size_t)y * (size_t)tw;
            for (int x = 0; x < cw; ++x) {
                uv[2 * x] = (uint8_t)(su[x] >> 2);
                uv[2 * x + 1] = (uint8_t)(sv[x] >> 2);
            }
        }
        pad_nv12_edges(dst_y, dst_uv, w, h, cw, ch, tw, th);
        return TRUE;
    }
    return FALSE;
}

int bridge_avcodec_is_open(AVCodecContext *s) {
    if (!ensure_funcs()) return 0;
    BridgeEntry *b = bridge_acquire(s);
    if (b) {
        bridge_release(b);
        return 1;
    }
    return p_avcodec_is_open(s);
}

int bridge_avcodec_open2(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options) {
    if (!ensure_funcs()) return -1;
    if (!avctx) return AVERROR(EINVAL);

    /* FFmpeg semantics: repeated avcodec_open2() on an already-open context is a no-op returning 0. */
    BridgeEntry *existing = bridge_acquire(avctx);
    if (existing) {
        bridge_release(existing);
        return 0;
    }

    const AVCodec *c = codec ? codec : avctx->codec;
    if (is_supported_d3d11_video_decoder(c) &&
        avctx->hw_device_ctx && avctx->hw_device_ctx->data) {
        AVHWDeviceContext *hwdev = (AVHWDeviceContext *)avctx->hw_device_ctx->data;
        if (hwdev->type == AV_HWDEVICE_TYPE_D3D11VA && hwdev->hwctx) {
            AVD3D11VADeviceContext *d3d_hw = (AVD3D11VADeviceContext *)hwdev->hwctx;
            if (d3d_hw->device && d3d_hw->device_context) {
                AVBufferRef *hw_dev_ref = p_av_buffer_ref(avctx->hw_device_ctx);
                if (!hw_dev_ref) return AVERROR(ENOMEM);

                AVCodecContext *sw_ctx = p_avcodec_alloc_context3(c);
                if (!sw_ctx) {
                    p_av_buffer_unref(&hw_dev_ref);
                    return AVERROR(ENOMEM);
                }

                /* Normalize codec_type/id BEFORE extraction so avcodec_parameters_from_context()
                   copies video dimensions, SAR, and color metadata even after avcodec_alloc_context3(NULL). */
                enum AVMediaType saved_type = avctx->codec_type;
                enum AVCodecID saved_id = avctx->codec_id;
                avctx->codec_type = c->type;
                avctx->codec_id = c->id;

                AVCodecParameters *par = p_avcodec_parameters_alloc();
                if (!par) {
                    avctx->codec_type = saved_type;
                    avctx->codec_id = saved_id;
                    p_avcodec_free_context(&sw_ctx);
                    p_av_buffer_unref(&hw_dev_ref);
                    return AVERROR(ENOMEM);
                }
                int pret = p_avcodec_parameters_from_context(par, avctx);
                avctx->codec_type = saved_type;
                avctx->codec_id = saved_id;
                if (pret >= 0) {
                    pret = p_avcodec_parameters_to_context(sw_ctx, par);
                }
                p_avcodec_parameters_free(&par);
                if (pret < 0) {
                    p_avcodec_free_context(&sw_ctx);
                    p_av_buffer_unref(&hw_dev_ref);
                    return pret;
                }

                /* Preserve caller decoder control options not carried in AVCodecParameters. */
                if (avctx->coded_width > 0) sw_ctx->coded_width = avctx->coded_width;
                if (avctx->coded_height > 0) sw_ctx->coded_height = avctx->coded_height;
                sw_ctx->pkt_timebase = avctx->pkt_timebase;
                sw_ctx->time_base = avctx->time_base;
                sw_ctx->flags = (avctx->flags | AV_CODEC_FLAG_LOW_DELAY);
                sw_ctx->flags2 = avctx->flags2;
                sync_runtime_controls(sw_ctx, avctx);
                sw_ctx->workaround_bugs = avctx->workaround_bugs;
                sw_ctx->strict_std_compliance = avctx->strict_std_compliance;
                sw_ctx->apply_cropping = avctx->apply_cropping;
                sw_ctx->export_side_data = avctx->export_side_data;
                sw_ctx->max_pixels = avctx->max_pixels;
                sw_ctx->lowres = avctx->lowres;
                sw_ctx->thread_count = (avctx->thread_count > 0) ? avctx->thread_count : 4;
                sw_ctx->thread_type = FF_THREAD_SLICE;

                int ret = p_avcodec_open2(sw_ctx, c, options);
                if (ret < 0) {
                    fprintf(stderr, "[avcodec_bridge] SW avcodec_open2(%s) failed: %d\n", c->name ? c->name : "?", ret);
                    fflush(stderr);
                    p_avcodec_free_context(&sw_ctx);
                    p_av_buffer_unref(&hw_dev_ref);
                    return ret;
                }
                AVFrame *sw_frame = p_av_frame_alloc();
                if (!sw_frame) {
                    p_avcodec_free_context(&sw_ctx);
                    p_av_buffer_unref(&hw_dev_ref);
                    return AVERROR(ENOMEM);
                }
                BridgeEntry *b = (BridgeEntry *)calloc(1, sizeof(BridgeEntry));
                if (!b) {
                    p_av_frame_free(&sw_frame);
                    p_avcodec_free_context(&sw_ctx);
                    p_av_buffer_unref(&hw_dev_ref);
                    return AVERROR(ENOMEM);
                }
                b->refcount = 1;
                InitializeCriticalSection(&b->entry_lock);
                b->caller_ctx = avctx;
                b->codec = c;
                b->sw_ctx = sw_ctx;
                b->sw_frame = sw_frame;
                b->hw_device_ref = hw_dev_ref;
                b->d3d_dev = d3d_hw->device;
                b->d3d_ctx = d3d_hw->device_context;
                ID3D11Device_AddRef(b->d3d_dev);
                ID3D11DeviceContext_AddRef(b->d3d_ctx);
                b->lock = d3d_hw->lock;
                b->unlock = d3d_hw->unlock;
                b->lock_ctx = d3d_hw->lock_ctx;
                b->fps_stats_enabled = is_fps_stats_env_enabled();
                if (b->fps_stats_enabled) {
                    QueryPerformanceFrequency(&b->qpc_freq);
                }

                BOOL already_open = FALSE;
                int slot = -1;
                EnterCriticalSection(&g_lock);
                for (int i = 0; i < MAX_BRIDGES; ++i) {
                    if (g_bridges[i] && g_bridges[i]->caller_ctx == avctx) {
                        already_open = TRUE;
                        break;
                    }
                    if (slot < 0 && g_bridges[i] == NULL) slot = i;
                }
                if (!already_open && slot >= 0) {
                    g_bridges[slot] = b;
                }
                LeaveCriticalSection(&g_lock);

                if (already_open) {
                    bridge_release(b);
                    return 0;
                }
                if (slot < 0) {
                    bridge_release(b);
                    return AVERROR(ENOMEM);
                }

                sync_public_context(avctx, sw_ctx, c);
                sync_runtime_controls(avctx, sw_ctx);
                fprintf(stderr, "[avcodec_bridge] Opened D3D11VA->SW(%s) bridge (%dx%d) OK!\n",
                        c->name ? c->name : "?", avctx->width, avctx->height);
                fflush(stderr);
                return 0;
            }
        }
    }
    return p_avcodec_open2(avctx, codec, options);
}

int bridge_avcodec_close(AVCodecContext *avctx) {
    if (!ensure_funcs()) return -1;
    if (avctx) {
        BridgeEntry *removed = bridge_unregister(avctx);
        if (removed) {
            bridge_release(removed);
            avctx->codec = NULL;
        }
    }
    return p_avcodec_close(avctx);
}

int bridge_avcodec_send_packet(AVCodecContext *avctx, const AVPacket *avpkt) {
    if (!ensure_funcs()) return -1;
    BridgeEntry *b = bridge_acquire(avctx);
    if (!b) return p_avcodec_send_packet(avctx, avpkt);
    EnterCriticalSection(&b->entry_lock);
    sync_runtime_controls(b->sw_ctx, avctx);
    int ret = p_avcodec_send_packet(b->sw_ctx, avpkt);
    LeaveCriticalSection(&b->entry_lock);
    bridge_release(b);
    return ret;
}

int bridge_avcodec_receive_frame(AVCodecContext *avctx, AVFrame *frame) {
    if (!ensure_funcs()) return -1;
    BridgeEntry *b = bridge_acquire(avctx);
    if (!b) return p_avcodec_receive_frame(avctx, frame);
    if (!frame) {
        bridge_release(b);
        return AVERROR(EINVAL);
    }

    /* FFmpeg receive semantics: always unref caller's output frame before attempting decode. */
    p_av_frame_unref(frame);

    EnterCriticalSection(&b->entry_lock);
    int ret = p_avcodec_receive_frame(b->sw_ctx, b->sw_frame);
    if (ret < 0) {
        LeaveCriticalSection(&b->entry_lock);
        bridge_release(b);
        return ret;
    }

    int w = b->sw_frame->width;
    int h = b->sw_frame->height;
    if (!b->pool || b->pool->width != w || b->pool->height != h) {
        NV12Pool *new_pool = pool_create(b->hw_device_ref, w, h);
        if (!new_pool) {
            p_av_frame_unref(b->sw_frame);
            LeaveCriticalSection(&b->entry_lock);
            bridge_release(b);
            return AVERROR(ENOMEM);
        }
        pool_destroy(b->pool);
        b->pool = new_pool;
    }

    /* Allocate a slice exclusively from FFmpeg's AVHWFramesContext buffer pool (zero dual-allocator aliasing). */
    int gret = p_av_hwframe_get_buffer(b->pool->hw_frames_ref, frame, 0);
    if (gret == AVERROR(ENOMEM)) {
        /* All 16 slices in current pool are held by caller: allocate a fresh pool without overwriting live slices. */
        NV12Pool *fresh = pool_create(b->hw_device_ref, w, h);
        if (!fresh) {
            p_av_frame_unref(frame);
            p_av_frame_unref(b->sw_frame);
            LeaveCriticalSection(&b->entry_lock);
            bridge_release(b);
            return AVERROR(ENOMEM);
        }
        pool_destroy(b->pool);
        b->pool = fresh;
        gret = p_av_hwframe_get_buffer(b->pool->hw_frames_ref, frame, 0);
    }
    if (gret < 0 || !frame->data[0]) {
        p_av_frame_unref(frame);
        p_av_frame_unref(b->sw_frame);
        LeaveCriticalSection(&b->entry_lock);
        bridge_release(b);
        return (gret < 0) ? gret : AVERROR(ENOMEM);
    }

    NV12Pool *pool = b->pool;
    if (!pack_frame_to_nv12(b->sw_frame, pool->staging, pool->tex_w, pool->tex_h)) {
        p_av_frame_unref(frame);
        p_av_frame_unref(b->sw_frame);
        LeaveCriticalSection(&b->entry_lock);
        bridge_release(b);
        return AVERROR(EINVAL);
    }

    ID3D11Texture2D *dst_tex = (ID3D11Texture2D *)frame->data[0];
    UINT slice = (UINT)(intptr_t)frame->data[1];

    if (b->lock) b->lock(b->lock_ctx);
    ID3D11DeviceContext_UpdateSubresource(
        b->d3d_ctx, (ID3D11Resource *)dst_tex, slice, NULL, pool->staging, (UINT)pool->tex_w, 0);
    if (b->unlock) b->unlock(b->lock_ctx);

    int cpret = p_av_frame_copy_props(frame, b->sw_frame);
    if (cpret < 0) {
        p_av_frame_unref(frame);
        p_av_frame_unref(b->sw_frame);
        LeaveCriticalSection(&b->entry_lock);
        bridge_release(b);
        return cpret;
    }

    frame->format = AV_PIX_FMT_D3D11;
    frame->width = w;
    frame->height = h;
    sync_public_context(avctx, b->sw_ctx, b->codec);

    FpsStatsSnapshot fps_snap;
    BOOL emit_fps = take_fps_snapshot_locked(b, &fps_snap, FALSE);
    b->frame_count++;
    if (b->frame_count == 1 || (b->frame_count % 300) == 0) {
        fprintf(stderr, "[avcodec_bridge] Delivered frame #%llu (%dx%d fmt=%d -> D3D11 NV12 slice %u)\n",
                (unsigned long long)b->frame_count, w, h, b->sw_frame->format, slice);
        fflush(stderr);
    }

    p_av_frame_unref(b->sw_frame);
    LeaveCriticalSection(&b->entry_lock);
    if (emit_fps) emit_fps_stats_snapshot(&fps_snap);
    bridge_release(b);
    return 0;
}

void bridge_avcodec_flush_buffers(AVCodecContext *avctx) {
    if (!ensure_funcs()) return;
    BridgeEntry *b = bridge_acquire(avctx);
    if (!b) {
        p_avcodec_flush_buffers(avctx);
        return;
    }
    EnterCriticalSection(&b->entry_lock);
    p_avcodec_flush_buffers(b->sw_ctx);
    LeaveCriticalSection(&b->entry_lock);
    bridge_release(b);
}

void bridge_avcodec_free_context(AVCodecContext **avctx) {
    if (!ensure_funcs() || !avctx) return;
    AVCodecContext *ctx = *avctx;
    if (ctx) {
        BridgeEntry *removed = bridge_unregister(ctx);
        if (removed) {
            bridge_release(removed);
            ctx->codec = NULL;
        }
    }
    p_avcodec_free_context(avctx);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, void *reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
        InitializeCriticalSection(&g_lock);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (reserved == NULL) {
            DeleteCriticalSection(&g_lock);
        }
    }
    return TRUE;
}
