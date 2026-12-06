/*
 * Clean-room Win32 / DirectX / Platform interface contract for lb3-clean.
 */
#pragma once

#include "recomp_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Win32 import registry ---- */
typedef struct Win32Export {
    const char *dll;
    const char *symbol;
    HostThunkFn fn;
} Win32Export;

void     win32_registry_init(void);
void     win32_register_exports(const Win32Export *list);
void     win32_register_data_export(const char *dll, const char *symbol, uint32_t guest_va);
uint32_t win32_resolve_import(const char *dll, const char *symbol);
uint32_t win32_resolve_import_opt(const char *dll, const char *symbol);

/* Subsystem registration entrypoints */
void win32_init_kernel_fs(void);
void win32_init_kernel_thread(void);
void win32_init_kernel_sys(void);
void win32_init_crt(void);
void win32_init_user(void);
void win32_init_input(void);
void win32_init_xaudio(void);
void win32_init_stubs(void);
void win32_init_setjmp(void);

/* ---- Loose-file mod VFS ---- */
void        modvfs_init(void);
const char *modvfs_resolve(const char *game_rel_path, char *out_buf, size_t out_cap);

/* ---- SDL2 platform host ---- */
void  host_sdl_init(void);
void *host_sdl_window(void);
void  host_sdl_pump_events(void);
void  host_sdl_set_screen_metrics(int w, int h);
void  host_sdl_key_event(uint32_t vk, uint32_t sc, int down);

/* ---- Input & virtual gamepad bridge ---- */
void input_set_virtual_pad(uint16_t buttons, int16_t lx, int16_t ly,
                           int16_t rx, int16_t ry, uint8_t lt, uint8_t rt);
void input_set_gamepad_active(int active);
void input_check_touch_chord(uint16_t buttons);
void input_handle_sdl_event(const void *sdl_event);

/* ---- XAudio2 lifecycle ---- */
void     xaudio_set_paused(int paused);
uint32_t xaudio_create_instance(void);

/* ---- COM helper for 32-bit guest vtables ---- */
uint32_t com_alloc_vtable(int method_count, HostThunkFn *methods, const char *prefix);
uint32_t com_alloc_object(uint32_t vtable_va, uint32_t extra_bytes);

/* ---- Resource/window HWND helper ---- */
uint32_t win32_main_hwnd(void);

#ifdef __cplusplus
}
#endif
