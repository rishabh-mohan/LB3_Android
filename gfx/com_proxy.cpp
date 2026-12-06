/*
 * Clean-room 32-to-64-bit COM proxy handle table implementation for lb3-clean.
 */
#include "com_proxy.h"
#include <cstring>

ComProxySlot g_com_slots[COM_PROXY_MAX_SLOTS];

namespace {

static constexpr uint32_t HASH_CAP  = 131072u; /* 2x max slots, power of two */
static constexpr uint32_t HASH_MASK = HASH_CAP - 1u;
static constexpr uintptr_t KEY_EMPTY = 0u;
static constexpr uintptr_t KEY_TOMB  = 1u;

uint32_t          g_vtables[D3D9_IFACE_COUNT];
uintptr_t         g_hash_keys[HASH_CAP];
uint32_t          g_hash_vals[HASH_CAP];
uint32_t          g_hash_live = 0u;
uint32_t          g_hash_tomb = 0u;

uint32_t          g_free_stack[COM_PROXY_MAX_SLOTS];
uint32_t          g_free_top  = 0u;
uint32_t          g_next_slot = 1u; /* slot 0 is invalid/sentinel */

std::atomic_flag  g_table_lock = ATOMIC_FLAG_INIT;

struct SpinGuard {
    SpinGuard() {
        while (g_table_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#endif
        }
    }
    ~SpinGuard() {
        g_table_lock.clear(std::memory_order_release);
    }
};

static inline uint32_t hash_ptr(uintptr_t p) {
    uint64_t x = static_cast<uint64_t>(p);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return static_cast<uint32_t>(x) & HASH_MASK;
}

static void rehash_table_locked(void) {
    static uintptr_t tmp_keys[HASH_CAP];
    static uint32_t  tmp_vals[HASH_CAP];
    std::memset(tmp_keys, 0, sizeof(tmp_keys));

    uint32_t live = 0u;
    for (uint32_t i = 0u; i < HASH_CAP; i++) {
        uintptr_t k = g_hash_keys[i];
        if (k == KEY_EMPTY || k == KEY_TOMB)
            continue;
        uint32_t idx = hash_ptr(k);
        while (tmp_keys[idx] != KEY_EMPTY)
            idx = (idx + 1u) & HASH_MASK;
        tmp_keys[idx] = k;
        tmp_vals[idx] = g_hash_vals[i];
        live++;
    }
    std::memcpy(g_hash_keys, tmp_keys, sizeof(g_hash_keys));
    std::memcpy(g_hash_vals, tmp_vals, sizeof(g_hash_vals));
    g_hash_live = live;
    g_hash_tomb = 0u;
}

static uint32_t hash_find_locked(uintptr_t key) {
    uint32_t idx = hash_ptr(key);
    for (uint32_t probe = 0u; probe < HASH_CAP; probe++) {
        uintptr_t k = g_hash_keys[idx];
        if (k == key)
            return g_hash_vals[idx];
        if (k == KEY_EMPTY)
            return 0u;
        idx = (idx + 1u) & HASH_MASK;
    }
    return 0u;
}

static void hash_insert_locked(uintptr_t key, uint32_t slot) {
    if (g_hash_live + g_hash_tomb > (HASH_CAP * 3u) / 4u)
        rehash_table_locked();

    uint32_t idx = hash_ptr(key);
    uint32_t first_tomb = HASH_CAP;
    for (uint32_t probe = 0u; probe < HASH_CAP; probe++) {
        uintptr_t k = g_hash_keys[idx];
        if (k == key) {
            g_hash_vals[idx] = slot;
            return;
        }
        if (k == KEY_TOMB && first_tomb == HASH_CAP) {
            first_tomb = idx;
        } else if (k == KEY_EMPTY) {
            uint32_t target = (first_tomb != HASH_CAP) ? first_tomb : idx;
            if (first_tomb != HASH_CAP)
                g_hash_tomb--;
            g_hash_keys[target] = key;
            g_hash_vals[target] = slot;
            g_hash_live++;
            return;
        }
        idx = (idx + 1u) & HASH_MASK;
    }
    vm_panic("com_proxy: hash table full (live=%u)", g_hash_live);
}

static void hash_erase_locked(uintptr_t key) {
    uint32_t idx = hash_ptr(key);
    for (uint32_t probe = 0u; probe < HASH_CAP; probe++) {
        uintptr_t k = g_hash_keys[idx];
        if (k == key) {
            g_hash_keys[idx] = KEY_TOMB;
            g_hash_vals[idx] = 0u;
            g_hash_live--;
            g_hash_tomb++;
            return;
        }
        if (k == KEY_EMPTY)
            return;
        idx = (idx + 1u) & HASH_MASK;
    }
}

} // namespace

void com_proxy_init(void) {
    SpinGuard lock;
    for (uint32_t i = 0u; i < COM_PROXY_MAX_SLOTS; i++) {
        g_com_slots[i].host.store(nullptr, std::memory_order_relaxed);
        g_com_slots[i].buf_shadow = nullptr;
        g_com_slots[i].guest_va   = 0u;
        g_com_slots[i].iface      = 0u;
    }
    std::memset(g_hash_keys, 0, sizeof(g_hash_keys));
    std::memset(g_hash_vals, 0, sizeof(g_hash_vals));
    std::memset(g_vtables, 0, sizeof(g_vtables));
    g_hash_live = 0u;
    g_hash_tomb = 0u;
    g_free_top  = 0u;
    g_next_slot = 1u;
}

void com_proxy_register_vtable(D3D9IfaceId iface, uint32_t vtable_va) {
    if (iface < D3D9_IFACE_COUNT)
        g_vtables[iface] = vtable_va;
}

uint32_t com_proxy_get_vtable(D3D9IfaceId iface) {
    return (iface < D3D9_IFACE_COUNT) ? g_vtables[iface] : 0u;
}

uint32_t com_wrap(void *host_ptr, D3D9IfaceId iface) {
    if (!host_ptr)
        return 0u;
    if (iface >= D3D9_IFACE_COUNT)
        vm_panic("com_wrap: invalid interface id %u", (unsigned)iface);

    const uintptr_t key = reinterpret_cast<uintptr_t>(host_ptr);
    const uint32_t  vt  = g_vtables[iface];

    SpinGuard lock;

    uint32_t existing = hash_find_locked(key);
    if (existing != 0u) {
        ComProxySlot &s = g_com_slots[existing];
        if (s.iface != static_cast<uint16_t>(iface) && vt != 0u) {
            s.iface = static_cast<uint16_t>(iface);
            vm_w32(s.guest_va, vt);
        }
        return s.guest_va;
    }

    uint32_t slot = 0u;
    if (g_free_top > 0u) {
        slot = g_free_stack[--g_free_top];
    } else {
        if (g_next_slot >= COM_PROXY_MAX_SLOTS)
            vm_panic("com_wrap: exceeded %u live D3D9 COM proxies", COM_PROXY_MAX_SLOTS);
        slot = g_next_slot++;
    }

    ComProxySlot &s = g_com_slots[slot];
    if (s.guest_va == 0u) {
        /* 8-byte guest proxy: [vtable_va, slot_id] */
        uint32_t va = com_alloc_object(vt, 4u);
        vm_w32(va + 4u, slot);
        s.guest_va = va;
    } else {
        vm_w32(s.guest_va, vt);
        vm_w32(s.guest_va + 4u, slot);
    }

    s.buf_shadow = nullptr;
    s.iface = static_cast<uint16_t>(iface);
    s.host.store(host_ptr, std::memory_order_release);
    hash_insert_locked(key, slot);
    return s.guest_va;
}

uint32_t com_wrap_resource(IDirect3DResource9 *res) {
    if (!res)
        return 0u;

    /* Fast check: if already wrapped, preserve exact existing guest VA & concrete iface. */
    {
        SpinGuard lock;
        uint32_t existing = hash_find_locked(reinterpret_cast<uintptr_t>(res));
        if (existing != 0u)
            return g_com_slots[existing].guest_va;
    }

    D3D9IfaceId iface = D3D9_IFACE_IDirect3DSurface9;
    switch (res->GetType()) {
        case D3DRTYPE_SURFACE:       iface = D3D9_IFACE_IDirect3DSurface9;       break;
        case D3DRTYPE_VOLUME:        iface = D3D9_IFACE_IDirect3DVolume9;        break;
        case D3DRTYPE_TEXTURE:       iface = D3D9_IFACE_IDirect3DTexture9;       break;
        case D3DRTYPE_VOLUMETEXTURE: iface = D3D9_IFACE_IDirect3DVolumeTexture9; break;
        case D3DRTYPE_CUBETEXTURE:   iface = D3D9_IFACE_IDirect3DCubeTexture9;   break;
        case D3DRTYPE_VERTEXBUFFER:  iface = D3D9_IFACE_IDirect3DVertexBuffer9;  break;
        case D3DRTYPE_INDEXBUFFER:   iface = D3D9_IFACE_IDirect3DIndexBuffer9;   break;
        default:                     iface = D3D9_IFACE_IDirect3DTexture9;       break;
    }
    return com_wrap(res, iface);
}

D3D9IfaceId com_get_iface(uint32_t guest_va) {
    if (!guest_va)
        return D3D9_IFACE_COUNT;
    uint32_t slot = vm_r32(guest_va + 4u);
    if (slot == 0u || slot >= COM_PROXY_MAX_SLOTS)
        return D3D9_IFACE_COUNT;
    if (g_com_slots[slot].guest_va != guest_va)
        return D3D9_IFACE_COUNT;
    return static_cast<D3D9IfaceId>(g_com_slots[slot].iface);
}

void com_release_proxy(uint32_t guest_va) {
    if (!guest_va)
        return;
    uint32_t slot = vm_r32(guest_va + 4u);
    if (slot == 0u || slot >= COM_PROXY_MAX_SLOTS)
        return;

    SpinGuard lock;
    ComProxySlot &s = g_com_slots[slot];
    if (s.guest_va != guest_va)
        return;

    void *host_ptr = s.host.load(std::memory_order_relaxed);
    if (host_ptr) {
        hash_erase_locked(reinterpret_cast<uintptr_t>(host_ptr));
        s.buf_shadow = nullptr;
        s.host.store(nullptr, std::memory_order_release);
        vm_w32(guest_va, 0u);
        if (g_free_top < COM_PROXY_MAX_SLOTS)
            g_free_stack[g_free_top++] = slot;
    }
}

bool com_iid_to_iface(const GUID &iid, D3D9IfaceId *out_iface) {
    if (iid == IID_IDirect3D9)                 { *out_iface = D3D9_IFACE_IDirect3D9;                 return true; }
    if (iid == IID_IDirect3DDevice9)           { *out_iface = D3D9_IFACE_IDirect3DDevice9;           return true; }
    if (iid == IID_IDirect3DSwapChain9)        { *out_iface = D3D9_IFACE_IDirect3DSwapChain9;        return true; }
    if (iid == IID_IDirect3DSurface9)          { *out_iface = D3D9_IFACE_IDirect3DSurface9;          return true; }
    if (iid == IID_IDirect3DTexture9)          { *out_iface = D3D9_IFACE_IDirect3DTexture9;          return true; }
    if (iid == IID_IDirect3DCubeTexture9)      { *out_iface = D3D9_IFACE_IDirect3DCubeTexture9;      return true; }
    if (iid == IID_IDirect3DVolumeTexture9)    { *out_iface = D3D9_IFACE_IDirect3DVolumeTexture9;    return true; }
    if (iid == IID_IDirect3DVolume9)           { *out_iface = D3D9_IFACE_IDirect3DVolume9;           return true; }
    if (iid == IID_IDirect3DVertexBuffer9)     { *out_iface = D3D9_IFACE_IDirect3DVertexBuffer9;     return true; }
    if (iid == IID_IDirect3DIndexBuffer9)      { *out_iface = D3D9_IFACE_IDirect3DIndexBuffer9;      return true; }
    if (iid == IID_IDirect3DVertexDeclaration9){ *out_iface = D3D9_IFACE_IDirect3DVertexDeclaration9;return true; }
    if (iid == IID_IDirect3DVertexShader9)     { *out_iface = D3D9_IFACE_IDirect3DVertexShader9;     return true; }
    if (iid == IID_IDirect3DPixelShader9)      { *out_iface = D3D9_IFACE_IDirect3DPixelShader9;      return true; }
    if (iid == IID_IDirect3DStateBlock9)       { *out_iface = D3D9_IFACE_IDirect3DStateBlock9;       return true; }
    if (iid == IID_IDirect3DQuery9)            { *out_iface = D3D9_IFACE_IDirect3DQuery9;            return true; }
    return false;
}
