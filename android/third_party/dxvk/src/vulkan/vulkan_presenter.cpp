#include "vulkan_presenter.h"

#include "../dxvk/dxvk_format.h"
#include "../wsi/wsi_presenter.h"

#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
#include <atomic>
#include <cstdlib>
#include <time.h>

namespace {
  std::atomic<uint64_t> g_lb3_actual_ns  { 0 };
  std::atomic<uint64_t> g_lb3_refresh_ns { 0 };
  std::atomic<uint64_t> g_lb3_period_ns  { 0 };
  std::atomic<int32_t>  g_lb3_target_fps_override { -1 };
}

extern "C" __attribute__((visibility("default")))
void dxvk_set_target_fps(int fps) {
  if (fps < 0) fps = 0;
  if (fps > 240) fps = 240;
  g_lb3_target_fps_override.store(fps, std::memory_order_relaxed);
}

extern "C" __attribute__((visibility("default")))
int dxvk_get_display_timing(uint64_t* out_actual_ns,
                            uint64_t* out_refresh_ns,
                            uint64_t* out_period_ns) {
  uint64_t period  = g_lb3_period_ns.load(std::memory_order_relaxed);
  uint64_t refresh = g_lb3_refresh_ns.load(std::memory_order_relaxed);
  uint64_t actual  = g_lb3_actual_ns.load(std::memory_order_relaxed);
  if (refresh == 0)
    return 0;
  if (out_actual_ns)  *out_actual_ns  = actual;
  if (out_refresh_ns) *out_refresh_ns = refresh;
  if (out_period_ns)  *out_period_ns  = period;
  return (period > 0 && actual > 0) ? 1 : 2;
}
#endif

namespace dxvk::vk {

  Presenter::Presenter(
          HWND            window,
    const Rc<InstanceFn>& vki,
    const Rc<DeviceFn>&   vkd,
          PresenterDevice device,
    const PresenterDesc&  desc)
  : m_vki(vki), m_vkd(vkd), m_device(device), m_window(window) {
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    {
      const char* envFps = std::getenv("LB3_TARGET_FPS");
      if (envFps && envFps[0]) {
        int fps = std::atoi(envFps);
        if (fps > 0 && fps <= 240)
          m_targetFps = uint32_t(fps);
      }
    }
#endif
#ifndef DXVK_NATIVE
    // As of Wine 5.9, winevulkan provides this extension, but does
    // not filter the pNext chain for VkSwapchainCreateInfoKHR properly
    // before passing it to the Linux sude, which breaks RenderDoc.
    if (m_device.features.fullScreenExclusive && ::GetModuleHandle("winevulkan.dll")) {
      Logger::warn("winevulkan detected, disabling exclusive fullscreen support");
      m_device.features.fullScreenExclusive = false;
    }
#endif

    if (createSurface() != VK_SUCCESS)
      throw DxvkError("Failed to create surface");

    if (recreateSwapChain(desc) != VK_SUCCESS)
      throw DxvkError("Failed to create swap chain");
  }

  
  Presenter::~Presenter() {
    destroySwapchain();
    destroySurface();
  }


  PresenterInfo Presenter::info() const {
    return m_info;
  }


  PresenterImage Presenter::getImage(uint32_t index) const {
    return m_images.at(index);
  }


  VkResult Presenter::acquireNextImage(PresenterSync& sync, uint32_t& index) {
    sync = m_semaphores.at(m_frameIndex);

    // Don't acquire more than one image at a time
    if (m_acquireStatus == VK_NOT_READY) {
      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);
    }
    
    if (m_acquireStatus != VK_SUCCESS && m_acquireStatus != VK_SUBOPTIMAL_KHR)
      return m_acquireStatus;
    
    index = m_imageIndex;
    return m_acquireStatus;
  }


  VkResult Presenter::presentImage() {
    PresenterSync sync = m_semaphores.at(m_frameIndex);

    VkPresentInfoKHR info;
    info.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    info.pNext              = nullptr;
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores    = &sync.present;
    info.swapchainCount     = 1;
    info.pSwapchains        = &m_swapchain;
    info.pImageIndices      = &m_imageIndex;
    info.pResults           = nullptr;

#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    VkPresentTimeGOOGLE presentTime = { };
    VkPresentTimesInfoGOOGLE presentTimesInfo = { };
    {
      int32_t ov = g_lb3_target_fps_override.load(std::memory_order_relaxed);
      if (ov >= 0 && uint32_t(ov) != m_targetFps) {
        m_targetFps = uint32_t(ov);
        m_lastDesiredSlotNs = 0;
        updateDisplayTimingRefresh(true);
      }
    }
    if (m_targetFps > 0 && m_device.features.googleDisplayTiming
     && m_vkd->vkGetPastPresentationTimingGOOGLE != nullptr
     && m_refreshDurationNs > 0 && m_presentPeriodNs > m_refreshDurationNs) {
      if (++m_timingRefreshTicks >= 60u) {
        m_timingRefreshTicks = 0u;
        updateDisplayTimingRefresh(false);
      }

      // Drain completed presentation feedback so we stay phase-locked to real hardware VSync.
      for (int iter = 0; iter < 4; iter++) {
        VkPastPresentationTimingGOOGLE past[8];
        uint32_t count = 8;
        VkResult tr = m_vkd->vkGetPastPresentationTimingGOOGLE(
          m_vkd->device(), m_swapchain, &count, past);
        if (tr != VK_SUCCESS && tr != VK_INCOMPLETE)
          break;
        for (uint32_t i = 0; i < count; i++) {
          if (past[i].presentID != 0 && past[i].actualPresentTime > 0) {
            m_lastActualId     = past[i].presentID;
            m_lastActualTimeNs = past[i].actualPresentTime;
            g_lb3_actual_ns.store(m_lastActualTimeNs, std::memory_order_relaxed);
          }
        }
        if (tr != VK_INCOMPLETE)
          break;
      }

      if (++m_presentId == 0)
        m_presentId = 1;

      struct timespec ts = { };
      clock_gettime(CLOCK_MONOTONIC, &ts);
      uint64_t nowNs = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);

      uint64_t desiredSlot = 0;
      uint32_t idDelta = m_presentId - m_lastActualId;
      if (m_lastActualTimeNs > 0 && idDelta >= 1u && idDelta <= 6u) {
        desiredSlot = m_lastActualTimeNs + uint64_t(idDelta) * m_presentPeriodNs;
      } else if (m_lastDesiredSlotNs > 0) {
        desiredSlot = m_lastDesiredSlotNs + m_presentPeriodNs;
      } else {
        desiredSlot = nowNs + m_presentPeriodNs;
      }

      if (m_lastDesiredSlotNs > 0) {
        uint64_t minSlot = m_lastDesiredSlotNs + m_presentPeriodNs - (m_refreshDurationNs / 4ull);
        if (desiredSlot < minSlot)
          desiredSlot = minSlot;
      }

      uint64_t desiredPresentTime = 0;
      if (desiredSlot <= nowNs) {
        // Already behind schedule: present at the very next VSync and re-anchor next slot.
        desiredPresentTime = 0;
        m_lastDesiredSlotNs = nowNs + (m_refreshDurationNs / 2ull);
      } else {
        uint64_t maxLookahead = nowNs + m_presentPeriodNs * 2ull + m_refreshDurationNs;
        if (desiredSlot > maxLookahead)
          desiredSlot = nowNs + m_presentPeriodNs;
        m_lastDesiredSlotNs = desiredSlot;
        uint64_t margin = m_refreshDurationNs / 2ull;
        desiredPresentTime = (desiredSlot > margin) ? (desiredSlot - margin) : 0;
      }

      presentTime.presentID          = m_presentId;
      presentTime.desiredPresentTime = desiredPresentTime;

      presentTimesInfo.sType          = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
      presentTimesInfo.pNext          = nullptr;
      presentTimesInfo.swapchainCount = 1;
      presentTimesInfo.pTimes         = &presentTime;
      info.pNext                      = &presentTimesInfo;
    }
#endif

    VkResult status = m_vkd->vkQueuePresentKHR(m_device.queue, &info);

    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
      return status;

    // Try to acquire next image already, in order to hide
    // potential delays from the application thread.
    m_frameIndex += 1;
    m_frameIndex %= m_semaphores.size();

    sync = m_semaphores.at(m_frameIndex);

    m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
      m_swapchain, std::numeric_limits<uint64_t>::max(),
      sync.acquire, VK_NULL_HANDLE, &m_imageIndex);

    bool vsync = m_info.presentMode == VK_PRESENT_MODE_FIFO_KHR
              || m_info.presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;

    m_fpsLimiter.delay(vsync);
    return status;
  }

  
  VkResult Presenter::recreateSwapChain(const PresenterDesc& desc) {
    if (m_swapchain)
      destroySwapchain();

    // Query surface capabilities. Some properties might
    // have changed, including the size limits and supported
    // present modes, so we'll just query everything again.
    VkSurfaceCapabilitiesKHR        caps;
    std::vector<VkSurfaceFormatKHR> formats;
    std::vector<VkPresentModeKHR>   modes;

    VkResult status;
    
    if ((status = m_vki->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        m_device.adapter, m_surface, &caps)) != VK_SUCCESS) {
      if (status == VK_ERROR_SURFACE_LOST_KHR) {
        // Recreate the surface and try again.
        if (m_surface)
          destroySurface();
        if ((status = createSurface()) != VK_SUCCESS)
          return status;
        status = m_vki->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
            m_device.adapter, m_surface, &caps);
      }
      if (status != VK_SUCCESS)
        return status;
    }

    if ((status = getSupportedFormats(formats, desc)) != VK_SUCCESS)
      return status;

    if ((status = getSupportedPresentModes(modes, desc)) != VK_SUCCESS)
      return status;

    // Select actual swap chain properties and create swap chain
    m_info.format       = pickFormat(formats.size(), formats.data(), desc.numFormats, desc.formats);
    m_info.presentMode  = pickPresentMode(modes.size(), modes.data(), desc.numPresentModes, desc.presentModes);
    m_info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#ifdef __ANDROID__
    if ((caps.supportedTransforms & caps.currentTransform)
     && (caps.currentTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
      || caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR
      || caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR
      || caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)) {
      m_info.preTransform = caps.currentTransform;
    }
#endif
    m_info.imageExtent  = pickImageExtent(caps, desc.imageExtent);
#ifdef __ANDROID__
    if (desc.imageExtent.width > 0 && desc.imageExtent.height > 0
     && caps.currentExtent.width > 0 && caps.currentExtent.height > 0
     && caps.currentExtent.width != std::numeric_limits<uint32_t>::max()) {
      const bool rot90 = (m_info.preTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR
                       || m_info.preTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
      // Match logical display orientation to backbuffer orientation regardless of
      // whether Android's Vulkan driver reports caps.currentExtent pre- or post-rotation.
      uint32_t bbW = desc.imageExtent.width;
      uint32_t bbH = desc.imageExtent.height;
      const uint32_t capMax = std::max(caps.currentExtent.width, caps.currentExtent.height);
      const uint32_t capMin = std::min(caps.currentExtent.width, caps.currentExtent.height);
      const bool bbLandscape = (bbW >= bbH);
      uint32_t dispW = bbLandscape ? capMax : capMin;
      uint32_t dispH = bbLandscape ? capMin : capMax;
      // Preserve the physical display's exact aspect ratio so SurfaceFlinger
      // scales uniformly (1:1 square pixels), while keeping the swapchain as
      // compact as possible around the game's backbuffer for low GPU bandwidth.
      uint32_t swapW = bbW;
      uint32_t swapH = bbH;
      uint64_t lhs = uint64_t(bbW) * uint64_t(dispH);
      uint64_t rhs = uint64_t(dispW) * uint64_t(bbH);
      if (lhs < rhs) {
        // Display is wider than backbuffer (e.g., 20:9 phone, 16:9 game): pillarbox
        swapH = bbH;
        swapW = uint32_t((uint64_t(bbH) * uint64_t(dispW) + dispH / 2) / dispH);
      } else if (lhs > rhs) {
        // Display is taller than backbuffer (e.g., 4:3 tablet, 16:9 game): letterbox
        swapW = bbW;
        swapH = uint32_t((uint64_t(bbW) * uint64_t(dispH) + dispW / 2) / dispW);
      }
      swapW = (swapW + 1u) & ~1u;
      swapH = (swapH + 1u) & ~1u;
      if (swapW > dispW || swapH > dispH) {
        swapW = dispW;
        swapH = dispH;
      }
      VkExtent2D target = rot90 ? VkExtent2D { swapH, swapW } : VkExtent2D { swapW, swapH };
      if (target.width  >= caps.minImageExtent.width  && target.width  <= caps.maxImageExtent.width
       && target.height >= caps.minImageExtent.height && target.height <= caps.maxImageExtent.height) {
        m_info.imageExtent = target;
      }
    }
#endif
    if ((m_info.preTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR
      || m_info.preTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)
     && (m_info.imageExtent.width > m_info.imageExtent.height)
        == (desc.imageExtent.width > desc.imageExtent.height)) {
      std::swap(m_info.imageExtent.width, m_info.imageExtent.height);
    }
    m_info.imageCount   = pickImageCount(caps, m_info.presentMode, desc.imageCount);

    if (!m_info.imageExtent.width || !m_info.imageExtent.height) {
      m_info.imageCount = 0;
      m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
      return VK_SUCCESS;
    }

    VkSurfaceFullScreenExclusiveInfoEXT fullScreenInfo;
    fullScreenInfo.sType            = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
    fullScreenInfo.pNext            = nullptr;
    fullScreenInfo.fullScreenExclusive = desc.fullScreenExclusive;

    VkSwapchainCreateInfoKHR swapInfo;
    swapInfo.sType                  = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapInfo.pNext                  = nullptr;
    swapInfo.flags                  = 0;
    swapInfo.surface                = m_surface;
    swapInfo.minImageCount          = m_info.imageCount;
    swapInfo.imageFormat            = m_info.format.format;
    swapInfo.imageColorSpace        = m_info.format.colorSpace;
    swapInfo.imageExtent            = m_info.imageExtent;
    swapInfo.imageArrayLayers       = 1;
    swapInfo.imageUsage             = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swapInfo.imageSharingMode       = VK_SHARING_MODE_EXCLUSIVE;
    swapInfo.queueFamilyIndexCount  = 0;
    swapInfo.pQueueFamilyIndices    = nullptr;
    swapInfo.preTransform           = m_info.preTransform;
    swapInfo.compositeAlpha         = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swapInfo.presentMode            = m_info.presentMode;
    swapInfo.clipped                = VK_TRUE;
    swapInfo.oldSwapchain           = VK_NULL_HANDLE;

    if (m_device.features.fullScreenExclusive)
      swapInfo.pNext = &fullScreenInfo;

    Logger::info(str::format(
      "Presenter: Actual swap chain properties:"
      "\n  Format:       ", m_info.format.format,
      "\n  Present mode: ", m_info.presentMode,
      "\n  Buffer size:  ", m_info.imageExtent.width, "x", m_info.imageExtent.height,
      "\n  Image count:  ", m_info.imageCount,
      "\n  PreTransform: ", uint32_t(m_info.preTransform),
      "\n  Exclusive FS: ", desc.fullScreenExclusive));
    
    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),
        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS)
      return status;
    
    // Acquire images and create views
    std::vector<VkImage> images;

    if ((status = getSwapImages(images)) != VK_SUCCESS)
      return status;
    
    // Update actual image count
    m_info.imageCount = images.size();
    m_images.resize(m_info.imageCount);

    for (uint32_t i = 0; i < m_info.imageCount; i++) {
      m_images[i].image = images[i];

      VkImageViewCreateInfo viewInfo;
      viewInfo.sType    = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      viewInfo.pNext    = nullptr;
      viewInfo.flags    = 0;
      viewInfo.image    = images[i];
      viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
      viewInfo.format   = m_info.format.format;
      viewInfo.components = VkComponentMapping {
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
      viewInfo.subresourceRange = {
        VK_IMAGE_ASPECT_COLOR_BIT,
        0, 1, 0, 1 };
      
      if ((status = m_vkd->vkCreateImageView(m_vkd->device(),
          &viewInfo, nullptr, &m_images[i].view)) != VK_SUCCESS)
        return status;
    }

    // Create one set of semaphores per swap image
    m_semaphores.resize(m_info.imageCount);

    for (uint32_t i = 0; i < m_semaphores.size(); i++) {
      VkSemaphoreCreateInfo semInfo;
      semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      semInfo.pNext = nullptr;
      semInfo.flags = 0;

      if ((status = m_vkd->vkCreateSemaphore(m_vkd->device(),
          &semInfo, nullptr, &m_semaphores[i].acquire)) != VK_SUCCESS)
        return status;

      if ((status = m_vkd->vkCreateSemaphore(m_vkd->device(),
          &semInfo, nullptr, &m_semaphores[i].present)) != VK_SUCCESS)
        return status;
    }
    
    // Invalidate indices
    m_imageIndex = 0;
    m_frameIndex = 0;
    m_acquireStatus = VK_NOT_READY;
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    m_presentId          = 0;
    m_lastActualId       = 0;
    m_lastActualTimeNs   = 0;
    m_lastDesiredSlotNs  = 0;
    m_timingRefreshTicks = 0;
    m_refreshDurationNs  = 0;
    m_presentPeriodNs    = 0;
    updateDisplayTimingRefresh(true);
#endif
    return VK_SUCCESS;
  }


#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
  void Presenter::updateDisplayTimingRefresh(bool logResult) {
    if (!m_device.features.googleDisplayTiming
     || m_vkd->vkGetRefreshCycleDurationGOOGLE == nullptr
     || m_swapchain == VK_NULL_HANDLE)
      return;

    VkRefreshCycleDurationGOOGLE props = { };
    if (m_vkd->vkGetRefreshCycleDurationGOOGLE(
          m_vkd->device(), m_swapchain, &props) != VK_SUCCESS)
      return;

    if (props.refreshDuration >= 1000000ull && props.refreshDuration <= 100000000ull) {
      m_refreshDurationNs = props.refreshDuration;
      if (m_targetFps > 0) {
        uint64_t targetNs = 1000000000ull / uint64_t(m_targetFps);
        uint64_t mult = (targetNs + (m_refreshDurationNs / 2ull)) / m_refreshDurationNs;
        if (mult < 1ull)
          mult = 1ull;
        m_presentPeriodNs = mult * m_refreshDurationNs;
      } else {
        m_presentPeriodNs = 0;
      }
      g_lb3_refresh_ns.store(m_refreshDurationNs, std::memory_order_relaxed);
      g_lb3_period_ns.store(m_presentPeriodNs, std::memory_order_relaxed);
      if (logResult) {
        Logger::info(str::format(
          "Presenter: VK_GOOGLE_display_timing active (refresh=",
          m_refreshDurationNs, " ns, period=", m_presentPeriodNs,
          " ns, target_fps=", m_targetFps, ")"));
      }
    }
  }
#endif


  void Presenter::setFrameRateLimit(double frameRate) {
    m_fpsLimiter.setTargetFrameRate(frameRate);
  }


  void Presenter::setFrameRateLimiterRefreshRate(double refreshRate) {
    m_fpsLimiter.setDisplayRefreshRate(refreshRate);
  }


  VkResult Presenter::getSupportedFormats(std::vector<VkSurfaceFormatKHR>& formats, const PresenterDesc& desc) {
    uint32_t numFormats = 0;

    VkSurfaceFullScreenExclusiveInfoEXT fullScreenInfo;
    fullScreenInfo.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
    fullScreenInfo.pNext = nullptr;
    fullScreenInfo.fullScreenExclusive = desc.fullScreenExclusive;

    VkPhysicalDeviceSurfaceInfo2KHR surfaceInfo;
    surfaceInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
    surfaceInfo.pNext = &fullScreenInfo;
    surfaceInfo.surface = m_surface;

    VkResult status;
    
    if (m_device.features.fullScreenExclusive) {
      status = m_vki->vkGetPhysicalDeviceSurfaceFormats2KHR(
        m_device.adapter, &surfaceInfo, &numFormats, nullptr);
    } else {
      status = m_vki->vkGetPhysicalDeviceSurfaceFormatsKHR(
        m_device.adapter, m_surface, &numFormats, nullptr);
    }

    if (status != VK_SUCCESS)
      return status;
    
    formats.resize(numFormats);

    if (m_device.features.fullScreenExclusive) {
      std::vector<VkSurfaceFormat2KHR> tmpFormats(numFormats, 
        { VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR, nullptr, VkSurfaceFormatKHR() });

      status = m_vki->vkGetPhysicalDeviceSurfaceFormats2KHR(
        m_device.adapter, &surfaceInfo, &numFormats, tmpFormats.data());

      for (uint32_t i = 0; i < numFormats; i++)
        formats[i] = tmpFormats[i].surfaceFormat;
    } else {
      status = m_vki->vkGetPhysicalDeviceSurfaceFormatsKHR(
        m_device.adapter, m_surface, &numFormats, formats.data());
    }

    return status;
  }

  
  VkResult Presenter::getSupportedPresentModes(std::vector<VkPresentModeKHR>& modes, const PresenterDesc& desc) {
    uint32_t numModes = 0;

    VkSurfaceFullScreenExclusiveInfoEXT fullScreenInfo;
    fullScreenInfo.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
    fullScreenInfo.pNext = nullptr;
    fullScreenInfo.fullScreenExclusive = desc.fullScreenExclusive;

    VkPhysicalDeviceSurfaceInfo2KHR surfaceInfo;
    surfaceInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
    surfaceInfo.pNext = &fullScreenInfo;
    surfaceInfo.surface = m_surface;

    VkResult status;

    if (m_device.features.fullScreenExclusive) {
      status = m_vki->vkGetPhysicalDeviceSurfacePresentModes2EXT(
        m_device.adapter, &surfaceInfo, &numModes, nullptr);
    } else {
      status = m_vki->vkGetPhysicalDeviceSurfacePresentModesKHR(
        m_device.adapter, m_surface, &numModes, nullptr);
    }

    if (status != VK_SUCCESS)
      return status;
    
    modes.resize(numModes);

    if (m_device.features.fullScreenExclusive) {
      status = m_vki->vkGetPhysicalDeviceSurfacePresentModes2EXT(
        m_device.adapter, &surfaceInfo, &numModes, modes.data());
    } else {
      status = m_vki->vkGetPhysicalDeviceSurfacePresentModesKHR(
        m_device.adapter, m_surface, &numModes, modes.data());
    }

    return status;
  }


  VkResult Presenter::getSwapImages(std::vector<VkImage>& images) {
    uint32_t imageCount = 0;

    VkResult status = m_vkd->vkGetSwapchainImagesKHR(
      m_vkd->device(), m_swapchain, &imageCount, nullptr);
    
    if (status != VK_SUCCESS)
      return status;
    
    images.resize(imageCount);

    return m_vkd->vkGetSwapchainImagesKHR(
      m_vkd->device(), m_swapchain, &imageCount, images.data());
  }


  VkSurfaceFormatKHR Presenter::pickFormat(
          uint32_t                  numSupported,
    const VkSurfaceFormatKHR*       pSupported,
          uint32_t                  numDesired,
    const VkSurfaceFormatKHR*       pDesired) {
    if (numDesired > 0) {
      // If the implementation allows us to freely choose
      // the format, we'll just use the preferred format.
      if (numSupported == 1 && pSupported[0].format == VK_FORMAT_UNDEFINED)
        return pDesired[0];
      
      // If the preferred format is explicitly listed in
      // the array of supported surface formats, use it
      for (uint32_t i = 0; i < numDesired; i++) {
        for (uint32_t j = 0; j < numSupported; j++) {
          if (pSupported[j].format     == pDesired[i].format
           && pSupported[j].colorSpace == pDesired[i].colorSpace)
            return pSupported[j];
        }
      }

      // If that didn't work, we'll fall back to a format
      // which has similar properties to the preferred one
      DxvkFormatFlags prefFlags = imageFormatInfo(pDesired[0].format)->flags;

      for (uint32_t j = 0; j < numSupported; j++) {
        auto currFlags = imageFormatInfo(pSupported[j].format)->flags;

        if ((currFlags & DxvkFormatFlag::ColorSpaceSrgb)
         == (prefFlags & DxvkFormatFlag::ColorSpaceSrgb))
          return pSupported[j];
      }
    }
    
    // Otherwise, fall back to the first supported format
    return pSupported[0];
  }


  VkPresentModeKHR Presenter::pickPresentMode(
          uint32_t                  numSupported,
    const VkPresentModeKHR*         pSupported,
          uint32_t                  numDesired,
    const VkPresentModeKHR*         pDesired) {
    // Just pick the first desired and supported mode
    for (uint32_t i = 0; i < numDesired; i++) {
      for (uint32_t j = 0; j < numSupported; j++) {
        if (pSupported[j] == pDesired[i])
          return pSupported[j];
      }
    }
    
    // Guaranteed to be available
    return VK_PRESENT_MODE_FIFO_KHR;
  }


  VkExtent2D Presenter::pickImageExtent(
    const VkSurfaceCapabilitiesKHR& caps,
          VkExtent2D                desired) {
    if (caps.currentExtent.width != std::numeric_limits<uint32_t>::max())
      return caps.currentExtent;
    
    VkExtent2D actual;
    actual.width  = clamp(desired.width,  caps.minImageExtent.width,  caps.maxImageExtent.width);
    actual.height = clamp(desired.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    return actual;
  }


  uint32_t Presenter::pickImageCount(
    const VkSurfaceCapabilitiesKHR& caps,
          VkPresentModeKHR          presentMode,
          uint32_t                  desired) {
    uint32_t count = caps.minImageCount;
    
    if (presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR)
      count = caps.minImageCount + 1;
    
    if (count < desired)
      count = desired;
    
    if (count > caps.maxImageCount && caps.maxImageCount != 0)
      count = caps.maxImageCount;
    
    return count;
  }


  VkResult Presenter::createSurface() {
    VkResult status = wsi::createSurface(m_window, m_vki, &m_surface);
    
    if (status != VK_SUCCESS)
      return status;
    
    VkBool32 supportStatus = VK_FALSE;

    if ((status = m_vki->vkGetPhysicalDeviceSurfaceSupportKHR(m_device.adapter,
        m_device.queueFamily, m_surface, &supportStatus)) != VK_SUCCESS)
      return status;
    
    if (!supportStatus) {
      m_vki->vkDestroySurfaceKHR(m_vki->instance(), m_surface, nullptr);
      return VK_ERROR_OUT_OF_HOST_MEMORY; // just abuse this
    }

    return VK_SUCCESS;
  }


  void Presenter::destroySwapchain() {
    for (const auto& img : m_images)
      m_vkd->vkDestroyImageView(m_vkd->device(), img.view, nullptr);
    
    for (const auto& sem : m_semaphores) {
      m_vkd->vkDestroySemaphore(m_vkd->device(), sem.acquire, nullptr);
      m_vkd->vkDestroySemaphore(m_vkd->device(), sem.present, nullptr);
    }

    m_vkd->vkDestroySwapchainKHR(m_vkd->device(), m_swapchain, nullptr);

    m_images.clear();
    m_semaphores.clear();

    m_swapchain = VK_NULL_HANDLE;
  }


  void Presenter::destroySurface() {
    m_vki->vkDestroySurfaceKHR(m_vki->instance(), m_surface, nullptr);
  }

}
