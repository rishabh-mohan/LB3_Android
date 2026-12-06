/*
 * Clean-room Win32 kernel32.dll memory, time, module/PE-resource, string/locale,
 * version, environment, and system APIs.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* =========================================================================
 * 1. Memory Management (12)
 * ========================================================================= */

#define W32_MEM_COMMIT      0x00001000u
#define W32_MEM_RESERVE     0x00002000u
#define W32_MEM_DECOMMIT    0x00004000u
#define W32_MEM_RELEASE     0x00008000u
#define W32_HEAP_ZERO_MEM   0x00000008u

static uint32_t g_next_heap_id = 1u;

static void k32_VirtualAlloc(X86Ctx *ctx) {
    uint32_t lpAddress = vm_arg(ctx, 0);
    uint32_t dwSize    = vm_arg(ctx, 1);
    uint32_t flType    = vm_arg(ctx, 2);
    /* uint32_t flProtect = vm_arg(ctx, 3); */

    if (dwSize == 0u) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    if (lpAddress != 0u && (flType & W32_MEM_COMMIT) && !(flType & W32_MEM_RESERVE)) {
        if (lpAddress >= VM_VALLOC_START && lpAddress < VM_VALLOC_LIMIT) {
            vm_ret_stdcall(ctx, lpAddress, 4);
            return;
        }
        if (lpAddress >= VM_GUARD_END && lpAddress < VM_THUNK_BASE) {
            vm_ret_stdcall(ctx, lpAddress, 4);
            return;
        }
    }

    uint32_t va = vm_valloc(lpAddress, dwSize);
    if (!va) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    memset(vm_ptr(va), 0, dwSize);
    vm_ret_stdcall(ctx, va, 4);
}

static void k32_VirtualFree(X86Ctx *ctx) {
    uint32_t lpAddress = vm_arg(ctx, 0);
    /* uint32_t dwSize = vm_arg(ctx, 1); */
    uint32_t dwFreeType = vm_arg(ctx, 2);

    if (!lpAddress) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    if (dwFreeType & W32_MEM_RELEASE) {
        (void)vm_vfree(lpAddress);
        vm_ret_stdcall(ctx, 1u, 3);
        return;
    }
    if (dwFreeType & W32_MEM_DECOMMIT) {
        vm_ret_stdcall(ctx, 1u, 3);
        return;
    }
    vm_ret_stdcall(ctx, 1u, 3);
}

static void k32_HeapCreate(X86Ctx *ctx) {
    uint32_t id = __atomic_fetch_add(&g_next_heap_id, 1u, __ATOMIC_RELAXED);
    vm_ret_stdcall(ctx, 0x00410000u + id, 3);
}

static void k32_HeapDestroy(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_GetProcessHeap(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0x00400001u, 0);
}

static void k32_HeapAlloc(X86Ctx *ctx) {
    /* uint32_t hHeap = vm_arg(ctx, 0); */
    uint32_t dwFlags = vm_arg(ctx, 1);
    uint32_t dwBytes = vm_arg(ctx, 2);
    uint32_t va = vm_heap_alloc(dwBytes, (dwFlags & W32_HEAP_ZERO_MEM) != 0u);
    if (!va && dwBytes > 0u) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
    }
    vm_ret_stdcall(ctx, va, 3);
}

static void k32_HeapReAlloc(X86Ctx *ctx) {
    /* uint32_t hHeap = vm_arg(ctx, 0); */
    uint32_t dwFlags = vm_arg(ctx, 1);
    uint32_t lpMem   = vm_arg(ctx, 2);
    uint32_t dwBytes = vm_arg(ctx, 3);
    uint32_t va = vm_heap_realloc(lpMem, dwBytes, (dwFlags & W32_HEAP_ZERO_MEM) != 0u);
    if (!va && dwBytes > 0u) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
    }
    vm_ret_stdcall(ctx, va, 4);
}

static void k32_HeapFree(X86Ctx *ctx) {
    /* uint32_t hHeap = vm_arg(ctx, 0); */
    /* uint32_t dwFlags = vm_arg(ctx, 1); */
    uint32_t lpMem = vm_arg(ctx, 2);
    if (lpMem) {
        vm_heap_free(lpMem);
    }
    vm_ret_stdcall(ctx, 1u, 3);
}

static void k32_HeapSize(X86Ctx *ctx) {
    /* uint32_t hHeap = vm_arg(ctx, 0); */
    /* uint32_t dwFlags = vm_arg(ctx, 1); */
    uint32_t lpMem = vm_arg(ctx, 2);
    uint32_t sz = lpMem ? vm_heap_size(lpMem) : 0xFFFFFFFFu;
    vm_ret_stdcall(ctx, sz, 3);
}

static void k32_HeapSetInformation(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 4);
}

static void k32_LocalFree(X86Ctx *ctx) {
    uint32_t hMem = vm_arg(ctx, 0);
    if (hMem) {
        vm_heap_free(hMem);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GlobalMemoryStatus(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (va) {
        vm_w32(va +  0u, 32u);           /* dwLength */
        vm_w32(va +  4u, 30u);           /* dwMemoryLoad */
        vm_w32(va +  8u, 0x80000000u);   /* dwTotalPhys (2 GiB) */
        vm_w32(va + 12u, 0x60000000u);   /* dwAvailPhys (1.5 GiB) */
        vm_w32(va + 16u, 0x80000000u);   /* dwTotalPageFile */
        vm_w32(va + 20u, 0x60000000u);   /* dwAvailPageFile */
        vm_w32(va + 24u, 0x80000000u);   /* dwTotalVirtual */
        vm_w32(va + 28u, 0x60000000u);   /* dwAvailVirtual */
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

/* =========================================================================
 * 2. Time APIs (9)
 * ========================================================================= */

#define QPC_FREQ_HZ 10000000ULL  /* 10 MHz (100 ns ticks) */

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= (m <= 2u) ? 1 : 0;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2u ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

static void civil_from_days(int64_t z, int *out_y, unsigned *out_m, unsigned *out_d) {
    z += 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    unsigned doe = (unsigned)(z - era * 146097LL);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400LL;
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    unsigned d = doy - (153u * mp + 2u) / 5u + 1u;
    unsigned m = mp + (mp < 10u ? 3u : (unsigned)-9);
    y += (m <= 2u) ? 1 : 0;
    *out_y = (int)y;
    *out_m = m;
    *out_d = d;
}

static void write_tm_to_systemtime(const struct tm *t, uint16_t ms, uint32_t va) {
    vm_w16(va +  0u, (uint16_t)(t->tm_year + 1900));
    vm_w16(va +  2u, (uint16_t)(t->tm_mon + 1));
    vm_w16(va +  4u, (uint16_t)t->tm_wday);
    vm_w16(va +  6u, (uint16_t)t->tm_mday);
    vm_w16(va +  8u, (uint16_t)t->tm_hour);
    vm_w16(va + 10u, (uint16_t)t->tm_min);
    vm_w16(va + 12u, (uint16_t)t->tm_sec);
    vm_w16(va + 14u, ms);
}

static void k32_QueryPerformanceCounter(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ticks = (uint64_t)ts.tv_sec * QPC_FREQ_HZ + (uint64_t)(ts.tv_nsec / 100);
    if (va) {
        vm_w64(va, ticks);
    }
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_QueryPerformanceFrequency(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (va) {
        vm_w64(va, QPC_FREQ_HZ);
    }
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_GetTickCount(X86Ctx *ctx) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000);
    vm_ret_stdcall(ctx, (uint32_t)ms, 0);
}

static void k32_GetSystemTime(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (va) {
        struct timespec ts;
        struct tm t;
        clock_gettime(CLOCK_REALTIME, &ts);
        gmtime_r(&ts.tv_sec, &t);
        write_tm_to_systemtime(&t, (uint16_t)(ts.tv_nsec / 1000000), va);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GetLocalTime(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (va) {
        struct timespec ts;
        struct tm t;
        clock_gettime(CLOCK_REALTIME, &ts);
        localtime_r(&ts.tv_sec, &t);
        write_tm_to_systemtime(&t, (uint16_t)(ts.tv_nsec / 1000000), va);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GetSystemTimeAsFileTime(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (va) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ft = w32_unix_ns_to_filetime(ts.tv_sec, ts.tv_nsec);
        vm_w64(va, ft);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_SystemTimeToFileTime(X86Ctx *ctx) {
    uint32_t st_va = vm_arg(ctx, 0);
    uint32_t ft_va = vm_arg(ctx, 1);
    if (!st_va || !ft_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    uint16_t year  = vm_r16(st_va +  0u);
    uint16_t month = vm_r16(st_va +  2u);
    uint16_t day   = vm_r16(st_va +  6u);
    uint16_t hour  = vm_r16(st_va +  8u);
    uint16_t min   = vm_r16(st_va + 10u);
    uint16_t sec   = vm_r16(st_va + 12u);
    uint16_t ms    = vm_r16(st_va + 14u);

    if (year < 1601u || month < 1u || month > 12u || day < 1u || day > 31u) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    int64_t unix_days = days_from_civil((int)year, (unsigned)month, (unsigned)day);
    int64_t unix_sec  = unix_days * 86400LL + (int64_t)hour * 3600LL +
                        (int64_t)min * 60LL + (int64_t)sec;
    uint64_t ft = w32_unix_ns_to_filetime(unix_sec, (int64_t)ms * 1000000LL);
    vm_w64(ft_va, ft);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_FileTimeToLocalFileTime(X86Ctx *ctx) {
    uint32_t in_va  = vm_arg(ctx, 0);
    uint32_t out_va = vm_arg(ctx, 1);
    if (!in_va || !out_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    uint64_t ft = vm_r64(in_va);
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int64_t offset_ticks = (int64_t)lt.tm_gmtoff * (int64_t)W32_FILETIME_TICKS_PER_SEC;
    uint64_t local_ft = (uint64_t)((int64_t)ft + offset_ticks);
    vm_w64(out_va, local_ft);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_FileTimeToSystemTime(X86Ctx *ctx) {
    uint32_t ft_va = vm_arg(ctx, 0);
    uint32_t st_va = vm_arg(ctx, 1);
    if (!ft_va || !st_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    uint64_t ft = vm_r64(ft_va);
    uint64_t total_ms = ft / 10000ULL;
    uint16_t ms = (uint16_t)(total_ms % 1000ULL);
    int64_t unix_sec = w32_filetime_to_unix_sec(ft);

    int64_t days = unix_sec / 86400LL;
    int64_t rem  = unix_sec % 86400LL;
    if (rem < 0) {
        rem += 86400LL;
        days -= 1LL;
    }
    int y = 1970;
    unsigned m = 1, d = 1;
    civil_from_days(days, &y, &m, &d);

    /* 1970-01-01 was Thursday (4) */
    int wday = (int)((days + 4LL) % 7LL);
    if (wday < 0) wday += 7;

    vm_w16(st_va +  0u, (uint16_t)y);
    vm_w16(st_va +  2u, (uint16_t)m);
    vm_w16(st_va +  4u, (uint16_t)wday);
    vm_w16(st_va +  6u, (uint16_t)d);
    vm_w16(st_va +  8u, (uint16_t)(rem / 3600LL));
    vm_w16(st_va + 10u, (uint16_t)((rem % 3600LL) / 60LL));
    vm_w16(st_va + 12u, (uint16_t)(rem % 60LL));
    vm_w16(st_va + 14u, ms);
    vm_ret_stdcall(ctx, 1u, 2);
}

/* =========================================================================
 * 3. Modules & Real PE .rsrc Resource Walker (15)
 * ========================================================================= */

#define SYNTH_MOD_BASE   0x70000000u
#define SYNTH_MOD_STRIDE 0x00010000u

static const char *const g_synth_dlls[] = {
    "kernel32",
    "ntdll",
    "user32",
    "gdi32",
    "ole32",
    "oleaut32",
    "advapi32",
    "shell32",
    "shlwapi",
    "ws2_32",
    "wininet",
    "msvcrt",
    "d3d9",
    "d3dx9_43",
    "d3dcompiler_43",
    "xinput1_3",
    "xinput9_1_0",
    "dinput8",
    "xaudio2_7",
    "xapofx1_5",
    "steam_api",
    "hid",
    "setupapi",
    "dbghelp",
    "avifil32",
    "iphlpapi",
    "version",
    "winmm",
    "psapi",
    "uxtheme",
    "dwmapi",
    "imm32",
    "msctf",
    "comctl32",
    "comdlg32",
    "rpcrt4",
    "crypt32",
    "secur32",
    "netapi32",
    "usp10",
    "msacm32",
    "dsound",
    "opengl32",
    "glu32"
};

#define SYNTH_DLL_COUNT (sizeof(g_synth_dlls) / sizeof(g_synth_dlls[0]))

static void normalize_mod_name(const char *in, char *out, size_t cap) {
    if (!in || cap == 0) {
        if (cap) out[0] = '\0';
        return;
    }
    const char *base = in;
    for (const char *p = in; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    size_t n = 0;
    while (base[n] && n + 1 < cap) {
        out[n] = (char)tolower((unsigned char)base[n]);
        n++;
    }
    out[n] = '\0';
    if (n > 4 && strcmp(out + n - 4, ".dll") == 0) {
        out[n - 4] = '\0';
    }
}

static const char *strip_path_only(const char *in) {
    const char *base = in;
    for (const char *p = in; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    return base;
}

static uint32_t find_synth_dll_handle(const char *name) {
    char norm[128];
    normalize_mod_name(name, norm, sizeof(norm));
    for (size_t i = 0; i < SYNTH_DLL_COUNT; i++) {
        if (strcmp(norm, g_synth_dlls[i]) == 0) {
            return SYNTH_MOD_BASE + (uint32_t)i * SYNTH_MOD_STRIDE;
        }
    }
    return 0u;
}

static const char *find_synth_dll_name(uint32_t handle) {
    if (handle < SYNTH_MOD_BASE) return NULL;
    uint32_t off = handle - SYNTH_MOD_BASE;
    if ((off % SYNTH_MOD_STRIDE) != 0u) return NULL;
    uint32_t idx = off / SYNTH_MOD_STRIDE;
    if (idx >= SYNTH_DLL_COUNT) return NULL;
    return g_synth_dlls[idx];
}

static uint32_t resolve_module_by_name(const char *name) {
    if (!name || !name[0]) return VM_EXE_BASE;

    const char *base = strip_path_only(name);
    if (strcasecmp(base, "LEGOBatman3.exe") == 0 || strcasecmp(base, "LEGOBatman3") == 0) {
        return VM_EXE_BASE;
    }

    const VmModule *mod = vm_find_module(base);
    if (mod) return mod->base_va;

    char with_dll[140];
    char norm[128];
    normalize_mod_name(base, norm, sizeof(norm));
    snprintf(with_dll, sizeof(with_dll), "%s.dll", norm);
    mod = vm_find_module(with_dll);
    if (mod) return mod->base_va;
    mod = vm_find_module(norm);
    if (mod) return mod->base_va;

    return find_synth_dll_handle(base);
}

static void k32_GetModuleHandleA(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    if (!name_va) {
        vm_ret_stdcall(ctx, VM_EXE_BASE, 1);
        return;
    }
    uint32_t h = resolve_module_by_name(vm_cstr(name_va));
    if (!h) {
        vm_set_last_error(ctx, W32_ERROR_MOD_NOT_FOUND);
    }
    vm_ret_stdcall(ctx, h, 1);
}

static void k32_GetModuleHandleW(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    if (!name_va) {
        vm_ret_stdcall(ctx, VM_EXE_BASE, 1);
        return;
    }
    char name[260];
    w32_read_wstr(name_va, name, sizeof(name));
    uint32_t h = resolve_module_by_name(name);
    if (!h) {
        vm_set_last_error(ctx, W32_ERROR_MOD_NOT_FOUND);
    }
    vm_ret_stdcall(ctx, h, 1);
}

static void build_module_filename(uint32_t hModule, char *out, size_t out_cap) {
    if (hModule == 0u || hModule == VM_EXE_BASE) {
        snprintf(out, out_cap, "C:\\LEGOBatman3\\LEGOBatman3.exe");
        return;
    }
    const VmModule *mod = vm_find_module_by_base(hModule);
    if (mod && mod->name[0]) {
        snprintf(out, out_cap, "C:\\LEGOBatman3\\%s", mod->name);
        return;
    }
    const char *dll = find_synth_dll_name(hModule);
    if (dll) {
        snprintf(out, out_cap, "C:\\Windows\\System32\\%s.dll", dll);
        return;
    }
    snprintf(out, out_cap, "C:\\LEGOBatman3\\LEGOBatman3.exe");
}

static void k32_GetModuleFileNameA(X86Ctx *ctx) {
    uint32_t hModule = vm_arg(ctx, 0);
    uint32_t buf_va  = vm_arg(ctx, 1);
    uint32_t nSize   = vm_arg(ctx, 2);

    if (!buf_va || nSize == 0u) {
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    char path[512];
    build_module_filename(hModule, path, sizeof(path));
    size_t len = strlen(path);
    char *dst = vm_cstr(buf_va);
    if (len >= nSize) {
        memcpy(dst, path, nSize - 1u);
        dst[nSize - 1u] = '\0';
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, nSize, 3);
        return;
    }
    memcpy(dst, path, len + 1u);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, (uint32_t)len, 3);
}

static void k32_GetModuleFileNameW(X86Ctx *ctx) {
    uint32_t hModule = vm_arg(ctx, 0);
    uint32_t buf_va  = vm_arg(ctx, 1);
    uint32_t nSize   = vm_arg(ctx, 2);

    if (!buf_va || nSize == 0u) {
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    char path[512];
    build_module_filename(hModule, path, sizeof(path));
    size_t len = strlen(path);
    uint32_t written = w32_write_wstr(buf_va, nSize, path);
    if (len >= nSize) {
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, nSize, 3);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, written, 3);
}

static void k32_LoadLibraryA(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    if (!name_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    const char *name = vm_cstr(name_va);
    uint32_t h = resolve_module_by_name(name);
    if (!h) {
        VM_TRACE("[kernel32] LoadLibraryA('%s') -> NOT FOUND", name);
        vm_set_last_error(ctx, W32_ERROR_MOD_NOT_FOUND);
    }
    vm_ret_stdcall(ctx, h, 1);
}

static void k32_LoadLibraryW(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    if (!name_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    char name[260];
    w32_read_wstr(name_va, name, sizeof(name));
    uint32_t h = resolve_module_by_name(name);
    if (!h) {
        VM_TRACE("[kernel32] LoadLibraryW('%s') -> NOT FOUND", name);
        vm_set_last_error(ctx, W32_ERROR_MOD_NOT_FOUND);
    }
    vm_ret_stdcall(ctx, h, 1);
}

static void k32_FreeLibrary(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_DisableThreadLibraryCalls(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_GetProcAddress(X86Ctx *ctx) {
    uint32_t hModule   = vm_arg(ctx, 0);
    uint32_t lpProc    = vm_arg(ctx, 1);

    if (!hModule || !lpProc) {
        vm_set_last_error(ctx, W32_ERROR_PROC_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }

    char ord_buf[32];
    const char *sym_name = NULL;
    if ((lpProc >> 16) == 0u) {
        snprintf(ord_buf, sizeof(ord_buf), "ord_%u", lpProc & 0xFFFFu);
        sym_name = ord_buf;
    } else {
        sym_name = vm_cstr(lpProc);
    }

    uint32_t addr = 0u;
    const VmModule *mod = vm_find_module_by_base(hModule);
    if (mod) {
        addr = vm_resolve_pe_export(mod, sym_name);
        if (!addr && (lpProc >> 16) == 0u) {
            char hash_ord[32];
            snprintf(hash_ord, sizeof(hash_ord), "#%u", lpProc & 0xFFFFu);
            addr = vm_resolve_pe_export(mod, hash_ord);
        }
        if (!addr) {
            addr = win32_resolve_import_opt(mod->name, sym_name);
        }
    } else {
        const char *dll = find_synth_dll_name(hModule);
        if (dll) {
            addr = win32_resolve_import_opt(dll, sym_name);
        }
    }

    if (!addr) {
        VM_TRACE("[kernel32] GetProcAddress(0x%08x, '%s') -> NULL", hModule, sym_name);
        vm_set_last_error(ctx, W32_ERROR_PROC_NOT_FOUND);
    }
    vm_ret_stdcall(ctx, addr, 2);
}

/* ---- Real PE .rsrc Resource Directory Walker ---- */
#define MAX_CACHED_RES 512

typedef struct CachedResEntry {
    uint32_t leaf_va;
    uint32_t data_va;
    uint32_t data_size;
} CachedResEntry;

static pthread_mutex_t g_res_lock = PTHREAD_MUTEX_INITIALIZER;
static CachedResEntry  g_res_cache[MAX_CACHED_RES];
static int             g_res_cache_count = 0;

static void res_cache_record(uint32_t leaf_va, uint32_t data_va, uint32_t data_size) {
    pthread_mutex_lock(&g_res_lock);
    for (int i = 0; i < g_res_cache_count; i++) {
        if (g_res_cache[i].leaf_va == leaf_va) {
            g_res_cache[i].data_va   = data_va;
            g_res_cache[i].data_size = data_size;
            pthread_mutex_unlock(&g_res_lock);
            return;
        }
    }
    int slot = g_res_cache_count < MAX_CACHED_RES
             ? g_res_cache_count++
             : (int)(leaf_va % MAX_CACHED_RES);
    g_res_cache[slot].leaf_va   = leaf_va;
    g_res_cache[slot].data_va   = data_va;
    g_res_cache[slot].data_size = data_size;
    pthread_mutex_unlock(&g_res_lock);
}

static bool res_cache_lookup(uint32_t leaf_va, uint32_t *out_data_va, uint32_t *out_size) {
    pthread_mutex_lock(&g_res_lock);
    for (int i = 0; i < g_res_cache_count; i++) {
        if (g_res_cache[i].leaf_va == leaf_va) {
            if (out_data_va) *out_data_va = g_res_cache[i].data_va;
            if (out_size)    *out_size    = g_res_cache[i].data_size;
            pthread_mutex_unlock(&g_res_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_res_lock);
    return false;
}

static bool get_module_rsrc(uint32_t base, uint32_t *out_rsrc_va, uint32_t *out_rsrc_size) {
    const VmModule *mod = vm_find_module_by_base(base);
    if (mod && mod->rsrc_va != 0u && mod->rsrc_size >= 16u) {
        *out_rsrc_va   = mod->rsrc_va;
        *out_rsrc_size = mod->rsrc_size;
        return true;
    }
    /* Fallback: inspect PE32 headers directly at base */
    if (base < VM_GUARD_END || base >= VM_THUNK_BASE) return false;
    if (vm_r16(base) != 0x5A4Du) return false; /* 'MZ' */
    uint32_t e_lfanew = vm_r32(base + 0x3Cu);
    if (e_lfanew == 0u || e_lfanew > 0x10000u) return false;
    uint32_t pe = base + e_lfanew;
    if (vm_r32(pe) != 0x00004550u) return false; /* 'PE\0\0' */
    uint16_t magic = vm_r16(pe + 24u);
    if (magic != 0x010Bu) return false; /* PE32 */
    uint32_t num_dirs = vm_r32(pe + 24u + 92u);
    if (num_dirs <= 2u) return false;
    uint32_t rsrc_rva  = vm_r32(pe + 24u + 96u + 2u * 8u);
    uint32_t rsrc_size = vm_r32(pe + 24u + 96u + 2u * 8u + 4u);
    if (rsrc_rva == 0u || rsrc_size < 16u) return false;
    *out_rsrc_va   = base + rsrc_rva;
    *out_rsrc_size = rsrc_size;
    return true;
}

typedef struct ResKey {
    bool     is_id;
    uint16_t id;
    uint16_t name_w[256];
    size_t   name_len;
} ResKey;

static bool parse_res_key_a(uint32_t va, ResKey *key) {
    memset(key, 0, sizeof(*key));
    if (va == 0u) return false;
    if ((va >> 16) == 0u) {
        key->is_id = true;
        key->id    = (uint16_t)(va & 0xFFFFu);
        return true;
    }
    const char *s = vm_cstr(va);
    if (s[0] == '#' && isdigit((unsigned char)s[1])) {
        key->is_id = true;
        key->id    = (uint16_t)strtoul(s + 1, NULL, 10);
        return true;
    }
    key->is_id = false;
    key->name_len = w32_utf8_to_utf16(s, -1, key->name_w, 256);
    return true;
}

static bool parse_res_key_w(uint32_t va, ResKey *key) {
    memset(key, 0, sizeof(*key));
    if (va == 0u) return false;
    if ((va >> 16) == 0u) {
        key->is_id = true;
        key->id    = (uint16_t)(va & 0xFFFFu);
        return true;
    }
    const uint16_t *ws = (const uint16_t *)vm_ptr(va);
    if (ws[0] == (uint16_t)'#' && ws[1] >= '0' && ws[1] <= '9') {
        uint32_t v = 0;
        for (size_t i = 1; ws[i] >= '0' && ws[i] <= '9'; i++) {
            v = v * 10u + (uint32_t)(ws[i] - '0');
        }
        key->is_id = true;
        key->id    = (uint16_t)v;
        return true;
    }
    key->is_id = false;
    size_t n = 0;
    while (ws[n] != 0u && n < 255u) {
        key->name_w[n] = ws[n];
        n++;
    }
    key->name_w[n] = 0u;
    key->name_len  = n;
    return true;
}

static uint16_t ascii_upper_u16(uint16_t c) {
    if (c >= 'a' && c <= 'z') return (uint16_t)(c - 'a' + 'A');
    return c;
}

static bool rsrc_dir_find_entry(uint32_t rsrc_va, uint32_t rsrc_size, uint32_t dir_off,
                                const ResKey *key, uint32_t *out_offset_field) {
    if (dir_off + 16u > rsrc_size) return false;
    uint32_t dir_va = rsrc_va + dir_off;
    uint16_t n_named = vm_r16(dir_va + 12u);
    uint16_t n_id    = vm_r16(dir_va + 14u);
    uint32_t total   = (uint32_t)n_named + (uint32_t)n_id;
    if (dir_off + 16u + total * 8u > rsrc_size) return false;

    if (!key) {
        /* Level 3 (Language): pick first entry */
        if (total == 0u) return false;
        *out_offset_field = vm_r32(dir_va + 16u + 4u);
        return true;
    }

    if (key->is_id) {
        for (uint16_t i = 0; i < n_id; i++) {
            uint32_t ent_va = dir_va + 16u + ((uint32_t)n_named + i) * 8u;
            uint32_t name_field = vm_r32(ent_va);
            if ((name_field & 0x80000000u) == 0u && (name_field & 0xFFFFu) == key->id) {
                *out_offset_field = vm_r32(ent_va + 4u);
                return true;
            }
        }
    } else {
        for (uint16_t i = 0; i < n_named; i++) {
            uint32_t ent_va = dir_va + 16u + (uint32_t)i * 8u;
            uint32_t name_field = vm_r32(ent_va);
            if ((name_field & 0x80000000u) == 0u) continue;
            uint32_t str_off = name_field & 0x7FFFFFFFu;
            if (str_off + 2u > rsrc_size) continue;
            uint16_t slen = vm_r16(rsrc_va + str_off);
            if ((size_t)slen != key->name_len) continue;
            if (str_off + 2u + (uint32_t)slen * 2u > rsrc_size) continue;
            bool match = true;
            for (uint16_t j = 0; j < slen; j++) {
                uint16_t c = vm_r16(rsrc_va + str_off + 2u + (uint32_t)j * 2u);
                if (ascii_upper_u16(c) != ascii_upper_u16(key->name_w[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                *out_offset_field = vm_r32(ent_va + 4u);
                return true;
            }
        }
    }
    return false;
}

static uint32_t find_resource_common(uint32_t hModule, const ResKey *name_key, const ResKey *type_key) {
    uint32_t base = hModule ? hModule : VM_EXE_BASE;
    uint32_t rsrc_va = 0u, rsrc_size = 0u;
    if (!get_module_rsrc(base, &rsrc_va, &rsrc_size)) {
        return 0u;
    }

    uint32_t off1 = 0u, off2 = 0u, off3 = 0u;
    /* Level 1: Type */
    if (!rsrc_dir_find_entry(rsrc_va, rsrc_size, 0u, type_key, &off1)) return 0u;
    if ((off1 & 0x80000000u) == 0u) return 0u;

    /* Level 2: Name */
    if (!rsrc_dir_find_entry(rsrc_va, rsrc_size, off1 & 0x7FFFFFFFu, name_key, &off2)) return 0u;
    if ((off2 & 0x80000000u) == 0u) return 0u;

    /* Level 3: Language (first available) */
    if (!rsrc_dir_find_entry(rsrc_va, rsrc_size, off2 & 0x7FFFFFFFu, NULL, &off3)) return 0u;
    if ((off3 & 0x80000000u) != 0u) return 0u;

    uint32_t leaf_off = off3 & 0x7FFFFFFFu;
    if (leaf_off + 16u > rsrc_size) return 0u;

    uint32_t leaf_va   = rsrc_va + leaf_off;
    uint32_t data_rva  = vm_r32(leaf_va + 0u);
    uint32_t data_size = vm_r32(leaf_va + 4u);
    res_cache_record(leaf_va, base + data_rva, data_size);
    return leaf_va;
}

static void k32_FindResourceA(X86Ctx *ctx) {
    uint32_t hModule = vm_arg(ctx, 0);
    uint32_t lpName  = vm_arg(ctx, 1);
    uint32_t lpType  = vm_arg(ctx, 2);

    ResKey name_key, type_key;
    if (!parse_res_key_a(lpName, &name_key) || !parse_res_key_a(lpType, &type_key)) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    uint32_t leaf = find_resource_common(hModule, &name_key, &type_key);
    if (!leaf) {
        vm_set_last_error(ctx, 1814u); /* ERROR_RESOURCE_NAME_NOT_FOUND */
    }
    vm_ret_stdcall(ctx, leaf, 3);
}

static void k32_FindResourceW(X86Ctx *ctx) {
    uint32_t hModule = vm_arg(ctx, 0);
    uint32_t lpName  = vm_arg(ctx, 1);
    uint32_t lpType  = vm_arg(ctx, 2);

    ResKey name_key, type_key;
    if (!parse_res_key_w(lpName, &name_key) || !parse_res_key_w(lpType, &type_key)) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    uint32_t leaf = find_resource_common(hModule, &name_key, &type_key);
    if (!leaf) {
        vm_set_last_error(ctx, 1814u);
    }
    vm_ret_stdcall(ctx, leaf, 3);
}

static void k32_LoadResource(X86Ctx *ctx) {
    uint32_t hModule  = vm_arg(ctx, 0);
    uint32_t hResInfo = vm_arg(ctx, 1);
    if (!hResInfo) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    uint32_t data_va = 0u, data_sz = 0u;
    if (!res_cache_lookup(hResInfo, &data_va, &data_sz) && hResInfo >= VM_GUARD_END) {
        uint32_t base = hModule ? hModule : VM_EXE_BASE;
        uint32_t rva  = vm_r32(hResInfo + 0u);
        uint32_t sz   = vm_r32(hResInfo + 4u);
        res_cache_record(hResInfo, base + rva, sz);
    }
    vm_ret_stdcall(ctx, hResInfo, 2);
}

static void k32_LockResource(X86Ctx *ctx) {
    uint32_t hResData = vm_arg(ctx, 0);
    if (!hResData) {
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    uint32_t data_va = 0u, data_sz = 0u;
    if (res_cache_lookup(hResData, &data_va, &data_sz)) {
        vm_ret_stdcall(ctx, data_va, 1);
        return;
    }
    if (hResData >= VM_GUARD_END) {
        uint32_t rva = vm_r32(hResData);
        vm_ret_stdcall(ctx, VM_EXE_BASE + rva, 1);
        return;
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_SizeofResource(X86Ctx *ctx) {
    /* uint32_t hModule = vm_arg(ctx, 0); */
    uint32_t hResInfo = vm_arg(ctx, 1);
    if (!hResInfo) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    uint32_t data_va = 0u, data_sz = 0u;
    if (res_cache_lookup(hResInfo, &data_va, &data_sz)) {
        vm_ret_stdcall(ctx, data_sz, 2);
        return;
    }
    if (hResInfo >= VM_GUARD_END) {
        vm_ret_stdcall(ctx, vm_r32(hResInfo + 4u), 2);
        return;
    }
    vm_ret_stdcall(ctx, 0u, 2);
}

static void k32_FreeResource(X86Ctx *ctx) {
    /* Win32 FreeResource returns 0 on success */
    vm_ret_stdcall(ctx, 0u, 1);
}

/* =========================================================================
 * 4. Strings, Locale, Version & System (50)
 * ========================================================================= */

static const uint16_t g_cp1252_80_9f[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
};

static uint16_t cp1252_to_u16(uint8_t b) {
    if (b >= 0x80u && b <= 0x9Fu) return g_cp1252_80_9f[b - 0x80u];
    return (uint16_t)b;
}

static uint8_t u16_to_cp1252(uint16_t c, uint8_t def_ch, bool *used_def) {
    if (c < 0x80u || (c >= 0xA0u && c <= 0xFFu)) {
        return (uint8_t)c;
    }
    for (unsigned i = 0; i < 32u; i++) {
        if (g_cp1252_80_9f[i] == c) return (uint8_t)(0x80u + i);
    }
    if (used_def) *used_def = true;
    return def_ch;
}

static void k32_MultiByteToWideChar(X86Ctx *ctx) {
    uint32_t codePage = vm_arg(ctx, 0);
    /* uint32_t dwFlags = vm_arg(ctx, 1); */
    uint32_t src_va   = vm_arg(ctx, 2);
    int32_t  cbMulti  = (int32_t)vm_arg(ctx, 3);
    uint32_t dst_va   = vm_arg(ctx, 4);
    int32_t  cchWide  = (int32_t)vm_arg(ctx, 5);

    if (!src_va || cbMulti == 0 || cchWide < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    const uint8_t *src = (const uint8_t *)vm_ptr(src_va);
    size_t slen = (cbMulti < 0) ? (strlen((const char *)src) + 1u) : (size_t)cbMulti;
    uint16_t *dst = (cchWide > 0 && dst_va) ? (uint16_t *)vm_ptr(dst_va) : NULL;

    size_t out = 0;
    if (codePage == W32_CP_UTF8) {
        size_t i = 0;
        while (i < slen) {
            uint8_t c = src[i];
            uint32_t cp;
            if (c < 0x80u) {
                cp = c;
                i += 1u;
            } else if ((c & 0xE0u) == 0xC0u && i + 1u < slen && (src[i + 1u] & 0xC0u) == 0x80u) {
                cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(src[i + 1u] & 0x3Fu);
                i += 2u;
            } else if ((c & 0xF0u) == 0xE0u && i + 2u < slen &&
                       (src[i + 1u] & 0xC0u) == 0x80u && (src[i + 2u] & 0xC0u) == 0x80u) {
                cp = ((uint32_t)(c & 0x0Fu) << 12) |
                     ((uint32_t)(src[i + 1u] & 0x3Fu) << 6) |
                     (uint32_t)(src[i + 2u] & 0x3Fu);
                i += 3u;
            } else if ((c & 0xF8u) == 0xF0u && i + 3u < slen &&
                       (src[i + 1u] & 0xC0u) == 0x80u &&
                       (src[i + 2u] & 0xC0u) == 0x80u &&
                       (src[i + 3u] & 0xC0u) == 0x80u) {
                cp = ((uint32_t)(c & 0x07u) << 18) |
                     ((uint32_t)(src[i + 1u] & 0x3Fu) << 12) |
                     ((uint32_t)(src[i + 2u] & 0x3Fu) << 6) |
                     (uint32_t)(src[i + 3u] & 0x3Fu);
                i += 4u;
            } else {
                cp = 0xFFFDu;
                i += 1u;
            }

            if (cp >= 0x10000u) {
                cp -= 0x10000u;
                if (dst) {
                    if (out + 2u > (size_t)cchWide) {
                        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
                        vm_ret_stdcall(ctx, 0u, 6);
                        return;
                    }
                    dst[out++] = (uint16_t)(0xD800u | (cp >> 10));
                    dst[out++] = (uint16_t)(0xDC00u | (cp & 0x3FFu));
                } else {
                    out += 2u;
                }
            } else {
                if (dst) {
                    if (out + 1u > (size_t)cchWide) {
                        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
                        vm_ret_stdcall(ctx, 0u, 6);
                        return;
                    }
                    dst[out++] = (uint16_t)cp;
                } else {
                    out += 1u;
                }
            }
        }
    } else {
        /* CP1252 / ACP / Latin-1 single-byte codepage */
        if (dst) {
            if (slen > (size_t)cchWide) {
                vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
                vm_ret_stdcall(ctx, 0u, 6);
                return;
            }
            for (size_t i = 0; i < slen; i++) {
                dst[i] = cp1252_to_u16(src[i]);
            }
        }
        out = slen;
    }
    vm_ret_stdcall(ctx, (uint32_t)out, 6);
}

static void k32_WideCharToMultiByte(X86Ctx *ctx) {
    uint32_t codePage     = vm_arg(ctx, 0);
    /* uint32_t dwFlags   = vm_arg(ctx, 1); */
    uint32_t src_va       = vm_arg(ctx, 2);
    int32_t  cchWide      = (int32_t)vm_arg(ctx, 3);
    uint32_t dst_va       = vm_arg(ctx, 4);
    int32_t  cbMulti      = (int32_t)vm_arg(ctx, 5);
    uint32_t def_ch_va    = vm_arg(ctx, 6);
    uint32_t used_def_va  = vm_arg(ctx, 7);

    if (!src_va || cchWide == 0 || cbMulti < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 8);
        return;
    }

    const uint16_t *src = (const uint16_t *)vm_ptr(src_va);
    size_t slen = (cchWide < 0) ? (w32_wstrlen(src) + 1u) : (size_t)cchWide;
    uint8_t *dst = (cbMulti > 0 && dst_va) ? (uint8_t *)vm_ptr(dst_va) : NULL;
    uint8_t def_ch = def_ch_va ? vm_r8(def_ch_va) : (uint8_t)'?';
    bool used_def = false;

    size_t out = 0;
    if (codePage == W32_CP_UTF8) {
        for (size_t i = 0; i < slen; i++) {
            uint32_t cp = src[i];
            if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1u < slen) {
                uint32_t lo = src[i + 1u];
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    i++;
                }
            }
            uint8_t buf[4];
            size_t nb;
            if (cp < 0x80u) {
                buf[0] = (uint8_t)cp;
                nb = 1u;
            } else if (cp < 0x800u) {
                buf[0] = (uint8_t)(0xC0u | (cp >> 6));
                buf[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
                nb = 2u;
            } else if (cp < 0x10000u) {
                buf[0] = (uint8_t)(0xE0u | (cp >> 12));
                buf[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                buf[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
                nb = 3u;
            } else {
                buf[0] = (uint8_t)(0xF0u | (cp >> 18));
                buf[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
                buf[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                buf[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
                nb = 4u;
            }
            if (dst) {
                if (out + nb > (size_t)cbMulti) {
                    vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
                    vm_ret_stdcall(ctx, 0u, 8);
                    return;
                }
                memcpy(dst + out, buf, nb);
            }
            out += nb;
        }
    } else {
        if (dst && slen > (size_t)cbMulti) {
            vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
            vm_ret_stdcall(ctx, 0u, 8);
            return;
        }
        for (size_t i = 0; i < slen; i++) {
            uint8_t b = u16_to_cp1252(src[i], def_ch, &used_def);
            if (dst) dst[i] = b;
        }
        out = slen;
        if (used_def_va) {
            vm_w32(used_def_va, used_def ? 1u : 0u);
        }
    }

    vm_ret_stdcall(ctx, (uint32_t)out, 8);
}

static void k32_CompareStringA(X86Ctx *ctx) {
    /* uint32_t locale = vm_arg(ctx, 0); */
    uint32_t flags = vm_arg(ctx, 1);
    uint32_t s1_va = vm_arg(ctx, 2);
    int32_t  n1    = (int32_t)vm_arg(ctx, 3);
    uint32_t s2_va = vm_arg(ctx, 4);
    int32_t  n2    = (int32_t)vm_arg(ctx, 5);

    if (!s1_va || !s2_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }
    const unsigned char *s1 = (const unsigned char *)vm_ptr(s1_va);
    const unsigned char *s2 = (const unsigned char *)vm_ptr(s2_va);
    size_t len1 = (n1 < 0) ? strlen((const char *)s1) : (size_t)n1;
    size_t len2 = (n2 < 0) ? strlen((const char *)s2) : (size_t)n2;
    bool nocase = (flags & 0x0001u) != 0u; /* NORM_IGNORECASE */

    size_t m = len1 < len2 ? len1 : len2;
    for (size_t i = 0; i < m; i++) {
        int c1 = nocase ? tolower(s1[i]) : s1[i];
        int c2 = nocase ? tolower(s2[i]) : s2[i];
        if (c1 < c2) { vm_ret_stdcall(ctx, 1u, 6); return; } /* CSTR_LESS_THAN */
        if (c1 > c2) { vm_ret_stdcall(ctx, 3u, 6); return; } /* CSTR_GREATER_THAN */
    }
    if (len1 < len2) vm_ret_stdcall(ctx, 1u, 6);
    else if (len1 > len2) vm_ret_stdcall(ctx, 3u, 6);
    else vm_ret_stdcall(ctx, 2u, 6); /* CSTR_EQUAL */
}

static void k32_CompareStringW(X86Ctx *ctx) {
    /* uint32_t locale = vm_arg(ctx, 0); */
    uint32_t flags = vm_arg(ctx, 1);
    uint32_t s1_va = vm_arg(ctx, 2);
    int32_t  n1    = (int32_t)vm_arg(ctx, 3);
    uint32_t s2_va = vm_arg(ctx, 4);
    int32_t  n2    = (int32_t)vm_arg(ctx, 5);

    if (!s1_va || !s2_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }
    const uint16_t *s1 = (const uint16_t *)vm_ptr(s1_va);
    const uint16_t *s2 = (const uint16_t *)vm_ptr(s2_va);
    size_t len1 = (n1 < 0) ? w32_wstrlen(s1) : (size_t)n1;
    size_t len2 = (n2 < 0) ? w32_wstrlen(s2) : (size_t)n2;
    bool nocase = (flags & 0x0001u) != 0u;

    size_t m = len1 < len2 ? len1 : len2;
    for (size_t i = 0; i < m; i++) {
        uint16_t c1 = s1[i];
        uint16_t c2 = s2[i];
        if (nocase) {
            if (c1 >= 'A' && c1 <= 'Z') c1 = (uint16_t)(c1 - 'A' + 'a');
            if (c2 >= 'A' && c2 <= 'Z') c2 = (uint16_t)(c2 - 'A' + 'a');
        }
        if (c1 < c2) { vm_ret_stdcall(ctx, 1u, 6); return; }
        if (c1 > c2) { vm_ret_stdcall(ctx, 3u, 6); return; }
    }
    if (len1 < len2) vm_ret_stdcall(ctx, 1u, 6);
    else if (len1 > len2) vm_ret_stdcall(ctx, 3u, 6);
    else vm_ret_stdcall(ctx, 2u, 6);
}

static void k32_LCMapStringW(X86Ctx *ctx) {
    /* uint32_t locale = vm_arg(ctx, 0); */
    uint32_t flags  = vm_arg(ctx, 1);
    uint32_t src_va = vm_arg(ctx, 2);
    int32_t  cchSrc = (int32_t)vm_arg(ctx, 3);
    uint32_t dst_va = vm_arg(ctx, 4);
    int32_t  cchDst = (int32_t)vm_arg(ctx, 5);

    if (!src_va || cchSrc == 0 || cchDst < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }
    const uint16_t *src = (const uint16_t *)vm_ptr(src_va);
    size_t slen = (cchSrc < 0) ? (w32_wstrlen(src) + 1u) : (size_t)cchSrc;

    if (flags & 0x00000400u) { /* LCMAP_SORTKEY: output is byte array */
        size_t chars = (cchSrc < 0) ? (slen - 1u) : slen;
        size_t needed = chars * 2u + 1u;
        if (cchDst == 0) {
            vm_ret_stdcall(ctx, (uint32_t)needed, 6);
            return;
        }
        if (!dst_va || (size_t)cchDst < needed) {
            vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
            vm_ret_stdcall(ctx, 0u, 6);
            return;
        }
        uint8_t *dst = (uint8_t *)vm_ptr(dst_va);
        size_t pos = 0;
        bool nocase = (flags & 0x0001u) != 0u;
        for (size_t i = 0; i < chars; i++) {
            uint16_t c = src[i];
            if (nocase && c >= 'A' && c <= 'Z') c = (uint16_t)(c - 'A' + 'a');
            dst[pos++] = (uint8_t)(c >> 8);
            dst[pos++] = (uint8_t)(c & 0xFFu);
        }
        dst[pos++] = 0u;
        vm_ret_stdcall(ctx, (uint32_t)pos, 6);
        return;
    }

    if (cchDst == 0) {
        vm_ret_stdcall(ctx, (uint32_t)slen, 6);
        return;
    }
    if (!dst_va || (size_t)cchDst < slen) {
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }
    uint16_t *dst = (uint16_t *)vm_ptr(dst_va);
    bool to_lower = (flags & 0x00000100u) != 0u; /* LCMAP_LOWERCASE */
    bool to_upper = (flags & 0x00000200u) != 0u; /* LCMAP_UPPERCASE */
    for (size_t i = 0; i < slen; i++) {
        uint16_t c = src[i];
        if (to_lower) {
            if (c >= 'A' && c <= 'Z') c = (uint16_t)(c - 'A' + 'a');
            else if (c >= 0xC0u && c <= 0xDEu && c != 0xD7u) c = (uint16_t)(c + 0x20u);
        } else if (to_upper) {
            if (c >= 'a' && c <= 'z') c = (uint16_t)(c - 'a' + 'A');
            else if (c >= 0xE0u && c <= 0xFEu && c != 0xF7u) c = (uint16_t)(c - 0x20u);
        }
        dst[i] = c;
    }
    vm_ret_stdcall(ctx, (uint32_t)slen, 6);
}

static void k32_GetStringTypeW(X86Ctx *ctx) {
    uint32_t info_type = vm_arg(ctx, 0);
    uint32_t src_va    = vm_arg(ctx, 1);
    int32_t  cchSrc    = (int32_t)vm_arg(ctx, 2);
    uint32_t out_va    = vm_arg(ctx, 3);

    if (!src_va || !out_va || cchSrc == 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    const uint16_t *src = (const uint16_t *)vm_ptr(src_va);
    size_t slen = (cchSrc < 0) ? (w32_wstrlen(src) + 1u) : (size_t)cchSrc;
    uint16_t *out = (uint16_t *)vm_ptr(out_va);

    for (size_t i = 0; i < slen; i++) {
        uint16_t c = src[i];
        uint16_t mask = 0u;
        if (info_type == 1u) { /* CT_CTYPE1 */
            if (c < 0x80u) {
                int ch = (int)c;
                if (isupper(ch))  mask |= 0x0001u | 0x0100u; /* C1_UPPER | C1_ALPHA */
                if (islower(ch))  mask |= 0x0002u | 0x0100u; /* C1_LOWER | C1_ALPHA */
                if (isdigit(ch))  mask |= 0x0004u;           /* C1_DIGIT */
                if (isspace(ch))  mask |= 0x0008u;           /* C1_SPACE */
                if (ispunct(ch))  mask |= 0x0010u;           /* C1_PUNCT */
                if (iscntrl(ch))  mask |= 0x0020u;           /* C1_CNTRL */
                if (ch == ' ' || ch == '\t') mask |= 0x0040u;/* C1_BLANK */
                if (isxdigit(ch)) mask |= 0x0080u;           /* C1_XDIGIT */
            } else if ((c >= 0xC0u && c <= 0xD6u) || (c >= 0xD8u && c <= 0xDEu)) {
                mask |= 0x0001u | 0x0100u;
            } else if ((c >= 0xDFu && c <= 0xF6u) || (c >= 0xF8u && c <= 0xFFu)) {
                mask |= 0x0002u | 0x0100u;
            }
        }
        out[i] = mask;
    }
    vm_ret_stdcall(ctx, 1u, 4);
}

static void k32_lstrcmpiA(X86Ctx *ctx) {
    uint32_t s1_va = vm_arg(ctx, 0);
    uint32_t s2_va = vm_arg(ctx, 1);
    const char *s1 = s1_va ? vm_cstr(s1_va) : "";
    const char *s2 = s2_va ? vm_cstr(s2_va) : "";
    int r = strcasecmp(s1, s2);
    vm_ret_stdcall(ctx, (uint32_t)r, 2);
}

static void k32_IsDBCSLeadByte(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GetACP(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1252u, 0);
}

static void k32_GetOEMCP(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 437u, 0);
}

static void k32_GetCPInfo(X86Ctx *ctx) {
    /* uint32_t cp = vm_arg(ctx, 0); */
    uint32_t info_va = vm_arg(ctx, 1);
    if (!info_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    memset(vm_ptr(info_va), 0, 20u);
    vm_w32(info_va + 0u, 1u);           /* MaxCharSize = 1 */
    vm_w8(info_va + 4u, (uint8_t)'?');  /* DefaultChar[0] = '?' */
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_IsValidCodePage(X86Ctx *ctx) {
    uint32_t cp = vm_arg(ctx, 0);
    uint32_t ok = (cp == 1252u || cp == 437u || cp == 65001u || cp == 65000u || cp == 0u) ? 1u : 0u;
    vm_ret_stdcall(ctx, ok, 1);
}

static void k32_GetUserDefaultLangID(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0x0409u, 0);
}

static void k32_GetUserGeoID(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 244u, 1); /* US */
}

static void k32_GetVersion(X86Ctx *ctx) {
    /* Windows 7 SP1: major=6, minor=1, build=7601 (0x1DB1) */
    vm_ret_stdcall(ctx, 0x1DB10106u, 0);
}

static void k32_GetVersionExA(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (!va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    uint32_t sz = vm_r32(va);
    if (sz < 148u) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    vm_w32(va +  4u, 6u);     /* dwMajorVersion */
    vm_w32(va +  8u, 1u);     /* dwMinorVersion */
    vm_w32(va + 12u, 7601u);  /* dwBuildNumber */
    vm_w32(va + 16u, 2u);     /* dwPlatformId = VER_PLATFORM_WIN32_NT */
    char *csd = (char *)vm_ptr(va + 20u);
    memset(csd, 0, 128u);
    memcpy(csd, "Service Pack 1", 15u);
    if (sz >= 156u) {
        vm_w16(va + 148u, 1u);      /* wServicePackMajor */
        vm_w16(va + 150u, 0u);      /* wServicePackMinor */
        vm_w16(va + 152u, 0x0100u); /* wSuiteMask = VER_SUITE_SINGLEUSERTS */
        vm_w8(va + 154u, 1u);       /* wProductType = VER_NT_WORKSTATION */
        vm_w8(va + 155u, 0u);       /* wReserved */
    }
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_VerSetConditionMask(X86Ctx *ctx) {
    /* ULONGLONG VerSetConditionMask(ULONGLONG [arg0,arg1], DWORD [arg2], BYTE [arg3]) */
    uint64_t mask = (uint64_t)vm_arg(ctx, 0) | ((uint64_t)vm_arg(ctx, 1) << 32);
    uint32_t type = vm_arg(ctx, 2);
    uint64_t cond = (uint64_t)(vm_arg(ctx, 3) & 0x07u);

    for (unsigned bit = 0; bit < 8u; bit++) {
        if (type & (1u << bit)) {
            unsigned shift = bit * 3u;
            mask = (mask & ~(0x07ULL << shift)) | (cond << shift);
        }
    }
    ctx->edx = (uint32_t)(mask >> 32);
    vm_ret_stdcall(ctx, (uint32_t)mask, 4);
}

static void k32_VerifyVersionInfoA(X86Ctx *ctx) {
    /* (lpVersionInfo [0], dwTypeMask [1], dwlConditionMask [2..3]) -> 4 stack slots */
    vm_ret_stdcall(ctx, 1u, 4);
}

static void k32_VerifyVersionInfoW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 4);
}

static void fill_system_info(uint32_t va) {
    if (!va) return;
    int eco = vm_eco_mode();
    vm_w16(va +  0u, 0u);                  /* wProcessorArchitecture = INTEL */
    vm_w16(va +  2u, 0u);                  /* wReserved */
    vm_w32(va +  4u, 4096u);               /* dwPageSize */
    vm_w32(va +  8u, 0x00010000u);         /* lpMinimumApplicationAddress */
    vm_w32(va + 12u, 0x7FFEFFFFu);         /* lpMaximumApplicationAddress */
    vm_w32(va + 16u, eco ? 3u : 15u);      /* dwActiveProcessorMask */
    vm_w32(va + 20u, eco ? 2u : 4u);       /* dwNumberOfProcessors */
    vm_w32(va + 24u, 586u);                /* dwProcessorType */
    vm_w32(va + 28u, 65536u);              /* dwAllocationGranularity */
    vm_w16(va + 32u, 6u);                  /* wProcessorLevel */
    vm_w16(va + 34u, 0x2A07u);             /* wProcessorRevision */
}

static void k32_GetSystemInfo(X86Ctx *ctx) {
    fill_system_info(vm_arg(ctx, 0));
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GetNativeSystemInfo(X86Ctx *ctx) {
    fill_system_info(vm_arg(ctx, 0));
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_IsProcessorFeaturePresent(X86Ctx *ctx) {
    uint32_t feat = vm_arg(ctx, 0);
    uint32_t supported = 0u;
    switch (feat) {
        case 2u:  /* PF_COMPARE_EXCHANGE_DOUBLE */
        case 3u:  /* PF_MMX_INSTRUCTIONS_AVAILABLE */
        case 6u:  /* PF_XMMI_INSTRUCTIONS_AVAILABLE (SSE) */
        case 8u:  /* PF_RDTSC_INSTRUCTION_AVAILABLE */
        case 10u: /* PF_XMMI64_INSTRUCTIONS_AVAILABLE (SSE2) */
        case 12u: /* PF_NX_ENABLED */
        case 13u: /* PF_SSE3_INSTRUCTIONS_AVAILABLE */
        case 14u: /* PF_COMPARE_EXCHANGE128 */
            supported = 1u;
            break;
        default:
            supported = 0u;
            break;
    }
    vm_ret_stdcall(ctx, supported, 1);
}

static void k32_IsDebuggerPresent(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 0);
}

static void k32_IsBadCodePtr(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    vm_ret_stdcall(ctx, (va < VM_GUARD_END) ? 1u : 0u, 1);
}

static void k32_IsBadReadPtr(X86Ctx *ctx) {
    uint32_t va  = vm_arg(ctx, 0);
    uint32_t ucb = vm_arg(ctx, 1);
    if (ucb == 0u) {
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    vm_ret_stdcall(ctx, (va < VM_GUARD_END) ? 1u : 0u, 2);
}

static void k32_IsBadWritePtr(X86Ctx *ctx) {
    uint32_t va  = vm_arg(ctx, 0);
    uint32_t ucb = vm_arg(ctx, 1);
    if (ucb == 0u) {
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    vm_ret_stdcall(ctx, (va < VM_GUARD_END) ? 1u : 0u, 2);
}

static void k32_EncodePointer(X86Ctx *ctx) {
    uint32_t ptr = vm_arg(ctx, 0);
    vm_ret_stdcall(ctx, ptr ^ 0xA55A5AA5u, 1);
}

static void k32_DecodePointer(X86Ctx *ctx) {
    uint32_t ptr = vm_arg(ctx, 0);
    vm_ret_stdcall(ctx, ptr ^ 0xA55A5AA5u, 1);
}

static void k32_GetLastError(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, vm_get_last_error(ctx), 0);
}

static void k32_SetLastError(X86Ctx *ctx) {
    vm_set_last_error(ctx, vm_arg(ctx, 0));
    vm_ret_stdcall(ctx, 0u, 1);
}

/* ---- Command line, startup info, and environment table ---- */
static uint32_t g_cmdline_a_va = 0u;
static uint32_t g_cmdline_w_va = 0u;
static uint32_t g_env_w_va     = 0u;

#define MAX_ENV_VARS 64

typedef struct EnvEntry {
    char name[128];
    char val[512];
} EnvEntry;

static pthread_mutex_t g_env_lock = PTHREAD_MUTEX_INITIALIZER;
static EnvEntry        g_env_vars[MAX_ENV_VARS];
static int             g_env_count = 0;

static void env_set_locked(const char *name, const char *val) {
    for (int i = 0; i < g_env_count; i++) {
        if (strcasecmp(g_env_vars[i].name, name) == 0) {
            if (!val) {
                /* Delete entry */
                g_env_vars[i] = g_env_vars[--g_env_count];
            } else {
                snprintf(g_env_vars[i].val, sizeof(g_env_vars[i].val), "%s", val);
            }
            return;
        }
    }
    if (val && g_env_count < MAX_ENV_VARS) {
        snprintf(g_env_vars[g_env_count].name, sizeof(g_env_vars[g_env_count].name), "%s", name);
        snprintf(g_env_vars[g_env_count].val,  sizeof(g_env_vars[g_env_count].val),  "%s", val);
        g_env_count++;
    }
}

static const char *env_get_locked(const char *name) {
    for (int i = 0; i < g_env_count; i++) {
        if (strcasecmp(g_env_vars[i].name, name) == 0) {
            return g_env_vars[i].val;
        }
    }
    return NULL;
}

static void k32_GetCommandLineA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, g_cmdline_a_va, 0);
}

static void k32_GetCommandLineW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, g_cmdline_w_va, 0);
}

static void k32_GetStartupInfoW(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    if (va) {
        memset(vm_ptr(va), 0, 68u);
        vm_w32(va + 0u, 68u); /* cb */
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GetEnvironmentStringsW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, g_env_w_va, 0);
}

static void k32_FreeEnvironmentStringsW(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_ExpandEnvironmentStringsA(X86Ctx *ctx) {
    uint32_t src_va = vm_arg(ctx, 0);
    uint32_t dst_va = vm_arg(ctx, 1);
    uint32_t nSize  = vm_arg(ctx, 2);

    if (!src_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    const char *src = vm_cstr(src_va);
    char expanded[2048];
    size_t out = 0;

    pthread_mutex_lock(&g_env_lock);
    for (size_t i = 0; src[i] != '\0'; ) {
        if (src[i] == '%') {
            const char *end = strchr(src + i + 1, '%');
            if (end && end > src + i + 1 && (size_t)(end - (src + i + 1)) < 128u) {
                char var[128];
                size_t vlen = (size_t)(end - (src + i + 1));
                memcpy(var, src + i + 1, vlen);
                var[vlen] = '\0';
                const char *val = env_get_locked(var);
                if (val) {
                    size_t rlen = strlen(val);
                    if (out + rlen < sizeof(expanded) - 1u) {
                        memcpy(expanded + out, val, rlen);
                        out += rlen;
                    }
                    i = (size_t)(end - src) + 1u;
                    continue;
                }
            }
        }
        if (out + 1u < sizeof(expanded)) {
            expanded[out++] = src[i];
        }
        i++;
    }
    pthread_mutex_unlock(&g_env_lock);
    expanded[out] = '\0';

    uint32_t needed = (uint32_t)(out + 1u);
    if (dst_va && nSize >= needed) {
        memcpy(vm_ptr(dst_va), expanded, needed);
    } else if (dst_va && nSize > 0u) {
        memcpy(vm_ptr(dst_va), expanded, nSize - 1u);
        vm_w8(dst_va + nSize - 1u, 0u);
    }
    vm_ret_stdcall(ctx, needed, 3);
}

static void k32_SetEnvironmentVariableA(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    uint32_t val_va  = vm_arg(ctx, 1);
    if (!name_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    const char *name = vm_cstr(name_va);
    const char *val  = val_va ? vm_cstr(val_va) : NULL;
    pthread_mutex_lock(&g_env_lock);
    env_set_locked(name, val);
    pthread_mutex_unlock(&g_env_lock);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_FormatMessageA(X86Ctx *ctx) {
    uint32_t dwFlags  = vm_arg(ctx, 0);
    uint32_t lpSource = vm_arg(ctx, 1);
    uint32_t dwMsgId  = vm_arg(ctx, 2);
    /* uint32_t dwLangId = vm_arg(ctx, 3); */
    uint32_t lpBuffer = vm_arg(ctx, 4);
    uint32_t nSize    = vm_arg(ctx, 5);
    /* uint32_t args     = vm_arg(ctx, 6); */

    if (!lpBuffer) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 7);
        return;
    }

    char msg[256];
    if ((dwFlags & 0x0400u) && lpSource) { /* FORMAT_MESSAGE_FROM_STRING */
        snprintf(msg, sizeof(msg), "%s", vm_cstr(lpSource));
    } else {
        snprintf(msg, sizeof(msg), "Win32 error %u\r\n", dwMsgId);
    }

    size_t len = strlen(msg);
    if (dwFlags & 0x0100u) { /* FORMAT_MESSAGE_ALLOCATE_BUFFER */
        uint32_t alloc_sz = (uint32_t)(len + 1u);
        if (alloc_sz < nSize) alloc_sz = nSize;
        uint32_t buf_va = vm_heap_alloc(alloc_sz, true);
        if (!buf_va) {
            vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
            vm_ret_stdcall(ctx, 0u, 7);
            return;
        }
        memcpy(vm_ptr(buf_va), msg, len + 1u);
        vm_w32(lpBuffer, buf_va);
        vm_ret_stdcall(ctx, (uint32_t)len, 7);
        return;
    }

    if (nSize == 0u) {
        vm_set_last_error(ctx, W32_ERROR_INSUFFICIENT_BUFFER);
        vm_ret_stdcall(ctx, 0u, 7);
        return;
    }
    size_t copy = len < (size_t)(nSize - 1u) ? len : (size_t)(nSize - 1u);
    memcpy(vm_ptr(lpBuffer), msg, copy);
    vm_w8(lpBuffer + (uint32_t)copy, 0u);
    vm_ret_stdcall(ctx, (uint32_t)copy, 7);
}

static void k32_OutputDebugStringA(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    if (s_va) {
        VM_TRACE("[ODS] %s", vm_cstr(s_va));
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_ExitProcess(X86Ctx *ctx) {
    uint32_t code = vm_arg(ctx, 0);
    VM_LOG("[kernel32] ExitProcess(%u)", code);
    exit((int)code);
}

static void k32_TerminateProcess(X86Ctx *ctx) {
    uint32_t hProc = vm_arg(ctx, 0);
    uint32_t code  = vm_arg(ctx, 1);
    if (hProc == 0xFFFFFFFFu) {
        uint32_t ret_va = vm_r32(ctx->esp);
        VM_LOG("[kernel32] TerminateProcess(self, 0x%08x) tid=0x%x ret=0x%08x esp=0x%08x ebp=0x%08x",
               code, ctx->tid, ret_va, ctx->esp, ctx->ebp);
        uint32_t bp = ctx->ebp;
        for (int f = 0; f < 10 && bp >= VM_STACK_REGION && bp < VM_STACK_REGION + VM_MAX_THREADS * VM_STACK_STRIDE - 8u; f++) {
            uint32_t next_bp = vm_r32(bp);
            uint32_t f_ret   = vm_r32(bp + 4u);
            VM_LOG("  frame[%d] bp=0x%08x ret=0x%08x", f, bp, f_ret);
            if (next_bp <= bp || next_bp - bp > 0x100000u) break;
            bp = next_bp;
        }
        VM_LOG("  stack[0..7]: %08x %08x %08x %08x %08x %08x %08x %08x",
               vm_r32(ctx->esp + 0u),  vm_r32(ctx->esp + 4u),
               vm_r32(ctx->esp + 8u),  vm_r32(ctx->esp + 12u),
               vm_r32(ctx->esp + 16u), vm_r32(ctx->esp + 20u),
               vm_r32(ctx->esp + 24u), vm_r32(ctx->esp + 28u));
        fflush(stderr);
        _Exit((int)code);
    }
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_RaiseException(X86Ctx *ctx) {
    uint32_t code  = vm_arg(ctx, 0);
    uint32_t flags = vm_arg(ctx, 1);
    uint32_t nargs = vm_arg(ctx, 2);
    if (code != 0x406D1388u) {
        VM_LOG("[kernel32] RaiseException(code=0x%08x, flags=0x%x, nargs=%u)", code, flags, nargs);
    }
    vm_ret_stdcall(ctx, 0u, 4);
}

static void k32_RtlUnwind(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 4);
}

static void k32_RtlCaptureStackBackTrace(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 4);
}

static uint32_t g_unhandled_exc_filter = 0u;

static void k32_SetUnhandledExceptionFilter(X86Ctx *ctx) {
    uint32_t fn = vm_arg(ctx, 0);
    uint32_t prev = __atomic_exchange_n(&g_unhandled_exc_filter, fn, __ATOMIC_SEQ_CST);
    vm_ret_stdcall(ctx, prev, 1);
}

static void k32_UnhandledExceptionFilter(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1); /* EXCEPTION_EXECUTE_HANDLER */
}

static void k32_SetHandleCount(X86Ctx *ctx) {
    uint32_t n = vm_arg(ctx, 0);
    vm_ret_stdcall(ctx, n, 1);
}

static void k32_CreateProcessA(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_ACCESS_DENIED);
    vm_ret_stdcall(ctx, 0u, 10);
}

static void k32_CreateProcessW(X86Ctx *ctx) {
    vm_set_last_error(ctx, W32_ERROR_ACCESS_DENIED);
    vm_ret_stdcall(ctx, 0u, 10);
}

static void k32_GetExitCodeProcess(X86Ctx *ctx) {
    /* uint32_t hProcess = vm_arg(ctx, 0); */
    uint32_t out_va = vm_arg(ctx, 1);
    if (out_va) {
        vm_w32(out_va, 0u);
    }
    vm_ret_stdcall(ctx, 1u, 2);
}

/* =========================================================================
 * Export table (86 kernel32.dll symbols)
 * ========================================================================= */

static const Win32Export g_kernel_sys_exports[] = {
    /* Memory (12) */
    { "kernel32.dll", "VirtualAlloc",               k32_VirtualAlloc },
    { "kernel32.dll", "VirtualFree",                k32_VirtualFree },
    { "kernel32.dll", "HeapCreate",                 k32_HeapCreate },
    { "kernel32.dll", "HeapDestroy",                k32_HeapDestroy },
    { "kernel32.dll", "GetProcessHeap",             k32_GetProcessHeap },
    { "kernel32.dll", "HeapAlloc",                  k32_HeapAlloc },
    { "kernel32.dll", "HeapReAlloc",                k32_HeapReAlloc },
    { "kernel32.dll", "HeapFree",                   k32_HeapFree },
    { "kernel32.dll", "HeapSize",                   k32_HeapSize },
    { "kernel32.dll", "HeapSetInformation",         k32_HeapSetInformation },
    { "kernel32.dll", "LocalFree",                  k32_LocalFree },
    { "kernel32.dll", "GlobalMemoryStatus",         k32_GlobalMemoryStatus },

    /* Time (9) */
    { "kernel32.dll", "QueryPerformanceCounter",    k32_QueryPerformanceCounter },
    { "kernel32.dll", "QueryPerformanceFrequency",  k32_QueryPerformanceFrequency },
    { "kernel32.dll", "GetTickCount",               k32_GetTickCount },
    { "kernel32.dll", "GetSystemTime",              k32_GetSystemTime },
    { "kernel32.dll", "GetLocalTime",               k32_GetLocalTime },
    { "kernel32.dll", "GetSystemTimeAsFileTime",    k32_GetSystemTimeAsFileTime },
    { "kernel32.dll", "SystemTimeToFileTime",       k32_SystemTimeToFileTime },
    { "kernel32.dll", "FileTimeToLocalFileTime",    k32_FileTimeToLocalFileTime },
    { "kernel32.dll", "FileTimeToSystemTime",       k32_FileTimeToSystemTime },

    /* Modules & PE .rsrc Resources (15) */
    { "kernel32.dll", "GetModuleHandleA",           k32_GetModuleHandleA },
    { "kernel32.dll", "GetModuleHandleW",           k32_GetModuleHandleW },
    { "kernel32.dll", "GetModuleFileNameA",         k32_GetModuleFileNameA },
    { "kernel32.dll", "GetModuleFileNameW",         k32_GetModuleFileNameW },
    { "kernel32.dll", "LoadLibraryA",               k32_LoadLibraryA },
    { "kernel32.dll", "LoadLibraryW",               k32_LoadLibraryW },
    { "kernel32.dll", "FreeLibrary",                k32_FreeLibrary },
    { "kernel32.dll", "DisableThreadLibraryCalls",  k32_DisableThreadLibraryCalls },
    { "kernel32.dll", "GetProcAddress",             k32_GetProcAddress },
    { "kernel32.dll", "FindResourceA",              k32_FindResourceA },
    { "kernel32.dll", "FindResourceW",              k32_FindResourceW },
    { "kernel32.dll", "LoadResource",               k32_LoadResource },
    { "kernel32.dll", "LockResource",               k32_LockResource },
    { "kernel32.dll", "SizeofResource",             k32_SizeofResource },
    { "kernel32.dll", "FreeResource",               k32_FreeResource },

    /* Strings, Locale, Version & System (50) */
    { "kernel32.dll", "MultiByteToWideChar",        k32_MultiByteToWideChar },
    { "kernel32.dll", "WideCharToMultiByte",        k32_WideCharToMultiByte },
    { "kernel32.dll", "CompareStringA",             k32_CompareStringA },
    { "kernel32.dll", "CompareStringW",             k32_CompareStringW },
    { "kernel32.dll", "LCMapStringW",               k32_LCMapStringW },
    { "kernel32.dll", "GetStringTypeW",             k32_GetStringTypeW },
    { "kernel32.dll", "lstrcmpiA",                  k32_lstrcmpiA },
    { "kernel32.dll", "IsDBCSLeadByte",             k32_IsDBCSLeadByte },
    { "kernel32.dll", "GetACP",                     k32_GetACP },
    { "kernel32.dll", "GetOEMCP",                   k32_GetOEMCP },
    { "kernel32.dll", "GetCPInfo",                  k32_GetCPInfo },
    { "kernel32.dll", "IsValidCodePage",            k32_IsValidCodePage },
    { "kernel32.dll", "GetUserDefaultLangID",       k32_GetUserDefaultLangID },
    { "kernel32.dll", "GetUserGeoID",               k32_GetUserGeoID },
    { "kernel32.dll", "GetVersion",                 k32_GetVersion },
    { "kernel32.dll", "GetVersionExA",              k32_GetVersionExA },
    { "kernel32.dll", "VerSetConditionMask",        k32_VerSetConditionMask },
    { "kernel32.dll", "VerifyVersionInfoA",         k32_VerifyVersionInfoA },
    { "kernel32.dll", "VerifyVersionInfoW",         k32_VerifyVersionInfoW },
    { "kernel32.dll", "GetSystemInfo",              k32_GetSystemInfo },
    { "kernel32.dll", "GetNativeSystemInfo",        k32_GetNativeSystemInfo },
    { "kernel32.dll", "IsProcessorFeaturePresent",  k32_IsProcessorFeaturePresent },
    { "kernel32.dll", "IsDebuggerPresent",          k32_IsDebuggerPresent },
    { "kernel32.dll", "IsBadCodePtr",               k32_IsBadCodePtr },
    { "kernel32.dll", "IsBadReadPtr",               k32_IsBadReadPtr },
    { "kernel32.dll", "IsBadWritePtr",              k32_IsBadWritePtr },
    { "kernel32.dll", "EncodePointer",              k32_EncodePointer },
    { "kernel32.dll", "DecodePointer",              k32_DecodePointer },
    { "kernel32.dll", "GetLastError",               k32_GetLastError },
    { "kernel32.dll", "SetLastError",               k32_SetLastError },
    { "kernel32.dll", "GetCommandLineA",            k32_GetCommandLineA },
    { "kernel32.dll", "GetCommandLineW",            k32_GetCommandLineW },
    { "kernel32.dll", "GetStartupInfoW",            k32_GetStartupInfoW },
    { "kernel32.dll", "GetEnvironmentStringsW",     k32_GetEnvironmentStringsW },
    { "kernel32.dll", "FreeEnvironmentStringsW",    k32_FreeEnvironmentStringsW },
    { "kernel32.dll", "ExpandEnvironmentStringsA",  k32_ExpandEnvironmentStringsA },
    { "kernel32.dll", "SetEnvironmentVariableA",    k32_SetEnvironmentVariableA },
    { "kernel32.dll", "FormatMessageA",             k32_FormatMessageA },
    { "kernel32.dll", "OutputDebugStringA",         k32_OutputDebugStringA },
    { "kernel32.dll", "ExitProcess",                k32_ExitProcess },
    { "kernel32.dll", "TerminateProcess",           k32_TerminateProcess },
    { "kernel32.dll", "RaiseException",             k32_RaiseException },
    { "kernel32.dll", "RtlUnwind",                  k32_RtlUnwind },
    { "kernel32.dll", "RtlCaptureStackBackTrace",   k32_RtlCaptureStackBackTrace },
    { "kernel32.dll", "SetUnhandledExceptionFilter",k32_SetUnhandledExceptionFilter },
    { "kernel32.dll", "UnhandledExceptionFilter",   k32_UnhandledExceptionFilter },
    { "kernel32.dll", "SetHandleCount",             k32_SetHandleCount },
    { "kernel32.dll", "CreateProcessA",             k32_CreateProcessA },
    { "kernel32.dll", "CreateProcessW",             k32_CreateProcessW },
    { "kernel32.dll", "GetExitCodeProcess",         k32_GetExitCodeProcess },

    { NULL, NULL, NULL }
};

void win32_init_kernel_sys(void) {
    /* Allocate guest command-line & environment blocks once */
    if (!g_cmdline_a_va) {
        static const char k_cmdline[] = "\"C:\\LEGOBatman3\\LEGOBatman3.exe\"";
        g_cmdline_a_va = vm_misc_alloc((uint32_t)sizeof(k_cmdline), 4u);
        memcpy(vm_ptr(g_cmdline_a_va), k_cmdline, sizeof(k_cmdline));

        uint32_t wlen = (uint32_t)sizeof(k_cmdline);
        g_cmdline_w_va = vm_misc_alloc(wlen * 2u, 4u);
        w32_write_wstr(g_cmdline_w_va, wlen, k_cmdline);
    }

    if (!g_env_w_va) {
        static const char *const k_env_lines[] = {
            "PATH=C:\\LEGOBatman3",
            "TEMP=C:\\Temp",
            "TMP=C:\\Temp",
            "SYSTEMROOT=C:\\Windows",
            "WINDIR=C:\\Windows",
            "USERPROFILE=C:\\Users\\Player",
            "APPDATA=C:\\Users\\Player\\AppData\\Roaming",
            "LOCALAPPDATA=C:\\Users\\Player\\AppData\\Local"
        };
        size_t total_u16 = 1u; /* trailing extra NUL */
        for (size_t i = 0; i < sizeof(k_env_lines) / sizeof(k_env_lines[0]); i++) {
            total_u16 += strlen(k_env_lines[i]) + 1u;
        }
        g_env_w_va = vm_misc_alloc((uint32_t)(total_u16 * 2u), 4u);
        uint16_t *p = (uint16_t *)vm_ptr(g_env_w_va);
        for (size_t i = 0; i < sizeof(k_env_lines) / sizeof(k_env_lines[0]); i++) {
            const char *s = k_env_lines[i];
            while (*s) *p++ = (uint16_t)(unsigned char)*s++;
            *p++ = 0u;
        }
        *p = 0u;

        pthread_mutex_lock(&g_env_lock);
        env_set_locked("PATH", "C:\\LEGOBatman3");
        env_set_locked("TEMP", "C:\\Temp");
        env_set_locked("TMP", "C:\\Temp");
        env_set_locked("SYSTEMROOT", "C:\\Windows");
        env_set_locked("WINDIR", "C:\\Windows");
        env_set_locked("USERPROFILE", "C:\\Users\\Player");
        env_set_locked("APPDATA", "C:\\Users\\Player\\AppData\\Roaming");
        env_set_locked("LOCALAPPDATA", "C:\\Users\\Player\\AppData\\Local");
        pthread_mutex_unlock(&g_env_lock);
    }

    win32_register_exports(g_kernel_sys_exports);
}
