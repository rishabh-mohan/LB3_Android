/*
 * Clean-room Win32 export registry, COM 32-bit vtable/object allocator,
 * UTF-16/UTF-8 helpers, and dynamic fallback stub generator.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Export registry hash table ---- */
#define REG_BUCKETS 2048u
#define REG_MASK    (REG_BUCKETS - 1u)

typedef struct RegEntry {
    char            *dll_norm;   /* lowercase dll name without trailing .dll */
    char            *symbol;     /* original symbol name */
    uint32_t         guest_va;   /* thunk VA (function) or data VA (data export) */
    bool             is_data;
    struct RegEntry *next;
} RegEntry;

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static RegEntry       *g_reg_buckets[REG_BUCKETS];
static bool            g_reg_initialized = false;

static void normalize_dll_name(const char *dll, char *out, size_t out_cap) {
    if (!dll || out_cap == 0) {
        if (out_cap) out[0] = '\0';
        return;
    }
    /* Strip any path prefix */
    const char *base = dll;
    for (const char *p = dll; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    size_t n = 0;
    while (base[n] && n + 1 < out_cap) {
        out[n] = (char)tolower((unsigned char)base[n]);
        n++;
    }
    out[n] = '\0';
    if (n > 4 && strcmp(out + n - 4, ".dll") == 0) {
        out[n - 4] = '\0';
    }
}

static uint32_t hash_dll_sym_ci(const char *dll_norm, const char *sym) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)dll_norm; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    h ^= (uint32_t)'!';
    h *= 16777619u;
    for (const unsigned char *p = (const unsigned char *)sym; *p; p++) {
        h ^= (uint32_t)tolower(*p);
        h *= 16777619u;
    }
    return h;
}

static int str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static char *dup_label(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    char *buf = (char *)malloc(la + 1 + lb + 1);
    if (!buf) return NULL;
    memcpy(buf, a, la);
    buf[la] = '!';
    memcpy(buf + la + 1, b, lb + 1);
    return buf;
}

void win32_registry_init(void) {
    pthread_mutex_lock(&g_reg_lock);
    if (!g_reg_initialized) {
        memset(g_reg_buckets, 0, sizeof(g_reg_buckets));
        g_reg_initialized = true;
    }
    pthread_mutex_unlock(&g_reg_lock);
}

static void registry_put_locked(const char *dll, const char *symbol,
                                uint32_t guest_va, bool is_data) {
    char dll_norm[128];
    normalize_dll_name(dll, dll_norm, sizeof(dll_norm));
    uint32_t b = hash_dll_sym_ci(dll_norm, symbol) & REG_MASK;

    for (RegEntry *e = g_reg_buckets[b]; e; e = e->next) {
        if (strcmp(e->dll_norm, dll_norm) == 0 && strcmp(e->symbol, symbol) == 0) {
            e->guest_va = guest_va;
            e->is_data  = is_data;
            return;
        }
    }

    RegEntry *ne = (RegEntry *)calloc(1, sizeof(RegEntry));
    if (!ne) vm_panic("win32_registry: out of memory");
    ne->dll_norm = strdup(dll_norm);
    ne->symbol   = strdup(symbol);
    ne->guest_va = guest_va;
    ne->is_data  = is_data;
    ne->next     = g_reg_buckets[b];
    g_reg_buckets[b] = ne;
}

void win32_register_exports(const Win32Export *list) {
    if (!list) return;
    pthread_mutex_lock(&g_reg_lock);
    g_reg_initialized = true;
    for (const Win32Export *it = list; it->dll && it->symbol; it++) {
        if (!it->fn) continue;
        char *label = dup_label(it->dll, it->symbol);
        uint32_t thunk_va = vm_register_thunk(it->fn, label ? label : it->symbol);
        registry_put_locked(it->dll, it->symbol, thunk_va, false);
    }
    pthread_mutex_unlock(&g_reg_lock);
}

void win32_register_data_export(const char *dll, const char *symbol, uint32_t guest_va) {
    if (!dll || !symbol) return;
    pthread_mutex_lock(&g_reg_lock);
    g_reg_initialized = true;
    registry_put_locked(dll, symbol, guest_va, true);
    pthread_mutex_unlock(&g_reg_lock);
}

static uint32_t registry_lookup_locked(const char *dll, const char *symbol) {
    if (!dll || !symbol) return 0;
    char dll_norm[128];
    normalize_dll_name(dll, dll_norm, sizeof(dll_norm));
    uint32_t b = hash_dll_sym_ci(dll_norm, symbol) & REG_MASK;

    /* Exact symbol match first (preserves C++ mangled case sensitivity) */
    for (RegEntry *e = g_reg_buckets[b]; e; e = e->next) {
        if (strcmp(e->dll_norm, dll_norm) == 0 && strcmp(e->symbol, symbol) == 0) {
            return e->guest_va;
        }
    }
    /* Case-insensitive symbol fallback */
    for (RegEntry *e = g_reg_buckets[b]; e; e = e->next) {
        if (strcmp(e->dll_norm, dll_norm) == 0 && str_eq_ci(e->symbol, symbol)) {
            return e->guest_va;
        }
    }
    return 0;
}

uint32_t win32_resolve_import_opt(const char *dll, const char *symbol) {
    pthread_mutex_lock(&g_reg_lock);
    uint32_t va = registry_lookup_locked(dll, symbol);
    pthread_mutex_unlock(&g_reg_lock);
    return va;
}

/* ---- Dynamic fallback stub pool ---- */
#define MAX_FALLBACK_STUBS 256

typedef struct FallbackStubInfo {
    char     label[160];
    uint32_t thunk_va;
    uint32_t hit_count;
} FallbackStubInfo;

static FallbackStubInfo g_fallback_stubs[MAX_FALLBACK_STUBS];
static int              g_fallback_count = 0;

static void fallback_stub_dispatch(X86Ctx *ctx, int idx) {
    if (idx >= 0 && idx < g_fallback_count) {
        uint32_t hits = __atomic_add_fetch(&g_fallback_stubs[idx].hit_count, 1u, __ATOMIC_RELAXED);
        if (hits <= 3u) {
            VM_LOG("[win32] UNIMPLEMENTED fallback stub called: %s (hit #%u, ret=0x%08x)",
                   g_fallback_stubs[idx].label, hits, vm_r32(ctx->esp));
        }
    }
    /* Return 0 cleanly (cdecl-safe: pop only return address) */
    vm_ret_cdecl(ctx, 0u);
}

#define DEF_FB_1(hi, lo)  static void fb_thunk_##hi##lo(X86Ctx *ctx) { fallback_stub_dispatch(ctx, 0x##hi##lo); }
#define DEF_FB_16(hi) \
    DEF_FB_1(hi,0) DEF_FB_1(hi,1) DEF_FB_1(hi,2) DEF_FB_1(hi,3) \
    DEF_FB_1(hi,4) DEF_FB_1(hi,5) DEF_FB_1(hi,6) DEF_FB_1(hi,7) \
    DEF_FB_1(hi,8) DEF_FB_1(hi,9) DEF_FB_1(hi,a) DEF_FB_1(hi,b) \
    DEF_FB_1(hi,c) DEF_FB_1(hi,d) DEF_FB_1(hi,e) DEF_FB_1(hi,f)

DEF_FB_16(0) DEF_FB_16(1) DEF_FB_16(2) DEF_FB_16(3)
DEF_FB_16(4) DEF_FB_16(5) DEF_FB_16(6) DEF_FB_16(7)
DEF_FB_16(8) DEF_FB_16(9) DEF_FB_16(a) DEF_FB_16(b)
DEF_FB_16(c) DEF_FB_16(d) DEF_FB_16(e) DEF_FB_16(f)

#define REF_FB_1(hi, lo)  fb_thunk_##hi##lo,
#define REF_FB_16(hi) \
    REF_FB_1(hi,0) REF_FB_1(hi,1) REF_FB_1(hi,2) REF_FB_1(hi,3) \
    REF_FB_1(hi,4) REF_FB_1(hi,5) REF_FB_1(hi,6) REF_FB_1(hi,7) \
    REF_FB_1(hi,8) REF_FB_1(hi,9) REF_FB_1(hi,a) REF_FB_1(hi,b) \
    REF_FB_1(hi,c) REF_FB_1(hi,d) REF_FB_1(hi,e) REF_FB_1(hi,f)

static const HostThunkFn g_fb_thunks[MAX_FALLBACK_STUBS] = {
    REF_FB_16(0) REF_FB_16(1) REF_FB_16(2) REF_FB_16(3)
    REF_FB_16(4) REF_FB_16(5) REF_FB_16(6) REF_FB_16(7)
    REF_FB_16(8) REF_FB_16(9) REF_FB_16(a) REF_FB_16(b)
    REF_FB_16(c) REF_FB_16(d) REF_FB_16(e) REF_FB_16(f)
};

static void fb_thunk_overflow(X86Ctx *ctx) {
    static uint32_t hits = 0;
    if (++hits <= 5u) {
        VM_LOG("[win32] UNIMPLEMENTED overflow fallback stub called (ret=0x%08x)", vm_r32(ctx->esp));
    }
    vm_ret_cdecl(ctx, 0u);
}

static uint32_t g_fb_overflow_va = 0;

uint32_t w32_make_fallback_stub(const char *dll, const char *symbol) {
    pthread_mutex_lock(&g_reg_lock);
    uint32_t existing = registry_lookup_locked(dll, symbol);
    if (existing) {
        pthread_mutex_unlock(&g_reg_lock);
        return existing;
    }

    uint32_t va = 0;
    if (g_fallback_count < MAX_FALLBACK_STUBS) {
        int idx = g_fallback_count++;
        snprintf(g_fallback_stubs[idx].label, sizeof(g_fallback_stubs[idx].label),
                 "%s!%s", dll ? dll : "?", symbol ? symbol : "?");
        g_fallback_stubs[idx].hit_count = 0;
        va = vm_register_thunk(g_fb_thunks[idx], g_fallback_stubs[idx].label);
        g_fallback_stubs[idx].thunk_va = va;
        VM_LOG("[win32] created fallback stub for %s -> 0x%08x",
               g_fallback_stubs[idx].label, va);
    } else {
        if (!g_fb_overflow_va) {
            g_fb_overflow_va = vm_register_thunk(fb_thunk_overflow, "win32!fallback_overflow");
        }
        va = g_fb_overflow_va;
        VM_LOG("[win32] fallback stub pool full for %s!%s -> overflow 0x%08x",
               dll ? dll : "?", symbol ? symbol : "?", va);
    }
    if (dll && symbol) {
        registry_put_locked(dll, symbol, va, false);
    }
    pthread_mutex_unlock(&g_reg_lock);
    return va;
}

uint32_t win32_resolve_import(const char *dll, const char *symbol) {
    uint32_t va = win32_resolve_import_opt(dll, symbol);
    if (va) return va;
    return w32_make_fallback_stub(dll, symbol);
}

/* ---- 32-bit COM vtable & object allocator in VM_COM_BASE ---- */
#define VM_COM_LIMIT 0xFFE00000u  /* 14 MiB dedicated COM arena inside 0xFF000000..0xFFFFFFFF */

static pthread_mutex_t g_com_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_com_bump = VM_COM_BASE;

static uint32_t com_arena_alloc(uint32_t bytes) {
    uint32_t aligned = (bytes + 15u) & ~15u;
    if (aligned == 0) aligned = 16u;

    pthread_mutex_lock(&g_com_lock);
    if (g_com_bump + aligned <= VM_COM_LIMIT && g_com_bump + aligned > g_com_bump) {
        uint32_t va = g_com_bump;
        g_com_bump += aligned;
        pthread_mutex_unlock(&g_com_lock);
        memset(vm_ptr(va), 0, aligned);
        return va;
    }
    pthread_mutex_unlock(&g_com_lock);

    /* Fallback to guest heap if static COM pool is exhausted */
    return vm_heap_alloc(aligned, true);
}

uint32_t com_alloc_vtable(int method_count, HostThunkFn *methods, const char *prefix) {
    if (method_count <= 0 || !methods) return 0;
    uint32_t vtbl_va = com_arena_alloc((uint32_t)method_count * 4u);
    if (!vtbl_va) return 0;

    const char *pfx = prefix ? prefix : "COM";
    for (int i = 0; i < method_count; i++) {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "%s::m%d", pfx, i);
        char *label = strdup(tmp);
        uint32_t thunk_va = methods[i]
            ? vm_register_thunk(methods[i], label ? label : pfx)
            : 0u;
        vm_w32(vtbl_va + (uint32_t)i * 4u, thunk_va);
    }
    return vtbl_va;
}

uint32_t com_alloc_object(uint32_t vtable_va, uint32_t extra_bytes) {
    uint32_t obj_va = com_arena_alloc(4u + extra_bytes);
    if (!obj_va) return 0;
    vm_w32(obj_va, vtable_va);
    return obj_va;
}

/* ---- UTF-16 <-> UTF-8 conversion helpers ---- */
size_t w32_wstrlen(const uint16_t *ws) {
    if (!ws) return 0;
    size_t n = 0;
    while (ws[n] != 0) n++;
    return n;
}

size_t w32_utf16_to_utf8(const uint16_t *src, int src_len, char *dst, size_t dst_cap) {
    if (!src) {
        if (dst && dst_cap > 0) dst[0] = '\0';
        return 0;
    }
    size_t slen = (src_len < 0) ? w32_wstrlen(src) : (size_t)src_len;
    size_t out = 0;
    for (size_t i = 0; i < slen; i++) {
        uint32_t cp = src[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < slen) {
            uint32_t lo = src[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                i++;
            }
        }
        char buf[4];
        size_t nb = 0;
        if (cp < 0x80u) {
            buf[0] = (char)cp;
            nb = 1;
        } else if (cp < 0x800u) {
            buf[0] = (char)(0xC0u | (cp >> 6));
            buf[1] = (char)(0x80u | (cp & 0x3Fu));
            nb = 2;
        } else if (cp < 0x10000u) {
            buf[0] = (char)(0xE0u | (cp >> 12));
            buf[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            buf[2] = (char)(0x80u | (cp & 0x3Fu));
            nb = 3;
        } else {
            buf[0] = (char)(0xF0u | (cp >> 18));
            buf[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            buf[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            buf[3] = (char)(0x80u | (cp & 0x3Fu));
            nb = 4;
        }
        if (dst && dst_cap > 0) {
            if (out + nb < dst_cap) {
                memcpy(dst + out, buf, nb);
                out += nb;
            } else {
                break;
            }
        } else {
            out += nb;
        }
    }
    if (dst && dst_cap > 0) {
        dst[out < dst_cap ? out : dst_cap - 1] = '\0';
    }
    return out;
}

size_t w32_utf8_to_utf16(const char *src, int src_len, uint16_t *dst, size_t dst_cap) {
    if (!src) {
        if (dst && dst_cap > 0) dst[0] = 0;
        return 0;
    }
    size_t slen = (src_len < 0) ? strlen(src) : (size_t)src_len;
    size_t i = 0, out = 0;
    while (i < slen) {
        uint8_t c = (uint8_t)src[i];
        uint32_t cp = 0;
        if (c < 0x80u) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < slen) {
            cp = ((uint32_t)(c & 0x1Fu) << 6) | ((uint32_t)src[i + 1] & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < slen) {
            cp = ((uint32_t)(c & 0x0Fu) << 12) |
                 (((uint32_t)src[i + 1] & 0x3Fu) << 6) |
                 ((uint32_t)src[i + 2] & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < slen) {
            cp = ((uint32_t)(c & 0x07u) << 18) |
                 (((uint32_t)src[i + 1] & 0x3Fu) << 12) |
                 (((uint32_t)src[i + 2] & 0x3Fu) << 6) |
                 ((uint32_t)src[i + 3] & 0x3Fu);
            i += 4;
        } else {
            /* Treat invalid UTF-8 byte as Latin-1 / CP1252 codepoint */
            cp = c;
            i += 1;
        }

        if (cp >= 0x10000u) {
            cp -= 0x10000u;
            uint16_t hi = (uint16_t)(0xD800u | (cp >> 10));
            uint16_t lo = (uint16_t)(0xDC00u | (cp & 0x3FFu));
            if (dst && dst_cap > 0) {
                if (out + 2 < dst_cap) {
                    dst[out++] = hi;
                    dst[out++] = lo;
                } else {
                    break;
                }
            } else {
                out += 2;
            }
        } else {
            if (dst && dst_cap > 0) {
                if (out + 1 < dst_cap) {
                    dst[out++] = (uint16_t)cp;
                } else {
                    break;
                }
            } else {
                out += 1;
            }
        }
    }
    if (dst && dst_cap > 0) {
        dst[out < dst_cap ? out : dst_cap - 1] = 0;
    }
    return out;
}

size_t w32_read_wstr(uint32_t va, char *out_utf8, size_t out_cap) {
    if (!va) {
        if (out_utf8 && out_cap) out_utf8[0] = '\0';
        return 0;
    }
    const uint16_t *ws = (const uint16_t *)vm_ptr(va);
    return w32_utf16_to_utf8(ws, -1, out_utf8, out_cap);
}

uint32_t w32_write_wstr(uint32_t va, uint32_t cap_wchars, const char *utf8) {
    if (!va || cap_wchars == 0) return 0;
    uint16_t *dst = (uint16_t *)vm_ptr(va);
    return (uint32_t)w32_utf8_to_utf16(utf8 ? utf8 : "", -1, dst, cap_wchars);
}
