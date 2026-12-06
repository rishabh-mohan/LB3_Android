/*
 * Clean-room on-screen virtual gamepad overlay, color-coded FPS HUD, and
 * shader compilation status HUD for lb3-clean.
 *
 * Renders all 2D overlay geometry in a single D3D9 DrawPrimitiveUP call using
 * minimal targeted state save/restore (no IDirect3DStateBlock9).
 */

#include "recomp_abi.h"
#include "win32_api.h"
#include "gfx_api.h"

#include <d3d9.h>
#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <dlfcn.h>
#endif

/* Internal C++ entrypoints called by gfx/d3d9_host.cpp */
void vpad_render(IDirect3DDevice9 *dev);
void vpad_on_device_reset(void);

namespace {

/* ---- Constants ---- */
static constexpr float kPi = 3.14159265358979323846f;

/* XInput button bits */
static constexpr uint16_t kBtnStart = 0x0010u;
static constexpr uint16_t kBtnBack  = 0x0020u;
static constexpr uint16_t kBtnLB    = 0x0100u;
static constexpr uint16_t kBtnRB    = 0x0200u;
static constexpr uint16_t kBtnA     = 0x1000u;
static constexpr uint16_t kBtnB     = 0x2000u;
static constexpr uint16_t kBtnX     = 0x4000u;
static constexpr uint16_t kBtnY     = 0x8000u;
static constexpr uint16_t kChordMask = kBtnStart | kBtnBack;

/* Opacity cycle levels: 100% -> 65% -> 35% -> hidden (0%) */
static constexpr int   kNumOpacityLevels = 4;
static constexpr float kOpacityLevels[kNumOpacityLevels] = { 1.00f, 0.65f, 0.35f, 0.00f };
static constexpr int   kOpacityHiddenIdx  = 3;
static constexpr int   kOpacityRestoreIdx = 1; /* 65% */

/* Gesture timings (milliseconds) */
static constexpr int64_t kDoubleTapWindowMs  = 380;
static constexpr int64_t kChordHoldMs        = 800;
static constexpr int64_t kShaderFadeMs       = 500;

/* Multi-touch tracking capacity */
static constexpr int kMaxFingers = 10;

/* ---- Monotonic clock helper (milliseconds) ---- */
static int64_t now_ms() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               clock::now().time_since_epoch())
        .count();
}

/* ---- Control identifiers ---- */
enum ControlId : int {
    CTRL_NONE = 0,
    CTRL_LSTICK,
    CTRL_CAMERA,
    CTRL_A,
    CTRL_B,
    CTRL_X,
    CTRL_Y,
    CTRL_LB,
    CTRL_RB,
    CTRL_LT,
    CTRL_RT,
    CTRL_BACK,
    CTRL_START,
};

struct CircleControl {
    ControlId id;
    uint16_t  bit;
    float     cx;
    float     cy;
    float     r;
    D3DCOLOR  accent;
    char      glyph;
};

struct PillControl {
    ControlId   id;
    uint16_t    bit;     /* 0 for LT/RT analog triggers */
    bool        is_lt;
    bool        is_rt;
    float       cx;
    float       cy;
    float       hw;      /* half-width */
    float       hh;      /* half-height */
    const char *label;
};

struct PadLayout {
    float w;
    float h;
    float u; /* aspect-safe scale unit */

    float stick_rest_x;
    float stick_rest_y;
    float stick_base_r;
    float stick_knob_r;

    /* Floating left-stick recenter bounds */
    float stick_zone_max_x;
    float stick_zone_min_y;

    CircleControl face[4];   /* A, B, X, Y */
    PillControl   pills[6];  /* LT, LB, RB, RT, BACK, START */
};

static PadLayout compute_layout(float w, float h) {
    if (w < 64.0f) w = 1280.0f;
    if (h < 64.0f) h = 720.0f;

    PadLayout L{};
    L.w = w;
    L.h = h;
    L.u = std::min(h, w * 0.75f);

    const float u = L.u;
    const float marginX = std::max(w * 0.032f, u * 0.055f);

    /* Left analog stick (bottom-left) */
    L.stick_base_r     = 0.135f * u;
    L.stick_knob_r     = 0.056f * u;
    L.stick_rest_x     = marginX + 0.175f * u;
    L.stick_rest_y     = h - 0.275f * u;
    L.stick_zone_max_x = w * 0.46f;
    L.stick_zone_min_y = 0.24f * h;

    /* Face buttons diamond (bottom-right) */
    const float dcx    = w - marginX - 0.195f * u;
    const float dcy    = h - 0.295f * u;
    const float btnR   = 0.066f * u;
    const float spread = 0.122f * u;

    L.face[0] = { CTRL_A, kBtnA, dcx,          dcy + spread, btnR, D3DCOLOR_ARGB(255, 0x4A, 0xDE, 0x80), 'A' };
    L.face[1] = { CTRL_B, kBtnB, dcx + spread, dcy,          btnR, D3DCOLOR_ARGB(255, 0xF8, 0x71, 0x71), 'B' };
    L.face[2] = { CTRL_X, kBtnX, dcx - spread, dcy,          btnR, D3DCOLOR_ARGB(255, 0x60, 0xA5, 0xFA), 'X' };
    L.face[3] = { CTRL_Y, kBtnY, dcx,          dcy - spread, btnR, D3DCOLOR_ARGB(255, 0xFA, 0xCC, 0x15), 'Y' };

    /* Shoulder & trigger pills along upper-left / upper-right */
    const float shHW = 0.068f * u;
    const float shHH = 0.035f * u;
    const float shY  = 0.115f * u;

    /* Utility pills (BACK / START) in upper-mid below top-center double-tap zone (y < 0.14*h) */
    const float utilHW = 0.088f * u;
    const float utilHH = 0.030f * u;
    const float utilY  = std::max(0.200f * h, 0.180f * u);
    const float utilDx = 0.125f * u;

    L.pills[0] = { CTRL_LT,    0,         true,  false, marginX + 0.075f * u,     shY,   shHW,   shHH,   "LT" };
    L.pills[1] = { CTRL_LB,    kBtnLB,    false, false, marginX + 0.232f * u,     shY,   shHW,   shHH,   "LB" };
    L.pills[2] = { CTRL_RB,    kBtnRB,    false, false, w - marginX - 0.232f * u, shY,   shHW,   shHH,   "RB" };
    L.pills[3] = { CTRL_RT,    0,         false, true,  w - marginX - 0.075f * u, shY,   shHW,   shHH,   "RT" };
    L.pills[4] = { CTRL_BACK,  kBtnBack,  false, false, w * 0.5f - utilDx,        utilY, utilHW, utilHH, "BACK" };
    L.pills[5] = { CTRL_START, kBtnStart, false, false, w * 0.5f + utilDx,        utilY, utilHW, utilHH, "START" };

    return L;
}

/* ---- Finger tracking & shared runtime state ---- */
struct FingerSlot {
    bool         active = false;
    SDL_FingerID id = 0;
    ControlId    ctrl = CTRL_NONE;
    float        x = 0.0f;      /* normalized 0..1 */
    float        y = 0.0f;      /* normalized 0..1 */
    float        prev_x = 0.0f; /* normalized 0..1 (for camera delta) */
    float        prev_y = 0.0f;
    float        anchor_px = 0.0f; /* floating stick center in pixels */
    float        anchor_py = 0.0f;
};

struct VpadState {
    /* Persistent configuration */
    int  opacity_idx = 0; /* 0=100%, 1=65%, 2=35%, 3=0% */
    bool show_fps = false;
    bool show_audit = false;

    /* Auto-hide when physical gamepad active */
    bool gamepad_active = false;

    /* Last known backbuffer size and normalized display viewport for exact touch<->pixel hit testing */
    float fb_w = 1280.0f;
    float fb_h = 720.0f;
    float vp_x = 0.0f;
    float vp_y = 0.0f;
    float vp_w = 1.0f;
    float vp_h = 1.0f;

    /* Multi-touch slots */
    FingerSlot fingers[kMaxFingers]{};

    /* Current virtual pad state */
    uint16_t touch_buttons = 0;
    int16_t  lx = 0;
    int16_t  ly = 0;
    int16_t  rx = 0;
    int16_t  ry = 0;
    uint8_t  lt = 0;
    uint8_t  rt = 0;

    /* Left stick visual state (pixels) */
    bool  stick_active = false;
    float stick_base_x = 0.0f;
    float stick_base_y = 0.0f;
    float stick_knob_x = 0.0f;
    float stick_knob_y = 0.0f;

    /* Right-half camera drag state */
    bool    cam_active = false;
    float   cam_vx = 0.0f; /* normalized -1..1 */
    float   cam_vy = 0.0f; /* normalized -1..1 (+Y is UP) */
    int64_t cam_last_move_ms = 0;
    int64_t cam_last_tick_ms = 0;

    /* Gesture timers */
    int64_t last_top_center_tap_ms = 0;
    int64_t last_top_left_tap_ms = 0;

    /* Back+Start 0.8s hold chord (works from touch AND physical gamepad) */
    bool    phys_chord_down = false;
    bool    touch_chord_down = false;
    bool    chord_active = false;
    bool    chord_latched = false;
    int64_t chord_start_ms = 0;

    /* Live FPS smoothing */
    float   display_fps = 0.0f;
    bool    fps_has_sample = false;
    int64_t last_fps_update_ms = 0;
};

struct RenderSnapshot {
    bool     draw_pad;
    bool     draw_fps;
    bool     draw_audit;
    float    opacity;
    uint16_t buttons;
    uint8_t  lt;
    uint8_t  rt;
    bool     stick_active;
    float    stick_base_x;
    float    stick_base_y;
    float    stick_knob_x;
    float    stick_knob_y;
    float    fps;
};

struct PadOutput {
    uint16_t buttons;
    int16_t  lx;
    int16_t  ly;
    int16_t  rx;
    int16_t  ry;
    uint8_t  lt;
    uint8_t  rt;
};

static std::mutex        g_mtx;
static VpadState         g_state;
static std::atomic<bool> g_touch_seen{false};

/* Lock-free shader compile HUD atomics (safe from background DXVK threads) */
static std::atomic<int>     g_shader_pending{0};
static std::atomic<int>     g_shader_peak{0};
static std::atomic<int64_t> g_shader_last_active_ms{0};

/* ---- On-Device Shader & FPS Audit Panel Telemetry + CSV Recorder ---- */
static constexpr int kAuditGraphFrames = 180;
static constexpr int kAuditStatFrames  = 1024;

struct AuditState {
    float    graph_dt[kAuditGraphFrames]{};
    uint8_t  graph_shdr[kAuditGraphFrames]{};
    int      graph_head  = 0;
    int      graph_count = 0;

    float    stat_dt[kAuditStatFrames]{};
    int      stat_head  = 0;
    int      stat_count = 0;

    uint32_t scene_frames     = 0;
    uint32_t scene_judder     = 0;
    uint32_t scene_sync_base  = 0;
    uint32_t last_sync_total  = 0;
    uint32_t last_draws       = 0;
    bool     sync_inited      = false;

    /* Throttled 250ms readout */
    int64_t  last_compute_ms  = 0;
    float    avg_fps          = 0.0f;
    float    one_pct_low      = 0.0f;
    float    p50_ms           = 0.0f;
    float    p95_ms           = 0.0f;
    float    p99_ms           = 0.0f;
    float    judder_pct       = 0.0f;
    uint32_t shdr_total       = 0;
    uint32_t shdr_pending     = 0;
    uint32_t shdr_sync_scene  = 0;
    float    display_hz       = 60.0f;
    int      little_mhz       = 0;
    int      big_mhz          = 0;
    bool     cpu_idx_probed   = false;
    int      little_cpu_idx   = 0;
    int      big_cpu_idx      = -1;

    /* Continuous per-frame CSV trace recorder (<save>/fps_trace.csv) */
    FILE    *csv_fp           = nullptr;
    int64_t  csv_start_ms     = 0;
    uint32_t csv_rows         = 0;
    bool     csv_active       = false;
};

static AuditState g_audit;

struct AuditButtonRect {
    float x0, y0, x1, y1;
};

struct AuditLayout {
    float x0, y0, x1, y1;
    float gx0, gy0, gx1, gy1; /* frame-time graph area */
    AuditButtonRect btn[5];   /* 0=CAP, 1=REC, 2=SKIP, 3=RST, 4=HIDE */
};

static AuditLayout compute_audit_layout(float fbW, float fbH) {
    const float u = std::min(fbH, fbW * 0.75f);
    const float w = std::min(fbW * 0.50f, u * 0.88f);
    const float h = u * 0.355f;

    AuditLayout A{};
    A.x0 = (fbW - w) * 0.5f;
    A.x1 = A.x0 + w;
    A.y1 = fbH - std::max(8.0f, u * 0.018f);
    A.y0 = A.y1 - h;

    const float padX = u * 0.018f;
    const float padY = u * 0.014f;
    const float btnH = u * 0.048f;

    /* Graph sits between header/stats rows (top ~38%) and button row (bottom ~20%) */
    A.gx0 = A.x0 + padX + u * 0.036f;
    A.gx1 = A.x1 - padX;
    A.gy0 = A.y0 + h * 0.38f;
    A.gy1 = A.y1 - padY - btnH - u * 0.012f;

    const float gap = u * 0.010f;
    const float btnW = (w - padX * 2.0f - gap * 4.0f) * 0.20f;
    const float by1 = A.y1 - padY;
    const float by0 = by1 - btnH;
    for (int i = 0; i < 5; ++i) {
        const float bx0 = A.x0 + padX + static_cast<float>(i) * (btnW + gap);
        A.btn[i] = { bx0, by0, bx0 + btnW, by1 };
    }
    return A;
}

static std::atomic<int64_t> g_skip_pulse_until_ms{0};

static void audit_trigger_cutscene_skip(int64_t t_ms) {
    /* Unlock CutSkip Always in guest memory so any unwatched cutscene is skippable immediately */
    if (g_vm_mem) {
        vm_w32(0x018C3EE0u, 0u);
        uint32_t cut_obj = vm_r32(0x01C3FB1Cu);
        if (cut_obj >= VM_GUARD_END && cut_obj < 0xFFFFFF00u) {
            vm_w8(cut_obj + 0x168u, 1u);
        }
    }
    /* Pulse START+A for 180ms so the active cutscene skips on the same tap */
    g_skip_pulse_until_ms.store(t_ms + 180, std::memory_order_relaxed);
    VM_LOG("[audit] CutSkip unlocked + skip pulse triggered");
}

static bool probe_dxvk_shader_stats(uint32_t &out_total, uint32_t &out_pending, uint32_t &out_sync) {
#ifdef __ANDROID__
    typedef void (*Fn)(uint32_t *, uint32_t *, uint32_t *);
    static bool s_probed = false;
    static Fn s_fn = nullptr;
    if (!s_probed) {
        s_fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "dxvk_get_shader_stats"));
        s_probed = true;
    }
    if (s_fn) {
        s_fn(&out_total, &out_pending, &out_sync);
        return true;
    }
#endif
    out_total = 0;
    out_pending = static_cast<uint32_t>(std::max(0, g_shader_pending.load(std::memory_order_relaxed)));
    out_sync = 0;
    return false;
}

static float probe_dxvk_refresh_hz() {
#ifdef __ANDROID__
    typedef int (*Fn)(uint64_t *, uint64_t *, uint64_t *);
    static bool s_probed = false;
    static Fn s_fn = nullptr;
    if (!s_probed) {
        s_fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "dxvk_get_display_timing"));
        s_probed = true;
    }
    if (s_fn) {
        uint64_t act = 0, ref = 0, per = 0;
        if (s_fn(&act, &ref, &per) > 0 && ref >= 1000000ull && ref <= 100000000ull) {
            return static_cast<float>(1e9 / static_cast<double>(ref));
        }
    }
#endif
    return 60.0f;
}

static void poll_cpu_clocks_locked() {
#ifndef _WIN32
    if (!g_audit.cpu_idx_probed) {
        g_audit.cpu_idx_probed = true;
        long ncpu = sysconf(_SC_NPROCESSORS_CONF);
        if (ncpu > 32) ncpu = 32;
        long min_f = -1, max_f = -1;
        for (int i = 0; i < static_cast<int>(ncpu); ++i) {
            char p[128];
            std::snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
            if (FILE *f = std::fopen(p, "r")) {
                long khz = 0;
                if (std::fscanf(f, "%ld", &khz) == 1 && khz > 0) {
                    if (min_f < 0 || khz < min_f) { min_f = khz; g_audit.little_cpu_idx = i; }
                    if (max_f < 0 || khz > max_f) { max_f = khz; g_audit.big_cpu_idx = i; }
                }
                std::fclose(f);
            }
        }
    }
    auto read_mhz = [](int idx) -> int {
        if (idx < 0) return 0;
        char p[128];
        std::snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", idx);
        if (FILE *f = std::fopen(p, "r")) {
            long khz = 0;
            int ok = std::fscanf(f, "%ld", &khz);
            std::fclose(f);
            if (ok == 1 && khz > 0) return static_cast<int>(khz / 1000L);
        }
        return 0;
    };
    g_audit.little_mhz = read_mhz(g_audit.little_cpu_idx);
    g_audit.big_mhz    = (g_audit.big_cpu_idx >= 0) ? read_mhz(g_audit.big_cpu_idx) : g_audit.little_mhz;
#endif
}

static void audit_reset_scene_locked() {
    g_audit.stat_head       = 0;
    g_audit.stat_count      = 0;
    g_audit.scene_frames    = 0;
    g_audit.scene_judder    = 0;
    g_audit.scene_sync_base = g_audit.last_sync_total;
    g_audit.shdr_sync_scene = 0;
    g_audit.avg_fps         = 0.0f;
    g_audit.one_pct_low     = 0.0f;
    g_audit.p50_ms          = 0.0f;
    g_audit.p95_ms          = 0.0f;
    g_audit.p99_ms          = 0.0f;
    g_audit.judder_pct      = 0.0f;
}

static bool save_flag_file_exists(const char *filename) {
    std::string dir = (g_vm_save_dir[0] != '\0') ? std::string(g_vm_save_dir) : std::string("save");
    while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
    std::string path = dir + "/" + filename;
    if (FILE *f = std::fopen(path.c_str(), "rb")) {
        std::fclose(f);
        return true;
    }
    return false;
}

static void audit_toggle_csv_locked(int64_t t_ms) {
    if (g_audit.csv_active) {
        if (g_audit.csv_fp) {
            std::fflush(g_audit.csv_fp);
            std::fclose(g_audit.csv_fp);
            g_audit.csv_fp = nullptr;
        }
        g_audit.csv_active = false;
        VM_LOG("[audit] CSV trace stopped (%u frames saved)", g_audit.csv_rows);
    } else {
        std::string dir = (g_vm_save_dir[0] != '\0') ? std::string(g_vm_save_dir) : std::string("save");
        while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
#ifndef _WIN32
        mkdir(dir.c_str(), 0755);
#endif
        std::string path = dir + "/fps_trace.csv";
        FILE *fp = std::fopen(path.c_str(), "wb");
        if (fp) {
            static char s_csv_buf[16384];
            std::setvbuf(fp, s_csv_buf, _IOFBF, sizeof(s_csv_buf));
            std::fputs("elapsed_ms,dt_ms,fps_inst,draws,shdr_total,shdr_sync_delta,shdr_pending,cap_fps,little_mhz,big_mhz\n", fp);
            std::fflush(fp);
            g_audit.csv_fp       = fp;
            g_audit.csv_start_ms = t_ms;
            g_audit.csv_rows     = 0;
            g_audit.csv_active   = true;
            VM_LOG("[audit] CSV trace recording -> %s", path.c_str());
        }
    }
}

static void audit_recompute_stats_locked(int64_t t_ms) {
    if (t_ms - g_audit.last_compute_ms < 250) return;
    g_audit.last_compute_ms = t_ms;

    poll_cpu_clocks_locked();
    g_audit.display_hz = probe_dxvk_refresh_hz();

    const int n = g_audit.stat_count;
    if (n <= 0) return;

    float sorted[kAuditStatFrames];
    double sum = 0.0;
    for (int i = 0; i < n; ++i) {
        sorted[i] = g_audit.stat_dt[i];
        sum += static_cast<double>(sorted[i]);
    }
    std::sort(sorted, sorted + n);

    const float avg_dt = static_cast<float>(sum / static_cast<double>(n));
    g_audit.avg_fps     = (avg_dt > 0.1f) ? (1000.0f / avg_dt) : 0.0f;
    g_audit.p50_ms      = sorted[std::min(n - 1, (n * 50) / 100)];
    g_audit.p95_ms      = sorted[std::min(n - 1, (n * 95) / 100)];
    g_audit.p99_ms      = sorted[std::min(n - 1, (n * 99) / 100)];
    g_audit.one_pct_low = (g_audit.p99_ms > 0.1f) ? (1000.0f / g_audit.p99_ms) : 0.0f;
    g_audit.judder_pct  = (g_audit.scene_frames > 0)
        ? (100.0f * static_cast<float>(g_audit.scene_judder) / static_cast<float>(g_audit.scene_frames))
        : 0.0f;
}

/* ---- Config persistence (<g_vm_save_dir>/touch.cfg) ---- */
static std::string get_config_dir() {
    std::string dir = (g_vm_save_dir[0] != '\0') ? std::string(g_vm_save_dir) : std::string("save");
    while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
        dir.pop_back();
    }
    if (dir.empty()) {
        dir = "save";
    }
    return dir;
}

static std::string get_config_path() {
    return get_config_dir() + "/touch.cfg";
}

static void save_config_file(int opacity_idx, bool show_fps) {
    const std::string dir = get_config_dir();
#ifndef _WIN32
    mkdir(dir.c_str(), 0755);
#endif
    const std::string path = dir + "/touch.cfg";
    FILE *fp = std::fopen(path.c_str(), "w");
    if (!fp) {
        return;
    }
    std::fprintf(fp, "opacity_idx=%d\n", std::clamp(opacity_idx, 0, kNumOpacityLevels - 1));
    std::fprintf(fp, "show_fps=%d\n", show_fps ? 1 : 0);
    std::fclose(fp);
}

static bool env_flag_enabled(const char *name) {
    const char *v = std::getenv(name);
    if (!v || v[0] == '\0') return false;
    return (v[0] != '0');
}

static bool is_vpad_available_fast() {
#ifdef __ANDROID__
    return true;
#else
    if (g_touch_seen.load(std::memory_order_relaxed)) {
        return true;
    }
    return env_flag_enabled("LB3_FORCE_VPAD");
#endif
}

/* ---- Touch -> XInput state computation (called with g_mtx held) ---- */
static int16_t norm_to_axis(float v) {
    v = std::clamp(v, -1.0f, 1.0f);
    const long iv = std::lround(v * 32767.0f);
    return static_cast<int16_t>(std::clamp<long>(iv, -32767, 32767));
}

static PadOutput rebuild_pad_output_locked(const PadLayout &L) {
    uint16_t buttons = 0;
    uint8_t  lt = 0;
    uint8_t  rt = 0;
    int16_t  lx = 0;
    int16_t  ly = 0;
    bool     has_stick = false;
    bool     has_cam = false;

    for (int i = 0; i < kMaxFingers; ++i) {
        const FingerSlot &f = g_state.fingers[i];
        if (!f.active) continue;

        switch (f.ctrl) {
            case CTRL_A:     buttons |= kBtnA;     break;
            case CTRL_B:     buttons |= kBtnB;     break;
            case CTRL_X:     buttons |= kBtnX;     break;
            case CTRL_Y:     buttons |= kBtnY;     break;
            case CTRL_LB:    buttons |= kBtnLB;    break;
            case CTRL_RB:    buttons |= kBtnRB;    break;
            case CTRL_BACK:  buttons |= kBtnBack;  break;
            case CTRL_START: buttons |= kBtnStart; break;
            case CTRL_LT:    lt = 255;             break;
            case CTRL_RT:    rt = 255;             break;
            case CTRL_LSTICK: {
                has_stick = true;
                const float px = f.x * L.w;
                const float py = f.y * L.h;
                const float dx = px - f.anchor_px;
                const float dy = py - f.anchor_py;
                const float dist = std::hypot(dx, dy);
                const float maxR = L.stick_base_r;
                const float deadR = maxR * 0.12f;

                g_state.stick_base_x = f.anchor_px;
                g_state.stick_base_y = f.anchor_py;

                if (dist > 1e-4f) {
                    const float clampedDist = std::min(dist, maxR);
                    const float ux = dx / dist;
                    const float uy = dy / dist;
                    g_state.stick_knob_x = f.anchor_px + ux * clampedDist;
                    g_state.stick_knob_y = f.anchor_py + uy * clampedDist;

                    if (dist > deadR && maxR > deadR) {
                        const float mag = std::clamp((dist - deadR) / (maxR - deadR), 0.0f, 1.0f);
                        lx = norm_to_axis(ux * mag);
                        /* XInput +Y is UP, screen +Y is DOWN -> negate uy */
                        ly = norm_to_axis(-uy * mag);
                    }
                } else {
                    g_state.stick_knob_x = f.anchor_px;
                    g_state.stick_knob_y = f.anchor_py;
                }
                break;
            }
            case CTRL_CAMERA:
                has_cam = true;
                break;
            case CTRL_NONE:
            default:
                break;
        }
    }

    g_state.stick_active = has_stick;
    if (!has_stick) {
        g_state.stick_base_x = L.stick_rest_x;
        g_state.stick_base_y = L.stick_rest_y;
        g_state.stick_knob_x = L.stick_rest_x;
        g_state.stick_knob_y = L.stick_rest_y;
    }

    g_state.cam_active = has_cam;
    if (!has_cam) {
        g_state.cam_vx = 0.0f;
        g_state.cam_vy = 0.0f;
    }

    g_state.touch_buttons = buttons;
    g_state.touch_chord_down = ((buttons & kChordMask) == kChordMask);
    g_state.lx = lx;
    g_state.ly = ly;
    g_state.rx = norm_to_axis(g_state.cam_vx);
    g_state.ry = norm_to_axis(g_state.cam_vy);
    g_state.lt = lt;
    g_state.rt = rt;

    return { g_state.touch_buttons, g_state.lx, g_state.ly,
             g_state.rx, g_state.ry, g_state.lt, g_state.rt };
}

static bool update_chord_locked(int64_t t_ms, int &out_opacity, bool &out_fps) {
    const bool chord_down = g_state.touch_chord_down || g_state.phys_chord_down;
    if (!chord_down) {
        g_state.chord_active = false;
        g_state.chord_latched = false;
        return false;
    }

    if (!g_state.chord_active) {
        g_state.chord_active = true;
        g_state.chord_start_ms = t_ms;
        g_state.chord_latched = false;
        return false;
    }

    if (!g_state.chord_latched && (t_ms - g_state.chord_start_ms >= kChordHoldMs)) {
        g_state.opacity_idx = (g_state.opacity_idx + 1) % kNumOpacityLevels;
        g_state.chord_latched = true;
        out_opacity = g_state.opacity_idx;
        out_fps = g_state.show_fps;
        return true;
    }

    return false;
}

static void clear_all_fingers_locked() {
    for (int i = 0; i < kMaxFingers; ++i) {
        g_state.fingers[i] = FingerSlot{};
    }
    g_state.touch_buttons = 0;
    g_state.touch_chord_down = false;
    g_state.lx = 0;
    g_state.ly = 0;
    g_state.rx = 0;
    g_state.ry = 0;
    g_state.lt = 0;
    g_state.rt = 0;
    g_state.stick_active = false;
    g_state.cam_active = false;
    g_state.cam_vx = 0.0f;
    g_state.cam_vy = 0.0f;
}

/* ---- Hit testing ---- */
static ControlId hit_test_control(const PadLayout &L, float px, float py,
                                  bool stick_in_use, bool cam_in_use) {
    /* 1. Pill buttons (shoulders, triggers, BACK, START) with generous touch padding */
    const float pillPad = 0.018f * L.u;
    for (int i = 0; i < 6; ++i) {
        const PillControl &p = L.pills[i];
        if (std::fabs(px - p.cx) <= (p.hw + pillPad) &&
            std::fabs(py - p.cy) <= (p.hh + pillPad)) {
            return p.id;
        }
    }

    /* 2. Face buttons (A, B, X, Y) - choose closest button within forgiving hit radius */
    ControlId bestFace = CTRL_NONE;
    float bestFaceDist = 1e9f;
    for (int i = 0; i < 4; ++i) {
        const CircleControl &c = L.face[i];
        const float d = std::hypot(px - c.cx, py - c.cy);
        const float hitR = c.r * 1.22f;
        if (d <= hitR && d < bestFaceDist) {
            bestFaceDist = d;
            bestFace = c.id;
        }
    }
    if (bestFace != CTRL_NONE) {
        return bestFace;
    }

    /* 3. Floating left analog stick zone (lower-left quadrant) */
    if (!stick_in_use && px <= L.stick_zone_max_x && py >= L.stick_zone_min_y) {
        return CTRL_LSTICK;
    }

    /* 4. Right half invisible camera drag (exclude top-center FPS tap strip) */
    const float nx = px / L.w;
    const float ny = py / L.h;
    const bool inTopCenterStrip = (nx >= 0.35f && nx <= 0.65f && ny < 0.14f);
    if (!cam_in_use && !inTopCenterStrip && px >= L.w * 0.48f) {
        return CTRL_CAMERA;
    }

    return CTRL_NONE;
}

static FingerSlot *find_finger_locked(SDL_FingerID id) {
    for (int i = 0; i < kMaxFingers; ++i) {
        if (g_state.fingers[i].active && g_state.fingers[i].id == id) {
            return &g_state.fingers[i];
        }
    }
    return nullptr;
}

static FingerSlot *alloc_finger_locked(SDL_FingerID id) {
    if (FingerSlot *existing = find_finger_locked(id)) {
        return existing;
    }
    for (int i = 0; i < kMaxFingers; ++i) {
        if (!g_state.fingers[i].active) {
            return &g_state.fingers[i];
        }
    }
    return nullptr;
}

/* ============================================================================
 * D3D9 2D Vector Geometry Builder & Crisp 5x7 Pixel Font
 * ============================================================================ */

struct VpadVert {
    float    x, y, z, rhw;
    D3DCOLOR color;
};

static constexpr DWORD kVpadFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;

/* Render-thread-only reusable vertex staging buffer & cached virtual-pad geometry */
static std::vector<VpadVert> g_verts;
static std::vector<VpadVert> g_pad_cache_verts;
static struct {
    bool     valid = false;
    float    fb_w = 0.0f, fb_h = 0.0f;
    float    opacity = -1.0f;
    uint16_t buttons = 0;
    uint8_t  lt = 0, rt = 0;
    bool     stick_active = false;
    float    sbx = 0.0f, sby = 0.0f, skx = 0.0f, sky = 0.0f;
} g_pad_cache_key;

static inline D3DCOLOR scale_alpha(D3DCOLOR c, float mul) {
    const uint32_t a = (c >> 24) & 0xFFu;
    const int na = std::clamp(static_cast<int>(std::lround(static_cast<float>(a) * mul)), 0, 255);
    return (c & 0x00FFFFFFu) | (static_cast<D3DCOLOR>(na) << 24);
}

static inline void push_tri(float x0, float y0, D3DCOLOR c0,
                            float x1, float y1, D3DCOLOR c1,
                            float x2, float y2, D3DCOLOR c2) {
    g_verts.push_back({ x0 - 0.5f, y0 - 0.5f, 0.0f, 1.0f, c0 });
    g_verts.push_back({ x1 - 0.5f, y1 - 0.5f, 0.0f, 1.0f, c1 });
    g_verts.push_back({ x2 - 0.5f, y2 - 0.5f, 0.0f, 1.0f, c2 });
}

static inline void push_quad(float x0, float y0, float x1, float y1, D3DCOLOR c) {
    push_tri(x0, y0, c, x1, y0, c, x1, y1, c);
    push_tri(x0, y0, c, x1, y1, c, x0, y1, c);
}

static void push_line_quad(float ax, float ay, float bx, float by, float thickness, D3DCOLOR c) {
    const float dx = bx - ax;
    const float dy = by - ay;
    const float len = std::hypot(dx, dy);
    if (len < 1e-4f) return;

    const float nx = (-dy / len) * (thickness * 0.5f);
    const float ny = ( dx / len) * (thickness * 0.5f);

    const float x0 = ax + nx, y0 = ay + ny;
    const float x1 = bx + nx, y1 = by + ny;
    const float x2 = bx - nx, y2 = by - ny;
    const float x3 = ax - nx, y3 = ay - ny;

    push_tri(x0, y0, c, x1, y1, c, x2, y2, c);
    push_tri(x0, y0, c, x2, y2, c, x3, y3, c);
}

static void push_disc_grad(float cx, float cy, float r, int segs,
                           D3DCOLOR centerCol, D3DCOLOR edgeCol) {
    if (r <= 0.5f || segs < 3) return;
    const float step = (2.0f * kPi) / static_cast<float>(segs);
    float prevX = cx + r;
    float prevY = cy;
    for (int i = 1; i <= segs; ++i) {
        const float ang = step * static_cast<float>(i);
        const float nx = cx + std::cos(ang) * r;
        const float ny = cy + std::sin(ang) * r;
        push_tri(cx, cy, centerCol, prevX, prevY, edgeCol, nx, ny, edgeCol);
        prevX = nx;
        prevY = ny;
    }
}

static void push_disc(float cx, float cy, float r, int segs, D3DCOLOR col) {
    push_disc_grad(cx, cy, r, segs, col, col);
}

static void push_ring(float cx, float cy, float rInner, float rOuter, int segs, D3DCOLOR col) {
    if (rOuter <= rInner || segs < 3) return;
    const float step = (2.0f * kPi) / static_cast<float>(segs);
    float prevIx = cx + rInner, prevIy = cy;
    float prevOx = cx + rOuter, prevOy = cy;
    for (int i = 1; i <= segs; ++i) {
        const float ang = step * static_cast<float>(i);
        const float ca = std::cos(ang);
        const float sa = std::sin(ang);
        const float ix = cx + ca * rInner, iy = cy + sa * rInner;
        const float ox = cx + ca * rOuter, oy = cy + sa * rOuter;
        push_tri(prevIx, prevIy, col, prevOx, prevOy, col, ox, oy, col);
        push_tri(prevIx, prevIy, col, ox, oy, col, ix, iy, col);
        prevIx = ix; prevIy = iy;
        prevOx = ox; prevOy = oy;
    }
}

/* Filled rounded rectangle / pill */
static void push_rounded_rect(float x0, float y0, float x1, float y1,
                              float radius, D3DCOLOR col) {
    if (x1 <= x0 || y1 <= y0) return;
    const float maxR = std::min((x1 - x0) * 0.5f, (y1 - y0) * 0.5f);
    const float r = std::clamp(radius, 0.0f, maxR);
    if (r < 1.0f) {
        push_quad(x0, y0, x1, y1, col);
        return;
    }

    const float ix0 = x0 + r;
    const float iy0 = y0 + r;
    const float ix1 = x1 - r;
    const float iy1 = y1 - r;

    /* Central cross quads */
    push_quad(ix0, y0,  ix1, y1,  col);
    push_quad(x0,  iy0, ix0, iy1, col);
    push_quad(ix1, iy0, x1,  iy1, col);

    /* 4 quarter-circle corners (4 segments each) */
    static constexpr int kCornerSegs = 4;
    const float corners[4][3] = {
        { ix1, iy0, -0.5f * kPi }, /* top-right: -pi/2 -> 0 */
        { ix1, iy1,  0.0f       }, /* bottom-right: 0 -> pi/2 */
        { ix0, iy1,  0.5f * kPi }, /* bottom-left: pi/2 -> pi */
        { ix0, iy0,  1.0f * kPi }, /* top-left: pi -> 3pi/2 */
    };
    const float step = (0.5f * kPi) / static_cast<float>(kCornerSegs);

    for (int c = 0; c < 4; ++c) {
        const float ccx = corners[c][0];
        const float ccy = corners[c][1];
        const float a0  = corners[c][2];
        float px = ccx + std::cos(a0) * r;
        float py = ccy + std::sin(a0) * r;
        for (int s = 1; s <= kCornerSegs; ++s) {
            const float a = a0 + step * static_cast<float>(s);
            const float nx = ccx + std::cos(a) * r;
            const float ny = ccy + std::sin(a) * r;
            push_tri(ccx, ccy, col, px, py, col, nx, ny, col);
            px = nx;
            py = ny;
        }
    }
}

/* Rounded rectangle outline border */
static void push_rounded_rect_border(float x0, float y0, float x1, float y1,
                                     float radius, float thick, D3DCOLOR col) {
    if (x1 <= x0 || y1 <= y0 || thick <= 0.25f) return;
    const float maxR = std::min((x1 - x0) * 0.5f, (y1 - y0) * 0.5f);
    const float rOut = std::clamp(radius, 0.0f, maxR);
    const float rIn  = std::max(0.0f, rOut - thick);

    const float ix0 = x0 + rOut;
    const float iy0 = y0 + rOut;
    const float ix1 = x1 - rOut;
    const float iy1 = y1 - rOut;

    /* Straight edge strips */
    push_quad(ix0, y0,          ix1, y0 + thick, col); /* top */
    push_quad(ix0, y1 - thick,  ix1, y1,         col); /* bottom */
    push_quad(x0,  iy0,         x0 + thick, iy1, col); /* left */
    push_quad(x1 - thick, iy0,  x1,         iy1, col); /* right */

    if (rOut < 1.0f) return;

    static constexpr int kCornerSegs = 4;
    const float corners[4][3] = {
        { ix1, iy0, -0.5f * kPi },
        { ix1, iy1,  0.0f       },
        { ix0, iy1,  0.5f * kPi },
        { ix0, iy0,  1.0f * kPi },
    };
    const float step = (0.5f * kPi) / static_cast<float>(kCornerSegs);

    for (int c = 0; c < 4; ++c) {
        const float ccx = corners[c][0];
        const float ccy = corners[c][1];
        const float a0  = corners[c][2];
        float pIx = ccx + std::cos(a0) * rIn,  pIy = ccy + std::sin(a0) * rIn;
        float pOx = ccx + std::cos(a0) * rOut, pOy = ccy + std::sin(a0) * rOut;
        for (int s = 1; s <= kCornerSegs; ++s) {
            const float a = a0 + step * static_cast<float>(s);
            const float ca = std::cos(a);
            const float sa = std::sin(a);
            const float nIx = ccx + ca * rIn,  nIy = ccy + sa * rIn;
            const float nOx = ccx + ca * rOut, nOy = ccy + sa * rOut;
            push_tri(pIx, pIy, col, pOx, pOy, col, nOx, nOy, col);
            push_tri(pIx, pIy, col, nOx, nOy, col, nIx, nIy, col);
            pIx = nIx; pIy = nIy;
            pOx = nOx; pOy = nOy;
        }
    }
}

/* Vector glyphs for A, B, X, Y inside circular face buttons */
static void push_face_glyph(char ch, float cx, float cy, float r, D3DCOLOR col) {
    const float s = r * 0.48f;
    const float t = std::max(2.0f, r * 0.145f);

    switch (ch) {
        case 'A':
            push_line_quad(cx, cy - s, cx - s * 0.80f, cy + s, t, col);
            push_line_quad(cx, cy - s, cx + s * 0.80f, cy + s, t, col);
            push_line_quad(cx - s * 0.46f, cy + s * 0.25f, cx + s * 0.46f, cy + s * 0.25f, t, col);
            break;
        case 'X':
            push_line_quad(cx - s * 0.78f, cy - s * 0.82f, cx + s * 0.78f, cy + s * 0.82f, t, col);
            push_line_quad(cx + s * 0.78f, cy - s * 0.82f, cx - s * 0.78f, cy + s * 0.82f, t, col);
            break;
        case 'Y':
            push_line_quad(cx - s * 0.80f, cy - s * 0.88f, cx, cy + s * 0.04f, t, col);
            push_line_quad(cx + s * 0.80f, cy - s * 0.88f, cx, cy + s * 0.04f, t, col);
            push_line_quad(cx, cy - s * 0.02f, cx, cy + s * 0.96f, t, col);
            break;
        case 'B': {
            const float lx = cx - s * 0.58f;
            const float topY = cy - s * 0.88f;
            const float midY = cy;
            const float botY = cy + s * 0.88f;
            const float rxTop = cx + s * 0.48f;
            const float rxBot = cx + s * 0.58f;
            const float bTopM = (topY + midY) * 0.5f;
            const float bBotM = (midY + botY) * 0.5f;

            /* Vertical spine */
            push_line_quad(lx, topY - t * 0.4f, lx, botY + t * 0.4f, t, col);
            /* Horizontal bars */
            push_line_quad(lx, topY, cx + s * 0.22f, topY, t, col);
            push_line_quad(lx, midY, cx + s * 0.28f, midY, t, col);
            push_line_quad(lx, botY, cx + s * 0.30f, botY, t, col);
            /* Upper bowl */
            push_line_quad(cx + s * 0.18f, topY,  rxTop, bTopM - s * 0.12f, t, col);
            push_line_quad(rxTop, bTopM - s * 0.12f, rxTop, bTopM + s * 0.12f, t, col);
            push_line_quad(rxTop, bTopM + s * 0.12f, cx + s * 0.22f, midY, t, col);
            /* Lower bowl */
            push_line_quad(cx + s * 0.22f, midY,  rxBot, bBotM - s * 0.12f, t, col);
            push_line_quad(rxBot, bBotM - s * 0.12f, rxBot, bBotM + s * 0.12f, t, col);
            push_line_quad(rxBot, bBotM + s * 0.12f, cx + s * 0.26f, botY, t, col);
            break;
        }
        default:
            break;
    }
}

/* ---- Crisp 5x7 Pixel Font (MSB bit 4 = left column, bit 0 = right column) ---- */
static const uint8_t *lookup_glyph_5x7(char ch) {
    static const uint8_t kBlank[7] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t kDigits[10][7] = {
        { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, /* 0 */
        { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* 1 */
        { 0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F }, /* 2 */
        { 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E }, /* 3 */
        { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, /* 4 */
        { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E }, /* 5 */
        { 0x0E, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x0E }, /* 6 */
        { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 }, /* 7 */
        { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, /* 8 */
        { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x0E }, /* 9 */
    };
    static const uint8_t kAlpha[26][7] = {
        { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* A */
        { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E }, /* B */
        { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E }, /* C */
        { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E }, /* D */
        { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, /* E */
        { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 }, /* F */
        { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, /* G */
        { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* H */
        { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* I */
        { 0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C }, /* J */
        { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 }, /* K */
        { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, /* L */
        { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 }, /* M */
        { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, /* N */
        { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* O */
        { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 }, /* P */
        { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D }, /* Q */
        { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 }, /* R */
        { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, /* S */
        { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 }, /* T */
        { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* U */
        { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 }, /* V */
        { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 }, /* W */
        { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 }, /* X */
        { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 }, /* Y */
        { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F }, /* Z */
    };
    static const uint8_t kColon[7]   = { 0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00 };
    static const uint8_t kDot[7]     = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06 };
    static const uint8_t kPercent[7] = { 0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13 };
    static const uint8_t kDash[7]    = { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 };
    static const uint8_t kPlus[7]    = { 0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00 };
    static const uint8_t kSlash[7]   = { 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 };
    static const uint8_t kEquals[7]  = { 0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00 };

    unsigned char uc = static_cast<unsigned char>(ch);
    if (uc >= 'a' && uc <= 'z') uc = static_cast<unsigned char>(uc - 'a' + 'A');

    if (uc >= '0' && uc <= '9') return kDigits[uc - '0'];
    if (uc >= 'A' && uc <= 'Z') return kAlpha[uc - 'A'];
    switch (uc) {
        case ':': return kColon;
        case '.': return kDot;
        case '%': return kPercent;
        case '-': return kDash;
        case '+': return kPlus;
        case '/': return kSlash;
        case '=': return kEquals;
        default:  return kBlank;
    }
}

static float measure_text_5x7(const char *str, float px) {
    const size_t n = std::strlen(str);
    if (n == 0) return 0.0f;
    return static_cast<float>(n * 6 - 1) * px;
}

static void draw_text_5x7(float x0, float y0, float px, D3DCOLOR col, const char *str) {
    float cx = x0;
    for (const char *p = str; *p != '\0'; ++p) {
        const uint8_t *rows = lookup_glyph_5x7(*p);
        for (int r = 0; r < 7; ++r) {
            const uint8_t bits = rows[r];
            if (bits == 0) continue;
            /* Merge contiguous horizontal pixels into one quad */
            int c = 0;
            while (c < 5) {
                if ((bits & (1u << (4 - c))) == 0) {
                    ++c;
                    continue;
                }
                int cEnd = c + 1;
                while (cEnd < 5 && (bits & (1u << (4 - cEnd))) != 0) {
                    ++cEnd;
                }
                push_quad(cx + static_cast<float>(c) * px,
                          y0 + static_cast<float>(r) * px,
                          cx + static_cast<float>(cEnd) * px,
                          y0 + static_cast<float>(r + 1) * px,
                          col);
                c = cEnd;
            }
        }
        cx += 6.0f * px;
    }
}

static void draw_text_5x7_centered(float cx, float cy, float px, D3DCOLOR col,
                                   D3DCOLOR shadowCol, const char *str) {
    const float w = measure_text_5x7(str, px);
    const float h = 7.0f * px;
    const float x = std::floor(cx - w * 0.5f);
    const float y = std::floor(cy - h * 0.5f);
    if ((shadowCol >> 24) != 0) {
        const float off = std::max(1.0f, px * 0.45f);
        draw_text_5x7(x + off, y + off, px, shadowCol, str);
    }
    draw_text_5x7(x, y, px, col, str);
}

/* ---- Build overlay geometry ---- */
static void build_virtual_pad_geometry(const PadLayout &L, const RenderSnapshot &snap) {
    const float op = snap.opacity;
    if (op <= 0.001f) return;

    const D3DCOLOR bgIdle    = scale_alpha(D3DCOLOR_ARGB(112, 16, 20, 30), op);
    const D3DCOLOR bgPressed = scale_alpha(D3DCOLOR_ARGB(175, 44, 58, 86), op);
    const D3DCOLOR borderIdle = scale_alpha(D3DCOLOR_ARGB(165, 226, 232, 240), op);
    const D3DCOLOR textIdle  = scale_alpha(D3DCOLOR_ARGB(230, 241, 245, 249), op);
    const D3DCOLOR textShadow = scale_alpha(D3DCOLOR_ARGB(150, 0, 0, 0), op);

    /* 1. Left analog stick */
    const float bx = snap.stick_active ? snap.stick_base_x : L.stick_rest_x;
    const float by = snap.stick_active ? snap.stick_base_y : L.stick_rest_y;
    const float kx = snap.stick_active ? snap.stick_knob_x : L.stick_rest_x;
    const float ky = snap.stick_active ? snap.stick_knob_y : L.stick_rest_y;
    const float baseR = L.stick_base_r;
    const float knobR = L.stick_knob_r;
    const float ringT = std::max(2.0f, 0.0050f * L.u);

    /* Base disc & outer ring */
    push_disc_grad(bx, by, baseR, 28,
                   scale_alpha(D3DCOLOR_ARGB(60, 12, 16, 24), op),
                   scale_alpha(D3DCOLOR_ARGB(115, 18, 24, 38), op));
    push_ring(bx, by, baseR - ringT, baseR, 28,
              scale_alpha(snap.stick_active ? D3DCOLOR_ARGB(220, 147, 197, 253)
                                            : D3DCOLOR_ARGB(150, 203, 213, 225), op));

    /* Cardinal directional ticks inside stick ring */
    const D3DCOLOR tickCol = scale_alpha(D3DCOLOR_ARGB(100, 226, 232, 240), op);
    const float tickLen = baseR * 0.14f;
    const float tickOff = baseR * 0.72f;
    const float tickW   = std::max(1.5f, 0.0030f * L.u);
    push_quad(bx - tickW, by - tickOff - tickLen, bx + tickW, by - tickOff, tickCol);
    push_quad(bx - tickW, by + tickOff,           bx + tickW, by + tickOff + tickLen, tickCol);
    push_quad(bx - tickOff - tickLen, by - tickW, bx - tickOff, by + tickW, tickCol);
    push_quad(bx + tickOff, by - tickW,           bx + tickOff + tickLen, by + tickW, tickCol);

    /* Thumb knob with soft shadow & highlight */
    push_disc(kx + 2.0f, ky + 3.0f, knobR * 1.04f, 20,
              scale_alpha(D3DCOLOR_ARGB(80, 0, 0, 0), op));
    push_disc_grad(kx, ky, knobR, 20,
                   scale_alpha(snap.stick_active ? D3DCOLOR_ARGB(225, 224, 242, 254)
                                                 : D3DCOLOR_ARGB(195, 190, 204, 222), op),
                   scale_alpha(snap.stick_active ? D3DCOLOR_ARGB(205, 96, 165, 250)
                                                 : D3DCOLOR_ARGB(175, 100, 116, 139), op));
    push_ring(kx, ky, knobR - ringT * 0.85f, knobR, 20,
              scale_alpha(D3DCOLOR_ARGB(220, 255, 255, 255), op));

    /* 2. Face buttons diamond (A, B, X, Y) */
    for (int i = 0; i < 4; ++i) {
        const CircleControl &c = L.face[i];
        const bool pressed = (snap.buttons & c.bit) != 0;

        /* Subtle outer glow when pressed */
        if (pressed) {
            push_disc_grad(c.cx, c.cy, c.r * 1.18f, 22,
                           scale_alpha(c.accent, op * 0.45f),
                           scale_alpha(c.accent, 0.0f));
        }

        /* Circular button backdrop */
        push_disc_grad(c.cx, c.cy, c.r, 22,
                       pressed ? scale_alpha(c.accent, op * 0.55f) : bgIdle,
                       pressed ? scale_alpha(c.accent, op * 0.35f) : scale_alpha(D3DCOLOR_ARGB(135, 10, 14, 22), op));

        /* Colored accent rim */
        push_ring(c.cx, c.cy, c.r - ringT * 1.15f, c.r, 22,
                  scale_alpha(c.accent, op * (pressed ? 1.0f : 0.82f)));

        /* Crisp vector letter glyph (shadow + bright fill) */
        push_face_glyph(c.glyph, c.cx + 1.5f, c.cy + 1.5f, c.r,
                        scale_alpha(D3DCOLOR_ARGB(160, 0, 0, 0), op));
        push_face_glyph(c.glyph, c.cx, c.cy, c.r,
                        pressed ? scale_alpha(D3DCOLOR_ARGB(255, 255, 255, 255), op)
                                : scale_alpha(c.accent, op * 0.96f));
    }

    /* 3. Shoulder, trigger, and menu utility pills */
    const float pillBorderT = std::max(1.6f, 0.0038f * L.u);
    for (int i = 0; i < 6; ++i) {
        const PillControl &p = L.pills[i];
        bool pressed = false;
        if (p.is_lt)      pressed = (snap.lt > 0);
        else if (p.is_rt) pressed = (snap.rt > 0);
        else              pressed = (snap.buttons & p.bit) != 0;

        const float x0 = p.cx - p.hw;
        const float y0 = p.cy - p.hh;
        const float x1 = p.cx + p.hw;
        const float y1 = p.cy + p.hh;
        const float cornerR = p.hh * 0.65f;

        push_rounded_rect(x0, y0, x1, y1, cornerR, pressed ? bgPressed : bgIdle);
        push_rounded_rect_border(x0, y0, x1, y1, cornerR, pillBorderT,
                                 pressed ? scale_alpha(D3DCOLOR_ARGB(240, 147, 197, 253), op)
                                         : borderIdle);

        const float fontPx = std::max(1.5f, (p.hh * 0.62f) / 3.5f);
        draw_text_5x7_centered(p.cx, p.cy, fontPx,
                               pressed ? scale_alpha(D3DCOLOR_ARGB(255, 255, 255, 255), op) : textIdle,
                               textShadow, p.label);
    }
}

static void build_fps_hud_geometry(float fbW, float fbH, float fps) {
    const float u = std::min(fbH, fbW * 0.75f);

    /* Color-coded thresholds: >=50 green, >=28 amber/yellow, <28 red */
    D3DCOLOR accentCol;
    if (fps >= 50.0f) {
        accentCol = D3DCOLOR_ARGB(255, 0x4A, 0xDE, 0x80); /* #4ADE80 */
    } else if (fps >= 28.0f) {
        accentCol = D3DCOLOR_ARGB(255, 0xFA, 0xCC, 0x15); /* #FACC15 */
    } else {
        accentCol = D3DCOLOR_ARGB(255, 0xF8, 0x71, 0x71); /* #F87171 */
    }

    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f FPS", std::clamp(fps, 0.0f, 999.9f));

    const float fontPx = std::max(2.0f, std::floor(u * 0.0044f));
    const float textW  = measure_text_5x7(buf, fontPx);
    const float textH  = 7.0f * fontPx;

    const float dotR  = textH * 0.28f;
    const float padX  = textH * 0.65f;
    const float padY  = textH * 0.42f;
    const float dotGap = textH * 0.55f;

    const float pillW = padX + dotR * 2.0f + dotGap + textW + padX;
    const float pillH = textH + padY * 2.0f;

    const float cx = fbW * 0.5f;
    const float y0 = std::max(8.0f, u * 0.020f);
    const float x0 = cx - pillW * 0.5f;
    const float x1 = cx + pillW * 0.5f;
    const float y1 = y0 + pillH;
    const float cornerR = pillH * 0.45f;

    /* Dark translucent rounded pill + subtle colored border */
    push_rounded_rect(x0, y0, x1, y1, cornerR, D3DCOLOR_ARGB(190, 12, 16, 24));
    push_rounded_rect_border(x0, y0, x1, y1, cornerR, std::max(1.5f, u * 0.0025f),
                             scale_alpha(accentCol, 0.62f));

    /* Colored indicator dot */
    const float dotCx = x0 + padX + dotR;
    const float dotCy = (y0 + y1) * 0.5f;
    push_disc(dotCx, dotCy, dotR, 14, accentCol);

    /* Crisp 5x7 FPS label */
    const float textX = std::floor(dotCx + dotR + dotGap);
    const float textY = std::floor(dotCy - textH * 0.5f);
    const float off   = std::max(1.0f, fontPx * 0.45f);
    draw_text_5x7(textX + off, textY + off, fontPx, D3DCOLOR_ARGB(170, 0, 0, 0), buf);
    draw_text_5x7(textX, textY, fontPx, accentCol, buf);
}

static void build_shader_hud_geometry(float fbW, float fbH, int pending, int peak,
                                      float alpha, int64_t t_ms) {
    if (alpha <= 0.01f) return;
    const float u = std::min(fbH, fbW * 0.75f);

    char buf[48];
    if (pending > 0) {
        std::snprintf(buf, sizeof(buf), "SHADERS: %d", pending);
    } else {
        std::snprintf(buf, sizeof(buf), "SHADERS READY");
    }

    const float fontPx = std::max(2.0f, std::floor(u * 0.0038f));
    const float textW  = measure_text_5x7(buf, fontPx);
    const float textH  = 7.0f * fontPx;

    const float barW   = std::max(textW + u * 0.08f, u * 0.34f);
    const float barH   = std::max(5.0f, u * 0.010f);
    const float padX   = u * 0.026f;
    const float padY   = u * 0.014f;
    const float gapY   = u * 0.012f;

    const float pillW  = barW + padX * 2.0f;
    const float pillH  = padY + textH + gapY + barH + padY;

    const float cx = fbW * 0.5f;
    const float y1 = fbH - std::max(10.0f, u * 0.028f);
    const float y0 = y1 - pillH;
    const float x0 = cx - pillW * 0.5f;
    const float x1 = cx + pillW * 0.5f;
    const float cornerR = std::min(pillH * 0.35f, u * 0.018f);

    const D3DCOLOR accent = (pending > 0)
                                ? D3DCOLOR_ARGB(255, 0x38, 0xBD, 0xF8)  /* sky cyan */
                                : D3DCOLOR_ARGB(255, 0x4A, 0xDE, 0x80); /* green ready */

    /* Backdrop & border */
    push_rounded_rect(x0, y0, x1, y1, cornerR,
                      scale_alpha(D3DCOLOR_ARGB(200, 12, 16, 26), alpha));
    push_rounded_rect_border(x0, y0, x1, y1, cornerR, std::max(1.5f, u * 0.0024f),
                             scale_alpha(accent, alpha * 0.65f));

    /* Status text */
    draw_text_5x7_centered(cx, y0 + padY + textH * 0.5f, fontPx,
                           scale_alpha(D3DCOLOR_ARGB(245, 241, 245, 249), alpha),
                           scale_alpha(D3DCOLOR_ARGB(170, 0, 0, 0), alpha),
                           buf);

    /* Progress bar track */
    const float bx0 = cx - barW * 0.5f;
    const float bx1 = cx + barW * 0.5f;
    const float by0 = y0 + padY + textH + gapY;
    const float by1 = by0 + barH;
    const float barR = barH * 0.45f;

    push_rounded_rect(bx0, by0, bx1, by1, barR,
                      scale_alpha(D3DCOLOR_ARGB(160, 30, 41, 59), alpha));

    /* Filled portion based on pending vs peak */
    float frac = 1.0f;
    if (pending > 0) {
        if (peak > 0) {
            frac = 1.0f - static_cast<float>(pending) / static_cast<float>(peak);
        } else {
            frac = 0.0f;
        }
        frac = std::clamp(frac, 0.10f, 0.96f);
    }
    const float fillW = std::max(barH, barW * frac);
    push_rounded_rect(bx0, by0, bx0 + fillW, by1, barR, scale_alpha(accent, alpha * 0.92f));

    /* Animated pulse highlight while shaders are actively compiling */
    if (pending > 0) {
        const float phase = static_cast<float>(t_ms % 1100) / 1100.0f;
        const float pulseW = barW * 0.22f;
        const float px0 = std::max(bx0, bx0 + phase * (barW + pulseW) - pulseW);
        const float px1 = std::min(bx1, bx0 + phase * (barW + pulseW));
        if (px1 > px0 + 1.0f) {
            push_rounded_rect(px0, by0, px1, by1, barR,
                              scale_alpha(D3DCOLOR_ARGB(130, 255, 255, 255), alpha));
        }
    }
}

static void build_audit_panel_geometry(float fbW, float fbH, const AuditState &st, int64_t t_ms) {
    const float u = std::min(fbH, fbW * 0.75f);
    const AuditLayout A = compute_audit_layout(fbW, fbH);
    const float cornerR = u * 0.016f;
    const float borderT = std::max(1.5f, u * 0.0022f);

    const D3DCOLOR colBg      = D3DCOLOR_ARGB(216, 12, 16, 24);
    const D3DCOLOR colPlotBg  = D3DCOLOR_ARGB(220, 18, 23, 34);
    const D3DCOLOR colBorder  = D3DCOLOR_ARGB(185, 56, 189, 248);  /* sky cyan */
    const D3DCOLOR colWhite   = D3DCOLOR_ARGB(245, 238, 244, 252);
    const D3DCOLOR colMuted   = D3DCOLOR_ARGB(210, 152, 166, 188);
    const D3DCOLOR colGreen   = D3DCOLOR_ARGB(255, 0x34, 0xD3, 0x99);
    const D3DCOLOR colAmber   = D3DCOLOR_ARGB(255, 0xFA, 0xCC, 0x15);
    const D3DCOLOR colRed     = D3DCOLOR_ARGB(255, 0xF8, 0x71, 0x71);
    const D3DCOLOR colMagenta = D3DCOLOR_ARGB(255, 0xE8, 0x79, 0xF9);
    const D3DCOLOR colShadow  = D3DCOLOR_ARGB(180, 0, 0, 0);

    /* Main translucent drawer & subtle accent border */
    push_rounded_rect(A.x0, A.y0, A.x1, A.y1, cornerR, colBg);
    push_rounded_rect_border(A.x0, A.y0, A.x1, A.y1, cornerR, borderT, colBorder);

    const float padX   = u * 0.018f;
    const float fontPx = std::max(1.6f, std::floor(u * 0.0028f));
    const float lineH  = 7.0f * fontPx + std::max(5.0f, u * 0.010f);
    const float tx     = std::floor(A.x0 + padX);
    float ty           = std::floor(A.y0 + u * 0.014f);

    const int cap = vm_target_fps();
    const char *vkRaw = vkloader_status();
    const bool isTurnip = (vkRaw && (std::strstr(vkRaw, "turnip") || std::strstr(vkRaw, "Turnip")));

    /* Row 0: Header (AUDIT + Display Hz + Driver + REC badge) */
    char row0[96];
    if (cap > 0) {
        std::snprintf(row0, sizeof(row0), "AUDIT  CAP:%d  %.0fHZ  DRV:%s",
                      cap, st.display_hz, isTurnip ? "TURNIP" : "STOCK");
    } else {
        std::snprintf(row0, sizeof(row0), "AUDIT  CAP:MAX  %.0fHZ  DRV:%s",
                      st.display_hz, isTurnip ? "TURNIP" : "STOCK");
    }
    draw_text_5x7(tx, ty, fontPx, colBorder, row0);

    if (st.csv_active) {
        char recBuf[32];
        int sec = static_cast<int>(std::max<int64_t>(0, (t_ms - st.csv_start_ms) / 1000));
        std::snprintf(recBuf, sizeof(recBuf), "REC %dS", sec);
        const float rw = measure_text_5x7(recBuf, fontPx);
        const float rx = std::floor(A.x1 - padX - rw);
        const bool blink = ((t_ms / 450) & 1) == 0;
        if (blink) {
            push_disc(rx - fontPx * 3.5f, ty + fontPx * 3.5f, fontPx * 2.2f, 10, colRed);
        }
        draw_text_5x7(rx, ty, fontPx, colRed, recBuf);
    } else {
        const char *idleLbl = "MAGENTA=SHDR";
        const float iw = measure_text_5x7(idleLbl, fontPx);
        draw_text_5x7(std::floor(A.x1 - padX - iw), ty, fontPx, colMagenta, idleLbl);
    }
    ty += lineH;

    /* Row 1: Continuous FPS & Pacing percentiles */
    char row1[96];
    std::snprintf(row1, sizeof(row1), "AVG:%4.1f  1%%:%4.1f  P95:%4.1f  P99:%4.1f  JDR:%3.1f%%",
                  st.avg_fps, st.one_pct_low, st.p95_ms, st.p99_ms, st.judder_pct);
    const D3DCOLOR r1Col = (st.judder_pct > 5.0f) ? colAmber : colWhite;
    draw_text_5x7(tx, ty, fontPx, r1Col, row1);
    ty += lineH;

    /* Row 2: Shaders, Sync compiles (stutter source), Queue, Draws, CPU clocks */
    char row2[96];
    std::snprintf(row2, sizeof(row2), "SHDR:%u  SYNC:+%u  Q:%u  DRW:%u  CPU:%d/%d",
                  st.shdr_total, st.shdr_sync_scene, st.shdr_pending,
                  st.last_draws, st.little_mhz, st.big_mhz);
    const D3DCOLOR r2Col = (st.shdr_pending > 0) ? colBorder : colMuted;
    draw_text_5x7(tx, ty, fontPx, r2Col, row2);

    /* Frame-Time Sparkline Plot Area (0..75 ms) */
    push_quad(A.gx0, A.gy0, A.gx1, A.gy1, colPlotBg);
    const float plotW = A.gx1 - A.gx0;
    const float plotH = A.gy1 - A.gy0;
    const float maxMs = 75.0f;

    struct GuideLine { float ms; const char *lbl; D3DCOLOR col; };
    const GuideLine guides[4] = {
        { 16.7f, "16", D3DCOLOR_ARGB(70, 148, 163, 184) },
        { 33.3f, "33", D3DCOLOR_ARGB(120, 52, 211, 153) },
        { 50.0f, "50", D3DCOLOR_ARGB(120, 250, 204, 21) },
        { 66.7f, "67", D3DCOLOR_ARGB(130, 248, 113, 113) },
    };
    const float tinyPx = std::max(1.2f, fontPx * 0.78f);
    for (int g = 0; g < 4; ++g) {
        const float gy = A.gy1 - (guides[g].ms / maxMs) * plotH;
        push_quad(A.gx0, gy - 0.5f, A.gx1, gy + 0.5f, guides[g].col);
        draw_text_5x7(std::floor(A.x0 + padX), std::floor(gy - 3.5f * tinyPx),
                      tinyPx, guides[g].col, guides[g].lbl);
    }

    /* Render up to kAuditGraphFrames vertical bars (newest at right edge) */
    if (st.graph_count > 0 && plotW > 8.0f && plotH > 8.0f) {
        const float barStep = plotW / static_cast<float>(kAuditGraphFrames);
        const float barW    = std::max(1.2f, barStep * 0.86f);
        const float warnHi  = (cap > 0) ? (1000.0f / static_cast<float>(cap)) * 1.18f : 36.0f;
        const float badHi   = (cap > 0) ? (1000.0f / static_cast<float>(cap)) * 1.65f : 55.0f;

        const int oldest = (st.graph_count < kAuditGraphFrames)
            ? 0
            : st.graph_head;
        for (int i = 0; i < st.graph_count; ++i) {
            const int slot = (oldest + i) % kAuditGraphFrames;
            const float dt = std::clamp(st.graph_dt[slot], 0.0f, maxMs);
            const bool shdrSpike = (st.graph_shdr[slot] != 0);

            D3DCOLOR barCol = colGreen;
            if (shdrSpike)      barCol = colMagenta;
            else if (dt >= badHi)  barCol = colRed;
            else if (dt >= warnHi) barCol = colAmber;

            const int xSlot = (kAuditGraphFrames - st.graph_count) + i;
            const float bx0 = A.gx0 + static_cast<float>(xSlot) * barStep;
            const float bx1 = bx0 + barW;
            const float bh  = std::max(2.0f, (dt / maxMs) * plotH);
            push_quad(bx0, A.gy1 - bh, bx1, A.gy1, barCol);
        }
    }

    /* Plot frame border */
    const D3DCOLOR plotBorder = D3DCOLOR_ARGB(110, 100, 116, 139);
    push_quad(A.gx0, A.gy0, A.gx1, A.gy0 + 1.0f, plotBorder);
    push_quad(A.gx0, A.gy1 - 1.0f, A.gx1, A.gy1, plotBorder);
    push_quad(A.gx0, A.gy0, A.gx0 + 1.0f, A.gy1, plotBorder);
    push_quad(A.gx1 - 1.0f, A.gy0, A.gx1, A.gy1, plotBorder);

    /* Interactive bottom buttons: CAP | REC/STOP | SKIP | RST | HIDE */
    char capLbl[20];
    if (cap > 0) std::snprintf(capLbl, sizeof(capLbl), "CAP:%d", cap);
    else         std::snprintf(capLbl, sizeof(capLbl), "CAP:MAX");

    const char *btnLabels[5] = {
        capLbl,
        st.csv_active ? "STOP" : "REC",
        "SKIP",
        "RST",
        "HIDE"
    };
    const D3DCOLOR btnAccents[5] = {
        colBorder,
        st.csv_active ? colRed : colGreen,
        colMagenta,
        colAmber,
        colMuted
    };
    const float btnFontPx = std::max(1.5f, fontPx * 0.96f);
    for (int i = 0; i < 5; ++i) {
        const AuditButtonRect &r = A.btn[i];
        const float bRad = (r.y1 - r.y0) * 0.28f;
        const D3DCOLOR fill = (i == 1 && st.csv_active)
            ? D3DCOLOR_ARGB(140, 127, 29, 29)
            : D3DCOLOR_ARGB(170, 30, 41, 59);
        push_rounded_rect(r.x0, r.y0, r.x1, r.y1, bRad, fill);
        push_rounded_rect_border(r.x0, r.y0, r.x1, r.y1, bRad, std::max(1.2f, borderT * 0.85f),
                                 scale_alpha(btnAccents[i], 0.80f));
        draw_text_5x7_centered((r.x0 + r.x1) * 0.5f, (r.y0 + r.y1) * 0.5f,
                               btnFontPx, btnAccents[i], colShadow, btnLabels[i]);
    }
}

/* ---- Minimal D3D9 RenderState table ---- */
struct RsEntry {
    D3DRENDERSTATETYPE state;
    DWORD              value;
};

static constexpr RsEntry kRenderStates[] = {
    { D3DRS_ZENABLE,                  D3DZB_FALSE },
    { D3DRS_ZWRITEENABLE,             FALSE },
    { D3DRS_ALPHABLENDENABLE,         TRUE },
    { D3DRS_SRCBLEND,                 D3DBLEND_SRCALPHA },
    { D3DRS_DESTBLEND,                D3DBLEND_INVSRCALPHA },
    { D3DRS_BLENDOP,                  D3DBLENDOP_ADD },
    { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
    { D3DRS_ALPHATESTENABLE,          FALSE },
    { D3DRS_CULLMODE,                 D3DCULL_NONE },
    { D3DRS_LIGHTING,                 FALSE },
    { D3DRS_FOGENABLE,                FALSE },
    { D3DRS_STENCILENABLE,            FALSE },
    { D3DRS_SCISSORTESTENABLE,        FALSE },
    { D3DRS_COLORWRITEENABLE,         D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                                      D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA },
    { D3DRS_SRGBWRITEENABLE,          FALSE },
    { D3DRS_FILLMODE,                 D3DFILL_SOLID },
    { D3DRS_CLIPPING,                 FALSE },
};

static constexpr size_t kNumRenderStates = sizeof(kRenderStates) / sizeof(kRenderStates[0]);

struct TssEntry {
    DWORD                    stage;
    D3DTEXTURESTAGESTATETYPE type;
    DWORD                    value;
};

static constexpr TssEntry kTexStageStates[] = {
    { 0, D3DTSS_COLOROP,   D3DTOP_SELECTARG1 },
    { 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE },
    { 0, D3DTSS_ALPHAOP,   D3DTOP_SELECTARG1 },
    { 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE },
    { 1, D3DTSS_COLOROP,   D3DTOP_DISABLE },
    { 1, D3DTSS_ALPHAOP,   D3DTOP_DISABLE },
};

static constexpr size_t kNumTexStageStates = sizeof(kTexStageStates) / sizeof(kTexStageStates[0]);

} /* anonymous namespace */

/* ============================================================================
 * Public C API (declared in gfx_api.h)
 * ============================================================================ */

extern "C" {

void vpad_init_config(void) {
    int  opacity_idx = 0;
    bool show_fps    = env_flag_enabled("LB3_SHOW_FPS");
    bool show_audit  = env_flag_enabled("LB3_DEBUG_HUD") || save_flag_file_exists("debug_hud.txt");
    bool auto_rec    = env_flag_enabled("LB3_DEBUG_REC") || save_flag_file_exists("debug_rec.txt");
    if (show_audit) {
        show_fps = true;
    }

    const std::string path = get_config_path();
    if (FILE *fp = std::fopen(path.c_str(), "r")) {
        char line[128];
        while (std::fgets(line, sizeof(line), fp)) {
            char *eq = std::strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            char *key = line;
            char *val = eq + 1;

            while (*key && std::isspace(static_cast<unsigned char>(*key))) ++key;
            char *kend = eq;
            while (kend > key && std::isspace(static_cast<unsigned char>(kend[-1]))) *--kend = '\0';

            while (*val && std::isspace(static_cast<unsigned char>(*val))) ++val;

            if (std::strcmp(key, "opacity_idx") == 0) {
                opacity_idx = std::clamp(std::atoi(val), 0, kNumOpacityLevels - 1);
            } else if (std::strcmp(key, "show_fps") == 0 && !show_audit) {
                show_fps = (std::atoi(val) != 0);
            }
        }
        std::fclose(fp);
    }

    std::lock_guard<std::mutex> lock(g_mtx);
    g_state.opacity_idx = opacity_idx;
    g_state.show_fps    = show_fps;
    g_state.show_audit  = show_audit;
    if (auto_rec && !g_audit.csv_active) {
        audit_toggle_csv_locked(now_ms());
    }
    if (show_audit || auto_rec) {
        VM_LOG("[audit] launch mode: hud=%d csv_rec=%d", show_audit ? 1 : 0, auto_rec ? 1 : 0);
    }
}

void vpad_handle_sdl_event(const void *sdl_event) {
    if (!sdl_event) return;
    const SDL_Event *ev = static_cast<const SDL_Event *>(sdl_event);

    /* Clear stuck virtual inputs when Android app enters background */
    if (ev->type == SDL_APP_WILLENTERBACKGROUND || ev->type == SDL_APP_DIDENTERBACKGROUND) {
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            clear_all_fingers_locked();
        }
        input_set_virtual_pad(0, 0, 0, 0, 0, 0, 0);
        return;
    }

    if (ev->type != SDL_FINGERDOWN &&
        ev->type != SDL_FINGERMOTION &&
        ev->type != SDL_FINGERUP) {
        return;
    }

    g_touch_seen.store(true, std::memory_order_relaxed);

    const SDL_TouchFingerEvent &tf = ev->tfinger;
    const float raw_nx = std::clamp(tf.x, 0.0f, 1.0f);
    const float raw_ny = std::clamp(tf.y, 0.0f, 1.0f);
    const int64_t t_ms = now_ms();

    bool      should_notify_gamepad_off = false;
    bool      should_save_cfg = false;
    int       save_opacity = 0;
    bool      save_fps = false;
    int       new_fps_cap = -1;
    bool      should_push_pad = false;
    PadOutput pad_out{};

    {
        std::lock_guard<std::mutex> lock(g_mtx);
        /* Map full-screen normalized touch into the aspect-preserved backbuffer viewport */
        const float nx = std::clamp((raw_nx - g_state.vp_x) / std::max(g_state.vp_w, 0.01f), 0.0f, 1.0f);
        const float ny = std::clamp((raw_ny - g_state.vp_y) / std::max(g_state.vp_h, 0.01f), 0.0f, 1.0f);
        const PadLayout L = compute_layout(g_state.fb_w, g_state.fb_h);
        const float px = nx * L.w;
        const float py = ny * L.h;

        if (ev->type == SDL_FINGERDOWN) {
            /* 0. Interactive Audit Panel buttons (consume touch so taps never leak into gameplay) */
            if (g_state.show_audit) {
                const AuditLayout A = compute_audit_layout(L.w, L.h);
                if (px >= A.x0 && px <= A.x1 && py >= A.y0 && py <= A.y1) {
                    const float pad = 4.0f;
                    for (int bi = 0; bi < 5; ++bi) {
                        const AuditButtonRect &r = A.btn[bi];
                        if (px >= r.x0 - pad && px <= r.x1 + pad && py >= r.y0 - pad && py <= r.y1 + pad) {
                            if (bi == 0) {
                                /* Cycle live FPS cap: 30 -> 40 -> 60 -> MAX(0) -> 30 */
                                const int cur = vm_target_fps();
                                if (cur <= 0)       new_fps_cap = 30;
                                else if (cur < 35)  new_fps_cap = 40;
                                else if (cur < 50)  new_fps_cap = 60;
                                else                new_fps_cap = 0;
                                audit_reset_scene_locked();
                            } else if (bi == 1) {
                                audit_toggle_csv_locked(t_ms);
                            } else if (bi == 2) {
                                audit_trigger_cutscene_skip(t_ms);
                            } else if (bi == 3) {
                                audit_reset_scene_locked();
                            } else if (bi == 4) {
                                g_state.show_audit = false;
                            }
                            break;
                        }
                    }
                    goto unlock_and_dispatch;
                }
            }

            /* 1. Double-tap top-center: cycles OFF -> FPS PILL -> AUDIT PANEL -> OFF */
            if (nx >= 0.35f && nx <= 0.65f && ny < 0.14f) {
                if (g_state.last_top_center_tap_ms > 0 &&
                    (t_ms - g_state.last_top_center_tap_ms) <= kDoubleTapWindowMs) {
                    if (!g_state.show_fps && !g_state.show_audit) {
                        g_state.show_fps   = true;
                        g_state.show_audit = false;
                    } else if (g_state.show_fps && !g_state.show_audit) {
                        g_state.show_fps   = true;
                        g_state.show_audit = true;
                        audit_reset_scene_locked();
                    } else {
                        g_state.show_fps   = false;
                        g_state.show_audit = false;
                    }
                    g_state.last_top_center_tap_ms = 0;
                    should_save_cfg = true;
                    save_opacity = g_state.opacity_idx;
                    save_fps = g_state.show_fps;
                } else {
                    g_state.last_top_center_tap_ms = t_ms;
                }
            }

            /* 2. If auto-hidden by physical gamepad, any tap restores touch overlay */
            if (g_state.gamepad_active) {
                g_state.gamepad_active = false;
                should_notify_gamepad_off = true;
                /* Consume the wake tap so we don't trigger accidental gameplay actions */
                goto unlock_and_dispatch;
            }

            /* 3. If manually hidden (opacity == 0), double-tap top-left restores to 65% */
            if (g_state.opacity_idx == kOpacityHiddenIdx) {
                if (nx < 0.22f && ny < 0.18f) {
                    if (g_state.last_top_left_tap_ms > 0 &&
                        (t_ms - g_state.last_top_left_tap_ms) <= kDoubleTapWindowMs) {
                        g_state.opacity_idx = kOpacityRestoreIdx;
                        g_state.last_top_left_tap_ms = 0;
                        should_save_cfg = true;
                        save_opacity = g_state.opacity_idx;
                        save_fps = g_state.show_fps;
                    } else {
                        g_state.last_top_left_tap_ms = t_ms;
                    }
                }
                goto unlock_and_dispatch;
            }

            /* 4. Assign finger to hit control */
            bool stick_in_use = false;
            bool cam_in_use   = false;
            for (int i = 0; i < kMaxFingers; ++i) {
                if (!g_state.fingers[i].active) continue;
                if (g_state.fingers[i].ctrl == CTRL_LSTICK) stick_in_use = true;
                if (g_state.fingers[i].ctrl == CTRL_CAMERA) cam_in_use   = true;
            }

            const ControlId ctrl = hit_test_control(L, px, py, stick_in_use, cam_in_use);
            if (ctrl != CTRL_NONE) {
                if (FingerSlot *slot = alloc_finger_locked(tf.fingerId)) {
                    slot->active = true;
                    slot->id     = tf.fingerId;
                    slot->ctrl   = ctrl;
                    slot->x      = nx;
                    slot->y      = ny;
                    slot->prev_x = nx;
                    slot->prev_y = ny;

                    if (ctrl == CTRL_LSTICK) {
                        /* Floating stick recentering clamped safely inside lower-left bounds */
                        const float padEdge = L.stick_base_r + 6.0f;
                        const float maxX = std::max(padEdge, L.stick_zone_max_x - L.stick_base_r * 0.35f);
                        const float minY = std::min(L.h - padEdge, L.stick_zone_min_y + L.stick_base_r * 0.5f);
                        slot->anchor_px = std::clamp(px, padEdge, maxX);
                        slot->anchor_py = std::clamp(py, minY, std::max(minY, L.h - padEdge));
                    } else if (ctrl == CTRL_CAMERA) {
                        g_state.cam_vx = 0.0f;
                        g_state.cam_vy = 0.0f;
                        g_state.cam_last_move_ms = t_ms;
                        g_state.cam_last_tick_ms = t_ms;
                    }

                    pad_out = rebuild_pad_output_locked(L);
                    should_push_pad = true;
                }
            }
        } else if (ev->type == SDL_FINGERMOTION) {
            if (FingerSlot *slot = find_finger_locked(tf.fingerId)) {
                const float dx_norm = nx - slot->x;
                const float dy_norm = ny - slot->y;
                slot->prev_x = slot->x;
                slot->prev_y = slot->y;
                slot->x = nx;
                slot->y = ny;

                if (slot->ctrl == CTRL_CAMERA) {
                    const float dt_s = std::clamp(
                        static_cast<float>(t_ms - g_state.cam_last_move_ms) * 0.001f,
                        0.004f, 0.050f);
                    /* Aspect-uniform motion scaled by L.u so X and Y orbit at matched speed */
                    const float ux = (dx_norm * L.w) / L.u;
                    const float uy = (dy_norm * L.h) / L.u;

                    static constexpr float kCamSensitivity = 0.72f;
                    const float rawVx = (ux / dt_s) * kCamSensitivity;
                    /* XInput +Y is UP -> upward swipe (uy < 0) produces positive ry */
                    const float rawVy = -(uy / dt_s) * kCamSensitivity;

                    const float smooth = 0.58f;
                    float nvx = g_state.cam_vx * (1.0f - smooth) + std::clamp(rawVx, -1.0f, 1.0f) * smooth;
                    float nvy = g_state.cam_vy * (1.0f - smooth) + std::clamp(rawVy, -1.0f, 1.0f) * smooth;

                    const float mag = std::hypot(nvx, nvy);
                    if (mag > 1.0f) {
                        nvx /= mag;
                        nvy /= mag;
                    }

                    g_state.cam_vx = nvx;
                    g_state.cam_vy = nvy;
                    g_state.cam_last_move_ms = t_ms;
                    g_state.cam_last_tick_ms = t_ms;

                    pad_out = rebuild_pad_output_locked(L);
                    should_push_pad = true;
                } else if (slot->ctrl == CTRL_LSTICK) {
                    pad_out = rebuild_pad_output_locked(L);
                    should_push_pad = true;
                }
            }
        } else if (ev->type == SDL_FINGERUP) {
            /* Always release active slots even if overlay was hidden mid-hold */
            if (FingerSlot *slot = find_finger_locked(tf.fingerId)) {
                const bool wasCam = (slot->ctrl == CTRL_CAMERA);
                *slot = FingerSlot{};
                if (wasCam) {
                    g_state.cam_vx = 0.0f;
                    g_state.cam_vy = 0.0f;
                }
                pad_out = rebuild_pad_output_locked(L);
                should_push_pad = true;
            }
        }

        if (update_chord_locked(t_ms, save_opacity, save_fps)) {
            should_save_cfg = true;
        }

    unlock_and_dispatch:;
    }

    if (new_fps_cap >= 0) {
        vm_set_target_fps(new_fps_cap);
    }
    if (should_notify_gamepad_off) {
        input_set_gamepad_active(0);
    }
    if (should_push_pad) {
        input_set_virtual_pad(pad_out.buttons, pad_out.lx, pad_out.ly,
                              pad_out.rx, pad_out.ry, pad_out.lt, pad_out.rt);
    }
    if (should_save_cfg) {
        save_config_file(save_opacity, save_fps);
    }
}

void vpad_set_gamepad_active(int active) {
    bool cleared = false;
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        const bool want = (active != 0);
        if (want && !g_state.gamepad_active) {
            clear_all_fingers_locked();
            cleared = true;
        }
        g_state.gamepad_active = want;
    }
    if (cleared) {
        input_set_virtual_pad(0, 0, 0, 0, 0, 0, 0);
    }
}

void vpad_set_live_fps(float fps) {
    if (!std::isfinite(fps) || fps < 0.0f) return;
    const float clamped = std::min(fps, 999.9f);
    const int64_t t_ms = now_ms();

    std::lock_guard<std::mutex> lock(g_mtx);
    if (!g_state.fps_has_sample || g_state.last_fps_update_ms == 0) {
        g_state.display_fps = clamped;
        g_state.fps_has_sample = true;
    } else {
        const float dt_s = std::clamp(
            static_cast<float>(t_ms - g_state.last_fps_update_ms) * 0.001f,
            0.001f, 1.0f);
        /* Time-adaptive EMA: silky smooth at 60Hz, immediate convergence at 1-2Hz */
        const float alpha = 1.0f - std::exp(-dt_s * 6.0f);
        g_state.display_fps = g_state.display_fps * (1.0f - alpha) + clamped * alpha;
    }
    g_state.last_fps_update_ms = t_ms;
}

void vpad_record_frame(float dt_ms, uint32_t draws) {
    if (!std::isfinite(dt_ms) || dt_ms <= 0.0f) return;
    const float clamped = std::min(dt_ms, 2000.0f);

    uint32_t shdr_total = 0, shdr_pending = 0, shdr_sync = 0;
    probe_dxvk_shader_stats(shdr_total, shdr_pending, shdr_sync);
    shader_hud_notify(static_cast<int>(shdr_pending));

    const int64_t t_ms = now_ms();
    const int cap = vm_target_fps();

    std::lock_guard<std::mutex> lock(g_mtx);
    if (!g_audit.sync_inited) {
        g_audit.last_sync_total = shdr_sync;
        g_audit.scene_sync_base = shdr_sync;
        g_audit.sync_inited     = true;
    }
    const uint32_t sync_delta = (shdr_sync >= g_audit.last_sync_total)
        ? (shdr_sync - g_audit.last_sync_total)
        : 0u;
    g_audit.last_sync_total = shdr_sync;
    g_audit.shdr_total      = shdr_total;
    g_audit.shdr_pending    = shdr_pending;
    g_audit.shdr_sync_scene = (shdr_sync >= g_audit.scene_sync_base)
        ? (shdr_sync - g_audit.scene_sync_base)
        : 0u;
    g_audit.last_draws      = draws;

    /* Always populate compact ring buffers so opening the panel immediately shows recent history */
    g_audit.graph_dt[g_audit.graph_head]   = clamped;
    g_audit.graph_shdr[g_audit.graph_head] = (sync_delta > 0u) ? 1u : 0u;
    g_audit.graph_head = (g_audit.graph_head + 1) % kAuditGraphFrames;
    if (g_audit.graph_count < kAuditGraphFrames) g_audit.graph_count++;

    g_audit.stat_dt[g_audit.stat_head] = clamped;
    g_audit.stat_head = (g_audit.stat_head + 1) % kAuditStatFrames;
    if (g_audit.stat_count < kAuditStatFrames) g_audit.stat_count++;

    g_audit.scene_frames++;
    bool is_judder = false;
    if (cap > 0) {
        const float target_ms = 1000.0f / static_cast<float>(cap);
        is_judder = (clamped > target_ms * 1.22f || clamped < target_ms * 0.75f);
    } else {
        is_judder = (clamped > 40.0f);
    }
    if (is_judder) g_audit.scene_judder++;

    if (g_audit.csv_active && g_audit.csv_fp) {
        if (t_ms - g_audit.last_compute_ms >= 500) {
            poll_cpu_clocks_locked();
            g_audit.last_compute_ms = t_ms;
        }
        const int64_t elapsed = std::max<int64_t>(0, t_ms - g_audit.csv_start_ms);
        const float inst_fps  = (clamped > 0.1f) ? (1000.0f / clamped) : 0.0f;
        std::fprintf(g_audit.csv_fp, "%lld,%.2f,%.1f,%u,%u,%u,%u,%d,%d,%d\n",
                     static_cast<long long>(elapsed), clamped, inst_fps, draws,
                     shdr_total, sync_delta, shdr_pending, cap,
                     g_audit.little_mhz, g_audit.big_mhz);
        g_audit.csv_rows++;
        if ((g_audit.csv_rows % 60u) == 0u) {
            std::fflush(g_audit.csv_fp);
        }
    }
}

void vpad_check_chord(uint16_t buttons) {
    const int64_t t_ms = now_ms();
    bool should_save = false;
    int  save_opacity = 0;
    bool save_fps = false;

    {
        std::lock_guard<std::mutex> lock(g_mtx);
        g_state.phys_chord_down = ((buttons & kChordMask) == kChordMask);
        should_save = update_chord_locked(t_ms, save_opacity, save_fps);
    }

    if (should_save) {
        save_config_file(save_opacity, save_fps);
    }
}

int vpad_available(void) {
    return is_vpad_available_fast() ? 1 : 0;
}

void shader_hud_notify(int pending_count) {
    if (pending_count > 0) {
        g_shader_pending.store(pending_count, std::memory_order_relaxed);
        g_shader_last_active_ms.store(now_ms(), std::memory_order_relaxed);

        /* Atomically track peak pending count for progress bar */
        int cur = g_shader_peak.load(std::memory_order_relaxed);
        while (pending_count > cur &&
               !g_shader_peak.compare_exchange_weak(cur, pending_count,
                                                    std::memory_order_relaxed)) {
        }
    } else {
        const int prev = g_shader_pending.exchange(0, std::memory_order_relaxed);
        if (prev > 0) {
            g_shader_last_active_ms.store(now_ms(), std::memory_order_relaxed);
        }
    }
}

} /* extern "C" */

/* ============================================================================
 * Internal C++ Rendering Entrypoints (called by gfx/d3d9_host.cpp)
 * ============================================================================ */

void vpad_on_device_reset(void) {
    /* DrawPrimitiveUP is stateless; only clear staging buffer & geometry cache */
    g_verts.clear();
    g_pad_cache_verts.clear();
    g_pad_cache_key.valid = false;
}

void vpad_render(IDirect3DDevice9 *dev) {
    if (!dev) return;

    const int64_t t_ms = now_ms();

    /* 1. Lock-free shader HUD visibility check */
    const int     shader_pending = g_shader_pending.load(std::memory_order_relaxed);
    const int64_t shader_last_ms = g_shader_last_active_ms.load(std::memory_order_relaxed);
    int           shader_peak    = g_shader_peak.load(std::memory_order_relaxed);
    float         shader_alpha   = 0.0f;
    bool          draw_shader    = false;

    if (shader_pending > 0) {
        draw_shader  = true;
        shader_alpha = 1.0f;
    } else if (shader_last_ms > 0) {
        const int64_t since = t_ms - shader_last_ms;
        if (since >= 0 && since < kShaderFadeMs) {
            draw_shader  = true;
            shader_alpha = 1.0f - (static_cast<float>(since) / static_cast<float>(kShaderFadeMs));
        } else {
            /* Fade completed; reset peak for next compilation burst */
            g_shader_peak.store(0, std::memory_order_relaxed);
            g_shader_last_active_ms.store(0, std::memory_order_relaxed);
        }
    }

    /* 2. Tick hold timers + camera velocity decay and snapshot render state */
    RenderSnapshot snap{};
    AuditState     audit_snap{};
    bool           should_save_cfg = false;
    int            save_opacity = 0;
    bool           save_fps = false;
    bool           should_push_pad = false;
    PadOutput      pad_out{};

    {
        std::lock_guard<std::mutex> lock(g_mtx);

        if (update_chord_locked(t_ms, save_opacity, save_fps)) {
            should_save_cfg = true;
        }

        /* Smoothly decay right-stick camera drag when finger pauses motionless */
        if (g_state.cam_active && (g_state.cam_vx != 0.0f || g_state.cam_vy != 0.0f)) {
            if (t_ms - g_state.cam_last_move_ms > 24) {
                const float dt_s = std::clamp(
                    static_cast<float>(t_ms - g_state.cam_last_tick_ms) * 0.001f,
                    0.001f, 0.100f);
                const float decay = std::exp(-dt_s * 18.0f);
                g_state.cam_vx *= decay;
                g_state.cam_vy *= decay;
                if (std::fabs(g_state.cam_vx) < 0.02f) g_state.cam_vx = 0.0f;
                if (std::fabs(g_state.cam_vy) < 0.02f) g_state.cam_vy = 0.0f;
                g_state.cam_last_tick_ms = t_ms;

                const int16_t nrx = norm_to_axis(g_state.cam_vx);
                const int16_t nry = norm_to_axis(g_state.cam_vy);
                if (nrx != g_state.rx || nry != g_state.ry) {
                    g_state.rx = nrx;
                    g_state.ry = nry;
                    pad_out = { g_state.touch_buttons, g_state.lx, g_state.ly,
                                g_state.rx, g_state.ry, g_state.lt, g_state.rt };
                    should_push_pad = true;
                }
            }
        }

        const float op = kOpacityLevels[std::clamp(g_state.opacity_idx, 0, kNumOpacityLevels - 1)];
        snap.draw_pad     = is_vpad_available_fast() && !g_state.gamepad_active && (op > 0.001f);
        snap.draw_fps     = g_state.show_fps;
        snap.draw_audit   = g_state.show_audit;
        snap.opacity      = op;
        snap.buttons      = g_state.touch_buttons;
        snap.lt           = g_state.lt;
        snap.rt           = g_state.rt;
        snap.stick_active = g_state.stick_active;
        snap.stick_base_x = g_state.stick_base_x;
        snap.stick_base_y = g_state.stick_base_y;
        snap.stick_knob_x = g_state.stick_knob_x;
        snap.stick_knob_y = g_state.stick_knob_y;
        snap.fps          = g_state.display_fps;

        if (snap.draw_audit) {
            audit_recompute_stats_locked(t_ms);
            audit_snap = g_audit;
            audit_snap.csv_fp = nullptr; /* never touch FILE* from snapshot */
        }
    }

    if (should_push_pad) {
        input_set_virtual_pad(pad_out.buttons, pad_out.lx, pad_out.ly,
                              pad_out.rx, pad_out.ry, pad_out.lt, pad_out.rt);
    } else {
        /* Handle active CutSkip button pulse cleanly on the main render loop */
        static bool s_skip_pulsing = false;
        const int64_t until = g_skip_pulse_until_ms.load(std::memory_order_relaxed);
        if (until > 0 && t_ms < until) {
            input_set_virtual_pad(static_cast<uint16_t>(snap.buttons | kBtnStart | kBtnA),
                                  0, 0, 0, 0, snap.lt, snap.rt);
            s_skip_pulsing = true;
        } else if (s_skip_pulsing) {
            input_set_virtual_pad(snap.buttons, 0, 0, 0, 0, snap.lt, snap.rt);
            g_skip_pulse_until_ms.store(0, std::memory_order_relaxed);
            s_skip_pulsing = false;
        }
    }
    if (should_save_cfg) {
        save_config_file(save_opacity, save_fps);
    }

    /* Fast path: ZERO D3D9 calls when nothing needs to be rendered */
    if (!snap.draw_pad && !snap.draw_fps && !snap.draw_audit && !draw_shader) {
        return;
    }

    /* 3. Query current backbuffer dimensions */
    IDirect3DSurface9 *bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) {
        return;
    }

    D3DSURFACE_DESC desc{};
    if (FAILED(bb->GetDesc(&desc)) || desc.Width == 0 || desc.Height == 0) {
        bb->Release();
        return;
    }

    const float fbW = static_cast<float>(desc.Width);
    const float fbH = static_cast<float>(desc.Height);

    /* Keep cached framebuffer dimensions & aspect-preserved viewport in sync for touch hit-testing */
    float vpX = 0.0f, vpY = 0.0f, vpW = 1.0f, vpH = 1.0f;
#ifdef __ANDROID__
    if (SDL_Window *win = static_cast<SDL_Window *>(host_sdl_window())) {
        int winW = 0, winH = 0;
        SDL_GetWindowSize(win, &winW, &winH);
        if (winW > 0 && winH > 0) {
            const float bbAspect  = fbW / fbH;
            const float winAspect = static_cast<float>(winW) / static_cast<float>(winH);
            if (bbAspect < winAspect * 0.995f) {
                vpW = bbAspect / winAspect;
                vpX = (1.0f - vpW) * 0.5f;
            } else if (bbAspect > winAspect * 1.005f) {
                vpH = winAspect / bbAspect;
                vpY = (1.0f - vpH) * 0.5f;
            }
        }
    }
#endif
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        g_state.fb_w = fbW;
        g_state.fb_h = fbH;
        g_state.vp_x = vpX;
        g_state.vp_y = vpY;
        g_state.vp_w = vpW;
        g_state.vp_h = vpH;
    }

    /* 4. Build ALL overlay geometry into single reusable vertex buffer */
    if (g_verts.capacity() < 4096) {
        g_verts.reserve(4096);
    }
    g_verts.clear();

    if (snap.draw_pad) {
        const bool hit = g_pad_cache_key.valid
                      && g_pad_cache_key.fb_w == fbW && g_pad_cache_key.fb_h == fbH
                      && g_pad_cache_key.opacity == snap.opacity
                      && g_pad_cache_key.buttons == snap.buttons
                      && g_pad_cache_key.lt == snap.lt && g_pad_cache_key.rt == snap.rt
                      && g_pad_cache_key.stick_active == snap.stick_active
                      && (!snap.stick_active
                          || (g_pad_cache_key.sbx == snap.stick_base_x
                           && g_pad_cache_key.sby == snap.stick_base_y
                           && g_pad_cache_key.skx == snap.stick_knob_x
                           && g_pad_cache_key.sky == snap.stick_knob_y));
        if (!hit) {
            const PadLayout L = compute_layout(fbW, fbH);
            build_virtual_pad_geometry(L, snap);
            g_pad_cache_verts = g_verts;
            g_pad_cache_key = { true, fbW, fbH, snap.opacity, snap.buttons,
                                snap.lt, snap.rt, snap.stick_active,
                                snap.stick_base_x, snap.stick_base_y,
                                snap.stick_knob_x, snap.stick_knob_y };
        } else {
            g_verts = g_pad_cache_verts;
        }
    }
    if (snap.draw_fps) {
        build_fps_hud_geometry(fbW, fbH, snap.fps);
    }
    if (snap.draw_audit) {
        build_audit_panel_geometry(fbW, fbH, audit_snap, t_ms);
    } else if (draw_shader) {
        build_shader_hud_geometry(fbW, fbH, shader_pending, shader_peak, shader_alpha, t_ms);
    }

    const UINT triCount = static_cast<UINT>(g_verts.size() / 3);
    if (triCount == 0) {
        bb->Release();
        return;
    }

    /* 5. Save ONLY the minimal D3D9 state we modify (zero CreateStateBlock!) */
    IDirect3DSurface9           *oldRT   = nullptr;
    D3DVIEWPORT9                 oldVP{};
    bool                         hasVP   = false;
    IDirect3DVertexShader9      *oldVS   = nullptr;
    IDirect3DPixelShader9       *oldPS   = nullptr;
    IDirect3DVertexDeclaration9 *oldDecl = nullptr;
    DWORD                        oldFvf  = 0;
    IDirect3DBaseTexture9       *oldTex0 = nullptr;
    IDirect3DVertexBuffer9      *oldVB0  = nullptr;
    UINT                         oldVBOff = 0;
    UINT                         oldVBStr = 0;
    DWORD                        savedRS[kNumRenderStates]{};
    DWORD                        savedTSS[kNumTexStageStates]{};

    dev->GetRenderTarget(0, &oldRT);
    hasVP = SUCCEEDED(dev->GetViewport(&oldVP));
    dev->GetVertexShader(&oldVS);
    dev->GetPixelShader(&oldPS);
    dev->GetVertexDeclaration(&oldDecl);
    dev->GetFVF(&oldFvf);
    dev->GetTexture(0, &oldTex0);
    dev->GetStreamSource(0, &oldVB0, &oldVBOff, &oldVBStr);

    for (size_t i = 0; i < kNumRenderStates; ++i) {
        dev->GetRenderState(kRenderStates[i].state, &savedRS[i]);
    }
    for (size_t i = 0; i < kNumTexStageStates; ++i) {
        dev->GetTextureStageState(kTexStageStates[i].stage,
                                  kTexStageStates[i].type,
                                  &savedTSS[i]);
    }

    /* 6. Bind backbuffer + clean 2D alpha-blended state & draw in ONE DrawPrimitiveUP */
    const bool swappedRT = (oldRT != bb);
    if (swappedRT) {
        dev->SetRenderTarget(0, bb);
    }

    D3DVIEWPORT9 vp{};
    vp.X      = 0;
    vp.Y      = 0;
    vp.Width  = desc.Width;
    vp.Height = desc.Height;
    vp.MinZ   = 0.0f;
    vp.MaxZ   = 1.0f;
    dev->SetViewport(&vp);

    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetTexture(0, nullptr);
    dev->SetFVF(kVpadFvf);

    for (size_t i = 0; i < kNumRenderStates; ++i) {
        dev->SetRenderState(kRenderStates[i].state, kRenderStates[i].value);
    }
    for (size_t i = 0; i < kNumTexStageStates; ++i) {
        dev->SetTextureStageState(kTexStageStates[i].stage,
                                  kTexStageStates[i].type,
                                  kTexStageStates[i].value);
    }

    if (SUCCEEDED(dev->BeginScene())) {
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, triCount, g_verts.data(), sizeof(VpadVert));
        dev->EndScene();
    }

    /* 7. Restore ALL saved state cleanly (restore RT0 BEFORE Viewport!) */
    for (size_t i = 0; i < kNumTexStageStates; ++i) {
        dev->SetTextureStageState(kTexStageStates[i].stage,
                                  kTexStageStates[i].type,
                                  savedTSS[i]);
    }
    for (size_t i = 0; i < kNumRenderStates; ++i) {
        dev->SetRenderState(kRenderStates[i].state, savedRS[i]);
    }

    dev->SetStreamSource(0, oldVB0, oldVBOff, oldVBStr);
    dev->SetTexture(0, oldTex0);
    if (oldFvf != 0) {
        dev->SetFVF(oldFvf);
    } else {
        dev->SetVertexDeclaration(oldDecl);
    }
    dev->SetVertexShader(oldVS);
    dev->SetPixelShader(oldPS);

    if (swappedRT && oldRT) {
        dev->SetRenderTarget(0, oldRT);
    }
    if (hasVP) {
        dev->SetViewport(&oldVP);
    }

    /* Release every COM reference acquired above */
    if (oldVB0)  oldVB0->Release();
    if (oldTex0) oldTex0->Release();
    if (oldDecl) oldDecl->Release();
    if (oldPS)   oldPS->Release();
    if (oldVS)   oldVS->Release();
    if (oldRT)   oldRT->Release();
    bb->Release();
}
