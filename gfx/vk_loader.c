/*
 * Universal Android Vulkan driver loader for lb3-clean.
 *
 * - Non-Adreno GPUs (Mali, Xclipse, PowerVR, Tensor) and unsupported Adreno
 *   generations (Adreno 3xx/4xx/5xx/8xx): loads system libvulkan.so directly
 *   without touching AdrenoTools or KGSL.
 * - Adreno 6xx/7xx GPUs: selects bundled MIT-licensed Mesa Turnip via
 *   libadrenotools on Android 9-11 (API <= 30) or low-RAM devices (<= 4.5 GiB),
 *   or when explicitly requested via <ext>/save/vk_driver.txt, with clean
 *   fallback to stock libvulkan.so.
 * - Runtime overrides under <LB3_EXT_FILES_DIR>/save/:
 *     vk_driver.txt    ("auto" | "turnip" | "stock")
 *     use_stock_vk.txt (presence forces stock libvulkan.so)
 *     tu_debug.txt     (forwarded to TU_DEBUG when loading Turnip)
 *
 * Compiled as shared library libvk_loader.so and linked by SDL2, dxvk_d3d9,
 * and lb3clean so WSI and Vulkan device creation share one singleton loader.
 */
#include "gfx_api.h"

#include <adrenotools/driver.h>
#ifndef __user
#define __user
#endif
#include "adrenotools/src/hook/kgsl.h"

#include <android/api-level.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VK_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "LB3_VK", __VA_ARGS__)
#define VK_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "LB3_VK", __VA_ARGS__)

static void *g_vk_handle = NULL;
static char g_vk_status[256] = "uninitialized";
static pthread_once_t g_vk_once = PTHREAD_ONCE_INIT;

static void read_trimmed_line(const char *path, char *out, size_t cap) {
    if (!out || cap == 0)
        return;
    out[0] = '\0';

    FILE *fp = fopen(path, "r");
    if (!fp)
        return;

    if (fgets(out, (int)cap, fp)) {
        size_t len = strlen(out);
        while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' ||
                           out[len - 1] == ' '  || out[len - 1] == '\t')) {
            out[--len] = '\0';
        }
    }
    fclose(fp);
}

/*
 * Probe Adreno chip_id via /dev/kgsl-3d0 ioctl (works even when sysfs is
 * restricted by SELinux) and gpu_model sysfs when readable.
 * Returns 1 if Mesa Turnip supports this Adreno generation (a6xx / a7xx),
 * or 0 if known unsupported (a3xx-a5xx / a8xx).
 */
static int detect_adreno_turnip_support(char *model_out, size_t model_cap,
                                        unsigned int *chip_id_out) {
    model_out[0] = '\0';
    *chip_id_out = 0;

    read_trimmed_line("/sys/class/kgsl/kgsl-3d0/gpu_model", model_out, model_cap);

    int fd = open("/dev/kgsl-3d0", O_RDWR);
    if (fd >= 0) {
        struct kgsl_devinfo info;
        struct kgsl_device_getproperty prop;
        memset(&info, 0, sizeof(info));
        memset(&prop, 0, sizeof(prop));
        prop.type = KGSL_PROP_DEVICE_INFO;
        prop.value = &info;
        prop.sizebytes = sizeof(info);
        if (ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &prop) == 0) {
            *chip_id_out = info.chip_id;
        }
        close(fd);
    }

    if (model_out[0] != '\0') {
        if (strstr(model_out, "Adreno8") || strstr(model_out, "Adreno5") ||
            strstr(model_out, "Adreno4") || strstr(model_out, "Adreno3")) {
            return 0;
        }
        if (strstr(model_out, "Adreno6") || strstr(model_out, "Adreno7")) {
            return 1;
        }
    }

    if (*chip_id_out != 0) {
        unsigned int core = (*chip_id_out >> 24) & 0xffu;
        if ((core >= 3u && core <= 5u) || core == 8u) {
            return 0;
        }
        /* Core 6/7 (a6xx/a7xx) and 0x43 (a750/a710-gen) are supported by Turnip. */
        if (core == 6u || core == 7u || core == 0x43u) {
            return 1;
        }
        return 0;
    }

    /* Unknown Adreno revision: allow Turnip in auto mode. */
    return 1;
}

static void init_vulkan_driver(void) {
    int is_adreno = (access("/dev/kgsl-3d0", F_OK) == 0);
    const char *ext_dir = getenv("LB3_EXT_FILES_DIR");
    int force_stock = 0;
    int force_turnip = 0;
    char tu_debug[256] = "";
    char vk_driver[64] = "";

    if (ext_dir && ext_dir[0] != '\0') {
        char path_buf[512];

        snprintf(path_buf, sizeof(path_buf), "%s/save/use_stock_vk.txt", ext_dir);
        if (access(path_buf, F_OK) == 0) {
            force_stock = 1;
        }

        snprintf(path_buf, sizeof(path_buf), "%s/save/tu_debug.txt", ext_dir);
        read_trimmed_line(path_buf, tu_debug, sizeof(tu_debug));

        snprintf(path_buf, sizeof(path_buf), "%s/save/vk_driver.txt", ext_dir);
        read_trimmed_line(path_buf, vk_driver, sizeof(vk_driver));
        if (strcmp(vk_driver, "stock") == 0) {
            force_stock = 1;
        } else if (strcmp(vk_driver, "turnip") == 0) {
            force_turnip = 1;
        }
    }

    if (!is_adreno) {
        g_vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        snprintf(g_vk_status, sizeof(g_vk_status),
                 "stock libvulkan.so (non-Adreno GPU)");
        VK_LOGI("%s (handle=%p)", g_vk_status, g_vk_handle);
        return;
    }

    char gpu_model[64];
    unsigned int chip_id = 0;
    int turnip_supported = detect_adreno_turnip_support(gpu_model, sizeof(gpu_model), &chip_id);

    /*
     * Automatic driver policy on Adreno 6xx/7xx:
     * - API <= 30 (Android 9-11): older Qualcomm stock drivers often fail
     *   with DXVK -> prefer bundled MIT Mesa Turnip.
     * - RAM <= 4.5 GiB (4608 MiB): Turnip's native BCn texture support saves
     *   hundreds of MB over software BCn decode -> prefer Mesa Turnip.
     * - API >= 31 with > 4.5 GiB RAM: Qualcomm stock Vulkan driver delivers
     *   higher throughput on Adreno 6xx/7xx -> prefer stock.
     */
    int api_level = android_get_device_api_level();
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_sz = sysconf(_SC_PAGESIZE);
    uint64_t ram_mb = (pages > 0 && page_sz > 0)
        ? ((uint64_t)pages * (uint64_t)page_sz) / (1024u * 1024u)
        : 6144u;
    int prefer_turnip = turnip_supported && (api_level <= 30 || ram_mb <= 4608u);

    const char *native_dir_env = getenv("LB3_NATIVE_LIB_DIR");
    const char *cache_dir = getenv("LB3_CACHE_DIR");

    if (!force_stock && (force_turnip || prefer_turnip) &&
        native_dir_env && native_dir_env[0] != '\0') {
        char nat_dir[512];
        size_t nlen = strlen(native_dir_env);
        if (nlen > 0 && native_dir_env[nlen - 1] == '/') {
            snprintf(nat_dir, sizeof(nat_dir), "%s", native_dir_env);
        } else {
            snprintf(nat_dir, sizeof(nat_dir), "%s/", native_dir_env);
        }

        const char *so_name = "libturnip_vulkan.so";
        char drv_path[640];
        snprintf(drv_path, sizeof(drv_path), "%s%s", nat_dir, so_name);

        if (access(drv_path, R_OK) == 0) {
            if (tu_debug[0] != '\0') {
                setenv("TU_DEBUG", tu_debug, 1);
                VK_LOGI("TU_DEBUG=%s (from save/tu_debug.txt)", tu_debug);
            }
            void *handle = adrenotools_open_libvulkan(
                RTLD_NOW,
                ADRENOTOOLS_DRIVER_CUSTOM,
                (cache_dir && cache_dir[0] != '\0') ? cache_dir : NULL,
                nat_dir,
                nat_dir,
                so_name,
                NULL,
                NULL);
            if (handle) {
                g_vk_handle = handle;
                adrenotools_set_turbo(false);
                snprintf(g_vk_status, sizeof(g_vk_status),
                         "Mesa Turnip via libadrenotools (%s, chip=0x%08x, api=%d, ram=%lluMB, pwrctrl=auto%s%s)",
                         gpu_model[0] ? gpu_model : "Adreno",
                         chip_id,
                         api_level,
                         (unsigned long long)ram_mb,
                         tu_debug[0] ? ", TU_DEBUG=" : "",
                         tu_debug);
                VK_LOGI("%s", g_vk_status);
                return;
            }
            VK_LOGW("adrenotools_open_libvulkan failed for %s", drv_path);
        }
    }

    g_vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    adrenotools_set_turbo(false);
    snprintf(g_vk_status, sizeof(g_vk_status),
             "stock libvulkan.so (%s, chip=0x%08x, api=%d, ram=%lluMB, %s, pwrctrl=auto)",
             gpu_model[0] ? gpu_model : "Adreno",
             chip_id,
             api_level,
             (unsigned long long)ram_mb,
             force_stock ? "forced" : (!turnip_supported ? "adreno-gen-auto" : "auto-perf"));
    VK_LOGI("%s (handle=%p)", g_vk_status, g_vk_handle);
}

__attribute__((visibility("default")))
void *vkloader_open_vulkan(void) {
    pthread_once(&g_vk_once, init_vulkan_driver);
    return g_vk_handle;
}

__attribute__((visibility("default")))
const char *vkloader_status(void) {
    pthread_once(&g_vk_once, init_vulkan_driver);
    return g_vk_status;
}

/* Compatibility aliases resolved by SDL2 Android Vulkan backend and DXVK. */
__attribute__((visibility("default")))
void *lb3_open_vulkan(void) {
    return vkloader_open_vulkan();
}

__attribute__((visibility("default")))
const char *lb3_vk_driver_status(void) {
    return vkloader_status();
}
