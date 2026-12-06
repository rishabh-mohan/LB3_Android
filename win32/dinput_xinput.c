/*
 * Clean-room XInput 1.3 and DirectInput 8 COM implementation for lb3-clean.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"
#include "gfx_api.h"

#include <SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- XInput constants ---- */
#define XI_ERROR_SUCCESS               0u
#define XI_ERROR_DEVICE_NOT_CONNECTED  1167u

#define XI_GAMEPAD_DPAD_UP             0x0001u
#define XI_GAMEPAD_DPAD_DOWN           0x0002u
#define XI_GAMEPAD_DPAD_LEFT           0x0004u
#define XI_GAMEPAD_DPAD_RIGHT          0x0008u
#define XI_GAMEPAD_START               0x0010u
#define XI_GAMEPAD_BACK                0x0020u
#define XI_GAMEPAD_LEFT_THUMB          0x0040u
#define XI_GAMEPAD_RIGHT_THUMB         0x0080u
#define XI_GAMEPAD_LEFT_SHOULDER       0x0100u
#define XI_GAMEPAD_RIGHT_SHOULDER      0x0200u
#define XI_GAMEPAD_A                   0x1000u
#define XI_GAMEPAD_B                   0x2000u
#define XI_GAMEPAD_X                   0x4000u
#define XI_GAMEPAD_Y                   0x8000u

/* ---- DirectInput 8 constants ---- */
#define DI_OK                          0x00000000u
#define DIERR_OBJECTNOTFOUND           0x80070002u
#define DIERR_INVALIDPARAM             0x80070057u
#define DIERR_UNSUPPORTED              0x80004001u

#define DI8DEVCLASS_ALL                0u
#define DI8DEVCLASS_DEVICE             1u
#define DI8DEVCLASS_POINTER            2u
#define DI8DEVCLASS_KEYBOARD           3u
#define DI8DEVCLASS_GAMECTRL           4u

#define DI8DEVTYPE_MOUSE               0x12u
#define DI8DEVTYPE_KEYBOARD            0x13u
#define DI8DEVTYPE_JOYSTICK            0x14u
#define DI8DEVTYPE_GAMEPAD             0x15u
#define DI8DEVTYPE_SUPPLEMENTAL        0x18u

#define DI8DEVTYPE_MOUSE_FULL          (DI8DEVTYPE_MOUSE    | (2u << 8))
#define DI8DEVTYPE_KEYBOARD_FULL       (DI8DEVTYPE_KEYBOARD | (4u << 8))
#define DI8DEVTYPE_GAMEPAD_FULL        (DI8DEVTYPE_GAMEPAD  | (2u << 8))

#define DIDC_ATTACHED                  0x00000001u

#define DIDFT_ALL                      0x00000000u
#define DIDFT_RELAXIS                  0x00000001u
#define DIDFT_ABSAXIS                  0x00000002u
#define DIDFT_AXIS                     0x00000003u
#define DIDFT_PSHBUTTON                0x00000004u
#define DIDFT_BUTTON                   0x0000000Cu
#define DIDFT_POV                      0x00000010u
#define DIDFT_MAKEINSTANCE(n)          (((uint32_t)(n) & 0xFFFFu) << 8)

#define DIPROP_BUFFERSIZE              1u
#define DIPROP_AXISMODE                2u
#define DIPROP_GRANULARITY             3u
#define DIPROP_RANGE                   4u
#define DIPROP_DEADZONE                5u
#define DIPROP_SATURATION              6u
#define DIPROP_INSTANCENAME            13u
#define DIPROP_PRODUCTNAME             14u
#define DIPROP_VIDPID                  24u

#define DIPROPAXISMODE_ABS             0u
#define DIPROPAXISMODE_REL             1u

#define DIPH_DEVICE                    0u
#define DIPH_BYOFFSET                  1u
#define DIPH_BYID                      2u

/* ---- Shared input state ---- */
typedef struct PadValues {
    uint16_t buttons;
    int16_t  lx;
    int16_t  ly;
    int16_t  rx;
    int16_t  ry;
    uint8_t  lt;
    uint8_t  rt;
} PadValues;

#define MAX_SDL_PADS 4
typedef struct SdlPadSlot {
    SDL_GameController *ctrl;
    SDL_JoystickID      inst_id;
} SdlPadSlot;

static pthread_mutex_t g_input_lock = PTHREAD_MUTEX_INITIALIZER;

static SdlPadSlot g_sdl_pads[MAX_SDL_PADS];
static int        g_gamepad_active = 0;
static int        g_xinput_enabled = 1;

static PadValues  g_vpad_state;
static PadValues  g_prev_xi_state;
static uint32_t   g_xi_packet_num = 1u;

/* DirectInput raw keyboard & mouse state */
static uint8_t    g_dik_state[256];
static int32_t    g_mouse_dx = 0;
static int32_t    g_mouse_dy = 0;
static int32_t    g_mouse_dz = 0;
static int32_t    g_mouse_abs_x = 0;
static int32_t    g_mouse_abs_y = 0;
static uint8_t    g_mouse_btns[8];

/* ---- DirectInput device slot table ---- */
typedef enum DIDevKind {
    DI_KIND_NONE = 0,
    DI_KIND_KEYBOARD,
    DI_KIND_MOUSE,
    DI_KIND_GAMEPAD
} DIDevKind;

#define MAX_DI_DEVICES 32
typedef struct DIDevState {
    bool      used;
    DIDevKind kind;
    int       acquired;
    uint32_t  axis_mode;
    int32_t   axis_min;
    int32_t   axis_max;
    uint32_t  deadzone;
    uint32_t  saturation;
    uint32_t  buffer_size;
    uint32_t  coop_hwnd;
    uint32_t  coop_flags;
} DIDevState;

static DIDevState g_di_devs[MAX_DI_DEVICES];
static uint32_t   g_di8_vtable = 0u;
static uint32_t   g_didev8_vtable = 0u;

/* ---- Standard DirectInput GUIDs (16-byte little-endian layout) ---- */
static const uint8_t kGuidSysMouse[16] = {
    0x60, 0x2B, 0x1D, 0x6F,  0xA0, 0xD5,  0xCF, 0x11,
    0xBF, 0xC7,  0x44, 0x45, 0x53, 0x54, 0x00, 0x00
};
static const uint8_t kGuidSysKeyboard[16] = {
    0x61, 0x2B, 0x1D, 0x6F,  0xA0, 0xD5,  0xCF, 0x11,
    0xBF, 0xC7,  0x44, 0x45, 0x53, 0x54, 0x00, 0x00
};
static const uint8_t kGuidGamepadInst[16] = {
    0x47, 0x33, 0x42, 0x4C,  0x41, 0x50,  0x30, 0x44,
    0x80, 0x00,  0x00, 0x00, 0x00, 0x00, 0x00, 0x01
};
static const uint8_t kGuidGamepadProd[16] = {
    0x5E, 0x04, 0x8E, 0x02,  0x00, 0x00,  0x00, 0x00,
    0x00, 0x00,  0x50, 0x49, 0x44, 0x56, 0x49, 0x44
};

static const uint8_t kGuidXAxis[16]  = { 0xE0,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidYAxis[16]  = { 0xE1,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidZAxis[16]  = { 0xE2,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidRxAxis[16] = { 0xF4,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidRyAxis[16] = { 0xF5,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidRzAxis[16] = { 0xE3,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidPOV[16]    = { 0xF2,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidButton[16] = { 0xF0,0x02,0x6D,0xA3, 0xF3,0xC9, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t kGuidKey[16]    = { 0x20,0x82,0x72,0x55, 0x3C,0xD3, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00 };

/* ---- SDL Scancode -> DirectInput DIK code ---- */
static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE:
        case SDL_SCANCODE_AC_BACK:      return 0x01u;
        case SDL_SCANCODE_1:            return 0x02u;
        case SDL_SCANCODE_2:            return 0x03u;
        case SDL_SCANCODE_3:            return 0x04u;
        case SDL_SCANCODE_4:            return 0x05u;
        case SDL_SCANCODE_5:            return 0x06u;
        case SDL_SCANCODE_6:            return 0x07u;
        case SDL_SCANCODE_7:            return 0x08u;
        case SDL_SCANCODE_8:            return 0x09u;
        case SDL_SCANCODE_9:            return 0x0Au;
        case SDL_SCANCODE_0:            return 0x0Bu;
        case SDL_SCANCODE_MINUS:        return 0x0Cu;
        case SDL_SCANCODE_EQUALS:       return 0x0Du;
        case SDL_SCANCODE_BACKSPACE:    return 0x0Eu;
        case SDL_SCANCODE_TAB:          return 0x0Fu;
        case SDL_SCANCODE_Q:            return 0x10u;
        case SDL_SCANCODE_W:            return 0x11u;
        case SDL_SCANCODE_E:            return 0x12u;
        case SDL_SCANCODE_R:            return 0x13u;
        case SDL_SCANCODE_T:            return 0x14u;
        case SDL_SCANCODE_Y:            return 0x15u;
        case SDL_SCANCODE_U:            return 0x16u;
        case SDL_SCANCODE_I:            return 0x17u;
        case SDL_SCANCODE_O:            return 0x18u;
        case SDL_SCANCODE_P:            return 0x19u;
        case SDL_SCANCODE_LEFTBRACKET:  return 0x1Au;
        case SDL_SCANCODE_RIGHTBRACKET: return 0x1Bu;
        case SDL_SCANCODE_RETURN:       return 0x1Cu;
        case SDL_SCANCODE_LCTRL:        return 0x1Du;
        case SDL_SCANCODE_A:            return 0x1Eu;
        case SDL_SCANCODE_S:            return 0x1Fu;
        case SDL_SCANCODE_D:            return 0x20u;
        case SDL_SCANCODE_F:            return 0x21u;
        case SDL_SCANCODE_G:            return 0x22u;
        case SDL_SCANCODE_H:            return 0x23u;
        case SDL_SCANCODE_J:            return 0x24u;
        case SDL_SCANCODE_K:            return 0x25u;
        case SDL_SCANCODE_L:            return 0x26u;
        case SDL_SCANCODE_SEMICOLON:    return 0x27u;
        case SDL_SCANCODE_APOSTROPHE:   return 0x28u;
        case SDL_SCANCODE_GRAVE:        return 0x29u;
        case SDL_SCANCODE_LSHIFT:       return 0x2Au;
        case SDL_SCANCODE_BACKSLASH:
        case SDL_SCANCODE_NONUSHASH:    return 0x2Bu;
        case SDL_SCANCODE_Z:            return 0x2Cu;
        case SDL_SCANCODE_X:            return 0x2Du;
        case SDL_SCANCODE_C:            return 0x2Eu;
        case SDL_SCANCODE_V:            return 0x2Fu;
        case SDL_SCANCODE_B:            return 0x30u;
        case SDL_SCANCODE_N:            return 0x31u;
        case SDL_SCANCODE_M:            return 0x32u;
        case SDL_SCANCODE_COMMA:        return 0x33u;
        case SDL_SCANCODE_PERIOD:       return 0x34u;
        case SDL_SCANCODE_SLASH:        return 0x35u;
        case SDL_SCANCODE_RSHIFT:       return 0x36u;
        case SDL_SCANCODE_KP_MULTIPLY:  return 0x37u;
        case SDL_SCANCODE_LALT:         return 0x38u;
        case SDL_SCANCODE_SPACE:        return 0x39u;
        case SDL_SCANCODE_CAPSLOCK:     return 0x3Au;
        case SDL_SCANCODE_F1:           return 0x3Bu;
        case SDL_SCANCODE_F2:           return 0x3Cu;
        case SDL_SCANCODE_F3:           return 0x3Du;
        case SDL_SCANCODE_F4:           return 0x3Eu;
        case SDL_SCANCODE_F5:           return 0x3Fu;
        case SDL_SCANCODE_F6:           return 0x40u;
        case SDL_SCANCODE_F7:           return 0x41u;
        case SDL_SCANCODE_F8:           return 0x42u;
        case SDL_SCANCODE_F9:           return 0x43u;
        case SDL_SCANCODE_F10:          return 0x44u;
        case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45u;
        case SDL_SCANCODE_SCROLLLOCK:   return 0x46u;
        case SDL_SCANCODE_KP_7:         return 0x47u;
        case SDL_SCANCODE_KP_8:         return 0x48u;
        case SDL_SCANCODE_KP_9:         return 0x49u;
        case SDL_SCANCODE_KP_MINUS:     return 0x4Au;
        case SDL_SCANCODE_KP_4:         return 0x4Bu;
        case SDL_SCANCODE_KP_5:         return 0x4Cu;
        case SDL_SCANCODE_KP_6:         return 0x4Du;
        case SDL_SCANCODE_KP_PLUS:      return 0x4Eu;
        case SDL_SCANCODE_KP_1:         return 0x4Fu;
        case SDL_SCANCODE_KP_2:         return 0x50u;
        case SDL_SCANCODE_KP_3:         return 0x51u;
        case SDL_SCANCODE_KP_0:         return 0x52u;
        case SDL_SCANCODE_KP_PERIOD:    return 0x53u;
        case SDL_SCANCODE_F11:          return 0x57u;
        case SDL_SCANCODE_F12:          return 0x58u;
        case SDL_SCANCODE_KP_ENTER:     return 0x9Cu;
        case SDL_SCANCODE_RCTRL:        return 0x9Du;
        case SDL_SCANCODE_KP_DIVIDE:    return 0xB5u;
        case SDL_SCANCODE_PRINTSCREEN:  return 0xB7u;
        case SDL_SCANCODE_RALT:         return 0xB8u;
        case SDL_SCANCODE_PAUSE:        return 0xC5u;
        case SDL_SCANCODE_HOME:         return 0xC7u;
        case SDL_SCANCODE_UP:           return 0xC8u;
        case SDL_SCANCODE_PAGEUP:       return 0xC9u;
        case SDL_SCANCODE_LEFT:         return 0xCBu;
        case SDL_SCANCODE_RIGHT:        return 0xCDu;
        case SDL_SCANCODE_END:          return 0xCFu;
        case SDL_SCANCODE_DOWN:         return 0xD0u;
        case SDL_SCANCODE_PAGEDOWN:     return 0xD1u;
        case SDL_SCANCODE_INSERT:       return 0xD2u;
        case SDL_SCANCODE_DELETE:       return 0xD3u;
        case SDL_SCANCODE_LGUI:         return 0xDBu;
        case SDL_SCANCODE_RGUI:         return 0xDCu;
        case SDL_SCANCODE_APPLICATION:  return 0xDDu;
        default:                        return 0x00u;
    }
}

/* ---- Helpers for axis math & combining pad sources ---- */
static inline int16_t negate_s16(int16_t v) {
    if (v == -32768) return 32767;
    return (int16_t)(-v);
}

static inline int16_t pick_max_mag(int16_t a, int16_t b) {
    int aa = (a < 0) ? -(int)a : (int)a;
    int bb = (b < 0) ? -(int)b : (int)b;
    return (bb > aa) ? b : a;
}

static inline uint8_t pick_max_u8(uint8_t a, uint8_t b) {
    return (b > a) ? b : a;
}

static uint8_t scale_trigger_s16_to_u8(int16_t v) {
    if (v <= 0) return 0u;
    int scaled = ((int)v * 255 + 16383) / 32767;
    if (scaled > 255) scaled = 255;
    return (uint8_t)scaled;
}

static int32_t scale_axis_to_range(int16_t val, int32_t rmin, int32_t rmax) {
    if (rmax <= rmin) return rmin;
    int64_t num = (int64_t)((int32_t)val + 32768) * (int64_t)(rmax - rmin);
    return rmin + (int32_t)(num / 65535);
}

static void read_physical_pad_locked(PadValues *out, bool *out_connected) {
    memset(out, 0, sizeof(*out));
    if (out_connected) *out_connected = false;

    SDL_GameController *ctrl = NULL;
    for (int i = 0; i < MAX_SDL_PADS; i++) {
        if (g_sdl_pads[i].ctrl && SDL_GameControllerGetAttached(g_sdl_pads[i].ctrl)) {
            ctrl = g_sdl_pads[i].ctrl;
            break;
        }
    }
    if (!ctrl) return;
    if (out_connected) *out_connected = true;

    uint16_t b = 0u;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_UP))        b |= XI_GAMEPAD_DPAD_UP;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_DOWN))      b |= XI_GAMEPAD_DPAD_DOWN;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_LEFT))      b |= XI_GAMEPAD_DPAD_LEFT;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_RIGHT))     b |= XI_GAMEPAD_DPAD_RIGHT;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_START))          b |= XI_GAMEPAD_START;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_BACK))           b |= XI_GAMEPAD_BACK;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_LEFTSTICK))      b |= XI_GAMEPAD_LEFT_THUMB;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_RIGHTSTICK))     b |= XI_GAMEPAD_RIGHT_THUMB;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))   b |= XI_GAMEPAD_LEFT_SHOULDER;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER))  b |= XI_GAMEPAD_RIGHT_SHOULDER;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_A))              b |= XI_GAMEPAD_A;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_B))              b |= XI_GAMEPAD_B;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_X))              b |= XI_GAMEPAD_X;
    if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_Y))              b |= XI_GAMEPAD_Y;

    out->buttons = b;
    out->lx = SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_LEFTX);
    /* XInput Y-axis is positive UP while SDL is positive DOWN */
    out->ly = negate_s16(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_LEFTY));
    out->rx = SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_RIGHTX);
    out->ry = negate_s16(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_RIGHTY));
    out->lt = scale_trigger_s16_to_u8(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
    out->rt = scale_trigger_s16_to_u8(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
}

static void read_keyboard_fallback(PadValues *out) {
    memset(out, 0, sizeof(*out));

    int lx = 0, ly = 0;
    if (w32_user_get_key_state('A')) lx -= 32767;
    if (w32_user_get_key_state('D')) lx += 32767;
    if (w32_user_get_key_state('W')) ly += 32767;
    if (w32_user_get_key_state('S')) ly -= 32767;
    out->lx = (int16_t)lx;
    out->ly = (int16_t)ly;

    uint16_t b = 0u;
    if (w32_user_get_key_state(0x26u)) b |= XI_GAMEPAD_DPAD_UP;    /* VK_UP */
    if (w32_user_get_key_state(0x28u)) b |= XI_GAMEPAD_DPAD_DOWN;  /* VK_DOWN */
    if (w32_user_get_key_state(0x25u)) b |= XI_GAMEPAD_DPAD_LEFT;  /* VK_LEFT */
    if (w32_user_get_key_state(0x27u)) b |= XI_GAMEPAD_DPAD_RIGHT; /* VK_RIGHT */
    if (w32_user_get_key_state('J') || w32_user_get_key_state(0x20u)) b |= XI_GAMEPAD_A;
    if (w32_user_get_key_state('K'))   b |= XI_GAMEPAD_B;
    if (w32_user_get_key_state('U'))   b |= XI_GAMEPAD_X;
    if (w32_user_get_key_state('I'))   b |= XI_GAMEPAD_Y;
    if (w32_user_get_key_state('Q'))   b |= XI_GAMEPAD_LEFT_SHOULDER;
    if (w32_user_get_key_state('E'))   b |= XI_GAMEPAD_RIGHT_SHOULDER;
    if (w32_user_get_key_state(0x0Du)) b |= XI_GAMEPAD_START;      /* VK_RETURN */
    if (w32_user_get_key_state(0x08u) || w32_user_get_key_state(0x09u)) b |= XI_GAMEPAD_BACK;
    out->buttons = b;
}

static void merge_pad_values(PadValues *dst, const PadValues *src) {
    dst->buttons |= src->buttons;
    dst->lx = pick_max_mag(dst->lx, src->lx);
    dst->ly = pick_max_mag(dst->ly, src->ly);
    dst->rx = pick_max_mag(dst->rx, src->rx);
    dst->ry = pick_max_mag(dst->ry, src->ry);
    dst->lt = pick_max_u8(dst->lt, src->lt);
    dst->rt = pick_max_u8(dst->rt, src->rt);
}

/* ---- Public Input & Virtual Gamepad Bridge (win32_api.h) ---- */
void input_set_virtual_pad(uint16_t buttons, int16_t lx, int16_t ly,
                           int16_t rx, int16_t ry, uint8_t lt, uint8_t rt) {
    pthread_mutex_lock(&g_input_lock);
    g_vpad_state.buttons = buttons;
    g_vpad_state.lx = lx;
    g_vpad_state.ly = ly;
    g_vpad_state.rx = rx;
    g_vpad_state.ry = ry;
    g_vpad_state.lt = lt;
    g_vpad_state.rt = rt;
    pthread_mutex_unlock(&g_input_lock);
}

void input_set_gamepad_active(int active) {
    pthread_mutex_lock(&g_input_lock);
    g_gamepad_active = active ? 1 : 0;
    pthread_mutex_unlock(&g_input_lock);
}

void input_check_touch_chord(uint16_t buttons) {
    vpad_check_chord(buttons);
}

void input_handle_sdl_event(const void *sdl_event) {
    if (!sdl_event) return;
    const SDL_Event *ev = (const SDL_Event *)sdl_event;

    switch (ev->type) {
        case SDL_CONTROLLERDEVICEADDED: {
            int dev_idx = ev->cdevice.which;
            if (!SDL_IsGameController(dev_idx)) break;

            SDL_JoystickID jid = SDL_JoystickGetDeviceInstanceID(dev_idx);
            int became_active = 0;

            pthread_mutex_lock(&g_input_lock);
            bool already = false;
            for (int i = 0; i < MAX_SDL_PADS; i++) {
                if (g_sdl_pads[i].ctrl && g_sdl_pads[i].inst_id == jid) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                for (int i = 0; i < MAX_SDL_PADS; i++) {
                    if (!g_sdl_pads[i].ctrl) {
                        SDL_GameController *c = SDL_GameControllerOpen(dev_idx);
                        if (c) {
                            g_sdl_pads[i].ctrl = c;
                            g_sdl_pads[i].inst_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(c));
                            became_active = 1;
                            VM_LOG("[input] GameController added: slot=%d name='%s'",
                                   i, SDL_GameControllerName(c) ? SDL_GameControllerName(c) : "unknown");
                        }
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&g_input_lock);

            if (became_active) {
                input_set_gamepad_active(1);
                vpad_set_gamepad_active(1);
            }
            break;
        }

        case SDL_CONTROLLERDEVICEREMOVED: {
            SDL_JoystickID jid = ev->cdevice.which;
            int remaining = 0;
            bool removed = false;

            pthread_mutex_lock(&g_input_lock);
            for (int i = 0; i < MAX_SDL_PADS; i++) {
                if (g_sdl_pads[i].ctrl && g_sdl_pads[i].inst_id == jid) {
                    SDL_GameControllerClose(g_sdl_pads[i].ctrl);
                    g_sdl_pads[i].ctrl = NULL;
                    g_sdl_pads[i].inst_id = -1;
                    removed = true;
                    VM_LOG("[input] GameController removed: slot=%d", i);
                }
                if (g_sdl_pads[i].ctrl) remaining++;
            }
            pthread_mutex_unlock(&g_input_lock);

            if (removed && remaining == 0) {
                input_set_gamepad_active(0);
                vpad_set_gamepad_active(0);
            }
            break;
        }

        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            uint8_t dik = sdl_scancode_to_dik(ev->key.keysym.scancode);
            if (dik) {
                pthread_mutex_lock(&g_input_lock);
                g_dik_state[dik] = (ev->type == SDL_KEYDOWN) ? 0x80u : 0x00u;
                pthread_mutex_unlock(&g_input_lock);
            }
            break;
        }

        case SDL_MOUSEMOTION: {
            pthread_mutex_lock(&g_input_lock);
            g_mouse_dx += ev->motion.xrel;
            g_mouse_dy += ev->motion.yrel;
            g_mouse_abs_x = ev->motion.x;
            g_mouse_abs_y = ev->motion.y;
            g_mouse_btns[0] = (ev->motion.state & SDL_BUTTON_LMASK)  ? 0x80u : 0x00u;
            g_mouse_btns[1] = (ev->motion.state & SDL_BUTTON_RMASK)  ? 0x80u : 0x00u;
            g_mouse_btns[2] = (ev->motion.state & SDL_BUTTON_MMASK)  ? 0x80u : 0x00u;
            g_mouse_btns[3] = (ev->motion.state & SDL_BUTTON_X1MASK) ? 0x80u : 0x00u;
            g_mouse_btns[4] = (ev->motion.state & SDL_BUTTON_X2MASK) ? 0x80u : 0x00u;
            pthread_mutex_unlock(&g_input_lock);
            break;
        }

        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: {
            uint8_t val = (ev->type == SDL_MOUSEBUTTONDOWN) ? 0x80u : 0x00u;
            int idx = -1;
            if (ev->button.button == SDL_BUTTON_LEFT)        idx = 0;
            else if (ev->button.button == SDL_BUTTON_RIGHT)  idx = 1;
            else if (ev->button.button == SDL_BUTTON_MIDDLE) idx = 2;
            else if (ev->button.button == SDL_BUTTON_X1)     idx = 3;
            else if (ev->button.button == SDL_BUTTON_X2)     idx = 4;

            pthread_mutex_lock(&g_input_lock);
            g_mouse_abs_x = ev->button.x;
            g_mouse_abs_y = ev->button.y;
            if (idx >= 0) g_mouse_btns[idx] = val;
            pthread_mutex_unlock(&g_input_lock);
            break;
        }

        case SDL_MOUSEWHEEL: {
            pthread_mutex_lock(&g_input_lock);
            g_mouse_dz += ev->wheel.y * 120;
            pthread_mutex_unlock(&g_input_lock);
            break;
        }

        default:
            break;
    }
}

/* ============================================================================
 * xinput1_3.dll implementation
 * ============================================================================ */

/* XInputGetState(dwUserIndex, pState) [2] */
static void xi_XInputGetState(X86Ctx *ctx) {
    uint32_t user_idx = vm_arg(ctx, 0);
    uint32_t state_va = vm_arg(ctx, 1);

    if (!state_va) {
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_PARAMETER, 2);
        return;
    }
    if (user_idx != 0u) {
        vm_ret_stdcall(ctx, XI_ERROR_DEVICE_NOT_CONNECTED, 2);
        return;
    }

    PadValues phys, vpad, kb, combined;
    bool phys_connected = false;
    int enabled = 1;
    uint32_t pkt = 0u;

    pthread_mutex_lock(&g_input_lock);
    enabled = g_xinput_enabled;
    read_physical_pad_locked(&phys, &phys_connected);
    vpad = g_vpad_state;
    pthread_mutex_unlock(&g_input_lock);

    read_keyboard_fallback(&kb);

    memset(&combined, 0, sizeof(combined));
    if (enabled) {
        combined = phys;
        merge_pad_values(&combined, &vpad);
        merge_pad_values(&combined, &kb);
    }

    if (phys_connected) {
        input_check_touch_chord(phys.buttons);
    }

    pthread_mutex_lock(&g_input_lock);
    if (memcmp(&combined, &g_prev_xi_state, sizeof(combined)) != 0) {
        g_prev_xi_state = combined;
        g_xi_packet_num++;
    }
    pkt = g_xi_packet_num;
    pthread_mutex_unlock(&g_input_lock);

    /* Exact 16-byte XINPUT_STATE layout */
    vm_w32(state_va + 0u,  pkt);
    vm_w16(state_va + 4u,  combined.buttons);
    vm_w8 (state_va + 6u,  combined.lt);
    vm_w8 (state_va + 7u,  combined.rt);
    vm_w16(state_va + 8u,  (uint16_t)combined.lx);
    vm_w16(state_va + 10u, (uint16_t)combined.ly);
    vm_w16(state_va + 12u, (uint16_t)combined.rx);
    vm_w16(state_va + 14u, (uint16_t)combined.ry);

    vm_ret_stdcall(ctx, XI_ERROR_SUCCESS, 2);
}

/* XInputSetState(dwUserIndex, pVibration) [2] */
static void xi_XInputSetState(X86Ctx *ctx) {
    uint32_t user_idx = vm_arg(ctx, 0);
    uint32_t vib_va   = vm_arg(ctx, 1);

    if (user_idx != 0u) {
        vm_ret_stdcall(ctx, XI_ERROR_DEVICE_NOT_CONNECTED, 2);
        return;
    }

    if (vib_va) {
        uint16_t left  = vm_r16(vib_va + 0u);
        uint16_t right = vm_r16(vib_va + 2u);

        pthread_mutex_lock(&g_input_lock);
        if (!g_xinput_enabled) {
            left = 0u;
            right = 0u;
        }
        for (int i = 0; i < MAX_SDL_PADS; i++) {
            if (g_sdl_pads[i].ctrl && SDL_GameControllerGetAttached(g_sdl_pads[i].ctrl)) {
                uint32_t dur = (left || right) ? 2000u : 0u;
                SDL_GameControllerRumble(g_sdl_pads[i].ctrl, left, right, dur);
                break;
            }
        }
        pthread_mutex_unlock(&g_input_lock);
    }

    vm_ret_stdcall(ctx, XI_ERROR_SUCCESS, 2);
}

/* XInputGetCapabilities(dwUserIndex, dwFlags, pCapabilities) [3] */
static void xi_XInputGetCapabilities(X86Ctx *ctx) {
    uint32_t user_idx = vm_arg(ctx, 0);
    uint32_t caps_va  = vm_arg(ctx, 2);

    if (!caps_va) {
        vm_ret_stdcall(ctx, W32_ERROR_INVALID_PARAMETER, 3);
        return;
    }
    if (user_idx != 0u) {
        vm_ret_stdcall(ctx, XI_ERROR_DEVICE_NOT_CONNECTED, 3);
        return;
    }

    /* Exact 20-byte XINPUT_CAPABILITIES layout */
    vm_w8 (caps_va + 0u,  1u);        /* Type = XINPUT_DEVTYPE_GAMEPAD */
    vm_w8 (caps_va + 1u,  1u);        /* SubType = XINPUT_DEVSUBTYPE_GAMEPAD */
    vm_w16(caps_va + 2u,  0u);        /* Flags = 0 */
    vm_w16(caps_va + 4u,  0xF3FFu);   /* Gamepad.wButtons (all standard buttons) */
    vm_w8 (caps_va + 6u,  0xFFu);     /* Gamepad.bLeftTrigger */
    vm_w8 (caps_va + 7u,  0xFFu);     /* Gamepad.bRightTrigger */
    vm_w16(caps_va + 8u,  0xFFC0u);   /* Gamepad.sThumbLX */
    vm_w16(caps_va + 10u, 0xFFC0u);   /* Gamepad.sThumbLY */
    vm_w16(caps_va + 12u, 0xFFC0u);   /* Gamepad.sThumbRX */
    vm_w16(caps_va + 14u, 0xFFC0u);   /* Gamepad.sThumbRY */
    vm_w16(caps_va + 16u, 0xFF00u);   /* Vibration.wLeftMotorSpeed */
    vm_w16(caps_va + 18u, 0xFF00u);   /* Vibration.wRightMotorSpeed */

    vm_ret_stdcall(ctx, XI_ERROR_SUCCESS, 3);
}

/* XInputEnable(BOOL enable) [1] */
static void xi_XInputEnable(X86Ctx *ctx) {
    uint32_t enable = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_input_lock);
    g_xinput_enabled = enable ? 1 : 0;
    if (!g_xinput_enabled) {
        for (int i = 0; i < MAX_SDL_PADS; i++) {
            if (g_sdl_pads[i].ctrl && SDL_GameControllerGetAttached(g_sdl_pads[i].ctrl)) {
                SDL_GameControllerRumble(g_sdl_pads[i].ctrl, 0u, 0u, 0u);
            }
        }
    }
    pthread_mutex_unlock(&g_input_lock);
    vm_ret_stdcall(ctx, 0u, 1);
}

/* ============================================================================
 * dinput8.dll COM implementation (IDirectInput8A & IDirectInputDevice8A)
 * ============================================================================ */

static void fill_device_instance_a(uint32_t va, DIDevKind kind) {
    memset(vm_ptr(va), 0, 580);
    vm_w32(va + 0u, 580u); /* dwSize */

    const uint8_t *g_inst = kGuidGamepadInst;
    const uint8_t *g_prod = kGuidGamepadProd;
    uint32_t dev_type = DI8DEVTYPE_GAMEPAD_FULL;
    const char *inst_name = "Controller (XBOX 360 For Windows)";
    const char *prod_name = "Controller (XBOX 360 For Windows)";
    uint16_t usage = 0x0005u;

    if (kind == DI_KIND_KEYBOARD) {
        g_inst = kGuidSysKeyboard;
        g_prod = kGuidSysKeyboard;
        dev_type = DI8DEVTYPE_KEYBOARD_FULL;
        inst_name = "Keyboard";
        prod_name = "Keyboard";
        usage = 0x0006u;
    } else if (kind == DI_KIND_MOUSE) {
        g_inst = kGuidSysMouse;
        g_prod = kGuidSysMouse;
        dev_type = DI8DEVTYPE_MOUSE_FULL;
        inst_name = "Mouse";
        prod_name = "Mouse";
        usage = 0x0002u;
    }

    memcpy(vm_ptr(va + 4u),  g_inst, 16);
    memcpy(vm_ptr(va + 20u), g_prod, 16);
    vm_w32(va + 36u, dev_type);
    snprintf((char *)vm_ptr(va + 40u),  260, "%s", inst_name);
    snprintf((char *)vm_ptr(va + 300u), 260, "%s", prod_name);
    vm_w16(va + 576u, 0x0001u); /* wUsagePage = Generic Desktop */
    vm_w16(va + 578u, usage);   /* wUsage */
}

static void fill_object_instance_a(uint32_t va, uint32_t req_size,
                                   const uint8_t *guid, uint32_t ofs,
                                   uint32_t type, const char *name) {
    uint32_t sz = (req_size == 292u || req_size == 316u) ? req_size : 316u;
    memset(vm_ptr(va), 0, sz);
    vm_w32(va + 0u, sz);
    memcpy(vm_ptr(va + 4u), guid, 16);
    vm_w32(va + 20u, ofs);
    vm_w32(va + 24u, type);
    vm_w32(va + 28u, 0u);
    snprintf((char *)vm_ptr(va + 32u), 260, "%s", name ? name : "");
    if (sz >= 316u) {
        vm_w16(va + 304u, 0x0001u);
    }
}

static DIDevState *get_didev_state(uint32_t this_va) {
    if (!this_va) return NULL;
    uint32_t idx = vm_r32(this_va + 4u);
    if (idx >= MAX_DI_DEVICES || !g_di_devs[idx].used) return NULL;
    return &g_di_devs[idx];
}

static uint32_t alloc_didev_object(DIDevKind kind) {
    pthread_mutex_lock(&g_input_lock);
    int slot = -1;
    for (int i = 0; i < MAX_DI_DEVICES; i++) {
        if (!g_di_devs[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_input_lock);
        return 0u;
    }

    DIDevState *d = &g_di_devs[slot];
    memset(d, 0, sizeof(*d));
    d->used        = true;
    d->kind        = kind;
    d->acquired    = 0;
    d->axis_mode   = (kind == DI_KIND_MOUSE) ? DIPROPAXISMODE_REL : DIPROPAXISMODE_ABS;
    d->axis_min    = 0;
    d->axis_max    = 65535;
    d->deadzone    = 0u;
    d->saturation  = 10000u;
    d->buffer_size = 0u;
    pthread_mutex_unlock(&g_input_lock);

    uint32_t obj = com_alloc_object(g_didev8_vtable, 8u);
    if (!obj) {
        pthread_mutex_lock(&g_input_lock);
        g_di_devs[slot].used = false;
        pthread_mutex_unlock(&g_input_lock);
        return 0u;
    }
    vm_w32(obj + 4u, (uint32_t)slot);
    vm_w32(obj + 8u, 1u); /* refcount */
    return obj;
}

/* ---- IDirectInputDevice8A COM methods (32 slots) ---- */

/* 0: QueryInterface(this, riid, ppvObj) [3] */
static void didev_QueryInterface(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t ppv     = vm_arg(ctx, 2);
    if (!ppv) {
        vm_ret_stdcall(ctx, W32_E_POINTER, 3);
        return;
    }
    uint32_t rc = vm_r32(this_va + 8u) + 1u;
    vm_w32(this_va + 8u, rc);
    vm_w32(ppv, this_va);
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 1: AddRef(this) [1] */
static void didev_AddRef(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t rc = vm_r32(this_va + 8u) + 1u;
    vm_w32(this_va + 8u, rc);
    vm_ret_stdcall(ctx, rc, 1);
}

/* 2: Release(this) [1] */
static void didev_Release(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t rc = vm_r32(this_va + 8u);
    if (rc > 0u) rc--;
    vm_w32(this_va + 8u, rc);
    if (rc == 0u) {
        uint32_t idx = vm_r32(this_va + 4u);
        if (idx < MAX_DI_DEVICES) {
            pthread_mutex_lock(&g_input_lock);
            g_di_devs[idx].used = false;
            pthread_mutex_unlock(&g_input_lock);
        }
    }
    vm_ret_stdcall(ctx, rc, 1);
}

/* 3: GetCapabilities(this, lpDIDevCaps) [2] */
static void didev_GetCapabilities(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t caps_va = vm_arg(ctx, 1);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !caps_va) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 2);
        return;
    }

    uint32_t sz = vm_r32(caps_va + 0u);
    if (sz != 24u && sz != 44u) sz = 44u;
    memset(vm_ptr(caps_va), 0, sz);
    vm_w32(caps_va + 0u, sz);
    vm_w32(caps_va + 4u, DIDC_ATTACHED);

    if (d->kind == DI_KIND_KEYBOARD) {
        vm_w32(caps_va + 8u,  DI8DEVTYPE_KEYBOARD_FULL);
        vm_w32(caps_va + 12u, 0u);
        vm_w32(caps_va + 16u, 128u);
        vm_w32(caps_va + 20u, 0u);
    } else if (d->kind == DI_KIND_MOUSE) {
        vm_w32(caps_va + 8u,  DI8DEVTYPE_MOUSE_FULL);
        vm_w32(caps_va + 12u, 3u);
        vm_w32(caps_va + 16u, 4u);
        vm_w32(caps_va + 20u, 0u);
    } else {
        vm_w32(caps_va + 8u,  DI8DEVTYPE_GAMEPAD_FULL);
        vm_w32(caps_va + 12u, 6u);
        vm_w32(caps_va + 16u, 12u);
        vm_w32(caps_va + 20u, 1u);
    }
    if (sz >= 44u) {
        vm_w32(caps_va + 32u, 1u); /* dwFirmwareRevision */
        vm_w32(caps_va + 36u, 1u); /* dwHardwareRevision */
    }
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 4: EnumObjects(this, lpCallback, pvRef, dwFlags) [4] */
static void didev_EnumObjects(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t cb_va   = vm_arg(ctx, 1);
    uint32_t pvref   = vm_arg(ctx, 2);
    uint32_t flags   = vm_arg(ctx, 3);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !cb_va) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 4);
        return;
    }

    uint32_t saved_esp = ctx->esp;
    uint32_t oi_va = (ctx->esp - 336u) & ~15u;
    ctx->esp = oi_va;

    bool want_all  = (flags == DIDFT_ALL);
    bool want_axis = want_all || ((flags & DIDFT_AXIS) != 0u);
    bool want_btn  = want_all || ((flags & DIDFT_BUTTON) != 0u);
    bool want_pov  = want_all || ((flags & DIDFT_POV) != 0u);

    if (d->kind == DI_KIND_GAMEPAD) {
        typedef struct AxisDesc { const uint8_t *guid; uint32_t ofs; const char *name; } AxisDesc;
        static const AxisDesc axes[6] = {
            { kGuidXAxis,  0u,  "X Axis"  },
            { kGuidYAxis,  4u,  "Y Axis"  },
            { kGuidZAxis,  8u,  "Z Axis"  },
            { kGuidRxAxis, 12u, "X Rotation" },
            { kGuidRyAxis, 16u, "Y Rotation" },
            { kGuidRzAxis, 20u, "Z Rotation" },
        };
        if (want_axis) {
            for (uint32_t i = 0; i < 6u; i++) {
                fill_object_instance_a(oi_va, 316u, axes[i].guid, axes[i].ofs,
                                       DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(i), axes[i].name);
                uint32_t args[2] = { oi_va, pvref };
                if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
            }
        }
        if (want_pov) {
            fill_object_instance_a(oi_va, 316u, kGuidPOV, 32u,
                                   DIDFT_POV | DIDFT_MAKEINSTANCE(0), "Hat Switch");
            uint32_t args[2] = { oi_va, pvref };
            if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
        }
        if (want_btn) {
            for (uint32_t i = 0; i < 12u; i++) {
                char bname[32];
                snprintf(bname, sizeof(bname), "Button %u", i);
                fill_object_instance_a(oi_va, 316u, kGuidButton, 48u + i,
                                       DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(i), bname);
                uint32_t args[2] = { oi_va, pvref };
                if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
            }
        }
    } else if (d->kind == DI_KIND_MOUSE) {
        if (want_axis) {
            const uint8_t *mguids[3] = { kGuidXAxis, kGuidYAxis, kGuidZAxis };
            const char    *mnames[3] = { "X-axis", "Y-axis", "Wheel" };
            for (uint32_t i = 0; i < 3u; i++) {
                fill_object_instance_a(oi_va, 316u, mguids[i], i * 4u,
                                       DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(i), mnames[i]);
                uint32_t args[2] = { oi_va, pvref };
                if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
            }
        }
        if (want_btn) {
            for (uint32_t i = 0; i < 4u; i++) {
                char bname[32];
                snprintf(bname, sizeof(bname), "Button %u", i);
                fill_object_instance_a(oi_va, 316u, kGuidButton, 12u + i,
                                       DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(i), bname);
                uint32_t args[2] = { oi_va, pvref };
                if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
            }
        }
    } else if (d->kind == DI_KIND_KEYBOARD) {
        if (want_btn) {
            for (uint32_t k = 1u; k <= 0x58u; k++) {
                char kname[32];
                snprintf(kname, sizeof(kname), "Key 0x%02x", k);
                fill_object_instance_a(oi_va, 316u, kGuidKey, k,
                                       DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(k), kname);
                uint32_t args[2] = { oi_va, pvref };
                if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
            }
        }
    }

done:
    ctx->esp = saved_esp;
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 5: GetProperty(this, rguidProp, pdiph) [3] */
static void didev_GetProperty(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t prop    = vm_arg(ctx, 1);
    uint32_t pdiph   = vm_arg(ctx, 2);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !pdiph) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 3);
        return;
    }

    uint32_t dwSize = vm_r32(pdiph + 0u);
    pthread_mutex_lock(&g_input_lock);
    uint32_t buf_sz  = d->buffer_size;
    uint32_t ax_mode = d->axis_mode;
    int32_t  ax_min  = d->axis_min;
    int32_t  ax_max  = d->axis_max;
    uint32_t dz      = d->deadzone;
    uint32_t sat     = d->saturation;
    DIDevKind kind   = d->kind;
    pthread_mutex_unlock(&g_input_lock);

    switch (prop) {
        case DIPROP_BUFFERSIZE:
            if (dwSize >= 20u) vm_w32(pdiph + 16u, buf_sz);
            break;
        case DIPROP_AXISMODE:
            if (dwSize >= 20u) vm_w32(pdiph + 16u, ax_mode);
            break;
        case DIPROP_GRANULARITY:
            if (dwSize >= 20u) vm_w32(pdiph + 16u, 1u);
            break;
        case DIPROP_RANGE:
            if (dwSize >= 24u) {
                vm_w32(pdiph + 16u, (uint32_t)ax_min);
                vm_w32(pdiph + 20u, (uint32_t)ax_max);
            }
            break;
        case DIPROP_DEADZONE:
            if (dwSize >= 20u) vm_w32(pdiph + 16u, dz);
            break;
        case DIPROP_SATURATION:
            if (dwSize >= 20u) vm_w32(pdiph + 16u, sat);
            break;
        case DIPROP_VIDPID:
            if (dwSize >= 20u) {
                vm_w32(pdiph + 16u, (kind == DI_KIND_GAMEPAD) ? 0x028E045Eu : 0u);
            }
            break;
        case DIPROP_INSTANCENAME:
        case DIPROP_PRODUCTNAME:
            if (dwSize >= 18u) {
                const char *nm = (kind == DI_KIND_KEYBOARD) ? "Keyboard" :
                                 (kind == DI_KIND_MOUSE)    ? "Mouse" :
                                 "Controller (XBOX 360 For Windows)";
                w32_write_wstr(pdiph + 16u, (dwSize - 16u) / 2u, nm);
            }
            break;
        default:
            break;
    }
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 6: SetProperty(this, rguidProp, pdiph) [3] */
static void didev_SetProperty(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t prop    = vm_arg(ctx, 1);
    uint32_t pdiph   = vm_arg(ctx, 2);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !pdiph) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 3);
        return;
    }

    uint32_t dwSize = vm_r32(pdiph + 0u);
    pthread_mutex_lock(&g_input_lock);
    switch (prop) {
        case DIPROP_BUFFERSIZE:
            if (dwSize >= 20u) d->buffer_size = vm_r32(pdiph + 16u);
            break;
        case DIPROP_AXISMODE:
            if (dwSize >= 20u) d->axis_mode = vm_r32(pdiph + 16u);
            break;
        case DIPROP_RANGE:
            if (dwSize >= 24u) {
                d->axis_min = (int32_t)vm_r32(pdiph + 16u);
                d->axis_max = (int32_t)vm_r32(pdiph + 20u);
            }
            break;
        case DIPROP_DEADZONE:
            if (dwSize >= 20u) d->deadzone = vm_r32(pdiph + 16u);
            break;
        case DIPROP_SATURATION:
            if (dwSize >= 20u) d->saturation = vm_r32(pdiph + 16u);
            break;
        default:
            break;
    }
    pthread_mutex_unlock(&g_input_lock);
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 7: Acquire(this) [1] */
static void didev_Acquire(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    DIDevState *d = get_didev_state(this_va);
    if (d) d->acquired = 1;
    vm_ret_stdcall(ctx, DI_OK, 1);
}

/* 8: Unacquire(this) [1] */
static void didev_Unacquire(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    DIDevState *d = get_didev_state(this_va);
    if (d) d->acquired = 0;
    vm_ret_stdcall(ctx, DI_OK, 1);
}

/* 9: GetDeviceState(this, cbData, lpvData) [3] */
static void didev_GetDeviceState(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t cb_data = vm_arg(ctx, 1);
    uint32_t dst_va  = vm_arg(ctx, 2);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !dst_va || cb_data == 0u) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 3);
        return;
    }

    uint8_t *dst = (uint8_t *)vm_ptr(dst_va);
    memset(dst, 0, cb_data);

    if (d->kind == DI_KIND_KEYBOARD) {
        uint32_t n = (cb_data < 256u) ? cb_data : 256u;
        pthread_mutex_lock(&g_input_lock);
        memcpy(dst, g_dik_state, n);
        pthread_mutex_unlock(&g_input_lock);

        /* Also mirror programmatic key events stored in user32 key state */
        static const struct { uint8_t vk; uint8_t dik; } vk_dik[] = {
            { 0x1Bu, 0x01u }, { '1', 0x02u }, { '2', 0x03u }, { '3', 0x04u },
            { '4', 0x05u }, { '5', 0x06u }, { '6', 0x07u }, { '7', 0x08u },
            { '8', 0x09u }, { '9', 0x0Au }, { '0', 0x0Bu }, { 0x08u, 0x0Eu },
            { 0x09u, 0x0Fu }, { 'Q', 0x10u }, { 'W', 0x11u }, { 'E', 0x12u },
            { 'R', 0x13u }, { 'T', 0x14u }, { 'Y', 0x15u }, { 'U', 0x16u },
            { 'I', 0x17u }, { 'O', 0x18u }, { 'P', 0x19u }, { 0x0Du, 0x1Cu },
            { 'A', 0x1Eu }, { 'S', 0x1Fu }, { 'D', 0x20u }, { 'F', 0x21u },
            { 'G', 0x22u }, { 'H', 0x23u }, { 'J', 0x24u }, { 'K', 0x25u },
            { 'L', 0x26u }, { 'Z', 0x2Cu }, { 'X', 0x2Du }, { 'C', 0x2Eu },
            { 'V', 0x2Fu }, { 'B', 0x30u }, { 'N', 0x31u }, { 'M', 0x32u },
            { 0x20u, 0x39u }, { 0xA0u, 0x2Au }, { 0xA1u, 0x36u },
            { 0xA2u, 0x1Du }, { 0xA3u, 0x9Du }, { 0xA4u, 0x38u }, { 0xA5u, 0xB8u },
            { 0x26u, 0xC8u }, { 0x28u, 0xD0u }, { 0x25u, 0xCBu }, { 0x27u, 0xCDu },
        };
        for (size_t i = 0; i < sizeof(vk_dik) / sizeof(vk_dik[0]); i++) {
            if (vk_dik[i].dik < n && w32_user_get_key_state(vk_dik[i].vk)) {
                dst[vk_dik[i].dik] = 0x80u;
            }
        }
    } else if (d->kind == DI_KIND_MOUSE) {
        int32_t mx, my, mz;
        uint8_t btns[8];
        pthread_mutex_lock(&g_input_lock);
        if (d->axis_mode == DIPROPAXISMODE_REL) {
            mx = g_mouse_dx;
            my = g_mouse_dy;
            mz = g_mouse_dz;
            g_mouse_dx = 0;
            g_mouse_dy = 0;
            g_mouse_dz = 0;
        } else {
            mx = g_mouse_abs_x;
            my = g_mouse_abs_y;
            mz = g_mouse_dz;
            g_mouse_dz = 0;
        }
        memcpy(btns, g_mouse_btns, sizeof(btns));
        pthread_mutex_unlock(&g_input_lock);

        if (cb_data >= 16u) {
            vm_w32(dst_va + 0u, (uint32_t)mx);
            vm_w32(dst_va + 4u, (uint32_t)my);
            vm_w32(dst_va + 8u, (uint32_t)mz);
            uint32_t nb = (cb_data >= 20u) ? 8u : 4u;
            memcpy(dst + 12u, btns, nb);
        }
    } else if (d->kind == DI_KIND_GAMEPAD) {
        /* All gamepads (touch virtual pad & physical SDL2 controllers) are served
         * exclusively through XInput 1.3; report neutral state on DirectInput so
         * the game never double-binds the same controller to Player 1 and Player 2. */
        int32_t ax_min, ax_max;
        pthread_mutex_lock(&g_input_lock);
        ax_min = d->axis_min;
        ax_max = d->axis_max;
        pthread_mutex_unlock(&g_input_lock);
        if (cb_data >= 80u) {
            int32_t mid = scale_axis_to_range(0, ax_min, ax_max);
            vm_w32(dst_va + 0u,  (uint32_t)mid);
            vm_w32(dst_va + 4u,  (uint32_t)mid);
            vm_w32(dst_va + 8u,  (uint32_t)mid);
            vm_w32(dst_va + 12u, (uint32_t)mid);
            vm_w32(dst_va + 16u, (uint32_t)mid);
            vm_w32(dst_va + 20u, (uint32_t)mid);
            vm_w32(dst_va + 32u, 0xFFFFFFFFu);
            vm_w32(dst_va + 36u, 0xFFFFFFFFu);
            vm_w32(dst_va + 40u, 0xFFFFFFFFu);
            vm_w32(dst_va + 44u, 0xFFFFFFFFu);
        }
    }

    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 10: GetDeviceData(this, cbObjectData, rgdod, pdwInOut, dwFlags) [5] */
static void didev_GetDeviceData(X86Ctx *ctx) {
    uint32_t pdw_inout = vm_arg(ctx, 3);
    if (pdw_inout) vm_w32(pdw_inout, 0u);
    vm_ret_stdcall(ctx, DI_OK, 5);
}

/* 11: SetDataFormat(this, lpdf) [2] */
static void didev_SetDataFormat(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 12: SetEventNotification(this, hEvent) [2] */
static void didev_SetEventNotification(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 13: SetCooperativeLevel(this, hwnd, dwFlags) [3] */
static void didev_SetCooperativeLevel(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    DIDevState *d = get_didev_state(this_va);
    if (d) {
        d->coop_hwnd  = vm_arg(ctx, 1);
        d->coop_flags = vm_arg(ctx, 2);
    }
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 14: GetObjectInfo(this, pdidoi, dwObj, dwHow) [4] */
static void didev_GetObjectInfo(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t oi_va   = vm_arg(ctx, 1);
    uint32_t dw_obj  = vm_arg(ctx, 2);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !oi_va) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 4);
        return;
    }

    uint32_t req_sz = vm_r32(oi_va + 0u);
    char label[32];
    if (d->kind == DI_KIND_KEYBOARD) {
        snprintf(label, sizeof(label), "Key 0x%02x", dw_obj & 0xFFu);
        fill_object_instance_a(oi_va, req_sz, kGuidKey, dw_obj & 0xFFu,
                               DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(dw_obj & 0xFFu), label);
    } else if (d->kind == DI_KIND_MOUSE) {
        snprintf(label, sizeof(label), "Mouse %u", dw_obj);
        fill_object_instance_a(oi_va, req_sz, kGuidButton, dw_obj,
                               DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(dw_obj), label);
    } else {
        snprintf(label, sizeof(label), "Control %u", dw_obj);
        fill_object_instance_a(oi_va, req_sz, kGuidButton, dw_obj,
                               DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(dw_obj), label);
    }
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 15: GetDeviceInfo(this, pdidi) [2] */
static void didev_GetDeviceInfo(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t di_va   = vm_arg(ctx, 1);
    DIDevState *d = get_didev_state(this_va);
    if (!d || !di_va) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 2);
        return;
    }
    fill_device_instance_a(di_va, d->kind);
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 16: RunControlPanel(this, hwndOwner, dwFlags) [3] */
static void didev_RunControlPanel(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 17: Initialize(this, hinst, dwVersion, rguid) [4] */
static void didev_Initialize(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 18: CreateEffect(this, rguid, lpeff, ppdeff, punkOuter) [5] */
static void didev_CreateEffect(X86Ctx *ctx) {
    uint32_t ppdeff = vm_arg(ctx, 3);
    if (ppdeff) vm_w32(ppdeff, 0u);
    vm_ret_stdcall(ctx, DIERR_UNSUPPORTED, 5);
}

/* 19: EnumEffects(this, lpCallback, pvRef, dwEffType) [4] */
static void didev_EnumEffects(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 20: GetEffectInfo(this, pdei, rguid) [3] */
static void didev_GetEffectInfo(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DIERR_UNSUPPORTED, 3);
}

/* 21: GetForceFeedbackState(this, pdwOut) [2] */
static void didev_GetForceFeedbackState(X86Ctx *ctx) {
    uint32_t pout = vm_arg(ctx, 1);
    if (pout) vm_w32(pout, 0u);
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 22: SendForceFeedbackCommand(this, dwFlags) [2] */
static void didev_SendForceFeedbackCommand(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 23: EnumCreatedEffectObjects(this, lpCallback, pvRef, fl) [4] */
static void didev_EnumCreatedEffectObjects(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 24: Escape(this, pesc) [2] */
static void didev_Escape(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DIERR_UNSUPPORTED, 2);
}

/* 25: Poll(this) [1] */
static void didev_Poll(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 1);
}

/* 26: SendDeviceData(this, cbObjectData, rgdod, pdwInOut, fl) [5] */
static void didev_SendDeviceData(X86Ctx *ctx) {
    uint32_t pdw_inout = vm_arg(ctx, 3);
    if (pdw_inout) vm_w32(pdw_inout, 0u);
    vm_ret_stdcall(ctx, DI_OK, 5);
}

/* 27: EnumEffectsInFile(this, lpszFileName, pec, pvRef, dwFlags) [5] */
static void didev_EnumEffectsInFile(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 5);
}

/* 28: WriteEffectToFile(this, lpszFileName, dwEntries, rgDiFileEft, dwFlags) [5] */
static void didev_WriteEffectToFile(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DIERR_UNSUPPORTED, 5);
}

/* 29: BuildActionMap(this, lpdiaf, lpszUserName, dwFlags) [4] */
static void didev_BuildActionMap(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 30: SetActionMap(this, lpdiActionFormat, lptszUserName, dwFlags) [4] */
static void didev_SetActionMap(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 31: GetImageInfo(this, lpdiDevImageInfoHeader) [2] */
static void didev_GetImageInfo(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DIERR_UNSUPPORTED, 2);
}

/* ---- IDirectInput8A COM methods (11 slots) ---- */

/* 0: QueryInterface(this, riid, ppvObj) [3] */
static void di8_QueryInterface(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t ppv     = vm_arg(ctx, 2);
    if (!ppv) {
        vm_ret_stdcall(ctx, W32_E_POINTER, 3);
        return;
    }
    uint32_t rc = vm_r32(this_va + 4u) + 1u;
    vm_w32(this_va + 4u, rc);
    vm_w32(ppv, this_va);
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 1: AddRef(this) [1] */
static void di8_AddRef(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t rc = vm_r32(this_va + 4u) + 1u;
    vm_w32(this_va + 4u, rc);
    vm_ret_stdcall(ctx, rc, 1);
}

/* 2: Release(this) [1] */
static void di8_Release(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t rc = vm_r32(this_va + 4u);
    if (rc > 0u) rc--;
    vm_w32(this_va + 4u, rc);
    vm_ret_stdcall(ctx, rc, 1);
}

/* 3: CreateDevice(this, rguid, lplpDirectInputDevice, pUnkOuter) [4] */
static void di8_CreateDevice(X86Ctx *ctx) {
    uint32_t rguid_va = vm_arg(ctx, 1);
    uint32_t out_va   = vm_arg(ctx, 2);
    if (!rguid_va || !out_va) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 4);
        return;
    }

    const uint8_t *g = (const uint8_t *)vm_ptr(rguid_va);
    DIDevKind kind = DI_KIND_GAMEPAD;
    if (memcmp(g, kGuidSysKeyboard, 16) == 0) {
        kind = DI_KIND_KEYBOARD;
    } else if (memcmp(g, kGuidSysMouse, 16) == 0) {
        kind = DI_KIND_MOUSE;
    }

    uint32_t dev_obj = alloc_didev_object(kind);
    if (!dev_obj) {
        vm_w32(out_va, 0u);
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 4);
        return;
    }

    vm_w32(out_va, dev_obj);
    VM_LOG("[dinput8] CreateDevice kind=%d -> 0x%08x", (int)kind, dev_obj);
    vm_ret_stdcall(ctx, DI_OK, 4);
}

/* 4: EnumDevices(this, dwDevType, lpCallback, pvRef, dwFlags) [5] */
static void di8_EnumDevices(X86Ctx *ctx) {
    uint32_t dev_type = vm_arg(ctx, 1);
    uint32_t cb_va    = vm_arg(ctx, 2);
    uint32_t pvref    = vm_arg(ctx, 3);
    if (!cb_va) {
        vm_ret_stdcall(ctx, DIERR_INVALIDPARAM, 5);
        return;
    }

    uint32_t filter = dev_type & 0xFFu;
    bool enum_kb  = (filter == DI8DEVCLASS_ALL || filter == DI8DEVCLASS_DEVICE ||
                     filter == DI8DEVCLASS_KEYBOARD || filter == DI8DEVTYPE_KEYBOARD);
    bool enum_ms  = (filter == DI8DEVCLASS_ALL || filter == DI8DEVCLASS_DEVICE ||
                     filter == DI8DEVCLASS_POINTER || filter == DI8DEVTYPE_MOUSE);
    /* Do not enumerate a DirectInput gamepad: XInput 1.3 already exposes the
     * active virtual/physical controller as Player 1, and exposing it a second
     * time via DirectInput causes LEGO games to bind both P1 and P2 to it. */
    (void)DI8DEVCLASS_GAMECTRL;

    uint32_t saved_esp = ctx->esp;
    uint32_t di_va = (ctx->esp - 608u) & ~15u;
    ctx->esp = di_va;

    if (enum_kb) {
        fill_device_instance_a(di_va, DI_KIND_KEYBOARD);
        uint32_t args[2] = { di_va, pvref };
        if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
    }
    if (enum_ms) {
        fill_device_instance_a(di_va, DI_KIND_MOUSE);
        uint32_t args[2] = { di_va, pvref };
        if (vm_call_guest(ctx, cb_va, 2, args) == 0u) goto done;
    }

done:
    ctx->esp = saved_esp;
    vm_ret_stdcall(ctx, DI_OK, 5);
}

/* 5: GetDeviceStatus(this, rguidInstance) [2] */
static void di8_GetDeviceStatus(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 2);
}

/* 6: RunControlPanel(this, hwndOwner, dwFlags) [3] */
static void di8_RunControlPanel(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 7: Initialize(this, hinst, dwVersion) [3] */
static void di8_Initialize(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 3);
}

/* 8: FindDevice(this, rguidClass, ptszName, pguidInstance) [4] */
static void di8_FindDevice(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DIERR_OBJECTNOTFOUND, 4);
}

/* 9: EnumDevicesBySemantics(this, ptszUserName, lpdiActionFormat, lpCallback, pvRef, dwFlags) [6] */
static void di8_EnumDevicesBySemantics(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 6);
}

/* 10: ConfigureDevices(this, lpdiCallback, lpdiCDParams, dwFlags, pvRefData) [5] */
static void di8_ConfigureDevices(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DI_OK, 5);
}

static void ensure_dinput_vtables(void) {
    pthread_mutex_lock(&g_input_lock);
    if (!g_di8_vtable) {
        HostThunkFn di8_methods[11] = {
            di8_QueryInterface,
            di8_AddRef,
            di8_Release,
            di8_CreateDevice,
            di8_EnumDevices,
            di8_GetDeviceStatus,
            di8_RunControlPanel,
            di8_Initialize,
            di8_FindDevice,
            di8_EnumDevicesBySemantics,
            di8_ConfigureDevices,
        };
        g_di8_vtable = com_alloc_vtable(11, di8_methods, "IDirectInput8A");
    }
    if (!g_didev8_vtable) {
        HostThunkFn didev_methods[32] = {
            didev_QueryInterface,
            didev_AddRef,
            didev_Release,
            didev_GetCapabilities,
            didev_EnumObjects,
            didev_GetProperty,
            didev_SetProperty,
            didev_Acquire,
            didev_Unacquire,
            didev_GetDeviceState,
            didev_GetDeviceData,
            didev_SetDataFormat,
            didev_SetEventNotification,
            didev_SetCooperativeLevel,
            didev_GetObjectInfo,
            didev_GetDeviceInfo,
            didev_RunControlPanel,
            didev_Initialize,
            didev_CreateEffect,
            didev_EnumEffects,
            didev_GetEffectInfo,
            didev_GetForceFeedbackState,
            didev_SendForceFeedbackCommand,
            didev_EnumCreatedEffectObjects,
            didev_Escape,
            didev_Poll,
            didev_SendDeviceData,
            didev_EnumEffectsInFile,
            didev_WriteEffectToFile,
            didev_BuildActionMap,
            didev_SetActionMap,
            didev_GetImageInfo,
        };
        g_didev8_vtable = com_alloc_vtable(32, didev_methods, "IDirectInputDevice8A");
    }
    pthread_mutex_unlock(&g_input_lock);
}

/* DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter) [5] */
static void di8_DirectInput8Create(X86Ctx *ctx) {
    uint32_t ppv_out = vm_arg(ctx, 3);
    if (!ppv_out) {
        vm_ret_stdcall(ctx, W32_E_POINTER, 5);
        return;
    }

    ensure_dinput_vtables();
    uint32_t obj = com_alloc_object(g_di8_vtable, 4u);
    if (!obj) {
        vm_w32(ppv_out, 0u);
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 5);
        return;
    }
    vm_w32(obj + 4u, 1u); /* refcount */
    vm_w32(ppv_out, obj);
    VM_LOG("[dinput8] DirectInput8Create -> 0x%08x", obj);
    vm_ret_stdcall(ctx, W32_S_OK, 5);
}

/* ---- Export table & subsystem init ---- */
static const Win32Export g_input_exports[] = {
    /* xinput1_3.dll (ordinals + named aliases) */
    { "xinput1_3.dll", "ord_2",                 xi_XInputGetState },
    { "xinput1_3.dll", "ord_3",                 xi_XInputSetState },
    { "xinput1_3.dll", "ord_4",                 xi_XInputGetCapabilities },
    { "xinput1_3.dll", "ord_5",                 xi_XInputEnable },
    { "xinput1_3.dll", "XInputGetState",        xi_XInputGetState },
    { "xinput1_3.dll", "XInputSetState",        xi_XInputSetState },
    { "xinput1_3.dll", "XInputGetCapabilities", xi_XInputGetCapabilities },
    { "xinput1_3.dll", "XInputEnable",          xi_XInputEnable },

    /* dinput8.dll */
    { "dinput8.dll",   "DirectInput8Create",    di8_DirectInput8Create },

    { NULL, NULL, NULL }
};

void win32_init_input(void) {
    win32_register_exports(g_input_exports);
}
