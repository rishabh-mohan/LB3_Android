/*
 * Clean-room Win32 kernel32 threading, synchronization, critical sections,
 * TLS, interlocked atomics, and affinity/eco-mode support for lb3-clean.
 */
#include "win32_internal.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * 1. Helpers: Current Thread ID & Monotonic Condition Variables
 * ============================================================================ */

#define W32_STILL_ACTIVE         259u
#define W32_CREATE_SUSPENDED     0x00000004u
#define W32_MAXIMUM_WAIT_OBJECTS 64u
#define W32_TLS_SLOTS            128u
#define W32_TLS_OUT_OF_INDEXES   0xFFFFFFFFu

static uint32_t current_win_tid(const X86Ctx *ctx) {
    if (ctx && ctx->tid != 0u) return ctx->tid;
    X86Ctx *cur = vm_ctx_current();
    if (cur && cur->tid != 0u) return cur->tid;
    long tid = syscall(SYS_gettid);
    return (tid > 0) ? (uint32_t)tid : 1u;
}

static void init_monotonic_cond(pthread_cond_t *cond) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
}

static void make_monotonic_deadline(uint32_t timeout_ms, struct timespec *out_dl) {
    clock_gettime(CLOCK_MONOTONIC, out_dl);
    uint64_t add_ns = (uint64_t)(timeout_ms % 1000u) * 1000000ULL;
    uint64_t tot_ns = (uint64_t)out_dl->tv_nsec + add_ns;
    out_dl->tv_sec += (time_t)(timeout_ms / 1000u) + (time_t)(tot_ns / 1000000000ULL);
    out_dl->tv_nsec = (long)(tot_ns % 1000000000ULL);
}

/* ============================================================================
 * 2. Unified Waitable Synchronization Object Model (W32SyncObj)
 * ============================================================================ */

typedef struct W32SyncObj {
    W32HandleType      type;
    pthread_mutex_t    lock;        /* object mutex (kept initialized for clean lifecycle) */
    pthread_cond_t     cond;        /* per-object monotonic condvar for single-wait fast wakeup */
    uint32_t           refcount;
    char               name[256];
    struct W32SyncObj *named_next;

    /* Event state */
    bool               manual_reset;
    bool               signaled;

    /* Mutex state */
    uint32_t           owner_tid;
    uint32_t           lock_count;

    /* Semaphore state */
    int32_t            sem_count;
    int32_t            sem_max;

    /* Thread state */
    uint32_t           tid;
    uint32_t           exit_code;
    bool               terminated;
    bool               initialized;
    int                suspend_count;
    int                priority;
    uint32_t           affinity_mask;
    X86Ctx            *tctx;
    uint32_t           start_va;
    uint32_t           param;
} W32SyncObj;

static pthread_once_t  g_sync_once     = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_sync_lock     = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_sync_cond;
static int             g_multi_waiters = 0;
static W32SyncObj     *g_named_head    = NULL;

static _Thread_local W32SyncObj *g_cur_thread_obj = NULL;

static void sync_global_init_once(void) {
    init_monotonic_cond(&g_sync_cond);
}

static inline void sync_ensure_init(void) {
    pthread_once(&g_sync_once, sync_global_init_once);
}

static W32SyncObj *sync_obj_create(W32HandleType type, const char *name) {
    sync_ensure_init();
    W32SyncObj *obj = (W32SyncObj *)calloc(1, sizeof(W32SyncObj));
    if (!obj) return NULL;
    obj->type     = type;
    obj->refcount = 1u;
    pthread_mutex_init(&obj->lock, NULL);
    init_monotonic_cond(&obj->cond);
    if (name && name[0]) {
        snprintf(obj->name, sizeof(obj->name), "%s", name);
    }
    return obj;
}

static void sync_obj_destroy_unlocked(W32SyncObj *obj) {
    if (!obj) return;
    pthread_cond_destroy(&obj->cond);
    pthread_mutex_destroy(&obj->lock);
    free(obj);
}

/* Must be called with g_sync_lock held. Returns true if caller must destroy obj after unlock. */
static bool sync_obj_unref_locked(W32SyncObj *obj) {
    if (!obj || obj->refcount == 0u) return false;
    obj->refcount--;
    if (obj->refcount > 0u) return false;

    if (obj->name[0]) {
        W32SyncObj **pp = &g_named_head;
        while (*pp) {
            if (*pp == obj) {
                *pp = obj->named_next;
                obj->named_next = NULL;
                break;
            }
            pp = &(*pp)->named_next;
        }
    }
    return true;
}

static void sync_obj_handle_close(void *p) {
    W32SyncObj *obj = (W32SyncObj *)p;
    if (!obj) return;
    pthread_mutex_lock(&g_sync_lock);
    bool should_free = sync_obj_unref_locked(obj);
    pthread_mutex_unlock(&g_sync_lock);
    if (should_free) {
        sync_obj_destroy_unlocked(obj);
    }
}

/* Must be called with g_sync_lock held. */
static W32SyncObj *sync_find_named_locked(const char *name) {
    if (!name || !name[0]) return NULL;
    for (W32SyncObj *it = g_named_head; it; it = it->named_next) {
        if (strcmp(it->name, name) == 0) return it;
    }
    return NULL;
}

/* Must be called with g_sync_lock held. */
static inline void sync_signal_locked(W32SyncObj *obj) {
    pthread_cond_broadcast(&obj->cond);
    if (g_multi_waiters > 0) {
        pthread_cond_broadcast(&g_sync_cond);
    }
}

static inline bool is_waitable_type(W32HandleType ht) {
    return ht == W32_HT_EVENT || ht == W32_HT_MUTEX ||
           ht == W32_HT_SEMAPHORE || ht == W32_HT_THREAD;
}

/* Must be called with g_sync_lock held. */
static bool sync_is_signaled_locked(const W32SyncObj *obj, uint32_t cur_tid) {
    switch (obj->type) {
        case W32_HT_EVENT:
            return obj->signaled;
        case W32_HT_MUTEX:
            return (obj->owner_tid == 0u) || (obj->owner_tid == cur_tid);
        case W32_HT_SEMAPHORE:
            return obj->sem_count > 0;
        case W32_HT_THREAD:
            return obj->terminated;
        default:
            return false;
    }
}

/* Must be called with g_sync_lock held ONLY when sync_is_signaled_locked() is true. */
static void sync_acquire_locked(W32SyncObj *obj, uint32_t cur_tid) {
    switch (obj->type) {
        case W32_HT_EVENT:
            if (!obj->manual_reset) {
                obj->signaled = false;
            }
            break;
        case W32_HT_MUTEX:
            obj->owner_tid = cur_tid;
            obj->lock_count++;
            break;
        case W32_HT_SEMAPHORE:
            obj->sem_count--;
            break;
        case W32_HT_THREAD:
        default:
            break;
    }
}

static uint32_t wait_single_impl(const X86Ctx *ctx, uint32_t h, uint32_t timeout_ms) {
    sync_ensure_init();

    uint32_t cur_tid = current_win_tid(ctx);
    struct timespec dl;
    bool has_deadline = (timeout_ms != 0u && timeout_ms != W32_INFINITE);
    if (has_deadline) {
        make_monotonic_deadline(timeout_ms, &dl);
    }

    pthread_mutex_lock(&g_sync_lock);
    void *raw = NULL;
    W32HandleType ht = w32_handle_type(h, &raw);
    if (!is_waitable_type(ht) || !raw) {
        pthread_mutex_unlock(&g_sync_lock);
        return W32_WAIT_FAILED;
    }

    W32SyncObj *obj = (W32SyncObj *)raw;
    obj->refcount++;

    uint32_t result = W32_WAIT_TIMEOUT;
    for (;;) {
        if (sync_is_signaled_locked(obj, cur_tid)) {
            sync_acquire_locked(obj, cur_tid);
            result = W32_WAIT_OBJECT_0;
            break;
        }
        if (timeout_ms == 0u) {
            result = W32_WAIT_TIMEOUT;
            break;
        }
        if (timeout_ms == W32_INFINITE) {
            pthread_cond_wait(&obj->cond, &g_sync_lock);
        } else {
            int rc = pthread_cond_timedwait(&obj->cond, &g_sync_lock, &dl);
            if (rc == ETIMEDOUT) {
                if (sync_is_signaled_locked(obj, cur_tid)) {
                    sync_acquire_locked(obj, cur_tid);
                    result = W32_WAIT_OBJECT_0;
                } else {
                    result = W32_WAIT_TIMEOUT;
                }
                break;
            }
        }
    }

    bool should_free = sync_obj_unref_locked(obj);
    pthread_mutex_unlock(&g_sync_lock);

    if (should_free) {
        sync_obj_destroy_unlocked(obj);
    }
    return result;
}

uint32_t w32_wait_single_handle(uint32_t h, uint32_t timeout_ms) {
    return wait_single_impl(NULL, h, timeout_ms);
}

static uint32_t wait_multiple_impl(X86Ctx *ctx, uint32_t count, uint32_t handles_va,
                                   uint32_t wait_all, uint32_t timeout_ms) {
    sync_ensure_init();

    if (count == 0u || count > W32_MAXIMUM_WAIT_OBJECTS || !handles_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        return W32_WAIT_FAILED;
    }
    if (count == 1u) {
        uint32_t h0 = vm_r32(handles_va);
        uint32_t res = wait_single_impl(ctx, h0, timeout_ms);
        if (res == W32_WAIT_FAILED) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        }
        return res;
    }

    uint32_t handles[W32_MAXIMUM_WAIT_OBJECTS];
    for (uint32_t i = 0; i < count; i++) {
        handles[i] = vm_r32(handles_va + i * 4u);
    }

    uint32_t cur_tid = current_win_tid(ctx);
    struct timespec dl;
    bool has_deadline = (timeout_ms != 0u && timeout_ms != W32_INFINITE);
    if (has_deadline) {
        make_monotonic_deadline(timeout_ms, &dl);
    }

    W32SyncObj *objs[W32_MAXIMUM_WAIT_OBJECTS];
    pthread_mutex_lock(&g_sync_lock);
    for (uint32_t i = 0; i < count; i++) {
        void *raw = NULL;
        W32HandleType ht = w32_handle_type(handles[i], &raw);
        if (!is_waitable_type(ht) || !raw) {
            pthread_mutex_unlock(&g_sync_lock);
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
            return W32_WAIT_FAILED;
        }
        objs[i] = (W32SyncObj *)raw;
    }

    if (wait_all) {
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t j = i + 1u; j < count; j++) {
                if (objs[i] == objs[j]) {
                    pthread_mutex_unlock(&g_sync_lock);
                    vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
                    return W32_WAIT_FAILED;
                }
            }
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        objs[i]->refcount++;
    }
    g_multi_waiters++;

    uint32_t result = W32_WAIT_TIMEOUT;
    for (;;) {
        if (wait_all) {
            bool all_ready = true;
            for (uint32_t i = 0; i < count; i++) {
                if (!sync_is_signaled_locked(objs[i], cur_tid)) {
                    all_ready = false;
                    break;
                }
            }
            if (all_ready) {
                for (uint32_t i = 0; i < count; i++) {
                    sync_acquire_locked(objs[i], cur_tid);
                }
                result = W32_WAIT_OBJECT_0;
                break;
            }
        } else {
            bool found = false;
            for (uint32_t i = 0; i < count; i++) {
                if (sync_is_signaled_locked(objs[i], cur_tid)) {
                    sync_acquire_locked(objs[i], cur_tid);
                    result = W32_WAIT_OBJECT_0 + i;
                    found = true;
                    break;
                }
            }
            if (found) break;
        }

        if (timeout_ms == 0u) {
            result = W32_WAIT_TIMEOUT;
            break;
        }
        if (timeout_ms == W32_INFINITE) {
            pthread_cond_wait(&g_sync_cond, &g_sync_lock);
        } else {
            int rc = pthread_cond_timedwait(&g_sync_cond, &g_sync_lock, &dl);
            if (rc == ETIMEDOUT) {
                /* Final atomic check before returning timeout */
                if (wait_all) {
                    bool all_ready = true;
                    for (uint32_t i = 0; i < count; i++) {
                        if (!sync_is_signaled_locked(objs[i], cur_tid)) {
                            all_ready = false;
                            break;
                        }
                    }
                    if (all_ready) {
                        for (uint32_t i = 0; i < count; i++) {
                            sync_acquire_locked(objs[i], cur_tid);
                        }
                        result = W32_WAIT_OBJECT_0;
                    }
                } else {
                    for (uint32_t i = 0; i < count; i++) {
                        if (sync_is_signaled_locked(objs[i], cur_tid)) {
                            sync_acquire_locked(objs[i], cur_tid);
                            result = W32_WAIT_OBJECT_0 + i;
                            break;
                        }
                    }
                }
                break;
            }
        }
    }

    g_multi_waiters--;
    W32SyncObj *to_free[W32_MAXIMUM_WAIT_OBJECTS];
    uint32_t nfree = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (sync_obj_unref_locked(objs[i])) {
            to_free[nfree++] = objs[i];
        }
    }
    pthread_mutex_unlock(&g_sync_lock);

    for (uint32_t i = 0; i < nfree; i++) {
        sync_obj_destroy_unlocked(to_free[i]);
    }
    return result;
}

/* ============================================================================
 * 3. Thread Lifecycle (CreateThread / ExitThread / ResumeThread)
 * ============================================================================ */

static void thread_finalize(W32SyncObj *tobj, X86Ctx *tctx, uint32_t exit_code) {
    g_cur_thread_obj = NULL;

    /* Release guest X86Ctx slot BEFORE signaling terminated so waiting callers
     * can immediately spawn replacement threads without hitting VM_MAX_THREADS. */
    if (tctx) {
        vm_ctx_release_thread(tctx);
    }

    if (!tobj) return;

    pthread_mutex_lock(&g_sync_lock);
    tobj->tctx       = NULL;
    tobj->exit_code  = exit_code;
    tobj->terminated = true;
    sync_signal_locked(tobj);
    bool should_free = sync_obj_unref_locked(tobj);
    pthread_mutex_unlock(&g_sync_lock);

    if (should_free) {
        sync_obj_destroy_unlocked(tobj);
    }
}

static void *guest_thread_trampoline(void *arg) {
    W32SyncObj *tobj = (W32SyncObj *)arg;
    X86Ctx     *tctx = tobj->tctx;

    vm_ctx_init_thread(tctx);
    if (tctx->tid == 0u) {
        long tid = syscall(SYS_gettid);
        tctx->tid = (tid > 0) ? (uint32_t)tid : 1u;
    }
    g_cur_thread_obj = tobj;

    pthread_mutex_lock(&g_sync_lock);
    tobj->tid         = tctx->tid;
    tobj->initialized = true;
    pthread_cond_broadcast(&tobj->cond);

    while (tobj->suspend_count > 0) {
        pthread_cond_wait(&tobj->cond, &g_sync_lock);
    }
    int prio = tobj->priority;
    pthread_mutex_unlock(&g_sync_lock);

    /* Release worker threads from main thread's big-core mask so they spread across
     * all cores (or LITTLE cores for low-priority background threads) without
     * starving the main game thread. Also reset nice from main thread's -4. */
    vm_apply_worker_affinity((prio <= -2) ? 1 : 0);

    /* Keep normal frame-sync worker threads at nice=0 even in Eco mode so
     * job-system waits from the main thread do not stall behind background
     * Android daemons; low-priority guest threads still get positive nice
     * and LITTLE-core affinity. */
    int base_nice = 0;
    int nice_val  = base_nice;
    if (prio <= -15)     nice_val = base_nice + 10;
    else if (prio <= -2) nice_val = base_nice + 6;
    else if (prio == -1) nice_val = base_nice + 3;
    if (nice_val > 19) nice_val = 19;
    (void)setpriority(PRIO_PROCESS, 0, nice_val);

    uint32_t param = tobj->param;
    uint32_t exit_code = vm_call_guest(tctx, tobj->start_va, 1, &param);

    thread_finalize(tobj, tctx, exit_code);
    return NULL;
}

/* ============================================================================
 * 4. Thread-Local Storage (128 Per-Thread Slots)
 * ============================================================================ */

static pthread_mutex_t g_tls_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        g_tls_bitmap[2] = { 0ULL, 0ULL };
static uint32_t        g_tls_gen[W32_TLS_SLOTS];

static _Thread_local uint32_t g_tls_slots[W32_TLS_SLOTS];
static _Thread_local uint32_t g_tls_slot_gen[W32_TLS_SLOTS];

static inline bool tls_slot_is_allocated(uint32_t idx) {
    if (idx >= W32_TLS_SLOTS) return false;
    uint64_t word = __atomic_load_n(&g_tls_bitmap[idx >> 6], __ATOMIC_ACQUIRE);
    return ((word >> (idx & 63u)) & 1ULL) != 0ULL;
}

/* ============================================================================
 * 5. Critical Sections (Recursive pthread_mutex_t Pool + Lazy Auto-Init)
 * ============================================================================ */

#define CS_MAGIC      0x43534D54u /* 'CSMT' */
#define CS_MAX_SLOTS  4096u
#define CS_HT_SIZE    8192u
#define CS_HT_MASK    (CS_HT_SIZE - 1u)
#define CS_HT_EMPTY   0xFFFFFFFFu
#define CS_HT_TOMB    0xFFFFFFFEu

typedef struct W32CritSec {
    pthread_mutex_t mtx;
    uint32_t        guest_va;
    bool            in_use;
} W32CritSec;

typedef struct CsHashEntry {
    uint32_t guest_va;
    uint32_t slot;
} CsHashEntry;

static pthread_mutex_t g_cs_lock   = PTHREAD_MUTEX_INITIALIZER;
static W32CritSec      g_cs_pool[CS_MAX_SLOTS];
static CsHashEntry     g_cs_ht[CS_HT_SIZE];
static bool            g_cs_inited = false;
static uint32_t        g_cs_cursor = 0;

static void cs_ensure_init_locked(void) {
    if (g_cs_inited) return;
    for (uint32_t i = 0; i < CS_HT_SIZE; i++) {
        g_cs_ht[i].guest_va = 0u;
        g_cs_ht[i].slot     = CS_HT_EMPTY;
    }
    g_cs_inited = true;
}

static inline uint32_t cs_hash(uint32_t va) {
    return ((va >> 2) * 2654435761u) & CS_HT_MASK;
}

static uint32_t cs_ht_find_locked(uint32_t va) {
    uint32_t idx = cs_hash(va);
    for (uint32_t step = 0; step < CS_HT_SIZE; step++) {
        uint32_t pos = (idx + step) & CS_HT_MASK;
        uint32_t s = g_cs_ht[pos].slot;
        if (s == CS_HT_EMPTY) return CS_HT_EMPTY;
        if (s != CS_HT_TOMB && g_cs_ht[pos].guest_va == va) return s;
    }
    return CS_HT_EMPTY;
}

static void cs_ht_put_locked(uint32_t va, uint32_t slot) {
    uint32_t idx = cs_hash(va);
    uint32_t first_tomb = CS_HT_EMPTY;
    for (uint32_t step = 0; step < CS_HT_SIZE; step++) {
        uint32_t pos = (idx + step) & CS_HT_MASK;
        uint32_t s = g_cs_ht[pos].slot;
        if (s == CS_HT_EMPTY) {
            uint32_t target = (first_tomb != CS_HT_EMPTY) ? first_tomb : pos;
            g_cs_ht[target].guest_va = va;
            g_cs_ht[target].slot     = slot;
            return;
        }
        if (s == CS_HT_TOMB) {
            if (first_tomb == CS_HT_EMPTY) first_tomb = pos;
        } else if (g_cs_ht[pos].guest_va == va) {
            g_cs_ht[pos].slot = slot;
            return;
        }
    }
}

static void cs_ht_del_locked(uint32_t va) {
    uint32_t idx = cs_hash(va);
    for (uint32_t step = 0; step < CS_HT_SIZE; step++) {
        uint32_t pos = (idx + step) & CS_HT_MASK;
        uint32_t s = g_cs_ht[pos].slot;
        if (s == CS_HT_EMPTY) return;
        if (s != CS_HT_TOMB && g_cs_ht[pos].guest_va == va) {
            g_cs_ht[pos].guest_va = 0u;
            g_cs_ht[pos].slot     = CS_HT_TOMB;
            return;
        }
    }
}

static W32CritSec *cs_init_or_get_locked(uint32_t cs_va, uint32_t spin_count, bool force_write_struct) {
    cs_ensure_init_locked();

    uint32_t slot = cs_ht_find_locked(cs_va);
    if (slot != CS_HT_EMPTY && slot < CS_MAX_SLOTS && g_cs_pool[slot].in_use) {
        if (force_write_struct) {
            vm_w32(cs_va + 0u,  CS_MAGIC);
            vm_w32(cs_va + 4u,  0xFFFFFFFFu);
            vm_w32(cs_va + 8u,  0u);
            vm_w32(cs_va + 12u, 0u);
            vm_w32(cs_va + 16u, slot);
            vm_w32(cs_va + 20u, spin_count);
        }
        return &g_cs_pool[slot];
    }

    uint32_t found = CS_HT_EMPTY;
    for (uint32_t i = 0; i < CS_MAX_SLOTS; i++) {
        uint32_t cand = (g_cs_cursor + i) % CS_MAX_SLOTS;
        if (!g_cs_pool[cand].in_use) {
            found = cand;
            g_cs_cursor = (cand + 1u) % CS_MAX_SLOTS;
            break;
        }
    }
    if (found == CS_HT_EMPTY) {
        VM_LOG("[kernel_thread] CRITICAL_SECTION pool exhausted (%u slots)", CS_MAX_SLOTS);
        return NULL;
    }

    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_cs_pool[found].mtx, &mattr);
    pthread_mutexattr_destroy(&mattr);

    g_cs_pool[found].in_use = true;
    __atomic_store_n(&g_cs_pool[found].guest_va, cs_va, __ATOMIC_RELEASE);
    cs_ht_put_locked(cs_va, found);

    vm_w32(cs_va + 0u,  CS_MAGIC);
    vm_w32(cs_va + 4u,  0xFFFFFFFFu);
    vm_w32(cs_va + 8u,  0u);
    vm_w32(cs_va + 12u, 0u);
    vm_w32(cs_va + 16u, found);
    vm_w32(cs_va + 20u, spin_count);

    return &g_cs_pool[found];
}

static W32CritSec *cs_resolve(uint32_t cs_va) {
    if (!cs_va) return NULL;

    /* Lock-free O(1) fast path */
    uint32_t magic = vm_r32(cs_va + 0u);
    uint32_t slot  = vm_r32(cs_va + 16u);
    if (magic == CS_MAGIC && slot < CS_MAX_SLOTS &&
        __atomic_load_n(&g_cs_pool[slot].guest_va, __ATOMIC_ACQUIRE) == cs_va) {
        return &g_cs_pool[slot];
    }

    /* Slow path: lookup or lazy auto-init for zero/static-initialized CS */
    pthread_mutex_lock(&g_cs_lock);
    W32CritSec *cs = cs_init_or_get_locked(cs_va, 0u, false);
    pthread_mutex_unlock(&g_cs_lock);
    return cs;
}

/* ============================================================================
 * 6. Win32 kernel32.dll Thunk Implementations (38 symbols)
 * ============================================================================ */

static void k32_CreateEventA(X86Ctx *ctx) {
    /* arg0: lpEventAttributes */
    uint32_t manual_reset  = vm_arg(ctx, 1);
    uint32_t initial_state = vm_arg(ctx, 2);
    const char *name       = vm_cstr(vm_arg(ctx, 3));

    sync_ensure_init();
    if (name && name[0]) {
        pthread_mutex_lock(&g_sync_lock);
        W32SyncObj *existing = sync_find_named_locked(name);
        if (existing) {
            if (existing->type != W32_HT_EVENT) {
                pthread_mutex_unlock(&g_sync_lock);
                vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
                vm_ret_stdcall(ctx, 0u, 4);
                return;
            }
            existing->refcount++;
            pthread_mutex_unlock(&g_sync_lock);

            uint32_t h = w32_handle_alloc(W32_HT_EVENT, existing, sync_obj_handle_close);
            if (!h) {
                sync_obj_handle_close(existing);
                vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
                vm_ret_stdcall(ctx, 0u, 4);
                return;
            }
            vm_set_last_error(ctx, W32_ERROR_ALREADY_EXISTS);
            vm_ret_stdcall(ctx, h, 4);
            return;
        }
        W32SyncObj *obj = sync_obj_create(W32_HT_EVENT, name);
        if (!obj) {
            pthread_mutex_unlock(&g_sync_lock);
            vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
            vm_ret_stdcall(ctx, 0u, 4);
            return;
        }
        obj->manual_reset = (manual_reset != 0u);
        obj->signaled     = (initial_state != 0u);
        obj->named_next   = g_named_head;
        g_named_head      = obj;
        pthread_mutex_unlock(&g_sync_lock);

        uint32_t h = w32_handle_alloc(W32_HT_EVENT, obj, sync_obj_handle_close);
        if (!h) {
            sync_obj_handle_close(obj);
            vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
            vm_ret_stdcall(ctx, 0u, 4);
            return;
        }
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, h, 4);
        return;
    }

    W32SyncObj *obj = sync_obj_create(W32_HT_EVENT, NULL);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    obj->manual_reset = (manual_reset != 0u);
    obj->signaled     = (initial_state != 0u);

    uint32_t h = w32_handle_alloc(W32_HT_EVENT, obj, sync_obj_handle_close);
    if (!h) {
        sync_obj_handle_close(obj);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, h, 4);
}

static void k32_SetEvent(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    W32SyncObj *obj = (W32SyncObj *)w32_handle_get(h, W32_HT_EVENT);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    pthread_mutex_lock(&g_sync_lock);
    obj->signaled = true;
    sync_signal_locked(obj);
    pthread_mutex_unlock(&g_sync_lock);
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_ResetEvent(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    W32SyncObj *obj = (W32SyncObj *)w32_handle_get(h, W32_HT_EVENT);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    pthread_mutex_lock(&g_sync_lock);
    obj->signaled = false;
    pthread_mutex_unlock(&g_sync_lock);
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_CreateMutexA(X86Ctx *ctx) {
    /* arg0: lpMutexAttributes */
    uint32_t initial_owner = vm_arg(ctx, 1);
    const char *name       = vm_cstr(vm_arg(ctx, 2));

    sync_ensure_init();
    if (name && name[0]) {
        pthread_mutex_lock(&g_sync_lock);
        W32SyncObj *existing = sync_find_named_locked(name);
        if (existing) {
            if (existing->type != W32_HT_MUTEX) {
                pthread_mutex_unlock(&g_sync_lock);
                vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
                vm_ret_stdcall(ctx, 0u, 3);
                return;
            }
            existing->refcount++;
            pthread_mutex_unlock(&g_sync_lock);

            uint32_t h = w32_handle_alloc(W32_HT_MUTEX, existing, sync_obj_handle_close);
            if (!h) {
                sync_obj_handle_close(existing);
                vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
                vm_ret_stdcall(ctx, 0u, 3);
                return;
            }
            vm_set_last_error(ctx, W32_ERROR_ALREADY_EXISTS);
            vm_ret_stdcall(ctx, h, 3);
            return;
        }
        W32SyncObj *obj = sync_obj_create(W32_HT_MUTEX, name);
        if (!obj) {
            pthread_mutex_unlock(&g_sync_lock);
            vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
            vm_ret_stdcall(ctx, 0u, 3);
            return;
        }
        if (initial_owner) {
            obj->owner_tid  = current_win_tid(ctx);
            obj->lock_count = 1u;
        }
        obj->named_next = g_named_head;
        g_named_head    = obj;
        pthread_mutex_unlock(&g_sync_lock);

        uint32_t h = w32_handle_alloc(W32_HT_MUTEX, obj, sync_obj_handle_close);
        if (!h) {
            sync_obj_handle_close(obj);
            vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
            vm_ret_stdcall(ctx, 0u, 3);
            return;
        }
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, h, 3);
        return;
    }

    W32SyncObj *obj = sync_obj_create(W32_HT_MUTEX, NULL);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    if (initial_owner) {
        obj->owner_tid  = current_win_tid(ctx);
        obj->lock_count = 1u;
    }

    uint32_t h = w32_handle_alloc(W32_HT_MUTEX, obj, sync_obj_handle_close);
    if (!h) {
        sync_obj_handle_close(obj);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, h, 3);
}

static void k32_ReleaseMutex(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    W32SyncObj *obj = (W32SyncObj *)w32_handle_get(h, W32_HT_MUTEX);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    uint32_t cur_tid = current_win_tid(ctx);
    pthread_mutex_lock(&g_sync_lock);
    if (obj->owner_tid != cur_tid || obj->lock_count == 0u) {
        pthread_mutex_unlock(&g_sync_lock);
        vm_set_last_error(ctx, W32_ERROR_NOT_OWNER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    obj->lock_count--;
    if (obj->lock_count == 0u) {
        obj->owner_tid = 0u;
        sync_signal_locked(obj);
    }
    pthread_mutex_unlock(&g_sync_lock);
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_CreateSemaphoreA(X86Ctx *ctx) {
    /* arg0: lpSemaphoreAttributes */
    int32_t init_count = (int32_t)vm_arg(ctx, 1);
    int32_t max_count  = (int32_t)vm_arg(ctx, 2);
    const char *name   = vm_cstr(vm_arg(ctx, 3));

    if (max_count <= 0 || init_count < 0 || init_count > max_count) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    sync_ensure_init();
    if (name && name[0]) {
        pthread_mutex_lock(&g_sync_lock);
        W32SyncObj *existing = sync_find_named_locked(name);
        if (existing) {
            if (existing->type != W32_HT_SEMAPHORE) {
                pthread_mutex_unlock(&g_sync_lock);
                vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
                vm_ret_stdcall(ctx, 0u, 4);
                return;
            }
            existing->refcount++;
            pthread_mutex_unlock(&g_sync_lock);

            uint32_t h = w32_handle_alloc(W32_HT_SEMAPHORE, existing, sync_obj_handle_close);
            if (!h) {
                sync_obj_handle_close(existing);
                vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
                vm_ret_stdcall(ctx, 0u, 4);
                return;
            }
            vm_set_last_error(ctx, W32_ERROR_ALREADY_EXISTS);
            vm_ret_stdcall(ctx, h, 4);
            return;
        }
        W32SyncObj *obj = sync_obj_create(W32_HT_SEMAPHORE, name);
        if (!obj) {
            pthread_mutex_unlock(&g_sync_lock);
            vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
            vm_ret_stdcall(ctx, 0u, 4);
            return;
        }
        obj->sem_count  = init_count;
        obj->sem_max    = max_count;
        obj->named_next = g_named_head;
        g_named_head    = obj;
        pthread_mutex_unlock(&g_sync_lock);

        uint32_t h = w32_handle_alloc(W32_HT_SEMAPHORE, obj, sync_obj_handle_close);
        if (!h) {
            sync_obj_handle_close(obj);
            vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
            vm_ret_stdcall(ctx, 0u, 4);
            return;
        }
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, h, 4);
        return;
    }

    W32SyncObj *obj = sync_obj_create(W32_HT_SEMAPHORE, NULL);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    obj->sem_count = init_count;
    obj->sem_max   = max_count;

    uint32_t h = w32_handle_alloc(W32_HT_SEMAPHORE, obj, sync_obj_handle_close);
    if (!h) {
        sync_obj_handle_close(obj);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, h, 4);
}

static void k32_ReleaseSemaphore(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    int32_t  rel_cnt = (int32_t)vm_arg(ctx, 1);
    uint32_t prev_va = vm_arg(ctx, 2);

    W32SyncObj *obj = (W32SyncObj *)w32_handle_get(h, W32_HT_SEMAPHORE);
    if (!obj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    if (rel_cnt <= 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    pthread_mutex_lock(&g_sync_lock);
    if ((int64_t)obj->sem_count + (int64_t)rel_cnt > (int64_t)obj->sem_max) {
        pthread_mutex_unlock(&g_sync_lock);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_POSTS);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    int32_t prev = obj->sem_count;
    obj->sem_count += rel_cnt;
    sync_signal_locked(obj);
    pthread_mutex_unlock(&g_sync_lock);

    if (prev_va) vm_w32(prev_va, (uint32_t)prev);
    vm_ret_stdcall(ctx, 1u, 3);
}

static void k32_CreateThread(X86Ctx *ctx) {
    /* arg0: lpThreadAttributes */
    uint32_t stack_size = vm_arg(ctx, 1);
    uint32_t start_va   = vm_arg(ctx, 2);
    uint32_t param      = vm_arg(ctx, 3);
    uint32_t flags      = vm_arg(ctx, 4);
    uint32_t tid_va     = vm_arg(ctx, 5);

    if (!start_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    X86Ctx *tctx = vm_ctx_alloc();
    if (!tctx) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    W32SyncObj *tobj = sync_obj_create(W32_HT_THREAD, NULL);
    if (!tobj) {
        vm_ctx_release_thread(tctx);
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    /* Two references: one owned by the returned handle, one by the running pthread */
    tobj->refcount      = 2u;
    tobj->exit_code     = W32_STILL_ACTIVE;
    tobj->terminated    = false;
    tobj->initialized   = false;
    tobj->suspend_count = (flags & W32_CREATE_SUSPENDED) ? 1 : 0;
    tobj->priority      = 0;
    tobj->affinity_mask = vm_eco_mode() ? 0x03u : 0x0Fu;
    tobj->tctx          = tctx;
    tobj->start_va      = start_va;
    tobj->param         = param;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    size_t host_stack = 2u * 1024u * 1024u;
    if (stack_size > host_stack) {
        host_stack = ((size_t)stack_size + 65535u) & ~(size_t)65535u;
        if (host_stack > 8u * 1024u * 1024u) host_stack = 8u * 1024u * 1024u;
    }
    pthread_attr_setstacksize(&attr, host_stack);

    pthread_t pt;
    int rc = pthread_create(&pt, &attr, guest_thread_trampoline, tobj);
    pthread_attr_destroy(&attr);

    if (rc != 0) {
        sync_obj_destroy_unlocked(tobj);
        vm_ctx_release_thread(tctx);
        vm_set_last_error(ctx, w32_errno_to_win32(rc));
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    /* Wait until child initializes its X86Ctx and publishes its Win32 TID */
    pthread_mutex_lock(&g_sync_lock);
    while (!tobj->initialized) {
        pthread_cond_wait(&tobj->cond, &g_sync_lock);
    }
    uint32_t child_tid = tobj->tid;
    pthread_mutex_unlock(&g_sync_lock);

    uint32_t h = w32_handle_alloc(W32_HT_THREAD, tobj, sync_obj_handle_close);
    if (!h) {
        /* Release caller's reference; thread continues and releases its own ref on exit */
        sync_obj_handle_close(tobj);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    if (tid_va) vm_w32(tid_va, child_tid);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    VM_TRACE("[kernel_thread] CreateThread start=0x%08x param=0x%08x flags=0x%x -> h=0x%x tid=%u",
             start_va, param, flags, h, child_tid);
    vm_ret_stdcall(ctx, h, 6);
}

static void k32_ExitThread(X86Ctx *ctx) {
    uint32_t code = vm_arg(ctx, 0);
    W32SyncObj *tobj = g_cur_thread_obj;
    thread_finalize(tobj, ctx, code);
    pthread_exit(NULL);
}

static void k32_ResumeThread(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    W32SyncObj *tobj = (W32SyncObj *)w32_handle_get(h, W32_HT_THREAD);
    if (!tobj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 1);
        return;
    }
    pthread_mutex_lock(&g_sync_lock);
    uint32_t prev = (uint32_t)tobj->suspend_count;
    if (tobj->suspend_count > 0) {
        tobj->suspend_count--;
        if (tobj->suspend_count == 0) {
            pthread_cond_broadcast(&tobj->cond);
        }
    }
    pthread_mutex_unlock(&g_sync_lock);
    vm_ret_stdcall(ctx, prev, 1);
}

static void k32_GetExitCodeThread(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t code_va = vm_arg(ctx, 1);

    if (!code_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    if (h == 0xFFFFFFFEu) {
        vm_w32(code_va, W32_STILL_ACTIVE);
        vm_ret_stdcall(ctx, 1u, 2);
        return;
    }
    W32SyncObj *tobj = (W32SyncObj *)w32_handle_get(h, W32_HT_THREAD);
    if (!tobj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    pthread_mutex_lock(&g_sync_lock);
    uint32_t code = tobj->terminated ? tobj->exit_code : W32_STILL_ACTIVE;
    pthread_mutex_unlock(&g_sync_lock);

    vm_w32(code_va, code);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_GetCurrentProcess(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0xFFFFFFFFu, 0);
}

static void k32_GetCurrentProcessId(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, (uint32_t)getpid(), 0);
}

static void k32_GetCurrentThread(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0xFFFFFFFEu, 0);
}

static void k32_GetCurrentThreadId(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, current_win_tid(ctx), 0);
}

static uint32_t g_proc_affinity_override = 0u;

static void k32_GetProcessAffinityMask(X86Ctx *ctx) {
    /* arg0: hProcess */
    uint32_t proc_mask_va = vm_arg(ctx, 1);
    uint32_t sys_mask_va  = vm_arg(ctx, 2);

    uint32_t sys_mask  = vm_eco_mode() ? 0x03u : 0x0Fu;
    uint32_t proc_mask = __atomic_load_n(&g_proc_affinity_override, __ATOMIC_RELAXED);
    if (proc_mask == 0u || (proc_mask & sys_mask) == 0u) {
        proc_mask = sys_mask;
    } else {
        proc_mask &= sys_mask;
    }

    if (proc_mask_va) vm_w32(proc_mask_va, proc_mask);
    if (sys_mask_va)  vm_w32(sys_mask_va,  sys_mask);
    vm_ret_stdcall(ctx, 1u, 3);
}

static void k32_SetProcessAffinityMask(X86Ctx *ctx) {
    /* arg0: hProcess */
    uint32_t mask = vm_arg(ctx, 1);
    if (mask == 0u) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    __atomic_store_n(&g_proc_affinity_override, mask, __ATOMIC_RELAXED);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_SetThreadAffinityMask(X86Ctx *ctx) {
    uint32_t h    = vm_arg(ctx, 0);
    uint32_t mask = vm_arg(ctx, 1);
    if (mask == 0u) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }

    uint32_t def_mask = vm_eco_mode() ? 0x03u : 0x0Fu;
    uint32_t prev     = def_mask;

    if (h == 0xFFFFFFFEu) {
        if (g_cur_thread_obj) {
            pthread_mutex_lock(&g_sync_lock);
            prev = g_cur_thread_obj->affinity_mask ? g_cur_thread_obj->affinity_mask : def_mask;
            g_cur_thread_obj->affinity_mask = mask;
            pthread_mutex_unlock(&g_sync_lock);
        }
    } else {
        W32SyncObj *tobj = (W32SyncObj *)w32_handle_get(h, W32_HT_THREAD);
        if (tobj) {
            pthread_mutex_lock(&g_sync_lock);
            prev = tobj->affinity_mask ? tobj->affinity_mask : def_mask;
            tobj->affinity_mask = mask;
            pthread_mutex_unlock(&g_sync_lock);
        }
    }
    vm_ret_stdcall(ctx, prev, 2);
}

static uint32_t g_exec_state = 0x80000000u; /* ES_CONTINUOUS */

static void k32_SetThreadExecutionState(X86Ctx *ctx) {
    uint32_t flags = vm_arg(ctx, 0);
    uint32_t prev  = __atomic_exchange_n(&g_exec_state, flags ? flags : 0x80000000u, __ATOMIC_RELAXED);
    vm_ret_stdcall(ctx, prev ? prev : 0x80000000u, 1);
}

static void k32_SetThreadPriority(X86Ctx *ctx) {
    uint32_t h    = vm_arg(ctx, 0);
    int32_t  prio = (int32_t)vm_arg(ctx, 1);

    W32SyncObj *tobj = NULL;
    bool is_self = (h == 0xFFFFFFFEu);
    if (is_self) {
        tobj = g_cur_thread_obj;
    } else {
        tobj = (W32SyncObj *)w32_handle_get(h, W32_HT_THREAD);
        if (!tobj) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
            vm_ret_stdcall(ctx, 0u, 2);
            return;
        }
        if (tobj == g_cur_thread_obj) is_self = true;
    }

    if (tobj) {
        pthread_mutex_lock(&g_sync_lock);
        tobj->priority = prio;
        pthread_mutex_unlock(&g_sync_lock);
    }

    if (is_self) {
        int base_nice = vm_eco_mode() ? 4 : 0;
        int nice_val  = base_nice;
        if (prio <= -15)     nice_val = base_nice + 10;
        else if (prio <= -2) nice_val = base_nice + 6;
        else if (prio == -1) nice_val = base_nice + 3;
        if (nice_val > 19) nice_val = 19;
        (void)setpriority(PRIO_PROCESS, 0, nice_val);
    }

    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_Sleep(X86Ctx *ctx) {
    uint32_t ms = vm_arg(ctx, 0);
    if (ms == 0u) {
        sched_yield();
    } else {
        struct timespec req, rem;
        req.tv_sec  = (time_t)(ms / 1000u);
        req.tv_nsec = (long)((ms % 1000u) * 1000000u);
        while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
            req = rem;
        }
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_InitializeCriticalSection(X86Ctx *ctx) {
    uint32_t cs_va = vm_arg(ctx, 0);
    if (cs_va) {
        pthread_mutex_lock(&g_cs_lock);
        (void)cs_init_or_get_locked(cs_va, 0u, true);
        pthread_mutex_unlock(&g_cs_lock);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_InitializeCriticalSectionAndSpinCount(X86Ctx *ctx) {
    uint32_t cs_va      = vm_arg(ctx, 0);
    uint32_t spin_count = vm_arg(ctx, 1);
    uint32_t ok = 0u;
    if (cs_va) {
        pthread_mutex_lock(&g_cs_lock);
        ok = (cs_init_or_get_locked(cs_va, spin_count, true) != NULL) ? 1u : 0u;
        pthread_mutex_unlock(&g_cs_lock);
    }
    vm_ret_stdcall(ctx, ok, 2);
}

static void k32_DeleteCriticalSection(X86Ctx *ctx) {
    uint32_t cs_va = vm_arg(ctx, 0);
    if (cs_va) {
        pthread_mutex_lock(&g_cs_lock);
        cs_ensure_init_locked();
        uint32_t slot = cs_ht_find_locked(cs_va);
        if (slot != CS_HT_EMPTY && slot < CS_MAX_SLOTS && g_cs_pool[slot].in_use) {
            cs_ht_del_locked(cs_va);
            __atomic_store_n(&g_cs_pool[slot].guest_va, 0u, __ATOMIC_RELEASE);
            g_cs_pool[slot].in_use = false;
            pthread_mutex_destroy(&g_cs_pool[slot].mtx);
        }
        pthread_mutex_unlock(&g_cs_lock);
        memset(vm_ptr(cs_va), 0, 24u);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_EnterCriticalSection(X86Ctx *ctx) {
    uint32_t cs_va = vm_arg(ctx, 0);
    W32CritSec *cs = cs_resolve(cs_va);
    if (cs) {
        pthread_mutex_lock(&cs->mtx);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_TryEnterCriticalSection(X86Ctx *ctx) {
    uint32_t cs_va = vm_arg(ctx, 0);
    W32CritSec *cs = cs_resolve(cs_va);
    uint32_t ok = 0u;
    if (cs && pthread_mutex_trylock(&cs->mtx) == 0) {
        ok = 1u;
    }
    vm_ret_stdcall(ctx, ok, 1);
}

static void k32_LeaveCriticalSection(X86Ctx *ctx) {
    uint32_t cs_va = vm_arg(ctx, 0);
    W32CritSec *cs = cs_resolve(cs_va);
    if (cs) {
        pthread_mutex_unlock(&cs->mtx);
    }
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_InterlockedIncrement(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    int32_t res = va ? __atomic_add_fetch((int32_t *)vm_ptr(va), 1, __ATOMIC_SEQ_CST) : 0;
    vm_ret_stdcall(ctx, (uint32_t)res, 1);
}

static void k32_InterlockedDecrement(X86Ctx *ctx) {
    uint32_t va = vm_arg(ctx, 0);
    int32_t res = va ? __atomic_sub_fetch((int32_t *)vm_ptr(va), 1, __ATOMIC_SEQ_CST) : 0;
    vm_ret_stdcall(ctx, (uint32_t)res, 1);
}

static void k32_InterlockedExchange(X86Ctx *ctx) {
    uint32_t va  = vm_arg(ctx, 0);
    int32_t  val = (int32_t)vm_arg(ctx, 1);
    int32_t prev = va ? __atomic_exchange_n((int32_t *)vm_ptr(va), val, __ATOMIC_SEQ_CST) : 0;
    vm_ret_stdcall(ctx, (uint32_t)prev, 2);
}

static void k32_InterlockedCompareExchange(X86Ctx *ctx) {
    uint32_t va        = vm_arg(ctx, 0);
    int32_t  exchange  = (int32_t)vm_arg(ctx, 1);
    int32_t  comperand = (int32_t)vm_arg(ctx, 2);
    int32_t  expected  = comperand;
    if (va) {
        (void)__atomic_compare_exchange_n((int32_t *)vm_ptr(va), &expected, exchange,
                                          false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    vm_ret_stdcall(ctx, (uint32_t)expected, 3);
}

static void k32_TlsAlloc(X86Ctx *ctx) {
    uint32_t chosen = W32_TLS_OUT_OF_INDEXES;

    pthread_mutex_lock(&g_tls_lock);
    for (uint32_t i = 0; i < W32_TLS_SLOTS; i++) {
        uint64_t mask = 1ULL << (i & 63u);
        if ((g_tls_bitmap[i >> 6] & mask) == 0ULL) {
            uint32_t gen = __atomic_add_fetch(&g_tls_gen[i], 1u, __ATOMIC_RELAXED);
            if (gen == 0u) gen = __atomic_add_fetch(&g_tls_gen[i], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&g_tls_bitmap[i >> 6], g_tls_bitmap[i >> 6] | mask, __ATOMIC_RELEASE);
            chosen = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_tls_lock);

    if (chosen == W32_TLS_OUT_OF_INDEXES) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
    } else {
        g_tls_slots[chosen]    = 0u;
        g_tls_slot_gen[chosen] = __atomic_load_n(&g_tls_gen[chosen], __ATOMIC_ACQUIRE);
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    }
    vm_ret_stdcall(ctx, chosen, 0);
}

static void k32_TlsFree(X86Ctx *ctx) {
    uint32_t idx = vm_arg(ctx, 0);
    if (idx >= W32_TLS_SLOTS) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }

    uint32_t ok = 0u;
    uint64_t mask = 1ULL << (idx & 63u);
    pthread_mutex_lock(&g_tls_lock);
    if ((g_tls_bitmap[idx >> 6] & mask) != 0ULL) {
        __atomic_store_n(&g_tls_bitmap[idx >> 6], g_tls_bitmap[idx >> 6] & ~mask, __ATOMIC_RELEASE);
        ok = 1u;
    }
    pthread_mutex_unlock(&g_tls_lock);

    if (!ok) vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
    vm_ret_stdcall(ctx, ok, 1);
}

static void k32_TlsGetValue(X86Ctx *ctx) {
    uint32_t idx = vm_arg(ctx, 0);
    if (!tls_slot_is_allocated(idx)) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    uint32_t cur_gen = __atomic_load_n(&g_tls_gen[idx], __ATOMIC_ACQUIRE);
    if (g_tls_slot_gen[idx] != cur_gen) {
        g_tls_slots[idx]    = 0u;
        g_tls_slot_gen[idx] = cur_gen;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, g_tls_slots[idx], 1);
}

static void k32_TlsSetValue(X86Ctx *ctx) {
    uint32_t idx = vm_arg(ctx, 0);
    uint32_t val = vm_arg(ctx, 1);
    if (!tls_slot_is_allocated(idx)) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    g_tls_slot_gen[idx] = __atomic_load_n(&g_tls_gen[idx], __ATOMIC_ACQUIRE);
    g_tls_slots[idx]    = val;
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_WaitForSingleObject(X86Ctx *ctx) {
    uint32_t h          = vm_arg(ctx, 0);
    uint32_t timeout_ms = vm_arg(ctx, 1);
    uint32_t res = wait_single_impl(ctx, h, timeout_ms);
    if (res == W32_WAIT_FAILED) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
    }
    vm_ret_stdcall(ctx, res, 2);
}

static void k32_WaitForMultipleObjects(X86Ctx *ctx) {
    uint32_t res = wait_multiple_impl(ctx, vm_arg(ctx, 0), vm_arg(ctx, 1),
                                      vm_arg(ctx, 2), vm_arg(ctx, 3));
    vm_ret_stdcall(ctx, res, 4);
}

static void k32_WaitForMultipleObjectsEx(X86Ctx *ctx) {
    /* arg4: bAlertable */
    uint32_t res = wait_multiple_impl(ctx, vm_arg(ctx, 0), vm_arg(ctx, 1),
                                      vm_arg(ctx, 2), vm_arg(ctx, 3));
    vm_ret_stdcall(ctx, res, 5);
}

/* ============================================================================
 * 7. Registration Table
 * ============================================================================ */

static const Win32Export kKernelThreadExports[] = {
    { "kernel32.dll", "CreateEventA",                       k32_CreateEventA                       },
    { "kernel32.dll", "CreateMutexA",                       k32_CreateMutexA                       },
    { "kernel32.dll", "CreateSemaphoreA",                   k32_CreateSemaphoreA                   },
    { "kernel32.dll", "CreateThread",                       k32_CreateThread                       },
    { "kernel32.dll", "DeleteCriticalSection",              k32_DeleteCriticalSection              },
    { "kernel32.dll", "EnterCriticalSection",               k32_EnterCriticalSection               },
    { "kernel32.dll", "ExitThread",                         k32_ExitThread                         },
    { "kernel32.dll", "GetCurrentProcess",                  k32_GetCurrentProcess                  },
    { "kernel32.dll", "GetCurrentProcessId",                k32_GetCurrentProcessId                },
    { "kernel32.dll", "GetCurrentThread",                   k32_GetCurrentThread                   },
    { "kernel32.dll", "GetCurrentThreadId",                 k32_GetCurrentThreadId                 },
    { "kernel32.dll", "GetExitCodeThread",                  k32_GetExitCodeThread                  },
    { "kernel32.dll", "GetProcessAffinityMask",             k32_GetProcessAffinityMask             },
    { "kernel32.dll", "InitializeCriticalSection",          k32_InitializeCriticalSection          },
    { "kernel32.dll", "InitializeCriticalSectionAndSpinCount", k32_InitializeCriticalSectionAndSpinCount },
    { "kernel32.dll", "InterlockedCompareExchange",         k32_InterlockedCompareExchange         },
    { "kernel32.dll", "InterlockedDecrement",               k32_InterlockedDecrement               },
    { "kernel32.dll", "InterlockedExchange",                k32_InterlockedExchange                },
    { "kernel32.dll", "InterlockedIncrement",               k32_InterlockedIncrement               },
    { "kernel32.dll", "LeaveCriticalSection",               k32_LeaveCriticalSection               },
    { "kernel32.dll", "ReleaseMutex",                       k32_ReleaseMutex                       },
    { "kernel32.dll", "ReleaseSemaphore",                   k32_ReleaseSemaphore                   },
    { "kernel32.dll", "ResetEvent",                         k32_ResetEvent                         },
    { "kernel32.dll", "ResumeThread",                       k32_ResumeThread                       },
    { "kernel32.dll", "SetEvent",                           k32_SetEvent                           },
    { "kernel32.dll", "SetProcessAffinityMask",             k32_SetProcessAffinityMask             },
    { "kernel32.dll", "SetThreadAffinityMask",              k32_SetThreadAffinityMask              },
    { "kernel32.dll", "SetThreadExecutionState",            k32_SetThreadExecutionState            },
    { "kernel32.dll", "SetThreadPriority",                  k32_SetThreadPriority                  },
    { "kernel32.dll", "Sleep",                              k32_Sleep                              },
    { "kernel32.dll", "TlsAlloc",                           k32_TlsAlloc                           },
    { "kernel32.dll", "TlsFree",                            k32_TlsFree                            },
    { "kernel32.dll", "TlsGetValue",                        k32_TlsGetValue                        },
    { "kernel32.dll", "TlsSetValue",                        k32_TlsSetValue                        },
    { "kernel32.dll", "TryEnterCriticalSection",            k32_TryEnterCriticalSection            },
    { "kernel32.dll", "WaitForMultipleObjects",             k32_WaitForMultipleObjects             },
    { "kernel32.dll", "WaitForMultipleObjectsEx",           k32_WaitForMultipleObjectsEx           },
    { "kernel32.dll", "WaitForSingleObject",                k32_WaitForSingleObject                },
    { NULL, NULL, NULL }
};

void win32_init_kernel_thread(void) {
    sync_ensure_init();
    win32_register_exports(kKernelThreadExports);
}
