/*
 * Internal shared definitions for the clean-room Win32 compatibility layer.
 * Original implementation for lb3-clean.
 */
#pragma once

#include "recomp_abi.h"
#include "win32_api.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Common Win32 constants ---- */
#define W32_INVALID_HANDLE_VALUE  0xFFFFFFFFu
#define W32_INFINITE              0xFFFFFFFFu

#define W32_STD_INPUT_HANDLE      0xFFFFFFF6u  /* (DWORD)-10 */
#define W32_STD_OUTPUT_HANDLE     0xFFFFFFF5u  /* (DWORD)-11 */
#define W32_STD_ERROR_HANDLE      0xFFFFFFF4u  /* (DWORD)-12 */

#define W32_WAIT_OBJECT_0         0x00000000u
#define W32_WAIT_ABANDONED        0x00000080u
#define W32_WAIT_IO_COMPLETION    0x000000C0u
#define W32_WAIT_TIMEOUT          0x00000102u
#define W32_WAIT_FAILED           0xFFFFFFFFu

/* Common Win32 error codes */
#define W32_ERROR_SUCCESS                 0u
#define W32_ERROR_INVALID_FUNCTION        1u
#define W32_ERROR_FILE_NOT_FOUND          2u
#define W32_ERROR_PATH_NOT_FOUND          3u
#define W32_ERROR_TOO_MANY_OPEN_FILES     4u
#define W32_ERROR_ACCESS_DENIED           5u
#define W32_ERROR_INVALID_HANDLE          6u
#define W32_ERROR_NOT_ENOUGH_MEMORY       8u
#define W32_ERROR_OUTOFMEMORY             14u
#define W32_ERROR_NO_MORE_FILES           18u
#define W32_ERROR_NOT_READY               21u
#define W32_ERROR_SHARING_VIOLATION       32u
#define W32_ERROR_HANDLE_EOF              38u
#define W32_ERROR_NOT_SUPPORTED           50u
#define W32_ERROR_FILE_EXISTS             80u
#define W32_ERROR_INVALID_PARAMETER       87u
#define W32_ERROR_BROKEN_PIPE             109u
#define W32_ERROR_OPEN_FAILED             110u
#define W32_ERROR_BUFFER_OVERFLOW         111u
#define W32_ERROR_DISK_FULL               112u
#define W32_ERROR_CALL_NOT_IMPLEMENTED    120u
#define W32_ERROR_INSUFFICIENT_BUFFER     122u
#define W32_ERROR_MOD_NOT_FOUND           126u
#define W32_ERROR_PROC_NOT_FOUND          127u
#define W32_ERROR_NEGATIVE_SEEK           131u
#define W32_ERROR_DIR_NOT_EMPTY           145u
#define W32_ERROR_ALREADY_EXISTS          183u
#define W32_ERROR_ENVVAR_NOT_FOUND        203u
#define W32_ERROR_NO_DATA                 232u
#define W32_ERROR_MORE_DATA               234u
#define W32_ERROR_NO_MORE_ITEMS           259u
#define W32_ERROR_NOT_OWNER               288u
#define W32_ERROR_TOO_MANY_POSTS          298u
#define W32_ERROR_NOT_FOUND               1168u
#define W32_ERROR_OLD_WIN_VERSION         1150u

/* Common COM HRESULT values */
#define W32_S_OK                          0x00000000u
#define W32_S_FALSE                       0x00000001u
#define W32_E_NOTIMPL                     0x80004001u
#define W32_E_NOINTERFACE                 0x80004002u
#define W32_E_POINTER                     0x80004003u
#define W32_E_ABORT                       0x80004004u
#define W32_E_FAIL                        0x80004005u
#define W32_E_ACCESSDENIED                0x80070005u
#define W32_E_HANDLE                      0x80070006u
#define W32_E_OUTOFMEMORY                 0x8007000Eu
#define W32_E_INVALIDARG                  0x80070057u
#define W32_REGDB_E_CLASSNOTREG           0x80040154u
#define W32_CLASS_E_NOAGGREGATION         0x80040110u
#define W32_CLASS_E_CLASSNOTAVAILABLE     0x80040111u

/* Code page identifiers */
#define W32_CP_ACP                        0u
#define W32_CP_OEMCP                      1u
#define W32_CP_MACCP                      2u
#define W32_CP_THREAD_ACP                 3u
#define W32_CP_SYMBOL                     42u
#define W32_CP_UTF7                       65000u
#define W32_CP_UTF8                       65001u

/* Windows FILETIME epoch delta: seconds between 1601-01-01 and 1970-01-01 */
#define W32_FILETIME_EPOCH_SEC            11644473600ULL
#define W32_FILETIME_TICKS_PER_SEC        10000000ULL

static inline uint64_t w32_unix_ns_to_filetime(int64_t sec, int64_t nsec) {
    uint64_t s = (uint64_t)(sec + (int64_t)W32_FILETIME_EPOCH_SEC);
    return s * W32_FILETIME_TICKS_PER_SEC + (uint64_t)(nsec / 100);
}

static inline uint64_t w32_unix_sec_to_filetime(int64_t sec) {
    return w32_unix_ns_to_filetime(sec, 0);
}

static inline int64_t w32_filetime_to_unix_sec(uint64_t ft) {
    return (int64_t)(ft / W32_FILETIME_TICKS_PER_SEC) - (int64_t)W32_FILETIME_EPOCH_SEC;
}

/* ---- UTF-16 / UTF-8 conversion helpers (win32/registry.c) ---- */
size_t   w32_wstrlen(const uint16_t *ws);
size_t   w32_utf16_to_utf8(const uint16_t *src, int src_len, char *dst, size_t dst_cap);
size_t   w32_utf8_to_utf16(const char *src, int src_len, uint16_t *dst, size_t dst_cap);
size_t   w32_read_wstr(uint32_t va, char *out_utf8, size_t out_cap);
uint32_t w32_write_wstr(uint32_t va, uint32_t cap_wchars, const char *utf8);

/* ---- Dynamic fallback stub generator (win32/registry.c) ---- */
uint32_t w32_make_fallback_stub(const char *dll, const char *symbol);

/* ---- Unified Win32 Handle Table (win32/kernel_fs.c) ---- */
typedef enum W32HandleType {
    W32_HT_NONE = 0,
    W32_HT_FILE,
    W32_HT_FIND,
    W32_HT_MAPPING,
    W32_HT_PIPE,
    W32_HT_EVENT,
    W32_HT_MUTEX,
    W32_HT_SEMAPHORE,
    W32_HT_THREAD,
    W32_HT_PROCESS,
    W32_HT_KEY,
    W32_HT_INET,
    W32_HT_STDIO
} W32HandleType;

typedef void (*W32HandleCloseFn)(void *obj);

uint32_t      w32_handle_alloc(W32HandleType type, void *obj, W32HandleCloseFn on_close);
void         *w32_handle_get(uint32_t h, W32HandleType expected_type);
W32HandleType w32_handle_type(uint32_t h, void **out_obj);
bool          w32_handle_close(uint32_t h);

/* ---- Path translation & filesystem helpers (win32/kernel_fs.c) ---- */
bool     w32_map_path(const char *win_path, char *out_host, size_t out_cap, bool for_write);
bool     w32_mkdir_p(const char *dir);
uint32_t w32_errno_to_win32(int err);

/* ---- User32 / SDL2 internal event & state bridge (win32/user_win.c) ---- */
void w32_user_post_message(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam);
void w32_user_set_screen_size(int w, int h);
void w32_user_get_screen_size(int *out_w, int *out_h);
void w32_user_set_quit(int exit_code);
void w32_user_set_focused(int focused);
void w32_user_set_mouse_pos(int x, int y, uint32_t buttons);
void w32_user_get_mouse_pos(int *out_x, int *out_y, uint32_t *out_buttons);
void w32_user_set_key_state(uint8_t vk, int down);
int  w32_user_get_key_state(uint8_t vk);

/* ---- Kernel thread wait helper (win32/kernel_thread.c) ---- */
uint32_t w32_wait_single_handle(uint32_t h, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
