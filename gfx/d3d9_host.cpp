/*
 * Clean-room 32-to-64-bit Direct3D 9 host bridge, struct marshalers,
 * persistent shadow lock pools, frame pacer, and DXVK integration for lb3-clean.
 */
#include "d3d9_internal.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#ifdef __ANDROID__
#include <dlfcn.h>
#endif
#include <map>
#include <mutex>
#include <unordered_map>

extern "C" {
IDirect3D9 *Direct3DCreate9(UINT nSDKVersion);
}

std::atomic<uint32_t> g_d3d9_frame_draws{0};

/* ---- Compile-time ABI layout verification (x86-32 Windows vs ARM64 LP64 DXVK) ---- */
static_assert(sizeof(D3DVIEWPORT9)        == 24,   "D3DVIEWPORT9 ABI mismatch");
static_assert(sizeof(D3DMATERIAL9)        == 68,   "D3DMATERIAL9 ABI mismatch");
static_assert(sizeof(D3DLIGHT9)           == 104,  "D3DLIGHT9 ABI mismatch");
static_assert(sizeof(D3DCAPS9)            == 304,  "D3DCAPS9 ABI mismatch");
static_assert(sizeof(D3DSURFACE_DESC)     == 32,   "D3DSURFACE_DESC ABI mismatch");
static_assert(sizeof(D3DVOLUME_DESC)      == 28,   "D3DVOLUME_DESC ABI mismatch");
static_assert(sizeof(D3DVERTEXBUFFER_DESC)== 24,   "D3DVERTEXBUFFER_DESC ABI mismatch");
static_assert(sizeof(D3DINDEXBUFFER_DESC) == 20,   "D3DINDEXBUFFER_DESC ABI mismatch");
static_assert(sizeof(D3DDISPLAYMODE)      == 16,   "D3DDISPLAYMODE ABI mismatch");
static_assert(sizeof(D3DVERTEXELEMENT9)   == 8,    "D3DVERTEXELEMENT9 ABI mismatch");
static_assert(sizeof(RECT)                == 16,   "RECT ABI mismatch");
static_assert(sizeof(D3DRECT)             == 16,   "D3DRECT ABI mismatch");
static_assert(sizeof(POINT)               == 8,    "POINT ABI mismatch");
static_assert(sizeof(D3DBOX)              == 24,   "D3DBOX ABI mismatch");
static_assert(sizeof(PALETTEENTRY)        == 4,    "PALETTEENTRY ABI mismatch");
static_assert(sizeof(D3DGAMMARAMP)        == 1536, "D3DGAMMARAMP ABI mismatch");
static_assert(sizeof(D3DMATRIX)           == 64,   "D3DMATRIX ABI mismatch");
static_assert(sizeof(GUID)                == 16,   "GUID ABI mismatch");
static_assert(sizeof(D3DRASTER_STATUS)    == 8,    "D3DRASTER_STATUS ABI mismatch");
static_assert(sizeof(D3DCLIPSTATUS9)      == 8,    "D3DCLIPSTATUS9 ABI mismatch");

namespace {

/* ---- Saved guest presentation metadata ---- */
struct GuestPresentInfo {
    uint32_t guest_hwnd       = 0u;
    uint32_t guest_windowed   = 1u;
    uint32_t guest_refresh_hz = 0u;
};

std::mutex g_state_lock;
GuestPresentInfo g_dev_present_info;
uint32_t g_focus_hwnd = 0u;

/* ---- Persistent shadow buffer pools (VB/IB, 2D surfaces/textures, 3D volumes) ---- */
struct BufShadow {
    uint32_t guest_va        = 0u;
    uint32_t capacity        = 0u;
    DWORD    usage           = 0u;
    void    *locked_host     = nullptr;
    uint32_t lock_offset     = 0u;
    uint32_t lock_size       = 0u;
    DWORD    lock_flags      = 0u;
    bool     locked          = false;
};

struct RectShadow {
    uint32_t guest_va        = 0u;
    uint32_t capacity        = 0u;
    void    *locked_host     = nullptr;
    INT      host_pitch      = 0;
    uint32_t row_bytes       = 0u;
    uint32_t num_rows        = 0u;
    DWORD    lock_flags      = 0u;
    bool     locked          = false;
};

struct BoxShadow {
    uint32_t guest_va        = 0u;
    uint32_t capacity        = 0u;
    void    *locked_host     = nullptr;
    INT      row_pitch       = 0;
    INT      slice_pitch     = 0;
    uint32_t row_bytes       = 0u;
    uint32_t num_rows        = 0u;
    uint32_t num_slices      = 0u;
    DWORD    lock_flags      = 0u;
    bool     locked          = false;
};

std::mutex g_shadow_lock;
std::unordered_map<void *, BufShadow>               g_buf_shadows;
std::map<std::pair<void *, uint32_t>, RectShadow>   g_rect_shadows;
std::map<std::pair<void *, uint32_t>, BoxShadow>    g_box_shadows;

/* ---- Frame pacer & FPS telemetry ---- */
struct timespec g_next_present   = {0, 0};
bool            g_pacer_armed    = false;
struct timespec g_prev_frame_ts  = {0, 0};
bool            g_has_prev_frame = false;
struct timespec g_fps_hud_start  = {0, 0};
uint32_t        g_fps_hud_frames = 0u;
struct timespec g_fps_log_start  = {0, 0};
uint32_t        g_fps_log_frames = 0u;
bool            g_fps_inited     = false;

static inline int64_t ts_diff_ns(const struct timespec &a, const struct timespec &b) {
    return static_cast<int64_t>(a.tv_sec - b.tv_sec) * 1000000000LL
         + static_cast<int64_t>(a.tv_nsec - b.tv_nsec);
}

static inline void ts_add_ns(struct timespec &ts, int64_t ns) {
    ts.tv_sec  += static_cast<time_t>(ns / 1000000000LL);
    ts.tv_nsec += static_cast<long>(ns % 1000000000LL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    } else if (ts.tv_nsec < 0L) {
        ts.tv_sec -= 1;
        ts.tv_nsec += 1000000000L;
    }
}

static inline int64_t ts_to_ns(const struct timespec &ts) {
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

static inline struct timespec ns_to_ts(int64_t ns) {
    struct timespec ts{};
    ts.tv_sec  = static_cast<time_t>(ns / 1000000000LL);
    ts.tv_nsec = static_cast<long>(ns % 1000000000LL);
    if (ts.tv_nsec < 0L) {
        ts.tv_sec -= 1;
        ts.tv_nsec += 1000000000L;
    }
    return ts;
}

#ifdef __ANDROID__
typedef int (*DxvkGetDisplayTimingFn)(uint64_t *, uint64_t *, uint64_t *);
static DxvkGetDisplayTimingFn resolve_dxvk_display_timing(void) {
    static bool s_probed = false;
    static DxvkGetDisplayTimingFn s_fn = nullptr;
    if (!s_probed) {
        s_fn = reinterpret_cast<DxvkGetDisplayTimingFn>(
            dlsym(RTLD_DEFAULT, "dxvk_get_display_timing"));
        s_probed = true;
    }
    return s_fn;
}
#endif

void present_pace_and_meter(void) {
    struct timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);

    int cap = vm_target_fps();
    if (cap > 0) {
        int64_t frame_ns = 1000000000LL / static_cast<int64_t>(cap);
        uint64_t hw_actual = 0, hw_refresh = 0, hw_period = 0;
        bool has_hw_timing = false;
#ifdef __ANDROID__
        DxvkGetDisplayTimingFn timing_fn = resolve_dxvk_display_timing();
        if (timing_fn && timing_fn(&hw_actual, &hw_refresh, &hw_period) == 1 &&
            hw_period >= 10000000ull && hw_period <= 100000000ull) {
            frame_ns = static_cast<int64_t>(hw_period);
            has_hw_timing = true;
        }
#endif
        if (!g_pacer_armed) {
            g_next_present = now;
            ts_add_ns(g_next_present, frame_ns);
            g_pacer_armed = true;
        } else {
            if (has_hw_timing) {
                /* Phase-lock CPU wakeup to (hardware VSync - refresh/3) so each frame
                 * starts ~5.5 ms before the prior VSync, maximizing combined CPU+GPU
                 * pipeline headroom (~38.8 ms inside a 33.3 ms 30 FPS cadence) while
                 * VK_GOOGLE_display_timing holds fast frames cleanly to the target VSync. */
                int64_t lead_ns = static_cast<int64_t>(hw_refresh / 3ull);
                int64_t anchor  = static_cast<int64_t>(hw_actual) - lead_ns;
                int64_t target  = ts_to_ns(g_next_present);
                int64_t err     = (target - anchor) % frame_ns;
                if (err < 0) err += frame_ns;
                if (err > frame_ns / 2) err -= frame_ns;
                int64_t step = err / 4;
                if (step >  2000000LL) step =  2000000LL;
                if (step < -2000000LL) step = -2000000LL;
                g_next_present = ns_to_ts(target - step);
            }
            int64_t ahead_ns = ts_diff_ns(g_next_present, now);
            if (ahead_ns > 0 && ahead_ns < frame_ns * 3) {
                /* Zero-spin monotonic sleep to target deadline */
                while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &g_next_present, nullptr) == EINTR) {}
                clock_gettime(CLOCK_MONOTONIC, &now);
                ts_add_ns(g_next_present, frame_ns);
            } else {
                /* Fell behind (loading hitch or cap changed): resync deadline cleanly */
                g_next_present = now;
                ts_add_ns(g_next_present, frame_ns);
            }
        }
    } else {
        g_pacer_armed = false;
    }

    uint32_t frame_draws = g_d3d9_frame_draws.exchange(0u, std::memory_order_relaxed);
    if (g_has_prev_frame) {
        int64_t dt_ns = ts_diff_ns(now, g_prev_frame_ts);
        if (dt_ns > 0) {
            vpad_record_frame(static_cast<float>(dt_ns) * 1e-6f, frame_draws);
        }
    }
    g_prev_frame_ts  = now;
    g_has_prev_frame = true;

    if (!g_fps_inited) {
        g_fps_hud_start = now;
        g_fps_log_start = now;
        g_fps_hud_frames = 0u;
        g_fps_log_frames = 0u;
        g_fps_inited = true;
    }
    g_fps_hud_frames++;
    g_fps_log_frames++;

    int64_t hud_ns = ts_diff_ns(now, g_fps_hud_start);
    if (hud_ns >= 500000000LL) { /* Update HUD every 0.5s */
        float fps = static_cast<float>(g_fps_hud_frames) * 1e9f / static_cast<float>(hud_ns);
        vpad_set_live_fps(fps);
        g_fps_hud_start  = now;
        g_fps_hud_frames = 0u;
    }

    int64_t log_ns = ts_diff_ns(now, g_fps_log_start);
    if (log_ns >= 3000000000LL) { /* Log 3-second FPS window */
        float fps = static_cast<float>(g_fps_log_frames) * 1e9f / static_cast<float>(log_ns);
        VM_LOG("D3D9 FPS: %.1f (cap=%d, eco=%d)", fps, cap, vm_eco_mode());
        g_fps_log_start  = now;
        g_fps_log_frames = 0u;
    }
}

/* ---- D3D9 format metrics for 2D/3D shadow lock sizing ---- */
void format_row_metrics(D3DFORMAT fmt, uint32_t w, uint32_t h,
                        uint32_t *out_row_bytes, uint32_t *out_rows) {
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;

    const uint32_t f = static_cast<uint32_t>(fmt);
    const uint32_t fourcc_ati1 = MAKEFOURCC('A', 'T', 'I', '1');
    const uint32_t fourcc_ati2 = MAKEFOURCC('A', 'T', 'I', '2');
    const uint32_t fourcc_ast4 = MAKEFOURCC('A', 'S', 'T', '4');
    const uint32_t fourcc_etc8 = MAKEFOURCC('E', 'T', 'C', '8');

    if (f == D3DFMT_DXT1 || f == fourcc_ati1) {
        *out_row_bytes = ((w + 3u) / 4u) * 8u;
        *out_rows      = (h + 3u) / 4u;
        return;
    }
    if (f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5
        || f == fourcc_ati2 || f == fourcc_ast4 || f == fourcc_etc8) {
        *out_row_bytes = ((w + 3u) / 4u) * 16u;
        *out_rows      = (h + 3u) / 4u;
        return;
    }

    uint32_t bpp = 4u;
    switch (fmt) {
        case D3DFMT_R3G3B2:
        case D3DFMT_A8:
        case D3DFMT_P8:
        case D3DFMT_L8:
        case D3DFMT_A4L4:
            bpp = 1u;
            break;
        case D3DFMT_R5G6B5:
        case D3DFMT_X1R5G5B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_A4R4G4B4:
        case D3DFMT_A8R3G3B2:
        case D3DFMT_X4R4G4B4:
        case D3DFMT_A8P8:
        case D3DFMT_A8L8:
        case D3DFMT_V8U8:
        case D3DFMT_L6V5U5:
        case D3DFMT_D16_LOCKABLE:
        case D3DFMT_D15S1:
        case D3DFMT_D16:
        case D3DFMT_L16:
        case D3DFMT_R16F:
        case D3DFMT_INDEX16:
        case D3DFMT_YUY2:
        case D3DFMT_UYVY:
            bpp = 2u;
            break;
        case D3DFMT_R8G8B8:
            bpp = 3u;
            break;
        case D3DFMT_A16B16G16R16:
        case D3DFMT_Q16W16V16U16:
        case D3DFMT_G32R32F:
        case D3DFMT_A16B16G16R16F:
            bpp = 8u;
            break;
        case D3DFMT_A32B32G32R32F:
            bpp = 16u;
            break;
        default:
            bpp = 4u;
            break;
    }
    *out_row_bytes = w * bpp;
    *out_rows      = h;
}

/* ---- 32-bit <-> 64-bit D3DPRESENT_PARAMETERS marshaling ---- */
void read_present_params32(uint32_t va, D3DPRESENT_PARAMETERS *out_pp, GuestPresentInfo *out_info) {
    std::memset(out_pp, 0, sizeof(*out_pp));
    out_pp->BackBufferWidth            = vm_r32(va +  0u);
    out_pp->BackBufferHeight           = vm_r32(va +  4u);
    out_pp->BackBufferFormat           = static_cast<D3DFORMAT>(vm_r32(va + 8u));
    out_pp->BackBufferCount            = vm_r32(va + 12u);
    out_pp->MultiSampleType            = static_cast<D3DMULTISAMPLE_TYPE>(vm_r32(va + 16u));
    out_pp->MultiSampleQuality         = vm_r32(va + 20u);
    out_pp->SwapEffect                 = static_cast<D3DSWAPEFFECT>(vm_r32(va + 24u));
    uint32_t guest_hwnd                = vm_r32(va + 28u);
    out_pp->Windowed                   = static_cast<WINBOOL>(vm_r32(va + 32u));
    out_pp->EnableAutoDepthStencil     = static_cast<WINBOOL>(vm_r32(va + 36u));
    out_pp->AutoDepthStencilFormat     = static_cast<D3DFORMAT>(vm_r32(va + 40u));
    out_pp->Flags                      = vm_r32(va + 44u);
    out_pp->FullScreen_RefreshRateInHz = vm_r32(va + 48u);
    out_pp->PresentationInterval       = vm_r32(va + 52u);

    if (out_info) {
        out_info->guest_hwnd       = guest_hwnd ? guest_hwnd : win32_main_hwnd();
        out_info->guest_windowed   = static_cast<uint32_t>(out_pp->Windowed);
        out_info->guest_refresh_hz = out_pp->FullScreen_RefreshRateInHz;
    }

    out_pp->hDeviceWindow = static_cast<HWND>(host_sdl_window());
#ifdef __ANDROID__
    /* Android owns the fullscreen surface; keep Windowed=TRUE so DXVK blits/scales cleanly. */
    out_pp->Windowed                   = TRUE;
    out_pp->FullScreen_RefreshRateInHz = 0u;
#endif
    if (vm_target_fps() > 0) {
        /* Let our monotonic clock_nanosleep pacer control cadence without double-vsync stalls. */
        out_pp->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    }
}

void write_present_params32(uint32_t va, const D3DPRESENT_PARAMETERS &pp, const GuestPresentInfo &info) {
    if (!va) return;
    vm_w32(va +  0u, pp.BackBufferWidth);
    vm_w32(va +  4u, pp.BackBufferHeight);
    vm_w32(va +  8u, static_cast<uint32_t>(pp.BackBufferFormat));
    vm_w32(va + 12u, pp.BackBufferCount);
    vm_w32(va + 16u, static_cast<uint32_t>(pp.MultiSampleType));
    vm_w32(va + 20u, pp.MultiSampleQuality);
    vm_w32(va + 24u, static_cast<uint32_t>(pp.SwapEffect));
    vm_w32(va + 28u, info.guest_hwnd ? info.guest_hwnd : win32_main_hwnd());
    vm_w32(va + 32u, static_cast<uint32_t>(pp.Windowed));
    vm_w32(va + 36u, static_cast<uint32_t>(pp.EnableAutoDepthStencil));
    vm_w32(va + 40u, static_cast<uint32_t>(pp.AutoDepthStencilFormat));
    vm_w32(va + 44u, pp.Flags);
    vm_w32(va + 48u, pp.FullScreen_RefreshRateInHz);
    vm_w32(va + 52u, pp.PresentationInterval);
}

/* ---- Generic 2D Rect shadow lock / unlock helper ---- */
HRESULT lock_rect_shadow(void *host_obj, uint32_t sub, D3DFORMAT fmt, uint32_t surf_w, uint32_t surf_h,
                         const RECT *rect, DWORD flags, uint32_t out_lr_va,
                         const std::function<HRESULT(D3DLOCKED_RECT *, const RECT *)> &lock_fn) {
    D3DLOCKED_RECT lr{};
    HRESULT hr = lock_fn(&lr, rect);
    if (FAILED(hr)) {
        if (out_lr_va) {
            vm_w32(out_lr_va + 0u, 0u);
            vm_w32(out_lr_va + 4u, 0u);
        }
        return hr;
    }

    uint32_t rw = surf_w;
    uint32_t rh = surf_h;
    if (rect) {
        rw = (rect->right  > rect->left) ? static_cast<uint32_t>(rect->right  - rect->left) : 1u;
        rh = (rect->bottom > rect->top)  ? static_cast<uint32_t>(rect->bottom - rect->top)  : 1u;
    }
    uint32_t row_bytes = 0u, num_rows = 0u;
    format_row_metrics(fmt, rw, rh, &row_bytes, &num_rows);

    uint32_t abs_pitch = (lr.Pitch >= 0) ? static_cast<uint32_t>(lr.Pitch)
                                         : static_cast<uint32_t>(-lr.Pitch);
    if (abs_pitch < row_bytes)
        abs_pitch = row_bytes;
    uint32_t need_bytes = abs_pitch * num_rows;
    if (need_bytes == 0u) need_bytes = 16u;

    std::lock_guard<std::mutex> lock(g_shadow_lock);
    auto key = std::make_pair(host_obj, sub);
    RectShadow &sh = g_rect_shadows[key];
    if (sh.capacity < need_bytes) {
        if (sh.guest_va) vm_heap_free(sh.guest_va);
        sh.guest_va = vm_heap_alloc(need_bytes + 16u, false);
        if (!sh.guest_va)
            vm_panic("d3d9_host: out of guest heap for surface lock (%u bytes)", need_bytes);
        sh.capacity = need_bytes;
    }

    sh.locked_host = lr.pBits;
    sh.host_pitch  = lr.Pitch;
    sh.row_bytes   = row_bytes;
    sh.num_rows    = num_rows;
    sh.lock_flags  = flags;
    sh.locked      = true;

    if (lr.pBits && !(flags & D3DLOCK_DISCARD)) {
        uint8_t *dst = vm_arena() + sh.guest_va;
        const uint8_t *src = static_cast<const uint8_t *>(lr.pBits);
        if (lr.Pitch > 0 && static_cast<uint32_t>(lr.Pitch) == abs_pitch) {
            std::memcpy(dst, src, need_bytes);
        } else {
            for (uint32_t y = 0u; y < num_rows; y++) {
                std::memcpy(dst + y * abs_pitch, src + static_cast<ptrdiff_t>(y) * lr.Pitch, row_bytes);
            }
        }
    }

    if (out_lr_va) {
        vm_w32(out_lr_va + 0u, abs_pitch);
        vm_w32(out_lr_va + 4u, sh.guest_va);
    }
    return hr;
}

void unlock_rect_shadow(void *host_obj, uint32_t sub) {
    std::lock_guard<std::mutex> lock(g_shadow_lock);
    auto it = g_rect_shadows.find(std::make_pair(host_obj, sub));
    if (it == g_rect_shadows.end() || !it->second.locked)
        return;

    RectShadow &sh = it->second;
    if (!(sh.lock_flags & D3DLOCK_READONLY) && sh.locked_host && sh.guest_va) {
        uint32_t abs_pitch = (sh.host_pitch >= 0) ? static_cast<uint32_t>(sh.host_pitch)
                                                  : static_cast<uint32_t>(-sh.host_pitch);
        if (abs_pitch < sh.row_bytes) abs_pitch = sh.row_bytes;
        const uint8_t *src = vm_arena() + sh.guest_va;
        uint8_t *dst = static_cast<uint8_t *>(sh.locked_host);
        if (sh.host_pitch > 0 && static_cast<uint32_t>(sh.host_pitch) == abs_pitch) {
            std::memcpy(dst, src, abs_pitch * sh.num_rows);
        } else {
            for (uint32_t y = 0u; y < sh.num_rows; y++) {
                std::memcpy(dst + static_cast<ptrdiff_t>(y) * sh.host_pitch, src + y * abs_pitch, sh.row_bytes);
            }
        }
    }
    sh.locked = false;
    sh.locked_host = nullptr;
}

/* ---- Generic 3D Box shadow lock / unlock helper ---- */
HRESULT lock_box_shadow(void *host_obj, uint32_t sub, const D3DVOLUME_DESC &desc,
                        const D3DBOX *box, DWORD flags, uint32_t out_lb_va,
                        const std::function<HRESULT(D3DLOCKED_BOX *, const D3DBOX *)> &lock_fn) {
    D3DLOCKED_BOX lb{};
    HRESULT hr = lock_fn(&lb, box);
    if (FAILED(hr)) {
        if (out_lb_va) {
            vm_w32(out_lb_va + 0u, 0u);
            vm_w32(out_lb_va + 4u, 0u);
            vm_w32(out_lb_va + 8u, 0u);
        }
        return hr;
    }

    uint32_t bw = box ? (box->Right  > box->Left  ? box->Right  - box->Left  : 1u) : desc.Width;
    uint32_t bh = box ? (box->Bottom > box->Top   ? box->Bottom - box->Top   : 1u) : desc.Height;
    uint32_t bd = box ? (box->Back   > box->Front ? box->Back   - box->Front : 1u) : desc.Depth;
    if (bd == 0u) bd = 1u;

    uint32_t row_bytes = 0u, num_rows = 0u;
    format_row_metrics(desc.Format, bw, bh, &row_bytes, &num_rows);
    uint32_t rpitch = (lb.RowPitch   > 0) ? static_cast<uint32_t>(lb.RowPitch)   : row_bytes;
    uint32_t spitch = (lb.SlicePitch > 0) ? static_cast<uint32_t>(lb.SlicePitch) : rpitch * num_rows;
    if (spitch < rpitch * num_rows) spitch = rpitch * num_rows;
    uint32_t need_bytes = spitch * bd;
    if (need_bytes == 0u) need_bytes = 16u;

    std::lock_guard<std::mutex> lock(g_shadow_lock);
    auto key = std::make_pair(host_obj, sub);
    BoxShadow &sh = g_box_shadows[key];
    if (sh.capacity < need_bytes) {
        if (sh.guest_va) vm_heap_free(sh.guest_va);
        sh.guest_va = vm_heap_alloc(need_bytes + 16u, false);
        if (!sh.guest_va)
            vm_panic("d3d9_host: out of guest heap for volume lock (%u bytes)", need_bytes);
        sh.capacity = need_bytes;
    }

    sh.locked_host = lb.pBits;
    sh.row_pitch   = static_cast<INT>(rpitch);
    sh.slice_pitch = static_cast<INT>(spitch);
    sh.row_bytes   = row_bytes;
    sh.num_rows    = num_rows;
    sh.num_slices  = bd;
    sh.lock_flags  = flags;
    sh.locked      = true;

    if (lb.pBits && !(flags & D3DLOCK_DISCARD)) {
        std::memcpy(vm_arena() + sh.guest_va, lb.pBits, need_bytes);
    }

    if (out_lb_va) {
        vm_w32(out_lb_va + 0u, rpitch);
        vm_w32(out_lb_va + 4u, spitch);
        vm_w32(out_lb_va + 8u, sh.guest_va);
    }
    return hr;
}

void unlock_box_shadow(void *host_obj, uint32_t sub) {
    std::lock_guard<std::mutex> lock(g_shadow_lock);
    auto it = g_box_shadows.find(std::make_pair(host_obj, sub));
    if (it == g_box_shadows.end() || !it->second.locked)
        return;

    BoxShadow &sh = it->second;
    if (!(sh.lock_flags & D3DLOCK_READONLY) && sh.locked_host && sh.guest_va) {
        uint32_t total = static_cast<uint32_t>(sh.slice_pitch) * sh.num_slices;
        std::memcpy(sh.locked_host, vm_arena() + sh.guest_va, total);
    }
    sh.locked = false;
    sh.locked_host = nullptr;
}

/* ---- Generic VB/IB shadow lock / unlock helper (lock-free O(1) via ComProxySlot) ---- */
template <typename BufT, typename DescT>
void lock_buffer_shadow(X86Ctx *ctx) {
    ComProxySlot *slot = com_unwrap_slot(vm_arg(ctx, 0));
    auto *buf = slot ? static_cast<BufT *>(slot->host.load(std::memory_order_acquire)) : nullptr;
    if (!buf) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }

    UINT     offset = vm_arg(ctx, 1);
    UINT     size   = vm_arg(ctx, 2);
    uint32_t out_va = vm_arg(ctx, 3);
    DWORD    flags  = vm_arg(ctx, 4);

    void *host_ptr = nullptr;
    HRESULT hr = buf->Lock(offset, size, &host_ptr, flags);
    if (FAILED(hr) || !host_ptr) {
        if (out_va) vm_w32(out_va, 0u);
        vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
        return;
    }

    BufShadow *sh = static_cast<BufShadow *>(slot->buf_shadow);
    if (__builtin_expect(!sh, 0)) {
        sh = new BufShadow();
        DescT desc{};
        buf->GetDesc(&desc);
        sh->capacity = desc.Size ? desc.Size : (offset + size);
        sh->usage    = desc.Usage;
        uint32_t alloc_sz = sh->capacity ? sh->capacity : 64u;
        sh->guest_va = vm_heap_alloc(alloc_sz + 16u, false);
        if (!sh->guest_va)
            vm_panic("d3d9_host: out of guest heap for buffer shadow (%u bytes)", alloc_sz);
        slot->buf_shadow = sh;
    }

    uint32_t actual_sz = (size == 0u) ? (sh->capacity > offset ? sh->capacity - offset : 0u) : size;
    if (__builtin_expect(offset + actual_sz > sh->capacity, 0)) {
        uint32_t new_cap = offset + actual_sz;
        uint32_t new_va  = vm_heap_realloc(sh->guest_va, new_cap + 16u, false);
        if (!new_va)
            vm_panic("d3d9_host: out of guest heap growing buffer shadow (%u bytes)", new_cap);
        sh->guest_va = new_va;
        sh->capacity = new_cap;
    }

    const bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                            || (((sh->usage & D3DUSAGE_WRITEONLY) != 0u) && ((flags & D3DLOCK_READONLY) == 0u));
    if (!skip_readback && actual_sz > 0u) {
        std::memcpy(vm_arena() + sh->guest_va + offset, host_ptr, actual_sz);
    }

    sh->locked_host = host_ptr;
    sh->lock_offset = offset;
    sh->lock_size   = actual_sz;
    sh->lock_flags  = flags;
    sh->locked      = true;

    if (out_va)
        vm_w32(out_va, sh->guest_va + offset);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

template <typename BufT>
void unlock_buffer_shadow(X86Ctx *ctx) {
    ComProxySlot *slot = com_unwrap_slot(vm_arg(ctx, 0));
    auto *buf = slot ? static_cast<BufT *>(slot->host.load(std::memory_order_acquire)) : nullptr;
    if (!buf) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 1u); return; }

    BufShadow *sh = static_cast<BufShadow *>(slot->buf_shadow);
    if (__builtin_expect(sh && sh->locked, 1)) {
        if (!(sh->lock_flags & D3DLOCK_READONLY) && sh->locked_host && sh->lock_size > 0u) {
            std::memcpy(sh->locked_host, vm_arena() + sh->guest_va + sh->lock_offset, sh->lock_size);
        }
        sh->locked      = false;
        sh->locked_host = nullptr;
    }

    HRESULT hr = buf->Unlock();
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 1u);
}

/* ---- Optional save/gpu_vendor.txt override for desktop GPU ID spoofing ---- */
void apply_adapter_vendor_profile(D3DADAPTER_IDENTIFIER9 *id) {
    char vendor[64] = "";
    char path[1200];
    if (g_vm_save_dir[0])
        std::snprintf(path, sizeof(path), "%s/gpu_vendor.txt", g_vm_save_dir);
    else
        std::snprintf(path, sizeof(path), "save/gpu_vendor.txt");

    if (FILE *f = std::fopen(path, "r")) {
        if (std::fgets(vendor, sizeof(vendor), f)) {
            size_t n = std::strlen(vendor);
            while (n > 0 && (vendor[n - 1] == '\n' || vendor[n - 1] == '\r' || vendor[n - 1] == ' '))
                vendor[--n] = '\0';
        }
        std::fclose(f);
    }

    /* Keep native strings if user explicitly requests "native" */
    if (std::strcmp(vendor, "native") == 0)
        return;

    const char *driver_name = "nvldumd.dll";
    const char *desc_name   = "NVIDIA GeForce GTX 1080";
    DWORD vendor_id = 0x10DEu;
    DWORD device_id = 0x1B80u;

    if (std::strcmp(vendor, "amd") == 0 || std::strcmp(vendor, "ati") == 0) {
        driver_name = "aticfx32.dll";
        desc_name   = "AMD Radeon RX 580";
        vendor_id   = 0x1002u;
        device_id   = 0x67DFu;
    } else if (std::strcmp(vendor, "intel") == 0) {
        driver_name = "igdumdim32.dll";
        desc_name   = "Intel(R) HD Graphics 530";
        vendor_id   = 0x8086u;
        device_id   = 0x1912u;
    }

    std::snprintf(id->Driver, sizeof(id->Driver), "%s", driver_name);
    std::snprintf(id->Description, sizeof(id->Description), "%s", desc_name);
    if (!id->DeviceName[0])
        std::snprintf(id->DeviceName, sizeof(id->DeviceName), "\\\\.\\DISPLAY1");
    id->VendorId = vendor_id;
    id->DeviceId = device_id;
    id->SubSysId = 0u;
    id->Revision = 0xA1u;
    id->DriverVersion.QuadPart = (27ULL << 48) | (21ULL << 32) | (14ULL << 16) | 5671ULL;
    id->WHQLLevel = 0u;
}

/* ---- Direct3DCreate9 & D3DPERF Win32 exports ---- */
void thunk_Direct3DCreate9(X86Ctx *ctx) {
    UINT sdk_ver = vm_arg(ctx, 0);
    host_sdl_init();
    vpad_init_config();

    IDirect3D9 *d3d = Direct3DCreate9(sdk_ver);
    if (!d3d) {
        VM_LOG("Direct3DCreate9(sdk=%u) failed", sdk_ver);
        vm_ret_stdcall(ctx, 0u, 1u);
        return;
    }
    bc_emulating(d3d);
    uint32_t va = com_wrap(d3d, D3D9_IFACE_IDirect3D9);
    VM_LOG("Direct3DCreate9(sdk=%u) -> guest 0x%08x (host %p)", sdk_ver, va, (void *)d3d);
    vm_ret_stdcall(ctx, va, 1u);
}

void thunk_D3DPERF_BeginEvent(X86Ctx *ctx)        { vm_ret_stdcall(ctx, 0u, 2u); }
void thunk_D3DPERF_EndEvent(X86Ctx *ctx)          { vm_ret_stdcall(ctx, 0u, 0u); }
void thunk_D3DPERF_SetMarker(X86Ctx *ctx)         { ctx->esp += 4u + 4u * 2u; }
void thunk_D3DPERF_SetRegion(X86Ctx *ctx)         { ctx->esp += 4u + 4u * 2u; }
void thunk_D3DPERF_QueryRepeatFrame(X86Ctx *ctx)  { vm_ret_stdcall(ctx, 0u, 0u); }
void thunk_D3DPERF_SetOptions(X86Ctx *ctx)        { ctx->esp += 4u + 4u * 1u; }
void thunk_D3DPERF_GetStatus(X86Ctx *ctx)         { vm_ret_stdcall(ctx, 0u, 0u); }

static const Win32Export kD3d9Exports[] = {
    { "d3d9.dll", "Direct3DCreate9",          thunk_Direct3DCreate9 },
    { "d3d9.dll", "D3DPERF_BeginEvent",       thunk_D3DPERF_BeginEvent },
    { "d3d9.dll", "D3DPERF_EndEvent",         thunk_D3DPERF_EndEvent },
    { "d3d9.dll", "D3DPERF_SetMarker",        thunk_D3DPERF_SetMarker },
    { "d3d9.dll", "D3DPERF_SetRegion",        thunk_D3DPERF_SetRegion },
    { "d3d9.dll", "D3DPERF_QueryRepeatFrame", thunk_D3DPERF_QueryRepeatFrame },
    { "d3d9.dll", "D3DPERF_SetOptions",       thunk_D3DPERF_SetOptions },
    { "d3d9.dll", "D3DPERF_GetStatus",        thunk_D3DPERF_GetStatus },
    { nullptr,    nullptr,                    nullptr }
};

} // namespace

/* ---- Resource destruction cleanup ---- */
void d3d9_on_host_destroy(void *host_obj) {
    if (!host_obj) return;
    std::lock_guard<std::mutex> lock(g_shadow_lock);

    auto bit = g_buf_shadows.find(host_obj);
    if (bit != g_buf_shadows.end()) {
        if (bit->second.guest_va)
            vm_heap_free(bit->second.guest_va);
        g_buf_shadows.erase(bit);
    }

    for (auto it = g_rect_shadows.begin(); it != g_rect_shadows.end();) {
        if (it->first.first == host_obj) {
            if (it->second.guest_va)
                vm_heap_free(it->second.guest_va);
            it = g_rect_shadows.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = g_box_shadows.begin(); it != g_box_shadows.end();) {
        if (it->first.first == host_obj) {
            if (it->second.guest_va)
                vm_heap_free(it->second.guest_va);
            it = g_box_shadows.erase(it);
        } else {
            ++it;
        }
    }
}

/* ---- Public bridge initialization ---- */
extern "C" void gfx_d3d9_init(void) {
    com_proxy_init();
    d3d9_register_generated_vtables();
    win32_register_exports(kD3d9Exports);
}

/* ============================================================================
 * Shared IUnknown & IDirect3DResource9 Hooks
 * ============================================================================ */

void d3d9_hook_IUnknown_QueryInterface(X86Ctx *ctx) {
    uint32_t self_va = vm_arg(ctx, 0);
    uint32_t iid_va  = vm_arg(ctx, 1);
    uint32_t out_va  = vm_arg(ctx, 2);
    auto *unk = com_unwrap_as<IUnknown>(self_va);
    if (!unk || !iid_va || !out_va) {
        if (out_va) vm_w32(out_va, 0u);
        vm_ret_stdcall(ctx, static_cast<uint32_t>(E_POINTER), 3u);
        return;
    }

    GUID iid{};
    std::memcpy(&iid, vm_ptr(iid_va), sizeof(GUID));

    void *host_out = nullptr;
    HRESULT hr = unk->QueryInterface(iid, &host_out);
    if (SUCCEEDED(hr) && host_out) {
        D3D9IfaceId target = com_get_iface(self_va);
        D3D9IfaceId mapped = D3D9_IFACE_COUNT;
        if (com_iid_to_iface(iid, &mapped)) {
            target = mapped;
        } else if (iid == IID_IDirect3DResource9 || iid == IID_IDirect3DBaseTexture9) {
            vm_w32(out_va, com_wrap_resource(static_cast<IDirect3DResource9 *>(host_out)));
            vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
            return;
        }
        vm_w32(out_va, com_wrap(host_out, target));
    } else {
        vm_w32(out_va, 0u);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IUnknown_AddRef(X86Ctx *ctx) {
    auto *unk = com_unwrap_as<IUnknown>(vm_arg(ctx, 0));
    ULONG rc = unk ? unk->AddRef() : 0u;
    vm_ret_stdcall(ctx, static_cast<uint32_t>(rc), 1u);
}

void d3d9_hook_IUnknown_Release(X86Ctx *ctx) {
    uint32_t self_va = vm_arg(ctx, 0);
    auto *unk = com_unwrap_as<IUnknown>(self_va);
    if (!unk) {
        vm_ret_stdcall(ctx, 0u, 1u);
        return;
    }
    ULONG rc = unk->Release();
    if (rc == 0u) {
        ComProxySlot *slot = com_unwrap_slot(self_va);
        if (slot && slot->buf_shadow) {
            BufShadow *sh = static_cast<BufShadow *>(slot->buf_shadow);
            slot->buf_shadow = nullptr;
            if (sh->guest_va)
                vm_heap_free(sh->guest_va);
            delete sh;
        }
        bc_forget(unk);
        d3d9_on_host_destroy(unk);
        com_release_proxy(self_va);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(rc), 1u);
}

void d3d9_hook_Resource_SetPrivateData(X86Ctx *ctx) {
    auto *res = com_unwrap_as<IDirect3DResource9>(vm_arg(ctx, 0));
    if (!res) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }

    uint32_t guid_va = vm_arg(ctx, 1);
    uint32_t data_va = vm_arg(ctx, 2);
    DWORD    size    = vm_arg(ctx, 3);
    DWORD    flags   = vm_arg(ctx, 4);

    GUID g{};
    if (guid_va) std::memcpy(&g, vm_ptr(guid_va), sizeof(GUID));
    const void *data_ptr = (flags & D3DSPD_IUNKNOWN) ? com_unwrap(data_va) : vm_ptr(data_va);
    HRESULT hr = res->SetPrivateData(g, data_ptr, size, flags);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_Resource_GetPrivateData(X86Ctx *ctx) {
    auto *res = com_unwrap_as<IDirect3DResource9>(vm_arg(ctx, 0));
    if (!res) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }

    uint32_t guid_va = vm_arg(ctx, 1);
    uint32_t data_va = vm_arg(ctx, 2);
    uint32_t size_va = vm_arg(ctx, 3);

    GUID g{};
    if (guid_va) std::memcpy(&g, vm_ptr(guid_va), sizeof(GUID));
    DWORD sz = size_va ? vm_r32(size_va) : 0u;
    HRESULT hr = res->GetPrivateData(g, vm_ptr(data_va), size_va ? &sz : nullptr);
    if (size_va) vm_w32(size_va, sz);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

/* ============================================================================
 * IDirect3D9 Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3D9_RegisterSoftwareDevice(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u);
}

void d3d9_hook_IDirect3D9_GetAdapterIdentifier(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    if (!d3d) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }

    UINT     adapter = vm_arg(ctx, 1);
    DWORD    flags   = vm_arg(ctx, 2);
    uint32_t dst_va  = vm_arg(ctx, 3);

    D3DADAPTER_IDENTIFIER9 id{};
    HRESULT hr = d3d->GetAdapterIdentifier(adapter, flags, &id);
    if (SUCCEEDED(hr) && dst_va) {
        apply_adapter_vendor_profile(&id);
        /* Marshal exact 1100-byte x86-32 pack(4) layout (no trailing 4-byte LP64 pad!) */
        uint8_t *dst = vm_arena() + dst_va;
        std::memcpy(dst +    0u, id.Driver, 512u);
        std::memcpy(dst +  512u, id.Description, 512u);
        std::memcpy(dst + 1024u, id.DeviceName, 32u);
        vm_w64(dst_va + 1056u, static_cast<uint64_t>(id.DriverVersion.QuadPart));
        vm_w32(dst_va + 1064u, id.VendorId);
        vm_w32(dst_va + 1068u, id.DeviceId);
        vm_w32(dst_va + 1072u, id.SubSysId);
        vm_w32(dst_va + 1076u, id.Revision);
        std::memcpy(dst + 1080u, &id.DeviceIdentifier, 16u);
        vm_w32(dst_va + 1096u, id.WHQLLevel);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3D9_EnumAdapterModes(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    if (!d3d) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }

    D3DDISPLAYMODE mode{};
    HRESULT hr = d3d->EnumAdapterModes(vm_arg(ctx, 1), static_cast<D3DFORMAT>(vm_arg(ctx, 2)),
                                       vm_arg(ctx, 3), &mode);
    uint32_t dst_va = vm_arg(ctx, 4);
    if (SUCCEEDED(hr) && dst_va)
        std::memcpy(vm_ptr(dst_va), &mode, sizeof(D3DDISPLAYMODE));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3D9_GetAdapterDisplayMode(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    if (!d3d) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }

    D3DDISPLAYMODE mode{};
    HRESULT hr = d3d->GetAdapterDisplayMode(vm_arg(ctx, 1), &mode);
    uint32_t dst_va = vm_arg(ctx, 2);
    if (SUCCEEDED(hr) && dst_va)
        std::memcpy(vm_ptr(dst_va), &mode, sizeof(D3DDISPLAYMODE));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3D9_GetDeviceCaps(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    if (!d3d) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }

    D3DCAPS9 caps{};
    HRESULT hr = d3d->GetDeviceCaps(vm_arg(ctx, 1), static_cast<D3DDEVTYPE>(vm_arg(ctx, 2)), &caps);
    uint32_t dst_va = vm_arg(ctx, 3);
    if (SUCCEEDED(hr) && dst_va)
        std::memcpy(vm_ptr(dst_va), &caps, sizeof(D3DCAPS9));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3D9_GetAdapterMonitor(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    HMONITOR hm = d3d ? d3d->GetAdapterMonitor(vm_arg(ctx, 1)) : nullptr;
    /* Return a stable non-zero 32-bit guest HMONITOR token when valid */
    vm_ret_stdcall(ctx, hm ? 0x00010001u : 0u, 2u);
}

void d3d9_hook_IDirect3D9_CreateDevice(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    if (!d3d) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u); return; }

    UINT       adapter    = vm_arg(ctx, 1);
    D3DDEVTYPE devtype    = static_cast<D3DDEVTYPE>(vm_arg(ctx, 2));
    uint32_t   focus_hwnd = vm_arg(ctx, 3);
    DWORD      behavior   = vm_arg(ctx, 4);
    uint32_t   pp_va      = vm_arg(ctx, 5);
    uint32_t   out_va     = vm_arg(ctx, 6);

    if (!pp_va || !out_va) {
        vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u);
        return;
    }

    D3DPRESENT_PARAMETERS pp{};
    GuestPresentInfo info{};
    read_present_params32(pp_va, &pp, &info);
    VM_LOG("IDirect3D9::CreateDevice req: %ux%u fmt=%u(0x%x) cnt=%u ms=%u swap=%u win=%d ds=%d dsfmt=%u flags=0x%x hz=%u iv=0x%x",
           pp.BackBufferWidth, pp.BackBufferHeight,
           static_cast<unsigned>(pp.BackBufferFormat), static_cast<unsigned>(pp.BackBufferFormat),
           pp.BackBufferCount, static_cast<unsigned>(pp.MultiSampleType),
           static_cast<unsigned>(pp.SwapEffect), static_cast<int>(pp.Windowed),
           static_cast<int>(pp.EnableAutoDepthStencil), static_cast<unsigned>(pp.AutoDepthStencilFormat),
           pp.Flags, pp.FullScreen_RefreshRateInHz, pp.PresentationInterval);

#ifdef __ANDROID__
    {
        const uint32_t max_w = vm_eco_mode() ? 1280u : 1920u;
        const uint32_t max_h = vm_eco_mode() ? 720u  : 1080u;
        if (pp.BackBufferWidth == 0u || pp.BackBufferHeight == 0u ||
            pp.BackBufferWidth < pp.BackBufferHeight ||
            pp.BackBufferWidth > max_w || pp.BackBufferHeight > max_h) {
            VM_LOG("IDirect3D9::CreateDevice clamping %ux%u -> 1280x720 (android %s)",
                   pp.BackBufferWidth, pp.BackBufferHeight, vm_eco_mode() ? "eco" : "perf");
            pp.BackBufferWidth  = 1280u;
            pp.BackBufferHeight = 720u;
        }
    }
#endif

    HWND host_hwnd = static_cast<HWND>(host_sdl_window());
    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = d3d->CreateDevice(adapter, devtype, host_hwnd, behavior, &pp, &dev);
    if (SUCCEEDED(hr) && dev) {
        {
            std::lock_guard<std::mutex> lock(g_state_lock);
            g_dev_present_info = info;
            g_focus_hwnd = focus_hwnd ? focus_hwnd : win32_main_hwnd();
        }
        write_present_params32(pp_va, pp, info);
        if (pp.BackBufferWidth && pp.BackBufferHeight)
            host_sdl_set_screen_metrics(static_cast<int>(pp.BackBufferWidth),
                                        static_cast<int>(pp.BackBufferHeight));
        uint32_t dev_va = com_wrap(dev, D3D9_IFACE_IDirect3DDevice9);
        vm_w32(out_va, dev_va);
        VM_LOG("IDirect3D9::CreateDevice %ux%u fmt=%u -> guest 0x%08x",
               pp.BackBufferWidth, pp.BackBufferHeight, static_cast<unsigned>(pp.BackBufferFormat), dev_va);
    } else {
        vm_w32(out_va, 0u);
        VM_LOG("IDirect3D9::CreateDevice failed hr=0x%08x", static_cast<unsigned>(hr));
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 7u);
}

/* ============================================================================
 * IDirect3DDevice9 Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3DDevice9_GetDirect3D(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3D9 *d3d = nullptr;
    HRESULT hr = dev->GetDirect3D(&d3d);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(d3d, D3D9_IFACE_IDirect3D9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_GetDeviceCaps(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t dst_va = vm_arg(ctx, 1);
    if (!dev || !dst_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    D3DCAPS9 caps{};
    HRESULT hr = dev->GetDeviceCaps(&caps);
    if (SUCCEEDED(hr))
        std::memcpy(vm_ptr(dst_va), &caps, sizeof(D3DCAPS9));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_GetCreationParameters(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t dst_va = vm_arg(ctx, 1);
    if (!dev || !dst_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }

    D3DDEVICE_CREATION_PARAMETERS cp{};
    HRESULT hr = dev->GetCreationParameters(&cp);
    if (SUCCEEDED(hr)) {
        uint32_t hwnd = 0u;
        {
            std::lock_guard<std::mutex> lock(g_state_lock);
            hwnd = g_focus_hwnd ? g_focus_hwnd : win32_main_hwnd();
        }
        vm_w32(dst_va +  0u, cp.AdapterOrdinal);
        vm_w32(dst_va +  4u, static_cast<uint32_t>(cp.DeviceType));
        vm_w32(dst_va +  8u, hwnd);
        vm_w32(dst_va + 12u, cp.BehaviorFlags);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_CreateAdditionalSwapChain(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t pp_va  = vm_arg(ctx, 1);
    uint32_t out_va = vm_arg(ctx, 2);
    if (!dev || !pp_va || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }

    D3DPRESENT_PARAMETERS pp{};
    GuestPresentInfo info{};
    read_present_params32(pp_va, &pp, &info);
    VM_LOG("IDirect3D9::CreateDevice req: %ux%u fmt=%u(0x%x) cnt=%u ms=%u swap=%u win=%d ds=%d dsfmt=%u flags=0x%x hz=%u iv=0x%x",
           pp.BackBufferWidth, pp.BackBufferHeight,
           static_cast<unsigned>(pp.BackBufferFormat), static_cast<unsigned>(pp.BackBufferFormat),
           pp.BackBufferCount, static_cast<unsigned>(pp.MultiSampleType),
           static_cast<unsigned>(pp.SwapEffect), static_cast<int>(pp.Windowed),
           static_cast<int>(pp.EnableAutoDepthStencil), static_cast<unsigned>(pp.AutoDepthStencilFormat),
           pp.Flags, pp.FullScreen_RefreshRateInHz, pp.PresentationInterval);
    IDirect3DSwapChain9 *sc = nullptr;
    HRESULT hr = dev->CreateAdditionalSwapChain(&pp, &sc);
    if (SUCCEEDED(hr))
        write_present_params32(pp_va, pp, info);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(sc, D3D9_IFACE_IDirect3DSwapChain9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetSwapChain(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DSwapChain9 *sc = nullptr;
    HRESULT hr = dev->GetSwapChain(vm_arg(ctx, 1), &sc);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(sc, D3D9_IFACE_IDirect3DSwapChain9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_Reset(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t pp_va = vm_arg(ctx, 1);
    if (!dev || !pp_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }

    D3DPRESENT_PARAMETERS pp{};
    GuestPresentInfo info{};
    read_present_params32(pp_va, &pp, &info);
    VM_LOG("IDirect3DDevice9::Reset req: %ux%u fmt=%u(0x%x) cnt=%u ms=%u swap=%u win=%d ds=%d dsfmt=%u flags=0x%x hz=%u iv=0x%x",
           pp.BackBufferWidth, pp.BackBufferHeight,
           static_cast<unsigned>(pp.BackBufferFormat), static_cast<unsigned>(pp.BackBufferFormat),
           pp.BackBufferCount, static_cast<unsigned>(pp.MultiSampleType),
           static_cast<unsigned>(pp.SwapEffect), static_cast<int>(pp.Windowed),
           static_cast<int>(pp.EnableAutoDepthStencil), static_cast<unsigned>(pp.AutoDepthStencilFormat),
           pp.Flags, pp.FullScreen_RefreshRateInHz, pp.PresentationInterval);
#ifdef __ANDROID__
    {
        const uint32_t max_w = vm_eco_mode() ? 1280u : 1920u;
        const uint32_t max_h = vm_eco_mode() ? 720u  : 1080u;
        if (pp.BackBufferWidth == 0u || pp.BackBufferHeight == 0u ||
            pp.BackBufferWidth < pp.BackBufferHeight ||
            pp.BackBufferWidth > max_w || pp.BackBufferHeight > max_h) {
            VM_LOG("IDirect3DDevice9::Reset clamping %ux%u -> 1280x720 (android %s)",
                   pp.BackBufferWidth, pp.BackBufferHeight, vm_eco_mode() ? "eco" : "perf");
            pp.BackBufferWidth  = 1280u;
            pp.BackBufferHeight = 720u;
        }
    }
#endif
    vpad_on_device_reset();
    HRESULT hr = dev->Reset(&pp);
    if (SUCCEEDED(hr)) {
        {
            std::lock_guard<std::mutex> lock(g_state_lock);
            g_dev_present_info = info;
        }
        write_present_params32(pp_va, pp, info);
        if (pp.BackBufferWidth && pp.BackBufferHeight)
            host_sdl_set_screen_metrics(static_cast<int>(pp.BackBufferWidth),
                                        static_cast<int>(pp.BackBufferHeight));
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_Present(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }

    const RECT    *src   = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 1)));
    const RECT    *dst   = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 2)));
    /* arg 3: hDestWindowOverride ignored on Android/SDL2 WSI */
    const RGNDATA *dirty = static_cast<const RGNDATA *>(vm_ptr(vm_arg(ctx, 4)));

    vpad_render(dev);
    HRESULT hr = dev->Present(src, dst, nullptr, dirty);
    present_pace_and_meter();
    host_sdl_pump_events();
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DDevice9_GetBackBuffer(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 4);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = dev->GetBackBuffer(vm_arg(ctx, 1), vm_arg(ctx, 2),
                                    static_cast<D3DBACKBUFFER_TYPE>(vm_arg(ctx, 3)), &s);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DDevice9_CreateVolumeTexture(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 8);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 10u); return; }
    IDirect3DVolumeTexture9 *vt = nullptr;
    HRESULT hr = dev->CreateVolumeTexture(vm_arg(ctx, 1), vm_arg(ctx, 2), vm_arg(ctx, 3),
                                          vm_arg(ctx, 4), vm_arg(ctx, 5),
                                          static_cast<D3DFORMAT>(vm_arg(ctx, 6)),
                                          static_cast<D3DPOOL>(vm_arg(ctx, 7)), &vt, nullptr);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(vt, D3D9_IFACE_IDirect3DVolumeTexture9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 10u);
}

void d3d9_hook_IDirect3DDevice9_CreateVertexBuffer(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 5);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u); return; }
    UINT  len   = vm_arg(ctx, 1);
    DWORD usage = vm_arg(ctx, 2);
    DWORD fvf   = vm_arg(ctx, 3);
    D3DPOOL pool = static_cast<D3DPOOL>(vm_arg(ctx, 4));
    IDirect3DVertexBuffer9 *vb = nullptr;
    HRESULT hr = dev->CreateVertexBuffer(len, usage, fvf, pool, &vb, nullptr);
    if (SUCCEEDED(hr) && vb) {
        std::lock_guard<std::mutex> lock(g_shadow_lock);
        BufShadow &sh = g_buf_shadows[vb];
        sh.capacity = len;
        sh.usage    = usage;
    }
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(vb, D3D9_IFACE_IDirect3DVertexBuffer9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 7u);
}

void d3d9_hook_IDirect3DDevice9_CreateIndexBuffer(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 5);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u); return; }
    UINT      len   = vm_arg(ctx, 1);
    DWORD     usage = vm_arg(ctx, 2);
    D3DFORMAT fmt   = static_cast<D3DFORMAT>(vm_arg(ctx, 3));
    D3DPOOL   pool  = static_cast<D3DPOOL>(vm_arg(ctx, 4));
    IDirect3DIndexBuffer9 *ib = nullptr;
    HRESULT hr = dev->CreateIndexBuffer(len, usage, fmt, pool, &ib, nullptr);
    if (SUCCEEDED(hr) && ib) {
        std::lock_guard<std::mutex> lock(g_shadow_lock);
        BufShadow &sh = g_buf_shadows[ib];
        sh.capacity = len;
        sh.usage    = usage;
    }
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(ib, D3D9_IFACE_IDirect3DIndexBuffer9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 7u);
}

void d3d9_hook_IDirect3DDevice9_CreateRenderTarget(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 7);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 9u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = dev->CreateRenderTarget(vm_arg(ctx, 1), vm_arg(ctx, 2),
                                         static_cast<D3DFORMAT>(vm_arg(ctx, 3)),
                                         static_cast<D3DMULTISAMPLE_TYPE>(vm_arg(ctx, 4)),
                                         vm_arg(ctx, 5), static_cast<WINBOOL>(vm_arg(ctx, 6)),
                                         &s, nullptr);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 9u);
}

void d3d9_hook_IDirect3DDevice9_CreateDepthStencilSurface(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 7);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 9u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = dev->CreateDepthStencilSurface(vm_arg(ctx, 1), vm_arg(ctx, 2),
                                                static_cast<D3DFORMAT>(vm_arg(ctx, 3)),
                                                static_cast<D3DMULTISAMPLE_TYPE>(vm_arg(ctx, 4)),
                                                vm_arg(ctx, 5), static_cast<WINBOOL>(vm_arg(ctx, 6)),
                                                &s, nullptr);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 9u);
}

void d3d9_hook_IDirect3DDevice9_UpdateTexture(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    auto *src = com_unwrap_as<IDirect3DBaseTexture9>(vm_arg(ctx, 1));
    auto *dst = com_unwrap_as<IDirect3DBaseTexture9>(vm_arg(ctx, 2));
    HRESULT hr = dev->UpdateTexture(src, dst);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetRenderTargetData(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    auto *rt  = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 1));
    auto *dst = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 2));
    HRESULT hr = dev->GetRenderTargetData(rt, dst);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_StretchRect(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 6u); return; }
    auto *src = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 1));
    const RECT *sr = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 2)));
    auto *dst = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 3));
    const RECT *dr = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 4)));
    D3DTEXTUREFILTERTYPE flt = static_cast<D3DTEXTUREFILTERTYPE>(vm_arg(ctx, 5));
    HRESULT hr = dev->StretchRect(src, sr, dst, dr, flt);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 6u);
}

void d3d9_hook_IDirect3DDevice9_ColorFill(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }
    auto *surf = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 1));
    const RECT *rc = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 2)));
    D3DCOLOR col = vm_arg(ctx, 3);
    HRESULT hr = dev->ColorFill(surf, rc, col);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3DDevice9_CreateOffscreenPlainSurface(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 5);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = dev->CreateOffscreenPlainSurface(vm_arg(ctx, 1), vm_arg(ctx, 2),
                                                  static_cast<D3DFORMAT>(vm_arg(ctx, 3)),
                                                  static_cast<D3DPOOL>(vm_arg(ctx, 4)),
                                                  &s, nullptr);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 7u);
}

void d3d9_hook_IDirect3DDevice9_GetRenderTarget(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = dev->GetRenderTarget(vm_arg(ctx, 1), &s);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetDepthStencilSurface(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = dev->GetDepthStencilSurface(&s);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_Clear(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u); return; }
    DWORD          count   = vm_arg(ctx, 1);
    const D3DRECT *rects   = static_cast<const D3DRECT *>(vm_ptr(vm_arg(ctx, 2)));
    DWORD          flags   = vm_arg(ctx, 3);
    D3DCOLOR       color   = vm_arg(ctx, 4);
    float          z       = vm_argf(ctx, 5);
    DWORD          stencil = vm_arg(ctx, 6);
    HRESULT hr = dev->Clear(count, rects, flags, color, z, stencil);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 7u);
}

void d3d9_hook_IDirect3DDevice9_CreateStateBlock(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DStateBlock9 *sb = nullptr;
    HRESULT hr = dev->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(vm_arg(ctx, 1)), &sb);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(sb, D3D9_IFACE_IDirect3DStateBlock9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_EndStateBlock(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DStateBlock9 *sb = nullptr;
    HRESULT hr = dev->EndStateBlock(&sb);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(sb, D3D9_IFACE_IDirect3DStateBlock9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_GetTexture(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DBaseTexture9 *tex = nullptr;
    HRESULT hr = dev->GetTexture(vm_arg(ctx, 1), &tex);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap_resource(tex) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetNPatchMode(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    float val = dev ? dev->GetNPatchMode() : 0.0f;
    /* x86-32 stdcall float return goes on x87 ST(0) */
    vm_fpu_push(ctx, static_cast<double>(val));
    ctx->esp += 4u + 4u * 1u;
}

void d3d9_hook_IDirect3DDevice9_DrawPrimitiveUP(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }
    g_d3d9_frame_draws.fetch_add(1u, std::memory_order_relaxed);
    HRESULT hr = dev->DrawPrimitiveUP(static_cast<D3DPRIMITIVETYPE>(vm_arg(ctx, 1)),
                                      vm_arg(ctx, 2), vm_ptr(vm_arg(ctx, 3)), vm_arg(ctx, 4));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DDevice9_DrawIndexedPrimitiveUP(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 9u); return; }
    g_d3d9_frame_draws.fetch_add(1u, std::memory_order_relaxed);
    HRESULT hr = dev->DrawIndexedPrimitiveUP(static_cast<D3DPRIMITIVETYPE>(vm_arg(ctx, 1)),
                                             vm_arg(ctx, 2), vm_arg(ctx, 3), vm_arg(ctx, 4),
                                             vm_ptr(vm_arg(ctx, 5)),
                                             static_cast<D3DFORMAT>(vm_arg(ctx, 6)),
                                             vm_ptr(vm_arg(ctx, 7)), vm_arg(ctx, 8));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 9u);
}

void d3d9_hook_IDirect3DDevice9_CreateVertexDeclaration(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t elems_va = vm_arg(ctx, 1);
    uint32_t out_va   = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DVertexDeclaration9 *decl = nullptr;
    HRESULT hr = dev->CreateVertexDeclaration(static_cast<const D3DVERTEXELEMENT9 *>(vm_ptr(elems_va)), &decl);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(decl, D3D9_IFACE_IDirect3DVertexDeclaration9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetVertexDeclaration(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DVertexDeclaration9 *decl = nullptr;
    HRESULT hr = dev->GetVertexDeclaration(&decl);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(decl, D3D9_IFACE_IDirect3DVertexDeclaration9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_CreateVertexShader(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t code_va = vm_arg(ctx, 1);
    uint32_t out_va  = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DVertexShader9 *vs = nullptr;
    HRESULT hr = dev->CreateVertexShader(static_cast<const DWORD *>(vm_ptr(code_va)), &vs);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(vs, D3D9_IFACE_IDirect3DVertexShader9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetVertexShader(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DVertexShader9 *vs = nullptr;
    HRESULT hr = dev->GetVertexShader(&vs);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(vs, D3D9_IFACE_IDirect3DVertexShader9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_GetStreamSource(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_vb = vm_arg(ctx, 2);
    uint32_t out_off = vm_arg(ctx, 3);
    uint32_t out_str = vm_arg(ctx, 4);
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }
    IDirect3DVertexBuffer9 *vb = nullptr;
    UINT offset = 0u, stride = 0u;
    HRESULT hr = dev->GetStreamSource(vm_arg(ctx, 1), out_vb ? &vb : nullptr,
                                      out_off ? &offset : nullptr,
                                      out_str ? &stride : nullptr);
    if (out_vb)  vm_w32(out_vb, SUCCEEDED(hr) ? com_wrap(vb, D3D9_IFACE_IDirect3DVertexBuffer9) : 0u);
    if (out_off) vm_w32(out_off, offset);
    if (out_str) vm_w32(out_str, stride);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DDevice9_SetStreamSourceFreq(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    HRESULT hr = dev->SetStreamSourceFreq(vm_arg(ctx, 1), vm_arg(ctx, 2));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetIndices(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DIndexBuffer9 *ib = nullptr;
    HRESULT hr = dev->GetIndices(&ib);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(ib, D3D9_IFACE_IDirect3DIndexBuffer9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_CreatePixelShader(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t code_va = vm_arg(ctx, 1);
    uint32_t out_va  = vm_arg(ctx, 2);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DPixelShader9 *ps = nullptr;
    HRESULT hr = dev->CreatePixelShader(static_cast<const DWORD *>(vm_ptr(code_va)), &ps);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(ps, D3D9_IFACE_IDirect3DPixelShader9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DDevice9_GetPixelShader(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!dev || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DPixelShader9 *ps = nullptr;
    HRESULT hr = dev->GetPixelShader(&ps);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(ps, D3D9_IFACE_IDirect3DPixelShader9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DDevice9_CreateQuery(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 2);
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    D3DQUERYTYPE qtype = static_cast<D3DQUERYTYPE>(vm_arg(ctx, 1));
    if (!out_va) {
        /* D3D9 allows ppQuery == nullptr to query support for a query type */
        HRESULT hr = dev->CreateQuery(qtype, nullptr);
        vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
        return;
    }
    IDirect3DQuery9 *q = nullptr;
    HRESULT hr = dev->CreateQuery(qtype, &q);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(q, D3D9_IFACE_IDirect3DQuery9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

/* ============================================================================
 * IDirect3DSwapChain9 Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3DSwapChain9_Present(X86Ctx *ctx) {
    auto *sc = com_unwrap_as<IDirect3DSwapChain9>(vm_arg(ctx, 0));
    if (!sc) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 6u); return; }

    const RECT    *src   = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 1)));
    const RECT    *dst   = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 2)));
    const RGNDATA *dirty = static_cast<const RGNDATA *>(vm_ptr(vm_arg(ctx, 4)));
    DWORD          flags = vm_arg(ctx, 5);

    IDirect3DDevice9 *dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(&dev)) && dev) {
        vpad_render(dev);
        dev->Release();
    }
    HRESULT hr = sc->Present(src, dst, nullptr, dirty, flags);
    present_pace_and_meter();
    host_sdl_pump_events();
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 6u);
}

void d3d9_hook_IDirect3DSwapChain9_GetBackBuffer(X86Ctx *ctx) {
    auto *sc = com_unwrap_as<IDirect3DSwapChain9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 3);
    if (!sc || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = sc->GetBackBuffer(vm_arg(ctx, 1), static_cast<D3DBACKBUFFER_TYPE>(vm_arg(ctx, 2)), &s);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3DSwapChain9_GetDevice(X86Ctx *ctx) {
    auto *sc = com_unwrap_as<IDirect3DSwapChain9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 1);
    if (!sc || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = sc->GetDevice(&dev);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(dev, D3D9_IFACE_IDirect3DDevice9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DSwapChain9_GetPresentParameters(X86Ctx *ctx) {
    auto *sc = com_unwrap_as<IDirect3DSwapChain9>(vm_arg(ctx, 0));
    uint32_t dst_va = vm_arg(ctx, 1);
    if (!sc || !dst_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    D3DPRESENT_PARAMETERS pp{};
    HRESULT hr = sc->GetPresentParameters(&pp);
    if (SUCCEEDED(hr)) {
        GuestPresentInfo info{};
        {
            std::lock_guard<std::mutex> lock(g_state_lock);
            info = g_dev_present_info;
        }
        write_present_params32(dst_va, pp, info);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

/* ============================================================================
 * IDirect3DSurface9 Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3DSurface9_GetContainer(X86Ctx *ctx) {
    auto *s = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 0));
    uint32_t iid_va = vm_arg(ctx, 1);
    uint32_t out_va = vm_arg(ctx, 2);
    if (!s || !iid_va || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    GUID iid{};
    std::memcpy(&iid, vm_ptr(iid_va), sizeof(GUID));
    void *cont = nullptr;
    HRESULT hr = s->GetContainer(iid, &cont);
    if (SUCCEEDED(hr) && cont) {
        D3D9IfaceId iface = D3D9_IFACE_IDirect3DTexture9;
        if (com_iid_to_iface(iid, &iface)) {
            vm_w32(out_va, com_wrap(cont, iface));
        } else {
            vm_w32(out_va, com_wrap_resource(static_cast<IDirect3DResource9 *>(cont)));
        }
    } else {
        vm_w32(out_va, 0u);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DSurface9_LockRect(X86Ctx *ctx) {
    auto *s = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 0));
    if (!s) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }

    uint32_t    out_lr = vm_arg(ctx, 1);
    const RECT *rc     = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 2)));
    DWORD       flags  = vm_arg(ctx, 3);

    D3DSURFACE_DESC desc{};
    s->GetDesc(&desc);

    void *bc_tex = nullptr;
    uint32_t bc_sub = 0u;
    if (bc_surface_target(s, &bc_tex, &bc_sub)) {
        HRESULT hr = D3D_OK;
        bc_lock(bc_tex, bc_sub, desc.Width, desc.Height, rc, flags, out_lr,
                [&](D3DLOCKED_RECT *lr, const RECT *r) { return s->LockRect(lr, r, flags); }, &hr);
        vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
        return;
    }

    HRESULT hr = lock_rect_shadow(s, 0u, desc.Format, desc.Width, desc.Height, rc, flags, out_lr,
                                  [&](D3DLOCKED_RECT *lr, const RECT *r) { return s->LockRect(lr, r, flags); });
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3DSurface9_UnlockRect(X86Ctx *ctx) {
    auto *s = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 0));
    if (!s) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 1u); return; }

    void *bc_tex = nullptr;
    uint32_t bc_sub = 0u;
    if (bc_surface_target(s, &bc_tex, &bc_sub)) {
        bc_unlock(bc_tex, bc_sub);
    } else {
        unlock_rect_shadow(s, 0u);
    }
    HRESULT hr = s->UnlockRect();
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 1u);
}

void d3d9_hook_IDirect3DSurface9_GetDC(X86Ctx *ctx) {
    uint32_t out_va = vm_arg(ctx, 1);
    if (out_va) vm_w32(out_va, 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u);
}

void d3d9_hook_IDirect3DSurface9_ReleaseDC(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, static_cast<uint32_t>(D3D_OK), 2u);
}

/* ============================================================================
 * IDirect3DTexture9 & IDirect3DCubeTexture9 LockRect / UnlockRect Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3DTexture9_LockRect(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }

    UINT        level  = vm_arg(ctx, 1);
    uint32_t    out_lr = vm_arg(ctx, 2);
    const RECT *rc     = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 3)));
    DWORD       flags  = vm_arg(ctx, 4);

    D3DSURFACE_DESC desc{};
    t->GetLevelDesc(level, &desc);

    HRESULT hr = D3D_OK;
    if (bc_lock(t, level, desc.Width, desc.Height, rc, flags, out_lr,
                [&](D3DLOCKED_RECT *lr, const RECT *r) { return t->LockRect(level, lr, r, flags); }, &hr)) {
        vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
        return;
    }

    hr = lock_rect_shadow(t, level, desc.Format, desc.Width, desc.Height, rc, flags, out_lr,
                          [&](D3DLOCKED_RECT *lr, const RECT *r) { return t->LockRect(level, lr, r, flags); });
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DTexture9_UnlockRect(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }

    UINT level = vm_arg(ctx, 1);
    if (!bc_unlock(t, level))
        unlock_rect_shadow(t, level);
    HRESULT hr = t->UnlockRect(level);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DCubeTexture9_LockRect(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DCubeTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 6u); return; }

    D3DCUBEMAP_FACES face = static_cast<D3DCUBEMAP_FACES>(vm_arg(ctx, 1));
    UINT        level     = vm_arg(ctx, 2);
    uint32_t    out_lr    = vm_arg(ctx, 3);
    const RECT *rc        = static_cast<const RECT *>(vm_ptr(vm_arg(ctx, 4)));
    DWORD       flags     = vm_arg(ctx, 5);
    uint32_t    sub       = (static_cast<uint32_t>(face) << 16) | level;

    D3DSURFACE_DESC desc{};
    t->GetLevelDesc(level, &desc);

    HRESULT hr = D3D_OK;
    if (bc_lock(t, sub, desc.Width, desc.Height, rc, flags, out_lr,
                [&](D3DLOCKED_RECT *lr, const RECT *r) { return t->LockRect(face, level, lr, r, flags); }, &hr)) {
        vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 6u);
        return;
    }

    hr = lock_rect_shadow(t, sub, desc.Format, desc.Width, desc.Height, rc, flags, out_lr,
                          [&](D3DLOCKED_RECT *lr, const RECT *r) { return t->LockRect(face, level, lr, r, flags); });
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 6u);
}

void d3d9_hook_IDirect3DCubeTexture9_UnlockRect(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DCubeTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }

    D3DCUBEMAP_FACES face = static_cast<D3DCUBEMAP_FACES>(vm_arg(ctx, 1));
    UINT level = vm_arg(ctx, 2);
    uint32_t sub = (static_cast<uint32_t>(face) << 16) | level;
    if (!bc_unlock(t, sub))
        unlock_rect_shadow(t, sub);
    HRESULT hr = t->UnlockRect(face, level);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

/* ============================================================================
 * IDirect3DVolumeTexture9 & IDirect3DVolume9 Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3DVolumeTexture9_GetVolumeLevel(X86Ctx *ctx) {
    auto *vt = com_unwrap_as<IDirect3DVolumeTexture9>(vm_arg(ctx, 0));
    uint32_t out_va = vm_arg(ctx, 2);
    if (!vt || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    IDirect3DVolume9 *v = nullptr;
    HRESULT hr = vt->GetVolumeLevel(vm_arg(ctx, 1), &v);
    vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(v, D3D9_IFACE_IDirect3DVolume9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DVolumeTexture9_LockBox(X86Ctx *ctx) {
    auto *vt = com_unwrap_as<IDirect3DVolumeTexture9>(vm_arg(ctx, 0));
    if (!vt) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }

    UINT          level  = vm_arg(ctx, 1);
    uint32_t      out_lb = vm_arg(ctx, 2);
    const D3DBOX *box    = static_cast<const D3DBOX *>(vm_ptr(vm_arg(ctx, 3)));
    DWORD         flags  = vm_arg(ctx, 4);

    D3DVOLUME_DESC desc{};
    vt->GetLevelDesc(level, &desc);
    HRESULT hr = lock_box_shadow(vt, level, desc, box, flags, out_lb,
                                 [&](D3DLOCKED_BOX *lb, const D3DBOX *b) { return vt->LockBox(level, lb, b, flags); });
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DVolumeTexture9_UnlockBox(X86Ctx *ctx) {
    auto *vt = com_unwrap_as<IDirect3DVolumeTexture9>(vm_arg(ctx, 0));
    if (!vt) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    UINT level = vm_arg(ctx, 1);
    unlock_box_shadow(vt, level);
    HRESULT hr = vt->UnlockBox(level);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DVolume9_SetPrivateData(X86Ctx *ctx) {
    auto *v = com_unwrap_as<IDirect3DVolume9>(vm_arg(ctx, 0));
    if (!v) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 5u); return; }
    uint32_t guid_va = vm_arg(ctx, 1);
    uint32_t data_va = vm_arg(ctx, 2);
    DWORD    size    = vm_arg(ctx, 3);
    DWORD    flags   = vm_arg(ctx, 4);
    GUID g{};
    if (guid_va) std::memcpy(&g, vm_ptr(guid_va), sizeof(GUID));
    const void *data_ptr = (flags & D3DSPD_IUNKNOWN) ? com_unwrap(data_va) : vm_ptr(data_va);
    HRESULT hr = v->SetPrivateData(g, data_ptr, size, flags);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 5u);
}

void d3d9_hook_IDirect3DVolume9_GetPrivateData(X86Ctx *ctx) {
    auto *v = com_unwrap_as<IDirect3DVolume9>(vm_arg(ctx, 0));
    if (!v) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }
    uint32_t guid_va = vm_arg(ctx, 1);
    uint32_t data_va = vm_arg(ctx, 2);
    uint32_t size_va = vm_arg(ctx, 3);
    GUID g{};
    if (guid_va) std::memcpy(&g, vm_ptr(guid_va), sizeof(GUID));
    DWORD sz = size_va ? vm_r32(size_va) : 0u;
    HRESULT hr = v->GetPrivateData(g, vm_ptr(data_va), size_va ? &sz : nullptr);
    if (size_va) vm_w32(size_va, sz);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3DVolume9_GetContainer(X86Ctx *ctx) {
    auto *v = com_unwrap_as<IDirect3DVolume9>(vm_arg(ctx, 0));
    uint32_t iid_va = vm_arg(ctx, 1);
    uint32_t out_va = vm_arg(ctx, 2);
    if (!v || !iid_va || !out_va) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    GUID iid{};
    std::memcpy(&iid, vm_ptr(iid_va), sizeof(GUID));
    void *cont = nullptr;
    HRESULT hr = v->GetContainer(iid, &cont);
    if (SUCCEEDED(hr) && cont) {
        D3D9IfaceId iface = D3D9_IFACE_IDirect3DVolumeTexture9;
        if (com_iid_to_iface(iid, &iface)) {
            vm_w32(out_va, com_wrap(cont, iface));
        } else {
            vm_w32(out_va, com_wrap_resource(static_cast<IDirect3DResource9 *>(cont)));
        }
    } else {
        vm_w32(out_va, 0u);
    }
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DVolume9_LockBox(X86Ctx *ctx) {
    auto *v = com_unwrap_as<IDirect3DVolume9>(vm_arg(ctx, 0));
    if (!v) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }
    uint32_t      out_lb = vm_arg(ctx, 1);
    const D3DBOX *box    = static_cast<const D3DBOX *>(vm_ptr(vm_arg(ctx, 2)));
    DWORD         flags  = vm_arg(ctx, 3);
    D3DVOLUME_DESC desc{};
    v->GetDesc(&desc);
    HRESULT hr = lock_box_shadow(v, 0u, desc, box, flags, out_lb,
                                 [&](D3DLOCKED_BOX *lb, const D3DBOX *b) { return v->LockBox(lb, b, flags); });
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}

void d3d9_hook_IDirect3DVolume9_UnlockBox(X86Ctx *ctx) {
    auto *v = com_unwrap_as<IDirect3DVolume9>(vm_arg(ctx, 0));
    if (!v) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 1u); return; }
    unlock_box_shadow(v, 0u);
    HRESULT hr = v->UnlockBox();
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 1u);
}

/* ============================================================================
 * IDirect3DVertexBuffer9 & IDirect3DIndexBuffer9 Lock / Unlock Hooks
 * ============================================================================ */

void d3d9_hook_IDirect3DVertexBuffer9_Lock(X86Ctx *ctx) {
    lock_buffer_shadow<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC>(ctx);
}

void d3d9_hook_IDirect3DVertexBuffer9_Unlock(X86Ctx *ctx) {
    unlock_buffer_shadow<IDirect3DVertexBuffer9>(ctx);
}

void d3d9_hook_IDirect3DIndexBuffer9_Lock(X86Ctx *ctx) {
    lock_buffer_shadow<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC>(ctx);
}

void d3d9_hook_IDirect3DIndexBuffer9_Unlock(X86Ctx *ctx) {
    unlock_buffer_shadow<IDirect3DIndexBuffer9>(ctx);
}

/* ============================================================================
 * IDirect3DQuery9 GetData Hook
 * ============================================================================ */

void d3d9_hook_IDirect3DQuery9_GetData(X86Ctx *ctx) {
    auto *q = com_unwrap_as<IDirect3DQuery9>(vm_arg(ctx, 0));
    if (!q) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }
    void *data  = vm_ptr(vm_arg(ctx, 1));
    DWORD size  = vm_arg(ctx, 2);
    DWORD flags = vm_arg(ctx, 3);
    HRESULT hr = q->GetData(data, size, flags);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}
