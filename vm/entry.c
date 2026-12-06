/*
 * Clean-room runtime entry point, Perf/Eco mode resolver, CPU affinity policy,
 * crash diagnostics, and PE32 boot sequence for lb3-clean.
 */
#define _GNU_SOURCE

#include "recomp_abi.h"
#include "win32_api.h"
#include "gfx_api.h"
#include "vm_internal.h"

#include <SDL.h>

#include <ctype.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#include <dlfcn.h>
#endif

/* ---- Public runtime globals (declared in recomp_abi.h) ---- */
int  g_vm_log_level = 1;
char g_vm_game_dir[1024];
char g_vm_save_dir[1024];

/* ---- Perf / Eco mode state ---- */
static int       s_target_fps = 60;
static int       s_eco_mode   = 0;
static cpu_set_t s_cpu_all_set;
static cpu_set_t s_cpu_little_set;
static bool      s_cpu_sets_ready  = false;
static bool      s_has_hetero_cpus = false;

int vm_target_fps(void) {
    return __atomic_load_n(&s_target_fps, __ATOMIC_RELAXED);
}

void vm_set_target_fps(int fps) {
    if (fps < 0) fps = 0;
    if (fps > 240) fps = 240;
    __atomic_store_n(&s_target_fps, fps, __ATOMIC_RELAXED);
#ifdef __ANDROID__
    typedef void (*DxvkSetTargetFpsFn)(int);
    DxvkSetTargetFpsFn fn = (DxvkSetTargetFpsFn)dlsym(RTLD_DEFAULT, "dxvk_set_target_fps");
    if (fn) {
        fn(fps);
    }
#endif
    VM_LOG("[entry] live target_fps -> %d", fps);
}

int vm_eco_mode(void) {
    return s_eco_mode;
}

void vm_apply_worker_affinity(int prefer_little) {
    if (!s_cpu_sets_ready) return;
    if (prefer_little && s_has_hetero_cpus) {
        (void)sched_setaffinity(0, sizeof(s_cpu_little_set), &s_cpu_little_set);
    } else {
        (void)sched_setaffinity(0, sizeof(s_cpu_all_set), &s_cpu_all_set);
    }
}

/* ---- Weakly linked generated dispatch tables ---- */
extern const VmFuncEntry g_exe_funcs[]     __attribute__((weak));
extern const size_t      g_exe_func_count  __attribute__((weak));
extern const VmFuncEntry g_d3dx9_funcs[]   __attribute__((weak));
extern const size_t      g_d3dx9_func_count __attribute__((weak));
extern const VmFuncEntry g_d3dc_funcs[]    __attribute__((weak));
extern const size_t      g_d3dc_func_count __attribute__((weak));

/* ---- Fatal panic handler ---- */
void vm_panic(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    X86Ctx *ctx = vm_ctx_current();
    char full[1536];
    if (ctx) {
        uint32_t ret_va = 0u;
        if (g_vm_mem && ctx->esp >= VM_GUARD_END && ctx->esp < 0xFFFFFFFCu) {
            ret_va = vm_r32(ctx->esp);
        }
        snprintf(full, sizeof(full),
                 "[VM PANIC] %s\n"
                 "  tid=0x%X slot=%d last_va=0x%08X ret_va=0x%08X\n"
                 "  eax=0x%08X ecx=0x%08X edx=0x%08X ebx=0x%08X\n"
                 "  esp=0x%08X ebp=0x%08X esi=0x%08X edi=0x%08X teb=0x%08X\n",
                 msg,
                 ctx->tid, ctx->thread_slot, vm_get_last_dispatch_va(ctx), ret_va,
                 ctx->eax, ctx->ecx, ctx->edx, ctx->ebx,
                 ctx->esp, ctx->ebp, ctx->esi, ctx->edi, ctx->teb_va);
    } else {
        snprintf(full, sizeof(full), "[VM PANIC] %s\n", msg);
    }

    fputs(full, stderr);
    fflush(stderr);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_FATAL, "lb3-vm", full);
#endif
    abort();
}

/* ---- Async-signal-safe crash handler ---- */
static char *sig_append_str(char *dst, char *end, const char *s) {
    while (*s && dst < end) {
        *dst++ = *s++;
    }
    return dst;
}

static char *sig_append_hex(char *dst, char *end, uint64_t val, int digits) {
    static const char hex[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0 && dst < end; i--) {
        *dst++ = hex[(val >> (i * 4)) & 0xFu];
    }
    return dst;
}

static const char *sig_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGILL:  return "SIGILL";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    default:      return "SIGNAL";
    }
}

static void vm_crash_handler(int sig, siginfo_t *info, void *uctx) {
    char buf[1024];
    char *p   = buf;
    char *end = buf + sizeof(buf) - 1;

    p = sig_append_str(p, end, "\n=== [lb3-vm CRASH] ");
    p = sig_append_str(p, end, sig_name(sig));
    p = sig_append_str(p, end, " (si_code=0x");
    p = sig_append_hex(p, end, info ? (uint32_t)info->si_code : 0u, 8);
    p = sig_append_str(p, end, ") fault_addr=0x");
    uintptr_t fault = info ? (uintptr_t)info->si_addr : 0u;
    p = sig_append_hex(p, end, (uint64_t)fault, 16);

    if (g_vm_mem != NULL) {
        uintptr_t base = (uintptr_t)g_vm_mem;
        if (fault >= base && (uint64_t)(fault - base) < (1ULL << 32)) {
            uint32_t guest_va = (uint32_t)(fault - base);
            p = sig_append_str(p, end, " (guest_va=0x");
            p = sig_append_hex(p, end, guest_va, 8);
            p = sig_append_str(p, end, ")");
        }
    }
    p = sig_append_str(p, end, " ===\n");

#if defined(__aarch64__) && defined(__linux__)
    if (uctx != NULL) {
        const ucontext_t *uc = (const ucontext_t *)uctx;
        p = sig_append_str(p, end, "  host_pc=0x");
        p = sig_append_hex(p, end, (uint64_t)uc->uc_mcontext.pc, 16);
        p = sig_append_str(p, end, " host_sp=0x");
        p = sig_append_hex(p, end, (uint64_t)uc->uc_mcontext.sp, 16);
        p = sig_append_str(p, end, " host_lr=0x");
        p = sig_append_hex(p, end, (uint64_t)uc->uc_mcontext.regs[30], 16);
        p = sig_append_str(p, end, "\n");
    }
#else
    (void)uctx;
#endif

    X86Ctx *ctx = vm_ctx_current_signal_safe();
    if (ctx != NULL) {
        p = sig_append_str(p, end, "  guest_last_va=0x");
        p = sig_append_hex(p, end, vm_get_last_dispatch_va(ctx), 8);
        p = sig_append_str(p, end, " esp=0x");
        p = sig_append_hex(p, end, ctx->esp, 8);
        p = sig_append_str(p, end, " ebp=0x");
        p = sig_append_hex(p, end, ctx->ebp, 8);
        p = sig_append_str(p, end, " tid=0x");
        p = sig_append_hex(p, end, ctx->tid, 8);
        p = sig_append_str(p, end, "\n  eax=0x");
        p = sig_append_hex(p, end, ctx->eax, 8);
        p = sig_append_str(p, end, " ecx=0x");
        p = sig_append_hex(p, end, ctx->ecx, 8);
        p = sig_append_str(p, end, " edx=0x");
        p = sig_append_hex(p, end, ctx->edx, 8);
        p = sig_append_str(p, end, " ebx=0x");
        p = sig_append_hex(p, end, ctx->ebx, 8);
        p = sig_append_str(p, end, " esi=0x");
        p = sig_append_hex(p, end, ctx->esi, 8);
        p = sig_append_str(p, end, " edi=0x");
        p = sig_append_hex(p, end, ctx->edi, 8);
        p = sig_append_str(p, end, "\n");

        if (g_vm_mem != NULL &&
            ctx->esp >= VM_STACK_REGION &&
            ctx->esp < VM_STACK_REGION + VM_MAX_THREADS * VM_STACK_STRIDE - 16u) {
            p = sig_append_str(p, end, "  stack[0..3]: 0x");
            p = sig_append_hex(p, end, vm_r32(ctx->esp + 0u), 8);
            p = sig_append_str(p, end, " 0x");
            p = sig_append_hex(p, end, vm_r32(ctx->esp + 4u), 8);
            p = sig_append_str(p, end, " 0x");
            p = sig_append_hex(p, end, vm_r32(ctx->esp + 8u), 8);
            p = sig_append_str(p, end, " 0x");
            p = sig_append_hex(p, end, vm_r32(ctx->esp + 12u), 8);
            p = sig_append_str(p, end, "\n");
        }
    }

    *p = '\0';
    ssize_t unused = write(STDERR_FILENO, buf, (size_t)(p - buf));
    (void)unused;
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_FATAL, "lb3-vm", buf);
#endif

    raise(sig);
}

static uint8_t s_alt_sigstack[32768];

static void install_crash_handlers(void) {
    stack_t ss;
    ss.ss_sp    = s_alt_sigstack;
    ss.ss_size  = sizeof(s_alt_sigstack);
    ss.ss_flags = 0;
    (void)sigaltstack(&ss, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = vm_crash_handler;
    sa.sa_flags     = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGILL,  &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGFPE,  &sa, NULL);
}

/* ---- Filesystem helpers ---- */
static bool file_exists(const char *path) {
    struct stat st;
    return (path != NULL && stat(path, &st) == 0 && S_ISREG(st.st_mode));
}

static bool dir_exists(const char *path) {
    struct stat st;
    return (path != NULL && stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

static void ensure_dir_exists(const char *path) {
    if (!path || !path[0]) return;
    if (dir_exists(path)) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len > 1 && tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static bool find_pe_file(const char *filename, char *out_path, size_t out_cap) {
    /* 1. Try modvfs override first */
    if (modvfs_resolve(filename, out_path, out_cap) != NULL && file_exists(out_path)) {
        return true;
    }

    /* 2. Direct path under g_vm_game_dir */
    snprintf(out_path, out_cap, "%s/%s", g_vm_game_dir, filename);
    if (file_exists(out_path)) return true;

    /* 3. Lowercase variant under g_vm_game_dir */
    char lower[256];
    size_t i = 0;
    for (; filename[i] && i + 1 < sizeof(lower); i++) {
        lower[i] = (char)tolower((unsigned char)filename[i]);
    }
    lower[i] = '\0';
    snprintf(out_path, out_cap, "%s/%s", g_vm_game_dir, lower);
    if (file_exists(out_path)) return true;

    /* 4. Check save dir (e.g. bundled DLLs placed next to configs) */
    snprintf(out_path, out_cap, "%s/%s", g_vm_save_dir, filename);
    if (file_exists(out_path)) return true;
    snprintf(out_path, out_cap, "%s/%s", g_vm_save_dir, lower);
    if (file_exists(out_path)) return true;

    return false;
}

static void resolve_runtime_paths(int argc, char **argv) {
    const char *env_log = getenv("LB3_LOG_LEVEL");
    if (!env_log) env_log = getenv("VM_LOG_LEVEL");
    if (env_log && env_log[0]) {
        g_vm_log_level = atoi(env_log);
    }

    const char *game_override = NULL;
    if (argc > 1 && argv[1] && argv[1][0] && argv[1][0] != '-') {
        game_override = argv[1];
    }
    if (!game_override) {
        game_override = getenv("LB3_GAME_DIR");
    }

    const char *save_override = getenv("LB3_SAVE_DIR");

#ifdef __ANDROID__
    const char *ext_path = SDL_AndroidGetExternalStoragePath();
    const char *int_path = SDL_AndroidGetInternalStoragePath();
    const char *base_dir = (ext_path && ext_path[0]) ? ext_path
                         : ((int_path && int_path[0]) ? int_path : "/sdcard/lb3");

    if (game_override && game_override[0]) {
        snprintf(g_vm_game_dir, sizeof(g_vm_game_dir), "%s", game_override);
    } else {
        char probe[1024];
        const char *candidates[5];
        int ncand = 0;
        char ext_game[1024];
        snprintf(ext_game, sizeof(ext_game), "%s/game", base_dir);
        candidates[ncand++] = base_dir;
        candidates[ncand++] = ext_game;
        candidates[ncand++] = "/sdcard/lb3";
        candidates[ncand++] = "/sdcard/LEGOBatman3";
        if (int_path && int_path[0]) candidates[ncand++] = int_path;

        g_vm_game_dir[0] = '\0';
        for (int c = 0; c < ncand; c++) {
            snprintf(probe, sizeof(probe), "%s/LEGOBatman3.exe", candidates[c]);
            if (file_exists(probe)) {
                snprintf(g_vm_game_dir, sizeof(g_vm_game_dir), "%s", candidates[c]);
                break;
            }
        }
        if (!g_vm_game_dir[0]) {
            snprintf(g_vm_game_dir, sizeof(g_vm_game_dir), "%s", base_dir);
        }
    }

    if (save_override && save_override[0]) {
        snprintf(g_vm_save_dir, sizeof(g_vm_save_dir), "%s", save_override);
    } else {
        snprintf(g_vm_save_dir, sizeof(g_vm_save_dir), "%s/save", base_dir);
    }
#else
    if (game_override && game_override[0]) {
        snprintf(g_vm_game_dir, sizeof(g_vm_game_dir), "%s", game_override);
    } else {
        snprintf(g_vm_game_dir, sizeof(g_vm_game_dir), ".");
    }
    if (save_override && save_override[0]) {
        snprintf(g_vm_save_dir, sizeof(g_vm_save_dir), "%s", save_override);
    } else {
        snprintf(g_vm_save_dir, sizeof(g_vm_save_dir), "%s/save", g_vm_game_dir);
    }
#endif

    ensure_dir_exists(g_vm_save_dir);
#ifdef __ANDROID__
    {
        char log_path[1100];
        snprintf(log_path, sizeof(log_path), "%s/log.txt", base_dir);
        FILE *lf = freopen(log_path, "w", stderr);
        if (lf) {
            setvbuf(stderr, NULL, _IOLBF, 0);
        }
        __android_log_print(ANDROID_LOG_INFO, "lb3-vm",
                            "[entry] game_dir=%s save_dir=%s log=%s (freopen=%s errno=%d)",
                            g_vm_game_dir, g_vm_save_dir, log_path, lf ? "ok" : "FAIL", errno);
    }
#endif
    VM_LOG("[entry] game_dir=%s save_dir=%s", g_vm_game_dir, g_vm_save_dir);
}

/* ---- Perf vs Eco mode resolver & CPU core affinity ---- */
static bool parse_int_strict(const char *s, int *out) {
    if (!s) return false;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return false;
    char *endp = NULL;
    long v = strtol(s, &endp, 10);
    if (endp == s) return false;
    *out = (int)v;
    return true;
}

static bool read_fps_cap_file(const char *path, int *out_fps) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char line[128];
    bool ok = false;
    if (fgets(line, (int)sizeof(line), f) != NULL) {
        ok = parse_int_strict(line, out_fps);
    }
    fclose(f);
    return ok;
}

static void apply_cpu_affinity_policy(int eco) {
    long ncpus_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpus_l <= 0) ncpus_l = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus_l <= 0) return;
    int ncpus = (ncpus_l > CPU_SETSIZE) ? CPU_SETSIZE : (int)ncpus_l;

    cpu_set_t all_set;
    CPU_ZERO(&all_set);
    for (int i = 0; i < ncpus; i++) {
        CPU_SET(i, &all_set);
    }
    s_cpu_all_set = all_set;
    s_cpu_little_set = all_set;
    s_has_hetero_cpus = false;
    s_cpu_sets_ready = true;

    /* Detect heterogeneous big/prime cores via cpuinfo_max_freq for both Perf
     * and Eco modes: pinning the main thread to big cores lets Eco mode finish
     * each 30 FPS frame rapidly and sleep in low-power C-state (race-to-idle)
     * instead of dropping to 14-15 FPS on 691 MHz LITTLE cores. */
    const int main_nice = eco ? -2 : -4;
    long freqs[64];
    int  limit = (ncpus < 64) ? ncpus : 64;
    long min_freq = -1;
    long max_freq = -1;

    for (int i = 0; i < limit; i++) {
        freqs[i] = -1;
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        long khz = 0;
        if (fscanf(f, "%ld", &khz) == 1 && khz > 0) {
            freqs[i] = khz;
            if (min_freq < 0 || khz < min_freq) min_freq = khz;
            if (max_freq < 0 || khz > max_freq) max_freq = khz;
        }
        fclose(f);
    }

    if (min_freq > 0 && max_freq > min_freq) {
        cpu_set_t big_set;
        cpu_set_t little_set;
        CPU_ZERO(&big_set);
        CPU_ZERO(&little_set);
        int big_count = 0;
        int little_count = 0;
        for (int i = 0; i < limit; i++) {
            if (freqs[i] > min_freq) {
                CPU_SET(i, &big_set);
                big_count++;
            } else if (freqs[i] > 0) {
                CPU_SET(i, &little_set);
                little_count++;
            }
        }
        if (little_count > 0) {
            s_cpu_little_set = little_set;
            s_has_hetero_cpus = true;
        }
        if (big_count > 0) {
            /* Pin ONLY the main game thread to big/prime cores; spawned workers
             * reset their affinity via vm_apply_worker_affinity() so LITTLE cores
             * carry background/worker load without starving the main thread. */
            (void)sched_setaffinity(0, sizeof(big_set), &big_set);
            (void)setpriority(PRIO_PROCESS, 0, main_nice);
            VM_LOG("[entry] CPU policy: %s (main pinned to %d big cores, nice=%d, %d LITTLE cores for background, max=%ld kHz)",
                   eco ? "Eco" : "Perf", big_count, main_nice, little_count, max_freq);
            return;
        }
    }

    /* Symmetric or unreadable cpufreq: allow all cores with elevated priority */
    (void)sched_setaffinity(0, sizeof(all_set), &all_set);
    (void)setpriority(PRIO_PROCESS, 0, main_nice);
    VM_LOG("[entry] CPU policy: %s (all %d cores, nice=%d)", eco ? "Eco" : "Perf", ncpus, main_nice);
}

static void resolve_perf_eco_mode(void) {
    /* 1. Default FPS cap */
    int fps = 60;
    int parsed = 0;
    const char *env_def = getenv("LB3_DEFAULT_FPS_CAP");
    if (env_def && parse_int_strict(env_def, &parsed)) {
        fps = parsed;
    }

    /* 2. Persisted user setting: <save_dir>/fps_cap.txt */
    char fps_path[1100];
    snprintf(fps_path, sizeof(fps_path), "%s/fps_cap.txt", g_vm_save_dir);
    if (read_fps_cap_file(fps_path, &parsed)) {
        fps = parsed;
    }

    /* 3. Explicit environment override: LB3_FPS_CAP */
    const char *env_fps = getenv("LB3_FPS_CAP");
    if (env_fps && parse_int_strict(env_fps, &parsed)) {
        fps = parsed;
    }

    if (fps < 0) fps = 0;
    s_target_fps = fps;

    /* 4. Resolve Eco vs Perf mode */
    int eco = (s_target_fps > 0 && s_target_fps <= 35) ? 1 : 0;
    const char *env_eco = getenv("LB3_ECO_MODE");
    if (env_eco && env_eco[0]) {
        if (strcasecmp(env_eco, "1") == 0 ||
            strcasecmp(env_eco, "on") == 0 ||
            strcasecmp(env_eco, "true") == 0 ||
            strcasecmp(env_eco, "yes") == 0 ||
            strcasecmp(env_eco, "eco") == 0) {
            eco = 1;
        } else if (strcasecmp(env_eco, "0") == 0 ||
                   strcasecmp(env_eco, "off") == 0 ||
                   strcasecmp(env_eco, "false") == 0 ||
                   strcasecmp(env_eco, "no") == 0 ||
                   strcasecmp(env_eco, "perf") == 0) {
            eco = 0;
        }
        /* "auto" keeps FPS-derived eco value */
    }
    s_eco_mode = eco;

    /* Export active state so graphics/DXVK/Win32 layers stay synchronized */
    setenv("LB3_ECO_ACTIVE", s_eco_mode ? "1" : "0", 1);
    {
        char fps_env[32];
        snprintf(fps_env, sizeof(fps_env), "%d", s_target_fps);
        setenv("LB3_TARGET_FPS", fps_env, 1);
    }

    /* 5. Auto-seed DXVK configuration files & state cache path */
    char dxvk_perf[1100];
    char dxvk_eco[1100];
    snprintf(dxvk_perf, sizeof(dxvk_perf), "%s/dxvk.conf", g_vm_save_dir);
    snprintf(dxvk_eco,  sizeof(dxvk_eco),  "%s/dxvk_eco.conf", g_vm_save_dir);

    static const char k_dxvk_default_cfg[] =
        "d3d9.floatEmulation = False\n"
        "d3d9.strictPow = False\n"
        "d3d9.lenientClear = True\n"
        "d3d9.generalHazards = False\n"
        "d3d9.presentInterval = 1\n"
        "d3d9.tearFree = True\n"
        "d3d9.maxFrameLatency = 2\n"
        "d3d9.deviceLocalConstantBuffers = False\n"
        "dxvk.numCompilerThreads = 4\n";
    static const char k_dxvk_eco_legacy_cfg[] =
        "d3d9.floatEmulation = False\n"
        "d3d9.strictPow = False\n"
        "d3d9.lenientClear = True\n"
        "d3d9.generalHazards = False\n"
        "d3d9.presentInterval = 1\n"
        "d3d9.tearFree = True\n"
        "d3d9.maxFrameLatency = 2\n"
        "d3d9.deviceLocalConstantBuffers = False\n"
        "dxvk.numCompilerThreads = 2\n";

    if (!file_exists(dxvk_perf)) {
        FILE *cf = fopen(dxvk_perf, "wb");
        if (cf) {
            fputs(k_dxvk_default_cfg, cf);
            fclose(cf);
        }
    }
    bool write_eco_cfg = !file_exists(dxvk_eco);
    if (!write_eco_cfg) {
        /* Upgrade legacy auto-seeded 2-thread dxvk_eco.conf to 4 LITTLE-core compiler threads
         * without clobbering any custom user configuration. */
        FILE *ef = fopen(dxvk_eco, "rb");
        if (ef) {
            char buf[512];
            size_t n = fread(buf, 1, sizeof(buf) - 1, ef);
            fclose(ef);
            buf[n] = '\0';
            if (n == sizeof(k_dxvk_eco_legacy_cfg) - 1 &&
                memcmp(buf, k_dxvk_eco_legacy_cfg, n) == 0) {
                write_eco_cfg = true;
            }
        }
    }
    if (write_eco_cfg) {
        FILE *cf = fopen(dxvk_eco, "wb");
        if (cf) {
            fputs(k_dxvk_default_cfg, cf);
            fclose(cf);
        }
    }

    const char *chosen_dxvk = NULL;
    if (s_eco_mode && file_exists(dxvk_eco)) {
        chosen_dxvk = dxvk_eco;
    } else if (file_exists(dxvk_perf)) {
        chosen_dxvk = dxvk_perf;
    }
    if (chosen_dxvk != NULL) {
        setenv("DXVK_CONFIG_FILE", chosen_dxvk, 1);
    }
    setenv("DXVK_STATE_CACHE", "1", 0);
    setenv("DXVK_STATE_CACHE_PATH", g_vm_save_dir, 0);
    setenv("DXVK_LOG_PATH", "none", 0);
    setenv("DXVK_LOG_LEVEL", "info", 0);

    VM_LOG("[entry] mode=%s target_fps=%d dxvk_conf=%s",
           s_eco_mode ? "ECO" : "PERF",
           s_target_fps,
           chosen_dxvk ? chosen_dxvk : "(none)");

    apply_cpu_affinity_policy(s_eco_mode);
}

/* ---- Debug / Audit launch mode: LevelSelect + CutSkip Always ---- */
static bool env_truthy(const char *name) {
    const char *v = getenv(name);
    if (!v || !v[0]) return false;
    return (v[0] == '1' || strcasecmp(v, "true") == 0 || strcasecmp(v, "on") == 0 || strcasecmp(v, "yes") == 0);
}

static void write_text_file(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(content, f);
        fclose(f);
    }
}

static void maybe_enable_debug_scene_mode(void) {
    char flag_hud[1100], flag_scenes[1100];
    snprintf(flag_hud,    sizeof(flag_hud),    "%s/debug_hud.txt",    g_vm_save_dir);
    snprintf(flag_scenes, sizeof(flag_scenes), "%s/debug_scenes.txt", g_vm_save_dir);

    bool enable = env_truthy("LB3_DEBUG_HUD") || env_truthy("LB3_DEBUG_SCENES")
               || file_exists(flag_hud) || file_exists(flag_scenes);
    if (!enable) return;

    /* Create <save_dir>/tmp/LB3AuditFrontend/ loose files.
     * GAME*.DAT mounting overwrites the default device (0x1C69450) with NuDatFileDevice,
     * so both relative and drive-letter paths search GAME*.DAT. The built-in "temp:"
     * NuFileDevice (type 3, backed by GetTempPathA -> C:\Temp\ -> <save_dir>/tmp/) stays
     * permanently on the Win32 OS disk device. "stuff\FrontendConfigs\" and
     * "temp:LB3AuditFrontend\" are both exactly 23 bytes (including NUL). */
    char dir1[1100], dir2[1100], p_cfg[1150], p_menu[1150], p_opts[1150], p_lvls[1150];
    snprintf(dir1,   sizeof(dir1),   "%s/tmp", g_vm_save_dir);
    snprintf(dir2,   sizeof(dir2),   "%s/tmp/LB3AuditFrontend", g_vm_save_dir);
    mkdir(dir1, 0755);
    mkdir(dir2, 0755);

    snprintf(p_cfg,  sizeof(p_cfg),  "%s/LB3AuditConfig.txt", dir2);
    snprintf(p_menu, sizeof(p_menu), "%s/LB3AuditMenu.txt",   dir2);
    snprintf(p_opts, sizeof(p_opts), "%s/LB3AuditOpts.txt",   dir2);
    snprintf(p_lvls, sizeof(p_lvls), "%s/LB3AuditLevels.txt", dir2);

    write_text_file(p_cfg,
        "LevelSelect \"LB3AuditLevels.txt\"\n"
        "MainMenu \"LB3AuditMenu.txt\"\n"
        "OptionsMenu \"LB3AuditOpts.txt\"\n"
        "Collection \"collection.txt\"\n"
        "CutSkip Always\n");

    write_text_file(p_menu,
        "LevelSelect\n"
        "NewGame\n"
        "LoadGame\n"
        "Options\n"
        "QuitGame\n");

    write_text_file(p_opts,
        "Music\n"
        "Volume\n"
        "Subtitles\n"
        "Controls\n"
        "Video\n"
        "Effects\n"
        "Credits\n"
        "ShowControls\n"
        "SafeArea\n");

    write_text_file(p_lvls,
        "BeginEntry\nlevel 7LEGOEuropeC\ncornwall LEVEL7_EUROPE\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 15FortressA\ncornwall LEVEL15_FORTRESS\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 15FortressB\ncornwall LEVEL15_FORTRESS\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel Bonus_60sBatmanA\ncornwall LEVEL_60sBatman\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 3SpaceA\ncornwall LEVEL3_SPACE\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 8BrainiacGothamA\ncornwall LEVEL8_BRAINIACGOTHAM\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 3Space_IntroA\ncornwall LEVEL3_SPACE\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 9Zamaron_Intro\ncornwall LEVEL9_ZAMARON\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 8BrainiacGothamB\ncornwall LEVEL8_BRAINIACGOTHAM\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 12YsmaultB\ncornwall LEVEL12_YSMAULT\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 14QwardA\ncornwall LEVEL14_QWARD\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 10OdymA\ncornwall LEVEL10_ODYM\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 11NokA\ncornwall LEVEL11_NOK\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 13OkaaraA\ncornwall LEVEL13_OKAARA\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 1SewersA\ncornwall LEVEL1_SEWERS\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 1SewersB\ncornwall LEVEL1_SEWERS\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 2BatcaveFightA\ncornwall LEVEL2_BATCAVE\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 4WatchtowerA\ncornwall LEVEL4_WATCHTOWER\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel 9ZamaronA\ncornwall LEVEL9_ZAMARON\nstory\nEndEntry\n\n"
        "BeginEntry\nlevel Hub\nEndEntry\n\n"
        "BeginEntry\nlevel Batcave\nEndEntry\n\n"
        "BeginEntry\nlevel Moon\nEndEntry\n");

    /* Exact byte-length match checks before redirecting FrontendConfigs to temp: OS disk */
    if (g_vm_mem
        && memcmp(vm_ptr(0x01535A1Cu), "stuff\\FrontendConfigs\\", 23) == 0
        && memcmp(vm_ptr(0x01535A34u), "Default_Config.txt", 19) == 0) {
        memcpy(vm_ptr(0x01535A1Cu), "temp:LB3AuditFrontend\\", 23);
        memcpy(vm_ptr(0x01535A34u), "LB3AuditConfig.txt", 19);
        vm_w32(0x018C3EE0u, 0u); /* CutSkip Always */
        VM_LOG("[audit] Debug Scene Mode enabled: temp:LB3AuditFrontend\\ (22 scenes/bosses/intros) + CutSkip Always");
    }
}

/* ---- Dispatch table registration helper ---- */
static void register_weak_table(const char *label,
                                const VmFuncEntry *entries,
                                const size_t *count_ptr) {
    if (entries == NULL || count_ptr == NULL) {
        VM_LOG("[entry] dispatch table %s not linked (weak)", label);
        return;
    }
    size_t n = *count_ptr;
    if (n == 0) return;
    vm_dispatch_register_table(entries, n);
    VM_LOG("[entry] registered %zu functions from %s", n, label);
}

/* ---- Main entry point (SDL_main on Android via SDL_main.h) ---- */
int main(int argc, char *argv[]) {
    install_crash_handlers();
    resolve_runtime_paths(argc, argv);
    resolve_perf_eco_mode();

    /* 1. Core VM memory arena, PEB, and dispatch table */
    vm_arena_init();
    vm_loader_init();
    vm_dispatch_init();

    /* 2. Loose-file mod VFS */
    modvfs_init();

    /* 3. Win32 API emulation subsystems */
    win32_registry_init();
    win32_init_kernel_fs();
    win32_init_kernel_thread();
    win32_init_kernel_sys();
    win32_init_crt();
    win32_init_user();
    win32_init_input();
    win32_init_xaudio();
    win32_init_stubs();
    win32_init_setjmp();

    /* 4. Direct3D 9 & virtual touch controller bridge */
    gfx_d3d9_init();
    vpad_init_config();

    /* 5. Generated lifted function dispatch tables */
    register_weak_table("g_exe_funcs",   g_exe_funcs,   &g_exe_func_count);
    register_weak_table("g_d3dx9_funcs", g_d3dx9_funcs, &g_d3dx9_func_count);
    register_weak_table("g_d3dc_funcs",  g_d3dc_funcs,  &g_d3dc_func_count);

    /* 6. Native ARM64 NEON & Vorbis overrides */
    vm_register_native_accels();

    /* 7. SDL2 host window & event loop setup */
    host_sdl_init();

    /* 8. Allocate and initialize main guest thread context */
    X86Ctx *main_ctx = vm_ctx_alloc();
    vm_ctx_init_thread(main_ctx);

    /* 9. Load guest PE32 modules: helper DLLs first so EXE IAT binds to them */
    char pe_path[1100];

    if (find_pe_file("d3dx9_43.dll", pe_path, sizeof(pe_path))) {
        if (!vm_load_pe(pe_path, VM_D3DX9_BASE, true, main_ctx)) {
            VM_LOG("[entry] WARNING: failed to load %s", pe_path);
        }
    } else {
        VM_LOG("[entry] WARNING: d3dx9_43.dll not found in %s", g_vm_game_dir);
    }

    if (find_pe_file("D3DCompiler_43.dll", pe_path, sizeof(pe_path))) {
        if (!vm_load_pe(pe_path, VM_D3DC_BASE, true, main_ctx)) {
            VM_LOG("[entry] WARNING: failed to load %s", pe_path);
        }
    } else {
        VM_LOG("[entry] WARNING: D3DCompiler_43.dll not found in %s", g_vm_game_dir);
    }

    if (!find_pe_file("LEGOBatman3.exe", pe_path, sizeof(pe_path))) {
        vm_panic("LEGOBatman3.exe not found in %s", g_vm_game_dir);
    }
    const VmModule *exe_mod = vm_load_pe(pe_path, VM_EXE_BASE, false, main_ctx);
    if (!exe_mod) {
        vm_panic("Failed to load PE32 image %s", pe_path);
    }

    /* 9b. Optional Debug Scene Selector + CutSkip Always (only when debug_hud/debug_scenes active) */
    maybe_enable_debug_scene_mode();

    /* 10. Run static TLS callbacks (DLL_PROCESS_ATTACH) */
    vm_run_tls_callbacks(exe_mod, main_ctx, 1u);

    /* 11. Transfer control to LEGOBatman3.exe entry point */
    VM_LOG("[entry] Entering %s at VA 0x%08X (ESP=0x%08X)",
           exe_mod->name, exe_mod->entry_va, main_ctx->esp);
    uint32_t exit_code = vm_call_guest(main_ctx, exe_mod->entry_va, 0, NULL);

    VM_LOG("[entry] Guest exited with code %u", exit_code);
    vm_ctx_release_thread(main_ctx);
    return (int)exit_code;
}
