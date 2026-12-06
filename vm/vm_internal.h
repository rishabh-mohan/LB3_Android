/*
 * Internal cross-module VM declarations for lb3-clean/vm/.
 */
#pragma once

#include "recomp_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Per-thread direct-mapped L1 indirect-call inline cache */
#define VM_IC_SIZE  2048u
#define VM_IC_MASK  (VM_IC_SIZE - 1u)

typedef struct VmIcSlot {
    uint32_t va;
    VmFunc   fn;
} VmIcSlot;

/* Per-slot last dispatched guest target VA (lock-free & async-signal-safe) */
extern uint32_t g_vm_last_dispatch_va[VM_MAX_THREADS];

static inline uint32_t vm_get_last_dispatch_va(const X86Ctx *ctx) {
    if (ctx != NULL && (uint32_t)ctx->thread_slot < (uint32_t)VM_MAX_THREADS) {
        return g_vm_last_dispatch_va[ctx->thread_slot];
    }
    return 0u;
}

/* Async-signal-safe current thread context lookup (implemented in vm/loader.c) */
X86Ctx *vm_ctx_current_signal_safe(void);

/* IC lifecycle helpers (implemented in vm/dispatcher.c, used by vm/loader.c) */
void *vm_ic_alloc(void);
void  vm_ic_free(void *ic);
void  vm_ic_invalidate_all(void);

/* Setjmp trampoline hooks (defined in vm/setjmp_emu.c, dispatched via musttail in vm/dispatcher.c) */
extern uint32_t g_vm_setjmp_thunk_va;
extern uint32_t g_vm_setjmp3_thunk_va;
void vm_setjmp3_thunk_marker(X86Ctx *ctx);
void vm_setjmp3_trampoline(X86Ctx *ctx, uint32_t thunk_va);

/* Loader helpers shared with vm/entry.c */
void vm_loader_init(void);
void vm_run_tls_callbacks(const VmModule *mod, X86Ctx *ctx, uint32_t reason);

#ifdef __cplusplus
}
#endif
