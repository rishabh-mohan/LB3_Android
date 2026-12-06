/*
 * Clean-room Win32 kernel32 filesystem, handle table, path translation,
 * and integrated loose-file mod VFS implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * 1. Unified Thread-Safe Win32 Handle Table
 * ============================================================================ */

#define HANDLE_BASE       0x00001000u
#define HANDLE_MAX_SLOTS  4096u

typedef struct W32HandleSlot {
    W32HandleType    type;
    void            *obj;
    W32HandleCloseFn on_close;
} W32HandleSlot;

static pthread_mutex_t g_handle_lock = PTHREAD_MUTEX_INITIALIZER;
static W32HandleSlot   g_handles[HANDLE_MAX_SLOTS];
static uint32_t        g_handle_cursor = 0;

static inline bool handle_to_slot(uint32_t h, uint32_t *out_slot) {
    if (h < HANDLE_BASE || ((h - HANDLE_BASE) & 3u) != 0) return false;
    uint32_t slot = (h - HANDLE_BASE) >> 2;
    if (slot >= HANDLE_MAX_SLOTS) return false;
    *out_slot = slot;
    return true;
}

uint32_t w32_handle_alloc(W32HandleType type, void *obj, W32HandleCloseFn on_close) {
    if (type == W32_HT_NONE) return 0;

    pthread_mutex_lock(&g_handle_lock);
    uint32_t start = g_handle_cursor;
    for (uint32_t i = 0; i < HANDLE_MAX_SLOTS; i++) {
        uint32_t slot = (start + i) % HANDLE_MAX_SLOTS;
        if (g_handles[slot].type == W32_HT_NONE) {
            g_handles[slot].type     = type;
            g_handles[slot].obj      = obj;
            g_handles[slot].on_close = on_close;
            g_handle_cursor          = (slot + 1u) % HANDLE_MAX_SLOTS;
            pthread_mutex_unlock(&g_handle_lock);
            return HANDLE_BASE + (slot << 2);
        }
    }
    pthread_mutex_unlock(&g_handle_lock);
    VM_LOG("[kernel_fs] handle table exhausted (%u slots)", HANDLE_MAX_SLOTS);
    return 0;
}

void *w32_handle_get(uint32_t h, W32HandleType expected_type) {
    if (expected_type == W32_HT_NONE) return NULL;
    uint32_t slot = 0;
    if (!handle_to_slot(h, &slot)) return NULL;

    pthread_mutex_lock(&g_handle_lock);
    void *obj = (g_handles[slot].type == expected_type) ? g_handles[slot].obj : NULL;
    pthread_mutex_unlock(&g_handle_lock);
    return obj;
}

W32HandleType w32_handle_type(uint32_t h, void **out_obj) {
    uint32_t slot = 0;
    if (!handle_to_slot(h, &slot)) {
        if (out_obj) *out_obj = NULL;
        return W32_HT_NONE;
    }

    pthread_mutex_lock(&g_handle_lock);
    W32HandleType type = g_handles[slot].type;
    void *obj          = (type != W32_HT_NONE) ? g_handles[slot].obj : NULL;
    pthread_mutex_unlock(&g_handle_lock);

    if (out_obj) *out_obj = obj;
    return type;
}

bool w32_handle_close(uint32_t h) {
    uint32_t slot = 0;
    if (!handle_to_slot(h, &slot)) return false;

    pthread_mutex_lock(&g_handle_lock);
    if (g_handles[slot].type == W32_HT_NONE) {
        pthread_mutex_unlock(&g_handle_lock);
        return false;
    }
    void            *obj      = g_handles[slot].obj;
    W32HandleCloseFn on_close = g_handles[slot].on_close;
    g_handles[slot].type      = W32_HT_NONE;
    g_handles[slot].obj       = NULL;
    g_handles[slot].on_close  = NULL;
    pthread_mutex_unlock(&g_handle_lock);

    if (on_close) {
        on_close(obj);
    }
    return true;
}

/* ============================================================================
 * 2. Errno Mapping & Recursive Directory Creation
 * ============================================================================ */

uint32_t w32_errno_to_win32(int err) {
    switch (err) {
        case 0:            return W32_ERROR_SUCCESS;
        case ENOENT:       return W32_ERROR_FILE_NOT_FOUND;
        case ENOTDIR:      return W32_ERROR_PATH_NOT_FOUND;
        case EACCES:
        case EPERM:
        case EROFS:
        case EISDIR:       return W32_ERROR_ACCESS_DENIED;
        case EEXIST:       return W32_ERROR_ALREADY_EXISTS;
        case EMFILE:
        case ENFILE:       return W32_ERROR_TOO_MANY_OPEN_FILES;
        case EBADF:        return W32_ERROR_INVALID_HANDLE;
        case ENOMEM:       return W32_ERROR_NOT_ENOUGH_MEMORY;
        case EINVAL:       return W32_ERROR_INVALID_PARAMETER;
        case ENOSPC:       return W32_ERROR_DISK_FULL;
        case ENOTEMPTY:    return W32_ERROR_DIR_NOT_EMPTY;
        case EPIPE:        return W32_ERROR_BROKEN_PIPE;
        case EAGAIN:       return W32_ERROR_NO_DATA;
        case ENAMETOOLONG: return W32_ERROR_BUFFER_OVERFLOW;
        case ENOSYS:
        case ENOTSUP:      return W32_ERROR_NOT_SUPPORTED;
        default:           return W32_ERROR_INVALID_FUNCTION;
    }
}

bool w32_mkdir_p(const char *dir) {
    if (!dir || !*dir) return false;

    char buf[2048];
    size_t len = strlen(dir);
    if (len >= sizeof(buf)) return false;
    memcpy(buf, dir, len + 1);

    while (len > 1 && buf[len - 1] == '/') {
        buf[--len] = '\0';
    }

    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0775) != 0 && errno != EEXIST) {
                struct stat st;
                if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    return false;
                }
            }
            *p = '/';
        }
    }

    if (mkdir(buf, 0775) != 0 && errno != EEXIST) {
        struct stat st;
        if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
            return false;
        }
    }
    return true;
}

static bool path_is_under_prefix(const char *path, const char *prefix) {
    if (!path || !prefix || !prefix[0]) return false;
    size_t plen = strlen(prefix);
    while (plen > 1 && prefix[plen - 1] == '/') plen--;
    if (strncmp(path, prefix, plen) != 0) return false;
    char next = path[plen];
    return next == '\0' || next == '/' || next == '\\';
}

static void ensure_parent_dir_if_save(const char *host_path) {
    if (!g_vm_save_dir[0] || !path_is_under_prefix(host_path, g_vm_save_dir)) {
        return;
    }
    const char *slash = strrchr(host_path, '/');
    if (!slash || slash == host_path) return;
    size_t plen = (size_t)(slash - host_path);
    if (plen >= 2048) return;
    char parent[2048];
    memcpy(parent, host_path, plen);
    parent[plen] = '\0';
    w32_mkdir_p(parent);
}

/* ============================================================================
 * 3. Loose-File Mod VFS (<g_vm_save_dir>/mods/)
 * ============================================================================ */

#define MOD_HT_BITS 13
#define MOD_HT_SIZE (1u << MOD_HT_BITS)
#define MOD_HT_MASK (MOD_HT_SIZE - 1u)

typedef struct ModEntry {
    char *key;    /* normalized lowercase forward-slash relative path */
    char *host;   /* full host path under <g_vm_save_dir>/mods/ */
    int   logged;
} ModEntry;

static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static ModEntry        g_mod_ht[MOD_HT_SIZE];
static int             g_mod_count = 0;
static bool            g_mod_initialized = false;

static uint32_t fnv1a_str(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h ^= (uint8_t)*s;
        h *= 16777619u;
    }
    return h;
}

static const char *find_ci_substr(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return hay;
    for (const char *p = hay; *p; p++) {
        if (tolower((unsigned char)*p) == tolower((unsigned char)needle[0]) &&
            strncasecmp(p, needle, nlen) == 0) {
            return p;
        }
    }
    return NULL;
}

static const char *find_save_marker(const char *path) {
    static const char *const kMarkers[] = {
        "My Documents",
        "Documents",
        "Saved Games",
        "AppData",
        "TTGames",
        "WARNER BROS"
    };
    const char *earliest = NULL;
    for (size_t i = 0; i < sizeof(kMarkers) / sizeof(kMarkers[0]); i++) {
        const char *p = path;
        while ((p = find_ci_substr(p, kMarkers[i])) != NULL) {
            bool boundary = (p == path) ||
                            p[-1] == '/' || p[-1] == '\\' ||
                            p[-1] == ':' || p[-1] == ' ';
            if (boundary) {
                if (!earliest || p < earliest) earliest = p;
                break;
            }
            p++;
        }
    }
    return earliest;
}

static bool normalize_mod_key(const char *in, char *out, size_t out_cap) {
    if (!in || !*in || out_cap < 2) return false;

    /* Never hijack save/Documents/AppData/TTGames/WARNER BROS paths */
    if (g_vm_save_dir[0] && path_is_under_prefix(in, g_vm_save_dir)) return false;
    if (find_save_marker(in) != NULL) return false;

    const char *p = in;

    /* Strip g_vm_game_dir prefix if already host-prefixed */
    if (g_vm_game_dir[0] && path_is_under_prefix(p, g_vm_game_dir)) {
        size_t glen = strlen(g_vm_game_dir);
        while (glen > 1 && g_vm_game_dir[glen - 1] == '/') glen--;
        p += glen;
    } else if (p[0] == '\\' && p[1] == '\\' && (p[2] == '?' || p[2] == '.') && p[3] == '\\') {
        p += 4;
    }

    /* Strip Windows drive prefix (C:\...) or VFS prefix (host:, dlc1:, dat:) */
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        p += 2;
    } else {
        const char *col = strchr(p, ':');
        if (col && (size_t)(col - p) <= 12) {
            if (strncasecmp(p, "appdata:", 8) == 0) return false;
            p = col + 1;
        }
    }

    /* Strip leading slashes and "./" or ".\" */
    while (*p == '/' || *p == '\\' || (*p == '.' && (p[1] == '/' || p[1] == '\\'))) {
        if (*p == '.') p += 2;
        else p++;
    }

    /* Strip common Windows game root directory if present */
    if (strncasecmp(p, "legobatman3\\", 12) == 0 || strncasecmp(p, "legobatman3/", 12) == 0) {
        p += 12;
    }

    size_t n = 0;
    for (; *p && n + 1 < out_cap; p++) {
        char ch = (*p == '\\') ? '/' : (char)tolower((unsigned char)*p);
        if (ch == '/' && n > 0 && out[n - 1] == '/') continue;
        out[n++] = ch;
    }
    while (n > 0 && out[n - 1] == '/') n--;
    out[n] = '\0';
    return n > 0;
}

static void mod_ht_insert(const char *rel_norm, const char *host_path) {
    if (g_mod_count >= (int)(MOD_HT_SIZE * 3u / 4u)) return;
    uint32_t idx = fnv1a_str(rel_norm) & MOD_HT_MASK;
    for (uint32_t step = 0; step < MOD_HT_SIZE; step++) {
        uint32_t slot = (idx + step) & MOD_HT_MASK;
        if (!g_mod_ht[slot].key) {
            g_mod_ht[slot].key    = strdup(rel_norm);
            g_mod_ht[slot].host   = strdup(host_path);
            g_mod_ht[slot].logged = 0;
            g_mod_count++;
            return;
        }
        if (strcmp(g_mod_ht[slot].key, rel_norm) == 0) {
            free(g_mod_ht[slot].host);
            g_mod_ht[slot].host = strdup(host_path);
            return;
        }
    }
}

static bool skip_mod_filename(const char *name) {
    if (!name || name[0] == '.') return true;
    size_t len = strlen(name);
    if (strncasecmp(name, "readme", 6) == 0) return true;
    if (len >= 3 && strcasecmp(name + len - 3, ".md") == 0) return true;
    if (len >= 9 && strcasecmp(name + len - 9, ".disabled") == 0) return true;
    return false;
}

static void scan_mods_dir(const char *base_dir, const char *rel_dir, int depth) {
    if (depth > 8) return;

    char full_dir[2048];
    if (rel_dir[0]) snprintf(full_dir, sizeof(full_dir), "%s/%s", base_dir, rel_dir);
    else snprintf(full_dir, sizeof(full_dir), "%s", base_dir);

    DIR *d = opendir(full_dir);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (skip_mod_filename(de->d_name)) continue;

        char child_rel[1024];
        char child_host[2048];
        if (rel_dir[0]) snprintf(child_rel, sizeof(child_rel), "%s/%s", rel_dir, de->d_name);
        else snprintf(child_rel, sizeof(child_rel), "%s", de->d_name);
        snprintf(child_host, sizeof(child_host), "%s/%s", base_dir, child_rel);

        struct stat st;
        if (stat(child_host, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_mods_dir(base_dir, child_rel, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            char norm[1024];
            if (normalize_mod_key(child_rel, norm, sizeof(norm))) {
                mod_ht_insert(norm, child_host);
            }
        }
    }
    closedir(d);
}

void modvfs_init(void) {
    pthread_mutex_lock(&g_mod_lock);
    if (g_mod_initialized) {
        pthread_mutex_unlock(&g_mod_lock);
        return;
    }
    if (!g_vm_save_dir[0]) {
        pthread_mutex_unlock(&g_mod_lock);
        return;
    }
    g_mod_initialized = true;

    char mods_dir[1536];
    snprintf(mods_dir, sizeof(mods_dir), "%s/mods", g_vm_save_dir);
    struct stat st;
    if (stat(mods_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        scan_mods_dir(mods_dir, "", 0);
        if (g_mod_count > 0) {
            VM_LOG("[modvfs] indexed %d loose-file override(s) in %s", g_mod_count, mods_dir);
        }
    }
    pthread_mutex_unlock(&g_mod_lock);
}

const char *modvfs_resolve(const char *game_rel_path, char *out_buf, size_t out_cap) {
    if (__builtin_expect(__atomic_load_n(&g_mod_count, __ATOMIC_RELAXED) == 0, 1)) {
        return NULL;
    }
    char norm[1024];
    if (!normalize_mod_key(game_rel_path, norm, sizeof(norm))) return NULL;

    uint32_t idx = fnv1a_str(norm) & MOD_HT_MASK;
    for (uint32_t step = 0; step < MOD_HT_SIZE; step++) {
        uint32_t slot = (idx + step) & MOD_HT_MASK;
        if (!g_mod_ht[slot].key) return NULL;
        if (strcmp(g_mod_ht[slot].key, norm) == 0) {
            if (!__atomic_exchange_n(&g_mod_ht[slot].logged, 1, __ATOMIC_RELAXED)) {
                VM_LOG("[modvfs] override active -> %s", norm);
            }
            if (out_buf && out_cap > 0) {
                snprintf(out_buf, out_cap, "%s", g_mod_ht[slot].host);
                return out_buf;
            }
            return g_mod_ht[slot].host;
        }
    }
    return NULL;
}

/* ============================================================================
 * 4. Virtual Windows CWD & Case-Insensitive POSIX Path Translation
 * ============================================================================ */

static pthread_mutex_t g_cwd_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_win_cwd[1024] = "C:\\LEGOBatman3";

static void get_win_cwd_copy(char *out, size_t out_cap) {
    pthread_mutex_lock(&g_cwd_lock);
    snprintf(out, out_cap, "%s", g_win_cwd);
    pthread_mutex_unlock(&g_cwd_lock);
}

/* Collapse '.' and '..' components in a forward-slash relative path */
static void normalize_rel_posix(const char *in, char *out, size_t out_cap) {
    const char *segs[128];
    size_t      lens[128];
    int         nseg = 0;

    char scratch[1536];
    size_t slen = strlen(in);
    if (slen >= sizeof(scratch)) slen = sizeof(scratch) - 1;
    for (size_t i = 0; i < slen; i++) {
        scratch[i] = (in[i] == '\\') ? '/' : in[i];
    }
    scratch[slen] = '\0';

    char *p = scratch;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - start);
        if (clen == 1 && start[0] == '.') {
            continue;
        }
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            if (nseg > 0) nseg--;
            continue;
        }
        if (nseg < 128) {
            segs[nseg] = start;
            lens[nseg] = clen;
            nseg++;
        }
    }

    size_t pos = 0;
    for (int i = 0; i < nseg; i++) {
        if (i > 0 && pos + 1 < out_cap) out[pos++] = '/';
        size_t copy = lens[i];
        if (pos + copy >= out_cap) copy = (out_cap > pos + 1) ? (out_cap - pos - 1) : 0;
        if (copy > 0) {
            memcpy(out + pos, segs[i], copy);
            pos += copy;
        }
    }
    if (out_cap > 0) out[pos] = '\0';
}

/* Resolve rel under root component-by-component with case-insensitive POSIX fallback */
static bool resolve_ci_under_root(const char *root, const char *rel,
                                  char *out_host, size_t out_cap, bool for_write) {
    char base[1024];
    snprintf(base, sizeof(base), "%s", (root && root[0]) ? root : ".");
    size_t blen = strlen(base);
    while (blen > 1 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }

    if (!rel || !rel[0]) {
        snprintf(out_host, out_cap, "%s", base);
        return true;
    }

    /* Fast path: exact match exists on disk */
    char candidate[2048];
    snprintf(candidate, sizeof(candidate), "%s/%s", base, rel);
    struct stat st;
    if (stat(candidate, &st) == 0) {
        snprintf(out_host, out_cap, "%s", candidate);
        return true;
    }

    /* Component-by-component resolution */
    char cur[2048];
    snprintf(cur, sizeof(cur), "%s", base);

    const char *p = rel;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;

        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        char comp[512];
        if (clen >= sizeof(comp)) clen = sizeof(comp) - 1;
        memcpy(comp, p, clen);
        comp[clen] = '\0';

        char next[2048];
        snprintf(next, sizeof(next), "%s/%s", cur, comp);
        if (stat(next, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", next);
        } else {
            bool matched = false;
            DIR *d = opendir(cur);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (strcasecmp(de->d_name, comp) == 0) {
                        size_t cur_len = strlen(cur);
                        if (cur_len < sizeof(cur) - 1) {
                            snprintf(cur + cur_len, sizeof(cur) - cur_len, "/%s", de->d_name);
                        }
                        matched = true;
                        break;
                    }
                }
                closedir(d);
            }
            if (!matched) {
                /* Keep remaining unresolved suffix as requested (critical for for_write
                 * creating new files/dirs and for read failing naturally with ENOENT). */
                size_t cur_len = strlen(cur);
                if (cur_len < sizeof(cur) - 1) {
                    snprintf(cur + cur_len, sizeof(cur) - cur_len, "/%s", p);
                }
                break;
            }
        }

        if (!slash) break;
        p = slash + 1;
    }

    (void)for_write;
    snprintf(out_host, out_cap, "%s", cur);
    return true;
}

bool w32_map_path(const char *win_path, char *out_host, size_t out_cap, bool for_write) {
    if (!win_path || !*win_path || !out_host || out_cap == 0) return false;

    const char *save_root = g_vm_save_dir[0] ? g_vm_save_dir : ".";
    const char *game_root = g_vm_game_dir[0] ? g_vm_game_dir : ".";

    /* 1. Already prefixed with g_vm_save_dir */
    if (g_vm_save_dir[0] && path_is_under_prefix(win_path, g_vm_save_dir)) {
        size_t slen = strlen(g_vm_save_dir);
        while (slen > 1 && g_vm_save_dir[slen - 1] == '/') slen--;
        char rel[1024];
        normalize_rel_posix(win_path + slen, rel, sizeof(rel));
        return resolve_ci_under_root(save_root, rel, out_host, out_cap, for_write);
    }

    /* 2. Already prefixed with g_vm_game_dir */
    if (g_vm_game_dir[0] && path_is_under_prefix(win_path, g_vm_game_dir)) {
        size_t glen = strlen(g_vm_game_dir);
        while (glen > 1 && g_vm_game_dir[glen - 1] == '/') glen--;
        char rel[1024];
        normalize_rel_posix(win_path + glen, rel, sizeof(rel));
        if (!for_write && modvfs_resolve(rel, out_host, out_cap) != NULL) {
            return true;
        }
        return resolve_ci_under_root(game_root, rel, out_host, out_cap, for_write);
    }

    const char *p = win_path;
    /* Strip extended-length prefix \\?\ */
    if (p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\') {
        p += 4;
    }

    /* 3. appdata: VFS prefix -> g_vm_save_dir */
    if (strncasecmp(p, "appdata:", 8) == 0) {
        char rel[1024];
        normalize_rel_posix(p + 8, rel, sizeof(rel));
        return resolve_ci_under_root(save_root, rel, out_host, out_cap, for_write);
    }

    /* 4. Save / Documents / AppData / TTGames / WARNER BROS -> g_vm_save_dir */
    const char *save_marker = find_save_marker(p);
    if (save_marker != NULL) {
        char rel[1024];
        normalize_rel_posix(save_marker, rel, sizeof(rel));
        return resolve_ci_under_root(save_root, rel, out_host, out_cap, for_write);
    }

    /* 5. Expand relative Windows path against virtual CWD */
    char expanded[1536];
    bool has_drive = isalpha((unsigned char)p[0]) && p[1] == ':';
    const char *colon = (!has_drive) ? strchr(p, ':') : NULL;
    bool has_vfs_prefix = (colon != NULL && (size_t)(colon - p) <= 12);
    bool is_rooted = (p[0] == '\\' || p[0] == '/');

    if (has_drive) {
        snprintf(expanded, sizeof(expanded), "%s", p + 2);
    } else if (has_vfs_prefix) {
        snprintf(expanded, sizeof(expanded), "%s", colon + 1);
    } else if (is_rooted) {
        snprintf(expanded, sizeof(expanded), "%s", p);
    } else {
        char cwd[1024];
        get_win_cwd_copy(cwd, sizeof(cwd));
        const char *cwd_rel = (isalpha((unsigned char)cwd[0]) && cwd[1] == ':') ? (cwd + 2) : cwd;
        snprintf(expanded, sizeof(expanded), "%s/%s", cwd_rel, p);
    }

    char rel[1024];
    normalize_rel_posix(expanded, rel, sizeof(rel));

    /* 6. C:\Temp\... -> <g_vm_save_dir>/tmp/... */
    if (strcasecmp(rel, "Temp") == 0) {
        return resolve_ci_under_root(save_root, "tmp", out_host, out_cap, for_write);
    }
    if (strncasecmp(rel, "Temp/", 5) == 0) {
        char tmp_rel[1024];
        snprintf(tmp_rel, sizeof(tmp_rel), "tmp/%s", rel + 5);
        return resolve_ci_under_root(save_root, tmp_rel, out_host, out_cap, for_write);
    }

    /* 7. Strip virtual game directory prefix "LEGOBatman3" if present */
    const char *game_rel = rel;
    if (strcasecmp(rel, "LEGOBatman3") == 0) {
        game_rel = "";
    } else if (strncasecmp(rel, "LEGOBatman3/", 12) == 0) {
        game_rel = rel + 12;
    }

    /* 8. Check loose-file mod VFS first for read operations */
    if (!for_write && game_rel[0] && modvfs_resolve(game_rel, out_host, out_cap) != NULL) {
        return true;
    }

    /* 9. Resolve case-insensitively under g_vm_game_dir */
    return resolve_ci_under_root(game_root, game_rel, out_host, out_cap, for_write);
}

/* ============================================================================
 * 5. Internal Object Structs (Files, Pipes, Find, FileMapping, Stdio)
 * ============================================================================ */

#define FILE_ATTRIBUTE_READONLY   0x00000001u
#define FILE_ATTRIBUTE_DIRECTORY  0x00000010u
#define FILE_ATTRIBUTE_ARCHIVE    0x00000020u
#define FILE_ATTRIBUTE_NORMAL     0x00000080u
#define INVALID_FILE_ATTRIBUTES   0xFFFFFFFFu

#define FILE_TYPE_UNKNOWN         0u
#define FILE_TYPE_DISK            1u
#define FILE_TYPE_CHAR            2u
#define FILE_TYPE_PIPE            3u

typedef struct W32FileObj {
    int  fd;
    bool is_dir;
    bool is_console;
    bool delete_on_close;
    char host_path[1024];
} W32FileObj;

typedef struct W32PipeObj {
    int             fd;
    bool            is_write;
    pthread_mutex_t lock;
    uint8_t        *peek_buf;
    size_t          peek_len;
    size_t          peek_cap;
} W32PipeObj;

typedef struct W32FindObj {
    DIR  *dir;
    char  host_dir[1024];
    char  pattern[260];
    bool  single_done;
} W32FindObj;

typedef struct W32MappingObj {
    int      fd;
    uint64_t size;
    bool     writable;
} W32MappingObj;

typedef struct W32MapView {
    uint32_t           va;
    uint32_t           size;
    uint64_t           offset;
    int                fd;
    bool               writable;
    struct W32MapView *next;
} W32MapView;

typedef struct W32StdioObj {
    int  fd;
    bool is_stderr;
} W32StdioObj;

static pthread_mutex_t g_views_lock = PTHREAD_MUTEX_INITIALIZER;
static W32MapView     *g_views_head = NULL;

static pthread_mutex_t g_stdio_lock = PTHREAD_MUTEX_INITIALIZER;
static W32StdioObj     g_stdio_objs[3] = {
    { STDIN_FILENO,  false },
    { STDOUT_FILENO, false },
    { STDERR_FILENO, true  }
};
static uint32_t        g_std_handles[3] = { 0, 0, 0 };
static bool            g_stdio_inited   = false;

static void ensure_stdio_init(void) {
    pthread_mutex_lock(&g_stdio_lock);
    if (!g_stdio_inited) {
        g_std_handles[0] = w32_handle_alloc(W32_HT_STDIO, &g_stdio_objs[0], NULL);
        g_std_handles[1] = w32_handle_alloc(W32_HT_STDIO, &g_stdio_objs[1], NULL);
        g_std_handles[2] = w32_handle_alloc(W32_HT_STDIO, &g_stdio_objs[2], NULL);
        g_stdio_inited   = true;
    }
    pthread_mutex_unlock(&g_stdio_lock);
}

static void file_obj_close(void *p) {
    W32FileObj *f = (W32FileObj *)p;
    if (!f) return;
    if (f->fd >= 0) close(f->fd);
    if (f->delete_on_close && f->host_path[0]) {
        unlink(f->host_path);
    }
    free(f);
}

static void pipe_obj_close(void *p) {
    W32PipeObj *po = (W32PipeObj *)p;
    if (!po) return;
    if (po->fd >= 0) close(po->fd);
    free(po->peek_buf);
    pthread_mutex_destroy(&po->lock);
    free(po);
}

static void find_obj_close(void *p) {
    W32FindObj *fo = (W32FindObj *)p;
    if (!fo) return;
    if (fo->dir) closedir(fo->dir);
    free(fo);
}

static void mapping_obj_close(void *p) {
    W32MappingObj *mo = (W32MappingObj *)p;
    if (!mo) return;
    if (mo->fd >= 0) close(mo->fd);
    free(mo);
}

/* Helpers for Win32 attributes, FILETIME, and POSIX I/O loops */
static uint32_t stat_to_win32_attrs(const struct stat *st) {
    if (S_ISDIR(st->st_mode)) {
        return FILE_ATTRIBUTE_DIRECTORY;
    }
    uint32_t attrs = FILE_ATTRIBUTE_ARCHIVE;
    if ((st->st_mode & 0222) == 0) {
        attrs |= FILE_ATTRIBUTE_READONLY;
    }
    return attrs;
}

static void write_filetime(uint32_t va, uint64_t ft) {
    vm_w32(va,      (uint32_t)(ft & 0xFFFFFFFFu));
    vm_w32(va + 4u, (uint32_t)(ft >> 32));
}

static void fill_find_data(uint32_t data_va, const char *filename, const struct stat *st) {
    uint8_t *dst = (uint8_t *)vm_ptr(data_va);
    if (!dst) return;
    memset(dst, 0, 320u);

    uint32_t attrs = stat_to_win32_attrs(st);
    uint64_t ctime_ft = w32_unix_ns_to_filetime(st->st_ctim.tv_sec, st->st_ctim.tv_nsec);
    uint64_t atime_ft = w32_unix_ns_to_filetime(st->st_atim.tv_sec, st->st_atim.tv_nsec);
    uint64_t mtime_ft = w32_unix_ns_to_filetime(st->st_mtim.tv_sec, st->st_mtim.tv_nsec);
    uint64_t fsize    = S_ISDIR(st->st_mode) ? 0ULL : (uint64_t)st->st_size;

    vm_w32(data_va + 0u,  attrs);
    write_filetime(data_va + 4u,  ctime_ft);
    write_filetime(data_va + 12u, atime_ft);
    write_filetime(data_va + 20u, mtime_ft);
    vm_w32(data_va + 28u, (uint32_t)(fsize >> 32));
    vm_w32(data_va + 32u, (uint32_t)(fsize & 0xFFFFFFFFu));
    vm_w32(data_va + 36u, 0u);
    vm_w32(data_va + 40u, 0u);

    if (filename) {
        size_t n = strlen(filename);
        if (n >= 260u) n = 259u;
        memcpy(dst + 44u, filename, n);
        dst[44u + n] = '\0';
    }
}

/* Case-insensitive Win32 wildcard glob matching ('*' and '?'; "*.*" matches everything) */
static bool win32_glob_match(const char *pat, const char *str) {
    if (strcmp(pat, "*.*") == 0 || strcmp(pat, "*") == 0) {
        return true;
    }
    const char *p = pat;
    const char *s = str;
    const char *star_p = NULL;
    const char *star_s = NULL;

    while (*s) {
        if (*p == '*') {
            star_p = p++;
            star_s = s;
        } else if (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s)) {
            p++;
            s++;
        } else if (star_p) {
            p = star_p + 1;
            s = ++star_s;
        } else {
            return false;
        }
    }
    while (*p == '*') p++;
    /* Win32 quirk: trailing ".*" matches filename without extension */
    if (*p == '.' && p[1] == '*' && p[2] == '\0') {
        return true;
    }
    return *p == '\0';
}

static bool copy_host_file(const char *src_host, const char *dst_host) {
    int in_fd = open(src_host, O_RDONLY);
    if (in_fd < 0) return false;

    ensure_parent_dir_if_save(dst_host);
    int out_fd = open(dst_host, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (out_fd < 0) {
        int saved = errno;
        close(in_fd);
        errno = saved;
        return false;
    }

    uint8_t buf[65536];
    bool ok = true;
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (r == 0) break;
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += w;
        }
        if (!ok) break;
    }

    int saved = errno;
    close(out_fd);
    close(in_fd);
    if (!ok) errno = saved;
    return ok;
}

static bool is_special_device(const char *path, bool *out_is_nul, bool *out_is_con) {
    *out_is_nul = false;
    *out_is_con = false;
    if (!path) return false;

    const char *p = path;
    if (p[0] == '\\' && p[1] == '\\' && (p[2] == '.' || p[2] == '?') && p[3] == '\\') {
        p += 4;
    }
    if (strcasecmp(p, "NUL") == 0 || strcasecmp(p, "NUL:") == 0) {
        *out_is_nul = true;
        return true;
    }
    if (strcasecmp(p, "CONOUT$") == 0 || strcasecmp(p, "CONIN$") == 0 ||
        strcasecmp(p, "CON") == 0 || strcasecmp(p, "CON:") == 0) {
        *out_is_con = true;
        return true;
    }
    return false;
}

/* ============================================================================
 * 6. Shared Implementation Helpers for A/W Win32 File APIs
 * ============================================================================ */

static uint32_t impl_create_file(X86Ctx *ctx, const char *win_path,
                                 uint32_t access, uint32_t share, uint32_t sec_attr,
                                 uint32_t disp, uint32_t flags, uint32_t tmpl) {
    (void)share;
    (void)sec_attr;
    (void)tmpl;

    if (!win_path || !win_path[0]) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        return W32_INVALID_HANDLE_VALUE;
    }

    const uint32_t GENERIC_READ_F             = 0x80000000u;
    const uint32_t GENERIC_WRITE_F            = 0x40000000u;
    const uint32_t GENERIC_ALL_F              = 0x10000000u;
    const uint32_t FILE_READ_DATA_F           = 0x00000001u;
    const uint32_t FILE_WRITE_DATA_F          = 0x00000002u;
    const uint32_t FILE_APPEND_DATA_F         = 0x00000004u;
    const uint32_t FILE_FLAG_BACKUP_SEMANTICS = 0x02000000u;
    const uint32_t FILE_FLAG_DELETE_ON_CLOSE  = 0x04000000u;

    bool want_write = ((access & (GENERIC_WRITE_F | GENERIC_ALL_F |
                                  FILE_WRITE_DATA_F | FILE_APPEND_DATA_F)) != 0) ||
                      (disp == 1u || disp == 2u || disp == 4u || disp == 5u);
    bool want_read  = ((access & (GENERIC_READ_F | GENERIC_ALL_F | FILE_READ_DATA_F)) != 0) ||
                      !want_write;

    /* Special devices: CONOUT$/CONIN$/CON and NUL */
    bool is_nul = false, is_con = false;
    if (is_special_device(win_path, &is_nul, &is_con)) {
        W32FileObj *f = (W32FileObj *)calloc(1, sizeof(W32FileObj));
        if (!f) {
            vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
            return W32_INVALID_HANDLE_VALUE;
        }
        if (is_con) {
            f->fd         = -1;
            f->is_console = true;
        } else {
            int oflags = (want_read && want_write) ? O_RDWR : (want_write ? O_WRONLY : O_RDONLY);
    if ((access & FILE_APPEND_DATA_F) &&
        !(access & (GENERIC_WRITE_F | GENERIC_ALL_F | FILE_WRITE_DATA_F))) {
        oflags |= O_APPEND;
    }
            f->fd = open("/dev/null", oflags);
            if (f->fd < 0) {
                int e = errno;
                free(f);
                vm_set_last_error(ctx, w32_errno_to_win32(e));
                return W32_INVALID_HANDLE_VALUE;
            }
        }
        uint32_t h = w32_handle_alloc(W32_HT_FILE, f, file_obj_close);
        if (!h) {
            file_obj_close(f);
            vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
            return W32_INVALID_HANDLE_VALUE;
        }
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        return h;
    }

    char host_path[2048];
    if (!w32_map_path(win_path, host_path, sizeof(host_path), want_write)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        return W32_INVALID_HANDLE_VALUE;
    }

    struct stat st;
    bool existed = (stat(host_path, &st) == 0);

    if (existed && S_ISDIR(st.st_mode)) {
        if ((flags & FILE_FLAG_BACKUP_SEMANTICS) || access == 0u) {
            int fd = open(host_path, O_RDONLY | O_DIRECTORY);
            if (fd < 0) {
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                return W32_INVALID_HANDLE_VALUE;
            }
            W32FileObj *f = (W32FileObj *)calloc(1, sizeof(W32FileObj));
            if (!f) {
                close(fd);
                vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
                return W32_INVALID_HANDLE_VALUE;
            }
            f->fd     = fd;
            f->is_dir = true;
            snprintf(f->host_path, sizeof(f->host_path), "%s", host_path);
            uint32_t h = w32_handle_alloc(W32_HT_FILE, f, file_obj_close);
            if (!h) {
                file_obj_close(f);
                vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
                return W32_INVALID_HANDLE_VALUE;
            }
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            return h;
        }
        vm_set_last_error(ctx, W32_ERROR_ACCESS_DENIED);
        return W32_INVALID_HANDLE_VALUE;
    }

    int oflags = (want_read && want_write) ? O_RDWR : (want_write ? O_WRONLY : O_RDONLY);
    if ((access & FILE_APPEND_DATA_F) &&
        !(access & (GENERIC_WRITE_F | GENERIC_ALL_F | FILE_WRITE_DATA_F))) {
        oflags |= O_APPEND;
    }
    switch (disp) {
        case 1u: /* CREATE_NEW */
            oflags |= O_CREAT | O_EXCL;
            break;
        case 2u: /* CREATE_ALWAYS */
            oflags |= O_CREAT | O_TRUNC;
            break;
        case 3u: /* OPEN_EXISTING */
            break;
        case 4u: /* OPEN_ALWAYS */
            oflags |= O_CREAT;
            break;
        case 5u: /* TRUNCATE_EXISTING */
            oflags |= O_TRUNC;
            break;
        default:
            vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
            return W32_INVALID_HANDLE_VALUE;
    }

    if (want_write) {
        ensure_parent_dir_if_save(host_path);
    }

    int fd = open(host_path, oflags, 0664);
    if (fd < 0) {
        int e = errno;
        uint32_t werr = (disp == 1u && e == EEXIST) ? W32_ERROR_FILE_EXISTS : w32_errno_to_win32(e);
        vm_set_last_error(ctx, werr);
        VM_TRACE("[kernel_fs] CreateFile FAIL '%s' -> '%s' (disp=%u, errno=%d)",
                 win_path, host_path, disp, e);
        return W32_INVALID_HANDLE_VALUE;
    }

    W32FileObj *f = (W32FileObj *)calloc(1, sizeof(W32FileObj));
    if (!f) {
        close(fd);
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        return W32_INVALID_HANDLE_VALUE;
    }
    f->fd              = fd;
    f->delete_on_close = (flags & FILE_FLAG_DELETE_ON_CLOSE) != 0;
    snprintf(f->host_path, sizeof(f->host_path), "%s", host_path);

    uint32_t h = w32_handle_alloc(W32_HT_FILE, f, file_obj_close);
    if (!h) {
        file_obj_close(f);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        return W32_INVALID_HANDLE_VALUE;
    }

    if ((disp == 2u || disp == 4u) && existed) {
        vm_set_last_error(ctx, W32_ERROR_ALREADY_EXISTS);
    } else {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    }
    VM_TRACE("[kernel_fs] CreateFile OK '%s' -> '%s' h=0x%x", win_path, host_path, h);
    return h;
}

static bool impl_build_full_path(const char *in_path, char *out, size_t out_cap) {
    if (!in_path || !in_path[0] || !out || out_cap < 4) return false;

    /* Preserve already-POSIX host paths */
    if ((g_vm_save_dir[0] && path_is_under_prefix(in_path, g_vm_save_dir)) ||
        (g_vm_game_dir[0] && path_is_under_prefix(in_path, g_vm_game_dir))) {
        char norm[1536];
        normalize_rel_posix(in_path, norm, sizeof(norm));
        snprintf(out, out_cap, "/%s", norm);
        return true;
    }

    char drive = 'C';
    char combined[1536];

    if (isalpha((unsigned char)in_path[0]) && in_path[1] == ':') {
        drive = (char)toupper((unsigned char)in_path[0]);
        if (in_path[2] == '\\' || in_path[2] == '/') {
            snprintf(combined, sizeof(combined), "%s", in_path + 3);
        } else {
            char cwd[1024];
            get_win_cwd_copy(cwd, sizeof(cwd));
            const char *cwd_rel = (isalpha((unsigned char)cwd[0]) && cwd[1] == ':') ? (cwd + 2) : cwd;
            snprintf(combined, sizeof(combined), "%s/%s", cwd_rel, in_path + 2);
        }
    } else if (in_path[0] == '\\' || in_path[0] == '/') {
        char cwd[1024];
        get_win_cwd_copy(cwd, sizeof(cwd));
        if (isalpha((unsigned char)cwd[0]) && cwd[1] == ':') {
            drive = (char)toupper((unsigned char)cwd[0]);
        }
        snprintf(combined, sizeof(combined), "%s", in_path + 1);
    } else {
        char cwd[1024];
        get_win_cwd_copy(cwd, sizeof(cwd));
        if (isalpha((unsigned char)cwd[0]) && cwd[1] == ':') {
            drive = (char)toupper((unsigned char)cwd[0]);
        }
        const char *cwd_rel = (isalpha((unsigned char)cwd[0]) && cwd[1] == ':') ? (cwd + 2) : cwd;
        snprintf(combined, sizeof(combined), "%s/%s", cwd_rel, in_path);
    }

    bool trailing_sep = false;
    size_t in_len = strlen(in_path);
    if (in_len > 0 && (in_path[in_len - 1] == '\\' || in_path[in_len - 1] == '/')) {
        trailing_sep = true;
    }

    char norm[1024];
    normalize_rel_posix(combined, norm, sizeof(norm));
    for (char *p = norm; *p; p++) {
        if (*p == '/') *p = '\\';
    }

    if (norm[0] == '\0') {
        snprintf(out, out_cap, "%c:\\", drive);
    } else if (trailing_sep) {
        snprintf(out, out_cap, "%c:\\%s\\", drive, norm);
    } else {
        snprintf(out, out_cap, "%c:\\%s", drive, norm);
    }
    return true;
}

static uint32_t g_temp_seq = 0;

static uint32_t impl_get_temp_file_name(X86Ctx *ctx, const char *dir_path,
                                        const char *prefix_str, uint32_t unique,
                                        char *out_win_path, size_t out_cap) {
    if (!dir_path || !dir_path[0]) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        return 0;
    }

    char pfx[4] = "tmp";
    if (prefix_str && prefix_str[0]) {
        size_t i = 0;
        while (i < 3 && prefix_str[i]) {
            pfx[i] = prefix_str[i];
            i++;
        }
        pfx[i] = '\0';
    }

    char dir_clean[1024];
    snprintf(dir_clean, sizeof(dir_clean), "%s", dir_path);
    size_t dlen = strlen(dir_clean);
    while (dlen > 1 && (dir_clean[dlen - 1] == '\\' || dir_clean[dlen - 1] == '/')) {
        if (dlen == 3 && dir_clean[1] == ':') break;
        dir_clean[--dlen] = '\0';
    }
    const char *sep = (dlen > 0 && (dir_clean[dlen - 1] == '\\' || dir_clean[dlen - 1] == '/')) ? "" : "\\";

    if (unique != 0u) {
        uint16_t u16 = (uint16_t)(unique & 0xFFFFu);
        snprintf(out_win_path, out_cap, "%s%s%s%04X.TMP", dir_clean, sep, pfx, (unsigned)u16);
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        return u16;
    }

    for (int attempt = 0; attempt < 256; attempt++) {
        uint32_t seq = __atomic_add_fetch(&g_temp_seq, 1u, __ATOMIC_RELAXED);
        uint16_t u16 = (uint16_t)((seq & 0xFFFFu) ? (seq & 0xFFFFu) : 1u);
        snprintf(out_win_path, out_cap, "%s%s%s%04X.TMP", dir_clean, sep, pfx, (unsigned)u16);

        char host_path[2048];
        if (!w32_map_path(out_win_path, host_path, sizeof(host_path), true)) {
            vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
            return 0;
        }
        ensure_parent_dir_if_save(host_path);
        int fd = open(host_path, O_CREAT | O_EXCL | O_RDWR, 0664);
        if (fd >= 0) {
            close(fd);
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            return u16;
        }
        if (errno != EEXIST) {
            vm_set_last_error(ctx, w32_errno_to_win32(errno));
            return 0;
        }
    }

    vm_set_last_error(ctx, W32_ERROR_FILE_EXISTS);
    return 0;
}

static uint32_t impl_move_file(X86Ctx *ctx, const char *src_win, const char *dst_win) {
    if (!src_win || !dst_win) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        return 0;
    }
    char src_host[2048], dst_host[2048];
    if (!w32_map_path(src_win, src_host, sizeof(src_host), true) ||
        !w32_map_path(dst_win, dst_host, sizeof(dst_host), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        return 0;
    }
    ensure_parent_dir_if_save(dst_host);
    if (rename(src_host, dst_host) == 0) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        return 1;
    }
    if (errno == EXDEV) {
        if (copy_host_file(src_host, dst_host)) {
            unlink(src_host);
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            return 1;
        }
    }
    vm_set_last_error(ctx, w32_errno_to_win32(errno));
    return 0;
}

static uint32_t impl_create_directory(X86Ctx *ctx, const char *win_path) {
    if (!win_path || !win_path[0]) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        return 0;
    }
    char host_path[2048];
    if (!w32_map_path(win_path, host_path, sizeof(host_path), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        return 0;
    }
    struct stat st;
    if (stat(host_path, &st) == 0) {
        vm_set_last_error(ctx, W32_ERROR_ALREADY_EXISTS);
        return 0;
    }
    ensure_parent_dir_if_save(host_path);
    if (mkdir(host_path, 0775) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        return 0;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    return 1;
}

/* ============================================================================
 * 7. Win32 kernel32.dll Thunk Implementations (45 symbols)
 * ============================================================================ */

static void k32_CloseHandle(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    if (h == W32_INVALID_HANDLE_VALUE || h == 0xFFFFFFFEu ||
        h == W32_STD_INPUT_HANDLE || h == W32_STD_OUTPUT_HANDLE ||
        h == W32_STD_ERROR_HANDLE) {
        vm_ret_stdcall(ctx, 1u, 1);
        return;
    }
    if (w32_handle_type(h, NULL) == W32_HT_STDIO) {
        vm_ret_stdcall(ctx, 1u, 1);
        return;
    }
    if (w32_handle_close(h)) {
        vm_ret_stdcall(ctx, 1u, 1);
    } else {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 1);
    }
}

static void k32_CopyFileA(X86Ctx *ctx) {
    const char *src = vm_cstr(vm_arg(ctx, 0));
    const char *dst = vm_cstr(vm_arg(ctx, 1));
    uint32_t fail_if_exists = vm_arg(ctx, 2);

    if (!src || !dst) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    char src_host[2048], dst_host[2048];
    if (!w32_map_path(src, src_host, sizeof(src_host), false) ||
        !w32_map_path(dst, dst_host, sizeof(dst_host), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }

    if (fail_if_exists) {
        struct stat st;
        if (stat(dst_host, &st) == 0) {
            vm_set_last_error(ctx, W32_ERROR_FILE_EXISTS);
            vm_ret_stdcall(ctx, 0u, 3);
            return;
        }
    }

    if (copy_host_file(src_host, dst_host)) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 3);
    } else {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 3);
    }
}

static void k32_CreateFileA(X86Ctx *ctx) {
    const char *path = vm_cstr(vm_arg(ctx, 0));
    uint32_t h = impl_create_file(ctx, path,
                                  vm_arg(ctx, 1), vm_arg(ctx, 2), vm_arg(ctx, 3),
                                  vm_arg(ctx, 4), vm_arg(ctx, 5), vm_arg(ctx, 6));
    if (path && strstr(path, "LB3Audit") != NULL) {
        VM_LOG("[audit] CreateFileA('%s') -> handle=0x%X", path, h);
    }
    vm_ret_stdcall(ctx, h, 7);
}

static void k32_CreateFileW(X86Ctx *ctx) {
    char utf8[1024];
    w32_read_wstr(vm_arg(ctx, 0), utf8, sizeof(utf8));
    uint32_t h = impl_create_file(ctx, utf8,
                                  vm_arg(ctx, 1), vm_arg(ctx, 2), vm_arg(ctx, 3),
                                  vm_arg(ctx, 4), vm_arg(ctx, 5), vm_arg(ctx, 6));
    vm_ret_stdcall(ctx, h, 7);
}

static void k32_CreateFileMappingA(X86Ctx *ctx) {
    uint32_t h_file   = vm_arg(ctx, 0);
    /* uint32_t sec   = vm_arg(ctx, 1); */
    uint32_t protect  = vm_arg(ctx, 2) & 0xFFu;
    uint32_t max_hi   = vm_arg(ctx, 3);
    uint32_t max_lo   = vm_arg(ctx, 4);
    /* uint32_t name  = vm_arg(ctx, 5); */

    uint64_t req_size = ((uint64_t)max_hi << 32) | (uint64_t)max_lo;
    bool writable = (protect == 0x04u || protect == 0x40u); /* PAGE_READWRITE / PAGE_EXECUTE_READWRITE */

    int dup_fd = -1;
    uint64_t map_size = req_size;

    if (h_file != W32_INVALID_HANDLE_VALUE) {
        W32FileObj *f = (W32FileObj *)w32_handle_get(h_file, W32_HT_FILE);
        if (!f || f->fd < 0) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
            vm_ret_stdcall(ctx, 0u, 6);
            return;
        }
        dup_fd = dup(f->fd);
        if (dup_fd < 0) {
            vm_set_last_error(ctx, w32_errno_to_win32(errno));
            vm_ret_stdcall(ctx, 0u, 6);
            return;
        }
        struct stat st;
        if (fstat(dup_fd, &st) != 0) {
            int e = errno;
            close(dup_fd);
            vm_set_last_error(ctx, w32_errno_to_win32(e));
            vm_ret_stdcall(ctx, 0u, 6);
            return;
        }
        if (map_size == 0) {
            map_size = (uint64_t)st.st_size;
        } else if (writable && map_size > (uint64_t)st.st_size) {
            if (ftruncate(dup_fd, (off_t)map_size) != 0) {
                int e = errno;
                close(dup_fd);
                vm_set_last_error(ctx, w32_errno_to_win32(e));
                vm_ret_stdcall(ctx, 0u, 6);
                return;
            }
        }
    } else if (map_size == 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    W32MappingObj *mo = (W32MappingObj *)calloc(1, sizeof(W32MappingObj));
    if (!mo) {
        if (dup_fd >= 0) close(dup_fd);
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }
    mo->fd       = dup_fd;
    mo->size     = map_size;
    mo->writable = writable;

    uint32_t hm = w32_handle_alloc(W32_HT_MAPPING, mo, mapping_obj_close);
    if (!hm) {
        mapping_obj_close(mo);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, hm, 6);
}

static void k32_MapViewOfFile(X86Ctx *ctx) {
    uint32_t h_map  = vm_arg(ctx, 0);
    uint32_t access = vm_arg(ctx, 1);
    uint32_t off_hi = vm_arg(ctx, 2);
    uint32_t off_lo = vm_arg(ctx, 3);
    uint32_t nbytes = vm_arg(ctx, 4);

    W32MappingObj *mo = (W32MappingObj *)w32_handle_get(h_map, W32_HT_MAPPING);
    if (!mo) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    uint64_t offset = ((uint64_t)off_hi << 32) | (uint64_t)off_lo;
    if (offset > mo->size) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    uint64_t avail = mo->size - offset;
    uint32_t map_len = (nbytes == 0u || (uint64_t)nbytes > avail) ? (uint32_t)avail : nbytes;
    uint32_t alloc_len = (map_len > 0u) ? map_len : 4096u;

    uint32_t va = vm_valloc(0u, alloc_len);
    if (!va) {
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    if (mo->fd >= 0 && map_len > 0u) {
        uint8_t *dst = (uint8_t *)vm_ptr(va);
        size_t total = 0;
        while (total < map_len) {
            ssize_t r = pread(mo->fd, dst + total, map_len - total, (off_t)(offset + total));
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            total += (size_t)r;
        }
    }

    /* FILE_MAP_WRITE (0x0002); note FILE_MAP_ALL_ACCESS (0x000F001F) includes bit 0x0001 */
    bool view_writable = mo->writable && ((access & 0x0002u) != 0);
    W32MapView *mv = (W32MapView *)calloc(1, sizeof(W32MapView));
    if (!mv) {
        vm_vfree(va);
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }
    mv->va       = va;
    mv->size     = map_len;
    mv->offset   = offset;
    mv->fd       = (view_writable && mo->fd >= 0) ? dup(mo->fd) : -1;
    mv->writable = view_writable && (mv->fd >= 0);

    pthread_mutex_lock(&g_views_lock);
    mv->next     = g_views_head;
    g_views_head = mv;
    pthread_mutex_unlock(&g_views_lock);

    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, va, 5);
}

static void k32_UnmapViewOfFile(X86Ctx *ctx) {
    uint32_t base_va = vm_arg(ctx, 0);
    if (!base_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }

    W32MapView *found = NULL;
    pthread_mutex_lock(&g_views_lock);
    W32MapView **pp = &g_views_head;
    while (*pp) {
        if ((*pp)->va == base_va) {
            found = *pp;
            *pp   = found->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_views_lock);

    if (!found) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }

    if (found->writable && found->fd >= 0 && found->size > 0u) {
        const uint8_t *src = (const uint8_t *)vm_ptr(found->va);
        size_t total = 0;
        while (total < found->size) {
            ssize_t w = pwrite(found->fd, src + total, found->size - total,
                               (off_t)(found->offset + total));
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            total += (size_t)w;
        }
    }
    if (found->fd >= 0) close(found->fd);
    vm_vfree(found->va);
    free(found);

    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_CreatePipe(X86Ctx *ctx) {
    uint32_t out_read_va  = vm_arg(ctx, 0);
    uint32_t out_write_va = vm_arg(ctx, 1);
    /* arg2: lpPipeAttributes, arg3: nSize */

    if (!out_read_va || !out_write_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    int fds[2] = { -1, -1 };
    if (pipe(fds) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    W32PipeObj *rp = (W32PipeObj *)calloc(1, sizeof(W32PipeObj));
    W32PipeObj *wp = (W32PipeObj *)calloc(1, sizeof(W32PipeObj));
    if (!rp || !wp) {
        free(rp);
        free(wp);
        close(fds[0]);
        close(fds[1]);
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    rp->fd = fds[0]; rp->is_write = false; pthread_mutex_init(&rp->lock, NULL);
    wp->fd = fds[1]; wp->is_write = true;  pthread_mutex_init(&wp->lock, NULL);

    uint32_t hr = w32_handle_alloc(W32_HT_PIPE, rp, pipe_obj_close);
    uint32_t hw = w32_handle_alloc(W32_HT_PIPE, wp, pipe_obj_close);
    if (!hr || !hw) {
        if (hr) w32_handle_close(hr); else pipe_obj_close(rp);
        if (hw) w32_handle_close(hw); else pipe_obj_close(wp);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    vm_w32(out_read_va,  hr);
    vm_w32(out_write_va, hw);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 4);
}

static void k32_PeekNamedPipe(X86Ctx *ctx) {
    uint32_t h_pipe        = vm_arg(ctx, 0);
    uint32_t buf_va        = vm_arg(ctx, 1);
    uint32_t buf_size      = vm_arg(ctx, 2);
    uint32_t out_read_va   = vm_arg(ctx, 3);
    uint32_t out_avail_va  = vm_arg(ctx, 4);
    uint32_t out_left_va   = vm_arg(ctx, 5);

    W32PipeObj *po = (W32PipeObj *)w32_handle_get(h_pipe, W32_HT_PIPE);
    if (!po || po->fd < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 6);
        return;
    }

    pthread_mutex_lock(&po->lock);

    int kern_avail = 0;
    if (ioctl(po->fd, FIONREAD, &kern_avail) < 0 || kern_avail < 0) {
        kern_avail = 0;
    }

    uint32_t bytes_copied = 0;
    if (buf_va && buf_size > 0u) {
        if (po->peek_len < buf_size && kern_avail > 0) {
            size_t need = buf_size - po->peek_len;
            if (need > (size_t)kern_avail) need = (size_t)kern_avail;
            size_t new_cap = po->peek_len + need;
            if (new_cap > po->peek_cap) {
                uint8_t *nb = (uint8_t *)realloc(po->peek_buf, new_cap);
                if (nb) {
                    po->peek_buf = nb;
                    po->peek_cap = new_cap;
                } else {
                    need = 0;
                }
            }
            if (need > 0) {
                int old_fl = fcntl(po->fd, F_GETFL, 0);
                if (old_fl >= 0) fcntl(po->fd, F_SETFL, old_fl | O_NONBLOCK);
                ssize_t r = read(po->fd, po->peek_buf + po->peek_len, need);
                if (old_fl >= 0) fcntl(po->fd, F_SETFL, old_fl);
                if (r > 0) {
                    po->peek_len += (size_t)r;
                }
                if (ioctl(po->fd, FIONREAD, &kern_avail) < 0 || kern_avail < 0) {
                    kern_avail = 0;
                }
            }
        }
        size_t copy = (po->peek_len < buf_size) ? po->peek_len : (size_t)buf_size;
        if (copy > 0) {
            memcpy(vm_ptr(buf_va), po->peek_buf, copy);
            bytes_copied = (uint32_t)copy;
        }
    }

    size_t total_avail = po->peek_len + (size_t)kern_avail;
    if (total_avail == 0) {
        struct pollfd pfd;
        pfd.fd      = po->fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLHUP) && !(pfd.revents & POLLIN)) {
            pthread_mutex_unlock(&po->lock);
            vm_set_last_error(ctx, W32_ERROR_BROKEN_PIPE);
            vm_ret_stdcall(ctx, 0u, 6);
            return;
        }
    }

    pthread_mutex_unlock(&po->lock);

    if (out_read_va)  vm_w32(out_read_va,  bytes_copied);
    if (out_avail_va) vm_w32(out_avail_va, (uint32_t)total_avail);
    if (out_left_va)  vm_w32(out_left_va,  (uint32_t)total_avail);

    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 6);
}

static void k32_DeleteFileA(X86Ctx *ctx) {
    const char *path = vm_cstr(vm_arg(ctx, 0));
    char host[2048];
    if (!path || !w32_map_path(path, host, sizeof(host), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    if (unlink(host) == 0) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 1);
    } else {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 1);
    }
}

static void k32_DeleteFileW(X86Ctx *ctx) {
    char utf8[1024];
    w32_read_wstr(vm_arg(ctx, 0), utf8, sizeof(utf8));
    char host[2048];
    if (!utf8[0] || !w32_map_path(utf8, host, sizeof(host), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    if (unlink(host) == 0) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 1);
    } else {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 1);
    }
}

static bool find_advance(W32FindObj *fo, uint32_t data_va) {
    if (!fo || !fo->dir) return false;
    struct dirent *de;
    while ((de = readdir(fo->dir)) != NULL) {
        if ((strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) &&
            fo->pattern[0] != '.') {
            continue;
        }
        if (!win32_glob_match(fo->pattern, de->d_name)) continue;

        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", fo->host_dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) {
            memset(&st, 0, sizeof(st));
        }
        fill_find_data(data_va, de->d_name, &st);
        return true;
    }
    return false;
}

static void k32_FindFirstFileA(X86Ctx *ctx) {
    const char *spec = vm_cstr(vm_arg(ctx, 0));
    uint32_t data_va = vm_arg(ctx, 1);

    if (!spec || !spec[0] || !data_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
        return;
    }

    bool has_wild = (strchr(spec, '*') != NULL || strchr(spec, '?') != NULL);
    if (!has_wild) {
        char host[2048];
        struct stat st;
        if (!w32_map_path(spec, host, sizeof(host), false) || stat(host, &st) != 0) {
            vm_set_last_error(ctx, W32_ERROR_FILE_NOT_FOUND);
            vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
            return;
        }
        const char *base = strrchr(host, '/');
        base = base ? (base + 1) : host;
        fill_find_data(data_va, base, &st);

        W32FindObj *fo = (W32FindObj *)calloc(1, sizeof(W32FindObj));
        if (!fo) {
            vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
            vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
            return;
        }
        fo->single_done = true;
        uint32_t h = w32_handle_alloc(W32_HT_FIND, fo, find_obj_close);
        if (!h) {
            find_obj_close(fo);
            vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
            vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
            return;
        }
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, h, 2);
        return;
    }

    /* Split into directory and wildcard pattern */
    const char *last_sep = NULL;
    for (const char *p = spec; *p; p++) {
        if (*p == '\\' || *p == '/') last_sep = p;
    }

    char dir_part[1024];
    const char *pat_part = spec;
    if (!last_sep) {
        snprintf(dir_part, sizeof(dir_part), ".");
    } else {
        size_t dlen = (size_t)(last_sep - spec);
        if (dlen == 0) {
            snprintf(dir_part, sizeof(dir_part), "\\");
        } else {
            if (dlen >= sizeof(dir_part) - 2) dlen = sizeof(dir_part) - 2;
            memcpy(dir_part, spec, dlen);
            dir_part[dlen] = '\0';
            if (dlen == 2 && dir_part[1] == ':') {
                dir_part[2] = '\\';
                dir_part[3] = '\0';
            }
        }
        pat_part = last_sep + 1;
    }

    char host_dir[1024];
    if (!w32_map_path(dir_part, host_dir, sizeof(host_dir), false)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
        return;
    }

    DIR *d = opendir(host_dir);
    if (!d) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
        return;
    }

    W32FindObj *fo = (W32FindObj *)calloc(1, sizeof(W32FindObj));
    if (!fo) {
        closedir(d);
        vm_set_last_error(ctx, W32_ERROR_NOT_ENOUGH_MEMORY);
        vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
        return;
    }
    fo->dir = d;
    snprintf(fo->host_dir, sizeof(fo->host_dir), "%s", host_dir);
    snprintf(fo->pattern,  sizeof(fo->pattern),  "%s", pat_part[0] ? pat_part : "*");

    if (!find_advance(fo, data_va)) {
        find_obj_close(fo);
        vm_set_last_error(ctx, W32_ERROR_FILE_NOT_FOUND);
        vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
        return;
    }

    uint32_t h = w32_handle_alloc(W32_HT_FIND, fo, find_obj_close);
    if (!h) {
        find_obj_close(fo);
        vm_set_last_error(ctx, W32_ERROR_TOO_MANY_OPEN_FILES);
        vm_ret_stdcall(ctx, W32_INVALID_HANDLE_VALUE, 2);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, h, 2);
}

static void k32_FindNextFileA(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t data_va = vm_arg(ctx, 1);

    W32FindObj *fo = (W32FindObj *)w32_handle_get(h, W32_HT_FIND);
    if (!fo || !data_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    if (fo->single_done || !find_advance(fo, data_va)) {
        vm_set_last_error(ctx, W32_ERROR_NO_MORE_FILES);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_FindClose(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    if (w32_handle_type(h, NULL) != W32_HT_FIND || !w32_handle_close(h)) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_FlushFileBuffers(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    void *obj = NULL;
    W32HandleType ht = w32_handle_type(h, &obj);

    if (ht == W32_HT_STDIO || h == W32_STD_OUTPUT_HANDLE || h == W32_STD_ERROR_HANDLE) {
        fflush(stdout);
        fflush(stderr);
        vm_ret_stdcall(ctx, 1u, 1);
        return;
    }
    if (ht == W32_HT_PIPE) {
        vm_ret_stdcall(ctx, 1u, 1);
        return;
    }
    if (ht == W32_HT_FILE) {
        W32FileObj *f = (W32FileObj *)obj;
        if (f->is_console) {
            fflush(stderr);
            vm_ret_stdcall(ctx, 1u, 1);
            return;
        }
        if (f->fd >= 0) {
            if (fsync(f->fd) != 0 && errno != EINVAL && errno != EROFS) {
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                vm_ret_stdcall(ctx, 0u, 1);
                return;
            }
            vm_ret_stdcall(ctx, 1u, 1);
            return;
        }
    }
    vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
    vm_ret_stdcall(ctx, 0u, 1);
}

static void k32_GetConsoleCP(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_CP_UTF8, 0);
}

static void k32_GetConsoleMode(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t mode_va = vm_arg(ctx, 1);

    void *obj = NULL;
    W32HandleType ht = w32_handle_type(h, &obj);
    bool is_con = (ht == W32_HT_STDIO) ||
                  (h == W32_STD_INPUT_HANDLE || h == W32_STD_OUTPUT_HANDLE || h == W32_STD_ERROR_HANDLE) ||
                  (ht == W32_HT_FILE && obj && ((W32FileObj *)obj)->is_console);
    if (!is_con) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    if (mode_va) {
        vm_w32(mode_va, 0x0003u); /* ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT */
    }
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_WriteConsoleW(X86Ctx *ctx) {
    uint32_t h          = vm_arg(ctx, 0);
    uint32_t buf_va     = vm_arg(ctx, 1);
    uint32_t nchars     = vm_arg(ctx, 2);
    uint32_t written_va = vm_arg(ctx, 3);
    /* arg4: lpReserved */

    FILE *fp = stderr;
    void *obj = NULL;
    W32HandleType ht = w32_handle_type(h, &obj);
    if (ht == W32_HT_STDIO && obj && !((W32StdioObj *)obj)->is_stderr) {
        fp = stdout;
    } else if (h == W32_STD_OUTPUT_HANDLE) {
        fp = stdout;
    }

    if (buf_va && nchars > 0u) {
        const uint16_t *wsrc = (const uint16_t *)vm_ptr(buf_va);
        size_t need = nchars * 4u + 1u;
        char stack_buf[1024];
        char *out = (need <= sizeof(stack_buf)) ? stack_buf : (char *)malloc(need);
        if (out) {
            size_t nb = w32_utf16_to_utf8(wsrc, (int)nchars, out, need);
            if (nb > 0) {
                fwrite(out, 1, nb, fp);
                fflush(fp);
            }
            if (out != stack_buf) free(out);
        }
    }

    if (written_va) vm_w32(written_va, nchars);
    vm_ret_stdcall(ctx, 1u, 5);
}

static void k32_GetStdHandle(X86Ctx *ctx) {
    ensure_stdio_init();
    uint32_t which = vm_arg(ctx, 0);
    uint32_t ret = W32_INVALID_HANDLE_VALUE;

    pthread_mutex_lock(&g_stdio_lock);
    if (which == W32_STD_INPUT_HANDLE)       ret = g_std_handles[0];
    else if (which == W32_STD_OUTPUT_HANDLE) ret = g_std_handles[1];
    else if (which == W32_STD_ERROR_HANDLE)  ret = g_std_handles[2];
    pthread_mutex_unlock(&g_stdio_lock);

    if (ret == W32_INVALID_HANDLE_VALUE) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
    }
    vm_ret_stdcall(ctx, ret, 1);
}

static void k32_SetStdHandle(X86Ctx *ctx) {
    ensure_stdio_init();
    uint32_t which = vm_arg(ctx, 0);
    uint32_t h     = vm_arg(ctx, 1);
    uint32_t ok    = 1u;

    pthread_mutex_lock(&g_stdio_lock);
    if (which == W32_STD_INPUT_HANDLE)       g_std_handles[0] = h;
    else if (which == W32_STD_OUTPUT_HANDLE) g_std_handles[1] = h;
    else if (which == W32_STD_ERROR_HANDLE)  g_std_handles[2] = h;
    else ok = 0u;
    pthread_mutex_unlock(&g_stdio_lock);

    if (!ok) vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
    vm_ret_stdcall(ctx, ok, 2);
}

static void k32_GetCurrentDirectoryA(X86Ctx *ctx) {
    uint32_t cap    = vm_arg(ctx, 0);
    uint32_t buf_va = vm_arg(ctx, 1);

    char cwd[1024];
    get_win_cwd_copy(cwd, sizeof(cwd));
    uint32_t len = (uint32_t)strlen(cwd);

    if (!buf_va || cap <= len) {
        vm_ret_stdcall(ctx, len + 1u, 2);
        return;
    }
    memcpy(vm_ptr(buf_va), cwd, len + 1u);
    vm_ret_stdcall(ctx, len, 2);
}

static void k32_SetCurrentDirectoryA(X86Ctx *ctx) {
    const char *path = vm_cstr(vm_arg(ctx, 0));
    if (!path || !path[0]) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    char host[2048];
    struct stat st;
    if (!w32_map_path(path, host, sizeof(host), false) ||
        stat(host, &st) != 0 || !S_ISDIR(st.st_mode)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    char full[1024];
    if (impl_build_full_path(path, full, sizeof(full))) {
        size_t flen = strlen(full);
        while (flen > 3 && full[flen - 1] == '\\') {
            full[--flen] = '\0';
        }
        pthread_mutex_lock(&g_cwd_lock);
        snprintf(g_win_cwd, sizeof(g_win_cwd), "%s", full);
        pthread_mutex_unlock(&g_cwd_lock);
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 1);
}

static void k32_GetFileAttributesA(X86Ctx *ctx) {
    const char *path = vm_cstr(vm_arg(ctx, 0));
    char host[2048];
    struct stat st;
    if (!path || !w32_map_path(path, host, sizeof(host), false)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, INVALID_FILE_ATTRIBUTES, 1);
        return;
    }
    if (stat(host, &st) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, INVALID_FILE_ATTRIBUTES, 1);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, stat_to_win32_attrs(&st), 1);
}

static void k32_SetFileAttributesA(X86Ctx *ctx) {
    const char *path  = vm_cstr(vm_arg(ctx, 0));
    uint32_t    attrs = vm_arg(ctx, 1);
    char host[2048];
    struct stat st;
    if (!path || !w32_map_path(path, host, sizeof(host), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    if (stat(host, &st) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        mode_t mode = st.st_mode;
        if (attrs & FILE_ATTRIBUTE_READONLY) {
            mode &= ~(mode_t)0222;
        } else {
            mode |= (mode_t)0200;
        }
        (void)chmod(host, mode);
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_GetFileInformationByHandle(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t info_va = vm_arg(ctx, 1);

    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0 || !info_va) {
        vm_set_last_error(ctx, f ? W32_ERROR_INVALID_PARAMETER : W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }

    struct stat st;
    if (fstat(f->fd, &st) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }

    memset(vm_ptr(info_va), 0, 52u);
    uint64_t fsize = S_ISDIR(st.st_mode) ? 0ULL : (uint64_t)st.st_size;
    uint64_t ino   = (uint64_t)st.st_ino;

    vm_w32(info_va + 0u,  stat_to_win32_attrs(&st));
    write_filetime(info_va + 4u,  w32_unix_ns_to_filetime(st.st_ctim.tv_sec, st.st_ctim.tv_nsec));
    write_filetime(info_va + 12u, w32_unix_ns_to_filetime(st.st_atim.tv_sec, st.st_atim.tv_nsec));
    write_filetime(info_va + 20u, w32_unix_ns_to_filetime(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    vm_w32(info_va + 28u, st.st_dev ? (uint32_t)st.st_dev : 0x4C423300u);
    vm_w32(info_va + 32u, (uint32_t)(fsize >> 32));
    vm_w32(info_va + 36u, (uint32_t)(fsize & 0xFFFFFFFFu));
    vm_w32(info_va + 40u, st.st_nlink ? (uint32_t)st.st_nlink : 1u);
    vm_w32(info_va + 44u, (uint32_t)(ino >> 32));
    vm_w32(info_va + 48u, (uint32_t)(ino & 0xFFFFFFFFu));

    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_GetFileSize(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t high_va = vm_arg(ctx, 1);

    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 2);
        return;
    }
    struct stat st;
    if (fstat(f->fd, &st) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 2);
        return;
    }
    uint64_t sz = (uint64_t)st.st_size;
    if (high_va) vm_w32(high_va, (uint32_t)(sz >> 32));
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, (uint32_t)(sz & 0xFFFFFFFFu), 2);
}

static void k32_GetFileSizeEx(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t size_va = vm_arg(ctx, 1);

    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0 || !size_va) {
        vm_set_last_error(ctx, f ? W32_ERROR_INVALID_PARAMETER : W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    struct stat st;
    if (fstat(f->fd, &st) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 2);
        return;
    }
    vm_w64(size_va, (uint64_t)st.st_size);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 2);
}

static void k32_GetFileType(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    if (h == W32_STD_INPUT_HANDLE || h == W32_STD_OUTPUT_HANDLE || h == W32_STD_ERROR_HANDLE) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, FILE_TYPE_CHAR, 1);
        return;
    }
    void *obj = NULL;
    W32HandleType ht = w32_handle_type(h, &obj);
    uint32_t ret = FILE_TYPE_UNKNOWN;
    switch (ht) {
        case W32_HT_FILE:
            ret = (obj && ((W32FileObj *)obj)->is_console) ? FILE_TYPE_CHAR : FILE_TYPE_DISK;
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            break;
        case W32_HT_PIPE:
            ret = FILE_TYPE_PIPE;
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            break;
        case W32_HT_STDIO:
            ret = FILE_TYPE_CHAR;
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            break;
        default:
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
            break;
    }
    vm_ret_stdcall(ctx, ret, 1);
}

static void k32_GetFullPathNameA(X86Ctx *ctx) {
    const char *in_path   = vm_cstr(vm_arg(ctx, 0));
    uint32_t    cap       = vm_arg(ctx, 1);
    uint32_t    buf_va    = vm_arg(ctx, 2);
    uint32_t    filepart  = vm_arg(ctx, 3);

    char full[1024];
    if (!impl_build_full_path(in_path, full, sizeof(full))) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    uint32_t len = (uint32_t)strlen(full);
    if (!buf_va || cap <= len) {
        vm_ret_stdcall(ctx, len + 1u, 4);
        return;
    }
    memcpy(vm_ptr(buf_va), full, len + 1u);
    if (filepart) {
        const char *sep = NULL;
        for (const char *p = full; *p; p++) {
            if (*p == '\\' || *p == '/') sep = p;
        }
        if (sep && sep[1] != '\0') {
            vm_w32(filepart, buf_va + (uint32_t)((sep + 1) - full));
        } else if (sep && sep[1] == '\0') {
            vm_w32(filepart, 0u);
        } else {
            vm_w32(filepart, buf_va);
        }
    }
    vm_ret_stdcall(ctx, len, 4);
}

static void k32_GetFullPathNameW(X86Ctx *ctx) {
    char in_utf8[1024];
    w32_read_wstr(vm_arg(ctx, 0), in_utf8, sizeof(in_utf8));
    uint32_t cap      = vm_arg(ctx, 1);
    uint32_t buf_va   = vm_arg(ctx, 2);
    uint32_t filepart = vm_arg(ctx, 3);

    char full[1024];
    if (!impl_build_full_path(in_utf8, full, sizeof(full))) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    uint32_t wlen = (uint32_t)w32_utf8_to_utf16(full, -1, NULL, 0);
    if (!buf_va || cap <= wlen) {
        vm_ret_stdcall(ctx, wlen + 1u, 4);
        return;
    }
    uint16_t *wdst = (uint16_t *)vm_ptr(buf_va);
    w32_utf8_to_utf16(full, -1, wdst, cap);
    if (filepart) {
        uint32_t last_sep = UINT32_MAX;
        for (uint32_t i = 0; i < wlen; i++) {
            if (wdst[i] == '\\' || wdst[i] == '/') last_sep = i;
        }
        if (last_sep != UINT32_MAX && last_sep + 1u < wlen) {
            vm_w32(filepart, buf_va + (last_sep + 1u) * 2u);
        } else if (last_sep != UINT32_MAX) {
            vm_w32(filepart, 0u);
        } else {
            vm_w32(filepart, buf_va);
        }
    }
    vm_ret_stdcall(ctx, wlen, 4);
}

static void k32_GetLongPathNameA(X86Ctx *ctx) {
    const char *src = vm_cstr(vm_arg(ctx, 0));
    uint32_t dst_va = vm_arg(ctx, 1);
    uint32_t cap    = vm_arg(ctx, 2);

    if (!src) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 3);
        return;
    }
    uint32_t len = (uint32_t)strlen(src);
    if (!dst_va || cap <= len) {
        vm_ret_stdcall(ctx, len + 1u, 3);
        return;
    }
    memcpy(vm_ptr(dst_va), src, len + 1u);
    vm_ret_stdcall(ctx, len, 3);
}

static void k32_GetTempPathA(X86Ctx *ctx) {
    uint32_t cap    = vm_arg(ctx, 0);
    uint32_t buf_va = vm_arg(ctx, 1);

    if (g_vm_save_dir[0]) {
        char tmp_dir[1536];
        snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", g_vm_save_dir);
        w32_mkdir_p(tmp_dir);
    }

    static const char kTempWin[] = "C:\\Temp\\";
    uint32_t len = (uint32_t)(sizeof(kTempWin) - 1u);
    if (!buf_va || cap <= len) {
        vm_ret_stdcall(ctx, len + 1u, 2);
        return;
    }
    memcpy(vm_ptr(buf_va), kTempWin, len + 1u);
    vm_ret_stdcall(ctx, len, 2);
}

static void k32_GetTempFileNameA(X86Ctx *ctx) {
    const char *dir  = vm_cstr(vm_arg(ctx, 0));
    const char *pfx  = vm_cstr(vm_arg(ctx, 1));
    uint32_t unique  = vm_arg(ctx, 2);
    uint32_t out_va  = vm_arg(ctx, 3);

    char out_path[1024];
    uint32_t ret = impl_get_temp_file_name(ctx, dir, pfx, unique, out_path, sizeof(out_path));
    if (ret && out_va) {
        snprintf((char *)vm_ptr(out_va), 260u, "%s", out_path);
    }
    vm_ret_stdcall(ctx, ret, 4);
}

static void k32_GetTempFileNameW(X86Ctx *ctx) {
    char dir[1024], pfx[64];
    w32_read_wstr(vm_arg(ctx, 0), dir, sizeof(dir));
    w32_read_wstr(vm_arg(ctx, 1), pfx, sizeof(pfx));
    uint32_t unique = vm_arg(ctx, 2);
    uint32_t out_va = vm_arg(ctx, 3);

    char out_path[1024];
    uint32_t ret = impl_get_temp_file_name(ctx, dir, pfx, unique, out_path, sizeof(out_path));
    if (ret && out_va) {
        w32_write_wstr(out_va, 260u, out_path);
    }
    vm_ret_stdcall(ctx, ret, 4);
}

static void k32_MoveFileA(X86Ctx *ctx) {
    uint32_t ok = impl_move_file(ctx, vm_cstr(vm_arg(ctx, 0)), vm_cstr(vm_arg(ctx, 1)));
    vm_ret_stdcall(ctx, ok, 2);
}

static void k32_MoveFileW(X86Ctx *ctx) {
    char src[1024], dst[1024];
    w32_read_wstr(vm_arg(ctx, 0), src, sizeof(src));
    w32_read_wstr(vm_arg(ctx, 1), dst, sizeof(dst));
    uint32_t ok = impl_move_file(ctx, src, dst);
    vm_ret_stdcall(ctx, ok, 2);
}

static void k32_ReadFile(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t buf_va  = vm_arg(ctx, 1);
    uint32_t nbytes  = vm_arg(ctx, 2);
    uint32_t read_va = vm_arg(ctx, 3);
    uint32_t ov_va   = vm_arg(ctx, 4);

    if (read_va) vm_w32(read_va, 0u);

    void *obj = NULL;
    W32HandleType ht = w32_handle_type(h, &obj);

    if (ht == W32_HT_STDIO || h == W32_STD_INPUT_HANDLE) {
        if (nbytes == 0u || !buf_va) {
            vm_ret_stdcall(ctx, 1u, 5);
            return;
        }
        int fd = (ht == W32_HT_STDIO && obj) ? ((W32StdioObj *)obj)->fd : STDIN_FILENO;
        ssize_t r;
        do { r = read(fd, vm_ptr(buf_va), nbytes); } while (r < 0 && errno == EINTR);
        if (r < 0) {
            vm_set_last_error(ctx, w32_errno_to_win32(errno));
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }
        if (read_va) vm_w32(read_va, (uint32_t)r);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }

    if (ht == W32_HT_PIPE) {
        W32PipeObj *po = (W32PipeObj *)obj;
        if (!po || po->fd < 0) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }
        if (nbytes == 0u) {
            vm_ret_stdcall(ctx, 1u, 5);
            return;
        }
        if (!buf_va) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }

        uint8_t *dst = (uint8_t *)vm_ptr(buf_va);
        pthread_mutex_lock(&po->lock);
        if (po->peek_len > 0) {
            size_t take = (po->peek_len < nbytes) ? po->peek_len : (size_t)nbytes;
            memcpy(dst, po->peek_buf, take);
            po->peek_len -= take;
            if (po->peek_len > 0) {
                memmove(po->peek_buf, po->peek_buf + take, po->peek_len);
            }
            pthread_mutex_unlock(&po->lock);
            if (read_va) vm_w32(read_va, (uint32_t)take);
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            vm_ret_stdcall(ctx, 1u, 5);
            return;
        }
        pthread_mutex_unlock(&po->lock);

        ssize_t r;
        do { r = read(po->fd, dst, nbytes); } while (r < 0 && errno == EINTR);
        if (r < 0) {
            vm_set_last_error(ctx, w32_errno_to_win32(errno));
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }
        if (r == 0) {
            vm_set_last_error(ctx, W32_ERROR_BROKEN_PIPE);
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }
        if (read_va) vm_w32(read_va, (uint32_t)r);
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }

    if (ht != W32_HT_FILE || !obj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    W32FileObj *f = (W32FileObj *)obj;
    if (f->is_console || nbytes == 0u) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }
    if (f->fd < 0 || !buf_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    uint8_t *dst = (uint8_t *)vm_ptr(buf_va);
    size_t total = 0;

    if (ov_va) {
        uint64_t offset = ((uint64_t)vm_r32(ov_va + 12u) << 32) | (uint64_t)vm_r32(ov_va + 8u);
        while (total < nbytes) {
            ssize_t r = pread(f->fd, dst + total, nbytes - total, (off_t)(offset + total));
            if (r < 0) {
                if (errno == EINTR) continue;
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                vm_ret_stdcall(ctx, 0u, 5);
                return;
            }
            if (r == 0) break;
            total += (size_t)r;
        }
        vm_w32(ov_va + 0u, 0u);
        vm_w32(ov_va + 4u, (uint32_t)total);
    } else {
        while (total < nbytes) {
            ssize_t r = read(f->fd, dst + total, nbytes - total);
            if (r < 0) {
                if (errno == EINTR) continue;
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                vm_ret_stdcall(ctx, 0u, 5);
                return;
            }
            if (r == 0) break;
            total += (size_t)r;
        }
    }

    if (read_va) vm_w32(read_va, (uint32_t)total);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 5);
}

static void k32_WriteFile(X86Ctx *ctx) {
    uint32_t h          = vm_arg(ctx, 0);
    uint32_t buf_va     = vm_arg(ctx, 1);
    uint32_t nbytes     = vm_arg(ctx, 2);
    uint32_t written_va = vm_arg(ctx, 3);
    uint32_t ov_va      = vm_arg(ctx, 4);

    if (written_va) vm_w32(written_va, 0u);

    void *obj = NULL;
    W32HandleType ht = w32_handle_type(h, &obj);

    if (ht == W32_HT_STDIO || h == W32_STD_OUTPUT_HANDLE || h == W32_STD_ERROR_HANDLE) {
        FILE *fp = stderr;
        if (ht == W32_HT_STDIO && obj && !((W32StdioObj *)obj)->is_stderr) {
            fp = stdout;
        } else if (h == W32_STD_OUTPUT_HANDLE) {
            fp = stdout;
        }
        if (buf_va && nbytes > 0u) {
            fwrite(vm_ptr(buf_va), 1, nbytes, fp);
            fflush(fp);
        }
        if (written_va) vm_w32(written_va, nbytes);
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }

    if (ht == W32_HT_PIPE) {
        W32PipeObj *po = (W32PipeObj *)obj;
        if (!po || po->fd < 0) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }
        if (nbytes == 0u) {
            vm_set_last_error(ctx, W32_ERROR_SUCCESS);
            vm_ret_stdcall(ctx, 1u, 5);
            return;
        }
        if (!buf_va) {
            vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
            vm_ret_stdcall(ctx, 0u, 5);
            return;
        }
        const uint8_t *src = (const uint8_t *)vm_ptr(buf_va);
        size_t total = 0;
        while (total < nbytes) {
            ssize_t w = write(po->fd, src + total, nbytes - total);
            if (w < 0) {
                if (errno == EINTR) continue;
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                vm_ret_stdcall(ctx, 0u, 5);
                return;
            }
            total += (size_t)w;
        }
        if (written_va) vm_w32(written_va, (uint32_t)total);
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }

    if (ht != W32_HT_FILE || !obj) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    W32FileObj *f = (W32FileObj *)obj;
    if (f->is_console) {
        if (buf_va && nbytes > 0u) {
            fwrite(vm_ptr(buf_va), 1, nbytes, stderr);
            fflush(stderr);
        }
        if (written_va) vm_w32(written_va, nbytes);
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }

    if (nbytes == 0u) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 5);
        return;
    }
    if (f->fd < 0 || !buf_va) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    const uint8_t *src = (const uint8_t *)vm_ptr(buf_va);
    size_t total = 0;

    if (ov_va) {
        uint64_t offset = ((uint64_t)vm_r32(ov_va + 12u) << 32) | (uint64_t)vm_r32(ov_va + 8u);
        while (total < nbytes) {
            ssize_t w = pwrite(f->fd, src + total, nbytes - total, (off_t)(offset + total));
            if (w < 0) {
                if (errno == EINTR) continue;
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                vm_ret_stdcall(ctx, 0u, 5);
                return;
            }
            total += (size_t)w;
        }
        vm_w32(ov_va + 0u, 0u);
        vm_w32(ov_va + 4u, (uint32_t)total);
    } else {
        while (total < nbytes) {
            ssize_t w = write(f->fd, src + total, nbytes - total);
            if (w < 0) {
                if (errno == EINTR) continue;
                vm_set_last_error(ctx, w32_errno_to_win32(errno));
                vm_ret_stdcall(ctx, 0u, 5);
                return;
            }
            total += (size_t)w;
        }
    }

    if (written_va) vm_w32(written_va, (uint32_t)total);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 5);
}

static void k32_RemoveDirectoryA(X86Ctx *ctx) {
    const char *path = vm_cstr(vm_arg(ctx, 0));
    char host[2048];
    if (!path || !w32_map_path(path, host, sizeof(host), true)) {
        vm_set_last_error(ctx, W32_ERROR_PATH_NOT_FOUND);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    if (rmdir(host) == 0) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 1);
    } else {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 1);
    }
}

static void k32_CreateDirectoryA(X86Ctx *ctx) {
    uint32_t ok = impl_create_directory(ctx, vm_cstr(vm_arg(ctx, 0)));
    vm_ret_stdcall(ctx, ok, 2);
}

static void k32_CreateDirectoryW(X86Ctx *ctx) {
    char utf8[1024];
    w32_read_wstr(vm_arg(ctx, 0), utf8, sizeof(utf8));
    uint32_t ok = impl_create_directory(ctx, utf8);
    vm_ret_stdcall(ctx, ok, 2);
}

static void k32_SetEndOfFile(X86Ctx *ctx) {
    uint32_t h = vm_arg(ctx, 0);
    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    off_t cur = lseek(f->fd, 0, SEEK_CUR);
    if (cur < 0 || ftruncate(f->fd, cur) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 1);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 1);
}

static int win32_move_to_whence(uint32_t method) {
    switch (method) {
        case 0u: return SEEK_SET; /* FILE_BEGIN */
        case 1u: return SEEK_CUR; /* FILE_CURRENT */
        case 2u: return SEEK_END; /* FILE_END */
        default: return -1;
    }
}

static void k32_SetFilePointer(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t dist_lo = vm_arg(ctx, 1);
    uint32_t hi_va   = vm_arg(ctx, 2);
    uint32_t method  = vm_arg(ctx, 3);

    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 4);
        return;
    }
    int whence = win32_move_to_whence(method);
    if (whence < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 4);
        return;
    }

    int64_t dist;
    if (hi_va) {
        int32_t dist_hi = (int32_t)vm_r32(hi_va);
        dist = ((int64_t)dist_hi << 32) | (uint64_t)dist_lo;
    } else {
        dist = (int64_t)(int32_t)dist_lo;
    }

    off_t pos = lseek(f->fd, (off_t)dist, whence);
    if (pos < 0) {
        vm_set_last_error(ctx, (errno == EINVAL) ? W32_ERROR_NEGATIVE_SEEK : w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0xFFFFFFFFu, 4);
        return;
    }

    if (hi_va) vm_w32(hi_va, (uint32_t)((uint64_t)pos >> 32));
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, (uint32_t)((uint64_t)pos & 0xFFFFFFFFu), 4);
}

/*
 * SetFilePointerEx(HANDLE hFile [0], LARGE_INTEGER liDist.Low [1],
 *                  liDist.High [2], PLARGE_INTEGER lpNewFilePointer [3],
 *                  DWORD dwMoveMethod [4]) -> 5 x 32-bit stack slots!
 */
static void k32_SetFilePointerEx(X86Ctx *ctx) {
    uint32_t h       = vm_arg(ctx, 0);
    uint32_t dist_lo = vm_arg(ctx, 1);
    int32_t  dist_hi = (int32_t)vm_arg(ctx, 2);
    uint32_t new_va  = vm_arg(ctx, 3);
    uint32_t method  = vm_arg(ctx, 4);

    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }
    int whence = win32_move_to_whence(method);
    if (whence < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_PARAMETER);
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    int64_t dist = ((int64_t)dist_hi << 32) | (uint64_t)dist_lo;
    off_t pos = lseek(f->fd, (off_t)dist, whence);
    if (pos < 0) {
        vm_set_last_error(ctx, (errno == EINVAL) ? W32_ERROR_NEGATIVE_SEEK : w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 5);
        return;
    }

    if (new_va) vm_w64(new_va, (uint64_t)pos);
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 5);
}

static void filetime_to_timespec(uint64_t ft, struct timespec *ts) {
    if (ft == 0) {
        ts->tv_sec  = 0;
        ts->tv_nsec = UTIME_OMIT;
        return;
    }
    int64_t sec  = w32_filetime_to_unix_sec(ft);
    int64_t nsec = (int64_t)((ft % W32_FILETIME_TICKS_PER_SEC) * 100ULL);
    ts->tv_sec   = (time_t)sec;
    ts->tv_nsec  = (long)nsec;
}

static void k32_SetFileTime(X86Ctx *ctx) {
    uint32_t h        = vm_arg(ctx, 0);
    /* uint32_t ct_va = vm_arg(ctx, 1); (POSIX has no mutable birth time) */
    uint32_t at_va    = vm_arg(ctx, 2);
    uint32_t mt_va    = vm_arg(ctx, 3);

    W32FileObj *f = (W32FileObj *)w32_handle_get(h, W32_HT_FILE);
    if (!f || f->fd < 0) {
        vm_set_last_error(ctx, W32_ERROR_INVALID_HANDLE);
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }

    struct timespec ts[2];
    ts[0].tv_sec = 0; ts[0].tv_nsec = UTIME_OMIT;
    ts[1].tv_sec = 0; ts[1].tv_nsec = UTIME_OMIT;

    if (at_va) filetime_to_timespec(vm_r64(at_va), &ts[0]);
    if (mt_va) filetime_to_timespec(vm_r64(mt_va), &ts[1]);

    if (ts[0].tv_nsec == UTIME_OMIT && ts[1].tv_nsec == UTIME_OMIT) {
        vm_set_last_error(ctx, W32_ERROR_SUCCESS);
        vm_ret_stdcall(ctx, 1u, 4);
        return;
    }

    if (futimens(f->fd, ts) != 0) {
        vm_set_last_error(ctx, w32_errno_to_win32(errno));
        vm_ret_stdcall(ctx, 0u, 4);
        return;
    }
    vm_set_last_error(ctx, W32_ERROR_SUCCESS);
    vm_ret_stdcall(ctx, 1u, 4);
}

/* ============================================================================
 * 8. Registration Table
 * ============================================================================ */

static const Win32Export kKernelFsExports[] = {
    { "kernel32.dll", "CloseHandle",                k32_CloseHandle                },
    { "kernel32.dll", "CopyFileA",                  k32_CopyFileA                  },
    { "kernel32.dll", "CreateDirectoryA",           k32_CreateDirectoryA           },
    { "kernel32.dll", "CreateDirectoryW",           k32_CreateDirectoryW           },
    { "kernel32.dll", "CreateFileA",                k32_CreateFileA                },
    { "kernel32.dll", "CreateFileW",                k32_CreateFileW                },
    { "kernel32.dll", "CreateFileMappingA",         k32_CreateFileMappingA         },
    { "kernel32.dll", "CreatePipe",                 k32_CreatePipe                 },
    { "kernel32.dll", "DeleteFileA",                k32_DeleteFileA                },
    { "kernel32.dll", "DeleteFileW",                k32_DeleteFileW                },
    { "kernel32.dll", "FindClose",                  k32_FindClose                  },
    { "kernel32.dll", "FindFirstFileA",             k32_FindFirstFileA             },
    { "kernel32.dll", "FindNextFileA",              k32_FindNextFileA              },
    { "kernel32.dll", "FlushFileBuffers",           k32_FlushFileBuffers           },
    { "kernel32.dll", "GetConsoleCP",               k32_GetConsoleCP               },
    { "kernel32.dll", "GetConsoleMode",             k32_GetConsoleMode             },
    { "kernel32.dll", "GetCurrentDirectoryA",       k32_GetCurrentDirectoryA       },
    { "kernel32.dll", "GetFileAttributesA",         k32_GetFileAttributesA         },
    { "kernel32.dll", "GetFileInformationByHandle", k32_GetFileInformationByHandle },
    { "kernel32.dll", "GetFileSize",                k32_GetFileSize                },
    { "kernel32.dll", "GetFileSizeEx",              k32_GetFileSizeEx              },
    { "kernel32.dll", "GetFileType",                k32_GetFileType                },
    { "kernel32.dll", "GetFullPathNameA",           k32_GetFullPathNameA           },
    { "kernel32.dll", "GetFullPathNameW",           k32_GetFullPathNameW           },
    { "kernel32.dll", "GetLongPathNameA",           k32_GetLongPathNameA           },
    { "kernel32.dll", "GetStdHandle",               k32_GetStdHandle               },
    { "kernel32.dll", "GetTempFileNameA",           k32_GetTempFileNameA           },
    { "kernel32.dll", "GetTempFileNameW",           k32_GetTempFileNameW           },
    { "kernel32.dll", "GetTempPathA",               k32_GetTempPathA               },
    { "kernel32.dll", "MapViewOfFile",              k32_MapViewOfFile              },
    { "kernel32.dll", "MoveFileA",                  k32_MoveFileA                  },
    { "kernel32.dll", "MoveFileW",                  k32_MoveFileW                  },
    { "kernel32.dll", "PeekNamedPipe",              k32_PeekNamedPipe              },
    { "kernel32.dll", "ReadFile",                   k32_ReadFile                   },
    { "kernel32.dll", "RemoveDirectoryA",           k32_RemoveDirectoryA           },
    { "kernel32.dll", "SetCurrentDirectoryA",       k32_SetCurrentDirectoryA       },
    { "kernel32.dll", "SetEndOfFile",               k32_SetEndOfFile               },
    { "kernel32.dll", "SetFileAttributesA",         k32_SetFileAttributesA         },
    { "kernel32.dll", "SetFilePointer",             k32_SetFilePointer             },
    { "kernel32.dll", "SetFilePointerEx",           k32_SetFilePointerEx           },
    { "kernel32.dll", "SetFileTime",                k32_SetFileTime                },
    { "kernel32.dll", "SetStdHandle",               k32_SetStdHandle               },
    { "kernel32.dll", "UnmapViewOfFile",            k32_UnmapViewOfFile            },
    { "kernel32.dll", "WriteConsoleW",              k32_WriteConsoleW              },
    { "kernel32.dll", "WriteFile",                  k32_WriteFile                  },
    { NULL, NULL, NULL }
};

void win32_init_kernel_fs(void) {
    ensure_stdio_init();
    win32_register_exports(kKernelFsExports);
}
