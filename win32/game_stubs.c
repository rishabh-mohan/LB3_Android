/*
 * Clean-room COM, Steamworks, Registry, Shell, GDI, Networking, and platform
 * stubs for lb3-clean (105 Win32 exports across 14 DLLs).
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* =========================================================================
 * Common helpers
 * ========================================================================= */

static inline void vm_ret_thiscall(X86Ctx *ctx, uint32_t ret, uint32_t explicit_nargs) {
    vm_ret_stdcall(ctx, ret, explicit_nargs);
}

static inline void vm_ret_thiscall64(X86Ctx *ctx, uint64_t ret, uint32_t explicit_nargs) {
    ctx->eax = (uint32_t)(ret & 0xFFFFFFFFu);
    ctx->edx = (uint32_t)(ret >> 32);
    ctx->esp += 4u + 4u * explicit_nargs;
}

static uint32_t stub_monotonic_sec(void) {
    static struct timespec g_t0 = {0, 0};
    static int g_t0_init = 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!g_t0_init) {
        g_t0 = now;
        g_t0_init = 1;
        return 0u;
    }
    int64_t diff = (int64_t)now.tv_sec - (int64_t)g_t0.tv_sec;
    return diff > 0 ? (uint32_t)diff : 0u;
}

static int ci_strcmp(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* =========================================================================
 * 1. ole32.dll (5 symbols, __stdcall)
 * ========================================================================= */

typedef struct W32Guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} W32Guid;

static const W32Guid g_xaudio2_clsids[6] = {
    /* 1. XAudio2 2.7 retail:     5a508685-a254-4fba-9b82-9a24b00306af */
    { 0x5a508685u, 0xa254u, 0x4fbau, { 0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf } },
    /* 2. XAudio2 2.7 debug/2.6:  4c5e637a-16c7-4de3-9c46-5ed22181962d */
    { 0x4c5e637au, 0x16c7u, 0x4de3u, { 0x9c, 0x46, 0x5e, 0xd2, 0x21, 0x81, 0x96, 0x2d } },
    /* 3. XAudio2 2.5:            b802058a-464a-42db-bc10-b650d6f2586a */
    { 0xb802058au, 0x464au, 0x42dbu, { 0xbc, 0x10, 0xb6, 0x50, 0xd6, 0xf2, 0x58, 0x6a } },
    /* 4. XAudio2 2.4:            4c9b6dde-6809-46e6-a278-9b6a97588670 */
    { 0x4c9b6ddeu, 0x6809u, 0x46e6u, { 0xa2, 0x78, 0x9b, 0x6a, 0x97, 0x58, 0x86, 0x70 } },
    /* 5. XAudio2 2.2/2.3:        e21a7345-eb21-468e-be50-804db97cf708 */
    { 0xe21a7345u, 0xeb21u, 0x468eu, { 0xbe, 0x50, 0x80, 0x4d, 0xb9, 0x7c, 0xf7, 0x08 } },
    /* 6. XAudio2 2.1/2.0:        03219e78-5bc3-44d1-b92e-f63d89cc6526 */
    { 0x03219e78u, 0x5bc3u, 0x44d1u, { 0xb9, 0x2e, 0xf6, 0x3d, 0x89, 0xcc, 0x65, 0x26 } },
};

static bool guid_matches_guest(uint32_t va, const W32Guid *g) {
    if (!va) return false;
    W32Guid cur;
    memcpy(&cur, vm_ptr(va), sizeof(cur));
    return cur.data1 == g->data1 &&
           cur.data2 == g->data2 &&
           cur.data3 == g->data3 &&
           memcmp(cur.data4, g->data4, 8) == 0;
}

static void w32_CoInitialize(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 1u);
}

static void w32_CoInitializeEx(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 2u);
}

static void w32_CoUninitialize(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 0u);
}

static void w32_CoSetProxyBlanket(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 8u);
}

static void w32_CoCreateInstance(X86Ctx *ctx) {
    uint32_t rclsid = vm_arg(ctx, 0);
    uint32_t ppv    = vm_arg(ctx, 4);

    if (!ppv) {
        vm_ret_stdcall(ctx, W32_E_POINTER, 5u);
        return;
    }

    for (size_t i = 0; i < sizeof(g_xaudio2_clsids) / sizeof(g_xaudio2_clsids[0]); i++) {
        if (guid_matches_guest(rclsid, &g_xaudio2_clsids[i])) {
            uint32_t xa = xaudio_create_instance();
            vm_w32(ppv, xa);
            vm_ret_stdcall(ctx, xa ? W32_S_OK : W32_E_FAIL, 5u);
            return;
        }
    }

    vm_w32(ppv, 0u);
    vm_ret_stdcall(ctx, W32_REGDB_E_CLASSNOTREG, 5u);
}

/* =========================================================================
 * 2. steam_api.dll (11 __cdecl exports + 5 __thiscall C++ interfaces)
 * ========================================================================= */

#define STEAM_APP_ID        313690u
#define STEAM_USER_ID_64    0x0110000100001337ULL
#define STEAM_RELEASE_TIME  1415664000u

static pthread_mutex_t g_steam_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            g_steam_ready = false;
static uint32_t        g_steam_user_obj = 0;
static uint32_t        g_steam_apps_obj = 0;
static uint32_t        g_steam_rs_obj   = 0;
static uint32_t        g_steam_stats_obj = 0;
static uint32_t        g_steam_utils_obj = 0;
static uint32_t        g_steam_str_english = 0;
static uint32_t        g_steam_str_us      = 0;
static uint32_t        g_steam_str_empty   = 0;
static uint32_t        g_steam_enum_buf    = 0;

/* Generic __thiscall stub helpers for unused vtable slots */
static void tc_ret0_0(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 0u); }
static void tc_ret0_1(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 1u); }
static void tc_ret0_2(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 2u); }
static void tc_ret0_3(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 3u); }
static void tc_ret0_4(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 4u); }
static void tc_ret0_5(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 5u); }
static void tc_ret0_6(X86Ctx *ctx) { vm_ret_thiscall(ctx, 0u, 6u); }
static void tc_ret1_0(X86Ctx *ctx) { vm_ret_thiscall(ctx, 1u, 0u); }
static void tc_ret1_1(X86Ctx *ctx) { vm_ret_thiscall(ctx, 1u, 1u); }
static void tc_ret1_2(X86Ctx *ctx) { vm_ret_thiscall(ctx, 1u, 2u); }
static void tc_ret1_3(X86Ctx *ctx) { vm_ret_thiscall(ctx, 1u, 3u); }
static void tc_ret64_0_1(X86Ctx *ctx) { vm_ret_thiscall64(ctx, 0ULL, 1u); }
static void tc_ret64_0_2(X86Ctx *ctx) { vm_ret_thiscall64(ctx, 0ULL, 2u); }
static void tc_ret64_0_3(X86Ctx *ctx) { vm_ret_thiscall64(ctx, 0ULL, 3u); }

/* --- ISteamUser --- */
static void steam_user_GetHSteamUser(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, 1u, 0u);
}
static void steam_user_BLoggedOn(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, 1u, 0u);
}
static void steam_user_GetSteamID(X86Ctx *ctx) {
    /* MSVC x86 sret hidden pointer in explicit arg0 for 8-byte CSteamID */
    uint32_t out_va = vm_arg(ctx, 0);
    if (out_va) {
        vm_w64(out_va, STEAM_USER_ID_64);
    }
    vm_ret_thiscall(ctx, out_va, 1u);
}

/* --- ISteamApps --- */
static void steam_apps_GetCurrentGameLanguage(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, g_steam_str_english, 0u);
}
static void steam_apps_GetAvailableGameLanguages(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, g_steam_str_english, 0u);
}
static void steam_apps_GetEarliestPurchaseUnixTime(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, STEAM_RELEASE_TIME, 1u);
}
static void steam_apps_GetAppInstallDir(X86Ctx *ctx) {
    uint32_t pch_va = vm_arg(ctx, 1);
    uint32_t cap    = vm_arg(ctx, 2);
    const char *dir = "C:\\LEGOBatman3";
    uint32_t len = (uint32_t)strlen(dir);
    if (pch_va && cap > 0) {
        uint32_t copy = (len < cap - 1u) ? len : (cap - 1u);
        memcpy(vm_ptr(pch_va), dir, copy);
        vm_w8(pch_va + copy, 0);
        vm_ret_thiscall(ctx, copy, 3u);
    } else {
        vm_ret_thiscall(ctx, 0u, 3u);
    }
}

/* --- ISteamRemoteStorage (real file backing under <g_vm_save_dir>/steamcloud/) --- */
static bool steam_cloud_root(char *out, size_t cap) {
    const char *base = (g_vm_save_dir[0] != '\0') ? g_vm_save_dir : ".";
    int n = snprintf(out, cap, "%s/steamcloud", base);
    if (n <= 0 || (size_t)n >= cap) return false;
    w32_mkdir_p(out);
    return true;
}

static bool steam_cloud_resolve(const char *guest_name, char *out_host, size_t cap, bool ensure_parent) {
    if (!guest_name || !guest_name[0]) return false;
    char root[1024];
    if (!steam_cloud_root(root, sizeof(root))) return false;

    /* Sanitize relative path: replace '\' with '/', reject path traversal */
    char clean[512];
    size_t j = 0;
    const char *p = guest_name;
    while (*p == '/' || *p == '\\') p++;
    while (*p && j + 1 < sizeof(clean)) {
        char c = *p++;
        if (c == '\\') c = '/';
        if (c == '/' && j > 0 && clean[j - 1] == '/') continue;
        clean[j++] = c;
    }
    clean[j] = '\0';
    if (clean[0] == '\0') return false;

    /* Reject ".." path components */
    const char *seg = clean;
    while (*seg) {
        const char *slash = strchr(seg, '/');
        size_t slen = slash ? (size_t)(slash - seg) : strlen(seg);
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') return false;
        if (!slash) break;
        seg = slash + 1;
    }

    int n = snprintf(out_host, cap, "%s/%s", root, clean);
    if (n <= 0 || (size_t)n >= cap) return false;

    if (ensure_parent) {
        char *last_slash = strrchr(out_host, '/');
        if (last_slash && last_slash != out_host) {
            *last_slash = '\0';
            w32_mkdir_p(out_host);
            *last_slash = '/';
        }
    }
    return true;
}

typedef struct SteamCloudWalk {
    int   target_idx;   /* -1 = count only, >=0 = find entry at target_idx */
    int   count;
    bool  found;
    char  found_rel[512];
    int32_t found_size;
} SteamCloudWalk;

static void steam_cloud_walk_dir(const char *dir_host, const char *rel_prefix, SteamCloudWalk *w) {
    DIR *d = opendir(dir_host);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[1024];
        int fn = snprintf(full, sizeof(full), "%s/%s", dir_host, de->d_name);
        if (fn <= 0 || (size_t)fn >= sizeof(full)) continue;
        char rel[512];
        if (rel_prefix[0]) {
            snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, de->d_name);
        } else {
            snprintf(rel, sizeof(rel), "%s", de->d_name);
        }
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            steam_cloud_walk_dir(full, rel, w);
            if (w->found) break;
        } else if (S_ISREG(st.st_mode)) {
            if (w->target_idx >= 0 && w->count == w->target_idx) {
                snprintf(w->found_rel, sizeof(w->found_rel), "%s", rel);
                w->found_size = (int32_t)st.st_size;
                w->found = true;
                break;
            }
            w->count++;
        }
    }
    closedir(d);
}

static void steam_rs_FileWrite(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    uint32_t data_va = vm_arg(ctx, 1);
    int32_t  cub     = (int32_t)vm_arg(ctx, 2);
    char host[1280];
    if (!name_va || cub < 0 || (cub > 0 && !data_va) ||
        !steam_cloud_resolve(vm_cstr(name_va), host, sizeof(host), true)) {
        vm_ret_thiscall(ctx, 0u, 3u);
        return;
    }
    FILE *fp = fopen(host, "wb");
    if (!fp) {
        vm_ret_thiscall(ctx, 0u, 3u);
        return;
    }
    bool ok = true;
    if (cub > 0) {
        ok = (fwrite(vm_ptr(data_va), 1, (size_t)cub, fp) == (size_t)cub);
    }
    fclose(fp);
    vm_ret_thiscall(ctx, ok ? 1u : 0u, 3u);
}

static void steam_rs_FileRead(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    uint32_t data_va = vm_arg(ctx, 1);
    int32_t  cub     = (int32_t)vm_arg(ctx, 2);
    char host[1280];
    if (!name_va || !data_va || cub <= 0 ||
        !steam_cloud_resolve(vm_cstr(name_va), host, sizeof(host), false)) {
        vm_ret_thiscall(ctx, 0u, 3u);
        return;
    }
    FILE *fp = fopen(host, "rb");
    if (!fp) {
        vm_ret_thiscall(ctx, 0u, 3u);
        return;
    }
    size_t got = fread(vm_ptr(data_va), 1, (size_t)cub, fp);
    fclose(fp);
    vm_ret_thiscall(ctx, (uint32_t)got, 3u);
}

static void steam_rs_FileDelete(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    char host[1280];
    if (name_va && steam_cloud_resolve(vm_cstr(name_va), host, sizeof(host), false)) {
        unlink(host);
    }
    vm_ret_thiscall(ctx, 1u, 1u);
}

static void steam_rs_FileExists(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    char host[1280];
    struct stat st;
    uint32_t exists = 0u;
    if (name_va && steam_cloud_resolve(vm_cstr(name_va), host, sizeof(host), false)) {
        if (stat(host, &st) == 0 && S_ISREG(st.st_mode)) {
            exists = 1u;
        }
    }
    vm_ret_thiscall(ctx, exists, 1u);
}

static void steam_rs_GetFileSize(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    char host[1280];
    struct stat st;
    uint32_t sz = 0u;
    if (name_va && steam_cloud_resolve(vm_cstr(name_va), host, sizeof(host), false)) {
        if (stat(host, &st) == 0 && S_ISREG(st.st_mode)) {
            sz = (uint32_t)st.st_size;
        }
    }
    vm_ret_thiscall(ctx, sz, 1u);
}

static void steam_rs_GetFileTimestamp(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    char host[1280];
    struct stat st;
    uint64_t ts = 0ULL;
    if (name_va && steam_cloud_resolve(vm_cstr(name_va), host, sizeof(host), false)) {
        if (stat(host, &st) == 0) {
            ts = (uint64_t)st.st_mtime;
        }
    }
    vm_ret_thiscall64(ctx, ts, 1u);
}

static void steam_rs_GetSyncPlatforms(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, 0xFFFFFFFFu, 1u);
}

static void steam_rs_GetFileCount(X86Ctx *ctx) {
    char root[1024];
    if (!steam_cloud_root(root, sizeof(root))) {
        vm_ret_thiscall(ctx, 0u, 0u);
        return;
    }
    SteamCloudWalk w;
    memset(&w, 0, sizeof(w));
    w.target_idx = -1;
    steam_cloud_walk_dir(root, "", &w);
    vm_ret_thiscall(ctx, (uint32_t)w.count, 0u);
}

static void steam_rs_GetFileNameAndSize(X86Ctx *ctx) {
    int32_t  idx    = (int32_t)vm_arg(ctx, 0);
    uint32_t psz_va = vm_arg(ctx, 1);
    char root[1024];
    if (idx < 0 || !steam_cloud_root(root, sizeof(root))) {
        if (psz_va) vm_w32(psz_va, 0u);
        vm_ret_thiscall(ctx, g_steam_str_empty, 2u);
        return;
    }
    SteamCloudWalk w;
    memset(&w, 0, sizeof(w));
    w.target_idx = idx;
    steam_cloud_walk_dir(root, "", &w);
    if (!w.found) {
        if (psz_va) vm_w32(psz_va, 0u);
        vm_ret_thiscall(ctx, g_steam_str_empty, 2u);
        return;
    }
    if (psz_va) vm_w32(psz_va, (uint32_t)w.found_size);
    pthread_mutex_lock(&g_steam_lock);
    if (g_steam_enum_buf) {
        snprintf((char *)vm_ptr(g_steam_enum_buf), 512, "%s", w.found_rel);
    }
    uint32_t ret_va = g_steam_enum_buf ? g_steam_enum_buf : g_steam_str_empty;
    pthread_mutex_unlock(&g_steam_lock);
    vm_ret_thiscall(ctx, ret_va, 2u);
}

static void steam_rs_GetQuota(X86Ctx *ctx) {
    uint32_t total_va = vm_arg(ctx, 0);
    uint32_t avail_va = vm_arg(ctx, 1);
    if (total_va) vm_w32(total_va, 100u * 1024u * 1024u);
    if (avail_va) vm_w32(avail_va, 90u * 1024u * 1024u);
    vm_ret_thiscall(ctx, 1u, 2u);
}

/* --- ISteamUserStats --- */
static void steam_stats_GetStatInt(X86Ctx *ctx) {
    uint32_t pdata = vm_arg(ctx, 1);
    if (pdata) vm_w32(pdata, 0u);
    vm_ret_thiscall(ctx, 1u, 2u);
}
static void steam_stats_GetStatFloat(X86Ctx *ctx) {
    uint32_t pdata = vm_arg(ctx, 1);
    if (pdata) vm_wf32(pdata, 0.0f);
    vm_ret_thiscall(ctx, 1u, 2u);
}
static void steam_stats_UpdateAvgRateStat(X86Ctx *ctx) {
    /* pchName (4) + flCountThisSession (4) + dSessionLength (8) = 4 slots */
    vm_ret_thiscall(ctx, 1u, 4u);
}
static void steam_stats_GetAchievement(X86Ctx *ctx) {
    uint32_t pb = vm_arg(ctx, 1);
    if (pb) vm_w8(pb, 0u);
    vm_ret_thiscall(ctx, 1u, 2u);
}
static void steam_stats_GetAchievementAndUnlockTime(X86Ctx *ctx) {
    uint32_t pb   = vm_arg(ctx, 1);
    uint32_t ptim = vm_arg(ctx, 2);
    if (pb)   vm_w8(pb, 0u);
    if (ptim) vm_w32(ptim, 0u);
    vm_ret_thiscall(ctx, 1u, 3u);
}

/* --- ISteamUtils --- */
static void steam_utils_GetUptime(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, stub_monotonic_sec(), 0u);
}
static void steam_utils_GetConnectedUniverse(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, 1u, 0u); /* k_EUniversePublic */
}
static void steam_utils_GetServerRealTime(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, (uint32_t)time(NULL), 0u);
}
static void steam_utils_GetIPCountry(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, g_steam_str_us, 0u);
}
static void steam_utils_GetCurrentBatteryPower(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, 255u, 0u); /* AC power */
}
static void steam_utils_GetAppID(X86Ctx *ctx) {
    vm_ret_thiscall(ctx, STEAM_APP_ID, 0u);
}
static void steam_utils_IsAPICallCompleted(X86Ctx *ctx) {
    uint32_t pfailed = vm_arg(ctx, 2);
    if (pfailed) vm_w8(pfailed, 0u);
    vm_ret_thiscall(ctx, 0u, 3u);
}
static void steam_utils_GetAPICallResult(X86Ctx *ctx) {
    uint32_t pfailed = vm_arg(ctx, 5);
    if (pfailed) vm_w8(pfailed, 0u);
    vm_ret_thiscall(ctx, 0u, 6u);
}

static uint32_t steam_alloc_cstr(const char *s) {
    size_t len = strlen(s) + 1u;
    uint32_t va = vm_misc_alloc((uint32_t)len, 4u);
    if (!va) va = vm_heap_alloc((uint32_t)len, true);
    if (va) memcpy(vm_ptr(va), s, len);
    return va;
}

static void steam_ensure_objects(void) {
    pthread_mutex_lock(&g_steam_lock);
    if (g_steam_ready) {
        pthread_mutex_unlock(&g_steam_lock);
        return;
    }

    g_steam_str_english = steam_alloc_cstr("english");
    g_steam_str_us      = steam_alloc_cstr("US");
    g_steam_str_empty   = steam_alloc_cstr("");
    g_steam_enum_buf    = vm_misc_alloc(512u, 4u);
    if (!g_steam_enum_buf) g_steam_enum_buf = vm_heap_alloc(512u, true);

    /* ISteamUser (44 slots) */
    HostThunkFn user_m[44];
    for (int i = 0; i < 44; i++) user_m[i] = tc_ret0_0;
    user_m[0]  = steam_user_GetHSteamUser;
    user_m[1]  = steam_user_BLoggedOn;
    user_m[2]  = steam_user_GetSteamID;
    user_m[3]  = tc_ret0_3; /* InitiateGameConnection */
    user_m[4]  = tc_ret0_2; /* TerminateGameConnection */
    user_m[5]  = tc_ret0_4; /* TrackAppUsageEvent (CGameID + int + const char*) */
    user_m[6]  = tc_ret0_2; /* GetUserDataFolder */
    user_m[7]  = tc_ret0_0; /* StartVoiceRecording */
    user_m[8]  = tc_ret0_0; /* StopVoiceRecording */
    user_m[9]  = tc_ret0_3; /* GetAvailableVoice */
    user_m[10] = tc_ret0_6; /* GetVoice */
    user_m[11] = tc_ret0_6; /* DecompressVoice */
    user_m[12] = tc_ret0_0; /* GetVoiceOptimalSampleRate */
    user_m[13] = tc_ret0_3; /* GetAuthSessionTicket */
    user_m[14] = tc_ret0_4; /* BeginAuthSession */
    user_m[15] = tc_ret0_2; /* EndAuthSession */
    user_m[16] = tc_ret0_1; /* CancelAuthTicket */
    user_m[17] = tc_ret0_3; /* UserHasLicenseForApp */
    user_m[18] = tc_ret0_0; /* BIsBehindNAT */
    user_m[19] = tc_ret0_4; /* AdvertiseGame */
    user_m[20] = tc_ret64_0_2; /* RequestEncryptedAppTicket */
    user_m[21] = tc_ret0_3; /* GetEncryptedAppTicket */
    user_m[22] = tc_ret0_2; /* GetGameBadgeLevel */
    user_m[23] = tc_ret0_0; /* GetPlayerSteamLevel */
    uint32_t user_vtbl = com_alloc_vtable(44, user_m, "ISteamUser");
    g_steam_user_obj = com_alloc_object(user_vtbl, 0u);

    /* ISteamApps (44 slots) */
    HostThunkFn apps_m[44];
    for (int i = 0; i < 44; i++) apps_m[i] = tc_ret0_0;
    apps_m[0]  = tc_ret1_0; /* BIsSubscribed */
    apps_m[1]  = tc_ret0_0; /* BIsLowViolence */
    apps_m[2]  = tc_ret0_0; /* BIsCybercafe */
    apps_m[3]  = tc_ret0_0; /* BIsVACBanned */
    apps_m[4]  = steam_apps_GetCurrentGameLanguage;
    apps_m[5]  = steam_apps_GetAvailableGameLanguages;
    apps_m[6]  = tc_ret1_1; /* BIsSubscribedApp */
    apps_m[7]  = tc_ret1_1; /* BIsDlcInstalled -> ALL DLCs installed */
    apps_m[8]  = steam_apps_GetEarliestPurchaseUnixTime;
    apps_m[9]  = tc_ret0_0; /* BIsSubscribedFromFreeWeekend */
    apps_m[10] = tc_ret0_0; /* GetDLCCount */
    apps_m[11] = tc_ret0_5; /* BGetDLCDataByIndex */
    apps_m[12] = tc_ret0_1; /* InstallDLC */
    apps_m[13] = tc_ret0_1; /* UninstallDLC */
    apps_m[14] = tc_ret0_1; /* RequestAppProofOfPurchaseKey */
    apps_m[15] = tc_ret0_2; /* GetCurrentBetaName */
    apps_m[16] = tc_ret0_1; /* MarkContentCorrupt */
    apps_m[17] = tc_ret0_3; /* GetInstalledDepots */
    apps_m[18] = steam_apps_GetAppInstallDir;
    apps_m[19] = tc_ret1_1; /* BIsAppInstalled */
    apps_m[20] = steam_user_GetSteamID; /* GetAppOwner (sret CSteamID) */
    apps_m[21] = tc_ret0_1; /* GetLaunchQueryParam */
    apps_m[22] = tc_ret0_3; /* GetDlcDownloadProgress */
    apps_m[23] = tc_ret0_0; /* GetAppBuildId */
    uint32_t apps_vtbl = com_alloc_vtable(44, apps_m, "ISteamApps");
    g_steam_apps_obj = com_alloc_object(apps_vtbl, 0u);

    /* ISteamRemoteStorage (STEAMREMOTESTORAGE_INTERFACE_VERSION010 / 012, 48 slots) */
    HostThunkFn rs_m[48];
    for (int i = 0; i < 48; i++) rs_m[i] = tc_ret0_0;
    rs_m[0]  = steam_rs_FileWrite;              /* 0x00 FileWrite(name, data, cub) */
    rs_m[1]  = steam_rs_FileRead;               /* 0x04 FileRead(name, data, cub) */
    rs_m[2]  = tc_ret1_1;                       /* 0x08 FileForget(name) */
    rs_m[3]  = steam_rs_FileDelete;             /* 0x0C FileDelete(name) */
    rs_m[4]  = tc_ret64_0_1;                    /* 0x10 FileShare(name) */
    rs_m[5]  = tc_ret1_2;                       /* 0x14 SetSyncPlatforms(name, plat) */
    rs_m[6]  = steam_rs_FileExists;             /* 0x18 FileExists(name) */
    rs_m[7]  = steam_rs_FileExists;             /* 0x1C FilePersisted(name) */
    rs_m[8]  = steam_rs_GetFileSize;            /* 0x20 GetFileSize(name) */
    rs_m[9]  = steam_rs_GetFileTimestamp;       /* 0x24 GetFileTimestamp(name) */
    rs_m[10] = steam_rs_GetSyncPlatforms;       /* 0x28 GetSyncPlatforms(name) */
    rs_m[11] = steam_rs_GetFileCount;           /* 0x2C GetFileCount() */
    rs_m[12] = steam_rs_GetFileNameAndSize;     /* 0x30 GetFileNameAndSize(idx, pnSize) */
    rs_m[13] = steam_rs_GetQuota;               /* 0x34 GetQuota(pnTotal, pnAvail) */
    rs_m[14] = tc_ret1_0;                       /* 0x38 IsCloudEnabledForAccount() */
    rs_m[15] = tc_ret1_0;                       /* 0x3C IsCloudEnabledForApp() */
    rs_m[16] = tc_ret0_1;                       /* 0x40 SetCloudEnabledForApp(bEnabled) */
    rs_m[17] = tc_ret64_0_3;                    /* 0x44 UGCDownload(u64, u32) */
    rs_m[18] = tc_ret0_4;                       /* 0x48 GetUGCDownloadProgress */
    rs_m[19] = tc_ret0_6;                       /* 0x4C GetUGCDetails */
    rs_m[20] = tc_ret0_6;                       /* 0x50 UGCRead */
    rs_m[21] = tc_ret0_0;                       /* 0x54 GetCachedUGCCount */
    rs_m[22] = tc_ret64_0_1;                    /* 0x58 GetCachedUGCHandle */
    uint32_t rs_vtbl = com_alloc_vtable(48, rs_m, "ISteamRemoteStorage");
    g_steam_rs_obj = com_alloc_object(rs_vtbl, 0u);

    /* ISteamUserStats (44 slots) */
    HostThunkFn stats_m[44];
    for (int i = 0; i < 44; i++) stats_m[i] = tc_ret0_0;
    stats_m[0]  = tc_ret1_0; /* RequestCurrentStats */
    stats_m[1]  = steam_stats_GetStatInt;
    stats_m[2]  = steam_stats_GetStatFloat;
    stats_m[3]  = tc_ret1_2; /* SetStat(int) */
    stats_m[4]  = tc_ret1_2; /* SetStat(float) */
    stats_m[5]  = steam_stats_UpdateAvgRateStat;
    stats_m[6]  = steam_stats_GetAchievement;
    stats_m[7]  = tc_ret1_1; /* SetAchievement */
    stats_m[8]  = tc_ret1_1; /* ClearAchievement */
    stats_m[9]  = steam_stats_GetAchievementAndUnlockTime;
    stats_m[10] = tc_ret1_0; /* StoreStats */
    stats_m[11] = tc_ret0_1; /* GetAchievementIcon */
    stats_m[12] = tc_ret0_2; /* GetAchievementDisplayAttribute */
    stats_m[13] = tc_ret1_3; /* IndicateAchievementProgress */
    stats_m[14] = tc_ret0_0; /* GetNumAchievements */
    stats_m[15] = tc_ret0_1; /* GetAchievementName */
    stats_m[16] = tc_ret64_0_2; /* RequestUserStats */
    stats_m[17] = tc_ret0_4; /* GetUserStat(int) */
    stats_m[18] = tc_ret0_4; /* GetUserStat(float) */
    stats_m[19] = tc_ret0_4; /* GetUserAchievement */
    stats_m[20] = tc_ret0_5; /* GetUserAchievementAndUnlockTime */
    stats_m[21] = tc_ret1_1; /* ResetAllStats */
    stats_m[22] = tc_ret64_0_3; /* FindOrCreateLeaderboard */
    stats_m[23] = tc_ret64_0_1; /* FindLeaderboard */
    uint32_t stats_vtbl = com_alloc_vtable(44, stats_m, "ISteamUserStats");
    g_steam_stats_obj = com_alloc_object(stats_vtbl, 0u);

    /* ISteamUtils (44 slots) */
    HostThunkFn utils_m[44];
    for (int i = 0; i < 44; i++) utils_m[i] = tc_ret0_0;
    utils_m[0]  = steam_utils_GetUptime;
    utils_m[1]  = steam_utils_GetUptime;
    utils_m[2]  = steam_utils_GetConnectedUniverse;
    utils_m[3]  = steam_utils_GetServerRealTime;
    utils_m[4]  = steam_utils_GetIPCountry;
    utils_m[5]  = tc_ret0_3; /* GetImageSize */
    utils_m[6]  = tc_ret0_3; /* GetImageRGBA */
    utils_m[7]  = tc_ret0_2; /* GetCSERIPPort */
    utils_m[8]  = steam_utils_GetCurrentBatteryPower;
    utils_m[9]  = steam_utils_GetAppID;
    utils_m[10] = tc_ret0_1; /* SetOverlayNotificationPosition */
    utils_m[11] = steam_utils_IsAPICallCompleted;
    utils_m[12] = tc_ret0_2; /* GetAPICallFailureReason */
    utils_m[13] = steam_utils_GetAPICallResult;
    utils_m[14] = tc_ret0_0; /* RunFrame */
    utils_m[15] = tc_ret0_0; /* GetIPCCallCount */
    utils_m[16] = tc_ret0_1; /* SetWarningMessageHook */
    utils_m[17] = tc_ret0_0; /* IsOverlayEnabled */
    utils_m[18] = tc_ret0_0; /* BOverlayNeedsPresent */
    utils_m[19] = tc_ret64_0_1; /* CheckFileSignature */
    utils_m[20] = tc_ret0_5; /* ShowGamepadTextInput */
    utils_m[21] = tc_ret0_0; /* GetEnteredGamepadTextLength */
    utils_m[22] = tc_ret0_2; /* GetEnteredGamepadTextInput */
    utils_m[23] = steam_apps_GetCurrentGameLanguage; /* GetSteamUILanguage */
    utils_m[24] = tc_ret0_0; /* IsSteamRunningInVR */
    uint32_t utils_vtbl = com_alloc_vtable(44, utils_m, "ISteamUtils");
    g_steam_utils_obj = com_alloc_object(utils_vtbl, 0u);

    g_steam_ready = true;
    pthread_mutex_unlock(&g_steam_lock);
}

/* steam_api.dll __cdecl exports */
static void w32_SteamAPI_Init(X86Ctx *ctx) {
    steam_ensure_objects();
    vm_ret_cdecl(ctx, 1u);
}
static void w32_SteamAPI_Shutdown(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}
static void w32_SteamAPI_RestartAppIfNecessary(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}
static void w32_SteamAPI_RunCallbacks(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}
static void w32_SteamAPI_RegisterCallback(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}
static void w32_SteamAPI_UnregisterCallback(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}
static void w32_SteamUser(X86Ctx *ctx) {
    steam_ensure_objects();
    vm_ret_cdecl(ctx, g_steam_user_obj);
}
static void w32_SteamApps(X86Ctx *ctx) {
    steam_ensure_objects();
    vm_ret_cdecl(ctx, g_steam_apps_obj);
}
static void w32_SteamRemoteStorage(X86Ctx *ctx) {
    steam_ensure_objects();
    vm_ret_cdecl(ctx, g_steam_rs_obj);
}
static void w32_SteamUserStats(X86Ctx *ctx) {
    steam_ensure_objects();
    vm_ret_cdecl(ctx, g_steam_stats_obj);
}
static void w32_SteamUtils(X86Ctx *ctx) {
    steam_ensure_objects();
    vm_ret_cdecl(ctx, g_steam_utils_obj);
}

/* =========================================================================
 * 3. advapi32.dll (7 symbols, __stdcall)
 * ========================================================================= */

#define REG_CREATED_NEW_KEY     1u
#define REG_OPENED_EXISTING_KEY 2u

typedef struct MemRegVal {
    char             *name;
    uint32_t          type;
    uint8_t          *data;
    uint32_t          size;
    struct MemRegVal *next;
} MemRegVal;

typedef struct MemRegKey {
    char             *path;
    MemRegVal        *vals;
    struct MemRegKey *next;
} MemRegKey;

typedef struct OpenRegHandle {
    char path[512];
} OpenRegHandle;

static pthread_mutex_t g_adv_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static MemRegKey      *g_adv_reg_keys = NULL;

static void reg_handle_close_cb(void *obj) {
    free(obj);
}

static bool reg_resolve_parent(uint32_t hkey, char *out, size_t cap) {
    switch (hkey) {
        case 0x80000000u: snprintf(out, cap, "HKCR"); return true;
        case 0x80000001u: snprintf(out, cap, "HKCU"); return true;
        case 0x80000002u: snprintf(out, cap, "HKLM"); return true;
        case 0x80000003u: snprintf(out, cap, "HKU");  return true;
        case 0x80000005u: snprintf(out, cap, "HKCC"); return true;
        default: break;
    }
    OpenRegHandle *oh = (OpenRegHandle *)w32_handle_get(hkey, W32_HT_KEY);
    if (!oh) return false;
    snprintf(out, cap, "%s", oh->path);
    return true;
}

static void reg_join_path(const char *parent, const char *subkey, char *out, size_t cap) {
    if (!subkey) subkey = "";
    while (*subkey == '\\' || *subkey == '/') subkey++;
    if (!subkey[0]) {
        snprintf(out, cap, "%s", parent);
    } else {
        snprintf(out, cap, "%s\\%s", parent, subkey);
    }
    /* Normalize '/' to '\' and strip trailing '\' */
    size_t n = strlen(out);
    for (size_t i = 0; i < n; i++) {
        if (out[i] == '/') out[i] = '\\';
    }
    while (n > 0 && out[n - 1] == '\\') {
        out[--n] = '\0';
    }
}

static MemRegKey *reg_find_key_locked(const char *path) {
    for (MemRegKey *k = g_adv_reg_keys; k; k = k->next) {
        if (ci_strcmp(k->path, path) == 0) return k;
    }
    return NULL;
}

static MemRegKey *reg_get_or_create_key_locked(const char *path, bool *created) {
    MemRegKey *k = reg_find_key_locked(path);
    if (k) {
        if (created) *created = false;
        return k;
    }
    k = (MemRegKey *)calloc(1, sizeof(MemRegKey));
    if (!k) return NULL;
    k->path = strdup(path);
    k->next = g_adv_reg_keys;
    g_adv_reg_keys = k;
    if (created) *created = true;
    return k;
}

static uint32_t reg_alloc_open_handle(const char *path) {
    OpenRegHandle *oh = (OpenRegHandle *)calloc(1, sizeof(OpenRegHandle));
    if (!oh) return 0u;
    snprintf(oh->path, sizeof(oh->path), "%s", path);
    uint32_t h = w32_handle_alloc(W32_HT_KEY, oh, reg_handle_close_cb);
    if (!h) free(oh);
    return h;
}

static void w32_GetUserNameA(X86Ctx *ctx) {
    uint32_t buf_va  = vm_arg(ctx, 0);
    uint32_t pcb_va  = vm_arg(ctx, 1);
    const char *user = "Player";
    const uint32_t needed = 7u; /* "Player" + NUL */
    if (!pcb_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2u);
        return;
    }
    uint32_t cap = vm_r32(pcb_va);
    vm_w32(pcb_va, needed);
    if (!buf_va || cap < needed) {
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, 0u, 2u);
        return;
    }
    memcpy(vm_ptr(buf_va), user, needed);
    vm_ret_stdcall(ctx, 1u, 2u);
}

static uint32_t reg_open_common(uint32_t hkey, uint32_t subkey_va, uint32_t phk_va) {
    if (!phk_va) return W32_ERROR_INVALID_PARAMETER;
    char parent[512];
    if (!reg_resolve_parent(hkey, parent, sizeof(parent))) {
        vm_w32(phk_va, 0u);
        return W32_ERROR_INVALID_HANDLE;
    }
    const char *sub = subkey_va ? vm_cstr(subkey_va) : "";
    char full[512];
    reg_join_path(parent, sub, full, sizeof(full));

    pthread_mutex_lock(&g_adv_reg_lock);
    bool is_root = (!sub || !sub[0]);
    MemRegKey *k = is_root ? reg_get_or_create_key_locked(full, NULL) : reg_find_key_locked(full);
    pthread_mutex_unlock(&g_adv_reg_lock);

    if (!k) {
        vm_w32(phk_va, 0u);
        return W32_ERROR_FILE_NOT_FOUND;
    }
    uint32_t nh = reg_alloc_open_handle(full);
    if (!nh) {
        vm_w32(phk_va, 0u);
        return W32_ERROR_OUTOFMEMORY;
    }
    vm_w32(phk_va, nh);
    return W32_ERROR_SUCCESS;
}

static void w32_RegOpenKeyA(X86Ctx *ctx) {
    uint32_t err = reg_open_common(vm_arg(ctx, 0), vm_arg(ctx, 1), vm_arg(ctx, 2));
    vm_ret_stdcall(ctx, err, 3u);
}

static void w32_RegOpenKeyExA(X86Ctx *ctx) {
    uint32_t err = reg_open_common(vm_arg(ctx, 0), vm_arg(ctx, 1), vm_arg(ctx, 4));
    vm_ret_stdcall(ctx, err, 5u);
}

static void w32_RegCreateKeyExA(X86Ctx *ctx) {
    uint32_t hkey       = vm_arg(ctx, 0);
    uint32_t subkey_va  = vm_arg(ctx, 1);
    uint32_t phk_va     = vm_arg(ctx, 7);
    uint32_t disp_va    = vm_arg(ctx, 8);

    if (!phk_va) {
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_PARAMETER, 9u);
        return;
    }
    char parent[512];
    if (!reg_resolve_parent(hkey, parent, sizeof(parent))) {
        vm_w32(phk_va, 0u);
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_HANDLE, 9u);
        return;
    }
    char full[512];
    reg_join_path(parent, subkey_va ? vm_cstr(subkey_va) : "", full, sizeof(full));

    bool created = false;
    pthread_mutex_lock(&g_adv_reg_lock);
    MemRegKey *k = reg_get_or_create_key_locked(full, &created);
    pthread_mutex_unlock(&g_adv_reg_lock);

    if (!k) {
        vm_w32(phk_va, 0u);
        vm_ret_stdcall(ctx, W32_ERROR_OUTOFMEMORY, 9u);
        return;
    }
    uint32_t nh = reg_alloc_open_handle(full);
    if (!nh) {
        vm_w32(phk_va, 0u);
        vm_ret_stdcall(ctx, W32_ERROR_OUTOFMEMORY, 9u);
        return;
    }
    vm_w32(phk_va, nh);
    if (disp_va) vm_w32(disp_va, created ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY);
    vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 9u);
}

static void w32_RegQueryValueExA(X86Ctx *ctx) {
    uint32_t hkey     = vm_arg(ctx, 0);
    uint32_t name_va  = vm_arg(ctx, 1);
    uint32_t ptype_va = vm_arg(ctx, 3);
    uint32_t pdata_va = vm_arg(ctx, 4);
    uint32_t pcb_va   = vm_arg(ctx, 5);

    char path[512];
    if (!reg_resolve_parent(hkey, path, sizeof(path))) {
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_HANDLE, 6u);
        return;
    }
    const char *vname = name_va ? vm_cstr(name_va) : "";

    pthread_mutex_lock(&g_adv_reg_lock);
    MemRegKey *k = reg_find_key_locked(path);
    MemRegVal *v = NULL;
    if (k) {
        for (MemRegVal *it = k->vals; it; it = it->next) {
            if (ci_strcmp(it->name, vname) == 0) {
                v = it;
                break;
            }
        }
    }
    if (!v) {
        pthread_mutex_unlock(&g_adv_reg_lock);
        vm_ret_stdcall(ctx, W32_ERROR_FILE_NOT_FOUND, 6u);
        return;
    }
    if (ptype_va) vm_w32(ptype_va, v->type);
    if (!pdata_va) {
        if (pcb_va) vm_w32(pcb_va, v->size);
        pthread_mutex_unlock(&g_adv_reg_lock);
        vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 6u);
        return;
    }
    if (!pcb_va) {
        pthread_mutex_unlock(&g_adv_reg_lock);
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_PARAMETER, 6u);
        return;
    }
    uint32_t cap = vm_r32(pcb_va);
    vm_w32(pcb_va, v->size);
    if (cap < v->size) {
        pthread_mutex_unlock(&g_adv_reg_lock);
        vm_ret_stdcall(ctx, W32_ERROR_MORE_DATA, 6u);
        return;
    }
    if (v->size > 0 && v->data) {
        memcpy(vm_ptr(pdata_va), v->data, v->size);
    }
    pthread_mutex_unlock(&g_adv_reg_lock);
    vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 6u);
}

static void w32_RegSetValueExA(X86Ctx *ctx) {
    uint32_t hkey     = vm_arg(ctx, 0);
    uint32_t name_va  = vm_arg(ctx, 1);
    uint32_t dwtype   = vm_arg(ctx, 3);
    uint32_t pdata_va = vm_arg(ctx, 4);
    uint32_t cbdata   = vm_arg(ctx, 5);

    char path[512];
    if (!reg_resolve_parent(hkey, path, sizeof(path))) {
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_HANDLE, 6u);
        return;
    }
    const char *vname = name_va ? vm_cstr(name_va) : "";

    pthread_mutex_lock(&g_adv_reg_lock);
    MemRegKey *k = reg_get_or_create_key_locked(path, NULL);
    if (!k) {
        pthread_mutex_unlock(&g_adv_reg_lock);
        vm_ret_stdcall(ctx, W32_ERROR_OUTOFMEMORY, 6u);
        return;
    }
    MemRegVal *v = NULL;
    for (MemRegVal *it = k->vals; it; it = it->next) {
        if (ci_strcmp(it->name, vname) == 0) {
            v = it;
            break;
        }
    }
    if (!v) {
        v = (MemRegVal *)calloc(1, sizeof(MemRegVal));
        if (!v) {
            pthread_mutex_unlock(&g_adv_reg_lock);
            vm_ret_stdcall(ctx, W32_ERROR_OUTOFMEMORY, 6u);
            return;
        }
        v->name = strdup(vname);
        v->next = k->vals;
        k->vals = v;
    }
    free(v->data);
    v->data = NULL;
    v->size = 0;
    v->type = dwtype;
    if (cbdata > 0 && pdata_va) {
        v->data = (uint8_t *)malloc(cbdata);
        if (v->data) {
            memcpy(v->data, vm_ptr(pdata_va), cbdata);
            v->size = cbdata;
        }
    }
    pthread_mutex_unlock(&g_adv_reg_lock);
    vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 6u);
}

static void w32_RegCloseKey(X86Ctx *ctx) {
    uint32_t hkey = vm_arg(ctx, 0);
    if (hkey >= 0x80000000u && hkey <= 0x80000007u) {
        vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 1u);
        return;
    }
    w32_handle_close(hkey);
    vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 1u);
}

/* =========================================================================
 * 4. shell32.dll (2 symbols, __stdcall)
 * ========================================================================= */

static void w32_SHGetFolderPathA(X86Ctx *ctx) {
    uint32_t path_va = vm_arg(ctx, 4);
    if (!path_va) {
        vm_ret_stdcall(ctx, W32_E_INVALIDARG, 5u);
        return;
    }
    if (g_vm_save_dir[0] != '\0') {
        w32_mkdir_p(g_vm_save_dir);
        char docs[1280];
        snprintf(docs, sizeof(docs), "%s/Documents", g_vm_save_dir);
        w32_mkdir_p(docs);
    }
    const char *win_docs = "C:\\Users\\Player\\Documents";
    memcpy(vm_ptr(path_va), win_docs, strlen(win_docs) + 1u);
    vm_ret_stdcall(ctx, W32_S_OK, 5u);
}

static void w32_SHCreateDirectoryExA(X86Ctx *ctx) {
    uint32_t path_va = vm_arg(ctx, 1);
    if (path_va) {
        const char *wpath = vm_cstr(path_va);
        char host[1280];
        if (w32_map_path(wpath, host, sizeof(host), true)) {
            w32_mkdir_p(host);
        }
    }
    vm_ret_stdcall(ctx, W32_ERROR_SUCCESS, 3u);
}

/* =========================================================================
 * 5. gdi32.dll (29 symbols, __stdcall)
 * ========================================================================= */

#define GDI_HANDLE_BASE   0x47000000u
#define GDI_MAX_OBJECTS   1024

#define GDI_OBJ_NONE      0
#define GDI_OBJ_DC        1
#define GDI_OBJ_BITMAP    2
#define GDI_OBJ_FONT      3

/* Win32 GetCurrentObject type constants */
#define W32_OBJ_PEN       1u
#define W32_OBJ_BRUSH     2u
#define W32_OBJ_FONT      6u
#define W32_OBJ_BITMAP    7u

/* Win32 GetGlyphOutline format constants */
#define W32_GGO_METRICS       0u
#define W32_GGO_BITMAP        1u
#define W32_GGO_NATIVE        2u
#define W32_GGO_GRAY2_BITMAP  4u
#define W32_GGO_GRAY4_BITMAP  5u
#define W32_GGO_GRAY8_BITMAP  6u

typedef struct GdiObject {
    int      kind;
    bool     in_use;

    /* DC state */
    uint32_t sel_bitmap;
    uint32_t sel_font;
    uint32_t bk_color;
    uint32_t text_color;
    int32_t  bk_mode;
    int32_t  map_mode;
    uint32_t text_align;
    int32_t  cur_x;
    int32_t  cur_y;

    /* Bitmap / DIBSection state */
    int32_t  bm_width;
    int32_t  bm_height;
    int32_t  bm_raw_height;
    uint16_t bm_bpp;
    int32_t  bm_stride;
    uint32_t bm_bits_va;
    uint8_t  bm_bmih[40];

    /* Font state */
    int32_t  lf_height;
    int32_t  lf_width;
    int32_t  lf_escapement;
    int32_t  lf_orientation;
    int32_t  lf_weight;
    uint8_t  lf_italic;
    uint8_t  lf_underline;
    uint8_t  lf_strikeout;
    uint8_t  lf_charset;
    uint8_t  lf_out_prec;
    uint8_t  lf_clip_prec;
    uint8_t  lf_quality;
    uint8_t  lf_pitch_family;
    char     lf_face_a[32];
    uint16_t lf_face_w[32];
} GdiObject;

static pthread_mutex_t g_gdi_lock = PTHREAD_MUTEX_INITIALIZER;
static GdiObject       g_gdi_objs[GDI_MAX_OBJECTS];

static uint32_t gdi_alloc_locked(int kind, GdiObject **out_obj) {
    for (int i = 1; i < GDI_MAX_OBJECTS; i++) {
        if (!g_gdi_objs[i].in_use) {
            memset(&g_gdi_objs[i], 0, sizeof(g_gdi_objs[i]));
            g_gdi_objs[i].in_use = true;
            g_gdi_objs[i].kind   = kind;
            if (out_obj) *out_obj = &g_gdi_objs[i];
            return GDI_HANDLE_BASE + (uint32_t)i;
        }
    }
    if (out_obj) *out_obj = NULL;
    return 0u;
}

static GdiObject *gdi_get_locked(uint32_t h, int expected_kind) {
    if (h < GDI_HANDLE_BASE) return NULL;
    uint32_t idx = h - GDI_HANDLE_BASE;
    if (idx == 0 || idx >= GDI_MAX_OBJECTS) return NULL;
    GdiObject *o = &g_gdi_objs[idx];
    if (!o->in_use) return NULL;
    if (expected_kind != GDI_OBJ_NONE && o->kind != expected_kind) return NULL;
    return o;
}

static int32_t gdi_dc_font_height_locked(uint32_t hdc) {
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc && dc->sel_font) {
        GdiObject *f = gdi_get_locked(dc->sel_font, GDI_OBJ_FONT);
        if (f && f->lf_height != 0) {
            int32_t h = f->lf_height < 0 ? -f->lf_height : f->lf_height;
            return h > 0 ? h : 16;
        }
    }
    return 16;
}

static uint32_t gdi_create_dc_common(void) {
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = NULL;
    uint32_t h = gdi_alloc_locked(GDI_OBJ_DC, &dc);
    if (dc) {
        dc->bk_color   = 0x00FFFFFFu;
        dc->text_color = 0x00000000u;
        dc->bk_mode    = 2; /* OPAQUE */
        dc->map_mode   = 1; /* MM_TEXT */
        dc->text_align = 0u;
    }
    pthread_mutex_unlock(&g_gdi_lock);
    return h;
}

static void w32_CreateCompatibleDC(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, gdi_create_dc_common(), 1u);
}

static void w32_CreateDCA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, gdi_create_dc_common(), 4u);
}

static void w32_DeleteDC(X86Ctx *ctx) {
    uint32_t hdc = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) dc->in_use = false;
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, 1u, 1u);
}

static void w32_DeleteObject(X86Ctx *ctx) {
    uint32_t hobj = vm_arg(ctx, 0);
    uint32_t bits_to_free = 0u;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *o = gdi_get_locked(hobj, GDI_OBJ_NONE);
    if (o) {
        if (o->kind == GDI_OBJ_BITMAP && o->bm_bits_va) {
            bits_to_free = o->bm_bits_va;
            o->bm_bits_va = 0u;
        }
        o->in_use = false;
    }
    pthread_mutex_unlock(&g_gdi_lock);
    if (bits_to_free) vm_heap_free(bits_to_free);
    vm_ret_stdcall(ctx, 1u, 1u);
}

static void w32_SelectObject(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    uint32_t hobj = vm_arg(ctx, 1);
    uint32_t prev = 0u;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    GdiObject *o  = gdi_get_locked(hobj, GDI_OBJ_NONE);
    if (dc && o) {
        if (o->kind == GDI_OBJ_BITMAP) {
            prev = dc->sel_bitmap;
            dc->sel_bitmap = hobj;
        } else if (o->kind == GDI_OBJ_FONT) {
            prev = dc->sel_font;
            dc->sel_font = hobj;
        }
    }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, prev, 2u);
}

static void w32_GetCurrentObject(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    uint32_t type = vm_arg(ctx, 1);
    uint32_t cur  = 0u;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) {
        if (type == W32_OBJ_BITMAP) cur = dc->sel_bitmap;
        else if (type == W32_OBJ_FONT) cur = dc->sel_font;
    }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, cur, 2u);
}

static void w32_CreateDIBSection(X86Ctx *ctx) {
    uint32_t pbmi_va    = vm_arg(ctx, 1);
    uint32_t ppvbits_va = vm_arg(ctx, 3);

    int32_t  raw_w = 1, raw_h = 1;
    uint16_t bpp   = 32;
    uint8_t  hdr[40];
    memset(hdr, 0, sizeof(hdr));

    if (pbmi_va) {
        memcpy(hdr, vm_ptr(pbmi_va), sizeof(hdr));
        memcpy(&raw_w, hdr + 4, 4);
        memcpy(&raw_h, hdr + 8, 4);
        memcpy(&bpp,   hdr + 14, 2);
    }
    int32_t w = raw_w < 0 ? -raw_w : raw_w;
    int32_t h = raw_h < 0 ? -raw_h : raw_h;
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    if (bpp == 0) bpp = 32;

    uint64_t stride64 = (((uint64_t)(uint32_t)w * (uint64_t)bpp + 31ULL) / 32ULL) * 4ULL;
    uint64_t total64  = stride64 * (uint64_t)(uint32_t)h;
    if (total64 == 0 || total64 > (256ULL * 1024ULL * 1024ULL)) {
        if (ppvbits_va) vm_w32(ppvbits_va, 0u);
        vm_ret_stdcall(ctx, 0u, 6u);
        return;
    }

    uint32_t bits_va = vm_heap_alloc((uint32_t)total64, true);
    if (!bits_va) {
        if (ppvbits_va) vm_w32(ppvbits_va, 0u);
        vm_ret_stdcall(ctx, 0u, 6u);
        return;
    }

    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *bm = NULL;
    uint32_t hbm = gdi_alloc_locked(GDI_OBJ_BITMAP, &bm);
    if (bm) {
        bm->bm_width      = w;
        bm->bm_height     = h;
        bm->bm_raw_height = raw_h;
        bm->bm_bpp        = bpp;
        bm->bm_stride     = (int32_t)stride64;
        bm->bm_bits_va    = bits_va;
        memcpy(bm->bm_bmih, hdr, sizeof(hdr));
        uint32_t sz_img = (uint32_t)total64;
        memcpy(bm->bm_bmih + 20, &sz_img, 4);
    }
    pthread_mutex_unlock(&g_gdi_lock);

    if (!hbm) {
        vm_heap_free(bits_va);
        if (ppvbits_va) vm_w32(ppvbits_va, 0u);
        vm_ret_stdcall(ctx, 0u, 6u);
        return;
    }
    if (ppvbits_va) vm_w32(ppvbits_va, bits_va);
    vm_ret_stdcall(ctx, hbm, 6u);
}

static void gdi_fill_font_common(GdiObject *f, uint32_t lplf_va, bool is_wide) {
    f->lf_height = 16;
    f->lf_weight = 400;
    snprintf(f->lf_face_a, sizeof(f->lf_face_a), "Arial");
    w32_utf8_to_utf16("Arial", -1, f->lf_face_w, 32);
    if (!lplf_va) return;

    const uint8_t *p = (const uint8_t *)vm_ptr(lplf_va);
    memcpy(&f->lf_height,      p + 0,  4);
    memcpy(&f->lf_width,       p + 4,  4);
    memcpy(&f->lf_escapement,  p + 8,  4);
    memcpy(&f->lf_orientation, p + 12, 4);
    memcpy(&f->lf_weight,      p + 16, 4);
    f->lf_italic       = p[20];
    f->lf_underline    = p[21];
    f->lf_strikeout    = p[22];
    f->lf_charset      = p[23];
    f->lf_out_prec     = p[24];
    f->lf_clip_prec    = p[25];
    f->lf_quality      = p[26];
    f->lf_pitch_family = p[27];
    if (is_wide) {
        memcpy(f->lf_face_w, p + 28, 64);
        f->lf_face_w[31] = 0;
        w32_utf16_to_utf8(f->lf_face_w, -1, f->lf_face_a, sizeof(f->lf_face_a));
    } else {
        memcpy(f->lf_face_a, p + 28, 32);
        f->lf_face_a[31] = '\0';
        w32_utf8_to_utf16(f->lf_face_a, -1, f->lf_face_w, 32);
    }
    if (f->lf_height == 0) f->lf_height = 16;
    if (f->lf_weight == 0) f->lf_weight = 400;
}

static void w32_CreateFontIndirectA(X86Ctx *ctx) {
    uint32_t lplf = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *f = NULL;
    uint32_t hf = gdi_alloc_locked(GDI_OBJ_FONT, &f);
    if (f) gdi_fill_font_common(f, lplf, false);
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, hf, 1u);
}

static void w32_CreateFontIndirectW(X86Ctx *ctx) {
    uint32_t lplf = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *f = NULL;
    uint32_t hf = gdi_alloc_locked(GDI_OBJ_FONT, &f);
    if (f) gdi_fill_font_common(f, lplf, true);
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, hf, 1u);
}

static uint32_t gdi_get_object_common(uint32_t hobj, int32_t cb, uint32_t pv_va, bool is_wide) {
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *o = gdi_get_locked(hobj, GDI_OBJ_NONE);
    if (!o) {
        pthread_mutex_unlock(&g_gdi_lock);
        return 0u;
    }
    if (o->kind == GDI_OBJ_BITMAP) {
        if (!pv_va) {
            pthread_mutex_unlock(&g_gdi_lock);
            return 24u; /* sizeof(BITMAP) */
        }
        uint8_t ds[84];
        memset(ds, 0, sizeof(ds));
        int32_t  bm_type = 0;
        uint16_t planes  = 1;
        memcpy(ds + 0,  &bm_type,        4);
        memcpy(ds + 4,  &o->bm_width,    4);
        memcpy(ds + 8,  &o->bm_height,   4);
        memcpy(ds + 12, &o->bm_stride,   4);
        memcpy(ds + 16, &planes,         2);
        memcpy(ds + 18, &o->bm_bpp,      2);
        memcpy(ds + 20, &o->bm_bits_va,  4);
        memcpy(ds + 24, o->bm_bmih,      40);
        uint32_t out_sz = (cb >= 84) ? 84u : ((cb >= 24) ? 24u : (cb > 0 ? (uint32_t)cb : 0u));
        if (out_sz > 0) memcpy(vm_ptr(pv_va), ds, out_sz);
        pthread_mutex_unlock(&g_gdi_lock);
        return out_sz;
    }
    if (o->kind == GDI_OBJ_FONT) {
        uint32_t full_sz = is_wide ? 92u : 60u;
        if (!pv_va) {
            pthread_mutex_unlock(&g_gdi_lock);
            return full_sz;
        }
        uint8_t lf[92];
        memset(lf, 0, sizeof(lf));
        memcpy(lf + 0,  &o->lf_height,      4);
        memcpy(lf + 4,  &o->lf_width,       4);
        memcpy(lf + 8,  &o->lf_escapement,  4);
        memcpy(lf + 12, &o->lf_orientation, 4);
        memcpy(lf + 16, &o->lf_weight,      4);
        lf[20] = o->lf_italic;
        lf[21] = o->lf_underline;
        lf[22] = o->lf_strikeout;
        lf[23] = o->lf_charset;
        lf[24] = o->lf_out_prec;
        lf[25] = o->lf_clip_prec;
        lf[26] = o->lf_quality;
        lf[27] = o->lf_pitch_family;
        if (is_wide) {
            memcpy(lf + 28, o->lf_face_w, 64);
        } else {
            memcpy(lf + 28, o->lf_face_a, 32);
        }
        uint32_t out_sz = (cb > 0 && (uint32_t)cb < full_sz) ? (uint32_t)cb : full_sz;
        if (cb <= 0) out_sz = 0u;
        if (out_sz > 0) memcpy(vm_ptr(pv_va), lf, out_sz);
        pthread_mutex_unlock(&g_gdi_lock);
        return out_sz;
    }
    pthread_mutex_unlock(&g_gdi_lock);
    return 0u;
}

static void w32_GetObjectA(X86Ctx *ctx) {
    uint32_t ret = gdi_get_object_common(vm_arg(ctx, 0), (int32_t)vm_arg(ctx, 1), vm_arg(ctx, 2), false);
    vm_ret_stdcall(ctx, ret, 3u);
}

static void w32_GetObjectW(X86Ctx *ctx) {
    uint32_t ret = gdi_get_object_common(vm_arg(ctx, 0), (int32_t)vm_arg(ctx, 1), vm_arg(ctx, 2), true);
    vm_ret_stdcall(ctx, ret, 3u);
}

static void gdi_build_tm_a(uint8_t tm[56], int32_t h) {
    memset(tm, 0, 56);
    if (h <= 0) h = 16;
    int32_t ascent   = (h == 16) ? 13 : ((h * 13 + 8) / 16);
    if (ascent < 1) ascent = 1;
    int32_t descent  = h - ascent;
    if (descent < 1) descent = 1;
    int32_t ave_w    = (h >= 8) ? (h / 2) : 4;
    int32_t max_w    = h;
    int32_t weight   = 400;
    int32_t aspect   = 96;
    memcpy(tm + 0,  &h,       4);
    memcpy(tm + 4,  &ascent,  4);
    memcpy(tm + 8,  &descent, 4);
    memcpy(tm + 20, &ave_w,   4);
    memcpy(tm + 24, &max_w,   4);
    memcpy(tm + 28, &weight,  4);
    memcpy(tm + 36, &aspect,  4);
    memcpy(tm + 40, &aspect,  4);
    tm[44] = 32;  /* tmFirstChar */
    tm[45] = 255; /* tmLastChar */
    tm[46] = '?'; /* tmDefaultChar */
    tm[47] = ' '; /* tmBreakChar */
}

static void w32_GetTextMetricsA(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    uint32_t lptm = vm_arg(ctx, 1);
    if (!lptm) {
        vm_ret_stdcall(ctx, 0u, 2u);
        return;
    }
    pthread_mutex_lock(&g_gdi_lock);
    int32_t h = gdi_dc_font_height_locked(hdc);
    pthread_mutex_unlock(&g_gdi_lock);

    uint8_t tm[56];
    gdi_build_tm_a(tm, h);
    memcpy(vm_ptr(lptm), tm, sizeof(tm));
    vm_ret_stdcall(ctx, 1u, 2u);
}

static void w32_GetTextMetricsW(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    uint32_t lptm = vm_arg(ctx, 1);
    if (!lptm) {
        vm_ret_stdcall(ctx, 0u, 2u);
        return;
    }
    pthread_mutex_lock(&g_gdi_lock);
    int32_t h = gdi_dc_font_height_locked(hdc);
    pthread_mutex_unlock(&g_gdi_lock);

    uint8_t tm_a[56];
    gdi_build_tm_a(tm_a, h);
    uint8_t tm_w[60];
    memset(tm_w, 0, sizeof(tm_w));
    memcpy(tm_w, tm_a, 44); /* 11 LONG fields identical */
    uint16_t first_c = 32, last_c = 255, def_c = '?', brk_c = ' ';
    memcpy(tm_w + 44, &first_c, 2);
    memcpy(tm_w + 46, &last_c,  2);
    memcpy(tm_w + 48, &def_c,   2);
    memcpy(tm_w + 50, &brk_c,   2);
    memcpy(vm_ptr(lptm), tm_w, sizeof(tm_w));
    vm_ret_stdcall(ctx, 1u, 2u);
}

static void w32_GetOutlineTextMetricsA(X86Ctx *ctx) {
    uint32_t hdc    = vm_arg(ctx, 0);
    uint32_t cbdata = vm_arg(ctx, 1);
    uint32_t lpotm  = vm_arg(ctx, 2);
    const uint32_t otm_sz = 212u;
    if (!lpotm || cbdata == 0u) {
        vm_ret_stdcall(ctx, otm_sz, 3u);
        return;
    }
    pthread_mutex_lock(&g_gdi_lock);
    int32_t h = gdi_dc_font_height_locked(hdc);
    pthread_mutex_unlock(&g_gdi_lock);

    uint8_t otm[212];
    memset(otm, 0, sizeof(otm));
    memcpy(otm + 0, &otm_sz, 4);
    gdi_build_tm_a(otm + 4, h);
    int32_t rise = 1, em = 2048, asc = 13, desc = -3, cap_h = 11, x_h = 8;
    int32_t box[4] = { 0, -3, 16, 13 };
    uint32_t min_ppem = 8;
    int32_t strike_sz = 1, strike_pos = 5, under_sz = 1, under_pos = -2;
    memcpy(otm + 80,  &rise,       4);
    memcpy(otm + 92,  &em,         4);
    memcpy(otm + 96,  &asc,        4);
    memcpy(otm + 100, &desc,       4);
    memcpy(otm + 108, &cap_h,      4);
    memcpy(otm + 112, &x_h,        4);
    memcpy(otm + 116, box,         16);
    memcpy(otm + 132, &asc,        4);
    memcpy(otm + 136, &desc,       4);
    memcpy(otm + 144, &min_ppem,   4);
    memcpy(otm + 180, &strike_sz,  4);
    memcpy(otm + 184, &strike_pos, 4);
    memcpy(otm + 188, &under_sz,   4);
    memcpy(otm + 192, &under_pos,  4);

    uint32_t copy = cbdata < otm_sz ? cbdata : otm_sz;
    memcpy(vm_ptr(lpotm), otm, copy);
    vm_ret_stdcall(ctx, copy, 3u);
}

static uint32_t gdi_get_glyph_outline_common(X86Ctx *ctx) {
    uint32_t uformat = vm_arg(ctx, 2);
    uint32_t lpgm    = vm_arg(ctx, 3);
    uint32_t cbbuf   = vm_arg(ctx, 4);
    uint32_t lpvbuf  = vm_arg(ctx, 5);

    const uint32_t bbx = 8u;
    const uint32_t bby = 12u;
    if (lpgm) {
        uint8_t gm[20];
        memset(gm, 0, sizeof(gm));
        int32_t org_x = 0, org_y = 12;
        int16_t inc_x = 8, inc_y = 0;
        memcpy(gm + 0,  &bbx,   4);
        memcpy(gm + 4,  &bby,   4);
        memcpy(gm + 8,  &org_x, 4);
        memcpy(gm + 12, &org_y, 4);
        memcpy(gm + 16, &inc_x, 2);
        memcpy(gm + 18, &inc_y, 2);
        memcpy(vm_ptr(lpgm), gm, sizeof(gm));
    }

    uint32_t fmt = uformat & 0x0Fu;
    if (fmt == W32_GGO_METRICS) {
        return 0u;
    }
    uint32_t stride = (fmt == W32_GGO_BITMAP) ? (((bbx + 31u) / 32u) * 4u) : ((bbx + 3u) & ~3u);
    uint32_t needed = stride * bby;
    if (!lpvbuf || cbbuf == 0u) {
        return needed;
    }
    uint32_t fill = cbbuf < needed ? cbbuf : needed;
    memset(vm_ptr(lpvbuf), 0, fill);
    return needed;
}

static void w32_GetGlyphOutlineA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, gdi_get_glyph_outline_common(ctx), 7u);
}

static void w32_GetGlyphOutlineW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, gdi_get_glyph_outline_common(ctx), 7u);
}

static uint32_t gdi_get_char_placement_common(X86Ctx *ctx, bool is_wide) {
    uint32_t str_va = vm_arg(ctx, 1);
    int32_t  nlen   = (int32_t)vm_arg(ctx, 2);
    uint32_t lp_res = vm_arg(ctx, 4);

    if (nlen < 0) nlen = 0;
    if (lp_res) {
        uint32_t out_str = vm_r32(lp_res + 4u);
        uint32_t order   = vm_r32(lp_res + 8u);
        uint32_t dx      = vm_r32(lp_res + 12u);
        uint32_t caret   = vm_r32(lp_res + 16u);
        uint32_t glyphs  = vm_r32(lp_res + 24u);
        uint32_t nglyphs = vm_r32(lp_res + 28u);
        uint32_t count   = (uint32_t)nlen;
        if (nglyphs > 0 && count > nglyphs) count = nglyphs;

        for (uint32_t i = 0; i < count; i++) {
            uint16_t ch = 0;
            if (str_va) {
                ch = is_wide ? vm_r16(str_va + i * 2u) : (uint16_t)vm_r8(str_va + i);
            }
            if (out_str) {
                if (is_wide) vm_w16(out_str + i * 2u, ch);
                else vm_w8(out_str + i, (uint8_t)ch);
            }
            if (order)  vm_w32(order + i * 4u, i);
            if (dx)     vm_w32(dx + i * 4u, 8u);
            if (caret)  vm_w32(caret + i * 4u, i * 8u);
            if (glyphs) vm_w16(glyphs + i * 2u, ch);
        }
        vm_w32(lp_res + 28u, count);
        vm_w32(lp_res + 32u, count);
    }
    uint32_t width  = (uint32_t)nlen * 8u;
    uint32_t height = 16u;
    return ((height & 0xFFFFu) << 16) | (width & 0xFFFFu);
}

static void w32_GetCharacterPlacementA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, gdi_get_char_placement_common(ctx, false), 6u);
}

static void w32_GetCharacterPlacementW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, gdi_get_char_placement_common(ctx, true), 6u);
}

static void w32_GetFontLanguageInfo(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 1u);
}

static void w32_ExtTextOutA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 8u);
}

static void w32_ExtTextOutW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 8u);
}

static void w32_MoveToEx(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    int32_t  nx   = (int32_t)vm_arg(ctx, 1);
    int32_t  ny   = (int32_t)vm_arg(ctx, 2);
    uint32_t lppt = vm_arg(ctx, 3);
    int32_t  ox = 0, oy = 0;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) {
        ox = dc->cur_x;
        oy = dc->cur_y;
        dc->cur_x = nx;
        dc->cur_y = ny;
    }
    pthread_mutex_unlock(&g_gdi_lock);
    if (lppt) {
        vm_w32(lppt + 0u, (uint32_t)ox);
        vm_w32(lppt + 4u, (uint32_t)oy);
    }
    vm_ret_stdcall(ctx, 1u, 4u);
}

static void w32_SetBkColor(X86Ctx *ctx) {
    uint32_t hdc = vm_arg(ctx, 0);
    uint32_t col = vm_arg(ctx, 1);
    uint32_t prev = 0x00FFFFFFu;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) { prev = dc->bk_color; dc->bk_color = col; }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, prev, 2u);
}

static void w32_SetBkMode(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    int32_t  mode = (int32_t)vm_arg(ctx, 1);
    int32_t  prev = 2;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) { prev = dc->bk_mode; dc->bk_mode = mode; }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, (uint32_t)prev, 2u);
}

static void w32_SetMapMode(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    int32_t  mode = (int32_t)vm_arg(ctx, 1);
    int32_t  prev = 1;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) { prev = dc->map_mode; dc->map_mode = mode; }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, (uint32_t)prev, 2u);
}

static void w32_SetTextAlign(X86Ctx *ctx) {
    uint32_t hdc   = vm_arg(ctx, 0);
    uint32_t align = vm_arg(ctx, 1);
    uint32_t prev  = 0u;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) { prev = dc->text_align; dc->text_align = align; }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, prev, 2u);
}

static void w32_SetTextColor(X86Ctx *ctx) {
    uint32_t hdc  = vm_arg(ctx, 0);
    uint32_t col  = vm_arg(ctx, 1);
    uint32_t prev = 0u;
    pthread_mutex_lock(&g_gdi_lock);
    GdiObject *dc = gdi_get_locked(hdc, GDI_OBJ_DC);
    if (dc) { prev = dc->text_color; dc->text_color = col; }
    pthread_mutex_unlock(&g_gdi_lock);
    vm_ret_stdcall(ctx, prev, 2u);
}

static void w32_TranslateCharsetInfo(X86Ctx *ctx) {
    uint32_t lpsrc = vm_arg(ctx, 0);
    uint32_t lpcs  = vm_arg(ctx, 1);
    uint32_t flags = vm_arg(ctx, 2);
    if (lpcs) {
        memset(vm_ptr(lpcs), 0, 32);
        uint32_t charset = (flags == 1u) ? lpsrc : 0u;
        vm_w32(lpcs + 0u, charset);
        vm_w32(lpcs + 4u, 1252u); /* Windows-1252 ACP */
        vm_w32(lpcs + 24u, 1u);   /* fsCsb[0] = Latin-1 */
    }
    vm_ret_stdcall(ctx, 1u, 3u);
}

static void w32_ExtEscape(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 6u);
}

/* =========================================================================
 * 6. oleaut32.dll (2 symbols, __stdcall)
 * ========================================================================= */

static void w32_SysAllocString(X86Ctx *ctx) {
    uint32_t psz_va = vm_arg(ctx, 0);
    if (!psz_va) {
        vm_ret_stdcall(ctx, 0u, 1u);
        return;
    }
    const uint16_t *ws = (const uint16_t *)vm_ptr(psz_va);
    size_t wlen = w32_wstrlen(ws);
    uint32_t byte_len = (uint32_t)(wlen * 2u);
    uint32_t base_va = vm_heap_alloc(4u + byte_len + 2u, true);
    if (!base_va) {
        vm_ret_stdcall(ctx, 0u, 1u);
        return;
    }
    vm_w32(base_va, byte_len);
    memcpy(vm_ptr(base_va + 4u), ws, byte_len + 2u);
    vm_ret_stdcall(ctx, base_va + 4u, 1u);
}

static void w32_SysFreeString(X86Ctx *ctx) {
    uint32_t bstr_va = vm_arg(ctx, 0);
    if (bstr_va >= 4u) {
        vm_heap_free(bstr_va - 4u);
    }
    vm_ret_stdcall(ctx, 0u, 1u);
}

/* =========================================================================
 * 7. xapofx1_5.dll (1 symbol, __cdecl)
 * ========================================================================= */

static void w32_CreateFX(X86Ctx *ctx) {
    uint32_t ppeffect = vm_arg(ctx, 1);
    if (ppeffect) {
        vm_w32(ppeffect, 0u);
    }
    vm_ret_cdecl(ctx, W32_E_NOTIMPL);
}

/* =========================================================================
 * 8. ws2_32.dll (14 symbols, __stdcall)
 * ========================================================================= */

#define W32_WSAECONNREFUSED  10061
#define W32_WSAENOTCONN      10057
#define W32_WSAHOST_NOT_FOUND 11001

static _Thread_local int32_t g_wsa_last_err = 0;
static uint32_t              g_wsa_next_sock = 0x100u;

static void w32_WSAStartup(X86Ctx *ctx) {
    uint32_t lpwsadata = vm_arg(ctx, 1);
    if (lpwsadata) {
        memset(vm_ptr(lpwsadata), 0, 400);
        vm_w16(lpwsadata + 0u, 0x0202u);
        vm_w16(lpwsadata + 2u, 0x0202u);
        memcpy(vm_ptr(lpwsadata + 4u), "WinSock 2.0", 12);
        memcpy(vm_ptr(lpwsadata + 261u), "Running", 8);
        vm_w16(lpwsadata + 390u, 32767u);
        vm_w16(lpwsadata + 392u, 65467u);
    }
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, 0u, 2u);
}

static void w32_WSACleanup(X86Ctx *ctx) {
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, 0u, 0u);
}

static void w32_WSAGetLastError(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, (uint32_t)g_wsa_last_err, 0u);
}

static void w32_htons(X86Ctx *ctx) {
    uint32_t v = vm_arg(ctx, 0) & 0xFFFFu;
    uint32_t swapped = ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu);
    vm_ret_stdcall(ctx, swapped, 1u);
}

static void w32_inet_addr(X86Ctx *ctx) {
    uint32_t cp_va = vm_arg(ctx, 0);
    if (!cp_va) {
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 1u);
        return;
    }
    const char *s = vm_cstr(cp_va);
    unsigned int a = 0, b = 0, c = 0, d = 0;
    char trailing = 0;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &trailing) == 4 &&
        a <= 255u && b <= 255u && c <= 255u && d <= 255u) {
        uint32_t addr = a | (b << 8) | (c << 16) | (d << 24);
        vm_ret_stdcall(ctx, addr, 1u);
        return;
    }
    vm_ret_stdcall(ctx, 0xFFFFFFFFu, 1u);
}

static void w32_socket(X86Ctx *ctx) {
    uint32_t s = __atomic_fetch_add(&g_wsa_next_sock, 1u, __ATOMIC_RELAXED);
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, s, 3u);
}

static void w32_closesocket(X86Ctx *ctx) {
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, 0u, 1u);
}

static void w32_connect(X86Ctx *ctx) {
    g_wsa_last_err = W32_WSAECONNREFUSED;
    vm_ret_stdcall(ctx, 0xFFFFFFFFu, 3u);
}

static void w32_gethostbyname(X86Ctx *ctx) {
    g_wsa_last_err = W32_WSAHOST_NOT_FOUND;
    vm_ret_stdcall(ctx, 0u, 1u);
}

static void w32_ioctlsocket(X86Ctx *ctx) {
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, 0u, 3u);
}

static void w32_recv(X86Ctx *ctx) {
    g_wsa_last_err = W32_WSAENOTCONN;
    vm_ret_stdcall(ctx, 0xFFFFFFFFu, 4u);
}

static void w32_send(X86Ctx *ctx) {
    g_wsa_last_err = W32_WSAENOTCONN;
    vm_ret_stdcall(ctx, 0xFFFFFFFFu, 4u);
}

static void w32_setsockopt(X86Ctx *ctx) {
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, 0u, 5u);
}

static void w32_shutdown(X86Ctx *ctx) {
    g_wsa_last_err = 0;
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* =========================================================================
 * 9. wininet.dll (12 symbols, __stdcall)
 * ========================================================================= */

#define W32_ERROR_INTERNET_CANNOT_CONNECT 12029u

static void w32_InternetOpenA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 5u);
}
static void w32_InternetConnectA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 8u);
}
static void w32_InternetCloseHandle(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1u);
}
static void w32_InternetQueryDataAvailable(X86Ctx *ctx) {
    uint32_t lpdw = vm_arg(ctx, 1);
    if (lpdw) vm_w32(lpdw, 0u);
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 4u);
}
static void w32_InternetQueryOptionA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 4u);
}
static void w32_InternetReadFile(X86Ctx *ctx) {
    uint32_t lpdw = vm_arg(ctx, 3);
    if (lpdw) vm_w32(lpdw, 0u);
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 4u);
}
static void w32_InternetSetOptionA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 4u);
}
static void w32_InternetWriteFile(X86Ctx *ctx) {
    uint32_t lpdw = vm_arg(ctx, 3);
    if (lpdw) vm_w32(lpdw, 0u);
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 4u);
}
static void w32_HttpOpenRequestA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 8u);
}
static void w32_HttpSendRequestExA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 5u);
}
static void w32_HttpEndRequestA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 4u);
}
static void w32_HttpQueryInfoA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_INTERNET_CANNOT_CONNECT);
    vm_ret_stdcall(ctx, 0u, 5u);
}

/* =========================================================================
 * 10. dbghelp.dll (5 symbols, __stdcall)
 * ========================================================================= */

static void w32_SymInitialize(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 3u);
}
static void w32_SymSetOptions(X86Ctx *ctx) {
    uint32_t opts = vm_arg(ctx, 0);
    vm_ret_stdcall(ctx, opts, 1u);
}
static void w32_SymGetSearchPath(X86Ctx *ctx) {
    uint32_t buf_va = vm_arg(ctx, 1);
    uint32_t len    = vm_arg(ctx, 2);
    if (buf_va && len > 0) vm_w8(buf_va, 0u);
    vm_ret_stdcall(ctx, 1u, 3u);
}
static void w32_SymSetSearchPath(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 2u);
}
static void w32_SymFromAddr(X86Ctx *ctx) {
    /* Note: Address is DWORD64 (2 stack slots), total 5 DWORD slots on x86!
     * Wait: SymFromAddr(HANDLE hProcess, DWORD64 Address, PDWORD64 Displacement, PSYMBOL_INFO Symbol)
     * Let's verify stack pop count carefully! */
    vm_set_last_error(ctx, W32_ERROR_MOD_NOT_FOUND);
    vm_ret_stdcall(ctx, 0u, 5u);
}

/* =========================================================================
 * 11. avifil32.dll (8 symbols, __stdcall)
 * ========================================================================= */

static void w32_AVIFileInit(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 0u);
}
static void w32_AVIFileOpenA(X86Ctx *ctx) {
    uint32_t ppfile = vm_arg(ctx, 0);
    if (ppfile) vm_w32(ppfile, 0u);
    vm_ret_stdcall(ctx, W32_E_FAIL, 4u);
}
static void w32_AVIFileCreateStreamA(X86Ctx *ctx) {
    uint32_t ppavi = vm_arg(ctx, 1);
    if (ppavi) vm_w32(ppavi, 0u);
    vm_ret_stdcall(ctx, W32_E_FAIL, 3u);
}
static void w32_AVIFileRelease(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 1u);
}
static void w32_AVIMakeCompressedStream(X86Ctx *ctx) {
    uint32_t pps = vm_arg(ctx, 0);
    if (pps) vm_w32(pps, 0u);
    vm_ret_stdcall(ctx, W32_E_FAIL, 4u);
}
static void w32_AVIStreamSetFormat(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_E_FAIL, 4u);
}
static void w32_AVIStreamWrite(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_E_FAIL, 8u);
}
static void w32_AVIStreamRelease(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 1u);
}

/* =========================================================================
 * 12. hid.dll (4 symbols, __stdcall)
 * ========================================================================= */

static void w32_HidD_GetHidGuid(X86Ctx *ctx) {
    uint32_t guid_va = vm_arg(ctx, 0);
    if (guid_va) {
        static const W32Guid hid_guid = {
            0x4D1E55B2u, 0xF16Fu, 0x11CFu,
            { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 }
        };
        memcpy(vm_ptr(guid_va), &hid_guid, sizeof(hid_guid));
    }
    vm_ret_stdcall(ctx, 0u, 1u);
}

static void w32_HidD_GetAttributes(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 2u);
}

static void w32_HidD_GetPreparsedData(X86Ctx *ctx) {
    uint32_t pp = vm_arg(ctx, 1);
    if (pp) vm_w32(pp, 0u);
    vm_ret_stdcall(ctx, 0u, 2u);
}

static void w32_HidP_GetCaps(X86Ctx *ctx) {
    /* HIDP_STATUS_INVALID_PREPARSED_DATA = 0xC0110001 */
    vm_ret_stdcall(ctx, 0xC0110001u, 2u);
}

/* =========================================================================
 * 13. setupapi.dll (4 symbols, __stdcall)
 * ========================================================================= */

static void w32_SetupDiGetClassDevsA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_NO_MORE_ITEMS);
    vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 4u);
}

static void w32_SetupDiEnumDeviceInterfaces(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_NO_MORE_ITEMS);
    vm_ret_stdcall(ctx, 0u, 5u);
}

static void w32_SetupDiGetDeviceInterfaceDetailA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_NO_MORE_ITEMS);
    vm_ret_stdcall(ctx, 0u, 6u);
}

static void w32_SetupDiDestroyDeviceInfoList(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1u);
}

/* =========================================================================
 * 14. iphlpapi.dll (1 symbol, __stdcall)
 * ========================================================================= */

static void w32_GetAdaptersInfo(X86Ctx *ctx) {
    uint32_t pout = vm_arg(ctx, 1);
    if (pout) vm_w32(pout, 0u);
    vm_ret_stdcall(ctx, W32_ERROR_NO_DATA, 2u);
}

/* =========================================================================
 * Export Registration Table (105 symbols across 14 DLLs)
 * ========================================================================= */

static const Win32Export g_game_stub_exports[] = {
    /* 1. ole32.dll (5) */
    { "ole32.dll", "CoInitialize",      w32_CoInitialize },
    { "ole32.dll", "CoInitializeEx",    w32_CoInitializeEx },
    { "ole32.dll", "CoUninitialize",    w32_CoUninitialize },
    { "ole32.dll", "CoSetProxyBlanket", w32_CoSetProxyBlanket },
    { "ole32.dll", "CoCreateInstance",  w32_CoCreateInstance },

    /* 2. steam_api.dll (11) */
    { "steam_api.dll", "SteamAPI_Init",                  w32_SteamAPI_Init },
    { "steam_api.dll", "SteamAPI_Shutdown",              w32_SteamAPI_Shutdown },
    { "steam_api.dll", "SteamAPI_RestartAppIfNecessary", w32_SteamAPI_RestartAppIfNecessary },
    { "steam_api.dll", "SteamAPI_RunCallbacks",          w32_SteamAPI_RunCallbacks },
    { "steam_api.dll", "SteamAPI_RegisterCallback",      w32_SteamAPI_RegisterCallback },
    { "steam_api.dll", "SteamAPI_UnregisterCallback",    w32_SteamAPI_UnregisterCallback },
    { "steam_api.dll", "SteamUser",                      w32_SteamUser },
    { "steam_api.dll", "SteamApps",                      w32_SteamApps },
    { "steam_api.dll", "SteamRemoteStorage",             w32_SteamRemoteStorage },
    { "steam_api.dll", "SteamUserStats",                 w32_SteamUserStats },
    { "steam_api.dll", "SteamUtils",                     w32_SteamUtils },

    /* 3. advapi32.dll (7) */
    { "advapi32.dll", "GetUserNameA",     w32_GetUserNameA },
    { "advapi32.dll", "RegOpenKeyA",      w32_RegOpenKeyA },
    { "advapi32.dll", "RegOpenKeyExA",    w32_RegOpenKeyExA },
    { "advapi32.dll", "RegCreateKeyExA",  w32_RegCreateKeyExA },
    { "advapi32.dll", "RegQueryValueExA", w32_RegQueryValueExA },
    { "advapi32.dll", "RegSetValueExA",   w32_RegSetValueExA },
    { "advapi32.dll", "RegCloseKey",      w32_RegCloseKey },

    /* 4. shell32.dll (2) */
    { "shell32.dll", "SHGetFolderPathA",     w32_SHGetFolderPathA },
    { "shell32.dll", "SHCreateDirectoryExA", w32_SHCreateDirectoryExA },

    /* 5. gdi32.dll (29) */
    { "gdi32.dll", "CreateCompatibleDC",     w32_CreateCompatibleDC },
    { "gdi32.dll", "CreateDCA",              w32_CreateDCA },
    { "gdi32.dll", "DeleteDC",               w32_DeleteDC },
    { "gdi32.dll", "DeleteObject",           w32_DeleteObject },
    { "gdi32.dll", "SelectObject",           w32_SelectObject },
    { "gdi32.dll", "GetCurrentObject",       w32_GetCurrentObject },
    { "gdi32.dll", "CreateDIBSection",       w32_CreateDIBSection },
    { "gdi32.dll", "CreateFontIndirectA",    w32_CreateFontIndirectA },
    { "gdi32.dll", "CreateFontIndirectW",    w32_CreateFontIndirectW },
    { "gdi32.dll", "GetObjectA",             w32_GetObjectA },
    { "gdi32.dll", "GetObjectW",             w32_GetObjectW },
    { "gdi32.dll", "GetTextMetricsA",        w32_GetTextMetricsA },
    { "gdi32.dll", "GetTextMetricsW",        w32_GetTextMetricsW },
    { "gdi32.dll", "GetOutlineTextMetricsA", w32_GetOutlineTextMetricsA },
    { "gdi32.dll", "GetGlyphOutlineA",       w32_GetGlyphOutlineA },
    { "gdi32.dll", "GetGlyphOutlineW",       w32_GetGlyphOutlineW },
    { "gdi32.dll", "GetCharacterPlacementA", w32_GetCharacterPlacementA },
    { "gdi32.dll", "GetCharacterPlacementW", w32_GetCharacterPlacementW },
    { "gdi32.dll", "GetFontLanguageInfo",    w32_GetFontLanguageInfo },
    { "gdi32.dll", "ExtTextOutA",            w32_ExtTextOutA },
    { "gdi32.dll", "ExtTextOutW",            w32_ExtTextOutW },
    { "gdi32.dll", "MoveToEx",               w32_MoveToEx },
    { "gdi32.dll", "SetBkColor",             w32_SetBkColor },
    { "gdi32.dll", "SetBkMode",              w32_SetBkMode },
    { "gdi32.dll", "SetMapMode",             w32_SetMapMode },
    { "gdi32.dll", "SetTextAlign",           w32_SetTextAlign },
    { "gdi32.dll", "SetTextColor",           w32_SetTextColor },
    { "gdi32.dll", "TranslateCharsetInfo",   w32_TranslateCharsetInfo },
    { "gdi32.dll", "ExtEscape",              w32_ExtEscape },

    /* 6. oleaut32.dll (2 symbols + ordinal aliases) */
    { "oleaut32.dll", "SysAllocString", w32_SysAllocString },
    { "oleaut32.dll", "SysFreeString",  w32_SysFreeString },
    { "oleaut32.dll", "ord_2",          w32_SysAllocString },
    { "oleaut32.dll", "ord_6",          w32_SysFreeString },

    /* 7. xapofx1_5.dll (1) */
    { "xapofx1_5.dll", "CreateFX", w32_CreateFX },

    /* 8. ws2_32.dll (14 symbols + WinSock2 ordinal aliases) */
    { "ws2_32.dll", "WSAStartup",      w32_WSAStartup },
    { "ws2_32.dll", "WSACleanup",      w32_WSACleanup },
    { "ws2_32.dll", "WSAGetLastError", w32_WSAGetLastError },
    { "ws2_32.dll", "htons",           w32_htons },
    { "ws2_32.dll", "inet_addr",       w32_inet_addr },
    { "ws2_32.dll", "socket",          w32_socket },
    { "ws2_32.dll", "closesocket",     w32_closesocket },
    { "ws2_32.dll", "connect",         w32_connect },
    { "ws2_32.dll", "gethostbyname",   w32_gethostbyname },
    { "ws2_32.dll", "ioctlsocket",     w32_ioctlsocket },
    { "ws2_32.dll", "recv",            w32_recv },
    { "ws2_32.dll", "send",            w32_send },
    { "ws2_32.dll", "setsockopt",      w32_setsockopt },
    { "ws2_32.dll", "shutdown",        w32_shutdown },
    { "ws2_32.dll", "ord_3",           w32_closesocket },
    { "ws2_32.dll", "ord_4",           w32_connect },
    { "ws2_32.dll", "ord_9",           w32_htons },
    { "ws2_32.dll", "ord_10",          w32_ioctlsocket },
    { "ws2_32.dll", "ord_11",          w32_inet_addr },
    { "ws2_32.dll", "ord_16",          w32_recv },
    { "ws2_32.dll", "ord_19",          w32_send },
    { "ws2_32.dll", "ord_21",          w32_setsockopt },
    { "ws2_32.dll", "ord_22",          w32_shutdown },
    { "ws2_32.dll", "ord_23",          w32_socket },
    { "ws2_32.dll", "ord_52",          w32_gethostbyname },
    { "ws2_32.dll", "ord_111",         w32_WSAGetLastError },
    { "ws2_32.dll", "ord_115",         w32_WSAStartup },
    { "ws2_32.dll", "ord_116",         w32_WSACleanup },

    /* 9. wininet.dll (12) */
    { "wininet.dll", "InternetOpenA",              w32_InternetOpenA },
    { "wininet.dll", "InternetConnectA",           w32_InternetConnectA },
    { "wininet.dll", "InternetCloseHandle",        w32_InternetCloseHandle },
    { "wininet.dll", "InternetQueryDataAvailable", w32_InternetQueryDataAvailable },
    { "wininet.dll", "InternetQueryOptionA",       w32_InternetQueryOptionA },
    { "wininet.dll", "InternetReadFile",           w32_InternetReadFile },
    { "wininet.dll", "InternetSetOptionA",         w32_InternetSetOptionA },
    { "wininet.dll", "InternetWriteFile",          w32_InternetWriteFile },
    { "wininet.dll", "HttpOpenRequestA",           w32_HttpOpenRequestA },
    { "wininet.dll", "HttpSendRequestExA",         w32_HttpSendRequestExA },
    { "wininet.dll", "HttpEndRequestA",            w32_HttpEndRequestA },
    { "wininet.dll", "HttpQueryInfoA",             w32_HttpQueryInfoA },

    /* 10. dbghelp.dll (5) */
    { "dbghelp.dll", "SymInitialize",    w32_SymInitialize },
    { "dbghelp.dll", "SymSetOptions",    w32_SymSetOptions },
    { "dbghelp.dll", "SymGetSearchPath", w32_SymGetSearchPath },
    { "dbghelp.dll", "SymSetSearchPath", w32_SymSetSearchPath },
    { "dbghelp.dll", "SymFromAddr",      w32_SymFromAddr },

    /* 11. avifil32.dll (8) */
    { "avifil32.dll", "AVIFileInit",             w32_AVIFileInit },
    { "avifil32.dll", "AVIFileOpenA",            w32_AVIFileOpenA },
    { "avifil32.dll", "AVIFileCreateStreamA",    w32_AVIFileCreateStreamA },
    { "avifil32.dll", "AVIFileRelease",          w32_AVIFileRelease },
    { "avifil32.dll", "AVIMakeCompressedStream", w32_AVIMakeCompressedStream },
    { "avifil32.dll", "AVIStreamSetFormat",      w32_AVIStreamSetFormat },
    { "avifil32.dll", "AVIStreamWrite",          w32_AVIStreamWrite },
    { "avifil32.dll", "AVIStreamRelease",        w32_AVIStreamRelease },

    /* 12. hid.dll (4) */
    { "hid.dll", "HidD_GetHidGuid",       w32_HidD_GetHidGuid },
    { "hid.dll", "HidD_GetAttributes",    w32_HidD_GetAttributes },
    { "hid.dll", "HidD_GetPreparsedData", w32_HidD_GetPreparsedData },
    { "hid.dll", "HidP_GetCaps",          w32_HidP_GetCaps },

    /* 13. setupapi.dll (4) */
    { "setupapi.dll", "SetupDiGetClassDevsA",             w32_SetupDiGetClassDevsA },
    { "setupapi.dll", "SetupDiEnumDeviceInterfaces",      w32_SetupDiEnumDeviceInterfaces },
    { "setupapi.dll", "SetupDiGetDeviceInterfaceDetailA", w32_SetupDiGetDeviceInterfaceDetailA },
    { "setupapi.dll", "SetupDiDestroyDeviceInfoList",     w32_SetupDiDestroyDeviceInfoList },

    /* 14. iphlpapi.dll (1) */
    { "iphlpapi.dll", "GetAdaptersInfo", w32_GetAdaptersInfo },

    { NULL, NULL, NULL }
};

_Static_assert((sizeof(g_game_stub_exports) / sizeof(g_game_stub_exports[0])) - 1u == 121u,
               "Expected exactly 121 Win32 stub exports (105 named + 16 ordinal aliases)");

void win32_init_stubs(void) {
    win32_register_exports(g_game_stub_exports);
}
