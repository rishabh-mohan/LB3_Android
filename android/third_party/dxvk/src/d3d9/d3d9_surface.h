#pragma once

#include "d3d9_subresource.h"

#include "d3d9_common_texture.h"

#include "../util/util_gdi.h"

#include <algorithm>

namespace dxvk {

  using D3D9GDIDesc = D3DKMT_DESTROYDCFROMMEMORY;

  using D3D9SurfaceBase = D3D9Subresource<IDirect3DSurface9>;
  class D3D9Surface final : public D3D9SurfaceBase {

  public:

    D3D9Surface(
            D3D9DeviceEx*             pDevice,
      const D3D9_COMMON_TEXTURE_DESC* pDesc,
            IUnknown*                 pContainer);

    D3D9Surface(
            D3D9DeviceEx*             pDevice,
            D3D9CommonTexture*        pTexture,
            UINT                      Face,
            UINT                      MipLevel,
            IDirect3DBaseTexture9*    pBaseTexture);

    void AddRefPrivate();

    void ReleasePrivate();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject);

    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() final;

    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *pDesc) final;

    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT* pLockedRect, CONST RECT* pRect, DWORD Flags) final;

    HRESULT STDMETHODCALLTYPE UnlockRect() final;

    HRESULT STDMETHODCALLTYPE GetDC(HDC *phDC) final;

    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC hDC) final;

    inline VkExtent2D GetSurfaceExtent() const {
      const auto* desc = m_texture->Desc();

      return VkExtent2D { 
        std::max(1u, desc->Width  >> GetMipLevel()),
        std::max(1u, desc->Height >> GetMipLevel())
      };
    }

    void ClearContainer();

    bool UsedWithDepth() const { return m_usedWithDepth; }
    void SetUsedWithDepth(bool used) { m_usedWithDepth = used; }

    bool IsDepthSplit(uint8_t dsKey, uint32_t frameId) const {
      uint32_t f = m_depthSplitFrame[dsKey & 3u];
      return f != 0u && uint32_t(frameId - f) < 30u;
    }
    void MarkDepthSplit(uint8_t dsKey, uint32_t frameId) {
      m_depthSplitFrame[dsKey & 3u] = frameId ? frameId : 1u;
    }

    bool IsStencilSplit(uint8_t dsKey, uint32_t frameId) const {
      uint32_t f = m_stencilSplitFrame[dsKey & 3u];
      return f != 0u && uint32_t(frameId - f) < 30u;
    }
    void MarkStencilSplit(uint8_t dsKey, uint32_t frameId) {
      m_stencilSplitFrame[dsKey & 3u] = frameId ? frameId : 1u;
    }

  private:

    D3D9GDIDesc m_dcDesc;
    bool        m_usedWithDepth        = false;
    uint32_t    m_depthSplitFrame[4]   = { 0u, 0u, 0u, 0u };
    uint32_t    m_stencilSplitFrame[4] = { 0u, 0u, 0u, 0u };

  };
}