/*
 * Clean-room x86-32 static recompilation VM ABI & CPU state contract.
 * Original implementation for lb3-clean.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <limits.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef VM_MUSTTAIL
#if defined(__clang__)
#define VM_MUSTTAIL __attribute__((musttail))
#else
#define VM_MUSTTAIL
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Guest 32-bit virtual address space layout ---- */
#define VM_GUARD_END        0x00010000u  /* Null-page guard (PROT_NONE) */
#define VM_EXE_BASE         0x00400000u  /* LEGOBatman3.exe preferred base */
#define VM_D3DX9_BASE       0x08000000u  /* Relocated d3dx9_43.dll */
#define VM_D3DC_BASE        0x09000000u  /* Relocated D3DCompiler_43.dll */

#define VM_STACK_REGION     0x12000000u  /* 32 thread stacks x 4 MiB = 128 MiB */
#define VM_STACK_STRIDE     0x00400000u
#define VM_MAX_THREADS      32

#define VM_SYS_REGION       0x1A000000u  /* TEBs, PEB, TLS init, command lines */
#define VM_TEB_BASE         0x1A000000u  /* 32 x 4 KiB = 0x20000 */
#define VM_TEB_STRIDE       0x00001000u
#define VM_PEB_ADDR         0x1A080000u
#define VM_MISC_ADDR        0x1A090000u

#define VM_HEAP_START       0x20000000u  /* 1 GiB guest heap allocator */
#define VM_HEAP_LIMIT       0x60000000u

#define VM_VALLOC_START     0x60000000u  /* 2 GiB VirtualAlloc page pool */
#define VM_VALLOC_LIMIT     0xE0000000u

#define VM_THUNK_BASE       0xFE000000u  /* Host API thunk table (id * 4) */
#define VM_THUNK_LIMIT      0xFEFF0000u
#define VM_SENTINEL_RET     0xFEFFFFFCu  /* Return sentinel for host->guest calls */

#define VM_COM_BASE         0xFF000000u  /* Guest COM proxy objects & vtables */

/* ---- 128-bit XMM register representation ---- */
typedef union XmmReg {
    float    f32[4];
    double   f64[2];
    int32_t  i32[4];
    uint32_t u32[4];
    int64_t  i64[2];
    uint64_t u64[2];
    int16_t  i16[8];
    uint16_t u16[8];
    int8_t   i8[16];
    uint8_t  u8[16];
} XmmReg;

/* ---- x86-32 Guest CPU execution context ---- */
typedef struct X86Ctx {
    /* General-purpose 32-bit registers */
    uint32_t eax, ecx, edx, ebx;
    uint32_t esp, ebp, esi, edi;

    /* Explicit status & control flags (0 or 1) */
    uint8_t cf, pf, af, zf, sf, of, df;
    uint8_t _pad0;

    /* x87 FPU register file and control/status */
    double   st[8];
    uint16_t fpu_cw;
    uint16_t fpu_sw;
    uint8_t  fpu_top;
    uint8_t  _pad1[3];

    /* SSE / SSE2 registers */
    XmmReg   xmm[8] __attribute__((aligned(16)));
    uint32_t mxcsr;

    /* Thread identity & per-thread indirect-call L1 cache */
    uint32_t teb_va;
    uint32_t tid;
    int32_t  thread_slot;
    void    *ic_table;
} X86Ctx;

typedef void (*VmFunc)(X86Ctx *ctx);
typedef void (*HostThunkFn)(X86Ctx *ctx);

/* ---- Guest 4 GiB flat memory arena ---- */
extern uint8_t *g_vm_mem;

static inline uint8_t *vm_arena(void) __attribute__((const, always_inline));
static inline uint8_t *vm_arena(void) {
    return g_vm_mem;
}

static inline void *vm_ptr(uint32_t va) {
    return va ? (void *)(vm_arena() + va) : NULL;
}

static inline char *vm_cstr(uint32_t va) {
    return va ? (char *)(vm_arena() + va) : NULL;
}

/* Strict-aliasing-safe little-endian guest memory accessors */
static inline uint8_t vm_r8(uint32_t va) {
    return vm_arena()[va];
}
static inline uint16_t vm_r16(uint32_t va) {
    uint16_t v;
    memcpy(&v, vm_arena() + va, sizeof(v));
    return v;
}
static inline uint32_t vm_r32(uint32_t va) {
    uint32_t v;
    memcpy(&v, vm_arena() + va, sizeof(v));
    return v;
}
static inline uint64_t vm_r64(uint32_t va) {
    uint64_t v;
    memcpy(&v, vm_arena() + va, sizeof(v));
    return v;
}
static inline float vm_rf32(uint32_t va) {
    float v;
    memcpy(&v, vm_arena() + va, sizeof(v));
    return v;
}
static inline double vm_rf64(uint32_t va) {
    double v;
    memcpy(&v, vm_arena() + va, sizeof(v));
    return v;
}
static inline XmmReg vm_r128(uint32_t va) {
    XmmReg v;
    memcpy(&v, vm_arena() + va, sizeof(v));
    return v;
}

static inline void vm_w8(uint32_t va, uint8_t v) {
    vm_arena()[va] = v;
}
static inline void vm_w16(uint32_t va, uint16_t v) {
    memcpy(vm_arena() + va, &v, sizeof(v));
}
static inline void vm_w32(uint32_t va, uint32_t v) {
    memcpy(vm_arena() + va, &v, sizeof(v));
}
static inline void vm_w64(uint32_t va, uint64_t v) {
    memcpy(vm_arena() + va, &v, sizeof(v));
}
static inline void vm_wf32(uint32_t va, float v) {
    memcpy(vm_arena() + va, &v, sizeof(v));
}
static inline void vm_wf64(uint32_t va, double v) {
    memcpy(vm_arena() + va, &v, sizeof(v));
}
static inline void vm_w128(uint32_t va, XmmReg v) {
    memcpy(vm_arena() + va, &v, sizeof(v));
}

/* ---- Stack & calling-convention helpers ---- */
static inline void vm_push32(X86Ctx *ctx, uint32_t v) {
    ctx->esp -= 4u;
    vm_w32(ctx->esp, v);
}
static inline uint32_t vm_pop32(X86Ctx *ctx) {
    uint32_t v = vm_r32(ctx->esp);
    ctx->esp += 4u;
    return v;
}
static inline uint32_t vm_arg(const X86Ctx *ctx, uint32_t idx) {
    return vm_r32(ctx->esp + 4u + 4u * idx);
}
static inline float vm_argf(const X86Ctx *ctx, uint32_t idx) {
    return vm_rf32(ctx->esp + 4u + 4u * idx);
}
static inline double vm_argd(const X86Ctx *ctx, uint32_t idx) {
    return vm_rf64(ctx->esp + 4u + 4u * idx);
}
static inline void vm_ret_stdcall(X86Ctx *ctx, uint32_t ret, uint32_t nargs) {
    ctx->eax = ret;
    ctx->esp += 4u + 4u * nargs;
}
static inline void vm_ret_cdecl(X86Ctx *ctx, uint32_t ret) {
    ctx->eax = ret;
    ctx->esp += 4u;
}

/* ---- Register sub-field helpers ---- */
static inline uint16_t vm_lo16(uint32_t r) { return (uint16_t)(r & 0xFFFFu); }
static inline uint8_t  vm_lo8(uint32_t r)  { return (uint8_t)(r & 0xFFu); }
static inline uint8_t  vm_hi8(uint32_t r)  { return (uint8_t)((r >> 8) & 0xFFu); }
static inline uint32_t vm_set_lo16(uint32_t r, uint16_t v) { return (r & 0xFFFF0000u) | (uint32_t)v; }
static inline uint32_t vm_set_lo8(uint32_t r, uint8_t v)   { return (r & 0xFFFFFF00u) | (uint32_t)v; }
static inline uint32_t vm_set_hi8(uint32_t r, uint8_t v)   { return (r & 0xFFFF00FFu) | ((uint32_t)v << 8); }

/* ---- Parity lookup ---- */
static inline uint8_t vm_parity8(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (uint8_t)((~v) & 1u);
}

/* ---- x87 FPU stack helpers (inlined for hot path) ---- */
static inline double vm_fpu_get(const X86Ctx *ctx, int i) {
    return ctx->st[(ctx->fpu_top + (uint8_t)i) & 7u];
}
static inline void vm_fpu_set(X86Ctx *ctx, int i, double v) {
    ctx->st[(ctx->fpu_top + (uint8_t)i) & 7u] = v;
}
static inline void vm_fpu_push(X86Ctx *ctx, double v) {
    ctx->fpu_top = (uint8_t)((ctx->fpu_top - 1u) & 7u);
    ctx->st[ctx->fpu_top] = v;
}
static inline double vm_fpu_pop(X86Ctx *ctx) {
    double v = ctx->st[ctx->fpu_top];
    ctx->fpu_top = (uint8_t)((ctx->fpu_top + 1u) & 7u);
    return v;
}

/* Hot x87 comparisons & hardware rounding inlined for ARM64 frintn/fcmp */
static inline void vm_fpu_cmp(X86Ctx *ctx, double a, double b) {
    uint16_t sw = (uint16_t)(ctx->fpu_sw & ~0x4700u);
    if (__builtin_expect(__builtin_isnan(a) || __builtin_isnan(b), 0)) {
        sw |= 0x4500u; /* C3 | C2 | C0 */
    } else if (a > b) {
        /* 0 */
    } else if (a < b) {
        sw |= 0x0100u; /* C0 */
    } else {
        sw |= 0x4000u; /* C3 */
    }
    ctx->fpu_sw = sw;
}

static inline void vm_fpu_cmpi(X86Ctx *ctx, double a, double b) {
    ctx->of = 0u;
    ctx->sf = 0u;
    ctx->af = 0u;
    if (__builtin_expect(__builtin_isnan(a) || __builtin_isnan(b), 0)) {
        ctx->zf = 1u;
        ctx->pf = 1u;
        ctx->cf = 1u;
    } else if (a > b) {
        ctx->zf = 0u;
        ctx->pf = 0u;
        ctx->cf = 0u;
    } else if (a < b) {
        ctx->zf = 0u;
        ctx->pf = 0u;
        ctx->cf = 1u;
    } else {
        ctx->zf = 1u;
        ctx->pf = 0u;
        ctx->cf = 0u;
    }
}

static inline double vm_fpu_rndint(const X86Ctx *ctx, double v) {
    unsigned rc = (ctx->fpu_cw >> 10) & 3u;
    if (__builtin_expect(rc == 0u, 1)) return rint(v);
    if (rc == 1u) return floor(v);
    if (rc == 2u) return ceil(v);
    return trunc(v);
}

static inline int64_t vm_fpu_round_int(const X86Ctx *ctx, double v) {
    double r = vm_fpu_rndint(ctx, v);
    if (__builtin_expect(__builtin_isnan(r) || r >= 9223372036854775808.0 || r < -9223372036854775808.0, 0)) {
        return INT64_MIN;
    }
    return (int64_t)r;
}

/* x87 transcendentals / init (vm/x87_math.c) */
void    vm_fpu_init(X86Ctx *ctx);
void    vm_fpu_fxam(X86Ctx *ctx, double v);
double  vm_fpu_fprem(X86Ctx *ctx, double a, double b, bool ieee_rem);
double  vm_fpu_f2xm1(double x);
double  vm_fpu_fyl2x(double y, double x);
double  vm_fpu_fscale(double st0, double st1);

/* ---- Dispatch & execution table ---- */
typedef struct VmFuncEntry {
    uint32_t va;
    VmFunc   fn;
} VmFuncEntry;

void     vm_dispatch_init(void);
void     vm_dispatch_register_table(const VmFuncEntry *entries, size_t count);
void     vm_dispatch_override(uint32_t va, VmFunc fn);
VmFunc   vm_dispatch_lookup(uint32_t va);
void     vm_icall(X86Ctx *ctx, uint32_t target_va);
uint32_t vm_call_guest(X86Ctx *ctx, uint32_t fn_va, int nargs, const uint32_t *args);
uint32_t vm_call_guest_cdecl(X86Ctx *ctx, uint32_t fn_va, int nargs, const uint32_t *args);

/* ---- Host thunk registration ---- */
uint32_t vm_register_thunk(HostThunkFn fn, const char *label);
void     vm_invoke_thunk(X86Ctx *ctx, uint32_t thunk_va);

/* ---- Guest memory allocators (vm/arena.c) ---- */
void     vm_arena_init(void);
uint32_t vm_heap_alloc(uint32_t size, bool zero_init);
uint32_t vm_heap_realloc(uint32_t ptr, uint32_t size, bool zero_init);
void     vm_heap_free(uint32_t ptr);
uint32_t vm_heap_size(uint32_t ptr);
uint32_t vm_heap_strdup(const char *s);
uint32_t vm_valloc(uint32_t hint_va, uint32_t size);
bool     vm_vfree(uint32_t va);
uint32_t vm_misc_alloc(uint32_t size, uint32_t align);

/* ---- Thread / CPU lifecycle (vm/loader.c) ---- */
X86Ctx  *vm_ctx_alloc(void);
void     vm_ctx_init_thread(X86Ctx *ctx);
void     vm_ctx_release_thread(X86Ctx *ctx);
X86Ctx  *vm_ctx_current(void);
void     vm_set_last_error(X86Ctx *ctx, uint32_t err);
uint32_t vm_get_last_error(const X86Ctx *ctx);

/* ---- PE32 module loader (vm/loader.c) ---- */
typedef struct VmModule {
    char     name[128];
    uint32_t base_va;
    uint32_t image_size;
    uint32_t entry_va;
    uint32_t rsrc_va;
    uint32_t rsrc_size;
    uint32_t export_va;
    uint32_t export_size;
    uint32_t tls_va;
} VmModule;

const VmModule *vm_load_pe(const char *path, uint32_t target_base, bool run_dllmain, X86Ctx *ctx);
const VmModule *vm_find_module(const char *name);
const VmModule *vm_find_module_by_base(uint32_t base);
uint32_t        vm_resolve_pe_export(const VmModule *mod, const char *name_or_ord);

/* ---- Logging & runtime paths ---- */
extern int  g_vm_log_level;
extern char g_vm_game_dir[1024];
extern char g_vm_save_dir[1024];

#define VM_LOG(...) do { if (g_vm_log_level > 0) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define VM_TRACE(...) do { if (g_vm_log_level > 1) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
void vm_panic(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

/* ---- Performance / Eco mode ---- */
int  vm_target_fps(void);
void vm_set_target_fps(int fps);
int  vm_eco_mode(void);
void vm_apply_worker_affinity(int prefer_little);

/* ---- Native ARM64 accelerators (vm/native_accel.c) ---- */
void vm_register_native_accels(void);

#ifdef __cplusplus
}
#endif
