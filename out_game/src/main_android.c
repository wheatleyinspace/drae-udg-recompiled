/*
 * main_android.c - SDL_main entry point for the Android port.
 *
 * SDL2 on Android replaces main() with SDL_main(); the SDLActivity.java
 * bootstrapper calls it on the main thread. We:
 *   1. Find the game .exe on external storage (or from SDL_GetBasePath)
 *   2. Load and relocate it via pe_load64()
 *   3. Init the dispatch table
 *   4. Allocate the main guest stack
 *   5. Enter the guest at its Win64 entry point
 *
 * The SDL2 event loop inside present_sdl.c takes over from inside the guest
 * via the HLE user32/GDI shims — the guest never knows it's not on Windows.
 *
 * Environment variables (set via adb or the launcher):
 *   PCRECOMP_GAME_EXE    - full path to the .exe (default: external_storage/game.exe)
 *   PCRECOMP_TRACE_IMP   - set to "1" to log every HLE import call
 *   PCRECOMP_TRACE_DISP  - set to "1" to log every dispatch()
 */

#include "host64_posix.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <errno.h>
#include <android/log.h>

#define LOG_TAG "pcrecomp"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <adrenotools/driver.h>

static int pfd[2];
static void *stderr_log_thread(void *arg)
{
    (void)arg;
    char buf[512];
    ssize_t r;
    while ((r = read(pfd[0], buf, sizeof(buf) - 1)) > 0) {
        if (buf[r - 1] == '\n') r--;
        buf[r] = '\0';
        __android_log_write(ANDROID_LOG_INFO, "pcrecomp", buf);
    }
    return NULL;
}

/* Redirect stderr/stdout to Android logcat */
static void redirect_stderr_to_logcat(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (pipe(pfd) == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        pthread_t thr;
        if (pthread_create(&thr, NULL, stderr_log_thread, NULL) == 0)
            pthread_detach(thr);
    }
}

static int try_path(const char *p)
{
    if (!p || !*p) return 0;
    ALOGI("Checking: %s", p);
    if (access(p, R_OK) == 0) return 1;
    SDL_RWops *f = SDL_RWFromFile(p, "rb");
    if (f) { SDL_RWclose(f); return 1; }
    return 0;
}

static const char *find_game_exe(char *buf, size_t bufsz)
{
    /* 1. Environment variable override */
    const char *env = getenv("PCRECOMP_GAME_EXE");
    if (env && *env) return env;

    /* 2. App external storage: /sdcard/Android/data/com.wheatleyinspace.draeudg/files/game.exe */
    const char *ext = SDL_AndroidGetExternalStoragePath();
    if (ext) {
        snprintf(buf, bufsz, "%s/game.exe", ext);
        if (try_path(buf)) return buf;
    }

    /* 3. App internal storage */
    const char *intl = SDL_AndroidGetInternalStoragePath();
    if (intl) {
        snprintf(buf, bufsz, "%s/game.exe", intl);
        if (try_path(buf)) return buf;
    }

    /* 4. Common sdcard paths */
    static const char * const candidates[] = {
        "/sdcard/pcrecomp/game.exe",
        "/sdcard/draeudg/game.exe",
        "/sdcard/Download/game.exe",
        "game.exe", /* APK assets/game.exe */
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (try_path(candidates[i])) {
            snprintf(buf, bufsz, "%s", candidates[i]);
            return buf;
        }
    }

    snprintf(buf, bufsz, "%s/game.exe", ext ? ext : "/sdcard/pcrecomp");
    return buf;
}

SDL_Window *g_sdl_window = NULL;

int SDL_main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    redirect_stderr_to_logcat();
    {
        char vk_hw[PROP_VALUE_MAX] = {0};
        __system_property_get("ro.hardware.vulkan", vk_hw);
        const char *nat_dir = getenv("PCRECOMP_NATIVE_LIB_DIR");
        if (strcmp(vk_hw, "adreno") == 0 && nat_dir && nat_dir[0]) {
            setenv("TU_DEBUG", "noconform", 1);
            char nat_slash[512];
            size_t nlen = strlen(nat_dir);
            snprintf(nat_slash, sizeof(nat_slash), "%s%s", nat_dir, (nlen > 0 && nat_dir[nlen - 1] == '/') ? "" : "/");
            void *vk_h = adrenotools_open_libvulkan(
                RTLD_NOW,
                ADRENOTOOLS_DRIVER_CUSTOM,
                SDL_AndroidGetInternalStoragePath(),
                nat_slash,
                nat_slash,
                "libvulkan_turnip.so",
                NULL,
                NULL);
            if (vk_h) {
                char sdl_env[64], dxvk_env[64];
                snprintf(sdl_env,  sizeof(sdl_env),  "handle:0x%llx", (unsigned long long)(uintptr_t)vk_h);
                snprintf(dxvk_env, sizeof(dxvk_env), "0x%llx",        (unsigned long long)(uintptr_t)vk_h);
                setenv("SDL_VULKAN_LIBRARY", sdl_env, 1);
                setenv("DXVK_VK_HANDLE",     dxvk_env, 1);
                ALOGI("Turnip Vulkan driver loaded via libadrenotools (%s)", dxvk_env);
            } else {
                ALOGE("adrenotools_open_libvulkan failed, falling back to system libvulkan");
            }
        }
    }
    setenv("DXVK_WSI_DRIVER", "SDL2", 1);
    setenv("DXVK_CONFIG", "d3d11.maxFeatureLevel = 11_0", 1);
    setenv("DXVK_LOG_LEVEL", "none", 1);
    {
        const char *intl = SDL_AndroidGetInternalStoragePath();
        if (intl && intl[0]) {
            setenv("DXVK_STATE_CACHE_PATH", intl, 1);
            setenv("XDG_CACHE_HOME", intl, 1);
        } else {
            setenv("DXVK_STATE_CACHE", "0", 1);
        }
    }

    /* Tracing flags from env */
    if (getenv("PCRECOMP_TRACE_IMP"))  g_trace_imports  = 1;
    if (getenv("PCRECOMP_TRACE_DISP")) g_trace_dispatch = 1;

    char exe_buf[512];
    const char *exe_path = find_game_exe(exe_buf, sizeof(exe_buf));
    ALOGI("Loading game: %s", exe_path);

    /* Init Win64 HLE import table before loading PE */
    hle64_init();

    /* Load & map the Win64 PE */
    if (pe_load64(exe_path) != 0) {
        ALOGE("pe_load64 failed for: %s", exe_path);
        char msg[768];
        snprintf(msg, sizeof(msg),
            "Cannot load: %s\n\n"
            "Put game.exe and en/a1..a5.cpk in:\n"
            "- /sdcard/draeudg/ (enable All files access)\n"
            "- /sdcard/Android/data/com.wheatleyinspace.draeudg/files/\n"
            "- /sdcard/Download/",
            exe_path);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
            "Boot failed", msg, NULL);
        return 1;
    }

    /* Init the O(1) dispatch table */
    dispatch_init();

    /* Allocate the main thread's guest stack */
    void *stk = mmap(NULL, GUEST_STACK_SIZE,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stk == MAP_FAILED) {
        ALOGE("mmap guest stack failed: %s", strerror(errno));
        return 1;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    uint64_t stack_lo = (uint64_t)(uintptr_t)stk;
    uint64_t stack_hi = stack_lo + GUEST_STACK_SIZE;
    cpu.rsp   = (stack_hi - GUEST_STACK_HEADROOM) & ~(uint64_t)0xFull;
    cpu.mxcsr = 0x1F80;
    host_set_main_cpu(&cpu, stack_lo, stack_hi);

    CPU *c = host_get_thread_cpu(NULL, NULL);
    push64(c, 0);  /* sentinel return address */

    /* Create SDL2 Vulkan window for DXVK Native WSI */
    g_sdl_window = SDL_CreateWindow(
        "Danganronpa UDG",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        1280, 720,
        SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!g_sdl_window) {
        ALOGE("SDL_CreateWindow(VULKAN) failed: %s", SDL_GetError());
    } else {
        int ww = 0, wh = 0;
        SDL_GetWindowSize(g_sdl_window, &ww, &wh);
        ALOGI("SDL2 Vulkan window created: %dx%d", ww, wh);
    }

    ALOGI("Entering guest at %#llx (rsp=%#llx)",
          (unsigned long long)g_guest.entry_point,
          (unsigned long long)c->rsp);

    dispatch(c, g_guest.entry_point);

    ALOGI("Guest returned rax=%#llx", (unsigned long long)c->rax);
    return (int)(uint32_t)c->rax;
}
