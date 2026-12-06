/*
 * Clean-room Win32 user32.dll implementation & window/event state bridge.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- Win32 user32 message & constant definitions ---- */
#define WM_CREATE            0x0001u
#define WM_DESTROY           0x0002u
#define WM_SIZE              0x0005u
#define WM_ACTIVATE          0x0006u
#define WM_SETTEXT           0x000Cu
#define WM_GETTEXT           0x000Du
#define WM_GETTEXTLENGTH     0x000Eu
#define WM_CLOSE             0x0010u
#define WM_QUERYENDSESSION   0x0011u
#define WM_QUIT              0x0012u
#define WM_ERASEBKGND        0x0014u
#define WM_ACTIVATEAPP       0x001Cu
#define WM_NCCREATE          0x0081u
#define WM_NCDESTROY         0x0082u
#define WM_NCCALCSIZE        0x0083u
#define WM_NCHITTEST         0x0084u
#define WM_KEYDOWN           0x0100u
#define WM_KEYUP             0x0101u
#define WM_CHAR              0x0102u
#define WM_SYSCOMMAND        0x0112u

#define SC_CLOSE             0xF060u
#define HTCLIENT             1u

#define WS_BORDER            0x00800000u
#define WS_DLGFRAME          0x00400000u
#define WS_CAPTION           0x00C00000u
#define WS_THICKFRAME        0x00040000u
#define CW_USEDEFAULT_U32    0x80000000u

#define PM_REMOVE            0x0001u

#define SWP_NOSIZE           0x0001u
#define SWP_NOMOVE           0x0002u
#define SWP_SHOWWINDOW       0x0040u
#define SWP_HIDEWINDOW       0x0080u

#define GWL_WNDPROC          (-4)
#define GWL_HINSTANCE        (-6)
#define GWL_HWNDPARENT       (-8)
#define GWL_ID               (-12)
#define GWL_STYLE            (-16)
#define GWL_EXSTYLE          (-20)
#define GWL_USERDATA         (-21)

#define MAPVK_VK_TO_VSC      0u
#define MAPVK_VSC_TO_VK      1u
#define MAPVK_VK_TO_CHAR     2u
#define MAPVK_VSC_TO_VK_EX   3u
#define MAPVK_VK_TO_VSC_EX   4u

#define ENUM_CURRENT_SETTINGS   0xFFFFFFFFu
#define ENUM_REGISTRY_SETTINGS  0xFFFFFFFEu

#define DM_POSITION          0x00000020u
#define DM_BITSPERPEL        0x00040000u
#define DM_PELSWIDTH         0x00080000u
#define DM_PELSHEIGHT        0x00100000u
#define DM_DISPLAYFLAGS      0x00200000u
#define DM_DISPLAYFREQUENCY  0x00400000u

#define IDOK                 1u
#define DEFAULT_CURSOR_H     0x00010010u
#define DEFAULT_ICON_H       0x00010020u
#define PRIMARY_MONITOR_H    0x00010001u

/* ---- Internal window class & window tables ---- */
#define MAX_WND_CLASSES 64
#define MAX_WINDOWS     32
#define MSG_QUEUE_CAP   512
#define WND_EXTRA_MAX   64

typedef struct W32WndClass {
    bool     used;
    uint16_t atom;
    char     name[128];
    uint32_t style;
    uint32_t wndproc_va;
    uint32_t hinstance;
    uint32_t hicon;
    uint32_t hcursor;
    uint32_t hbr_bg;
} W32WndClass;

typedef struct W32Window {
    bool     used;
    uint32_t hwnd;
    uint32_t wndproc_va;
    uint32_t style;
    uint32_t exstyle;
    uint32_t hinstance;
    uint32_t hwnd_parent;
    uint32_t id_or_menu;
    uint32_t userdata;
    uint32_t owner_tid;
    int32_t  x;
    int32_t  y;
    int32_t  w;
    int32_t  h;
    int      visible;
    char     title[256];
    uint8_t  extra[WND_EXTRA_MAX];
} W32Window;

typedef struct W32Msg {
    uint32_t hwnd;
    uint32_t message;
    uint32_t wparam;
    uint32_t lparam;
    uint32_t time;
    int32_t  pt_x;
    int32_t  pt_y;
} W32Msg;

static pthread_mutex_t g_user_lock = PTHREAD_MUTEX_INITIALIZER;

static W32WndClass g_classes[MAX_WND_CLASSES];
static uint16_t    g_next_atom = 0xC001u;

static W32Window   g_windows[MAX_WINDOWS];
static uint32_t    g_next_hwnd = 0x00010001u;
static uint32_t    g_main_hwnd = 0u;
static uint32_t    g_focus_hwnd = 0u;
static uint32_t    g_foreground_hwnd = 0u;
static uint32_t    g_current_cursor = DEFAULT_CURSOR_H;

static int         g_screen_w = 1280;
static int         g_screen_h = 720;
static int         g_focused = 1;

static int         g_mouse_x = 0;
static int         g_mouse_y = 0;
static uint32_t    g_mouse_buttons = 0u;

static uint8_t     g_key_state[256];

static W32Msg      g_msg_queue[MSG_QUEUE_CAP];
static uint32_t    g_msg_head = 0u;
static uint32_t    g_msg_count = 0u;

static int         g_quit_pending = 0;
static int         g_quit_code = 0;

static __thread int g_wndproc_depth = 0;

/* ---- Helpers ---- */
static uint32_t user_tick_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static int ascii_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static W32Window *find_window_locked(uint32_t hwnd) {
    if (!hwnd) return NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_windows[i].used && g_windows[i].hwnd == hwnd) {
            return &g_windows[i];
        }
    }
    return NULL;
}

static W32WndClass *find_class_locked(uint32_t name_or_atom_va) {
    if (!name_or_atom_va) return NULL;
    if (name_or_atom_va <= 0xFFFFu) {
        uint16_t atom = (uint16_t)name_or_atom_va;
        for (int i = 0; i < MAX_WND_CLASSES; i++) {
            if (g_classes[i].used && g_classes[i].atom == atom) {
                return &g_classes[i];
            }
        }
        return NULL;
    }
    const char *name = vm_cstr(name_or_atom_va);
    if (!name) return NULL;
    for (int i = 0; i < MAX_WND_CLASSES; i++) {
        if (g_classes[i].used && ascii_eq_ci(g_classes[i].name, name)) {
            return &g_classes[i];
        }
    }
    return NULL;
}

/* ---- Internal user/SDL bridge functions (win32_internal.h / win32_api.h) ---- */
uint32_t win32_main_hwnd(void) {
    pthread_mutex_lock(&g_user_lock);
    uint32_t h = g_main_hwnd;
    pthread_mutex_unlock(&g_user_lock);
    return h;
}

void w32_user_post_message(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    pthread_mutex_lock(&g_user_lock);
    if (msg == WM_QUIT) {
        g_quit_pending = 1;
        g_quit_code = (int)wparam;
    }
    if (g_msg_count >= MSG_QUEUE_CAP) {
        /* Drop oldest entry when full so fresh input/quit is retained */
        g_msg_head = (g_msg_head + 1u) % MSG_QUEUE_CAP;
        g_msg_count--;
    }
    uint32_t idx = (g_msg_head + g_msg_count) % MSG_QUEUE_CAP;
    g_msg_queue[idx].hwnd    = hwnd;
    g_msg_queue[idx].message = msg;
    g_msg_queue[idx].wparam  = wparam;
    g_msg_queue[idx].lparam  = lparam;
    g_msg_queue[idx].time    = user_tick_ms();
    g_msg_queue[idx].pt_x    = g_mouse_x;
    g_msg_queue[idx].pt_y    = g_mouse_y;
    g_msg_count++;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_set_screen_size(int w, int h) {
    if (w <= 0 || h <= 0) return;
    pthread_mutex_lock(&g_user_lock);
    g_screen_w = w;
    g_screen_h = h;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_get_screen_size(int *out_w, int *out_h) {
    pthread_mutex_lock(&g_user_lock);
    if (out_w) *out_w = g_screen_w;
    if (out_h) *out_h = g_screen_h;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_set_quit(int exit_code) {
    pthread_mutex_lock(&g_user_lock);
    g_quit_pending = 1;
    g_quit_code = exit_code;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_set_focused(int focused) {
    pthread_mutex_lock(&g_user_lock);
    g_focused = focused ? 1 : 0;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_set_mouse_pos(int x, int y, uint32_t buttons) {
    pthread_mutex_lock(&g_user_lock);
    g_mouse_x = x;
    g_mouse_y = y;
    g_mouse_buttons = buttons;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_get_mouse_pos(int *out_x, int *out_y, uint32_t *out_buttons) {
    pthread_mutex_lock(&g_user_lock);
    if (out_x) *out_x = g_mouse_x;
    if (out_y) *out_y = g_mouse_y;
    if (out_buttons) *out_buttons = g_mouse_buttons;
    pthread_mutex_unlock(&g_user_lock);
}

void w32_user_set_key_state(uint8_t vk, int down) {
    pthread_mutex_lock(&g_user_lock);
    if (down) {
        if (!(g_key_state[vk] & 0x80u)) {
            g_key_state[vk] ^= 0x01u; /* toggle bit on transition */
        }
        g_key_state[vk] |= 0x80u;
    } else {
        g_key_state[vk] &= (uint8_t)~0x80u;
    }
    /* Keep generic modifier VKs synchronized with L/R variants */
    if (vk == 0xA0u || vk == 0xA1u) {
        if ((g_key_state[0xA0u] | g_key_state[0xA1u]) & 0x80u)
            g_key_state[0x10u] |= 0x80u;
        else
            g_key_state[0x10u] &= (uint8_t)~0x80u;
    } else if (vk == 0xA2u || vk == 0xA3u) {
        if ((g_key_state[0xA2u] | g_key_state[0xA3u]) & 0x80u)
            g_key_state[0x11u] |= 0x80u;
        else
            g_key_state[0x11u] &= (uint8_t)~0x80u;
    } else if (vk == 0xA4u || vk == 0xA5u) {
        if ((g_key_state[0xA4u] | g_key_state[0xA5u]) & 0x80u)
            g_key_state[0x12u] |= 0x80u;
        else
            g_key_state[0x12u] &= (uint8_t)~0x80u;
    }
    pthread_mutex_unlock(&g_user_lock);
}

int w32_user_get_key_state(uint8_t vk) {
    pthread_mutex_lock(&g_user_lock);
    int down = (g_key_state[vk] & 0x80u) ? 1 : 0;
    pthread_mutex_unlock(&g_user_lock);
    return down;
}

/* ---- VK <-> PC AT Set 1 scan code & US-QWERTY character table ---- */
typedef struct VkScanEntry {
    uint8_t  vk;
    uint16_t sc;      /* low byte = Set 1 scancode, 0xE000 set for extended keys */
    uint8_t  ch;      /* unshifted ASCII (uppercase for letters as MAPVK_VK_TO_CHAR expects) */
} VkScanEntry;

static const VkScanEntry g_vk_scan_table[] = {
    { 0x1Bu, 0x0001u, 0x1Bu }, /* VK_ESCAPE */
    { '1',   0x0002u, '1'   },
    { '2',   0x0003u, '2'   },
    { '3',   0x0004u, '3'   },
    { '4',   0x0005u, '4'   },
    { '5',   0x0006u, '5'   },
    { '6',   0x0007u, '6'   },
    { '7',   0x0008u, '7'   },
    { '8',   0x0009u, '8'   },
    { '9',   0x000Au, '9'   },
    { '0',   0x000Bu, '0'   },
    { 0xBDu, 0x000Cu, '-'   }, /* VK_OEM_MINUS */
    { 0xBBu, 0x000Du, '='   }, /* VK_OEM_PLUS */
    { 0x08u, 0x000Eu, '\b'  }, /* VK_BACK */
    { 0x09u, 0x000Fu, '\t'  }, /* VK_TAB */
    { 'Q',   0x0010u, 'Q'   },
    { 'W',   0x0011u, 'W'   },
    { 'E',   0x0012u, 'E'   },
    { 'R',   0x0013u, 'R'   },
    { 'T',   0x0014u, 'T'   },
    { 'Y',   0x0015u, 'Y'   },
    { 'U',   0x0016u, 'U'   },
    { 'I',   0x0017u, 'I'   },
    { 'O',   0x0018u, 'O'   },
    { 'P',   0x0019u, 'P'   },
    { 0xDBu, 0x001Au, '['   }, /* VK_OEM_4 */
    { 0xDDu, 0x001Bu, ']'   }, /* VK_OEM_6 */
    { 0x0Du, 0x001Cu, '\r'  }, /* VK_RETURN */
    { 0xA2u, 0x001Du, 0     }, /* VK_LCONTROL */
    { 'A',   0x001Eu, 'A'   },
    { 'S',   0x001Fu, 'S'   },
    { 'D',   0x0020u, 'D'   },
    { 'F',   0x0021u, 'F'   },
    { 'G',   0x0022u, 'G'   },
    { 'H',   0x0023u, 'H'   },
    { 'J',   0x0024u, 'J'   },
    { 'K',   0x0025u, 'K'   },
    { 'L',   0x0026u, 'L'   },
    { 0xBAu, 0x0027u, ';'   }, /* VK_OEM_1 */
    { 0xDEu, 0x0028u, '\''  }, /* VK_OEM_7 */
    { 0xC0u, 0x0029u, '`'   }, /* VK_OEM_3 */
    { 0xA0u, 0x002Au, 0     }, /* VK_LSHIFT */
    { 0xDCu, 0x002Bu, '\\'  }, /* VK_OEM_5 */
    { 'Z',   0x002Cu, 'Z'   },
    { 'X',   0x002Du, 'X'   },
    { 'C',   0x002Eu, 'C'   },
    { 'V',   0x002Fu, 'V'   },
    { 'B',   0x0030u, 'B'   },
    { 'N',   0x0031u, 'N'   },
    { 'M',   0x0032u, 'M'   },
    { 0xBCu, 0x0033u, ','   }, /* VK_OEM_COMMA */
    { 0xBEu, 0x0034u, '.'   }, /* VK_OEM_PERIOD */
    { 0xBFu, 0x0035u, '/'   }, /* VK_OEM_2 */
    { 0xA1u, 0x0036u, 0     }, /* VK_RSHIFT */
    { 0x6Au, 0x0037u, '*'   }, /* VK_MULTIPLY */
    { 0xA4u, 0x0038u, 0     }, /* VK_LMENU */
    { 0x20u, 0x0039u, ' '   }, /* VK_SPACE */
    { 0x14u, 0x003Au, 0     }, /* VK_CAPITAL */
    { 0x70u, 0x003Bu, 0     }, /* VK_F1 */
    { 0x71u, 0x003Cu, 0     }, /* VK_F2 */
    { 0x72u, 0x003Du, 0     }, /* VK_F3 */
    { 0x73u, 0x003Eu, 0     }, /* VK_F4 */
    { 0x74u, 0x003Fu, 0     }, /* VK_F5 */
    { 0x75u, 0x0040u, 0     }, /* VK_F6 */
    { 0x76u, 0x0041u, 0     }, /* VK_F7 */
    { 0x77u, 0x0042u, 0     }, /* VK_F8 */
    { 0x78u, 0x0043u, 0     }, /* VK_F9 */
    { 0x79u, 0x0044u, 0     }, /* VK_F10 */
    { 0x90u, 0x0045u, 0     }, /* VK_NUMLOCK */
    { 0x91u, 0x0046u, 0     }, /* VK_SCROLL */
    { 0x67u, 0x0047u, '7'   }, /* VK_NUMPAD7 */
    { 0x68u, 0x0048u, '8'   }, /* VK_NUMPAD8 */
    { 0x69u, 0x0049u, '9'   }, /* VK_NUMPAD9 */
    { 0x6Du, 0x004Au, '-'   }, /* VK_SUBTRACT */
    { 0x64u, 0x004Bu, '4'   }, /* VK_NUMPAD4 */
    { 0x65u, 0x004Cu, '5'   }, /* VK_NUMPAD5 */
    { 0x66u, 0x004Du, '6'   }, /* VK_NUMPAD6 */
    { 0x6Bu, 0x004Eu, '+'   }, /* VK_ADD */
    { 0x61u, 0x004Fu, '1'   }, /* VK_NUMPAD1 */
    { 0x62u, 0x0050u, '2'   }, /* VK_NUMPAD2 */
    { 0x63u, 0x0051u, '3'   }, /* VK_NUMPAD3 */
    { 0x60u, 0x0052u, '0'   }, /* VK_NUMPAD0 */
    { 0x6Eu, 0x0053u, '.'   }, /* VK_DECIMAL */
    { 0xE2u, 0x0056u, '\\'  }, /* VK_OEM_102 */
    { 0x7Au, 0x0057u, 0     }, /* VK_F11 */
    { 0x7Bu, 0x0058u, 0     }, /* VK_F12 */
    /* Extended keys */
    { 0xA3u, 0xE01Du, 0     }, /* VK_RCONTROL */
    { 0x6Fu, 0xE035u, '/'   }, /* VK_DIVIDE */
    { 0x2Cu, 0xE037u, 0     }, /* VK_SNAPSHOT */
    { 0xA5u, 0xE038u, 0     }, /* VK_RMENU */
    { 0x24u, 0xE047u, 0     }, /* VK_HOME */
    { 0x26u, 0xE048u, 0     }, /* VK_UP */
    { 0x21u, 0xE049u, 0     }, /* VK_PRIOR */
    { 0x25u, 0xE04Bu, 0     }, /* VK_LEFT */
    { 0x27u, 0xE04Du, 0     }, /* VK_RIGHT */
    { 0x23u, 0xE04Fu, 0     }, /* VK_END */
    { 0x28u, 0xE050u, 0     }, /* VK_DOWN */
    { 0x22u, 0xE051u, 0     }, /* VK_NEXT */
    { 0x2Du, 0xE052u, 0     }, /* VK_INSERT */
    { 0x2Eu, 0xE053u, 0     }, /* VK_DELETE */
    { 0x5Bu, 0xE05Bu, 0     }, /* VK_LWIN */
    { 0x5Cu, 0xE05Cu, 0     }, /* VK_RWIN */
    { 0x5Du, 0xE05Du, 0     }, /* VK_APPS */
    { 0x13u, 0xE11Du, 0     }, /* VK_PAUSE */
};

static uint16_t vk_to_ascii_char(uint32_t vk, int shift, int caps) {
    if (vk >= 'A' && vk <= 'Z') {
        int upper = (shift != 0) ^ (caps != 0);
        return (uint16_t)(upper ? vk : (vk + 32u));
    }
    if (vk >= '0' && vk <= '9') {
        static const char shifted_digits[10] = { ')', '!', '@', '#', '$', '%', '^', '&', '*', '(' };
        return (uint16_t)(shift ? (uint8_t)shifted_digits[vk - '0'] : vk);
    }
    switch (vk) {
        case 0x20u: return ' ';
        case 0x0Du: return '\r';
        case 0x08u: return '\b';
        case 0x09u: return '\t';
        case 0x1Bu: return 0x1Bu;
        case 0xBAu: return (uint16_t)(shift ? ':' : ';');
        case 0xBBu: return (uint16_t)(shift ? '+' : '=');
        case 0xBCu: return (uint16_t)(shift ? '<' : ',');
        case 0xBDu: return (uint16_t)(shift ? '_' : '-');
        case 0xBEu: return (uint16_t)(shift ? '>' : '.');
        case 0xBFu: return (uint16_t)(shift ? '?' : '/');
        case 0xC0u: return (uint16_t)(shift ? '~' : '`');
        case 0xDBu: return (uint16_t)(shift ? '{' : '[');
        case 0xDCu: return (uint16_t)(shift ? '|' : '\\');
        case 0xDDu: return (uint16_t)(shift ? '}' : ']');
        case 0xDEu: return (uint16_t)(shift ? '"' : '\'');
        case 0x60u: case 0x61u: case 0x62u: case 0x63u: case 0x64u:
        case 0x65u: case 0x66u: case 0x67u: case 0x68u: case 0x69u:
            return (uint16_t)('0' + (vk - 0x60u));
        case 0x6Au: return '*';
        case 0x6Bu: return '+';
        case 0x6Du: return '-';
        case 0x6Eu: return '.';
        case 0x6Fu: return '/';
        default: return 0u;
    }
}

/* ---- Shared DefWindowProc / Guest WndProc dispatch ---- */
static uint32_t def_window_proc_impl(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    switch (msg) {
        case WM_NCCREATE:
            return 1u;
        case WM_NCCALCSIZE:
            return 0u;
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_ERASEBKGND:
            return 1u;
        case WM_QUERYENDSESSION:
            return 1u;
        case WM_CLOSE:
            w32_user_set_quit(0);
            return 0u;
        case WM_SYSCOMMAND:
            if ((wparam & 0xFFF0u) == SC_CLOSE) {
                w32_user_post_message(hwnd, WM_CLOSE, 0u, 0u);
            }
            return 0u;
        case WM_SETTEXT:
            if (lparam) {
                const char *s = vm_cstr(lparam);
                pthread_mutex_lock(&g_user_lock);
                W32Window *w = find_window_locked(hwnd);
                if (w && s) {
                    snprintf(w->title, sizeof(w->title), "%s", s);
                }
                pthread_mutex_unlock(&g_user_lock);
            }
            return 1u;
        case WM_GETTEXT:
            if (lparam && wparam > 0) {
                char tmp[256];
                tmp[0] = '\0';
                pthread_mutex_lock(&g_user_lock);
                W32Window *w = find_window_locked(hwnd);
                if (w) snprintf(tmp, sizeof(tmp), "%s", w->title);
                pthread_mutex_unlock(&g_user_lock);
                size_t len = strlen(tmp);
                if (len >= wparam) len = wparam - 1u;
                memcpy(vm_ptr(lparam), tmp, len);
                vm_w8(lparam + (uint32_t)len, 0u);
                return (uint32_t)len;
            }
            return 0u;
        case WM_GETTEXTLENGTH: {
            uint32_t len = 0u;
            pthread_mutex_lock(&g_user_lock);
            W32Window *w = find_window_locked(hwnd);
            if (w) len = (uint32_t)strlen(w->title);
            pthread_mutex_unlock(&g_user_lock);
            return len;
        }
        default:
            return 0u;
    }
}

static uint32_t dispatch_to_wndproc(X86Ctx *ctx, uint32_t hwnd, uint32_t msg,
                                    uint32_t wparam, uint32_t lparam) {
    uint32_t wndproc_va = 0u;
    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) wndproc_va = w->wndproc_va;
    pthread_mutex_unlock(&g_user_lock);

    if (!wndproc_va) {
        return def_window_proc_impl(hwnd, msg, wparam, lparam);
    }
    if (g_wndproc_depth >= 16) {
        VM_LOG("[user32] WndProc recursion limit reached (hwnd=0x%08x msg=0x%04x)", hwnd, msg);
        return 0u;
    }

    uint32_t args[4] = { hwnd, msg, wparam, lparam };
    uint32_t saved_esp = ctx->esp;
    g_wndproc_depth++;
    uint32_t res = vm_call_guest(ctx, wndproc_va, 4, args);
    g_wndproc_depth--;
    ctx->esp = saved_esp;
    return res;
}

/* ============================================================================
 * 33 user32.dll stdcall thunks
 * ============================================================================ */

/* 1. AdjustWindowRect(lpRect, dwStyle, bMenu) [3] */
static void u32_AdjustWindowRect(X86Ctx *ctx) {
    uint32_t rect_va = vm_arg(ctx, 0);
    uint32_t style   = vm_arg(ctx, 1);
    uint32_t bmenu   = vm_arg(ctx, 2);

    if (!rect_va) {
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    int32_t left   = (int32_t)vm_r32(rect_va + 0u);
    int32_t top    = (int32_t)vm_r32(rect_va + 4u);
    int32_t right  = (int32_t)vm_r32(rect_va + 8u);
    int32_t bottom = (int32_t)vm_r32(rect_va + 12u);

    int32_t bx = 0, by = 0, cap = 0;
    if (style & WS_THICKFRAME) {
        bx = 4;
        by = 4;
    } else if ((style & WS_CAPTION) == WS_CAPTION || (style & WS_DLGFRAME)) {
        bx = 3;
        by = 3;
    } else if (style & WS_BORDER) {
        bx = 1;
        by = 1;
    }
    if ((style & WS_CAPTION) == WS_CAPTION) {
        cap = 23;
    }
    if (bmenu) {
        cap += 20;
    }

    vm_w32(rect_va + 0u,  (uint32_t)(left - bx));
    vm_w32(rect_va + 4u,  (uint32_t)(top - by - cap));
    vm_w32(rect_va + 8u,  (uint32_t)(right + bx));
    vm_w32(rect_va + 12u, (uint32_t)(bottom + by));

    vm_ret_stdcall(ctx, 1u, 3);
}

/* 2. CreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle, X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam) [12] */
static void u32_CreateWindowExA(X86Ctx *ctx) {
    uint32_t exstyle     = vm_arg(ctx, 0);
    uint32_t class_va    = vm_arg(ctx, 1);
    uint32_t title_va    = vm_arg(ctx, 2);
    uint32_t style       = vm_arg(ctx, 3);
    uint32_t ux          = vm_arg(ctx, 4);
    uint32_t uy          = vm_arg(ctx, 5);
    uint32_t uw          = vm_arg(ctx, 6);
    uint32_t uh          = vm_arg(ctx, 7);
    uint32_t hwnd_parent = vm_arg(ctx, 8);
    uint32_t hmenu       = vm_arg(ctx, 9);
    uint32_t hinst       = vm_arg(ctx, 10);
    uint32_t lpparam     = vm_arg(ctx, 11);

    int32_t x = (ux == CW_USEDEFAULT_U32) ? 0 : (int32_t)ux;
    int32_t y = (uy == CW_USEDEFAULT_U32) ? 0 : (int32_t)uy;

    pthread_mutex_lock(&g_user_lock);
    int32_t w = (uw == CW_USEDEFAULT_U32 || uw == 0u) ? g_screen_w : (int32_t)uw;
    int32_t h = (uh == CW_USEDEFAULT_U32 || uh == 0u) ? g_screen_h : (int32_t)uh;

    W32WndClass *cls = find_class_locked(class_va);
    uint32_t wndproc_va = cls ? cls->wndproc_va : 0u;

    W32Window *slot = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (!g_windows[i].used) {
            slot = &g_windows[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_user_lock);
        VM_LOG("[user32] CreateWindowExA: window table full");
        vm_ret_stdcall(ctx, 0u, 12);
        return;
    }

    memset(slot, 0, sizeof(*slot));
    slot->used        = true;
    slot->hwnd        = g_next_hwnd++;
    slot->wndproc_va  = wndproc_va;
    slot->style       = style;
    slot->exstyle     = exstyle;
    slot->hinstance   = hinst;
    slot->hwnd_parent = hwnd_parent;
    slot->id_or_menu  = hmenu;
    slot->owner_tid   = ctx->tid ? ctx->tid : 1u;
    slot->x           = x;
    slot->y           = y;
    slot->w           = w;
    slot->h           = h;
    slot->visible     = (style & 0x10000000u) ? 1 : 0; /* WS_VISIBLE */
    if (title_va > 0xFFFFu) {
        const char *title = vm_cstr(title_va);
        if (title) snprintf(slot->title, sizeof(slot->title), "%s", title);
    }

    uint32_t hwnd = slot->hwnd;
    if (!g_main_hwnd) {
        g_main_hwnd       = hwnd;
        g_focus_hwnd      = hwnd;
        g_foreground_hwnd = hwnd;
    }
    pthread_mutex_unlock(&g_user_lock);

    VM_LOG("[user32] CreateWindowExA -> hwnd=0x%08x wndproc=0x%08x (%dx%d) title='%s'",
           hwnd, wndproc_va, w, h, (title_va > 0xFFFFu) ? vm_cstr(title_va) : "");

    /* Synchronously notify guest WndProc of WM_NCCREATE and WM_CREATE with a valid CREATESTRUCTA */
    if (wndproc_va) {
        uint32_t saved_esp = ctx->esp;
        uint32_t cs_va = (ctx->esp - 64u) & ~15u;
        ctx->esp = cs_va;
        vm_w32(cs_va + 0u,  lpparam);
        vm_w32(cs_va + 4u,  hinst);
        vm_w32(cs_va + 8u,  hmenu);
        vm_w32(cs_va + 12u, hwnd_parent);
        vm_w32(cs_va + 16u, (uint32_t)h);
        vm_w32(cs_va + 20u, (uint32_t)w);
        vm_w32(cs_va + 24u, (uint32_t)y);
        vm_w32(cs_va + 28u, (uint32_t)x);
        vm_w32(cs_va + 32u, style);
        vm_w32(cs_va + 36u, title_va);
        vm_w32(cs_va + 40u, class_va);
        vm_w32(cs_va + 44u, exstyle);

        dispatch_to_wndproc(ctx, hwnd, WM_NCCREATE, 0u, cs_va);
        dispatch_to_wndproc(ctx, hwnd, WM_CREATE, 0u, cs_va);
        ctx->esp = saved_esp;
    }

    vm_ret_stdcall(ctx, hwnd, 12);
}

/* 3. DefWindowProcA(hWnd, Msg, wParam, lParam) [4] */
static void u32_DefWindowProcA(X86Ctx *ctx) {
    uint32_t hwnd   = vm_arg(ctx, 0);
    uint32_t msg    = vm_arg(ctx, 1);
    uint32_t wparam = vm_arg(ctx, 2);
    uint32_t lparam = vm_arg(ctx, 3);
    uint32_t res = def_window_proc_impl(hwnd, msg, wparam, lparam);
    vm_ret_stdcall(ctx, res, 4);
}

/* 4. DestroyWindow(hWnd) [1] */
static void u32_DestroyWindow(X86Ctx *ctx) {
    uint32_t hwnd = vm_arg(ctx, 0);
    bool found = false;

    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) found = true;
    pthread_mutex_unlock(&g_user_lock);

    if (!found) {
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }

    dispatch_to_wndproc(ctx, hwnd, WM_DESTROY, 0u, 0u);
    dispatch_to_wndproc(ctx, hwnd, WM_NCDESTROY, 0u, 0u);

    pthread_mutex_lock(&g_user_lock);
    w = find_window_locked(hwnd);
    if (w) {
        w->used = false;
        if (g_main_hwnd == hwnd) g_main_hwnd = 0u;
        if (g_focus_hwnd == hwnd) g_focus_hwnd = 0u;
        if (g_foreground_hwnd == hwnd) g_foreground_hwnd = 0u;
    }
    pthread_mutex_unlock(&g_user_lock);

    vm_ret_stdcall(ctx, 1u, 1);
}

/* 5. DispatchMessageA(lpMsg) [1] */
static void u32_DispatchMessageA(X86Ctx *ctx) {
    uint32_t msg_va = vm_arg(ctx, 0);
    if (!msg_va) {
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    uint32_t hwnd   = vm_r32(msg_va + 0u);
    uint32_t msg    = vm_r32(msg_va + 4u);
    uint32_t wparam = vm_r32(msg_va + 8u);
    uint32_t lparam = vm_r32(msg_va + 12u);

    uint32_t res = 0u;
    if (hwnd) {
        res = dispatch_to_wndproc(ctx, hwnd, msg, wparam, lparam);
    }
    vm_ret_stdcall(ctx, res, 1);
}

/* 6. EnumDisplayMonitors(hdc, lprcClip, lpfnEnum, dwData) [4] */
static void u32_EnumDisplayMonitors(X86Ctx *ctx) {
    uint32_t fn_va  = vm_arg(ctx, 2);
    uint32_t dwdata = vm_arg(ctx, 3);

    if (!fn_va) {
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    int w = 1280, h = 720;
    w32_user_get_screen_size(&w, &h);

    uint32_t saved_esp = ctx->esp;
    uint32_t rect_va = (ctx->esp - 32u) & ~15u;
    ctx->esp = rect_va;
    vm_w32(rect_va + 0u,  0u);
    vm_w32(rect_va + 4u,  0u);
    vm_w32(rect_va + 8u,  (uint32_t)w);
    vm_w32(rect_va + 12u, (uint32_t)h);

    uint32_t args[4] = { PRIMARY_MONITOR_H, 0u, rect_va, dwdata };
    vm_call_guest(ctx, fn_va, 4, args);
    ctx->esp = saved_esp;

    vm_ret_stdcall(ctx, 1u, 4);
}

/* 7. EnumDisplaySettingsA(lpszDeviceName, iModeNum, lpDevMode) [3] */
static void u32_EnumDisplaySettingsA(X86Ctx *ctx) {
    uint32_t mode_num = vm_arg(ctx, 1);
    uint32_t dm_va    = vm_arg(ctx, 2);

    if (!dm_va) {
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    int native_w = 1280, native_h = 720;
    w32_user_get_screen_size(&native_w, &native_h);

    typedef struct ModeWh { int w; int h; } ModeWh;
    static const ModeWh std_modes[] = {
        { 1280, 720  },
        { 1920, 1080 },
        { 1600, 900  },
        { 1366, 768  },
        { 1024, 768  },
        { 800,  600  },
        { 640,  480  },
    };

    ModeWh modes[1 + sizeof(std_modes) / sizeof(std_modes[0])];
    uint32_t count = 0u;
    modes[count].w = native_w;
    modes[count].h = native_h;
    count++;

    for (size_t i = 0; i < sizeof(std_modes) / sizeof(std_modes[0]); i++) {
        if (std_modes[i].w == native_w && std_modes[i].h == native_h) continue;
        modes[count++] = std_modes[i];
    }

    int sel_w = native_w;
    int sel_h = native_h;
    if (mode_num == ENUM_CURRENT_SETTINGS || mode_num == ENUM_REGISTRY_SETTINGS) {
        sel_w = native_w;
        sel_h = native_h;
    } else if (mode_num < count) {
        sel_w = modes[mode_num].w;
        sel_h = modes[mode_num].h;
    } else {
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    /* DEVMODEA is 156 bytes on x86-32; honor caller dmSize if smaller (min 124) */
    uint16_t req_size = vm_r16(dm_va + 36u);
    uint16_t write_size = (req_size >= 124u && req_size <= 156u) ? req_size : 156u;

    memset(vm_ptr(dm_va), 0, write_size);
    memcpy(vm_ptr(dm_va + 0u), "DISPLAY", 8);
    vm_w16(dm_va + 32u, 0x0401u);             /* dmSpecVersion */
    vm_w16(dm_va + 34u, 0x0400u);             /* dmDriverVersion */
    vm_w16(dm_va + 36u, write_size);          /* dmSize */
    vm_w16(dm_va + 38u, 0u);                  /* dmDriverExtra */
    vm_w32(dm_va + 40u, DM_POSITION | DM_BITSPERPEL | DM_PELSWIDTH |
                        DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY);
    vm_w32(dm_va + 44u, 0u);                  /* dmPosition.x */
    vm_w32(dm_va + 48u, 0u);                  /* dmPosition.y */
    vm_w16(dm_va + 102u, 96u);                /* dmLogPixels */
    vm_w32(dm_va + 104u, 32u);                /* dmBitsPerPel */
    vm_w32(dm_va + 108u, (uint32_t)sel_w);    /* dmPelsWidth */
    vm_w32(dm_va + 112u, (uint32_t)sel_h);    /* dmPelsHeight */
    vm_w32(dm_va + 116u, 0u);                 /* dmDisplayFlags */
    vm_w32(dm_va + 120u, 60u);                /* dmDisplayFrequency */

    vm_ret_stdcall(ctx, 1u, 3);
}

/* 8. GetKeyboardLayout(idThread) [1] */
static void u32_GetKeyboardLayout(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0x04090409u, 1);
}

/* 9. GetSystemMetrics(nIndex) [1] */
static void u32_GetSystemMetrics(X86Ctx *ctx) {
    int32_t idx = (int32_t)vm_arg(ctx, 0);
    int w = 1280, h = 720;
    w32_user_get_screen_size(&w, &h);

    int32_t val = 0;
    switch (idx) {
        case 0:      val = w;   break; /* SM_CXSCREEN */
        case 1:      val = h;   break; /* SM_CYSCREEN */
        case 2:      val = 17;  break; /* SM_CXVSCROLL */
        case 3:      val = 17;  break; /* SM_CYHSCROLL */
        case 4:      val = 23;  break; /* SM_CYCAPTION */
        case 5:      val = 1;   break; /* SM_CXBORDER */
        case 6:      val = 1;   break; /* SM_CYBORDER */
        case 7:      val = 3;   break; /* SM_CXFIXEDFRAME */
        case 8:      val = 3;   break; /* SM_CYFIXEDFRAME */
        case 13:     val = 32;  break; /* SM_CXCURSOR */
        case 14:     val = 32;  break; /* SM_CYCURSOR */
        case 15:     val = 20;  break; /* SM_CYMENU */
        case 16:     val = w;   break; /* SM_CXFULLSCREEN */
        case 17:     val = h;   break; /* SM_CYFULLSCREEN */
        case 19:     val = 1;   break; /* SM_MOUSEPRESENT */
        case 28:     val = 132; break; /* SM_CXMIN */
        case 29:     val = 38;  break; /* SM_CYMIN */
        case 30:     val = 36;  break; /* SM_CXSIZE */
        case 31:     val = 22;  break; /* SM_CYSIZE */
        case 32:     val = 4;   break; /* SM_CXFRAME */
        case 33:     val = 4;   break; /* SM_CYFRAME */
        case 43:     val = 3;   break; /* SM_CMOUSEBUTTONS */
        case 45:     val = 2;   break; /* SM_CXEDGE */
        case 46:     val = 2;   break; /* SM_CYEDGE */
        case 61:     val = w;   break; /* SM_CXMAXIMIZED */
        case 62:     val = h;   break; /* SM_CYMAXIMIZED */
        case 76:     val = 0;   break; /* SM_XVIRTUALSCREEN */
        case 77:     val = 0;   break; /* SM_YVIRTUALSCREEN */
        case 78:     val = w;   break; /* SM_CXVIRTUALSCREEN */
        case 79:     val = h;   break; /* SM_CYVIRTUALSCREEN */
        case 80:     val = 1;   break; /* SM_CMONITORS */
        case 81:     val = 1;   break; /* SM_SAMEDISPLAYFORMAT */
        default:     val = 0;   break;
    }
    vm_ret_stdcall(ctx, (uint32_t)val, 1);
}

/* 10. GetWindowLongA(hWnd, nIndex) [2] */
static void u32_GetWindowLongA(X86Ctx *ctx) {
    uint32_t hwnd = vm_arg(ctx, 0);
    int32_t  idx  = (int32_t)vm_arg(ctx, 1);
    uint32_t val  = 0u;

    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) {
        switch (idx) {
            case GWL_WNDPROC:    val = w->wndproc_va;  break;
            case GWL_HINSTANCE:  val = w->hinstance;   break;
            case GWL_HWNDPARENT: val = w->hwnd_parent; break;
            case GWL_ID:         val = w->id_or_menu;  break;
            case GWL_STYLE:      val = w->style;       break;
            case GWL_EXSTYLE:    val = w->exstyle;     break;
            case GWL_USERDATA:   val = w->userdata;    break;
            default:
                if (idx >= 0 && idx + 4 <= WND_EXTRA_MAX) {
                    memcpy(&val, w->extra + idx, 4);
                }
                break;
        }
    }
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, val, 2);
}

/* 11. SetWindowLongA(hWnd, nIndex, dwNewLong) [3] */
static void u32_SetWindowLongA(X86Ctx *ctx) {
    uint32_t hwnd   = vm_arg(ctx, 0);
    int32_t  idx    = (int32_t)vm_arg(ctx, 1);
    uint32_t newval = vm_arg(ctx, 2);
    uint32_t prev   = 0u;

    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) {
        switch (idx) {
            case GWL_WNDPROC:    prev = w->wndproc_va;  w->wndproc_va  = newval; break;
            case GWL_HINSTANCE:  prev = w->hinstance;   w->hinstance   = newval; break;
            case GWL_HWNDPARENT: prev = w->hwnd_parent; w->hwnd_parent = newval; break;
            case GWL_ID:         prev = w->id_or_menu;  w->id_or_menu  = newval; break;
            case GWL_STYLE:      prev = w->style;       w->style       = newval; break;
            case GWL_EXSTYLE:    prev = w->exstyle;     w->exstyle     = newval; break;
            case GWL_USERDATA:   prev = w->userdata;    w->userdata    = newval; break;
            default:
                if (idx >= 0 && idx + 4 <= WND_EXTRA_MAX) {
                    memcpy(&prev, w->extra + idx, 4);
                    memcpy(w->extra + idx, &newval, 4);
                }
                break;
        }
    }
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, prev, 3);
}

/* 12. GetWindowThreadProcessId(hWnd, lpdwProcessId) [2] */
static void u32_GetWindowThreadProcessId(X86Ctx *ctx) {
    uint32_t hwnd   = vm_arg(ctx, 0);
    uint32_t pid_va = vm_arg(ctx, 1);

    uint32_t tid = ctx->tid ? ctx->tid : 1u;
    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w && w->owner_tid) tid = w->owner_tid;
    pthread_mutex_unlock(&g_user_lock);

    if (pid_va) {
        vm_w32(pid_va, (uint32_t)getpid());
    }
    vm_ret_stdcall(ctx, tid, 2);
}

/* 13. IsIconic(hWnd) [1] */
static void u32_IsIconic(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 1);
}

/* 14. LoadCursorA(hInstance, lpCursorName) [2] */
static void u32_LoadCursorA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DEFAULT_CURSOR_H, 2);
}

/* 15. SetCursor(hCursor) [1] */
static void u32_SetCursor(X86Ctx *ctx) {
    uint32_t hcur = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_user_lock);
    uint32_t prev = g_current_cursor;
    g_current_cursor = hcur;
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, prev, 1);
}

/* 16. LoadIconA(hInstance, lpIconName) [2] */
static void u32_LoadIconA(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, DEFAULT_ICON_H, 2);
}

/* 17. MapVirtualKeyExA(uCode, uMapType, dwhkl) [3] */
static void u32_MapVirtualKeyExA(X86Ctx *ctx) {
    uint32_t code = vm_arg(ctx, 0);
    uint32_t type = vm_arg(ctx, 1);
    uint32_t res  = 0u;
    size_t   n    = sizeof(g_vk_scan_table) / sizeof(g_vk_scan_table[0]);

    if (type == MAPVK_VK_TO_VSC || type == MAPVK_VK_TO_VSC_EX) {
        uint32_t lookup = code;
        if (lookup == 0x10u) lookup = 0xA0u;      /* VK_SHIFT -> VK_LSHIFT */
        else if (lookup == 0x11u) lookup = 0xA2u; /* VK_CONTROL -> VK_LCONTROL */
        else if (lookup == 0x12u) lookup = 0xA4u; /* VK_MENU -> VK_LMENU */

        for (size_t i = 0; i < n; i++) {
            if (g_vk_scan_table[i].vk == lookup) {
                res = (type == MAPVK_VK_TO_VSC_EX)
                    ? (uint32_t)g_vk_scan_table[i].sc
                    : (uint32_t)(g_vk_scan_table[i].sc & 0xFFu);
                break;
            }
        }
    } else if (type == MAPVK_VSC_TO_VK || type == MAPVK_VSC_TO_VK_EX) {
        uint32_t sc = code & 0xFFFFu;
        bool is_ext = ((sc & 0xFF00u) == 0xE000u || (sc & 0xFF00u) == 0xE100u);
        for (size_t i = 0; i < n; i++) {
            if (is_ext) {
                if (g_vk_scan_table[i].sc == sc) {
                    res = g_vk_scan_table[i].vk;
                    break;
                }
            } else {
                if ((g_vk_scan_table[i].sc & 0xFF00u) == 0u &&
                    (g_vk_scan_table[i].sc & 0xFFu) == (sc & 0xFFu)) {
                    res = g_vk_scan_table[i].vk;
                    break;
                }
            }
        }
        if (type == MAPVK_VSC_TO_VK) {
            if (res == 0xA0u || res == 0xA1u) res = 0x10u;      /* VK_SHIFT */
            else if (res == 0xA2u || res == 0xA3u) res = 0x11u; /* VK_CONTROL */
            else if (res == 0xA4u || res == 0xA5u) res = 0x12u; /* VK_MENU */
        }
    } else if (type == MAPVK_VK_TO_CHAR) {
        for (size_t i = 0; i < n; i++) {
            if (g_vk_scan_table[i].vk == code) {
                res = g_vk_scan_table[i].ch;
                break;
            }
        }
    }

    vm_ret_stdcall(ctx, res, 3);
}

/* 18. MessageBoxA(hWnd, lpText, lpCaption, uType) [4] */
static void u32_MessageBoxA(X86Ctx *ctx) {
    uint32_t text_va = vm_arg(ctx, 1);
    uint32_t cap_va  = vm_arg(ctx, 2);
    uint32_t utype   = vm_arg(ctx, 3);
    const char *cap  = (cap_va > 0xFFFFu) ? vm_cstr(cap_va) : "";
    const char *txt  = (text_va > 0xFFFFu) ? vm_cstr(text_va) : "";
    VM_LOG("[user32] MessageBoxA [%s]: %s (type=0x%x)", cap ? cap : "", txt ? txt : "", utype);
    vm_ret_stdcall(ctx, IDOK, 4);
}

/* 19. PeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) [5] */
static void u32_PeekMessageA(X86Ctx *ctx) {
    uint32_t msg_va = vm_arg(ctx, 0);
    uint32_t hwnd   = vm_arg(ctx, 1);
    uint32_t fmin   = vm_arg(ctx, 2);
    uint32_t fmax   = vm_arg(ctx, 3);
    uint32_t flags  = vm_arg(ctx, 4);

    host_sdl_pump_events();

    W32Msg out;
    bool found = false;

    pthread_mutex_lock(&g_user_lock);
    for (uint32_t i = 0; i < g_msg_count; i++) {
        uint32_t idx = (g_msg_head + i) % MSG_QUEUE_CAP;
        const W32Msg *m = &g_msg_queue[idx];

        if (hwnd == 0xFFFFFFFFu) {
            if (m->hwnd != 0u) continue;
        } else if (hwnd != 0u) {
            if (m->hwnd != hwnd) continue;
        }
        if (fmin != 0u || fmax != 0u) {
            if (m->message < fmin || m->message > fmax) continue;
        }

        out = *m;
        found = true;
        if (flags & PM_REMOVE) {
            if (i == 0u) {
                g_msg_head = (g_msg_head + 1u) % MSG_QUEUE_CAP;
            } else {
                for (uint32_t j = i; j + 1u < g_msg_count; j++) {
                    uint32_t dst = (g_msg_head + j) % MSG_QUEUE_CAP;
                    uint32_t src = (g_msg_head + j + 1u) % MSG_QUEUE_CAP;
                    g_msg_queue[dst] = g_msg_queue[src];
                }
            }
            g_msg_count--;
            if (out.message == WM_QUIT) {
                g_quit_pending = 0;
            }
        }
        break;
    }

    if (!found && g_quit_pending) {
        bool pass_hwnd = (hwnd == 0u || hwnd == 0xFFFFFFFFu);
        bool pass_rng  = (fmin == 0u && fmax == 0u) || (WM_QUIT >= fmin && WM_QUIT <= fmax);
        if (pass_hwnd && pass_rng) {
            out.hwnd    = 0u;
            out.message = WM_QUIT;
            out.wparam  = (uint32_t)g_quit_code;
            out.lparam  = 0u;
            out.time    = user_tick_ms();
            out.pt_x    = g_mouse_x;
            out.pt_y    = g_mouse_y;
            found = true;
            if (flags & PM_REMOVE) {
                g_quit_pending = 0;
            }
        }
    }
    pthread_mutex_unlock(&g_user_lock);

    if (found && msg_va) {
        vm_w32(msg_va + 0u,  out.hwnd);
        vm_w32(msg_va + 4u,  out.message);
        vm_w32(msg_va + 8u,  out.wparam);
        vm_w32(msg_va + 12u, out.lparam);
        vm_w32(msg_va + 16u, out.time);
        vm_w32(msg_va + 20u, (uint32_t)out.pt_x);
        vm_w32(msg_va + 24u, (uint32_t)out.pt_y);
    }

    vm_ret_stdcall(ctx, found ? 1u : 0u, 5);
}

/* 20. PostQuitMessage(nExitCode) [1] */
static void u32_PostQuitMessage(X86Ctx *ctx) {
    int32_t code = (int32_t)vm_arg(ctx, 0);
    w32_user_set_quit(code);
    vm_ret_stdcall(ctx, 0u, 1);
}

/* 21. RegisterClassExA(lpwcx) [1] */
static void u32_RegisterClassExA(X86Ctx *ctx) {
    uint32_t wcx_va = vm_arg(ctx, 0);
    if (!wcx_va) {
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }

    uint32_t style      = vm_r32(wcx_va + 4u);
    uint32_t wndproc_va = vm_r32(wcx_va + 8u);
    uint32_t hinst      = vm_r32(wcx_va + 20u);
    uint32_t hicon      = vm_r32(wcx_va + 24u);
    uint32_t hcursor    = vm_r32(wcx_va + 28u);
    uint32_t hbr_bg     = vm_r32(wcx_va + 32u);
    uint32_t name_va    = vm_r32(wcx_va + 40u);
    const char *cname   = (name_va > 0xFFFFu) ? vm_cstr(name_va) : "";

    pthread_mutex_lock(&g_user_lock);
    W32WndClass *slot = NULL;
    for (int i = 0; i < MAX_WND_CLASSES; i++) {
        if (g_classes[i].used && cname && ascii_eq_ci(g_classes[i].name, cname)) {
            slot = &g_classes[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < MAX_WND_CLASSES; i++) {
            if (!g_classes[i].used) {
                slot = &g_classes[i];
                memset(slot, 0, sizeof(*slot));
                slot->used = true;
                slot->atom = g_next_atom++;
                break;
            }
        }
    }
    uint32_t atom = 0u;
    if (slot) {
        if (cname) snprintf(slot->name, sizeof(slot->name), "%s", cname);
        slot->style      = style;
        slot->wndproc_va = wndproc_va;
        slot->hinstance  = hinst;
        slot->hicon      = hicon;
        slot->hcursor    = hcursor;
        slot->hbr_bg     = hbr_bg;
        atom = slot->atom;
    }
    pthread_mutex_unlock(&g_user_lock);

    VM_LOG("[user32] RegisterClassExA '%s' wndproc=0x%08x -> atom=0x%04x",
           cname ? cname : "", wndproc_va, atom);
    vm_ret_stdcall(ctx, atom, 1);
}

/* 22. ScreenToClient(hWnd, lpPoint) [2] */
static void u32_ScreenToClient(X86Ctx *ctx) {
    uint32_t hwnd  = vm_arg(ctx, 0);
    uint32_t pt_va = vm_arg(ctx, 1);
    if (!pt_va) {
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }

    int32_t ox = 0, oy = 0;
    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) {
        ox = w->x;
        oy = w->y;
    }
    pthread_mutex_unlock(&g_user_lock);

    int32_t px = (int32_t)vm_r32(pt_va + 0u) - ox;
    int32_t py = (int32_t)vm_r32(pt_va + 4u) - oy;
    vm_w32(pt_va + 0u, (uint32_t)px);
    vm_w32(pt_va + 4u, (uint32_t)py);
    vm_ret_stdcall(ctx, 1u, 2);
}

/* 23. SendMessageA(hWnd, Msg, wParam, lParam) [4] */
static void u32_SendMessageA(X86Ctx *ctx) {
    uint32_t hwnd   = vm_arg(ctx, 0);
    uint32_t msg    = vm_arg(ctx, 1);
    uint32_t wparam = vm_arg(ctx, 2);
    uint32_t lparam = vm_arg(ctx, 3);
    uint32_t res = dispatch_to_wndproc(ctx, hwnd, msg, wparam, lparam);
    vm_ret_stdcall(ctx, res, 4);
}

/* 24. SetFocus(hWnd) [1] */
static void u32_SetFocus(X86Ctx *ctx) {
    uint32_t hwnd = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_user_lock);
    uint32_t prev = g_focus_hwnd;
    g_focus_hwnd = hwnd;
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, prev, 1);
}

/* 25. SetForegroundWindow(hWnd) [1] */
static void u32_SetForegroundWindow(X86Ctx *ctx) {
    uint32_t hwnd = vm_arg(ctx, 0);
    pthread_mutex_lock(&g_user_lock);
    g_foreground_hwnd = hwnd;
    g_focused = 1;
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, 1u, 1);
}

/* 26. SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags) [7] */
static void u32_SetWindowPos(X86Ctx *ctx) {
    uint32_t hwnd   = vm_arg(ctx, 0);
    int32_t  x      = (int32_t)vm_arg(ctx, 2);
    int32_t  y      = (int32_t)vm_arg(ctx, 3);
    int32_t  cx     = (int32_t)vm_arg(ctx, 4);
    int32_t  cy     = (int32_t)vm_arg(ctx, 5);
    uint32_t uflags = vm_arg(ctx, 6);

    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) {
        if (!(uflags & SWP_NOMOVE)) {
            w->x = x;
            w->y = y;
        }
        if (!(uflags & SWP_NOSIZE) && cx > 0 && cy > 0) {
            w->w = cx;
            w->h = cy;
        }
        if (uflags & SWP_SHOWWINDOW) w->visible = 1;
        if (uflags & SWP_HIDEWINDOW) w->visible = 0;
    }
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, 1u, 7);
}

/* 27. SetWindowTextA(hWnd, lpString) [2] */
static void u32_SetWindowTextA(X86Ctx *ctx) {
    uint32_t hwnd   = vm_arg(ctx, 0);
    uint32_t str_va = vm_arg(ctx, 1);
    const char *s   = (str_va > 0xFFFFu) ? vm_cstr(str_va) : "";

    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w && s) {
        snprintf(w->title, sizeof(w->title), "%s", s);
    }
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, 1u, 2);
}

/* 28. ShowWindow(hWnd, nCmdShow) [2] */
static void u32_ShowWindow(X86Ctx *ctx) {
    uint32_t hwnd = vm_arg(ctx, 0);
    int32_t  cmd  = (int32_t)vm_arg(ctx, 1);
    uint32_t prev = 0u;

    pthread_mutex_lock(&g_user_lock);
    W32Window *w = find_window_locked(hwnd);
    if (w) {
        prev = w->visible ? 1u : 0u;
        w->visible = (cmd != 0) ? 1 : 0;
    }
    pthread_mutex_unlock(&g_user_lock);
    vm_ret_stdcall(ctx, prev, 2);
}

/* 29. UpdateWindow(hWnd) [1] */
static void u32_UpdateWindow(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1);
}

/* 30. SystemParametersInfoA(uiAction, uiParam, pvParam, fWinIni) [4] */
static void u32_SystemParametersInfoA(X86Ctx *ctx) {
    uint32_t action = vm_arg(ctx, 0);
    uint32_t pv     = vm_arg(ctx, 2);

    if (action == 48u /* SPI_GETWORKAREA */ && pv) {
        int w = 1280, h = 720;
        w32_user_get_screen_size(&w, &h);
        vm_w32(pv + 0u,  0u);
        vm_w32(pv + 4u,  0u);
        vm_w32(pv + 8u,  (uint32_t)w);
        vm_w32(pv + 12u, (uint32_t)h);
    } else if (action == 16u /* SPI_GETSCREENSAVEACTIVE */ && pv) {
        vm_w32(pv, 0u);
    } else if (action == 3u /* SPI_GETMOUSE */ && pv) {
        vm_w32(pv + 0u, 6u);
        vm_w32(pv + 4u, 10u);
        vm_w32(pv + 8u, 1u);
    }
    vm_ret_stdcall(ctx, 1u, 4);
}

/* 31. ToUnicodeEx(wVirtKey, wScanCode, lpKeyState, pwszBuff, cchBuff, wFlags, dwhkl) [7] */
static void u32_ToUnicodeEx(X86Ctx *ctx) {
    uint32_t vk      = vm_arg(ctx, 0);
    uint32_t ks_va   = vm_arg(ctx, 2);
    uint32_t buf_va  = vm_arg(ctx, 3);
    int32_t  cch     = (int32_t)vm_arg(ctx, 4);

    int shift = 0;
    int caps  = 0;
    if (ks_va) {
        const uint8_t *ks = (const uint8_t *)vm_ptr(ks_va);
        shift = ((ks[0x10u] | ks[0xA0u] | ks[0xA1u]) & 0x80u) ? 1 : 0;
        caps  = (ks[0x14u] & 0x01u) ? 1 : 0;
    } else {
        pthread_mutex_lock(&g_user_lock);
        shift = ((g_key_state[0x10u] | g_key_state[0xA0u] | g_key_state[0xA1u]) & 0x80u) ? 1 : 0;
        caps  = (g_key_state[0x14u] & 0x01u) ? 1 : 0;
        pthread_mutex_unlock(&g_user_lock);
    }

    uint16_t ch = vk_to_ascii_char(vk, shift, caps);
    if (ch && buf_va && cch >= 1) {
        vm_w16(buf_va, ch);
        if (cch >= 2) vm_w16(buf_va + 2u, 0u);
        vm_ret_stdcall(ctx, 1u, 7);
        return;
    }
    vm_ret_stdcall(ctx, 0u, 7);
}

/* 32. TrackMouseEvent(lpEventTrack) [1] */
static void u32_TrackMouseEvent(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 1u, 1);
}

/* 33. TranslateMessage(lpMsg) [1] */
static void u32_TranslateMessage(X86Ctx *ctx) {
    uint32_t msg_va = vm_arg(ctx, 0);
    if (msg_va) {
        uint32_t hwnd   = vm_r32(msg_va + 0u);
        uint32_t msg    = vm_r32(msg_va + 4u);
        uint32_t wparam = vm_r32(msg_va + 8u);
        uint32_t lparam = vm_r32(msg_va + 12u);

        if (msg == WM_KEYDOWN) {
            pthread_mutex_lock(&g_user_lock);
            int shift = ((g_key_state[0x10u] | g_key_state[0xA0u] | g_key_state[0xA1u]) & 0x80u) ? 1 : 0;
            int caps  = (g_key_state[0x14u] & 0x01u) ? 1 : 0;
            pthread_mutex_unlock(&g_user_lock);

            uint16_t ch = vk_to_ascii_char(wparam, shift, caps);
            if (ch) {
                w32_user_post_message(hwnd, WM_CHAR, ch, lparam);
            }
        }
    }
    vm_ret_stdcall(ctx, 1u, 1);
}

/* ---- Export table & subsystem init ---- */
static const Win32Export g_user32_exports[] = {
    { "user32.dll", "AdjustWindowRect",         u32_AdjustWindowRect },
    { "user32.dll", "CreateWindowExA",          u32_CreateWindowExA },
    { "user32.dll", "DefWindowProcA",           u32_DefWindowProcA },
    { "user32.dll", "DestroyWindow",            u32_DestroyWindow },
    { "user32.dll", "DispatchMessageA",         u32_DispatchMessageA },
    { "user32.dll", "EnumDisplayMonitors",      u32_EnumDisplayMonitors },
    { "user32.dll", "EnumDisplaySettingsA",     u32_EnumDisplaySettingsA },
    { "user32.dll", "GetKeyboardLayout",        u32_GetKeyboardLayout },
    { "user32.dll", "GetSystemMetrics",         u32_GetSystemMetrics },
    { "user32.dll", "GetWindowLongA",           u32_GetWindowLongA },
    { "user32.dll", "SetWindowLongA",           u32_SetWindowLongA },
    { "user32.dll", "GetWindowThreadProcessId", u32_GetWindowThreadProcessId },
    { "user32.dll", "IsIconic",                 u32_IsIconic },
    { "user32.dll", "LoadCursorA",              u32_LoadCursorA },
    { "user32.dll", "SetCursor",                u32_SetCursor },
    { "user32.dll", "LoadIconA",                u32_LoadIconA },
    { "user32.dll", "MapVirtualKeyExA",         u32_MapVirtualKeyExA },
    { "user32.dll", "MessageBoxA",              u32_MessageBoxA },
    { "user32.dll", "PeekMessageA",             u32_PeekMessageA },
    { "user32.dll", "PostQuitMessage",          u32_PostQuitMessage },
    { "user32.dll", "RegisterClassExA",         u32_RegisterClassExA },
    { "user32.dll", "ScreenToClient",           u32_ScreenToClient },
    { "user32.dll", "SendMessageA",             u32_SendMessageA },
    { "user32.dll", "SetFocus",                 u32_SetFocus },
    { "user32.dll", "SetForegroundWindow",      u32_SetForegroundWindow },
    { "user32.dll", "SetWindowPos",             u32_SetWindowPos },
    { "user32.dll", "SetWindowTextA",           u32_SetWindowTextA },
    { "user32.dll", "ShowWindow",               u32_ShowWindow },
    { "user32.dll", "UpdateWindow",             u32_UpdateWindow },
    { "user32.dll", "SystemParametersInfoA",    u32_SystemParametersInfoA },
    { "user32.dll", "ToUnicodeEx",              u32_ToUnicodeEx },
    { "user32.dll", "TrackMouseEvent",          u32_TrackMouseEvent },
    { "user32.dll", "TranslateMessage",         u32_TranslateMessage },
    { NULL, NULL, NULL }
};

void win32_init_user(void) {
    win32_register_exports(g_user32_exports);
}
