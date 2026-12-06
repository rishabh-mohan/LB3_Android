/*
 * Clean-room SDL2 host window & event bridge for lb3-clean.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"
#include "gfx_api.h"

#include <SDL.h>
#include <SDL_vulkan.h>
#include <SDL_syswm.h>

#ifdef __ANDROID__
#include <dlfcn.h>
#endif

/* ---- Win32 window message constants ---- */
#define W32_WM_SIZE          0x0005u
#define W32_WM_CLOSE         0x0010u
#define W32_WM_QUIT          0x0012u
#define W32_WM_ACTIVATEAPP   0x001Cu
#define W32_WM_KEYDOWN       0x0100u
#define W32_WM_KEYUP         0x0101u
#define W32_WM_MOUSEMOVE     0x0200u
#define W32_WM_LBUTTONDOWN   0x0201u
#define W32_WM_LBUTTONUP     0x0202u
#define W32_WM_RBUTTONDOWN   0x0204u
#define W32_WM_RBUTTONUP     0x0205u
#define W32_WM_MBUTTONDOWN   0x0207u
#define W32_WM_MBUTTONUP     0x0208u
#define W32_WM_MOUSEWHEEL    0x020Au

#define W32_MK_LBUTTON       0x0001u
#define W32_MK_RBUTTON       0x0002u
#define W32_MK_MBUTTON       0x0010u
#define W32_MK_XBUTTON1      0x0020u
#define W32_MK_XBUTTON2      0x0040u

static SDL_Window *g_sdl_window = NULL;
static int         g_sdl_initialized = 0;

/* ---- SDL scancode -> Win32 VK + PC AT Set 1 scan code ---- */
static int translate_sdl_key(SDL_Scancode sc, SDL_Keycode sym,
                             uint32_t *out_vk, uint32_t *out_sc) {
    uint32_t vk = 0u;
    uint32_t at = 0u;

    switch (sc) {
        case SDL_SCANCODE_A:            vk = 'A';   at = 0x1Eu; break;
        case SDL_SCANCODE_B:            vk = 'B';   at = 0x30u; break;
        case SDL_SCANCODE_C:            vk = 'C';   at = 0x2Eu; break;
        case SDL_SCANCODE_D:            vk = 'D';   at = 0x20u; break;
        case SDL_SCANCODE_E:            vk = 'E';   at = 0x12u; break;
        case SDL_SCANCODE_F:            vk = 'F';   at = 0x21u; break;
        case SDL_SCANCODE_G:            vk = 'G';   at = 0x22u; break;
        case SDL_SCANCODE_H:            vk = 'H';   at = 0x23u; break;
        case SDL_SCANCODE_I:            vk = 'I';   at = 0x17u; break;
        case SDL_SCANCODE_J:            vk = 'J';   at = 0x24u; break;
        case SDL_SCANCODE_K:            vk = 'K';   at = 0x25u; break;
        case SDL_SCANCODE_L:            vk = 'L';   at = 0x26u; break;
        case SDL_SCANCODE_M:            vk = 'M';   at = 0x32u; break;
        case SDL_SCANCODE_N:            vk = 'N';   at = 0x31u; break;
        case SDL_SCANCODE_O:            vk = 'O';   at = 0x18u; break;
        case SDL_SCANCODE_P:            vk = 'P';   at = 0x19u; break;
        case SDL_SCANCODE_Q:            vk = 'Q';   at = 0x10u; break;
        case SDL_SCANCODE_R:            vk = 'R';   at = 0x13u; break;
        case SDL_SCANCODE_S:            vk = 'S';   at = 0x1Fu; break;
        case SDL_SCANCODE_T:            vk = 'T';   at = 0x14u; break;
        case SDL_SCANCODE_U:            vk = 'U';   at = 0x16u; break;
        case SDL_SCANCODE_V:            vk = 'V';   at = 0x2Fu; break;
        case SDL_SCANCODE_W:            vk = 'W';   at = 0x11u; break;
        case SDL_SCANCODE_X:            vk = 'X';   at = 0x2Du; break;
        case SDL_SCANCODE_Y:            vk = 'Y';   at = 0x15u; break;
        case SDL_SCANCODE_Z:            vk = 'Z';   at = 0x2Cu; break;

        case SDL_SCANCODE_1:            vk = '1';   at = 0x02u; break;
        case SDL_SCANCODE_2:            vk = '2';   at = 0x03u; break;
        case SDL_SCANCODE_3:            vk = '3';   at = 0x04u; break;
        case SDL_SCANCODE_4:            vk = '4';   at = 0x05u; break;
        case SDL_SCANCODE_5:            vk = '5';   at = 0x06u; break;
        case SDL_SCANCODE_6:            vk = '6';   at = 0x07u; break;
        case SDL_SCANCODE_7:            vk = '7';   at = 0x08u; break;
        case SDL_SCANCODE_8:            vk = '8';   at = 0x09u; break;
        case SDL_SCANCODE_9:            vk = '9';   at = 0x0Au; break;
        case SDL_SCANCODE_0:            vk = '0';   at = 0x0Bu; break;

        case SDL_SCANCODE_RETURN:       vk = 0x0Du; at = 0x1Cu; break;
        case SDL_SCANCODE_ESCAPE:
        case SDL_SCANCODE_AC_BACK:      vk = 0x1Bu; at = 0x01u; break;
        case SDL_SCANCODE_BACKSPACE:    vk = 0x08u; at = 0x0Eu; break;
        case SDL_SCANCODE_TAB:          vk = 0x09u; at = 0x0Fu; break;
        case SDL_SCANCODE_SPACE:        vk = 0x20u; at = 0x39u; break;

        case SDL_SCANCODE_MINUS:        vk = 0xBDu; at = 0x0Cu; break;
        case SDL_SCANCODE_EQUALS:       vk = 0xBBu; at = 0x0Du; break;
        case SDL_SCANCODE_LEFTBRACKET:  vk = 0xDBu; at = 0x1Au; break;
        case SDL_SCANCODE_RIGHTBRACKET: vk = 0xDDu; at = 0x1Bu; break;
        case SDL_SCANCODE_BACKSLASH:
        case SDL_SCANCODE_NONUSHASH:    vk = 0xDCu; at = 0x2Bu; break;
        case SDL_SCANCODE_SEMICOLON:    vk = 0xBAu; at = 0x27u; break;
        case SDL_SCANCODE_APOSTROPHE:   vk = 0xDEu; at = 0x28u; break;
        case SDL_SCANCODE_GRAVE:        vk = 0xC0u; at = 0x29u; break;
        case SDL_SCANCODE_COMMA:        vk = 0xBCu; at = 0x33u; break;
        case SDL_SCANCODE_PERIOD:       vk = 0xBEu; at = 0x34u; break;
        case SDL_SCANCODE_SLASH:        vk = 0xBFu; at = 0x35u; break;
        case SDL_SCANCODE_CAPSLOCK:     vk = 0x14u; at = 0x3Au; break;

        case SDL_SCANCODE_F1:           vk = 0x70u; at = 0x3Bu; break;
        case SDL_SCANCODE_F2:           vk = 0x71u; at = 0x3Cu; break;
        case SDL_SCANCODE_F3:           vk = 0x72u; at = 0x3Du; break;
        case SDL_SCANCODE_F4:           vk = 0x73u; at = 0x3Eu; break;
        case SDL_SCANCODE_F5:           vk = 0x74u; at = 0x3Fu; break;
        case SDL_SCANCODE_F6:           vk = 0x75u; at = 0x40u; break;
        case SDL_SCANCODE_F7:           vk = 0x76u; at = 0x41u; break;
        case SDL_SCANCODE_F8:           vk = 0x77u; at = 0x42u; break;
        case SDL_SCANCODE_F9:           vk = 0x78u; at = 0x43u; break;
        case SDL_SCANCODE_F10:          vk = 0x79u; at = 0x44u; break;
        case SDL_SCANCODE_F11:          vk = 0x7Au; at = 0x57u; break;
        case SDL_SCANCODE_F12:          vk = 0x7Bu; at = 0x58u; break;

        case SDL_SCANCODE_PRINTSCREEN:  vk = 0x2Cu; at = 0xE037u; break;
        case SDL_SCANCODE_SCROLLLOCK:   vk = 0x91u; at = 0x46u;   break;
        case SDL_SCANCODE_PAUSE:        vk = 0x13u; at = 0xE11Du; break;
        case SDL_SCANCODE_INSERT:       vk = 0x2Du; at = 0xE052u; break;
        case SDL_SCANCODE_HOME:         vk = 0x24u; at = 0xE047u; break;
        case SDL_SCANCODE_PAGEUP:       vk = 0x21u; at = 0xE049u; break;
        case SDL_SCANCODE_DELETE:       vk = 0x2Eu; at = 0xE053u; break;
        case SDL_SCANCODE_END:          vk = 0x23u; at = 0xE04Fu; break;
        case SDL_SCANCODE_PAGEDOWN:     vk = 0x22u; at = 0xE051u; break;
        case SDL_SCANCODE_RIGHT:        vk = 0x27u; at = 0xE04Du; break;
        case SDL_SCANCODE_LEFT:         vk = 0x25u; at = 0xE04Bu; break;
        case SDL_SCANCODE_DOWN:         vk = 0x28u; at = 0xE050u; break;
        case SDL_SCANCODE_UP:           vk = 0x26u; at = 0xE048u; break;

        case SDL_SCANCODE_NUMLOCKCLEAR: vk = 0x90u; at = 0x45u;   break;
        case SDL_SCANCODE_KP_DIVIDE:    vk = 0x6Fu; at = 0xE035u; break;
        case SDL_SCANCODE_KP_MULTIPLY:  vk = 0x6Au; at = 0x37u;   break;
        case SDL_SCANCODE_KP_MINUS:     vk = 0x6Du; at = 0x4Au;   break;
        case SDL_SCANCODE_KP_PLUS:      vk = 0x6Bu; at = 0x4Eu;   break;
        case SDL_SCANCODE_KP_ENTER:     vk = 0x0Du; at = 0xE01Cu; break;
        case SDL_SCANCODE_KP_1:         vk = 0x61u; at = 0x4Fu;   break;
        case SDL_SCANCODE_KP_2:         vk = 0x62u; at = 0x50u;   break;
        case SDL_SCANCODE_KP_3:         vk = 0x63u; at = 0x51u;   break;
        case SDL_SCANCODE_KP_4:         vk = 0x64u; at = 0x4Bu;   break;
        case SDL_SCANCODE_KP_5:         vk = 0x65u; at = 0x4Cu;   break;
        case SDL_SCANCODE_KP_6:         vk = 0x66u; at = 0x4Du;   break;
        case SDL_SCANCODE_KP_7:         vk = 0x67u; at = 0x47u;   break;
        case SDL_SCANCODE_KP_8:         vk = 0x68u; at = 0x48u;   break;
        case SDL_SCANCODE_KP_9:         vk = 0x69u; at = 0x49u;   break;
        case SDL_SCANCODE_KP_0:         vk = 0x60u; at = 0x52u;   break;
        case SDL_SCANCODE_KP_PERIOD:    vk = 0x6Eu; at = 0x53u;   break;

        case SDL_SCANCODE_LCTRL:        vk = 0xA2u; at = 0x1Du;   break;
        case SDL_SCANCODE_LSHIFT:       vk = 0xA0u; at = 0x2Au;   break;
        case SDL_SCANCODE_LALT:         vk = 0xA4u; at = 0x38u;   break;
        case SDL_SCANCODE_LGUI:         vk = 0x5Bu; at = 0xE05Bu; break;
        case SDL_SCANCODE_RCTRL:        vk = 0xA3u; at = 0xE01Du; break;
        case SDL_SCANCODE_RSHIFT:       vk = 0xA1u; at = 0x36u;   break;
        case SDL_SCANCODE_RALT:         vk = 0xA5u; at = 0xE038u; break;
        case SDL_SCANCODE_RGUI:         vk = 0x5Cu; at = 0xE05Cu; break;
        case SDL_SCANCODE_APPLICATION:  vk = 0x5Du; at = 0xE05Du; break;

        default:
            if (sym >= 'a' && sym <= 'z') {
                vk = (uint32_t)(sym - 'a' + 'A');
            } else if (sym >= '0' && sym <= '9') {
                vk = (uint32_t)sym;
            }
            break;
    }

    if (!vk) return 0;
    *out_vk = vk;
    *out_sc = at;
    return 1;
}

static uint32_t sdl_mouse_mask_to_mk(Uint32 mask) {
    uint32_t mk = 0u;
    if (mask & SDL_BUTTON_LMASK)  mk |= W32_MK_LBUTTON;
    if (mask & SDL_BUTTON_RMASK)  mk |= W32_MK_RBUTTON;
    if (mask & SDL_BUTTON_MMASK)  mk |= W32_MK_MBUTTON;
    if (mask & SDL_BUTTON_X1MASK) mk |= W32_MK_XBUTTON1;
    if (mask & SDL_BUTTON_X2MASK) mk |= W32_MK_XBUTTON2;
    return mk;
}

static uint32_t pack_xy_lparam(int x, int y) {
    return ((uint32_t)(uint16_t)(int16_t)y << 16) | (uint32_t)(uint16_t)(int16_t)x;
}

/* ---- Public SDL2 host API (win32_api.h) ---- */
void host_sdl_init(void) {
    if (g_sdl_window) return;

    if (!g_sdl_initialized) {
        Uint32 init_flags = SDL_INIT_VIDEO | SDL_INIT_AUDIO |
                            SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS;
        if (SDL_Init(init_flags) != 0) {
            VM_LOG("[sdl] SDL_Init(full) failed: %s; retrying video+events", SDL_GetError());
            if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
                VM_LOG("[sdl] SDL_Init(video) failed: %s", SDL_GetError());
                return;
            }
        }
        g_sdl_initialized = 1;
    }

    int win_w = 1280;
    int win_h = 720;
    Uint32 win_flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN;

#ifdef __ANDROID__
    /* Lock SDL Android activity strictly to sensorLandscape (never portrait/FULL_USER). */
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    SDL_Rect bounds;
    if (SDL_GetDisplayBounds(0, &bounds) == 0 && bounds.w > 0 && bounds.h > 0) {
        win_w = bounds.w;
        win_h = bounds.h;
    } else {
        SDL_DisplayMode dm;
        if (SDL_GetCurrentDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
            win_w = dm.w;
            win_h = dm.h;
        }
    }
    if (win_w < win_h) { int t = win_w; win_w = win_h; win_h = t; }
#else
    win_flags |= SDL_WINDOW_RESIZABLE;
#endif

    g_sdl_window = SDL_CreateWindow(
        "LEGO Batman 3: Beyond Gotham",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        win_w,
        win_h,
        win_flags
    );
    if (!g_sdl_window) {
        VM_LOG("[sdl] SDL_CreateWindow failed: %s", SDL_GetError());
        return;
    }

    int dw = 0, dh = 0;
    SDL_Vulkan_GetDrawableSize(g_sdl_window, &dw, &dh);
    if (dw <= 0 || dh <= 0) {
        SDL_GetWindowSize(g_sdl_window, &dw, &dh);
    }
#ifdef __ANDROID__
    /* Keep Win32 logical desktop metrics at 16:9 720p on Android so transient
     * portrait frames or ultrawide 20:9 displays never corrupt pcconfig.txt. */
    w32_user_set_screen_size(1280, 720);
#else
    if (dw > 0 && dh > 0) {
        w32_user_set_screen_size(dw, dh);
    }
#endif
    VM_LOG("[sdl] Vulkan window created: %dx%d (drawable %dx%d)", win_w, win_h, dw, dh);

#ifdef __ANDROID__
    int target_fps = vm_target_fps();
    if (target_fps > 0) {
        SDL_SysWMinfo wm;
        SDL_VERSION(&wm.version);
        if (SDL_GetWindowWMInfo(g_sdl_window, &wm) &&
            wm.subsystem == SDL_SYSWM_ANDROID &&
            wm.info.android.window != NULL) {
            ANativeWindow *nw = wm.info.android.window;
            void *lib = dlopen("libandroid.so", RTLD_LAZY);
            if (lib) {
                typedef int32_t (*SetFrameRateStrategyFn)(ANativeWindow *, float, int8_t, int8_t);
                typedef int32_t (*SetFrameRateFn)(ANativeWindow *, float, int8_t);
                SetFrameRateStrategyFn fn_strat =
                    (SetFrameRateStrategyFn)dlsym(lib, "ANativeWindow_setFrameRateWithChangeStrategy");
                /* For 30 FPS Eco mode, hold the panel steadily at 60 Hz (seamless)
                 * matching GameActivity.preferredRefreshRate so DynFPS does not hitch
                 * switching 30<->60 Hz on touch input; VK_GOOGLE_display_timing locks
                 * exact 2-VSync (33.33 ms) scanout intervals on 60/90/120 Hz displays. */
                float panel_hz = (target_fps <= 35) ? 60.0f : (float)target_fps;
                int8_t compat  = (target_fps <= 35) ? 0 : 1;
                int8_t strat   = (target_fps <= 35) ? 0 : 1;
                if (fn_strat) {
                    int32_t rc = fn_strat(nw, panel_hz, compat, strat);
                    VM_LOG("[sdl] ANativeWindow_setFrameRateWithChangeStrategy(%.0f, compat=%d, strat=%d) -> %d",
                           panel_hz, (int)compat, (int)strat, rc);
                } else {
                    SetFrameRateFn fn_rate =
                        (SetFrameRateFn)dlsym(lib, "ANativeWindow_setFrameRate");
                    if (fn_rate) {
                        int32_t rc = fn_rate(nw, panel_hz, compat);
                        VM_LOG("[sdl] ANativeWindow_setFrameRate(%.0f, compat=%d) -> %d",
                               panel_hz, (int)compat, rc);
                    }
                }
                dlclose(lib);
            }
        }
    }
#endif
}

void *host_sdl_window(void) {
    return (void *)g_sdl_window;
}

void host_sdl_set_screen_metrics(int w, int h) {
    w32_user_set_screen_size(w, h);
}

void host_sdl_key_event(uint32_t vk, uint32_t sc, int down) {
    uint8_t vk8 = (uint8_t)(vk & 0xFFu);
    int was_down = w32_user_get_key_state(vk8);
    w32_user_set_key_state(vk8, down ? 1 : 0);

    uint32_t lparam = 1u | ((sc & 0xFFu) << 16);
    if (sc & 0xFF00u) {
        lparam |= (1u << 24); /* extended key flag */
    }
    if (down) {
        if (was_down) lparam |= (1u << 30);
    } else {
        lparam |= (1u << 30) | (1u << 31);
    }

    uint32_t msg = down ? W32_WM_KEYDOWN : W32_WM_KEYUP;
    /* Collapse L/R modifier VK for standard WM_KEYDOWN/WM_KEYUP wParam */
    uint32_t wparam = vk8;
    if (wparam == 0xA0u || wparam == 0xA1u) wparam = 0x10u;
    else if (wparam == 0xA2u || wparam == 0xA3u) wparam = 0x11u;
    else if (wparam == 0xA4u || wparam == 0xA5u) wparam = 0x12u;

    w32_user_post_message(win32_main_hwnd(), msg, wparam, lparam);
}

void host_sdl_pump_events(void) {
    if (!g_sdl_initialized) return;

    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        vpad_handle_sdl_event(&ev);
        input_handle_sdl_event(&ev);

        switch (ev.type) {
            case SDL_APP_WILLENTERBACKGROUND:
            case SDL_APP_DIDENTERBACKGROUND:
                xaudio_set_paused(1);
                w32_user_set_focused(0);
                break;

            case SDL_APP_WILLENTERFOREGROUND:
            case SDL_APP_DIDENTERFOREGROUND:
                xaudio_set_paused(0);
                w32_user_set_focused(1);
                break;

            case SDL_QUIT:
                w32_user_set_quit(0);
                w32_user_post_message(0u, W32_WM_QUIT, 0u, 0u);
                break;

            case SDL_WINDOWEVENT: {
                uint32_t hwnd = win32_main_hwnd();
                switch (ev.window.event) {
                    case SDL_WINDOWEVENT_RESIZED:
                    case SDL_WINDOWEVENT_SIZE_CHANGED: {
#ifdef __ANDROID__
                        /* DXVK scales/pillarboxes the game's D3D9 backbuffer onto the
                         * physical Android surface automatically; do not leak transient
                         * portrait or 20:9 window dimensions into Win32 guest metrics. */
                        break;
#else
                        int dw = ev.window.data1;
                        int dh = ev.window.data2;
                        if (g_sdl_window) {
                            int vw = 0, vh = 0;
                            SDL_Vulkan_GetDrawableSize(g_sdl_window, &vw, &vh);
                            if (vw > 0 && vh > 0) {
                                dw = vw;
                                dh = vh;
                            }
                        }
                        if (dw > 0 && dh > 0) {
                            host_sdl_set_screen_metrics(dw, dh);
                            w32_user_post_message(hwnd, W32_WM_SIZE, 0u, pack_xy_lparam(dw, dh));
                        }
                        break;
#endif
                    }
                    case SDL_WINDOWEVENT_FOCUS_GAINED:
                        w32_user_set_focused(1);
                        w32_user_post_message(hwnd, W32_WM_ACTIVATEAPP, 1u, 0u);
                        break;
                    case SDL_WINDOWEVENT_FOCUS_LOST:
                        w32_user_set_focused(0);
                        w32_user_post_message(hwnd, W32_WM_ACTIVATEAPP, 0u, 0u);
                        break;
                    case SDL_WINDOWEVENT_CLOSE:
                        w32_user_post_message(hwnd, W32_WM_CLOSE, 0u, 0u);
                        w32_user_set_quit(0);
                        w32_user_post_message(0u, W32_WM_QUIT, 0u, 0u);
                        break;
                    default:
                        break;
                }
                break;
            }

            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                uint32_t vk = 0u, sc = 0u;
                if (translate_sdl_key(ev.key.keysym.scancode, ev.key.keysym.sym, &vk, &sc)) {
                    host_sdl_key_event(vk, sc, ev.type == SDL_KEYDOWN ? 1 : 0);
                }
                break;
            }

            case SDL_MOUSEMOTION: {
                uint32_t mk = sdl_mouse_mask_to_mk(ev.motion.state);
                w32_user_set_mouse_pos(ev.motion.x, ev.motion.y, mk);
                w32_user_post_message(win32_main_hwnd(), W32_WM_MOUSEMOVE,
                                      mk, pack_xy_lparam(ev.motion.x, ev.motion.y));
                break;
            }

            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                int down = (ev.type == SDL_MOUSEBUTTONDOWN);
                int mx = 0, my = 0;
                uint32_t mk = 0u;
                w32_user_get_mouse_pos(&mx, &my, &mk);

                uint32_t bit = 0u;
                uint32_t msg = 0u;
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    bit = W32_MK_LBUTTON;
                    msg = down ? W32_WM_LBUTTONDOWN : W32_WM_LBUTTONUP;
                } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                    bit = W32_MK_RBUTTON;
                    msg = down ? W32_WM_RBUTTONDOWN : W32_WM_RBUTTONUP;
                } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                    bit = W32_MK_MBUTTON;
                    msg = down ? W32_WM_MBUTTONDOWN : W32_WM_MBUTTONUP;
                }
                if (down) mk |= bit;
                else mk &= ~bit;

                w32_user_set_mouse_pos(ev.button.x, ev.button.y, mk);
                if (msg) {
                    w32_user_post_message(win32_main_hwnd(), msg,
                                          mk, pack_xy_lparam(ev.button.x, ev.button.y));
                }
                break;
            }

            case SDL_MOUSEWHEEL: {
                int mx = 0, my = 0;
                uint32_t mk = 0u;
                w32_user_get_mouse_pos(&mx, &my, &mk);
                int16_t delta = (int16_t)(ev.wheel.y * 120);
                uint32_t wparam = ((uint32_t)(uint16_t)delta << 16) | (mk & 0xFFFFu);
                w32_user_post_message(win32_main_hwnd(), W32_WM_MOUSEWHEEL,
                                      wparam, pack_xy_lparam(mx, my));
                break;
            }

            default:
                break;
        }
    }
}
