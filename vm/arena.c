/*
 * Guest 4 GiB flat memory arena, bump misc allocator, segregated-bin heap
 * allocator with O(1) physical coalescing, and VirtualAlloc/VirtualFree pool.
 * Original clean-room implementation for lb3-clean.
 */
#define _GNU_SOURCE

#include "vm_internal.h"

#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>

/* ---- Global flat 4 GiB guest memory base ---- */
uint8_t *g_vm_mem = NULL;
static pthread_mutex_t s_arena_init_mu = PTHREAD_MUTEX_INITIALIZER;

/* ---- Misc bump allocator state [VM_MISC_ADDR, VM_HEAP_START) ---- */
static pthread_mutex_t s_misc_mu     = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        s_misc_cursor = VM_MISC_ADDR;

/* ---- Guest heap allocator [VM_HEAP_START, VM_HEAP_LIMIT) ---- */
#define HEAP_ALIGN       16u
#define HEAP_HDR_SIZE    16u
#define HEAP_MIN_BLOCK   32u
#define HEAP_FLAG_ALLOC  1u
#define HEAP_SIZE_MASK   (~15u)
#define HEAP_MAGIC_ALLOC 0x4C423341u /* "LB3A" */
#define HEAP_MAGIC_FREE  0x4C423346u /* "LB3F" */
#define HEAP_NUM_BINS    64

typedef struct HeapBlock {
    uint32_t size_flags; /* total block size (multiple of 16), bit 0 = ALLOC */
    uint32_t req_size;   /* exact requested size for vm_heap_size */
    uint32_t magic;      /* HEAP_MAGIC_ALLOC or HEAP_MAGIC_FREE */
    uint32_t prev_block; /* guest VA of physically previous block, 0 if first */
} HeapBlock;

typedef struct HeapFreeLinks {
    uint32_t prev_free;
    uint32_t next_free;
} HeapFreeLinks;

_Static_assert(sizeof(HeapBlock) == HEAP_HDR_SIZE, "HeapBlock must be 16 bytes");
_Static_assert(sizeof(HeapFreeLinks) <= HEAP_MIN_BLOCK - HEAP_HDR_SIZE,
               "HeapFreeLinks must fit inside minimum block payload");

static pthread_mutex_t s_heap_mu    = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        s_heap_brk   = VM_HEAP_START;
static uint32_t        s_heap_tail  = 0u;
static uint32_t        s_bins[HEAP_NUM_BINS];
static uint64_t        s_bin_bitmap = 0ULL;

/* ---- Guest VirtualAlloc pool [VM_VALLOC_START, VM_VALLOC_LIMIT) ---- */
#define VM_VALLOC_GRAN 0x10000u /* 64 KiB allocation granularity */

typedef struct VallocRegion {
    uint32_t base;
    uint32_t size;
} VallocRegion;

static pthread_mutex_t s_valloc_mu     = PTHREAD_MUTEX_INITIALIZER;
static VallocRegion   *s_valloc_regs   = NULL;
static size_t          s_valloc_count  = 0u;
static size_t          s_valloc_cap    = 0u;
static uint32_t        s_valloc_cursor = VM_VALLOC_START;

/* ---- Arena initialization ---- */

void vm_arena_init(void) {
    if (__builtin_expect(__atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) != NULL, 1)) {
        return;
    }

    pthread_mutex_lock(&s_arena_init_mu);
    if (__atomic_load_n(&g_vm_mem, __ATOMIC_RELAXED) != NULL) {
        pthread_mutex_unlock(&s_arena_init_mu);
        return;
    }

    void *mem = mmap(NULL, (size_t)(1ULL << 32), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) {
        int err = errno;
        pthread_mutex_unlock(&s_arena_init_mu);
        vm_panic("vm_arena_init: mmap(4 GiB) failed (errno=%d: %s)", err, strerror(err));
    }

    if (mprotect(mem, (size_t)VM_GUARD_END, PROT_NONE) != 0) {
        int err = errno;
        munmap(mem, (size_t)(1ULL << 32));
        pthread_mutex_unlock(&s_arena_init_mu);
        vm_panic("vm_arena_init: mprotect(0x0..0x%X, PROT_NONE) failed (errno=%d: %s)",
                 VM_GUARD_END, err, strerror(err));
    }

    /* Reset allocator states before publishing g_vm_mem */
    pthread_mutex_lock(&s_misc_mu);
    s_misc_cursor = VM_MISC_ADDR;
    pthread_mutex_unlock(&s_misc_mu);

    pthread_mutex_lock(&s_heap_mu);
    s_heap_brk   = VM_HEAP_START;
    s_heap_tail  = 0u;
    s_bin_bitmap = 0ULL;
    memset(s_bins, 0, sizeof(s_bins));
    pthread_mutex_unlock(&s_heap_mu);

    pthread_mutex_lock(&s_valloc_mu);
    free(s_valloc_regs);
    s_valloc_regs   = NULL;
    s_valloc_count  = 0u;
    s_valloc_cap    = 0u;
    s_valloc_cursor = VM_VALLOC_START;
    pthread_mutex_unlock(&s_valloc_mu);

    __atomic_store_n(&g_vm_mem, (uint8_t *)mem, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_arena_init_mu);
}

/* ---- Misc bump allocator ---- */

uint32_t vm_misc_alloc(uint32_t size, uint32_t align) {
    if (__builtin_expect(__atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL, 0)) {
        vm_arena_init();
    }
    if (align == 0u) {
        align = 16u;
    }

    pthread_mutex_lock(&s_misc_mu);
    uint64_t cur = (uint64_t)s_misc_cursor;
    uint64_t aligned;
    if ((align & (align - 1u)) == 0u) {
        uint64_t mask = (uint64_t)align - 1u;
        aligned = (cur + mask) & ~mask;
    } else {
        uint64_t rem = cur % (uint64_t)align;
        aligned = (rem == 0u) ? cur : (cur + ((uint64_t)align - rem));
    }

    uint64_t end = aligned + (uint64_t)size;
    if (aligned >= (uint64_t)VM_HEAP_START || end > (uint64_t)VM_HEAP_START) {
        pthread_mutex_unlock(&s_misc_mu);
        return 0u;
    }

    s_misc_cursor = (uint32_t)end;
    pthread_mutex_unlock(&s_misc_mu);

    if (size > 0u) {
        memset(g_vm_mem + aligned, 0, (size_t)size);
    }
    return (uint32_t)aligned;
}

/* ---- Guest heap allocator internals ---- */

static inline HeapBlock *heap_blk(uint32_t va) {
    return (HeapBlock *)(void *)(g_vm_mem + va);
}

static inline HeapFreeLinks *heap_free_links(uint32_t va) {
    return (HeapFreeLinks *)(void *)(g_vm_mem + va + HEAP_HDR_SIZE);
}

static inline uint32_t heap_blk_size(const HeapBlock *blk) {
    return blk->size_flags & HEAP_SIZE_MASK;
}

static inline bool heap_blk_is_alloc(const HeapBlock *blk) {
    return (blk->size_flags & HEAP_FLAG_ALLOC) != 0u;
}

/*
 * Map a valid block size (multiple of 16, >= 32, <= 1 GiB) to bin 0..63:
 *   Bins  0..30: exact sizes 32, 48, 64, ..., 512 (step 16)
 *   Bins 31..54: half-power-of-two classes for (512, 2 MiB]
 *   Bins 55..63: power-of-two classes for (2 MiB, 1 GiB]
 */
static inline int heap_bin_index(uint32_t bsize) {
    if (bsize <= 512u) {
        return (int)((bsize - HEAP_MIN_BLOCK) >> 4);
    }
    uint32_t s = bsize - 1u;
    int msb = 31 - __builtin_clz(s); /* >= 9 since s >= 527 */
    int bin;
    if (msb <= 20) {
        int sub = (int)((s >> (msb - 1)) & 1u);
        bin = 31 + (msb - 9) * 2 + sub;
    } else {
        bin = 55 + (msb - 21);
    }
    if (bin >= HEAP_NUM_BINS) {
        bin = HEAP_NUM_BINS - 1;
    }
    return bin;
}

static void heap_bin_insert(uint32_t va, uint32_t bsize) {
    int bin = heap_bin_index(bsize);
    uint32_t old_head = s_bins[bin];
    HeapFreeLinks *fl = heap_free_links(va);
    fl->prev_free = 0u;
    fl->next_free = old_head;
    if (old_head != 0u) {
        heap_free_links(old_head)->prev_free = va;
    }
    s_bins[bin] = va;
    s_bin_bitmap |= (1ULL << bin);
}

static void heap_bin_remove(uint32_t va, uint32_t bsize) {
    int bin = heap_bin_index(bsize);
    HeapFreeLinks *fl = heap_free_links(va);
    uint32_t prev = fl->prev_free;
    uint32_t next = fl->next_free;
    if (prev != 0u) {
        heap_free_links(prev)->next_free = next;
    } else {
        s_bins[bin] = next;
        if (next == 0u) {
            s_bin_bitmap &= ~(1ULL << bin);
        }
    }
    if (next != 0u) {
        heap_free_links(next)->prev_free = prev;
    }
    fl->prev_free = 0u;
    fl->next_free = 0u;
}

static uint32_t heap_calc_block_size(uint32_t req_size) {
    uint64_t payload;
    if (req_size == 0u) {
        payload = (uint64_t)HEAP_ALIGN;
    } else {
        payload = ((uint64_t)req_size + (HEAP_ALIGN - 1u)) & ~(uint64_t)(HEAP_ALIGN - 1u);
    }
    uint64_t total = (uint64_t)HEAP_HDR_SIZE + payload;
    if (total < (uint64_t)HEAP_MIN_BLOCK) {
        total = (uint64_t)HEAP_MIN_BLOCK;
    }
    if (total > (uint64_t)(VM_HEAP_LIMIT - VM_HEAP_START)) {
        return 0u;
    }
    return (uint32_t)total;
}

static uint32_t heap_find_fit(uint32_t need) {
    int bin = heap_bin_index(need);
    uint32_t resume = 0u;

    if ((s_bin_bitmap & (1ULL << bin)) != 0ULL) {
        uint32_t head = s_bins[bin];
        if (bin <= 30) {
            /* Exact small-size bin: O(1) exact fit */
            return head;
        }
        /* Bounded search in the same range bin first */
        uint32_t cur = head;
        uint32_t best = 0u;
        uint32_t best_size = UINT32_MAX;
        for (int steps = 0; cur != 0u && steps < 32; steps++) {
            uint32_t bsize = heap_blk_size(heap_blk(cur));
            if (bsize >= need && bsize < best_size) {
                best = cur;
                best_size = bsize;
                if (bsize == need) {
                    return best;
                }
            }
            cur = heap_free_links(cur)->next_free;
        }
        if (best != 0u) {
            return best;
        }
        resume = cur;
    }

    /* Any block in a strictly higher bin is guaranteed >= need (O(1) via ctzll) */
    if (bin < HEAP_NUM_BINS - 1) {
        uint64_t higher_mask = s_bin_bitmap & (~0ULL << (bin + 1));
        if (higher_mask != 0ULL) {
            int b2 = __builtin_ctzll(higher_mask);
            return s_bins[b2];
        }
    }

    /* No higher bin available: finish scanning the remainder of the target bin */
    for (uint32_t cur = resume; cur != 0u; cur = heap_free_links(cur)->next_free) {
        if (heap_blk_size(heap_blk(cur)) >= need) {
            return cur;
        }
    }
    return 0u;
}

/*
 * Split an allocated block at `va` (current total size `old_size`) down to
 * `new_size`, turning the remainder into a free block (coalesced with any
 * adjacent free next block to preserve the no-adjacent-free invariant).
 * Caller guarantees old_size - new_size >= HEAP_MIN_BLOCK.
 */
static void heap_split_tail_free(uint32_t va, uint32_t old_size, uint32_t new_size) {
    uint32_t rem_va   = va + new_size;
    uint32_t rem_size = old_size - new_size;
    uint32_t after_va = va + old_size;

    if (after_va < s_heap_brk) {
        HeapBlock *after_blk = heap_blk(after_va);
        if (!heap_blk_is_alloc(after_blk) && after_blk->magic == HEAP_MAGIC_FREE) {
            uint32_t after_size = heap_blk_size(after_blk);
            heap_bin_remove(after_va, after_size);
            after_blk->magic = 0u;
            rem_size += after_size;
            after_va += after_size;
        }
    }

    HeapBlock *rem_blk  = heap_blk(rem_va);
    rem_blk->size_flags = rem_size;
    rem_blk->req_size   = 0u;
    rem_blk->magic      = HEAP_MAGIC_FREE;
    rem_blk->prev_block = va;

    if (after_va < s_heap_brk) {
        heap_blk(after_va)->prev_block = rem_va;
    } else {
        s_heap_tail = rem_va;
    }

    heap_blk(va)->size_flags = new_size | HEAP_FLAG_ALLOC;
    heap_bin_insert(rem_va, rem_size);
}

static bool heap_validate_locked(uint32_t ptr, const char *caller) {
    if (ptr < VM_HEAP_START + HEAP_HDR_SIZE || ptr >= s_heap_brk ||
        (ptr & (HEAP_ALIGN - 1u)) != 0u) {
        VM_LOG("%s: out-of-bounds or misaligned ptr=0x%08X (brk=0x%08X)",
               caller, ptr, s_heap_brk);
        return false;
    }

    uint32_t va = ptr - HEAP_HDR_SIZE;
    HeapBlock *blk = heap_blk(va);
    if (blk->magic != HEAP_MAGIC_ALLOC || !heap_blk_is_alloc(blk)) {
        VM_LOG("%s: bad magic or double-free ptr=0x%08X (magic=0x%08X flags=0x%08X)",
               caller, ptr, blk->magic, blk->size_flags);
        return false;
    }

    uint32_t bsize = heap_blk_size(blk);
    if (bsize < HEAP_MIN_BLOCK || (bsize & (HEAP_ALIGN - 1u)) != 0u ||
        (uint64_t)va + (uint64_t)bsize > (uint64_t)s_heap_brk) {
        VM_LOG("%s: corrupted block size ptr=0x%08X (bsize=0x%08X brk=0x%08X)",
               caller, ptr, bsize, s_heap_brk);
        return false;
    }
    return true;
}

static uint32_t heap_alloc_locked(uint32_t req_size, uint32_t need) {
    uint32_t va = heap_find_fit(need);
    if (va != 0u) {
        HeapBlock *blk = heap_blk(va);
        uint32_t bsize = heap_blk_size(blk);
        heap_bin_remove(va, bsize);

        blk->size_flags = bsize | HEAP_FLAG_ALLOC;
        blk->req_size   = req_size;
        blk->magic      = HEAP_MAGIC_ALLOC;

        if (bsize - need >= HEAP_MIN_BLOCK) {
            heap_split_tail_free(va, bsize, need);
        }
        return va;
    }

    /* If the tail block is currently free, grow it in place instead of creating a new block */
    if (s_heap_tail != 0u) {
        HeapBlock *tail_blk = heap_blk(s_heap_tail);
        if (!heap_blk_is_alloc(tail_blk) && tail_blk->magic == HEAP_MAGIC_FREE) {
            uint32_t tail_size = heap_blk_size(tail_blk);
            uint32_t extra = need - tail_size;
            if ((uint64_t)s_heap_brk + (uint64_t)extra > (uint64_t)VM_HEAP_LIMIT) {
                return 0u;
            }
            heap_bin_remove(s_heap_tail, tail_size);
            s_heap_brk += extra;
            tail_blk->size_flags = need | HEAP_FLAG_ALLOC;
            tail_blk->req_size   = req_size;
            tail_blk->magic      = HEAP_MAGIC_ALLOC;
            return s_heap_tail;
        }
    }

    /* Otherwise extend s_heap_brk */
    if ((uint64_t)s_heap_brk + (uint64_t)need > (uint64_t)VM_HEAP_LIMIT) {
        return 0u;
    }
    va = s_heap_brk;
    s_heap_brk += need;

    HeapBlock *blk  = heap_blk(va);
    blk->size_flags = need | HEAP_FLAG_ALLOC;
    blk->req_size   = req_size;
    blk->magic      = HEAP_MAGIC_ALLOC;
    blk->prev_block = s_heap_tail;
    s_heap_tail     = va;
    return va;
}

static void heap_free_locked(uint32_t va) {
    HeapBlock *blk = heap_blk(va);
    uint32_t cur_va   = va;
    uint32_t cur_size = heap_blk_size(blk);
    uint32_t prev_va  = blk->prev_block;
    uint32_t next_va  = va + cur_size;

    /* Coalesce with physical next free block */
    if (next_va < s_heap_brk) {
        HeapBlock *next_blk = heap_blk(next_va);
        if (!heap_blk_is_alloc(next_blk) && next_blk->magic == HEAP_MAGIC_FREE) {
            uint32_t next_size = heap_blk_size(next_blk);
            heap_bin_remove(next_va, next_size);
            next_blk->magic = 0u;
            cur_size += next_size;
        }
    }

    /* Coalesce with physical previous free block */
    if (prev_va != 0u) {
        HeapBlock *prev_blk = heap_blk(prev_va);
        if (!heap_blk_is_alloc(prev_blk) && prev_blk->magic == HEAP_MAGIC_FREE) {
            uint32_t prev_size = heap_blk_size(prev_blk);
            heap_bin_remove(prev_va, prev_size);
            blk->magic = 0u;
            cur_va    = prev_va;
            cur_size += prev_size;
            prev_va   = prev_blk->prev_block;
        }
    }

    HeapBlock *cblk  = heap_blk(cur_va);
    cblk->size_flags = cur_size;
    cblk->req_size   = 0u;
    cblk->magic      = HEAP_MAGIC_FREE;
    cblk->prev_block = prev_va;

    uint32_t after_va = cur_va + cur_size;
    if (after_va < s_heap_brk) {
        heap_blk(after_va)->prev_block = cur_va;
    } else {
        s_heap_tail = cur_va;
    }

    heap_bin_insert(cur_va, cur_size);
}

/* ---- Guest heap public API ---- */

uint32_t vm_heap_alloc(uint32_t size, bool zero_init) {
    if (__builtin_expect(__atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL, 0)) {
        vm_arena_init();
    }
    uint32_t need = heap_calc_block_size(size);
    if (need == 0u) {
        return 0u;
    }

    pthread_mutex_lock(&s_heap_mu);
    uint32_t va = heap_alloc_locked(size, need);
    pthread_mutex_unlock(&s_heap_mu);

    if (va == 0u) {
        return 0u;
    }
    uint32_t ptr = va + HEAP_HDR_SIZE;
    if (zero_init && size > 0u) {
        memset(g_vm_mem + ptr, 0, (size_t)size);
    }
    return ptr;
}

uint32_t vm_heap_realloc(uint32_t ptr, uint32_t size, bool zero_init) {
    if (ptr == 0u) {
        return vm_heap_alloc(size, zero_init);
    }
    if (__builtin_expect(__atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL, 0)) {
        return 0u;
    }
    uint32_t need = heap_calc_block_size(size);
    if (need == 0u) {
        return 0u;
    }

    pthread_mutex_lock(&s_heap_mu);
    if (!heap_validate_locked(ptr, "vm_heap_realloc")) {
        pthread_mutex_unlock(&s_heap_mu);
        return 0u;
    }

    uint32_t va        = ptr - HEAP_HDR_SIZE;
    HeapBlock *blk     = heap_blk(va);
    uint32_t cur_bsize = heap_blk_size(blk);
    uint32_t cur_cap   = cur_bsize - HEAP_HDR_SIZE;
    uint32_t old_req   = blk->req_size;

    /* Case 1: fits inside current block capacity (shrink or slack grow) */
    if (size <= cur_cap) {
        blk->req_size = size;
        if (cur_bsize - need >= HEAP_MIN_BLOCK) {
            heap_split_tail_free(va, cur_bsize, need);
        }
        pthread_mutex_unlock(&s_heap_mu);
        if (zero_init && size > old_req) {
            memset(g_vm_mem + ptr + old_req, 0, (size_t)(size - old_req));
        }
        return ptr;
    }

    /* Case 2a: expand in-place into an adjacent free next block */
    uint32_t next_va = va + cur_bsize;
    if (next_va < s_heap_brk) {
        HeapBlock *next_blk = heap_blk(next_va);
        if (!heap_blk_is_alloc(next_blk) && next_blk->magic == HEAP_MAGIC_FREE) {
            uint32_t next_size = heap_blk_size(next_blk);
            uint32_t combined  = cur_bsize + next_size;
            if (combined >= need) {
                heap_bin_remove(next_va, next_size);
                next_blk->magic = 0u;
                blk->size_flags = combined | HEAP_FLAG_ALLOC;
                blk->req_size   = size;

                uint32_t after_va = va + combined;
                if (after_va < s_heap_brk) {
                    heap_blk(after_va)->prev_block = va;
                } else {
                    s_heap_tail = va;
                }
                if (combined - need >= HEAP_MIN_BLOCK) {
                    heap_split_tail_free(va, combined, need);
                }
                pthread_mutex_unlock(&s_heap_mu);
                if (zero_init && size > old_req) {
                    memset(g_vm_mem + ptr + old_req, 0, (size_t)(size - old_req));
                }
                return ptr;
            }
        }
    } else if ((uint64_t)va + (uint64_t)need <= (uint64_t)VM_HEAP_LIMIT) {
        /* Case 2b: tail block can extend s_heap_brk directly in-place */
        s_heap_brk      = va + need;
        blk->size_flags = need | HEAP_FLAG_ALLOC;
        blk->req_size   = size;
        pthread_mutex_unlock(&s_heap_mu);
        if (zero_init && size > old_req) {
            memset(g_vm_mem + ptr + old_req, 0, (size_t)(size - old_req));
        }
        return ptr;
    }

    /* Case 3: allocate new block, copy payload outside lock, free old block */
    uint32_t new_va = heap_alloc_locked(size, need);
    pthread_mutex_unlock(&s_heap_mu);

    if (new_va == 0u) {
        return 0u;
    }

    uint32_t new_ptr  = new_va + HEAP_HDR_SIZE;
    uint32_t copy_len = (old_req < size) ? old_req : size;
    if (copy_len > 0u) {
        memcpy(g_vm_mem + new_ptr, g_vm_mem + ptr, (size_t)copy_len);
    }
    if (zero_init && size > copy_len) {
        memset(g_vm_mem + new_ptr + copy_len, 0, (size_t)(size - copy_len));
    }

    pthread_mutex_lock(&s_heap_mu);
    heap_free_locked(va);
    pthread_mutex_unlock(&s_heap_mu);
    return new_ptr;
}

void vm_heap_free(uint32_t ptr) {
    if (ptr == 0u || __atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL) {
        return;
    }
    pthread_mutex_lock(&s_heap_mu);
    if (heap_validate_locked(ptr, "vm_heap_free")) {
        heap_free_locked(ptr - HEAP_HDR_SIZE);
    }
    pthread_mutex_unlock(&s_heap_mu);
}

uint32_t vm_heap_size(uint32_t ptr) {
    if (ptr == 0u || __atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL) {
        return 0u;
    }
    pthread_mutex_lock(&s_heap_mu);
    uint32_t sz = 0u;
    if (heap_validate_locked(ptr, "vm_heap_size")) {
        sz = heap_blk(ptr - HEAP_HDR_SIZE)->req_size;
    }
    pthread_mutex_unlock(&s_heap_mu);
    return sz;
}

uint32_t vm_heap_strdup(const char *s) {
    if (s == NULL) {
        return 0u;
    }
    size_t len = strlen(s);
    if (len >= (size_t)(VM_HEAP_LIMIT - VM_HEAP_START)) {
        return 0u;
    }
    uint32_t ptr = vm_heap_alloc((uint32_t)(len + 1u), false);
    if (ptr == 0u) {
        return 0u;
    }
    memcpy(g_vm_mem + ptr, s, len + 1u);
    return ptr;
}

/* ---- Guest VirtualAlloc / VirtualFree ---- */

static size_t valloc_lower_bound(uint32_t base) {
    size_t lo = 0u;
    size_t hi = s_valloc_count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        if (s_valloc_regs[mid].base < base) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool valloc_range_free(uint32_t base, uint32_t size, size_t *out_pos) {
    uint64_t end = (uint64_t)base + (uint64_t)size;
    if (base < VM_VALLOC_START || end > (uint64_t)VM_VALLOC_LIMIT) {
        return false;
    }
    size_t pos = valloc_lower_bound(base);
    if (pos > 0u) {
        uint64_t prev_end = (uint64_t)s_valloc_regs[pos - 1u].base +
                            (uint64_t)s_valloc_regs[pos - 1u].size;
        if (prev_end > (uint64_t)base) {
            return false;
        }
    }
    if (pos < s_valloc_count && (uint64_t)s_valloc_regs[pos].base < end) {
        return false;
    }
    *out_pos = pos;
    return true;
}

static bool valloc_search_from(uint32_t start_va, uint32_t aligned_size,
                               uint32_t *out_base, size_t *out_pos) {
    uint64_t cand = (uint64_t)start_va;
    size_t i = valloc_lower_bound(start_va);
    if (i > 0u) {
        uint64_t prev_end = (uint64_t)s_valloc_regs[i - 1u].base +
                            (uint64_t)s_valloc_regs[i - 1u].size;
        if (prev_end > cand) {
            cand = prev_end;
        }
    }

    while (i < s_valloc_count) {
        uint64_t r_base = (uint64_t)s_valloc_regs[i].base;
        uint64_t r_end  = r_base + (uint64_t)s_valloc_regs[i].size;
        if (cand + (uint64_t)aligned_size <= r_base &&
            cand + (uint64_t)aligned_size <= (uint64_t)VM_VALLOC_LIMIT) {
            *out_base = (uint32_t)cand;
            *out_pos  = i;
            return true;
        }
        if (r_end > cand) {
            cand = r_end;
        }
        i++;
    }

    if (cand + (uint64_t)aligned_size <= (uint64_t)VM_VALLOC_LIMIT) {
        *out_base = (uint32_t)cand;
        *out_pos  = s_valloc_count;
        return true;
    }
    return false;
}

static bool valloc_insert_at(size_t pos, uint32_t base, uint32_t size) {
    if (s_valloc_count == s_valloc_cap) {
        size_t new_cap = (s_valloc_cap == 0u) ? 64u : (s_valloc_cap * 2u);
        VallocRegion *grown = (VallocRegion *)realloc(s_valloc_regs, new_cap * sizeof(VallocRegion));
        if (grown == NULL) {
            return false;
        }
        s_valloc_regs = grown;
        s_valloc_cap  = new_cap;
    }
    if (pos < s_valloc_count) {
        memmove(&s_valloc_regs[pos + 1u], &s_valloc_regs[pos],
                (s_valloc_count - pos) * sizeof(VallocRegion));
    }
    s_valloc_regs[pos].base = base;
    s_valloc_regs[pos].size = size;
    s_valloc_count++;
    return true;
}

uint32_t vm_valloc(uint32_t hint_va, uint32_t size) {
    if (__builtin_expect(__atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL, 0)) {
        vm_arena_init();
    }

    uint64_t aligned_size64;
    if (size == 0u) {
        aligned_size64 = (uint64_t)VM_VALLOC_GRAN;
    } else {
        aligned_size64 = ((uint64_t)size + (VM_VALLOC_GRAN - 1u)) &
                         ~(uint64_t)(VM_VALLOC_GRAN - 1u);
    }
    if (aligned_size64 > (uint64_t)(VM_VALLOC_LIMIT - VM_VALLOC_START)) {
        return 0u;
    }
    uint32_t aligned_size = (uint32_t)aligned_size64;

    pthread_mutex_lock(&s_valloc_mu);

    uint32_t chosen_base = 0u;
    size_t   ins_pos     = 0u;
    bool     found       = false;

    if (hint_va != 0u) {
        uint32_t aligned_hint = hint_va & ~(VM_VALLOC_GRAN - 1u);
        if (valloc_range_free(aligned_hint, aligned_size, &ins_pos)) {
            chosen_base = aligned_hint;
            found = true;
        }
    }

    if (!found) {
        found = valloc_search_from(s_valloc_cursor, aligned_size, &chosen_base, &ins_pos);
        if (!found && s_valloc_cursor > VM_VALLOC_START) {
            found = valloc_search_from(VM_VALLOC_START, aligned_size, &chosen_base, &ins_pos);
        }
        if (found) {
            uint64_t next_cur = (uint64_t)chosen_base + (uint64_t)aligned_size;
            s_valloc_cursor = (next_cur >= (uint64_t)VM_VALLOC_LIMIT)
                              ? VM_VALLOC_START
                              : (uint32_t)next_cur;
        }
    }

    if (!found || !valloc_insert_at(ins_pos, chosen_base, aligned_size)) {
        pthread_mutex_unlock(&s_valloc_mu);
        return 0u;
    }

    pthread_mutex_unlock(&s_valloc_mu);
    return chosen_base;
}

bool vm_vfree(uint32_t va) {
    if (va == 0u || __atomic_load_n(&g_vm_mem, __ATOMIC_ACQUIRE) == NULL) {
        return false;
    }
    uint32_t aligned = va & ~(VM_VALLOC_GRAN - 1u);

    pthread_mutex_lock(&s_valloc_mu);
    size_t pos = valloc_lower_bound(aligned);
    if (pos >= s_valloc_count || s_valloc_regs[pos].base != aligned) {
        pthread_mutex_unlock(&s_valloc_mu);
        return false;
    }

    VallocRegion reg = s_valloc_regs[pos];
    if (madvise(g_vm_mem + reg.base, (size_t)reg.size, MADV_DONTNEED) != 0) {
        memset(g_vm_mem + reg.base, 0, (size_t)reg.size);
    }

    if (pos + 1u < s_valloc_count) {
        memmove(&s_valloc_regs[pos], &s_valloc_regs[pos + 1u],
                (s_valloc_count - pos - 1u) * sizeof(VallocRegion));
    }
    s_valloc_count--;

    pthread_mutex_unlock(&s_valloc_mu);
    return true;
}
