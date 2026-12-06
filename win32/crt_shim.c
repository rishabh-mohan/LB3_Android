/*
 * Clean-room Win32 msvcrt.dll C/C++ runtime shim (99 exports: 3 data + 96 fn).
 * Note: _setjmp3 / longjmp are owned by vm/setjmp_emu.c.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* =========================================================================
 * Static guest data allocations (initialized in win32_init_crt)
 * ========================================================================= */

static uint32_t g_iob_va       = 0u;
static uint32_t g_badioinfo_va = 0u;
static uint32_t g_pioinfo_va   = 0u;
static uint32_t g_errno_va     = 0u;
static uint32_t g_locale_c_va  = 0u;
static uint32_t g_env_temp_va  = 0u;
static uint32_t g_env_path_va  = 0u;

#define CRT_NUM_LOCKS 64
static pthread_mutex_t g_crt_locks[CRT_NUM_LOCKS];
static bool            g_crt_locks_init = false;

static void crt_set_errno(const X86Ctx *ctx, int32_t err) {
    if (!g_errno_va) return;
    int slot = (ctx && ctx->thread_slot >= 0 && ctx->thread_slot < VM_MAX_THREADS)
             ? ctx->thread_slot : 0;
    vm_w32(g_errno_va + (uint32_t)slot * 4u, (uint32_t)err);
}

/* =========================================================================
 * 1. C++ Runtime & SEH (9)
 * ========================================================================= */

static void crt_op_new(X86Ctx *ctx) {
    uint32_t sz = vm_arg(ctx, 0);
    if (sz == 0u) sz = 1u;
    vm_ret_cdecl(ctx, vm_heap_alloc(sz, false));
}

static void crt_op_delete(X86Ctx *ctx) {
    uint32_t ptr = vm_arg(ctx, 0);
    if (ptr) vm_heap_free(ptr);
    vm_ret_cdecl(ctx, 0u);
}

static void crt_type_info_dtor(X86Ctx *ctx) {
    /* __thiscall void type_info::~type_info(void) -> 0 stack args */
    vm_ret_stdcall(ctx, 0u, 0);
}

static void crt_terminate(X86Ctx *ctx) {
    (void)ctx;
    vm_panic("msvcrt terminate() called");
}

static void crt_purecall(X86Ctx *ctx) {
    (void)ctx;
    vm_panic("msvcrt _purecall() called");
}

static void crt_CxxThrowException(X86Ctx *ctx) {
    uint32_t obj  = vm_arg(ctx, 0);
    uint32_t info = vm_arg(ctx, 1);
    VM_LOG("[msvcrt] _CxxThrowException(obj=0x%08x, info=0x%08x)", obj, info);
    vm_panic("_CxxThrowException(obj=0x%08x, info=0x%08x)", obj, info);
}

static void crt_CxxFrameHandler(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 1u); /* ExceptionContinueSearch */
}

static void crt_XcptFilter(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u); /* EXCEPTION_CONTINUE_SEARCH */
}

static void crt_amsg_exit(X86Ctx *ctx) {
    uint32_t code = vm_arg(ctx, 0);
    vm_panic("msvcrt _amsg_exit(%u)", code);
}

/* =========================================================================
 * 2. MSVC x87 _CI* Intrinsics (15)
 *    ABI: operands on x87 stack, result pushed on x87 stack, pop retaddr only
 *    (esp += 4), eax untouched.
 * ========================================================================= */

#define DEF_CI_UNARY(name, fn) \
    static void crt_##name(X86Ctx *ctx) { \
        double x = vm_fpu_pop(ctx); \
        vm_fpu_push(ctx, fn(x)); \
        ctx->esp += 4u; \
    }

#define DEF_CI_BINARY(name, fn) \
    static void crt_##name(X86Ctx *ctx) { \
        double b = vm_fpu_pop(ctx); \
        double a = vm_fpu_pop(ctx); \
        vm_fpu_push(ctx, fn(a, b)); \
        ctx->esp += 4u; \
    }

DEF_CI_UNARY(_CIacos, acos)
DEF_CI_UNARY(_CIasin, asin)
DEF_CI_UNARY(_CIatan, atan)
DEF_CI_UNARY(_CIcos,  cos)
DEF_CI_UNARY(_CIcosh, cosh)
DEF_CI_UNARY(_CIexp,  exp)
DEF_CI_UNARY(_CIlog,  log)
DEF_CI_UNARY(_CIsin,  sin)
DEF_CI_UNARY(_CIsinh, sinh)
DEF_CI_UNARY(_CIsqrt, sqrt)
DEF_CI_UNARY(_CItan,  tan)
DEF_CI_UNARY(_CItanh, tanh)

DEF_CI_BINARY(_CIatan2, atan2)
DEF_CI_BINARY(_CIfmod,  fmod)
DEF_CI_BINARY(_CIpow,   pow)

/* =========================================================================
 * 3. Floating-point & Math (12, __cdecl)
 * ========================================================================= */

static void crt_floor(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    vm_fpu_push(ctx, floor(x));
    ctx->esp += 4u;
}

static void crt_ceil(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    vm_fpu_push(ctx, ceil(x));
    ctx->esp += 4u;
}

static void crt_frexp(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    uint32_t exp_va = vm_arg(ctx, 2);
    int e = 0;
    double r = frexp(x, &e);
    if (exp_va) vm_w32(exp_va, (uint32_t)e);
    vm_fpu_push(ctx, r);
    ctx->esp += 4u;
}

static void crt_ldexp(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    int32_t e = (int32_t)vm_arg(ctx, 2);
    vm_fpu_push(ctx, ldexp(x, (int)e));
    ctx->esp += 4u;
}

static void crt_modf(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    uint32_t iptr_va = vm_arg(ctx, 2);
    double ip = 0.0;
    double r = modf(x, &ip);
    if (iptr_va) vm_wf64(iptr_va, ip);
    vm_fpu_push(ctx, r);
    ctx->esp += 4u;
}

static void crt_atof(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    double r = s_va ? strtod(vm_cstr(s_va), NULL) : 0.0;
    vm_fpu_push(ctx, r);
    ctx->esp += 4u;
}

static void crt_strtod(X86Ctx *ctx) {
    uint32_t s_va      = vm_arg(ctx, 0);
    uint32_t endptr_va = vm_arg(ctx, 1);
    const char *s = s_va ? vm_cstr(s_va) : "";
    char *end = NULL;
    double r = strtod(s, &end);
    if (endptr_va) {
        uint32_t res_va = s_va ? (s_va + (uint32_t)(end - s)) : 0u;
        vm_w32(endptr_va, res_va);
    }
    vm_fpu_push(ctx, r);
    ctx->esp += 4u;
}

static void crt_isnan(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    vm_ret_cdecl(ctx, isnan(x) ? 1u : 0u);
}

static void crt_finite(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    vm_ret_cdecl(ctx, isfinite(x) ? 1u : 0u);
}

static void crt_fpclass(X86Ctx *ctx) {
    double x = vm_argd(ctx, 0);
    uint64_t bits = 0;
    memcpy(&bits, &x, sizeof(bits));
    uint32_t sign = (uint32_t)(bits >> 63);
    uint32_t exp  = (uint32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & 0x000FFFFFFFFFFFFFULL;

    uint32_t cls;
    if (exp == 0x7FFu) {
        if (frac == 0ULL) {
            cls = sign ? 0x0004u : 0x0200u; /* _FPCLASS_NINF : _FPCLASS_PINF */
        } else {
            cls = (frac & (1ULL << 51)) ? 0x0002u : 0x0001u; /* QNAN : SNAN */
        }
    } else if (exp == 0u) {
        if (frac == 0ULL) {
            cls = sign ? 0x0020u : 0x0040u; /* _FPCLASS_NZ : _FPCLASS_PZ */
        } else {
            cls = sign ? 0x0010u : 0x0080u; /* _FPCLASS_ND : _FPCLASS_PD */
        }
    } else {
        cls = sign ? 0x0008u : 0x0100u; /* _FPCLASS_NN : _FPCLASS_PN */
    }
    vm_ret_cdecl(ctx, cls);
}

static void crt_clearfp(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}

static void crt_controlfp(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0x0009001Fu);
}

/* =========================================================================
 * 4. Allocation, Memory, String & Character Conversion (33, __cdecl)
 * ========================================================================= */

static void crt_malloc(X86Ctx *ctx) {
    uint32_t sz = vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, vm_heap_alloc(sz ? sz : 1u, false));
}

static void crt_calloc(X86Ctx *ctx) {
    uint32_t nmemb = vm_arg(ctx, 0);
    uint32_t sz    = vm_arg(ctx, 1);
    uint64_t total = (uint64_t)nmemb * (uint64_t)sz;
    if (total > 0x7FFFFFFFULL) {
        crt_set_errno(ctx, ENOMEM);
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    vm_ret_cdecl(ctx, vm_heap_alloc(total ? (uint32_t)total : 1u, true));
}

static void crt_realloc(X86Ctx *ctx) {
    uint32_t ptr = vm_arg(ctx, 0);
    uint32_t sz  = vm_arg(ctx, 1);
    if (sz == 0u) {
        if (ptr) vm_heap_free(ptr);
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    vm_ret_cdecl(ctx, vm_heap_realloc(ptr, sz, false));
}

static void crt_free(X86Ctx *ctx) {
    uint32_t ptr = vm_arg(ctx, 0);
    if (ptr) vm_heap_free(ptr);
    vm_ret_cdecl(ctx, 0u);
}

static void crt_memcpy(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0);
    uint32_t src = vm_arg(ctx, 1);
    uint32_t n   = vm_arg(ctx, 2);
    if (n && dst && src) {
        memcpy(vm_ptr(dst), vm_ptr(src), n);
    }
    vm_ret_cdecl(ctx, dst);
}

static void crt_memmove(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0);
    uint32_t src = vm_arg(ctx, 1);
    uint32_t n   = vm_arg(ctx, 2);
    if (n && dst && src) {
        memmove(vm_ptr(dst), vm_ptr(src), n);
    }
    vm_ret_cdecl(ctx, dst);
}

static void crt_memset(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0);
    uint32_t val = vm_arg(ctx, 1);
    uint32_t n   = vm_arg(ctx, 2);
    if (n && dst) {
        memset(vm_ptr(dst), (int)(val & 0xFFu), n);
    }
    vm_ret_cdecl(ctx, dst);
}

static void crt_strchr(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    int ch = (int)(unsigned char)(vm_arg(ctx, 1) & 0xFFu);
    if (!s_va) { vm_ret_cdecl(ctx, 0u); return; }
    const char *s = vm_cstr(s_va);
    const char *p = strchr(s, ch);
    vm_ret_cdecl(ctx, p ? (s_va + (uint32_t)(p - s)) : 0u);
}

static void crt_strrchr(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    int ch = (int)(unsigned char)(vm_arg(ctx, 1) & 0xFFu);
    if (!s_va) { vm_ret_cdecl(ctx, 0u); return; }
    const char *s = vm_cstr(s_va);
    const char *p = strrchr(s, ch);
    vm_ret_cdecl(ctx, p ? (s_va + (uint32_t)(p - s)) : 0u);
}

static void crt_strstr(X86Ctx *ctx) {
    uint32_t h_va = vm_arg(ctx, 0);
    uint32_t n_va = vm_arg(ctx, 1);
    if (!h_va || !n_va) { vm_ret_cdecl(ctx, 0u); return; }
    const char *h = vm_cstr(h_va);
    const char *n = vm_cstr(n_va);
    const char *p = strstr(h, n);
    vm_ret_cdecl(ctx, p ? (h_va + (uint32_t)(p - h)) : 0u);
}

static void crt_strncmp(X86Ctx *ctx) {
    uint32_t a_va = vm_arg(ctx, 0);
    uint32_t b_va = vm_arg(ctx, 1);
    uint32_t n    = vm_arg(ctx, 2);
    const char *a = a_va ? vm_cstr(a_va) : "";
    const char *b = b_va ? vm_cstr(b_va) : "";
    vm_ret_cdecl(ctx, (uint32_t)strncmp(a, b, n));
}

static void crt_stricmp(X86Ctx *ctx) {
    uint32_t a_va = vm_arg(ctx, 0);
    uint32_t b_va = vm_arg(ctx, 1);
    const char *a = a_va ? vm_cstr(a_va) : "";
    const char *b = b_va ? vm_cstr(b_va) : "";
    vm_ret_cdecl(ctx, (uint32_t)strcasecmp(a, b));
}

static void crt_strnicmp(X86Ctx *ctx) {
    uint32_t a_va = vm_arg(ctx, 0);
    uint32_t b_va = vm_arg(ctx, 1);
    uint32_t n    = vm_arg(ctx, 2);
    const char *a = a_va ? vm_cstr(a_va) : "";
    const char *b = b_va ? vm_cstr(b_va) : "";
    vm_ret_cdecl(ctx, (uint32_t)strncasecmp(a, b, n));
}

static void crt_strdup(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, s_va ? vm_heap_strdup(vm_cstr(s_va)) : 0u);
}

static void crt_atoi(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    int r = s_va ? atoi(vm_cstr(s_va)) : 0;
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void crt_atol(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    int32_t r = s_va ? (int32_t)strtol(vm_cstr(s_va), NULL, 10) : 0;
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void format_uint_radix(uint32_t val, bool neg, char *dst, int radix) {
    static const char k_digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    if (radix < 2 || radix > 36) radix = 10;
    char tmp[40];
    int n = 0;
    do {
        tmp[n++] = k_digits[val % (uint32_t)radix];
        val /= (uint32_t)radix;
    } while (val != 0u);
    int pos = 0;
    if (neg) dst[pos++] = '-';
    while (n > 0) dst[pos++] = tmp[--n];
    dst[pos] = '\0';
}

static void crt_itoa(X86Ctx *ctx) {
    int32_t  val    = (int32_t)vm_arg(ctx, 0);
    uint32_t buf_va = vm_arg(ctx, 1);
    int32_t  radix  = (int32_t)vm_arg(ctx, 2);
    if (buf_va) {
        if (radix == 10 && val < 0) {
            format_uint_radix((uint32_t)(-(int64_t)val), true, vm_cstr(buf_va), 10);
        } else {
            format_uint_radix((uint32_t)val, false, vm_cstr(buf_va), (int)radix);
        }
    }
    vm_ret_cdecl(ctx, buf_va);
}

static void crt_ultoa(X86Ctx *ctx) {
    uint32_t val    = vm_arg(ctx, 0);
    uint32_t buf_va = vm_arg(ctx, 1);
    int32_t  radix  = (int32_t)vm_arg(ctx, 2);
    if (buf_va) {
        format_uint_radix(val, false, vm_cstr(buf_va), (int)radix);
    }
    vm_ret_cdecl(ctx, buf_va);
}

static void crt_tolower(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    int r = (c == EOF) ? EOF : tolower((unsigned char)c);
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void crt_toupper(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    int r = (c == EOF) ? EOF : toupper((unsigned char)c);
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void crt_isalnum(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, (c >= 0 && c <= 255 && isalnum(c)) ? 1u : 0u);
}

static void crt_isalpha(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, (c >= 0 && c <= 255 && isalpha(c)) ? 1u : 0u);
}

static void crt_isdigit(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, (c >= 0 && c <= 255 && isdigit(c)) ? 1u : 0u);
}

static void crt_isleadbyte(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}

static void crt_isspace(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, (c >= 0 && c <= 255 && isspace(c)) ? 1u : 0u);
}

static void crt_isxdigit(X86Ctx *ctx) {
    int32_t c = (int32_t)vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, (c >= 0 && c <= 255 && isxdigit(c)) ? 1u : 0u);
}

static void crt_iswalpha(X86Ctx *ctx) {
    uint16_t c = (uint16_t)(vm_arg(ctx, 0) & 0xFFFFu);
    bool ok = (c < 128u && isalpha((int)c)) ||
              (c >= 0xC0u && c <= 0xFFu && c != 0xD7u && c != 0xF7u);
    vm_ret_cdecl(ctx, ok ? 1u : 0u);
}

static void crt_iswdigit(X86Ctx *ctx) {
    uint16_t c = (uint16_t)(vm_arg(ctx, 0) & 0xFFFFu);
    vm_ret_cdecl(ctx, (c >= '0' && c <= '9') ? 1u : 0u);
}

static void crt_iswpunct(X86Ctx *ctx) {
    uint16_t c = (uint16_t)(vm_arg(ctx, 0) & 0xFFFFu);
    vm_ret_cdecl(ctx, (c < 128u && ispunct((int)c)) ? 1u : 0u);
}

static void crt_iswspace(X86Ctx *ctx) {
    uint16_t c = (uint16_t)(vm_arg(ctx, 0) & 0xFFFFu);
    vm_ret_cdecl(ctx, ((c < 128u && isspace((int)c)) || c == 0x00A0u) ? 1u : 0u);
}

static void crt_wcstombs(X86Ctx *ctx) {
    uint32_t dst_va = vm_arg(ctx, 0);
    uint32_t src_va = vm_arg(ctx, 1);
    uint32_t max_b  = vm_arg(ctx, 2);
    if (!src_va) {
        vm_ret_cdecl(ctx, (uint32_t)-1);
        return;
    }
    const uint16_t *src = (const uint16_t *)vm_ptr(src_va);
    size_t len = w32_wstrlen(src);
    if (!dst_va) {
        vm_ret_cdecl(ctx, (uint32_t)len);
        return;
    }
    char *dst = vm_cstr(dst_va);
    size_t out = 0;
    while (out < len && out < max_b) {
        uint16_t wc = src[out];
        dst[out] = (wc < 0x100u) ? (char)(uint8_t)wc : '?';
        out++;
    }
    if (out < max_b) {
        dst[out] = '\0';
    }
    vm_ret_cdecl(ctx, (uint32_t)out);
}

static void crt_wctomb(X86Ctx *ctx) {
    uint32_t dst_va = vm_arg(ctx, 0);
    uint16_t wc     = (uint16_t)(vm_arg(ctx, 1) & 0xFFFFu);
    if (!dst_va) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    if (wc < 0x100u) {
        vm_w8(dst_va, (uint8_t)wc);
        vm_ret_cdecl(ctx, 1u);
    } else {
        vm_ret_cdecl(ctx, (uint32_t)-1);
    }
}

static void crt_mbstrlen(X86Ctx *ctx) {
    uint32_t s_va = vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, s_va ? (uint32_t)strlen(vm_cstr(s_va)) : 0u);
}

/* =========================================================================
 * 5. Guest-Memory Formatted I/O: _snprintf, _vsnprintf, _vsnwprintf, sscanf (4)
 * ========================================================================= */

typedef struct FmtOut {
    bool      wide;
    char     *dst_a;
    uint16_t *dst_w;
    size_t    cap;
    size_t    len;
} FmtOut;

static inline void fmt_putc(FmtOut *o, uint16_t ch) {
    if (o->len < o->cap) {
        if (o->wide) {
            if (o->dst_w) o->dst_w[o->len] = ch;
        } else {
            if (o->dst_a) o->dst_a[o->len] = (char)(ch & 0xFFu);
        }
    }
    o->len++;
}

static void fmt_pad(FmtOut *o, uint16_t ch, int count) {
    while (count-- > 0) fmt_putc(o, ch);
}

static int32_t guest_vformat(FmtOut *out, const void *fmt_ptr, bool fmt_wide, uint32_t va_va) {
    const uint8_t  *fa = (const uint8_t *)fmt_ptr;
    const uint16_t *fw = (const uint16_t *)fmt_ptr;
    size_t fi = 0;

#define FMT_PEEK() (fmt_wide ? fw[fi] : (uint16_t)fa[fi])
#define FMT_NEXT() (fmt_wide ? fw[fi++] : (uint16_t)fa[fi++])

    while (FMT_PEEK() != 0u) {
        uint16_t c = FMT_NEXT();
        if (c != '%') {
            fmt_putc(out, c);
            continue;
        }
        if (FMT_PEEK() == '%') {
            FMT_NEXT();
            fmt_putc(out, '%');
            continue;
        }

        /* Flags */
        bool flag_left  = false;
        bool flag_plus  = false;
        bool flag_space = false;
        bool flag_alt   = false;
        bool flag_zero  = false;
        for (;;) {
            uint16_t f = FMT_PEEK();
            if      (f == '-') { flag_left  = true; fi++; }
            else if (f == '+') { flag_plus  = true; fi++; }
            else if (f == ' ') { flag_space = true; fi++; }
            else if (f == '#') { flag_alt   = true; fi++; }
            else if (f == '0') { flag_zero  = true; fi++; }
            else break;
        }

        /* Width */
        int width = 0;
        if (FMT_PEEK() == '*') {
            fi++;
            width = (int)(int32_t)vm_r32(va_va);
            va_va += 4u;
            if (width < 0) {
                flag_left = true;
                width = -width;
            }
        } else {
            while (FMT_PEEK() >= '0' && FMT_PEEK() <= '9') {
                width = width * 10 + (int)(FMT_NEXT() - '0');
            }
        }

        /* Precision */
        int prec = -1;
        if (FMT_PEEK() == '.') {
            fi++;
            if (FMT_PEEK() == '*') {
                fi++;
                prec = (int)(int32_t)vm_r32(va_va);
                va_va += 4u;
                if (prec < 0) prec = -1;
            } else {
                prec = 0;
                while (FMT_PEEK() >= '0' && FMT_PEEK() <= '9') {
                    prec = prec * 10 + (int)(FMT_NEXT() - '0');
                }
            }
        }

        /* Length modifier */
        enum { LEN_DEF, LEN_HH, LEN_H, LEN_L, LEN_LL, LEN_W } len_mod = LEN_DEF;
        uint16_t m0 = FMT_PEEK();
        if (m0 == 'h') {
            fi++;
            if (FMT_PEEK() == 'h') { fi++; len_mod = LEN_HH; }
            else len_mod = LEN_H;
        } else if (m0 == 'l') {
            fi++;
            if (FMT_PEEK() == 'l') { fi++; len_mod = LEN_LL; }
            else len_mod = LEN_L;
        } else if (m0 == 'I') {
            fi++;
            uint16_t m1 = FMT_PEEK();
            if (m1 == '6' && (fmt_wide ? fw[fi + 1] : fa[fi + 1]) == '4') {
                fi += 2;
                len_mod = LEN_LL;
            } else if (m1 == '3' && (fmt_wide ? fw[fi + 1] : fa[fi + 1]) == '2') {
                fi += 2;
                len_mod = LEN_DEF;
            }
        } else if (m0 == 'z' || m0 == 't' || m0 == 'L') {
            fi++;
            len_mod = LEN_DEF;
        } else if (m0 == 'j') {
            fi++;
            len_mod = LEN_LL;
        } else if (m0 == 'w') {
            fi++;
            len_mod = LEN_W;
        }

        uint16_t spec = FMT_PEEK();
        if (spec == 0u) break;
        fi++;

        if (spec == 'n') {
            uint32_t ptr_va = vm_r32(va_va);
            va_va += 4u;
            if (ptr_va) {
                if (len_mod == LEN_HH)      vm_w8(ptr_va, (uint8_t)out->len);
                else if (len_mod == LEN_H)  vm_w16(ptr_va, (uint16_t)out->len);
                else if (len_mod == LEN_LL) vm_w64(ptr_va, (uint64_t)out->len);
                else                        vm_w32(ptr_va, (uint32_t)out->len);
            }
            continue;
        }

        if (spec == 'c' || spec == 'C') {
            uint32_t ch = vm_r32(va_va);
            va_va += 4u;
            int pad = width > 1 ? width - 1 : 0;
            if (!flag_left) fmt_pad(out, ' ', pad);
            fmt_putc(out, (uint16_t)(ch & 0xFFFFu));
            if (flag_left) fmt_pad(out, ' ', pad);
            continue;
        }

        if (spec == 's' || spec == 'S') {
            uint32_t str_va = vm_r32(va_va);
            va_va += 4u;
            bool src_wide;
            if (len_mod == LEN_L || len_mod == LEN_W) src_wide = true;
            else if (len_mod == LEN_H)                src_wide = false;
            else if (spec == 'S')                     src_wide = !fmt_wide;
            else                                      src_wide = fmt_wide;

            if (!str_va) {
                static const char k_null[] = "(null)";
                size_t slen = 6u;
                if (prec >= 0 && (size_t)prec < slen) slen = (size_t)prec;
                int pad = width > (int)slen ? width - (int)slen : 0;
                if (!flag_left) fmt_pad(out, ' ', pad);
                for (size_t i = 0; i < slen; i++) fmt_putc(out, (uint16_t)(unsigned char)k_null[i]);
                if (flag_left) fmt_pad(out, ' ', pad);
            } else if (src_wide) {
                const uint16_t *ws = (const uint16_t *)vm_ptr(str_va);
                size_t slen = 0;
                while ((prec < 0 || slen < (size_t)prec) && ws[slen] != 0u) slen++;
                int pad = width > (int)slen ? width - (int)slen : 0;
                if (!flag_left) fmt_pad(out, ' ', pad);
                for (size_t i = 0; i < slen; i++) fmt_putc(out, ws[i]);
                if (flag_left) fmt_pad(out, ' ', pad);
            } else {
                const unsigned char *as = (const unsigned char *)vm_ptr(str_va);
                size_t slen = 0;
                while ((prec < 0 || slen < (size_t)prec) && as[slen] != 0u) slen++;
                int pad = width > (int)slen ? width - (int)slen : 0;
                if (!flag_left) fmt_pad(out, ' ', pad);
                for (size_t i = 0; i < slen; i++) fmt_putc(out, (uint16_t)as[i]);
                if (flag_left) fmt_pad(out, ' ', pad);
            }
            continue;
        }

        if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X' ||
            spec == 'o' || spec == 'p') {
            bool is_signed = (spec == 'd' || spec == 'i');
            uint64_t uval = 0;
            bool neg = false;
            if (spec == 'p') {
                uval = vm_r32(va_va);
                va_va += 4u;
                if (prec < 0) prec = 8;
            } else if (len_mod == LEN_LL) {
                uint64_t raw = vm_r64(va_va);
                va_va += 8u;
                if (is_signed) {
                    int64_t sv = (int64_t)raw;
                    if (sv < 0) { neg = true; uval = (uint64_t)(-(sv + 1)) + 1ULL; }
                    else uval = (uint64_t)sv;
                } else {
                    uval = raw;
                }
            } else {
                uint32_t raw = vm_r32(va_va);
                va_va += 4u;
                if (is_signed) {
                    int32_t sv;
                    if (len_mod == LEN_HH)     sv = (int8_t)raw;
                    else if (len_mod == LEN_H) sv = (int16_t)raw;
                    else                       sv = (int32_t)raw;
                    if (sv < 0) { neg = true; uval = (uint64_t)(-(int64_t)sv); }
                    else uval = (uint64_t)sv;
                } else {
                    if (len_mod == LEN_HH)     uval = (uint8_t)raw;
                    else if (len_mod == LEN_H) uval = (uint16_t)raw;
                    else                       uval = raw;
                }
            }

            unsigned base = 10u;
            const char *digits = "0123456789abcdef";
            if (spec == 'o') base = 8u;
            else if (spec == 'x') base = 16u;
            else if (spec == 'X' || spec == 'p') { base = 16u; digits = "0123456789ABCDEF"; }

            char num_buf[32];
            int nlen = 0;
            if (uval == 0ULL && prec == 0) {
                nlen = 0;
            } else {
                uint64_t tmp = uval;
                do {
                    num_buf[nlen++] = digits[tmp % base];
                    tmp /= base;
                } while (tmp != 0ULL);
            }

            char pfx[4];
            int pfx_len = 0;
            if (is_signed) {
                if (neg) pfx[pfx_len++] = '-';
                else if (flag_plus) pfx[pfx_len++] = '+';
                else if (flag_space) pfx[pfx_len++] = ' ';
            } else if (flag_alt && uval != 0ULL) {
                if (spec == 'o') {
                    if (prec <= nlen) pfx[pfx_len++] = '0';
                } else if (spec == 'x') {
                    pfx[pfx_len++] = '0'; pfx[pfx_len++] = 'x';
                } else if (spec == 'X') {
                    pfx[pfx_len++] = '0'; pfx[pfx_len++] = 'X';
                }
            }

            int zero_pad = (prec > nlen) ? (prec - nlen) : 0;
            int total_len = pfx_len + zero_pad + nlen;
            int space_pad = (width > total_len) ? (width - total_len) : 0;

            if (flag_zero && !flag_left && prec < 0) {
                zero_pad += space_pad;
                space_pad = 0;
            }

            if (!flag_left) fmt_pad(out, ' ', space_pad);
            for (int i = 0; i < pfx_len; i++) fmt_putc(out, (uint16_t)(unsigned char)pfx[i]);
            fmt_pad(out, '0', zero_pad);
            for (int i = nlen - 1; i >= 0; i--) fmt_putc(out, (uint16_t)(unsigned char)num_buf[i]);
            if (flag_left) fmt_pad(out, ' ', space_pad);
            continue;
        }

        if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' ||
            spec == 'g' || spec == 'G' || spec == 'a' || spec == 'A') {
            double dv = vm_rf64(va_va);
            va_va += 8u;

            char subfmt[64];
            int sf = 0;
            subfmt[sf++] = '%';
            if (flag_left)  subfmt[sf++] = '-';
            if (flag_plus)  subfmt[sf++] = '+';
            if (flag_space) subfmt[sf++] = ' ';
            if (flag_alt)   subfmt[sf++] = '#';
            if (flag_zero)  subfmt[sf++] = '0';
            if (width > 0)  sf += snprintf(subfmt + sf, sizeof(subfmt) - (size_t)sf, "%d", width);
            if (prec >= 0)  sf += snprintf(subfmt + sf, sizeof(subfmt) - (size_t)sf, ".%d", prec);
            subfmt[sf++] = (char)spec;
            subfmt[sf]   = '\0';

            char fbuf[512];
            int flen = snprintf(fbuf, sizeof(fbuf), subfmt, dv);
            if (flen < 0) flen = 0;
            if ((size_t)flen >= sizeof(fbuf)) flen = (int)(sizeof(fbuf) - 1u);
            for (int i = 0; i < flen; i++) fmt_putc(out, (uint16_t)(unsigned char)fbuf[i]);
            continue;
        }

        /* Unknown specifier: emit literally */
        fmt_putc(out, '%');
        fmt_putc(out, spec);
    }

#undef FMT_PEEK
#undef FMT_NEXT

    if (out->cap == 0u || (!out->wide && !out->dst_a) || (out->wide && !out->dst_w)) {
        return (int32_t)out->len;
    }
    if (out->len < out->cap) {
        if (out->wide) out->dst_w[out->len] = 0u;
        else           out->dst_a[out->len] = '\0';
        return (int32_t)out->len;
    }
    if (out->len == out->cap) {
        return (int32_t)out->cap;
    }
    return -1;
}

static void crt_snprintf(X86Ctx *ctx) {
    uint32_t dst_va = vm_arg(ctx, 0);
    uint32_t count  = vm_arg(ctx, 1);
    uint32_t fmt_va = vm_arg(ctx, 2);
    uint32_t va_va  = ctx->esp + 4u + 12u;

    if (!fmt_va) { vm_ret_cdecl(ctx, (uint32_t)-1); return; }
    FmtOut out = { false, dst_va ? vm_cstr(dst_va) : NULL, NULL, count, 0 };
    int32_t r = guest_vformat(&out, vm_ptr(fmt_va), false, va_va);
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void crt_vsnprintf(X86Ctx *ctx) {
    uint32_t dst_va = vm_arg(ctx, 0);
    uint32_t count  = vm_arg(ctx, 1);
    uint32_t fmt_va = vm_arg(ctx, 2);
    uint32_t va_va  = vm_arg(ctx, 3);

    if (!fmt_va) { vm_ret_cdecl(ctx, (uint32_t)-1); return; }
    FmtOut out = { false, dst_va ? vm_cstr(dst_va) : NULL, NULL, count, 0 };
    int32_t r = guest_vformat(&out, vm_ptr(fmt_va), false, va_va);
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void crt_vsnwprintf(X86Ctx *ctx) {
    uint32_t dst_va = vm_arg(ctx, 0);
    uint32_t count  = vm_arg(ctx, 1);
    uint32_t fmt_va = vm_arg(ctx, 2);
    uint32_t va_va  = vm_arg(ctx, 3);

    if (!fmt_va) { vm_ret_cdecl(ctx, (uint32_t)-1); return; }
    FmtOut out = { true, NULL, dst_va ? (uint16_t *)vm_ptr(dst_va) : NULL, count, 0 };
    int32_t r = guest_vformat(&out, vm_ptr(fmt_va), true, va_va);
    vm_ret_cdecl(ctx, (uint32_t)r);
}

static void crt_sscanf(X86Ctx *ctx) {
    uint32_t str_va = vm_arg(ctx, 0);
    uint32_t fmt_va = vm_arg(ctx, 1);
    uint32_t va_va  = ctx->esp + 4u + 8u;

    if (!str_va || !fmt_va) {
        vm_ret_cdecl(ctx, (uint32_t)-1);
        return;
    }

    const char *s0  = vm_cstr(str_va);
    const char *s   = s0;
    const char *fmt = vm_cstr(fmt_va);
    int matched = 0;

    while (*fmt) {
        if (isspace((unsigned char)*fmt)) {
            while (isspace((unsigned char)*fmt)) fmt++;
            while (isspace((unsigned char)*s)) s++;
            continue;
        }
        if (*fmt != '%') {
            if (*s != *fmt) break;
            s++;
            fmt++;
            continue;
        }
        fmt++;
        if (*fmt == '%') {
            if (*s != '%') break;
            s++;
            fmt++;
            continue;
        }

        bool suppress = false;
        if (*fmt == '*') { suppress = true; fmt++; }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }

        enum { SL_DEF, SL_HH, SL_H, SL_L, SL_LL } slen = SL_DEF;
        if (*fmt == 'h') {
            fmt++;
            if (*fmt == 'h') { fmt++; slen = SL_HH; } else slen = SL_H;
        } else if (*fmt == 'l') {
            fmt++;
            if (*fmt == 'l') { fmt++; slen = SL_LL; } else slen = SL_L;
        } else if (*fmt == 'I' && fmt[1] == '6' && fmt[2] == '4') {
            fmt += 3;
            slen = SL_LL;
        } else if (*fmt == 'L') {
            fmt++;
            slen = SL_L;
        }

        char spec = *fmt;
        if (!spec) break;
        fmt++;

        if (spec == 'n') {
            if (!suppress) {
                uint32_t out_va = vm_r32(va_va);
                va_va += 4u;
                int64_t consumed = (int64_t)(s - s0);
                if (out_va) {
                    if (slen == SL_HH)      vm_w8(out_va, (uint8_t)consumed);
                    else if (slen == SL_H)  vm_w16(out_va, (uint16_t)consumed);
                    else if (slen == SL_LL) vm_w64(out_va, (uint64_t)consumed);
                    else                    vm_w32(out_va, (uint32_t)consumed);
                }
            }
            continue;
        }

        if (spec == 'c') {
            int n = width > 0 ? width : 1;
            if (*s == '\0') { if (matched == 0) matched = -1; break; }
            uint32_t out_va = 0u;
            if (!suppress) { out_va = vm_r32(va_va); va_va += 4u; }
            int got = 0;
            while (got < n && *s != '\0') {
                if (!suppress && out_va) vm_w8(out_va + (uint32_t)got, (uint8_t)*s);
                s++;
                got++;
            }
            if (got < n) break;
            if (!suppress) matched++;
            continue;
        }

        if (spec == '[') {
            bool invert = false;
            if (*fmt == '^') { invert = true; fmt++; }
            uint8_t set[256];
            memset(set, 0, sizeof(set));
            if (*fmt == ']') { set[(unsigned char)']'] = 1u; fmt++; }
            while (*fmt && *fmt != ']') {
                if (fmt[1] == '-' && fmt[2] && fmt[2] != ']') {
                    unsigned char lo = (unsigned char)fmt[0];
                    unsigned char hi = (unsigned char)fmt[2];
                    for (unsigned c = lo; c <= hi; c++) set[c] = 1u;
                    fmt += 3;
                } else {
                    set[(unsigned char)*fmt] = 1u;
                    fmt++;
                }
            }
            if (*fmt == ']') fmt++;

            if (*s == '\0') { if (matched == 0) matched = -1; break; }
            uint32_t out_va = 0u;
            if (!suppress) { out_va = vm_r32(va_va); va_va += 4u; }
            int got = 0;
            while (*s != '\0' && (width == 0 || got < width)) {
                bool in_set = set[(unsigned char)*s] != 0u;
                if (invert ? in_set : !in_set) break;
                if (!suppress && out_va) vm_w8(out_va + (uint32_t)got, (uint8_t)*s);
                s++;
                got++;
            }
            if (got == 0) break;
            if (!suppress && out_va) vm_w8(out_va + (uint32_t)got, 0u);
            if (!suppress) matched++;
            continue;
        }

        /* All other specifiers skip leading whitespace */
        while (isspace((unsigned char)*s)) s++;
        if (*s == '\0') {
            if (matched == 0) matched = -1;
            break;
        }

        if (spec == 's') {
            uint32_t out_va = 0u;
            if (!suppress) { out_va = vm_r32(va_va); va_va += 4u; }
            int got = 0;
            while (*s != '\0' && !isspace((unsigned char)*s) && (width == 0 || got < width)) {
                if (!suppress && out_va) vm_w8(out_va + (uint32_t)got, (uint8_t)*s);
                s++;
                got++;
            }
            if (got == 0) break;
            if (!suppress && out_va) vm_w8(out_va + (uint32_t)got, 0u);
            if (!suppress) matched++;
            continue;
        }

        if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'o' ||
            spec == 'x' || spec == 'X' || spec == 'p') {
            char tok[128];
            int tlen = 0;
            int lim = (width > 0 && width < 127) ? width : 127;
            const char *p = s;
            if ((p[0] == '+' || p[0] == '-') && tlen < lim) tok[tlen++] = *p++;
            int base = 10;
            if (spec == 'o') base = 8;
            else if (spec == 'x' || spec == 'X' || spec == 'p') base = 16;
            else if (spec == 'i') base = 0;

            if ((base == 16 || base == 0) && p[0] == '0' &&
                (p[1] == 'x' || p[1] == 'X') && tlen + 2 <= lim) {
                tok[tlen++] = *p++;
                tok[tlen++] = *p++;
                base = 16;
            } else if (base == 0 && p[0] == '0') {
                base = 8;
            } else if (base == 0) {
                base = 10;
            }

            int digits = 0;
            while (*p && tlen < lim) {
                unsigned char ch = (unsigned char)*p;
                bool ok = (base == 8)  ? (ch >= '0' && ch <= '7') :
                          (base == 10) ? (ch >= '0' && ch <= '9') :
                                         (isxdigit(ch) != 0);
                if (!ok) break;
                tok[tlen++] = *p++;
                digits++;
            }
            if (digits == 0) break;
            tok[tlen] = '\0';
            s = p;

            if (!suppress) {
                uint32_t out_va = vm_r32(va_va);
                va_va += 4u;
                bool is_signed = (spec == 'd' || spec == 'i');
                uint64_t val = is_signed
                    ? (uint64_t)strtoll(tok, NULL, base)
                    : strtoull(tok, NULL, base);
                if (out_va) {
                    if (slen == SL_HH)      vm_w8(out_va, (uint8_t)val);
                    else if (slen == SL_H)  vm_w16(out_va, (uint16_t)val);
                    else if (slen == SL_LL) vm_w64(out_va, val);
                    else                    vm_w32(out_va, (uint32_t)val);
                }
                matched++;
            }
            continue;
        }

        if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' ||
            spec == 'g' || spec == 'G') {
            char tok[128];
            int lim = (width > 0 && width < 127) ? width : 127;
            int copy = 0;
            while (s[copy] && copy < lim) { tok[copy] = s[copy]; copy++; }
            tok[copy] = '\0';

            char *end = NULL;
            double dv = strtod(tok, &end);
            if (!end || end == tok) break;
            s += (end - tok);

            if (!suppress) {
                uint32_t out_va = vm_r32(va_va);
                va_va += 4u;
                if (out_va) {
                    if (slen == SL_L || slen == SL_LL) vm_wf64(out_va, dv);
                    else                               vm_wf32(out_va, (float)dv);
                }
                matched++;
            }
            continue;
        }

        break;
    }

    vm_ret_cdecl(ctx, (uint32_t)matched);
}

/* =========================================================================
 * 6. Sorting, Random, Stdio, CRT Lifecycle & Misc (23, __cdecl)
 * ========================================================================= */

static void guest_swap_bytes(uint8_t *a, uint8_t *b, uint32_t sz, uint8_t *tmp) {
    if (a == b) return;
    memcpy(tmp, a, sz);
    memcpy(a, b, sz);
    memcpy(b, tmp, sz);
}

static int32_t qsort_cmp(X86Ctx *ctx, uint32_t cmp_va, uint32_t base_va,
                         uint32_t size, uint32_t idx_a, uint32_t idx_b) {
    uint32_t args[2] = { base_va + idx_a * size, base_va + idx_b * size };
    return (int32_t)vm_call_guest_cdecl(ctx, cmp_va, 2, args);
}

static void crt_qsort(X86Ctx *ctx) {
    uint32_t base_va = vm_arg(ctx, 0);
    uint32_t nmemb   = vm_arg(ctx, 1);
    uint32_t size    = vm_arg(ctx, 2);
    uint32_t cmp_va  = vm_arg(ctx, 3);

    if (!base_va || !cmp_va || nmemb < 2u || size == 0u) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }

    uint8_t stack_tmp[256];
    uint8_t *tmp = (size <= sizeof(stack_tmp)) ? stack_tmp : (uint8_t *)malloc(size);
    if (!tmp) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    uint8_t *base = (uint8_t *)vm_ptr(base_va);

    /* In-place heapsort: O(n log n) worst case, O(1) stack, guest pointers always valid */
    for (uint32_t start = nmemb / 2u; start > 0u; ) {
        start--;
        uint32_t root = start;
        while (root * 2u + 1u < nmemb) {
            uint32_t child = root * 2u + 1u;
            uint32_t swap_idx = root;
            if (qsort_cmp(ctx, cmp_va, base_va, size, swap_idx, child) < 0) {
                swap_idx = child;
            }
            if (child + 1u < nmemb &&
                qsort_cmp(ctx, cmp_va, base_va, size, swap_idx, child + 1u) < 0) {
                swap_idx = child + 1u;
            }
            if (swap_idx == root) break;
            guest_swap_bytes(base + (size_t)root * size, base + (size_t)swap_idx * size, size, tmp);
            root = swap_idx;
        }
    }

    for (uint32_t end = nmemb - 1u; end > 0u; end--) {
        guest_swap_bytes(base, base + (size_t)end * size, size, tmp);
        uint32_t root = 0u;
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            uint32_t swap_idx = root;
            if (qsort_cmp(ctx, cmp_va, base_va, size, swap_idx, child) < 0) {
                swap_idx = child;
            }
            if (child + 1u < end &&
                qsort_cmp(ctx, cmp_va, base_va, size, swap_idx, child + 1u) < 0) {
                swap_idx = child + 1u;
            }
            if (swap_idx == root) break;
            guest_swap_bytes(base + (size_t)root * size, base + (size_t)swap_idx * size, size, tmp);
            root = swap_idx;
        }
    }

    if (tmp != stack_tmp) free(tmp);
    vm_ret_cdecl(ctx, 0u);
}

static uint32_t g_rand_seed = 1u;

static void crt_srand(X86Ctx *ctx) {
    uint32_t seed = vm_arg(ctx, 0);
    __atomic_store_n(&g_rand_seed, seed, __ATOMIC_RELAXED);
    vm_ret_cdecl(ctx, 0u);
}

static void crt_rand(X86Ctx *ctx) {
    uint32_t s = __atomic_load_n(&g_rand_seed, __ATOMIC_RELAXED);
    s = s * 214013u + 2531011u;
    __atomic_store_n(&g_rand_seed, s, __ATOMIC_RELAXED);
    vm_ret_cdecl(ctx, (s >> 16) & 0x7FFFu);
}

static void crt_errno(X86Ctx *ctx) {
    int slot = (ctx && ctx->thread_slot >= 0 && ctx->thread_slot < VM_MAX_THREADS)
             ? ctx->thread_slot : 0;
    vm_ret_cdecl(ctx, g_errno_va + (uint32_t)slot * 4u);
}

static void crt_initterm(X86Ctx *ctx) {
    uint32_t start_va = vm_arg(ctx, 0);
    uint32_t end_va   = vm_arg(ctx, 1);
    for (uint32_t p = start_va; p < end_va; p += 4u) {
        uint32_t fn_va = vm_r32(p);
        if (fn_va != 0u) {
            vm_call_guest_cdecl(ctx, fn_va, 0, NULL);
        }
    }
    vm_ret_cdecl(ctx, 0u);
}

static void crt_onexit(X86Ctx *ctx) {
    uint32_t fn_va = vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, fn_va);
}

static void crt_dllonexit(X86Ctx *ctx) {
    uint32_t fn_va = vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, fn_va);
}

static void crt_lock(X86Ctx *ctx) {
    uint32_t id = vm_arg(ctx, 0) % CRT_NUM_LOCKS;
    pthread_mutex_lock(&g_crt_locks[id]);
    vm_ret_cdecl(ctx, 0u);
}

static void crt_unlock(X86Ctx *ctx) {
    uint32_t id = vm_arg(ctx, 0) % CRT_NUM_LOCKS;
    pthread_mutex_unlock(&g_crt_locks[id]);
    vm_ret_cdecl(ctx, 0u);
}

static int32_t stream_get_fd(uint32_t stream_va) {
    if (!stream_va || stream_va < VM_GUARD_END) return -1;
    return (int32_t)vm_r32(stream_va + 16u); /* MSVC FILE::_file at +16 */
}

static void crt_fread(X86Ctx *ctx) {
    uint32_t ptr_va    = vm_arg(ctx, 0);
    uint32_t size      = vm_arg(ctx, 1);
    uint32_t count     = vm_arg(ctx, 2);
    uint32_t stream_va = vm_arg(ctx, 3);

    if (!ptr_va || size == 0u || count == 0u || !stream_va) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    int32_t fd = stream_get_fd(stream_va);
    if (fd < 3) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    size_t total = (size_t)size * (size_t)count;
    ssize_t n = read((int)fd, vm_ptr(ptr_va), total);
    if (n <= 0) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    vm_ret_cdecl(ctx, (uint32_t)((size_t)n / size));
}

static void crt_fwrite(X86Ctx *ctx) {
    uint32_t ptr_va    = vm_arg(ctx, 0);
    uint32_t size      = vm_arg(ctx, 1);
    uint32_t count     = vm_arg(ctx, 2);
    uint32_t stream_va = vm_arg(ctx, 3);

    if (!ptr_va || size == 0u || count == 0u || !stream_va) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    int32_t fd = stream_get_fd(stream_va);
    if (fd == 1) {
        size_t w = fwrite(vm_ptr(ptr_va), size, count, stdout);
        vm_ret_cdecl(ctx, (uint32_t)w);
        return;
    }
    if (fd == 2) {
        size_t w = fwrite(vm_ptr(ptr_va), size, count, stderr);
        vm_ret_cdecl(ctx, (uint32_t)w);
        return;
    }
    if (fd >= 3) {
        ssize_t n = write((int)fd, vm_ptr(ptr_va), (size_t)size * (size_t)count);
        vm_ret_cdecl(ctx, n > 0 ? (uint32_t)((size_t)n / size) : 0u);
        return;
    }
    vm_ret_cdecl(ctx, 0u);
}

static void crt_fflush(X86Ctx *ctx) {
    uint32_t stream_va = vm_arg(ctx, 0);
    if (stream_va == 0u) {
        fflush(stdout);
        fflush(stderr);
    } else {
        int32_t fd = stream_get_fd(stream_va);
        if (fd == 1) fflush(stdout);
        else if (fd == 2) fflush(stderr);
    }
    vm_ret_cdecl(ctx, 0u);
}

static void crt_fileno(X86Ctx *ctx) {
    uint32_t stream_va = vm_arg(ctx, 0);
    vm_ret_cdecl(ctx, (uint32_t)stream_get_fd(stream_va));
}

static void crt_isatty(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, 0u);
}

static void crt_write(X86Ctx *ctx) {
    int32_t  fd     = (int32_t)vm_arg(ctx, 0);
    uint32_t buf_va = vm_arg(ctx, 1);
    uint32_t count  = vm_arg(ctx, 2);

    if (!buf_va) {
        crt_set_errno(ctx, EINVAL);
        vm_ret_cdecl(ctx, (uint32_t)-1);
        return;
    }
    if (fd == 1) {
        size_t w = fwrite(vm_ptr(buf_va), 1u, count, stdout);
        vm_ret_cdecl(ctx, (uint32_t)w);
        return;
    }
    if (fd == 2) {
        size_t w = fwrite(vm_ptr(buf_va), 1u, count, stderr);
        vm_ret_cdecl(ctx, (uint32_t)w);
        return;
    }
    if (fd >= 3) {
        ssize_t n = write((int)fd, vm_ptr(buf_va), count);
        if (n < 0) {
            crt_set_errno(ctx, errno);
            vm_ret_cdecl(ctx, (uint32_t)-1);
            return;
        }
        vm_ret_cdecl(ctx, (uint32_t)n);
        return;
    }
    crt_set_errno(ctx, EBADF);
    vm_ret_cdecl(ctx, (uint32_t)-1);
}

static void crt_lseeki64(X86Ctx *ctx) {
    int32_t  fd     = (int32_t)vm_arg(ctx, 0);
    int64_t  offset = (int64_t)((uint64_t)vm_arg(ctx, 1) | ((uint64_t)vm_arg(ctx, 2) << 32));
    int32_t  origin = (int32_t)vm_arg(ctx, 3);

    int whence;
    if (origin == 0) whence = SEEK_SET;
    else if (origin == 1) whence = SEEK_CUR;
    else if (origin == 2) whence = SEEK_END;
    else {
        crt_set_errno(ctx, EINVAL);
        ctx->edx = 0xFFFFFFFFu;
        vm_ret_cdecl(ctx, 0xFFFFFFFFu);
        return;
    }

    if (fd < 3) {
        crt_set_errno(ctx, EBADF);
        ctx->edx = 0xFFFFFFFFu;
        vm_ret_cdecl(ctx, 0xFFFFFFFFu);
        return;
    }

    off_t pos = lseek((int)fd, (off_t)offset, whence);
    if (pos == (off_t)-1) {
        crt_set_errno(ctx, errno);
        ctx->edx = 0xFFFFFFFFu;
        vm_ret_cdecl(ctx, 0xFFFFFFFFu);
        return;
    }
    uint64_t res = (uint64_t)(int64_t)pos;
    ctx->edx = (uint32_t)(res >> 32);
    vm_ret_cdecl(ctx, (uint32_t)res);
}

static void crt_getenv(X86Ctx *ctx) {
    uint32_t name_va = vm_arg(ctx, 0);
    if (!name_va) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    const char *name = vm_cstr(name_va);
    if (strcasecmp(name, "TEMP") == 0 || strcasecmp(name, "TMP") == 0) {
        vm_ret_cdecl(ctx, g_env_temp_va);
        return;
    }
    if (strcasecmp(name, "PATH") == 0) {
        vm_ret_cdecl(ctx, g_env_path_va);
        return;
    }
    vm_ret_cdecl(ctx, 0u);
}

static void crt_setlocale(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, g_locale_c_va);
}

static void crt_abort(X86Ctx *ctx) {
    (void)ctx;
    vm_panic("msvcrt abort() called");
}

static void crt_exit(X86Ctx *ctx) {
    int32_t code = (int32_t)vm_arg(ctx, 0);
    VM_LOG("[msvcrt] exit(%d)", code);
    exit((int)code);
}

static void crt_strdate(X86Ctx *ctx) {
    uint32_t buf_va = vm_arg(ctx, 0);
    if (buf_va) {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        snprintf(vm_cstr(buf_va), 9u, "%02d/%02d/%02d",
                 lt.tm_mon + 1, lt.tm_mday, lt.tm_year % 100);
    }
    vm_ret_cdecl(ctx, buf_va);
}

static void crt_strtime(X86Ctx *ctx) {
    uint32_t buf_va = vm_arg(ctx, 0);
    if (buf_va) {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        snprintf(vm_cstr(buf_va), 9u, "%02d:%02d:%02d",
                 lt.tm_hour, lt.tm_min, lt.tm_sec);
    }
    vm_ret_cdecl(ctx, buf_va);
}

static uint32_t g_tempnam_seq = 1u;

static void crt_tempnam(X86Ctx *ctx) {
    uint32_t dir_va = vm_arg(ctx, 0);
    uint32_t pfx_va = vm_arg(ctx, 1);
    const char *dir = (dir_va && vm_cstr(dir_va)[0]) ? vm_cstr(dir_va) : "C:\\Temp";
    const char *pfx = (pfx_va && vm_cstr(pfx_va)[0]) ? vm_cstr(pfx_va) : "tmp";
    uint32_t seq = __atomic_fetch_add(&g_tempnam_seq, 1u, __ATOMIC_RELAXED);
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s\\%s%u.tmp", dir, pfx, seq);
    vm_ret_cdecl(ctx, vm_heap_strdup(tmp));
}

/* =========================================================================
 * Export table (96 function symbols + 3 data symbols = 99 msvcrt.dll exports)
 * ========================================================================= */

static const Win32Export g_crt_exports[] = {
    /* C++ Runtime & SEH (9) */
    { "msvcrt.dll", "??2@YAPAXI@Z",           crt_op_new },
    { "msvcrt.dll", "??3@YAXPAX@Z",           crt_op_delete },
    { "msvcrt.dll", "??1type_info@@UAE@XZ",   crt_type_info_dtor },
    { "msvcrt.dll", "?terminate@@YAXXZ",      crt_terminate },
    { "msvcrt.dll", "_purecall",              crt_purecall },
    { "msvcrt.dll", "_CxxThrowException",     crt_CxxThrowException },
    { "msvcrt.dll", "__CxxFrameHandler",      crt_CxxFrameHandler },
    { "msvcrt.dll", "_XcptFilter",            crt_XcptFilter },
    { "msvcrt.dll", "_amsg_exit",             crt_amsg_exit },

    /* MSVC x87 _CI* Intrinsics (15) */
    { "msvcrt.dll", "_CIacos",                crt__CIacos },
    { "msvcrt.dll", "_CIasin",                crt__CIasin },
    { "msvcrt.dll", "_CIatan",                crt__CIatan },
    { "msvcrt.dll", "_CIcos",                 crt__CIcos },
    { "msvcrt.dll", "_CIcosh",                crt__CIcosh },
    { "msvcrt.dll", "_CIexp",                 crt__CIexp },
    { "msvcrt.dll", "_CIlog",                 crt__CIlog },
    { "msvcrt.dll", "_CIsin",                 crt__CIsin },
    { "msvcrt.dll", "_CIsinh",                crt__CIsinh },
    { "msvcrt.dll", "_CIsqrt",                crt__CIsqrt },
    { "msvcrt.dll", "_CItan",                 crt__CItan },
    { "msvcrt.dll", "_CItanh",                crt__CItanh },
    { "msvcrt.dll", "_CIatan2",               crt__CIatan2 },
    { "msvcrt.dll", "_CIfmod",                crt__CIfmod },
    { "msvcrt.dll", "_CIpow",                 crt__CIpow },

    /* Floating-point & Math (12) */
    { "msvcrt.dll", "floor",                  crt_floor },
    { "msvcrt.dll", "ceil",                   crt_ceil },
    { "msvcrt.dll", "frexp",                  crt_frexp },
    { "msvcrt.dll", "ldexp",                  crt_ldexp },
    { "msvcrt.dll", "modf",                   crt_modf },
    { "msvcrt.dll", "atof",                   crt_atof },
    { "msvcrt.dll", "strtod",                 crt_strtod },
    { "msvcrt.dll", "_isnan",                 crt_isnan },
    { "msvcrt.dll", "_finite",                crt_finite },
    { "msvcrt.dll", "_fpclass",               crt_fpclass },
    { "msvcrt.dll", "_clearfp",               crt_clearfp },
    { "msvcrt.dll", "_controlfp",             crt_controlfp },

    /* Allocation, Memory, String & Conversion (33) */
    { "msvcrt.dll", "malloc",                 crt_malloc },
    { "msvcrt.dll", "calloc",                 crt_calloc },
    { "msvcrt.dll", "realloc",                crt_realloc },
    { "msvcrt.dll", "free",                   crt_free },
    { "msvcrt.dll", "memcpy",                 crt_memcpy },
    { "msvcrt.dll", "memmove",                crt_memmove },
    { "msvcrt.dll", "memset",                 crt_memset },
    { "msvcrt.dll", "strchr",                 crt_strchr },
    { "msvcrt.dll", "strrchr",                crt_strrchr },
    { "msvcrt.dll", "strstr",                 crt_strstr },
    { "msvcrt.dll", "strncmp",                crt_strncmp },
    { "msvcrt.dll", "_stricmp",               crt_stricmp },
    { "msvcrt.dll", "_strnicmp",              crt_strnicmp },
    { "msvcrt.dll", "_strdup",                crt_strdup },
    { "msvcrt.dll", "atoi",                   crt_atoi },
    { "msvcrt.dll", "atol",                   crt_atol },
    { "msvcrt.dll", "_itoa",                  crt_itoa },
    { "msvcrt.dll", "_ultoa",                 crt_ultoa },
    { "msvcrt.dll", "tolower",                crt_tolower },
    { "msvcrt.dll", "toupper",                crt_toupper },
    { "msvcrt.dll", "isalnum",                crt_isalnum },
    { "msvcrt.dll", "isalpha",                crt_isalpha },
    { "msvcrt.dll", "isdigit",                crt_isdigit },
    { "msvcrt.dll", "isleadbyte",             crt_isleadbyte },
    { "msvcrt.dll", "isspace",                crt_isspace },
    { "msvcrt.dll", "isxdigit",               crt_isxdigit },
    { "msvcrt.dll", "iswalpha",               crt_iswalpha },
    { "msvcrt.dll", "iswdigit",               crt_iswdigit },
    { "msvcrt.dll", "iswpunct",               crt_iswpunct },
    { "msvcrt.dll", "iswspace",               crt_iswspace },
    { "msvcrt.dll", "wcstombs",               crt_wcstombs },
    { "msvcrt.dll", "wctomb",                 crt_wctomb },
    { "msvcrt.dll", "_mbstrlen",              crt_mbstrlen },

    /* Formatted I/O (4) */
    { "msvcrt.dll", "_snprintf",              crt_snprintf },
    { "msvcrt.dll", "_vsnprintf",             crt_vsnprintf },
    { "msvcrt.dll", "_vsnwprintf",            crt_vsnwprintf },
    { "msvcrt.dll", "sscanf",                 crt_sscanf },

    /* Sorting, Random, Stdio, CRT Lifecycle & Misc (23) */
    { "msvcrt.dll", "qsort",                  crt_qsort },
    { "msvcrt.dll", "rand",                   crt_rand },
    { "msvcrt.dll", "srand",                  crt_srand },
    { "msvcrt.dll", "_errno",                 crt_errno },
    { "msvcrt.dll", "_initterm",              crt_initterm },
    { "msvcrt.dll", "_onexit",                crt_onexit },
    { "msvcrt.dll", "__dllonexit",            crt_dllonexit },
    { "msvcrt.dll", "_lock",                  crt_lock },
    { "msvcrt.dll", "_unlock",                crt_unlock },
    { "msvcrt.dll", "fread",                  crt_fread },
    { "msvcrt.dll", "fwrite",                 crt_fwrite },
    { "msvcrt.dll", "fflush",                 crt_fflush },
    { "msvcrt.dll", "_fileno",                crt_fileno },
    { "msvcrt.dll", "_isatty",                crt_isatty },
    { "msvcrt.dll", "_write",                 crt_write },
    { "msvcrt.dll", "_lseeki64",              crt_lseeki64 },
    { "msvcrt.dll", "getenv",                 crt_getenv },
    { "msvcrt.dll", "setlocale",              crt_setlocale },
    { "msvcrt.dll", "abort",                  crt_abort },
    { "msvcrt.dll", "exit",                   crt_exit },
    { "msvcrt.dll", "_strdate",               crt_strdate },
    { "msvcrt.dll", "_strtime",               crt_strtime },
    { "msvcrt.dll", "_tempnam",               crt_tempnam },

    { NULL, NULL, NULL }
};

void win32_init_crt(void) {
    if (!g_crt_locks_init) {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        for (int i = 0; i < CRT_NUM_LOCKS; i++) {
            pthread_mutex_init(&g_crt_locks[i], &attr);
        }
        pthread_mutexattr_destroy(&attr);
        g_crt_locks_init = true;
    }

    if (!g_iob_va) {
        /* 20 MSVC x86 FILE structs (32 bytes each = 640 bytes) */
        g_iob_va = vm_misc_alloc(20u * 32u, 16u);
        memset(vm_ptr(g_iob_va), 0, 20u * 32u);
        for (uint32_t i = 0; i < 20u; i++) {
            uint32_t fva = g_iob_va + i * 32u;
            if (i == 0u) {
                vm_w32(fva + 12u, 0x0001u); /* _IOREAD */
                vm_w32(fva + 16u, 0u);      /* _file = 0 (stdin) */
            } else if (i == 1u || i == 2u) {
                vm_w32(fva + 12u, 0x0002u); /* _IOWRT */
                vm_w32(fva + 16u, i);       /* _file = 1/2 (stdout/stderr) */
            } else {
                vm_w32(fva + 16u, 0xFFFFFFFFu);
            }
        }
    }

    if (!g_badioinfo_va) {
        /* 36-byte ioinfo struct: osfhnd = INVALID_HANDLE_VALUE, osfile = 0 */
        g_badioinfo_va = vm_misc_alloc(36u, 8u);
        memset(vm_ptr(g_badioinfo_va), 0, 36u);
        vm_w32(g_badioinfo_va + 0u, W32_INVALID_HANDLE_VALUE);
        vm_w8(g_badioinfo_va + 4u, 0u);
    }

    if (!g_pioinfo_va) {
        /* 64-entry pointer table (256 bytes); slot 0 -> 64 ioinfo structs (64 * 36 bytes) */
        g_pioinfo_va = vm_misc_alloc(64u * 4u, 8u);
        memset(vm_ptr(g_pioinfo_va), 0, 64u * 4u);

        uint32_t block0_va = vm_misc_alloc(64u * 36u, 8u);
        memset(vm_ptr(block0_va), 0, 64u * 36u);
        for (uint32_t i = 0; i < 64u; i++) {
            uint32_t e = block0_va + i * 36u;
            vm_w32(e + 0u, W32_INVALID_HANDLE_VALUE);
            vm_w8(e + 4u, 0u);
        }
        /* Mark stdin(0), stdout(1), stderr(2) open (FOPEN=0x01 | FDEV=0x40) */
        vm_w32(block0_va + 0u * 36u, W32_STD_INPUT_HANDLE);
        vm_w8(block0_va  + 0u * 36u + 4u, 0x41u);
        vm_w32(block0_va + 1u * 36u, W32_STD_OUTPUT_HANDLE);
        vm_w8(block0_va  + 1u * 36u + 4u, 0x41u);
        vm_w32(block0_va + 2u * 36u, W32_STD_ERROR_HANDLE);
        vm_w8(block0_va  + 2u * 36u + 4u, 0x41u);

        vm_w32(g_pioinfo_va + 0u, block0_va);
    }

    if (!g_errno_va) {
        g_errno_va = vm_misc_alloc(VM_MAX_THREADS * 4u, 4u);
        memset(vm_ptr(g_errno_va), 0, VM_MAX_THREADS * 4u);
    }

    if (!g_locale_c_va) {
        g_locale_c_va = vm_misc_alloc(4u, 4u);
        memcpy(vm_ptr(g_locale_c_va), "C", 2u);

        static const char k_temp[] = "C:\\Temp";
        g_env_temp_va = vm_misc_alloc((uint32_t)sizeof(k_temp), 4u);
        memcpy(vm_ptr(g_env_temp_va), k_temp, sizeof(k_temp));

        static const char k_path[] = "C:\\LEGOBatman3";
        g_env_path_va = vm_misc_alloc((uint32_t)sizeof(k_path), 4u);
        memcpy(vm_ptr(g_env_path_va), k_path, sizeof(k_path));
    }

    /* Register 3 guest data exports */
    win32_register_data_export("msvcrt.dll", "_iob",        g_iob_va);
    win32_register_data_export("msvcrt.dll", "__badioinfo", g_badioinfo_va);
    win32_register_data_export("msvcrt.dll", "__pioinfo",   g_pioinfo_va);

    /* Register 96 function exports */
    win32_register_exports(g_crt_exports);
}
