/*
 * Clean-room thread/CPU context lifecycle, PEB/TEB setup, and PE32 loader
 * for lb3-clean.
 */
#include "vm_internal.h"
#include "win32_api.h"

#include <errno.h>
#include <pthread.h>
#include <strings.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#define LOADER_ERR(...) do { VM_LOG(__VA_ARGS__); __android_log_print(ANDROID_LOG_ERROR, "lb3-vm", __VA_ARGS__); } while (0)
#else
#define LOADER_ERR(...) VM_LOG(__VA_ARGS__)
#endif

/* ---- Constants & PE32 format definitions ---- */

#define VM_PEB_SIZE         0x1000u
#define VM_TLS_ARR_BASE     (VM_TEB_BASE + (uint32_t)VM_MAX_THREADS * VM_TEB_STRIDE)
#define VM_TLS_ARR_STRIDE   64u
#define VM_MAX_MODULES      64
#define VM_MAX_FWD_DEPTH    8
#define VM_MAX_TLS_CBS      256u

#define PE_DOS_MAGIC        0x5A4Du      /* "MZ" */
#define PE_NT_SIGNATURE     0x00004550u  /* "PE\0\0" */
#define PE_MACHINE_I386     0x014Cu
#define PE_OPT32_MAGIC      0x010Bu

#define PE_DIR_EXPORT       0u
#define PE_DIR_IMPORT       1u
#define PE_DIR_RESOURCE     2u
#define PE_DIR_BASERELOC    5u
#define PE_DIR_TLS          9u

#define PE_REL_ABSOLUTE     0u
#define PE_REL_HIGHLOW      3u

/* ---- Internal state ---- */

typedef struct VmThreadSlot {
    bool      in_use;
    pthread_t host_thread;
    X86Ctx   *ctx;
    uint32_t  teb_va;
    uint32_t  tls_arr_va;
    uint32_t  tls_block_va;
} VmThreadSlot;

typedef struct VmStaticTls {
    bool     present;
    uint32_t raw_start;
    uint32_t raw_size;
    uint32_t zero_fill;
    uint32_t callbacks_va;
} VmStaticTls;

static pthread_mutex_t g_thread_lock = PTHREAD_MUTEX_INITIALIZER;
static VmThreadSlot    g_thread_slots[VM_MAX_THREADS];
static uint32_t        g_next_tid = 0x1004u;
static VmStaticTls     g_static_tls;
static __thread X86Ctx *t_current_ctx = NULL;

static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static VmModule        g_modules[VM_MAX_MODULES];
static int             g_module_count = 0;

/* ---- Local helpers ---- */

static inline uint16_t rd16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static const char *path_basename(const char *path) {
    if (!path) return "";
    const char *s1 = strrchr(path, '/');
    const char *s2 = strrchr(path, '\\');
    const char *sep = (s1 && s2) ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
    return sep ? (sep + 1) : path;
}

static bool module_name_matches(const char *mod_name, const char *query) {
    if (strcasecmp(mod_name, query) == 0) {
        return true;
    }
    size_t mlen = strlen(mod_name);
    size_t qlen = strlen(query);
    if (mlen == qlen + 4u &&
        strcasecmp(mod_name + qlen, ".dll") == 0 &&
        strncasecmp(mod_name, query, qlen) == 0) {
        return true;
    }
    return false;
}

static bool parse_ordinal_str(const char *s, uint32_t *out_ord) {
    const char *p = NULL;
    if (s[0] == '#') {
        p = s + 1;
    } else if (strncmp(s, "ord_", 4) == 0) {
        p = s + 4;
    } else {
        return false;
    }
    if (*p == '\0') {
        return false;
    }
    uint32_t val = 0u;
    for (; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        val = val * 10u + (uint32_t)(*p - '0');
        if (val > 0xFFFFu) {
            return false;
        }
    }
    *out_ord = val;
    return true;
}

/* Allocate and populate the static .tls block for an active thread slot.
 * Caller must hold g_thread_lock. */
static void tls_alloc_for_slot_locked(VmThreadSlot *s) {
    if (!g_static_tls.present) {
        return;
    }
    uint32_t total = g_static_tls.raw_size + g_static_tls.zero_fill;
    if (total == 0u) {
        return;
    }
    if (s->tls_block_va != 0u) {
        vm_heap_free(s->tls_block_va);
        s->tls_block_va = 0u;
    }
    uint32_t blk_va = vm_heap_alloc(total, true);
    if (blk_va == 0u) {
        vm_panic("vm_loader: failed to allocate static TLS block (%u bytes)", total);
    }
    if (g_static_tls.raw_size > 0u && g_static_tls.raw_start != 0u) {
        memcpy(g_vm_mem + blk_va, g_vm_mem + g_static_tls.raw_start, g_static_tls.raw_size);
    }
    vm_w32(s->tls_arr_va + 0u, blk_va);
    s->tls_block_va = blk_va;
}

/* ---- 1. Thread / CPU Lifecycle & PEB ---- */

void vm_loader_init(void) {
    if (!g_vm_mem) {
        vm_panic("vm_loader_init: guest memory arena not initialized");
    }

    memset(g_vm_mem + VM_PEB_ADDR, 0, VM_PEB_SIZE);

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t num_procs = (ncpu >= 1 && ncpu <= 256) ? (uint32_t)ncpu : 4u;

    vm_w8(VM_PEB_ADDR + 0x02u, 0u);             /* BeingDebugged */
    vm_w32(VM_PEB_ADDR + 0x08u, VM_EXE_BASE);   /* ImageBaseAddress */
    vm_w32(VM_PEB_ADDR + 0x18u, VM_HEAP_START); /* ProcessHeap */
    vm_w32(VM_PEB_ADDR + 0x64u, num_procs);     /* NumberOfProcessors */
    vm_w32(VM_PEB_ADDR + 0xA4u, 6u);            /* OSMajorVersion (Win7) */
    vm_w32(VM_PEB_ADDR + 0xA8u, 1u);            /* OSMinorVersion */
    vm_w32(VM_PEB_ADDR + 0xACu, 7601u);         /* OSBuildNumber (low 16) + OSCSDVersion (0) */
    vm_w32(VM_PEB_ADDR + 0xB0u, 2u);            /* OSPlatformId (VER_PLATFORM_WIN32_NT) */
    vm_w32(VM_PEB_ADDR + 0xB4u, 2u);            /* OSPlatformId / ImageSubsystem (GUI) */

    VM_LOG("vm_loader_init: PEB initialized at 0x%08X (cpus=%u)", VM_PEB_ADDR, num_procs);
}

X86Ctx *vm_ctx_alloc(void) {
    void *p = NULL;
    if (posix_memalign(&p, 16, sizeof(X86Ctx)) != 0 || !p) {
        vm_panic("vm_ctx_alloc: posix_memalign(%zu) failed", sizeof(X86Ctx));
    }
    memset(p, 0, sizeof(X86Ctx));
    X86Ctx *ctx = (X86Ctx *)p;
    ctx->thread_slot = -1;
    return ctx;
}

void vm_ctx_init_thread(X86Ctx *ctx) {
    if (!ctx) {
        vm_panic("vm_ctx_init_thread: NULL ctx");
    }

    pthread_mutex_lock(&g_thread_lock);

    int slot = -1;
    for (int i = 0; i < VM_MAX_THREADS; i++) {
        if (!g_thread_slots[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_thread_lock);
        vm_panic("vm_ctx_init_thread: exceeded VM_MAX_THREADS (%d)", VM_MAX_THREADS);
    }

    uint32_t tid = g_next_tid;
    g_next_tid += 4u;
    if (g_next_tid == 0u) {
        g_next_tid = 0x1004u;
    }

    uint32_t stack_base = VM_STACK_REGION + (uint32_t)slot * VM_STACK_STRIDE;
    uint32_t stack_top  = stack_base + VM_STACK_STRIDE;
    uint32_t teb_va     = VM_TEB_BASE + (uint32_t)slot * VM_TEB_STRIDE;
    uint32_t tls_arr_va = VM_TLS_ARR_BASE + (uint32_t)slot * VM_TLS_ARR_STRIDE;

    memset(g_vm_mem + stack_top - 64u, 0, 64u);
    memset(g_vm_mem + teb_va, 0, VM_TEB_STRIDE);
    memset(g_vm_mem + tls_arr_va, 0, VM_TLS_ARR_STRIDE);

    ctx->thread_slot = slot;
    ctx->tid         = tid;
    ctx->teb_va      = teb_va;
    ctx->esp         = stack_top - 64u;
    ctx->ebp         = ctx->esp;

    vm_fpu_init(ctx);
    ctx->mxcsr    = 0x1F80u;
    ctx->ic_table = vm_ic_alloc();

    /* Populate Win32 NT_TIB / TEB fields */
    vm_w32(teb_va + 0x00u, 0xFFFFFFFFu); /* SEH chain terminator */
    vm_w32(teb_va + 0x04u, stack_top);   /* StackBase (high address) */
    vm_w32(teb_va + 0x08u, stack_base);  /* StackLimit (low address) */
    vm_w32(teb_va + 0x18u, teb_va);      /* Self pointer */
    vm_w32(teb_va + 0x20u, 0x1000u);     /* PID */
    vm_w32(teb_va + 0x24u, tid);         /* TID */
    vm_w32(teb_va + 0x2Cu, tls_arr_va);  /* ThreadLocalStoragePointer */
    vm_w32(teb_va + 0x30u, VM_PEB_ADDR); /* ProcessEnvironmentBlock */
    vm_w32(teb_va + 0x34u, 0u);          /* LastErrorValue */

    VmThreadSlot *ts = &g_thread_slots[slot];
    ts->host_thread  = pthread_self();
    ts->ctx          = ctx;
    ts->teb_va       = teb_va;
    ts->tls_arr_va   = tls_arr_va;
    ts->tls_block_va = 0u;
    g_vm_last_dispatch_va[slot] = 0u;
    __atomic_store_n(&ts->in_use, true, __ATOMIC_RELEASE);

    tls_alloc_for_slot_locked(ts);

    pthread_mutex_unlock(&g_thread_lock);

    t_current_ctx = ctx;

    VM_TRACE("vm_ctx_init_thread: slot=%d tid=0x%X teb=0x%08X esp=0x%08X tls_arr=0x%08X",
             slot, tid, teb_va, ctx->esp, tls_arr_va);
}

void vm_ctx_release_thread(X86Ctx *ctx) {
    if (!ctx) {
        return;
    }

    uint32_t tls_blk = 0u;

    pthread_mutex_lock(&g_thread_lock);
    int slot = ctx->thread_slot;
    if (slot >= 0 && slot < VM_MAX_THREADS &&
        g_thread_slots[slot].in_use &&
        g_thread_slots[slot].ctx == ctx) {
        tls_blk = g_thread_slots[slot].tls_block_va;
        memset(&g_thread_slots[slot], 0, sizeof(g_thread_slots[slot]));
    }
    pthread_mutex_unlock(&g_thread_lock);

    if (tls_blk != 0u) {
        vm_heap_free(tls_blk);
    }
    if (ctx->ic_table) {
        vm_ic_free(ctx->ic_table);
        ctx->ic_table = NULL;
    }
    if (t_current_ctx == ctx) {
        t_current_ctx = NULL;
    }
    free(ctx);
}

X86Ctx *vm_ctx_current(void) {
    return t_current_ctx;
}

X86Ctx *vm_ctx_current_signal_safe(void) {
    pthread_t self = pthread_self();
    for (int i = 0; i < VM_MAX_THREADS; i++) {
        if (__atomic_load_n(&g_thread_slots[i].in_use, __ATOMIC_ACQUIRE) &&
            pthread_equal(g_thread_slots[i].host_thread, self)) {
            return g_thread_slots[i].ctx;
        }
    }
    return NULL;
}

void vm_set_last_error(X86Ctx *ctx, uint32_t err) {
    if (!ctx) {
        ctx = t_current_ctx;
    }
    if (ctx && ctx->teb_va) {
        vm_w32(ctx->teb_va + 0x34u, err);
    }
}

uint32_t vm_get_last_error(const X86Ctx *ctx) {
    if (!ctx) {
        ctx = t_current_ctx;
    }
    if (ctx && ctx->teb_va) {
        return vm_r32(ctx->teb_va + 0x34u);
    }
    return 0u;
}

/* ---- 2. Module Registry & PE32 Export Resolution ---- */

const VmModule *vm_find_module(const char *name) {
    const VmModule *found = NULL;

    pthread_mutex_lock(&g_mod_lock);
    if (!name) {
        for (int i = 0; i < g_module_count; i++) {
            if (g_modules[i].base_va == VM_EXE_BASE) {
                found = &g_modules[i];
                break;
            }
        }
        if (!found && g_module_count > 0) {
            found = &g_modules[0];
        }
    } else {
        const char *q = path_basename(name);
        for (int i = 0; i < g_module_count; i++) {
            if (module_name_matches(g_modules[i].name, q)) {
                found = &g_modules[i];
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_mod_lock);

    return found;
}

const VmModule *vm_find_module_by_base(uint32_t base) {
    if (base == 0u) {
        return NULL;
    }

    const VmModule *found = NULL;
    pthread_mutex_lock(&g_mod_lock);
    for (int i = 0; i < g_module_count; i++) {
        if (g_modules[i].base_va == base) {
            found = &g_modules[i];
            break;
        }
    }
    if (!found) {
        for (int i = 0; i < g_module_count; i++) {
            uint32_t b = g_modules[i].base_va;
            uint32_t sz = g_modules[i].image_size;
            if (base >= b && (uint64_t)base < (uint64_t)b + (uint64_t)sz) {
                found = &g_modules[i];
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_mod_lock);

    return found;
}

static uint32_t resolve_pe_export_depth(const VmModule *mod, const char *name_or_ord, int depth) {
    if (!mod || !mod->export_va || !name_or_ord || depth > VM_MAX_FWD_DEPTH) {
        return 0u;
    }

    uint32_t exp_rva = mod->export_va - mod->base_va;
    if ((uint64_t)exp_rva + 40u > mod->image_size) {
        return 0u;
    }

    uint32_t ord_base  = vm_r32(mod->export_va + 0x10u);
    uint32_t num_funcs = vm_r32(mod->export_va + 0x14u);
    uint32_t num_names = vm_r32(mod->export_va + 0x18u);
    uint32_t funcs_rva = vm_r32(mod->export_va + 0x1Cu);
    uint32_t names_rva = vm_r32(mod->export_va + 0x20u);
    uint32_t ords_rva  = vm_r32(mod->export_va + 0x24u);

    if (num_funcs == 0u || funcs_rva == 0u) {
        return 0u;
    }

    bool by_ord = false;
    uint32_t ord = 0u;

    if ((uintptr_t)name_or_ord <= 0xFFFFu) {
        by_ord = true;
        ord = (uint32_t)(uintptr_t)name_or_ord;
    } else if (parse_ordinal_str(name_or_ord, &ord)) {
        by_ord = true;
    }

    uint32_t func_rva = 0u;

    if (by_ord) {
        if (ord < ord_base) {
            return 0u;
        }
        uint32_t func_idx = ord - ord_base;
        if (func_idx >= num_funcs) {
            return 0u;
        }
        if ((uint64_t)funcs_rva + (uint64_t)func_idx * 4u + 4u > mod->image_size) {
            return 0u;
        }
        func_rva = vm_r32(mod->base_va + funcs_rva + func_idx * 4u);
    } else {
        if (num_names == 0u || names_rva == 0u || ords_rva == 0u) {
            return 0u;
        }
        if ((uint64_t)names_rva + (uint64_t)num_names * 4u > mod->image_size ||
            (uint64_t)ords_rva + (uint64_t)num_names * 2u > mod->image_size) {
            return 0u;
        }
        for (uint32_t i = 0; i < num_names; i++) {
            uint32_t sym_rva = vm_r32(mod->base_va + names_rva + i * 4u);
            if (sym_rva == 0u || sym_rva >= mod->image_size) {
                continue;
            }
            const char *exp_name = vm_cstr(mod->base_va + sym_rva);
            if (strcmp(exp_name, name_or_ord) == 0) {
                uint16_t ord_idx = vm_r16(mod->base_va + ords_rva + i * 2u);
                if (ord_idx >= num_funcs) {
                    return 0u;
                }
                if ((uint64_t)funcs_rva + (uint64_t)ord_idx * 4u + 4u > mod->image_size) {
                    return 0u;
                }
                func_rva = vm_r32(mod->base_va + funcs_rva + (uint32_t)ord_idx * 4u);
                break;
            }
        }
    }

    if (func_rva == 0u) {
        return 0u;
    }

    /* Check for forwarded export ("DLL.Symbol" or "DLL.#Ordinal") */
    if (func_rva >= exp_rva && (uint64_t)func_rva < (uint64_t)exp_rva + mod->export_size) {
        const char *fwd = vm_cstr(mod->base_va + func_rva);
        const char *dot = strrchr(fwd, '.');
        if (!dot || dot == fwd || dot[1] == '\0') {
            return 0u;
        }

        size_t dll_len = (size_t)(dot - fwd);
        if (dll_len >= 120u) {
            return 0u;
        }

        char dll_raw[128];
        char dll_ext[128];
        memcpy(dll_raw, fwd, dll_len);
        dll_raw[dll_len] = '\0';

        if (dll_len >= 4u && strcasecmp(dll_raw + dll_len - 4u, ".dll") == 0) {
            memcpy(dll_ext, dll_raw, dll_len + 1u);
        } else {
            snprintf(dll_ext, sizeof(dll_ext), "%s.dll", dll_raw);
        }

        const char *sym_part = dot + 1;
        const VmModule *target = vm_find_module(dll_ext);
        if (target) {
            return resolve_pe_export_depth(target, sym_part, depth + 1);
        }

        char ord_sym[32];
        const char *lookup_sym = sym_part;
        uint32_t fwd_ord = 0u;
        if (parse_ordinal_str(sym_part, &fwd_ord)) {
            snprintf(ord_sym, sizeof(ord_sym), "ord_%u", fwd_ord);
            lookup_sym = ord_sym;
        }

        uint32_t resolved = win32_resolve_import_opt(dll_ext, lookup_sym);
        if (!resolved) {
            resolved = win32_resolve_import_opt(dll_raw, lookup_sym);
        }
        return resolved;
    }

    return mod->base_va + func_rva;
}

uint32_t vm_resolve_pe_export(const VmModule *mod, const char *name_or_ord) {
    return resolve_pe_export_depth(mod, name_or_ord, 0);
}

/* ---- 3. Full PE32 Loader & TLS Callbacks ---- */

static void apply_base_relocations(uint32_t load_base, uint32_t size_of_image,
                                   uint32_t reloc_rva, uint32_t reloc_size,
                                   uint32_t delta) {
    if (delta == 0u || reloc_rva == 0u || reloc_size == 0u) {
        return;
    }

    uint32_t pos = 0u;
    while (pos + 8u <= reloc_size) {
        if ((uint64_t)reloc_rva + pos + 8u > size_of_image) {
            break;
        }
        uint32_t block_va   = load_base + reloc_rva + pos;
        uint32_t page_rva   = vm_r32(block_va + 0u);
        uint32_t block_size = vm_r32(block_va + 4u);

        if (block_size < 8u) {
            break;
        }
        if (pos + block_size > reloc_size) {
            block_size = reloc_size - pos;
        }
        if ((uint64_t)reloc_rva + pos + block_size > size_of_image) {
            break;
        }

        uint32_t count = (block_size - 8u) / 2u;
        for (uint32_t i = 0; i < count; i++) {
            uint16_t entry = vm_r16(block_va + 8u + i * 2u);
            uint16_t type  = (uint16_t)(entry >> 12);
            uint16_t off   = (uint16_t)(entry & 0x0FFFu);

            if (type == PE_REL_ABSOLUTE) {
                continue;
            }
            if (type == PE_REL_HIGHLOW) {
                uint32_t target_rva = page_rva + off;
                if ((uint64_t)target_rva + 4u <= size_of_image) {
                    uint32_t target_va = load_base + target_rva;
                    vm_w32(target_va, vm_r32(target_va) + delta);
                }
            } else {
                VM_LOG("vm_load_pe: unsupported reloc type %u at RVA 0x%08X",
                       (unsigned)type, page_rva + off);
            }
        }

        pos += block_size;
    }
}

static void parse_static_tls(const VmModule *mod, uint32_t tls_rva, uint32_t size_of_image) {
    if (!mod->tls_va || (uint64_t)tls_rva + 24u > size_of_image) {
        return;
    }

    uint32_t raw_start = vm_r32(mod->tls_va + 0x00u);
    uint32_t raw_end   = vm_r32(mod->tls_va + 0x04u);
    uint32_t idx_va    = vm_r32(mod->tls_va + 0x08u);
    uint32_t cb_va     = vm_r32(mod->tls_va + 0x0Cu);
    uint32_t zero_fill = vm_r32(mod->tls_va + 0x10u);

    if (idx_va != 0u) {
        vm_w32(idx_va, 0u);
    }

    uint32_t raw_size = (raw_start != 0u && raw_end > raw_start) ? (raw_end - raw_start) : 0u;
    if ((uint64_t)raw_start + (uint64_t)raw_size > 0x100000000ull ||
        (uint64_t)raw_size + (uint64_t)zero_fill > 0x10000000ull) {
        VM_LOG("vm_load_pe: ignoring invalid static TLS range in %s", mod->name);
        return;
    }

    pthread_mutex_lock(&g_thread_lock);
    g_static_tls.present      = true;
    g_static_tls.raw_start    = raw_start;
    g_static_tls.raw_size     = raw_size;
    g_static_tls.zero_fill    = zero_fill;
    g_static_tls.callbacks_va = cb_va;

    for (int i = 0; i < VM_MAX_THREADS; i++) {
        if (g_thread_slots[i].in_use) {
            tls_alloc_for_slot_locked(&g_thread_slots[i]);
        }
    }
    pthread_mutex_unlock(&g_thread_lock);

    VM_LOG("vm_load_pe: %s static TLS raw=0x%08X..0x%08X (%u + %u zero), idx=0x%08X, cb=0x%08X",
           mod->name, raw_start, raw_end, raw_size, zero_fill, idx_va, cb_va);
}

static void bind_imports(uint32_t load_base, uint32_t size_of_image, uint32_t imp_rva) {
    if (imp_rva == 0u) {
        return;
    }

    for (uint32_t desc_rva = imp_rva; (uint64_t)desc_rva + 20u <= size_of_image; desc_rva += 20u) {
        uint32_t desc_va          = load_base + desc_rva;
        uint32_t orig_first_thunk = vm_r32(desc_va + 0x00u);
        uint32_t name_rva         = vm_r32(desc_va + 0x0Cu);
        uint32_t first_thunk      = vm_r32(desc_va + 0x10u);

        if (orig_first_thunk == 0u && name_rva == 0u && first_thunk == 0u) {
            break;
        }
        if (name_rva == 0u || name_rva >= size_of_image ||
            first_thunk == 0u || first_thunk >= size_of_image) {
            break;
        }

        const char *dll_name = vm_cstr(load_base + name_rva);
        const VmModule *guest_mod = vm_find_module(dll_name);

        uint32_t ilt_rva = orig_first_thunk ? orig_first_thunk : first_thunk;
        uint32_t iat_rva = first_thunk;

        for (uint32_t idx = 0; ; idx++) {
            uint64_t ilt_off = (uint64_t)ilt_rva + (uint64_t)idx * 4u;
            uint64_t iat_off = (uint64_t)iat_rva + (uint64_t)idx * 4u;
            if (ilt_off + 4u > size_of_image || iat_off + 4u > size_of_image) {
                break;
            }

            uint32_t thunk_val = vm_r32(load_base + (uint32_t)ilt_off);
            if (thunk_val == 0u) {
                break;
            }

            uint32_t resolved = 0u;
            if (thunk_val & 0x80000000u) {
                uint32_t ord = thunk_val & 0xFFFFu;
                char ord_buf[32];
                snprintf(ord_buf, sizeof(ord_buf), "ord_%u", ord);

                if (guest_mod) {
                    resolved = vm_resolve_pe_export(guest_mod, (const char *)(uintptr_t)ord);
                }
                if (!resolved) {
                    resolved = win32_resolve_import(dll_name, ord_buf);
                }
            } else {
                if ((uint64_t)thunk_val + 2u >= size_of_image) {
                    VM_LOG("vm_load_pe: invalid import-by-name RVA 0x%08X in %s", thunk_val, dll_name);
                    continue;
                }
                const char *sym_name = vm_cstr(load_base + thunk_val + 2u);
                if (guest_mod) {
                    resolved = vm_resolve_pe_export(guest_mod, sym_name);
                }
                if (!resolved) {
                    resolved = win32_resolve_import(dll_name, sym_name);
                }
            }

            vm_w32(load_base + (uint32_t)iat_off, resolved);
        }
    }
}

const VmModule *vm_load_pe(const char *path, uint32_t target_base, bool run_dllmain, X86Ctx *ctx) {
    if (!path || !g_vm_mem) {
        VM_LOG("vm_load_pe: invalid arguments");
        return NULL;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        LOADER_ERR("vm_load_pe: cannot open '%s': errno=%d (%s)", path, errno, strerror(errno));
        return NULL;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        LOADER_ERR("vm_load_pe: fseek failed on '%s': errno=%d", path, errno);
        return NULL;
    }
    long fsz_long = ftell(f);
    if (fsz_long < 64 || (uint64_t)fsz_long > 0x7FFFFFFFull) {
        fclose(f);
        LOADER_ERR("vm_load_pe: invalid file size (%ld) for '%s'", fsz_long, path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        LOADER_ERR("vm_load_pe: rewind failed on '%s'", path);
        return NULL;
    }

    size_t file_size = (size_t)fsz_long;
    uint8_t *buf = (uint8_t *)malloc(file_size);
    if (!buf) {
        fclose(f);
        LOADER_ERR("vm_load_pe: out of host memory (%zu bytes) for '%s'", file_size, path);
        return NULL;
    }

    if (fread(buf, 1, file_size, f) != file_size) {
        fclose(f);
        free(buf);
        LOADER_ERR("vm_load_pe: short read on '%s'", path);
        return NULL;
    }
    fclose(f);

    /* Validate DOS header */
    if (rd16(buf + 0x00) != PE_DOS_MAGIC) {
        LOADER_ERR("vm_load_pe: bad DOS magic in '%s'", path);
        free(buf);
        return NULL;
    }
    uint32_t e_lfanew = rd32(buf + 0x3C);
    if ((uint64_t)e_lfanew + 24u > file_size) {
        LOADER_ERR("vm_load_pe: invalid e_lfanew (0x%X) in '%s'", e_lfanew, path);
        free(buf);
        return NULL;
    }

    /* Validate NT signature and IMAGE_FILE_HEADER */
    if (rd32(buf + e_lfanew) != PE_NT_SIGNATURE) {
        LOADER_ERR("vm_load_pe: bad PE signature in '%s'", path);
        free(buf);
        return NULL;
    }

    uint32_t fh_off       = e_lfanew + 4u;
    uint16_t machine      = rd16(buf + fh_off + 0x00u);
    uint16_t num_sections = rd16(buf + fh_off + 0x02u);
    uint16_t opt_size     = rd16(buf + fh_off + 0x10u);

    if (machine != PE_MACHINE_I386) {
        LOADER_ERR("vm_load_pe: unsupported machine 0x%04X in '%s'", (unsigned)machine, path);
        free(buf);
        return NULL;
    }

    uint32_t opt_off = fh_off + 20u;
    if (opt_size < 0x60u || (uint64_t)opt_off + opt_size > file_size) {
        LOADER_ERR("vm_load_pe: invalid optional header size (%u) in '%s'", (unsigned)opt_size, path);
        free(buf);
        return NULL;
    }

    if (rd16(buf + opt_off + 0x00u) != PE_OPT32_MAGIC) {
        LOADER_ERR("vm_load_pe: not a PE32 image in '%s'", path);
        free(buf);
        return NULL;
    }

    uint32_t entry_rva      = rd32(buf + opt_off + 0x10u);
    uint32_t preferred_base = rd32(buf + opt_off + 0x1Cu);
    uint32_t size_of_image  = rd32(buf + opt_off + 0x38u);
    uint32_t size_of_hdrs   = rd32(buf + opt_off + 0x3Cu);
    uint32_t num_dirs       = rd32(buf + opt_off + 0x5Cu);

    uint32_t max_dirs = (opt_size - 0x60u) / 8u;
    if (num_dirs > max_dirs) {
        num_dirs = max_dirs;
    }
    if (num_dirs > 16u) {
        num_dirs = 16u;
    }

    uint32_t sec_off = opt_off + opt_size;
    if ((uint64_t)sec_off + (uint64_t)num_sections * 40u > file_size) {
        VM_LOG("vm_load_pe: section table out of bounds in '%s'", path);
        free(buf);
        return NULL;
    }

    uint32_t load_base = target_base ? target_base : preferred_base;
    if (load_base < VM_GUARD_END || size_of_image == 0u ||
        (uint64_t)load_base + (uint64_t)size_of_image > 0x100000000ull) {
        VM_LOG("vm_load_pe: invalid mapping 0x%08X + 0x%X for '%s'",
               load_base, size_of_image, path);
        free(buf);
        return NULL;
    }

    /* Extract data directory entries */
    uint32_t dir_rva[16]  = {0};
    uint32_t dir_size[16] = {0};
    for (uint32_t i = 0; i < num_dirs; i++) {
        dir_rva[i]  = rd32(buf + opt_off + 0x60u + i * 8u);
        dir_size[i] = rd32(buf + opt_off + 0x60u + i * 8u + 4u);
    }

    /* Zero image region and copy headers + sections */
    memset(g_vm_mem + load_base, 0, size_of_image);

    uint32_t hdr_copy = size_of_hdrs;
    if (hdr_copy > file_size) {
        hdr_copy = (uint32_t)file_size;
    }
    if (hdr_copy > size_of_image) {
        hdr_copy = size_of_image;
    }
    memcpy(g_vm_mem + load_base, buf, hdr_copy);

    for (uint16_t i = 0; i < num_sections; i++) {
        const uint8_t *sh = buf + sec_off + (uint32_t)i * 40u;
        uint32_t sec_va   = rd32(sh + 0x0Cu);
        uint32_t raw_size = rd32(sh + 0x10u);
        uint32_t raw_ptr  = rd32(sh + 0x14u);

        if (raw_size == 0u || raw_ptr == 0u) {
            continue;
        }
        if (raw_ptr >= file_size || sec_va >= size_of_image) {
            VM_LOG("vm_load_pe: skipping out-of-bounds section %u in '%s'", (unsigned)i, path);
            continue;
        }

        uint32_t copy_len = raw_size;
        if ((uint64_t)raw_ptr + copy_len > file_size) {
            copy_len = (uint32_t)(file_size - raw_ptr);
        }
        if ((uint64_t)sec_va + copy_len > size_of_image) {
            copy_len = size_of_image - sec_va;
        }
        memcpy(g_vm_mem + load_base + sec_va, buf + raw_ptr, copy_len);
    }

    free(buf);

    /* Apply base relocations if loaded away from preferred base */
    if (load_base != preferred_base) {
        apply_base_relocations(load_base, size_of_image,
                               dir_rva[PE_DIR_BASERELOC],
                               dir_size[PE_DIR_BASERELOC],
                               load_base - preferred_base);
    }

    /* Register module BEFORE IAT binding and DllMain */
    pthread_mutex_lock(&g_mod_lock);
    if (g_module_count >= VM_MAX_MODULES) {
        pthread_mutex_unlock(&g_mod_lock);
        VM_LOG("vm_load_pe: module table full (%d) loading '%s'", VM_MAX_MODULES, path);
        return NULL;
    }
    VmModule *mod = &g_modules[g_module_count];
    memset(mod, 0, sizeof(*mod));
    snprintf(mod->name, sizeof(mod->name), "%s", path_basename(path));
    mod->base_va     = load_base;
    mod->image_size  = size_of_image;
    mod->entry_va    = (entry_rva && entry_rva < size_of_image) ? (load_base + entry_rva) : 0u;
    mod->rsrc_va     = (dir_rva[PE_DIR_RESOURCE] && dir_rva[PE_DIR_RESOURCE] < size_of_image)
                           ? (load_base + dir_rva[PE_DIR_RESOURCE]) : 0u;
    mod->rsrc_size   = mod->rsrc_va ? dir_size[PE_DIR_RESOURCE] : 0u;
    mod->export_va   = (dir_rva[PE_DIR_EXPORT] && (uint64_t)dir_rva[PE_DIR_EXPORT] + 40u <= size_of_image)
                           ? (load_base + dir_rva[PE_DIR_EXPORT]) : 0u;
    mod->export_size = mod->export_va ? dir_size[PE_DIR_EXPORT] : 0u;
    mod->tls_va      = (dir_rva[PE_DIR_TLS] && (uint64_t)dir_rva[PE_DIR_TLS] + 24u <= size_of_image)
                           ? (load_base + dir_rva[PE_DIR_TLS]) : 0u;
    g_module_count++;
    pthread_mutex_unlock(&g_mod_lock);

    VM_LOG("vm_load_pe: mapped %s at 0x%08X (size=0x%X, entry=0x%08X, pref=0x%08X)",
           mod->name, mod->base_va, mod->image_size, mod->entry_va, preferred_base);

    /* Parse static .tls directory and backfill all active threads */
    if (mod->tls_va != 0u) {
        parse_static_tls(mod, dir_rva[PE_DIR_TLS], size_of_image);
    }

    /* Bind all IAT imports */
    bind_imports(load_base, size_of_image, dir_rva[PE_DIR_IMPORT]);

    /* Optionally run DllMain(base, DLL_PROCESS_ATTACH, NULL) */
    if (run_dllmain && mod->entry_va != 0u && ctx != NULL) {
        uint32_t args[3] = { mod->base_va, 1u, 0u };
        VM_LOG("vm_load_pe: running DllMain for %s at 0x%08X", mod->name, mod->entry_va);
        vm_call_guest(ctx, mod->entry_va, 3, args);
    }

    return mod;
}

void vm_run_tls_callbacks(const VmModule *mod, X86Ctx *ctx, uint32_t reason) {
    if (!mod || !mod->tls_va || !ctx) {
        return;
    }

    uint32_t cb_arr_va = vm_r32(mod->tls_va + 0x0Cu);
    if (cb_arr_va == 0u) {
        return;
    }

    for (uint32_t i = 0; i < VM_MAX_TLS_CBS; i++) {
        uint32_t cb_va = vm_r32(cb_arr_va + i * 4u);
        if (cb_va == 0u) {
            break;
        }
        uint32_t args[3] = { mod->base_va, reason, 0u };
        VM_LOG("vm_run_tls_callbacks: %s cb[%u]=0x%08X reason=%u", mod->name, i, cb_va, reason);
        vm_call_guest(ctx, cb_va, 3, args);
    }
}
