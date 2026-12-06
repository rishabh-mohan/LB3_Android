#include "../wsi_mode.h"

#include "wsi_helpers_sdl2.h"

#include <wsi/native_wsi.h>

#include "../../util/util_string.h"
#include "../../util/log/log.h"
#include <cstdlib>

namespace dxvk::wsi {

  static inline uint32_t roundToNextPow2(uint32_t num) {
    if (num-- == 0)
      return 0;

    num |= num >> 1; num |= num >> 2;
    num |= num >> 4; num |= num >> 8;
    num |= num >> 16;

    return ++num;
  }


  static inline void convertMode(const SDL_DisplayMode& mode, WsiMode* pMode) {
#ifdef __ANDROID__
    // Lock desktop/current display reporting to landscape 16:9 720p on Android so
    // transient portrait orientation events or ultrawide 20:9 displays never
    // overwrite pcconfig.txt with portrait or 2400x1080 modes.
    pMode->width          = 1280u;
    pMode->height         = 720u;
    uint32_t hz           = mode.refresh_rate > 0 ? uint32_t(mode.refresh_rate) : 60u;
    pMode->refreshRate    = WsiRational{ hz * 1000, 1000 };
    // Android SDL2 commonly reports RGB565 (16 bpp) from display metadata even
    // though Vulkan swapchains present 32-bit X8R8G8B8/A8R8G8B8 surfaces.
    pMode->bitsPerPixel   = 32u;
#else
    pMode->width          = uint32_t(mode.w);
    pMode->height         = uint32_t(mode.h);
    uint32_t hz           = mode.refresh_rate > 0 ? uint32_t(mode.refresh_rate) : 60u;
    pMode->refreshRate    = WsiRational{ hz * 1000, 1000 };
    // BPP should always be a power of two
    // to match Windows behaviour of including padding.
    pMode->bitsPerPixel   = roundToNextPow2(SDL_BITSPERPIXEL(mode.format));
#endif
    pMode->interlaced     = false;
  }


  bool getDisplayMode(
          HMONITOR         hMonitor,
          uint32_t         ModeNumber,
          WsiMode*         pMode) {
    const int32_t displayId    = fromHmonitor(hMonitor);

    if (!isDisplayValid(displayId))
      return false;

#ifdef __ANDROID__
    SDL_DisplayMode desk = { };
    if (SDL_GetDesktopDisplayMode(displayId, &desk) != 0)
      return false;
    uint32_t hz = desk.refresh_rate > 0 ? uint32_t(desk.refresh_rate) : 60u;
    const char* ecoEnv = std::getenv("LB3_ECO_ACTIVE");
    const bool ecoMode = (ecoEnv && ecoEnv[0] == '1');

    // Expose only aspect-safe 4:3 and 16:9 landscape modes on Android; DXVK
    // pillarboxes 16:9 cleanly inside wider phone panels (e.g. 20:9).
    struct ModeWH { uint32_t w, h; };
    const ModeWH candidates[] = {
      { 800u,  600u },
      { 960u,  540u },
      { 1280u, 720u },
      { 1920u, 1080u },
    };
    const uint32_t count = ecoMode ? 3u : 4u;
    if (ModeNumber >= count)
      return false;

    pMode->width        = candidates[ModeNumber].w;
    pMode->height       = candidates[ModeNumber].h;
    pMode->refreshRate  = WsiRational{ hz * 1000u, 1000u };
    pMode->bitsPerPixel = 32u;
    pMode->interlaced   = false;
    return true;
#else
    SDL_DisplayMode mode = { };
    if (SDL_GetDisplayMode(displayId, ModeNumber, &mode) != 0)
      return false;

    convertMode(mode, pMode);

    return true;
#endif
  }


  bool getCurrentDisplayMode(
          HMONITOR         hMonitor,
          WsiMode*         pMode) {
    const int32_t displayId    = fromHmonitor(hMonitor);

    if (!isDisplayValid(displayId))
      return false;

    SDL_DisplayMode mode = { };
    if (SDL_GetCurrentDisplayMode(displayId, &mode) != 0) {
      Logger::err(str::format("SDL_GetCurrentDisplayMode: ", SDL_GetError()));
      return false;
    }

    convertMode(mode, pMode);

    return true;
  }


  bool getDesktopDisplayMode(
          HMONITOR         hMonitor,
          WsiMode*         pMode) {
    const int32_t displayId    = fromHmonitor(hMonitor);

    if (!isDisplayValid(displayId))
      return false;

    SDL_DisplayMode mode = { };
    if (SDL_GetDesktopDisplayMode(displayId, &mode) != 0) {
      Logger::err(str::format("SDL_GetCurrentDisplayMode: ", SDL_GetError()));
      return false;
    }

    convertMode(mode, pMode);

    return true;
  }
  
}
