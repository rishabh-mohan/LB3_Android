/*
 * Clean-room D3D9 COM bridge & virtual controller overlay contract for lb3-clean.
 */
#pragma once

#include "recomp_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize and register Direct3DCreate9 + D3D9 COM proxy tables */
void gfx_d3d9_init(void);

/* Virtual touch controller overlay (drawn over D3D9 backbuffer before Present) */
void vpad_init_config(void);
void vpad_handle_sdl_event(const void *sdl_event);
void vpad_set_gamepad_active(int active);
void vpad_set_live_fps(float fps);
void vpad_record_frame(float dt_ms, uint32_t draws);
void vpad_check_chord(uint16_t buttons);
int  vpad_available(void);

/* Vulkan driver loader (stock / MIT Mesa Turnip) */
void       *vkloader_open_vulkan(void);
const char *vkloader_status(void);

/* Shader compile HUD notification */
void shader_hud_notify(int pending_count);

#ifdef __cplusplus
}
#endif
