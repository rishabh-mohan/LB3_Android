/*
 * Indirect call dispatcher, open-addressed function hash table, per-thread
 * direct-mapped L1 inline cache, and host API thunk registry.
 * Original clean-room implementation for lb3-clean.
 */
#include "vm_internal.h"

#include <pthread.h>

/* ---- Per-slot last dispatched VA (lock-free, avoids emutls on hot path) ---- */
uint32_t g_vm_last_dispatch_va[VM_MAX_THREADS];

/* ---- Host thunk registry (1-based ids 1..16384 -> VM_THUNK_BASE + id * 4) ---- */
#define VM_MAX_THUNKS 16384u

typedef struct VmThunkEntry {
    HostThunkFn fn;
    const char *label;
} VmThunkEntry;

static VmThunkEntry    s_thunks[VM_MAX_THUNKS + 1u];
static uint32_t        s_thunk_count = 0u;
static pthread_mutex_t s_thunk_mu    = PTHREAD_MUTEX_INITIALIZER;

/* ---- Open-addressed power-of-two function dispatch table (262144 slots) ---- */
#define VM_DISPATCH_BITS 18u
#define VM_DISPATCH_SIZE (1u << VM_DISPATCH_BITS) /* 262144 */
#define VM_DISPATCH_MASK (VM_DISPATCH_SIZE - 1u)

static VmFuncEntry     s_dispatch_table[VM_DISPATCH_SIZE];
static pthread_mutex_t s_dispatch_mu = PTHREAD_MUTEX_INITIALIZER;

/* ---- Per-thread L1 inline cache tracking ---- */
static VmIcSlot       *s_ic_tables[VM_MAX_THREADS];
static pthread_mutex_t s_ic_mu = PTHREAD_MUTEX_INITIALIZER;

/* ---- Inline cache lifecycle ---- */

void *vm_ic_alloc(void) {
    VmIcSlot *ic = (VmIcSlot *)calloc((size_t)VM_IC_SIZE, sizeof(VmIcSlot));
    if (ic == NULL) {
        vm_panic("vm_ic_alloc: out of memory allocating %u IC slots", VM_IC_SIZE);
    }

    pthread_mutex_lock(&s_ic_mu);
    bool tracked = false;
    for (size_t i = 0; i < (size_t)VM_MAX_THREADS; i++) {
        if (s_ic_tables[i] == NULL) {
            s_ic_tables[i] = ic;
            tracked = true;
            break;
        }
    }
    pthread_mutex_unlock(&s_ic_mu);

    if (!tracked) {
        VM_LOG("vm_ic_alloc: tracking table full (%d slots); IC %p will not be tracked for invalidation",
               VM_MAX_THREADS, (void *)ic);
    }
    return (void *)ic;
}

void vm_ic_free(void *ic) {
    if (ic == NULL) {
        return;
    }

    pthread_mutex_lock(&s_ic_mu);
    for (size_t i = 0; i < (size_t)VM_MAX_THREADS; i++) {
        if (s_ic_tables[i] == (VmIcSlot *)ic) {
            s_ic_tables[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&s_ic_mu);

    free(ic);
}

void vm_ic_invalidate_all(void) {
    pthread_mutex_lock(&s_ic_mu);
    for (size_t i = 0; i < (size_t)VM_MAX_THREADS; i++) {
        VmIcSlot *tbl = s_ic_tables[i];
        if (tbl != NULL) {
            /* Clear tags before handlers so concurrent readers cannot hit a cleared fn */
            for (uint32_t j = 0u; j < VM_IC_SIZE; j++) {
                __atomic_store_n(&tbl[j].va, 0u, __ATOMIC_RELEASE);
            }
            for (uint32_t j = 0u; j < VM_IC_SIZE; j++) {
                __atomic_store_n(&tbl[j].fn, (VmFunc)NULL, __ATOMIC_RELEASE);
            }
        }
    }
    pthread_mutex_unlock(&s_ic_mu);
}

/* ---- Host thunk registration & invocation ---- */

uint32_t vm_register_thunk(HostThunkFn fn, const char *label) {
    if (fn == NULL) {
        vm_panic("vm_register_thunk: NULL function pointer (label=%s)",
                 label ? label : "<null>");
    }

    pthread_mutex_lock(&s_thunk_mu);
    if (s_thunk_count >= VM_MAX_THUNKS) {
        pthread_mutex_unlock(&s_thunk_mu);
        vm_panic("vm_register_thunk: thunk table full (%u max, label=%s)",
                 VM_MAX_THUNKS, label ? label : "<null>");
    }

    uint32_t id = s_thunk_count + 1u;
    s_thunks[id].label = (label != NULL) ? label : "<unnamed>";
    __atomic_store_n(&s_thunks[id].fn, fn, __ATOMIC_RELEASE);
    __atomic_store_n(&s_thunk_count, id, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_thunk_mu);

    return VM_THUNK_BASE + id * 4u;
}

void vm_invoke_thunk(X86Ctx *ctx, uint32_t thunk_va) {
    uint32_t off = thunk_va - VM_THUNK_BASE;
    if (__builtin_expect(off >= (VM_THUNK_LIMIT - VM_THUNK_BASE) || (off & 3u) != 0u, 0)) {
        vm_panic("vm_invoke_thunk: invalid thunk VA 0x%08X (esp=0x%08X tid=%u)",
                 thunk_va, ctx ? ctx->esp : 0u, ctx ? ctx->tid : 0u);
    }

    uint32_t id = off >> 2;
    if (__builtin_expect(id == 0u || id > VM_MAX_THUNKS, 0)) {
        vm_panic("vm_invoke_thunk: unregistered thunk id=%u VA=0x%08X (esp=0x%08X tid=%u)",
                 id, thunk_va, ctx ? ctx->esp : 0u, ctx ? ctx->tid : 0u);
    }

    /* Thunks are registered once before execution; relaxed load avoids DMB on hot path */
    HostThunkFn fn = __atomic_load_n(&s_thunks[id].fn, __ATOMIC_RELAXED);
    if (__builtin_expect(fn == NULL, 0)) {
        fn = __atomic_load_n(&s_thunks[id].fn, __ATOMIC_ACQUIRE);
        if (fn == NULL) {
            vm_panic("vm_invoke_thunk: NULL thunk handler id=%u VA=0x%08X (%s)",
                     id, thunk_va, s_thunks[id].label ? s_thunks[id].label : "<unnamed>");
        }
    }

    if (__builtin_expect(fn == vm_setjmp3_thunk_marker ||
                         thunk_va == g_vm_setjmp3_thunk_va ||
                         thunk_va == g_vm_setjmp_thunk_va, 0)) {
        VM_MUSTTAIL return vm_setjmp3_trampoline(ctx, thunk_va);
    }

    if (__builtin_expect(g_vm_log_level > 1, 0)) {
        fprintf(stderr, "[thunk] tid=%u 0x%08X %s (esp=0x%08X)\n",
                ctx->tid, thunk_va,
                s_thunks[id].label ? s_thunks[id].label : "<unnamed>",
                ctx->esp);
    }
    fn(ctx);
}

/* ---- Open-addressed function dispatch table ---- */

static inline uint32_t dispatch_hash(uint32_t va) {
    uint32_t h = (va ^ (va >> 16)) * 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h & VM_DISPATCH_MASK;
}

static bool dispatch_insert_locked(uint32_t va, VmFunc fn) {
    uint32_t idx = dispatch_hash(va);
    for (uint32_t probe = 0u; probe < VM_DISPATCH_SIZE; probe++) {
        uint32_t cur_va = s_dispatch_table[idx].va;
        if (cur_va == va) {
            __atomic_store_n(&s_dispatch_table[idx].fn, fn, __ATOMIC_RELEASE);
            return true; /* overwrote existing entry */
        }
        if (cur_va == 0u) {
            __atomic_store_n(&s_dispatch_table[idx].fn, fn, __ATOMIC_RELEASE);
            __atomic_store_n(&s_dispatch_table[idx].va, va, __ATOMIC_RELEASE);
            return false; /* inserted new entry */
        }
        idx = (idx + 1u) & VM_DISPATCH_MASK;
    }
    vm_panic("vm_dispatch: hash table full (%u slots) inserting VA=0x%08X",
             VM_DISPATCH_SIZE, va);
}

void vm_dispatch_init(void) {
    pthread_mutex_lock(&s_dispatch_mu);
    memset(s_dispatch_table, 0, sizeof(s_dispatch_table));
    pthread_mutex_unlock(&s_dispatch_mu);
    vm_ic_invalidate_all();
}

void vm_dispatch_register_table(const VmFuncEntry *entries, size_t count) {
    if (entries == NULL || count == 0u) {
        return;
    }

    bool overwrote = false;
    pthread_mutex_lock(&s_dispatch_mu);
    for (size_t i = 0; i < count; i++) {
        uint32_t va = entries[i].va;
        VmFunc   fn = entries[i].fn;
        if (va == 0u || fn == NULL) {
            continue;
        }
        if (dispatch_insert_locked(va, fn)) {
            overwrote = true;
        }
    }
    pthread_mutex_unlock(&s_dispatch_mu);

    if (overwrote) {
        vm_ic_invalidate_all();
    }
}

void vm_dispatch_override(uint32_t va, VmFunc fn) {
    if (va == 0u) {
        return;
    }

    pthread_mutex_lock(&s_dispatch_mu);
    (void)dispatch_insert_locked(va, fn);
    pthread_mutex_unlock(&s_dispatch_mu);

    vm_ic_invalidate_all();
}

VmFunc vm_dispatch_lookup(uint32_t va) {
    if (__builtin_expect(va == 0u, 0)) {
        return NULL;
    }

    uint32_t idx = dispatch_hash(va);
    for (uint32_t probe = 0u; probe < VM_DISPATCH_SIZE; probe++) {
        uint32_t slot_va = __atomic_load_n(&s_dispatch_table[idx].va, __ATOMIC_ACQUIRE);
        if (slot_va == va) {
            return __atomic_load_n(&s_dispatch_table[idx].fn, __ATOMIC_ACQUIRE);
        }
        if (slot_va == 0u) {
            return NULL;
        }
        idx = (idx + 1u) & VM_DISPATCH_MASK;
    }
    return NULL;
}

/* ---- Indirect call & host->guest entry helpers ---- */

void vm_icall(X86Ctx *ctx, uint32_t target_va) {
    /* Fast path: L1 per-thread direct-mapped inline cache (single comparison) */
    VmIcSlot *ic = (VmIcSlot *)ctx->ic_table;
    if (__builtin_expect(ic != NULL, 1)) {
        uint32_t idx = ((target_va >> 2) ^ (target_va >> 13)) & VM_IC_MASK;
        VmIcSlot *slot = &ic[idx];
        if (__builtin_expect(slot->va == target_va, 1)) {
            VmFunc cached_fn = slot->fn;
            if (__builtin_expect(cached_fn != NULL, 1)) {
                cached_fn(ctx);
                return;
            }
        }
    }

    if (__builtin_expect(target_va == VM_SENTINEL_RET, 0)) {
        return;
    }

    if (__builtin_expect((uint32_t)ctx->thread_slot < (uint32_t)VM_MAX_THREADS, 1)) {
        g_vm_last_dispatch_va[ctx->thread_slot] = target_va;
    }

    if (target_va >= VM_THUNK_BASE && target_va < VM_THUNK_LIMIT) {
        VM_MUSTTAIL return vm_invoke_thunk(ctx, target_va);
    }

    VmFunc fn = vm_dispatch_lookup(target_va);
    if (__builtin_expect(fn != NULL, 1)) {
        if (ic != NULL) {
            uint32_t idx = ((target_va >> 2) ^ (target_va >> 13)) & VM_IC_MASK;
            __atomic_store_n(&ic[idx].fn, fn, __ATOMIC_RELEASE);
            __atomic_store_n(&ic[idx].va, target_va, __ATOMIC_RELEASE);
        }
        fn(ctx);
        return;
    }

    uint32_t ret_va = (g_vm_mem != NULL &&
                       ctx->esp >= VM_GUARD_END && ctx->esp <= 0xFFFFFFFCu)
                      ? vm_r32(ctx->esp)
                      : 0u;
    vm_panic("vm_icall: unknown target VA 0x%08X (caller_ret=0x%08X esp=0x%08X eax=0x%08X ecx=0x%08X tid=%u)",
             target_va, ret_va, ctx->esp, ctx->eax, ctx->ecx, ctx->tid);
}

uint32_t vm_call_guest(X86Ctx *ctx, uint32_t fn_va, int nargs, const uint32_t *args) {
    for (int i = nargs - 1; i >= 0; i--) {
        vm_push32(ctx, args[i]);
    }
    vm_push32(ctx, VM_SENTINEL_RET);
    vm_icall(ctx, fn_va);
    return ctx->eax;
}

uint32_t vm_call_guest_cdecl(X86Ctx *ctx, uint32_t fn_va, int nargs, const uint32_t *args) {
    for (int i = nargs - 1; i >= 0; i--) {
        vm_push32(ctx, args[i]);
    }
    vm_push32(ctx, VM_SENTINEL_RET);
    vm_icall(ctx, fn_va);
    if (nargs > 0) {
        ctx->esp += (uint32_t)nargs * 4u;
    }
    return ctx->eax;
}
