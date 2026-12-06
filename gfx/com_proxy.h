/*
 * Clean-room 32-to-64-bit COM proxy handle table for lb3-clean.
 *
 * Maps 32-bit guest COM object VAs ([vtable_va, slot_id]) to 64-bit host
 * IUnknown* pointers with lock-free O(1) unwrap on the hot path and strict
 * COM object identity (same host pointer -> same guest VA while alive).
 */
#pragma once

#include "recomp_abi.h"
#include "win32_api.h"
#include <d3d9.h>
#include <atomic>
#include <stdint.h>

enum D3D9IfaceId : uint16_t {
    D3D9_IFACE_IDirect3D9 = 0,
    D3D9_IFACE_IDirect3DDevice9,
    D3D9_IFACE_IDirect3DSwapChain9,
    D3D9_IFACE_IDirect3DSurface9,
    D3D9_IFACE_IDirect3DTexture9,
    D3D9_IFACE_IDirect3DCubeTexture9,
    D3D9_IFACE_IDirect3DVolumeTexture9,
    D3D9_IFACE_IDirect3DVolume9,
    D3D9_IFACE_IDirect3DVertexBuffer9,
    D3D9_IFACE_IDirect3DIndexBuffer9,
    D3D9_IFACE_IDirect3DVertexDeclaration9,
    D3D9_IFACE_IDirect3DVertexShader9,
    D3D9_IFACE_IDirect3DPixelShader9,
    D3D9_IFACE_IDirect3DStateBlock9,
    D3D9_IFACE_IDirect3DQuery9,
    D3D9_IFACE_COUNT
};

static constexpr uint32_t COM_PROXY_MAX_SLOTS = 65536u;

struct ComProxySlot {
    std::atomic<void *> host;
    void    *buf_shadow; /* Lock-free O(1) VB/IB shadow buffer state (owned by d3d9_host) */
    uint32_t guest_va;
    uint16_t iface;
    uint16_t _pad;
};

extern ComProxySlot g_com_slots[COM_PROXY_MAX_SLOTS];

void     com_proxy_init(void);
void     com_proxy_register_vtable(D3D9IfaceId iface, uint32_t vtable_va);
uint32_t com_proxy_get_vtable(D3D9IfaceId iface);

/* Wrap a 64-bit host COM pointer into a 32-bit guest proxy VA, preserving identity. */
uint32_t com_wrap(void *host_ptr, D3D9IfaceId iface);

/* Wrap an IDirect3DResource9 / IDirect3DBaseTexture9 using its dynamic GetType(). */
uint32_t com_wrap_resource(IDirect3DResource9 *res);

/* Lock-free O(1) slot lookup from 32-bit guest proxy VA. */
static inline ComProxySlot *com_unwrap_slot(uint32_t guest_va) {
    if (!guest_va)
        return nullptr;
    uint32_t slot = vm_r32(guest_va + 4u);
    if (slot == 0u || slot >= COM_PROXY_MAX_SLOTS)
        return nullptr;
    ComProxySlot *s = &g_com_slots[slot];
    if (s->guest_va != guest_va)
        return nullptr;
    return s;
}

/* Lock-free O(1) unwrap from 32-bit guest proxy VA to 64-bit host pointer. */
static inline void *com_unwrap(uint32_t guest_va) {
    ComProxySlot *s = com_unwrap_slot(guest_va);
    if (!s)
        return nullptr;
    return s->host.load(std::memory_order_acquire);
}

template <typename T>
static inline T *com_unwrap_as(uint32_t guest_va) {
    return static_cast<T *>(com_unwrap(guest_va));
}

/* Query the concrete interface ID associated with a live guest proxy VA. */
D3D9IfaceId com_get_iface(uint32_t guest_va);

/* Release a guest proxy slot after the host object's refcount drops to 0. */
void com_release_proxy(uint32_t guest_va);

/* Map a COM IID GUID to a concrete D3D9IfaceId (returns false if abstract/unknown). */
bool com_iid_to_iface(const GUID &iid, D3D9IfaceId *out_iface);
