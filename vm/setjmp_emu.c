/*
 * Clean-room Win32 _setjmp3 / _setjmp / longjmp emulation for lb3-clean.
 *
 * On AArch64, vm_icall -> vm_invoke_thunk -> vm_setjmp3_trampoline uses
 * musttail so the host CPU enters vm_setjmp3_trampoline with the lifted
 * caller's exact untouched callee-saved registers, frame pointer, link
 * register, and stack pointer.
 */
#include "recomp_abi.h"
#include "win32_api.h"
#include "vm_internal.h"

#include <pthread.h>
#if !defined(__aarch64__)
#include <setjmp.h>
#endif

#define SETJMP_MAX_SLOTS 512

typedef struct SetjmpSlot {
    bool     used;
    uint32_t tid;
    uint32_t env_va;
    uint64_t seq;

    /* Saved x86-32 guest state */
    uint32_t ebx;
    uint32_t esi;
    uint32_t edi;
    uint32_t ebp;
    uint32_t esp;
    uint32_t eip;
    uint32_t seh_head;
    uint16_t fpu_cw;
    uint8_t  fpu_top;
    uint32_t mxcsr;

    /* Saved host resume context */
#if defined(__aarch64__)
    /* x19..x28 (10), x29, x30, sp (3), d8..d15 (8) = 21 x 8 = 168 bytes */
    uint64_t host_regs[22] __attribute__((aligned(16)));
#else
#if defined(_WIN32)
    jmp_buf  host_jb;
#else
    sigjmp_buf host_jb;
#endif
#endif
} SetjmpSlot;

uint32_t g_vm_setjmp_thunk_va  = 0u;
uint32_t g_vm_setjmp3_thunk_va = 0u;

static pthread_mutex_t s_setjmp_mu = PTHREAD_MUTEX_INITIALIZER;
static SetjmpSlot      s_slots[SETJMP_MAX_SLOTS];
static uint64_t        s_seq = 0u;

static SetjmpSlot *alloc_or_reuse_slot(uint32_t tid, uint32_t env_va) {
    SetjmpSlot *free_slot = NULL;
    SetjmpSlot *oldest_slot = &s_slots[0];

    for (int i = 0; i < SETJMP_MAX_SLOTS; i++) {
        SetjmpSlot *s = &s_slots[i];
        if (s->used) {
            if (s->tid == tid && s->env_va == env_va) {
                return s;
            }
            if (s->seq < oldest_slot->seq) {
                oldest_slot = s;
            }
        } else if (free_slot == NULL) {
            free_slot = s;
        }
    }
    return (free_slot != NULL) ? free_slot : oldest_slot;
}

static SetjmpSlot *vm_setjmp3_prepare_slot(X86Ctx *ctx) {
    uint32_t ret_eip  = vm_r32(ctx->esp);
    uint32_t env_va   = vm_arg(ctx, 0u);
    uint32_t ret_esp  = ctx->esp + 4u;
    uint32_t seh_head = ctx->teb_va ? vm_r32(ctx->teb_va) : 0xFFFFFFFFu;

    if (env_va == 0u) {
        vm_panic("[setjmp] NULL jmp_buf (eip=0x%08X, tid=%u)", ret_eip, ctx->tid);
    }

    /* Populate standard Win32 x86 _JUMP_BUFFER layout in guest memory */
    vm_w32(env_va + 0x00u, ctx->ebp);
    vm_w32(env_va + 0x04u, ctx->ebx);
    vm_w32(env_va + 0x08u, ctx->edi);
    vm_w32(env_va + 0x0Cu, ctx->esi);
    vm_w32(env_va + 0x10u, ret_esp);
    vm_w32(env_va + 0x14u, ret_eip);
    vm_w32(env_va + 0x18u, seh_head);
    vm_w32(env_va + 0x1Cu, 0xFFFFFFFFu);
    vm_w32(env_va + 0x20u, 0x56433230u); /* "VC20" */

    pthread_mutex_lock(&s_setjmp_mu);
    SetjmpSlot *slot = alloc_or_reuse_slot(ctx->tid, env_va);
    slot->used     = true;
    slot->tid      = ctx->tid;
    slot->env_va   = env_va;
    slot->seq      = ++s_seq;
    slot->ebx      = ctx->ebx;
    slot->esi      = ctx->esi;
    slot->edi      = ctx->edi;
    slot->ebp      = ctx->ebp;
    slot->esp      = ret_esp;
    slot->eip      = ret_eip;
    slot->seh_head = seh_head;
    slot->fpu_cw   = ctx->fpu_cw;
    slot->fpu_top  = ctx->fpu_top;
    slot->mxcsr    = ctx->mxcsr;
    pthread_mutex_unlock(&s_setjmp_mu);

    ctx->eax = 0u;
    ctx->esp = ret_esp;
    return slot;
}

#if defined(__aarch64__)

static void *vm_setjmp3_prepare(X86Ctx *ctx) __attribute__((used, noinline));
static void *vm_setjmp3_prepare(X86Ctx *ctx) {
    return (void *)vm_setjmp3_prepare_slot(ctx)->host_regs;
}

__attribute__((naked))
void vm_setjmp3_trampoline(X86Ctx *ctx, uint32_t thunk_va) {
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n\t"
        "mov x29, sp\n\t"
        "bl  vm_setjmp3_prepare\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "stp x19, x20, [x0, #0]\n\t"
        "stp x21, x22, [x0, #16]\n\t"
        "stp x23, x24, [x0, #32]\n\t"
        "stp x25, x26, [x0, #48]\n\t"
        "stp x27, x28, [x0, #64]\n\t"
        "stp x29, x30, [x0, #80]\n\t"
        "mov x16, sp\n\t"
        "str x16,      [x0, #96]\n\t"
        "stp d8,  d9,  [x0, #104]\n\t"
        "stp d10, d11, [x0, #120]\n\t"
        "stp d12, d13, [x0, #136]\n\t"
        "stp d14, d15, [x0, #152]\n\t"
        "ret\n\t"
    );
}

__attribute__((noreturn, naked))
static void vm_longjmp_restore(const uint64_t *regs) {
    __asm__ volatile(
        "ldp x19, x20, [x0, #0]\n\t"
        "ldp x21, x22, [x0, #16]\n\t"
        "ldp x23, x24, [x0, #32]\n\t"
        "ldp x25, x26, [x0, #48]\n\t"
        "ldp x27, x28, [x0, #64]\n\t"
        "ldp x29, x30, [x0, #80]\n\t"
        "ldr x16,      [x0, #96]\n\t"
        "ldp d8,  d9,  [x0, #104]\n\t"
        "ldp d10, d11, [x0, #120]\n\t"
        "ldp d12, d13, [x0, #136]\n\t"
        "ldp d14, d15, [x0, #152]\n\t"
        "mov sp,  x16\n\t"
        "ret\n\t"
    );
}

#else

void vm_setjmp3_trampoline(X86Ctx *ctx, uint32_t thunk_va) {
    (void)thunk_va;
    SetjmpSlot *slot = vm_setjmp3_prepare_slot(ctx);
#if defined(_WIN32)
    if (setjmp(slot->host_jb) != 0) {
        return;
    }
#else
    if (sigsetjmp(slot->host_jb, 0) != 0) {
        return;
    }
#endif
}

#endif /* __aarch64__ */

void vm_setjmp3_thunk_marker(X86Ctx *ctx) {
    vm_panic("[setjmp] thunk invoked directly without musttail trampoline (esp=0x%08X, tid=%u)",
             ctx->esp, ctx->tid);
}

static void thunk_longjmp(X86Ctx *ctx) {
    uint32_t env_va = vm_arg(ctx, 0u);
    int32_t  val    = (int32_t)vm_arg(ctx, 1u);
    if (val == 0) {
        val = 1;
    }

    SetjmpSlot saved;
    bool found = false;

    pthread_mutex_lock(&s_setjmp_mu);
    SetjmpSlot *match = NULL;
    SetjmpSlot *any_match = NULL;
    for (int i = 0; i < SETJMP_MAX_SLOTS; i++) {
        SetjmpSlot *s = &s_slots[i];
        if (!s->used || s->env_va != env_va) {
            continue;
        }
        if (s->tid == ctx->tid) {
            match = s;
            break;
        }
        if (any_match == NULL || s->seq > any_match->seq) {
            any_match = s;
        }
    }
    if (match == NULL) {
        match = any_match;
    }
    if (match != NULL) {
        saved = *match;
        found = true;
    }
    pthread_mutex_unlock(&s_setjmp_mu);

    if (!found) {
        vm_panic("[setjmp] longjmp to unregistered jmp_buf 0x%08X (tid=%u)", env_va, ctx->tid);
    }

    ctx->ebx     = saved.ebx;
    ctx->esi     = saved.esi;
    ctx->edi     = saved.edi;
    ctx->ebp     = saved.ebp;
    ctx->esp     = saved.esp;
    ctx->fpu_cw  = saved.fpu_cw;
    ctx->fpu_top = saved.fpu_top;
    ctx->mxcsr   = saved.mxcsr;
    if (ctx->teb_va != 0u) {
        vm_w32(ctx->teb_va, saved.seh_head);
    }
    ctx->eax = (uint32_t)val;

#if defined(__aarch64__)
    vm_longjmp_restore(saved.host_regs);
#elif defined(_WIN32)
    longjmp(saved.host_jb, val);
#else
    siglongjmp(saved.host_jb, val);
#endif
}

void win32_init_setjmp(void) {
    static const Win32Export kExports[] = {
        { "msvcrt.dll", "_setjmp3", vm_setjmp3_thunk_marker },
        { "msvcrt.dll", "_setjmp",  vm_setjmp3_thunk_marker },
        { "msvcrt.dll", "longjmp",  thunk_longjmp },
        { NULL, NULL, NULL }
    };
    win32_register_exports(kExports);
    g_vm_setjmp3_thunk_va = win32_resolve_import_opt("msvcrt.dll", "_setjmp3");
    g_vm_setjmp_thunk_va  = win32_resolve_import_opt("msvcrt.dll", "_setjmp");
    VM_LOG("[setjmp] registered _setjmp3=0x%08X _setjmp=0x%08X",
           g_vm_setjmp3_thunk_va, g_vm_setjmp_thunk_va);
}
