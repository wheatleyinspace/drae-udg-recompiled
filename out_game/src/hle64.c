/*
 * hle64.c - Win64 HLE import dispatcher for Android/POSIX.
 *
 * Every IAT slot in recomp_imports[] (0..HLE_COUNT-1) is filled by
 * pe_loader64_posix.c with HLE_SENTINEL(i). When lifted code calls an
 * import, dispatch() sees target in [HLE_BASE, HLE_BASE + HLE_COUNT*HLE_STRIDE)
 * and invokes hle64_call(c, target).
 *
 * Win64 ABI on entry to an HLE handler:
 *   c->rcx            = arg1
 *   c->rdx            = arg2
 *   c->r8             = arg3
 *   c->r9             = arg4
 *   rd64(c->rsp+0x28) = arg5
 *   rd64(c->rsp+0x30) = arg6
 *   c->rax            = return value
 * Caller's return address sits at [c->rsp]; dispatch() pops it (c->rsp += 8)
 * after hle64_call returns.
 */

#include "host64_posix.h"
#include "dxvk_bridge.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>
#include <malloc.h>
#include <jni.h>
#include <android/log.h>

#define LOG_TAG "pcrecomp-hle"
#define HLE_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define HLE_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define ARG1(c) ((c)->rcx)
#define ARG2(c) ((c)->rdx)
#define ARG3(c) ((c)->r8)
#define ARG4(c) ((c)->r9)
#define ARG5(c) rd64((c)->rsp + 0x28ull)
#define ARG6(c) rd64((c)->rsp + 0x30ull)
#define RET64(c, v) ((c)->rax = (uint64_t)(v))

typedef void (*hle64_fn_t)(CPU *c);

static hle64_fn_t g_hle_table[HLE_COUNT];
static struct {
    hle64_fn_t fn;
    char       name[96];
} g_dyn_table[HLE_DYN_MAX];
static uint32_t g_dyn_count = 0;

static __thread uint32_t t_last_error = 0;

#define KERNEL32_HMODULE 0x7FFE0001ull

/* ---- Helpers ---- */
static void utf16le_to_ascii(const uint16_t *w, char *out, size_t n)
{
    if (!w || !n) { if (n) out[0] = '\0'; return; }
    size_t i = 0;
    while (i + 1 < n && w[i]) {
        out[i] = (char)(w[i] & 0x7Fu);
        i++;
    }
    out[i] = '\0';
}

static uint64_t alloc_dyn_hle(const char *name, hle64_fn_t fn)
{
    for (uint32_t i = 0; i < g_dyn_count; i++) {
        if (g_dyn_table[i].fn == fn && strcmp(g_dyn_table[i].name, name) == 0)
            return HLE_SENTINEL(HLE_COUNT + i);
    }
    if (g_dyn_count >= HLE_DYN_MAX) {
        HLE_LOGE("Out of dynamic HLE slots for %s", name);
        return 0;
    }
    uint32_t idx = g_dyn_count++;
    g_dyn_table[idx].fn = fn;
    snprintf(g_dyn_table[idx].name, sizeof(g_dyn_table[idx].name), "%s", name);
    return HLE_SENTINEL(HLE_COUNT + idx);
}

/* ---- Registration helper ---- */
static void reg_hle(const char *dll, const char *name, hle64_fn_t fn)
{
    for (uint32_t i = 0; i < HLE_COUNT; i++) {
        if (strcasecmp(recomp_imports[i].dll, dll) == 0 &&
            strcmp(recomp_imports[i].name, name) == 0) {
            g_hle_table[i] = fn;
            return;
        }
    }
}

/* ---- Core CRT / KERNEL32 shims ---- */
static void hle_GetLastError(CPU *c) { RET64(c, t_last_error); }
static void hle_SetLastError(CPU *c) { t_last_error = (uint32_t)ARG1(c); RET64(c, 0); }

static void hle_GetCurrentProcessId(CPU *c) { RET64(c, (uint32_t)getpid()); }
static void hle_GetCurrentThreadId(CPU *c)  { RET64(c, (uint32_t)(uintptr_t)pthread_self()); }
static void hle_GetCurrentProcess(CPU *c)   { RET64(c, (uint64_t)-1); }
static void hle_GetCurrentThread(CPU *c)    { RET64(c, (uint64_t)-2); }
static void hle_IsDebuggerPresent(CPU *c)   { RET64(c, 0); }

static void hle_IsProcessorFeaturePresent(CPU *c)
{
    uint32_t feat = (uint32_t)ARG1(c);
    /* Report SSE/SSE2/SSE3/CMPXCHG16B/FASTFAIL/etc. as present */
    switch (feat) {
        case 6:  /* PF_XMMI_INSTRUCTIONS_AVAILABLE (SSE) */
        case 10: /* PF_XMMI64_INSTRUCTIONS_AVAILABLE (SSE2) */
        case 12: /* PF_NX_ENABLED */
        case 13: /* PF_SSE3_INSTRUCTIONS_AVAILABLE */
        case 14: /* PF_COMPARE_EXCHANGE128 */
        case 23: /* PF_FASTFAIL_AVAILABLE */
            RET64(c, 1);
            break;
        default:
            RET64(c, 0);
            break;
    }
}

static void hle_EncodePointer(CPU *c) { RET64(c, ARG1(c) ^ 0x5A5A5A5A5A5A5A5Aull); }
static void hle_DecodePointer(CPU *c) { RET64(c, ARG1(c) ^ 0x5A5A5A5A5A5A5A5Aull); }

static void hle_GetTickCount(CPU *c)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t ms = (uint32_t)((uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull);
    RET64(c, ms);
}

static void hle_QueryPerformanceCounter(CPU *c)
{
    uint64_t out_ptr = ARG1(c);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ticks = (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100ull;
    if (out_ptr) wr64(out_ptr, ticks);
    RET64(c, 1);
}

static void hle_QueryPerformanceFrequency(CPU *c)
{
    uint64_t out_ptr = ARG1(c);
    if (out_ptr) wr64(out_ptr, 10000000ull); /* 10 MHz */
    RET64(c, 1);
}

static void hle_GetSystemTimeAsFileTime(CPU *c)
{
    uint64_t out_ptr = ARG1(c);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    /* Unix epoch (1970) to Windows FILETIME epoch (1601): 11644473600 seconds */
    uint64_t ft = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull +
                  ((uint64_t)ts.tv_nsec / 100ull);
    if (out_ptr) wr64(out_ptr, ft);
    RET64(c, 0);
}

static void hle_Sleep(CPU *c)
{
    uint32_t ms = (uint32_t)ARG1(c);
    usleep((useconds_t)ms * 1000u);
    RET64(c, 0);
}

static void hle_ExitProcess(CPU *c)
{
    int code = (int)(uint32_t)ARG1(c);
    HLE_LOGI("Guest called ExitProcess(%d) from rip=%#llx", code, (unsigned long long)c->rip);
    dispatch_dump_state(c, "ExitProcess");
    exit(code);
}

static void hle_TerminateProcess(CPU *c)
{
    int code = (int)(uint32_t)ARG2(c);
    HLE_LOGI("Guest called TerminateProcess(%d)", code);
    exit(code);
}

/* ---- Heap ---- */
#define FAKE_PROCESS_HEAP 0x10000001ull

static void hle_GetProcessHeap(CPU *c) { RET64(c, FAKE_PROCESS_HEAP); }

static void hle_HeapAlloc(CPU *c)
{
    uint32_t flags = (uint32_t)ARG2(c);
    size_t   bytes = (size_t)ARG3(c);
    if (bytes == 0) bytes = 1;
    void *p = (flags & 0x00000008u /* HEAP_ZERO_MEMORY */)
              ? calloc(1, bytes) : malloc(bytes);
    RET64(c, (uint64_t)(uintptr_t)p);
}

static void hle_HeapReAlloc(CPU *c)
{
    uint32_t flags = (uint32_t)ARG2(c);
    void    *mem   = (void *)(uintptr_t)ARG3(c);
    size_t   bytes = (size_t)ARG4(c);
    if (bytes == 0) bytes = 1;
    (void)flags;
    void *p = realloc(mem, bytes);
    RET64(c, (uint64_t)(uintptr_t)p);
}

static void hle_HeapFree(CPU *c)
{
    void *mem = (void *)(uintptr_t)ARG3(c);
    free(mem);
    RET64(c, 1);
}

static void hle_HeapSize(CPU *c)
{
    void *mem = (void *)(uintptr_t)ARG3(c);
    RET64(c, mem ? (uint64_t)malloc_usable_size(mem) : (uint64_t)-1);
}

/* ---- Critical Sections ---- */
/* Win64 RTL_CRITICAL_SECTION is 40 bytes; Bionic 64-bit pthread_mutex_t is 40 bytes.
 * Store pointer/mutex safely using a small wrapper or direct placement if it fits. */
_Static_assert(sizeof(pthread_mutex_t) <= 40, "pthread_mutex_t exceeds Win64 CRITICAL_SECTION (40 bytes)");

static void init_cs_at(uint64_t cs_ptr)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init((pthread_mutex_t *)(uintptr_t)cs_ptr, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void hle_InitializeCriticalSection(CPU *c)
{
    if (ARG1(c)) init_cs_at(ARG1(c));
    RET64(c, 0);
}

static void hle_InitializeCriticalSectionAndSpinCount(CPU *c)
{
    if (ARG1(c)) init_cs_at(ARG1(c));
    RET64(c, 1);
}

static void hle_DeleteCriticalSection(CPU *c)
{
    if (ARG1(c)) pthread_mutex_destroy((pthread_mutex_t *)(uintptr_t)ARG1(c));
    RET64(c, 0);
}

static void hle_EnterCriticalSection(CPU *c)
{
    if (ARG1(c)) pthread_mutex_lock((pthread_mutex_t *)(uintptr_t)ARG1(c));
    RET64(c, 0);
}

static void hle_LeaveCriticalSection(CPU *c)
{
    if (ARG1(c)) pthread_mutex_unlock((pthread_mutex_t *)(uintptr_t)ARG1(c));
    RET64(c, 0);
}

/* ---- TLS ---- */
#define MAX_HLE_TLS 256
static pthread_key_t g_tls_keys[MAX_HLE_TLS];
static uint8_t       g_tls_used[MAX_HLE_TLS];
static pthread_mutex_t g_tls_mtx = PTHREAD_MUTEX_INITIALIZER;

static void hle_TlsAlloc(CPU *c)
{
    pthread_mutex_lock(&g_tls_mtx);
    for (uint32_t i = 0; i < MAX_HLE_TLS; i++) {
        if (!g_tls_used[i] && pthread_key_create(&g_tls_keys[i], NULL) == 0) {
            g_tls_used[i] = 1;
            pthread_mutex_unlock(&g_tls_mtx);
            RET64(c, i);
            return;
        }
    }
    pthread_mutex_unlock(&g_tls_mtx);
    t_last_error = 8; /* ERROR_NOT_ENOUGH_MEMORY */
    RET64(c, 0xFFFFFFFFu); /* TLS_OUT_OF_INDEXES */
}

static void hle_TlsGetValue(CPU *c)
{
    uint32_t idx = (uint32_t)ARG1(c);
    t_last_error = 0;
    if (idx < MAX_HLE_TLS && g_tls_used[idx]) {
        RET64(c, (uint64_t)(uintptr_t)pthread_getspecific(g_tls_keys[idx]));
        return;
    }
    RET64(c, 0);
}

static void hle_TlsSetValue(CPU *c)
{
    uint32_t idx = (uint32_t)ARG1(c);
    if (idx < MAX_HLE_TLS && g_tls_used[idx]) {
        pthread_setspecific(g_tls_keys[idx], (const void *)(uintptr_t)ARG2(c));
        RET64(c, 1);
        return;
    }
    RET64(c, 0);
}

static void hle_TlsFree(CPU *c)
{
    uint32_t idx = (uint32_t)ARG1(c);
    pthread_mutex_lock(&g_tls_mtx);
    if (idx < MAX_HLE_TLS && g_tls_used[idx]) {
        pthread_key_delete(g_tls_keys[idx]);
        g_tls_used[idx] = 0;
        pthread_mutex_unlock(&g_tls_mtx);
        RET64(c, 1);
        return;
    }
    pthread_mutex_unlock(&g_tls_mtx);
    RET64(c, 0);
}

/* ---- Module / Command line / Std handles ---- */
static void hle_GetModuleHandleW(CPU *c)
{
    uint64_t name_ptr = ARG1(c);
    if (!name_ptr) {
        RET64(c, g_guest.live_base);
        return;
    }
    char name[128];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)name_ptr, name, sizeof(name));
    if (strcasecmp(name, "kernel32.dll") == 0 || strcasecmp(name, "kernel32") == 0) {
        RET64(c, KERNEL32_HMODULE);
        return;
    }
    HLE_LOGI("[GetModuleHandleW] unknown '%s' -> NULL", name);
    RET64(c, 0);
}

static void hle_GetModuleHandleExW(CPU *c)
{
    uint32_t flags = (uint32_t)ARG1(c);
    uint64_t name  = ARG2(c);
    uint64_t out_h = ARG3(c);
    if (!name && !(flags & 4u /* GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS */)) {
        if (out_h) wr64(out_h, g_guest.live_base);
        RET64(c, 1);
        return;
    }
    if ((flags & 4u) && name >= g_guest.live_base && name < g_guest.live_base + g_guest.size_of_image) {
        if (out_h) wr64(out_h, g_guest.live_base);
        RET64(c, 1);
        return;
    }
    RET64(c, 0);
}

static void hle_GetModuleFileNameA(CPU *c)
{
    uint64_t hmod = ARG1(c);
    char    *buf  = (char *)(uintptr_t)ARG2(c);
    uint32_t sz   = (uint32_t)ARG3(c);
    if (!buf || sz == 0) { RET64(c, 0); return; }
    if (!hmod || hmod == g_guest.live_base) {
        size_t len = strlen(g_guest.exe_path_a);
        if (len >= sz) {
            memcpy(buf, g_guest.exe_path_a, sz - 1);
            buf[sz - 1] = '\0';
            t_last_error = 122;
            RET64(c, sz);
            return;
        }
        memcpy(buf, g_guest.exe_path_a, len + 1);
        t_last_error = 0;
        RET64(c, len);
        return;
    }
    RET64(c, 0);
}

static void hle_GetModuleFileNameW(CPU *c)
{
    uint64_t  hmod = ARG1(c);
    uint16_t *buf  = (uint16_t *)(uintptr_t)ARG2(c);
    uint32_t  sz   = (uint32_t)ARG3(c);
    if (!buf || sz == 0) { RET64(c, 0); return; }
    if (!hmod || hmod == g_guest.live_base) {
        /* Write UTF-16LE (guest expects 2-byte WCHAR, while Android wchar_t is 4-byte) */
        size_t len = strlen(g_guest.exe_path_a);
        size_t copy = len < (sz - 1) ? len : (sz - 1);
        for (size_t i = 0; i < copy; i++)
            buf[i] = (uint16_t)(uint8_t)g_guest.exe_path_a[i];
        buf[copy] = 0;
        if (len >= sz) { t_last_error = 122; RET64(c, sz); return; }
        t_last_error = 0;
        RET64(c, copy);
        return;
    }
    RET64(c, 0);
}

static void hle_GetCommandLineA(CPU *c)
{
    RET64(c, (uint64_t)(uintptr_t)g_guest.exe_path_a);
}

static void hle_GetStartupInfoW(CPU *c)
{
    uint64_t si = ARG1(c);
    if (si) {
        /* Win64 STARTUPINFOW is 104 bytes; cb = 104 */
        memset((void *)(uintptr_t)si, 0, 104);
        wr32(si, 104);
    }
    RET64(c, 0);
}

static void hle_GetStdHandle(CPU *c)
{
    uint32_t n = (uint32_t)ARG1(c);
    if (n == (uint32_t)-10) { RET64(c, 0x1001); return; } /* stdin */
    if (n == (uint32_t)-11) { RET64(c, 0x1002); return; } /* stdout */
    if (n == (uint32_t)-12) { RET64(c, 0x1003); return; } /* stderr */
    RET64(c, (uint64_t)-1);
}

static void hle_GetFileType(CPU *c)
{
    uint64_t h = ARG1(c);
    if (h == 0x1001 || h == 0x1002 || h == 0x1003) {
        RET64(c, 2); /* FILE_TYPE_CHAR */
        return;
    }
    RET64(c, 1); /* FILE_TYPE_DISK */
}

static void hle_OutputDebugStringA(CPU *c)
{
    const char *s = (const char *)(uintptr_t)ARG1(c);
    if (s) HLE_LOGI("[OutputDebugStringA] %s", s);
    RET64(c, 0);
}

static void hle_OutputDebugStringW(CPU *c)
{
    const uint16_t *w = (const uint16_t *)(uintptr_t)ARG1(c);
    if (w) {
        char tmp[256];
        size_t i = 0;
        while (i + 1 < sizeof(tmp) && w[i]) { tmp[i] = (char)(w[i] & 0x7F); i++; }
        tmp[i] = '\0';
        HLE_LOGI("[OutputDebugStringW] %s", tmp);
    }
    RET64(c, 0);
}

/* ---- Codepage / CRT init ---- */
static void hle_GetACP(CPU *c)            { RET64(c, 1252); }
static void hle_GetOEMCP(CPU *c)          { RET64(c, 437); }
static void hle_IsValidCodePage(CPU *c)   { (void)ARG1(c); RET64(c, 1); }
static void hle_GetUserDefaultLCID(CPU *c){ RET64(c, 0x0409); /* en-US */ }
static void hle_IsValidLocale(CPU *c)     { (void)ARG1(c); (void)ARG2(c); RET64(c, 1); }
static void hle_SetStdHandle(CPU *c)      { (void)ARG1(c); (void)ARG2(c); RET64(c, 1); }

static void hle_GetTickCount64(CPU *c)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ms = (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
    RET64(c, ms);
}

static void hle_GetCPInfo(CPU *c)
{
    uint64_t info = ARG2(c);
    if (info) {
        memset((void *)(uintptr_t)info, 0, 20);
        wr32(info + 0, 1);      /* MaxCharSize = 1 */
        wr8 (info + 4, '?');    /* DefaultChar[0] */
    }
    RET64(c, 1);
}

static void hle_MultiByteToWideChar(CPU *c)
{
    const uint8_t *src = (const uint8_t *)(uintptr_t)ARG3(c);
    int cb             = (int)(int32_t)ARG4(c);
    uint16_t *dst      = (uint16_t *)(uintptr_t)ARG5(c);
    int cch            = (int)(int32_t)ARG6(c);
    if (!src) { t_last_error = 87; RET64(c, 0); return; }
    int slen = (cb < 0) ? (int)strlen((const char *)src) + 1 : cb;
    if (cch == 0) { RET64(c, (uint32_t)slen); return; }
    if (!dst || cch < slen) { t_last_error = 122; RET64(c, 0); return; }
    for (int i = 0; i < slen; i++) dst[i] = (uint16_t)src[i];
    RET64(c, (uint32_t)slen);
}

static void hle_WideCharToMultiByte(CPU *c)
{
    const uint16_t *src = (const uint16_t *)(uintptr_t)ARG3(c);
    int cch             = (int)(int32_t)ARG4(c);
    uint8_t *dst        = (uint8_t *)(uintptr_t)ARG5(c);
    int cb              = (int)(int32_t)ARG6(c);
    if (!src) { t_last_error = 87; RET64(c, 0); return; }
    int wlen = 0;
    if (cch < 0) { while (src[wlen]) wlen++; wlen++; }
    else wlen = cch;
    if (cb == 0) { RET64(c, (uint32_t)wlen); return; }
    if (!dst || cb < wlen) { t_last_error = 122; RET64(c, 0); return; }
    for (int i = 0; i < wlen; i++) dst[i] = (uint8_t)(src[i] < 0x100 ? src[i] : '?');
    RET64(c, (uint32_t)wlen);
}

static void hle_GetStringTypeW(CPU *c)
{
    uint32_t info_type = (uint32_t)ARG1(c);
    const uint16_t *src = (const uint16_t *)(uintptr_t)ARG2(c);
    int cch = (int)(int32_t)ARG3(c);
    uint16_t *out = (uint16_t *)(uintptr_t)ARG4(c);
    if (!src || !out || info_type != 1 /* CT_CTYPE1 */) { RET64(c, 0); return; }
    if (cch < 0) { cch = 0; while (src[cch]) cch++; cch++; }
    for (int i = 0; i < cch; i++) {
        uint16_t ch = src[i];
        uint16_t t = 0;
        if (ch >= 'A' && ch <= 'Z') t |= 0x0001 | 0x0100; /* C1_UPPER | C1_ALPHA */
        else if (ch >= 'a' && ch <= 'z') t |= 0x0002 | 0x0100; /* C1_LOWER | C1_ALPHA */
        else if (ch >= '0' && ch <= '9') t |= 0x0004; /* C1_DIGIT */
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f')
            t |= 0x0008; /* C1_SPACE */
        if (ch < 0x20 || ch == 0x7F) t |= 0x0020; /* C1_CNTRL */
        if (ch == ' ') t |= 0x0040; /* C1_BLANK */
        if ((ch >= 0x21 && ch <= 0x2F) || (ch >= 0x3A && ch <= 0x40) ||
            (ch >= 0x5B && ch <= 0x60) || (ch >= 0x7B && ch <= 0x7E))
            t |= 0x0010; /* C1_PUNCT */
        out[i] = t;
    }
    RET64(c, 1);
}

static void hle_GetEnvironmentStringsW(CPU *c)
{
    static const uint16_t env_block[] = {
        'P','A','T','H','=','C',':','\\', 0,
        0
    };
    RET64(c, (uint64_t)(uintptr_t)env_block);
}

static void hle_FreeEnvironmentStringsW(CPU *c)
{
    (void)ARG1(c);
    RET64(c, 1);
}

static void hle_GetSystemInfo(CPU *c)
{
    uint64_t si = ARG1(c);
    if (si) {
        memset((void *)(uintptr_t)si, 0, 48);
        wr16(si + 0,  9);                /* PROCESSOR_ARCHITECTURE_AMD64 */
        wr32(si + 4,  4096);             /* dwPageSize */
        wr64(si + 8,  0x10000ull);       /* lpMinimumApplicationAddress */
        wr64(si + 16, 0x7FFFFFFEFFFFull);/* lpMaximumApplicationAddress */
        wr64(si + 24, 0xFull);           /* dwActiveProcessorMask */
        wr32(si + 32, 4);                /* dwNumberOfProcessors */
        wr32(si + 36, 8664);             /* PROCESSOR_AMD_X8664 */
        wr32(si + 40, 65536);            /* dwAllocationGranularity */
        wr16(si + 44, 6);                /* wProcessorLevel */
    }
    RET64(c, 0);
}

static void hle_GetVersionExW(CPU *c)
{
    uint64_t vi = ARG1(c);
    if (vi) {
        uint32_t sz = rd32(vi);
        if (sz >= 20) {
            wr32(vi + 4,  6);    /* Windows 7 */
            wr32(vi + 8,  1);
            wr32(vi + 12, 7601);
            wr32(vi + 16, 2);    /* VER_PLATFORM_WIN32_NT */
            if (sz >= 276) wr16(vi + 20, 0);
        }
    }
    RET64(c, 1);
}

/* ---- FLS (mapped to TLS for single-fiber-per-thread) ---- */
static void hle_FlsAlloc(CPU *c)    { (void)ARG1(c); hle_TlsAlloc(c); }
static void hle_FlsFree(CPU *c)     { hle_TlsFree(c); }
static void hle_FlsGetValue(CPU *c) { hle_TlsGetValue(c); }
static void hle_FlsSetValue(CPU *c) { hle_TlsSetValue(c); }

/* ---- GetProcAddress ---- */
static void hle_GetProcAddress(CPU *c)
{
    uint64_t hmod = ARG1(c);
    uint64_t proc = ARG2(c);
    if ((proc >> 16) == 0) {
        HLE_LOGI("[GetProcAddress] hmod=%#llx ord=#%u -> NULL",
                 (unsigned long long)hmod, (unsigned)(proc & 0xFFFF));
        RET64(c, 0);
        return;
    }
    const char *name = (const char *)(uintptr_t)proc;
    if (hmod == KERNEL32_HMODULE) {
        if (strcmp(name, "FlsAlloc") == 0)    { RET64(c, alloc_dyn_hle("FlsAlloc",    hle_FlsAlloc));    return; }
        if (strcmp(name, "FlsFree") == 0)     { RET64(c, alloc_dyn_hle("FlsFree",     hle_FlsFree));     return; }
        if (strcmp(name, "FlsGetValue") == 0) { RET64(c, alloc_dyn_hle("FlsGetValue", hle_FlsGetValue)); return; }
        if (strcmp(name, "FlsSetValue") == 0) { RET64(c, alloc_dyn_hle("FlsSetValue", hle_FlsSetValue)); return; }
        if (strcmp(name, "InitializeCriticalSectionEx") == 0) {
            RET64(c, alloc_dyn_hle("InitializeCriticalSectionEx", hle_InitializeCriticalSectionAndSpinCount));
            return;
        }
        if (strcmp(name, "GetTickCount64") == 0) {
            RET64(c, alloc_dyn_hle("GetTickCount64", hle_GetTickCount64));
            return;
        }
        if (strcmp(name, "EncodePointer") == 0) { RET64(c, alloc_dyn_hle("EncodePointer", hle_EncodePointer)); return; }
        if (strcmp(name, "DecodePointer") == 0) { RET64(c, alloc_dyn_hle("DecodePointer", hle_DecodePointer)); return; }
        /* Fallback: check if this KERNEL32 function is already in recomp_imports */
        for (uint32_t i = 0; i < HLE_COUNT; i++) {
            if (strcasecmp(recomp_imports[i].dll, "KERNEL32.dll") == 0 &&
                strcmp(recomp_imports[i].name, name) == 0 &&
                g_hle_table[i] != NULL) {
                RET64(c, HLE_SENTINEL(i));
                return;
            }
        }
    }
    HLE_LOGI("[GetProcAddress] hmod=%#llx '%s' -> NULL", (unsigned long long)hmod, name);
    RET64(c, 0);
}

/* ---- LCMapStringW / GetLocaleInfoW / EnumSystemLocalesW / Console / Env ---- */
static void hle_LCMapStringW(CPU *c)
{
    uint32_t flags = (uint32_t)ARG2(c);
    const uint16_t *src = (const uint16_t *)(uintptr_t)ARG3(c);
    int cch_src = (int)(int32_t)ARG4(c);
    uint16_t *dst = (uint16_t *)(uintptr_t)ARG5(c);
    int cch_dst = (int)(int32_t)ARG6(c);
    if (!src) { t_last_error = 87; RET64(c, 0); return; }
    int slen = 0;
    if (cch_src < 0) { while (src[slen]) slen++; slen++; }
    else slen = cch_src;
    if (cch_dst == 0) { RET64(c, (uint32_t)slen); return; }
    if (!dst || cch_dst < slen) { t_last_error = 122; RET64(c, 0); return; }
    for (int i = 0; i < slen; i++) {
        uint16_t ch = src[i];
        if ((flags & 0x100u) && ch >= 'A' && ch <= 'Z') ch += 32;
        else if ((flags & 0x200u) && ch >= 'a' && ch <= 'z') ch -= 32;
        dst[i] = ch;
    }
    RET64(c, (uint32_t)slen);
}

static void hle_GetLocaleInfoW(CPU *c)
{
    uint32_t lctype = (uint32_t)ARG2(c) & 0xFFFFu;
    uint16_t *dst   = (uint16_t *)(uintptr_t)ARG3(c);
    int cch         = (int)(int32_t)ARG4(c);
    const char *ans = "en-US";
    if (lctype == 0x1004u /* LOCALE_IDEFAULTANSICODEPAGE */) ans = "1252";
    else if (lctype == 0x000Bu /* LOCALE_IDEFAULTCODEPAGE */) ans = "437";
    else if (lctype == 0x000Eu /* LOCALE_SDECIMAL */) ans = ".";
    else if (lctype == 0x000Fu /* LOCALE_STHOUSAND */) ans = ",";
    int need = (int)strlen(ans) + 1;
    if (cch == 0) { RET64(c, (uint32_t)need); return; }
    if (!dst || cch < need) { t_last_error = 122; RET64(c, 0); return; }
    for (int i = 0; i < need; i++) dst[i] = (uint16_t)(uint8_t)ans[i];
    RET64(c, (uint32_t)need);
}

static void hle_EnumSystemLocalesW(CPU *c)
{
    uint64_t cb = ARG1(c);
    if (cb) {
        static const uint16_t loc_en[] = { '0','0','0','0','0','4','0','9', 0 };
        host_call_guest(cb, (uint64_t)(uintptr_t)loc_en, 0, 0, 0);
    }
    RET64(c, 1);
}

static void hle_GetEnvironmentVariableA(CPU *c)
{
    const char *name = (const char *)(uintptr_t)ARG1(c);
    char       *buf  = (char *)(uintptr_t)ARG2(c);
    uint32_t    sz   = (uint32_t)ARG3(c);
    if (name && strcasecmp(name, "SteamAppId") == 0) {
        const char *val = "555950";
        uint32_t need = (uint32_t)strlen(val) + 1;
        if (sz < need) { RET64(c, need); return; }
        if (buf) memcpy(buf, val, need);
        RET64(c, need - 1);
        return;
    }
    t_last_error = 203; /* ERROR_ENVVAR_NOT_FOUND */
    RET64(c, 0);
}

static void hle_GetConsoleMode(CPU *c)  { if (ARG2(c)) wr32(ARG2(c), 0); RET64(c, 0); }
static void hle_GetConsoleCP(CPU *c)    { RET64(c, 1252); }
static void hle_WriteConsoleW(CPU *c)   { if (ARG4(c)) wr32(ARG4(c), (uint32_t)ARG3(c)); RET64(c, 1); }
static void hle_ReadConsoleW(CPU *c)    { if (ARG4(c)) wr32(ARG4(c), 0); RET64(c, 0); }

static void hle_RaiseException(CPU *c)
{
    uint32_t code = (uint32_t)ARG1(c);
    if (code == 0x406D1388u) { RET64(c, 0); return; } /* SetThreadName */
    HLE_LOGE("[RaiseException] code=%#x from rip=%#llx", code, (unsigned long long)c->rip);
    RET64(c, 0);
}

static void hle_timeGetTime(CPU *c) { hle_GetTickCount(c); }

/* ---- USER32: wsprintfA / wsprintfW / MessageBoxA / MessageBoxW ---- */
static uint64_t get_vararg64(CPU *c, int idx)
{
    /* idx 0 = arg3 (r8), idx 1 = arg4 (r9), idx 2+ = stack [rsp + 0x28 + (idx-2)*8] */
    if (idx == 0) return c->r8;
    if (idx == 1) return c->r9;
    return rd64(c->rsp + 0x28ull + (uint64_t)(idx - 2) * 8ull);
}

static void hle_wsprintfA(CPU *c)
{
    char *dst       = (char *)(uintptr_t)ARG1(c);
    const char *fmt = (const char *)(uintptr_t)ARG2(c);
    if (!dst || !fmt) { RET64(c, 0); return; }

    char *out = dst;
    char *end = dst + 1023;
    int arg_idx = 0;

    while (*fmt && out < end) {
        if (*fmt != '%') { *out++ = *fmt++; continue; }
        fmt++;
        if (*fmt == '%') { *out++ = '%'; fmt++; continue; }

        /* Parse optional flags/width/length */
        char spec[32];
        size_t si = 0;
        spec[si++] = '%';
        while (*fmt && si + 2 < sizeof(spec) &&
               (strchr("-+ #0123456789.*", *fmt) != NULL)) {
            if (*fmt == '*') {
                int w = (int)(uint32_t)get_vararg64(c, arg_idx++);
                si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", w);
                fmt++;
            } else {
                spec[si++] = *fmt++;
            }
        }
        int is_ll = 0, is_l = 0;
        if (*fmt == 'l') {
            is_l = 1; fmt++;
            if (*fmt == 'l') { is_ll = 1; fmt++; }
        } else if (*fmt == 'I' && fmt[1] == '6' && fmt[2] == '4') {
            is_ll = 1; fmt += 3;
        }
        char conv = *fmt ? *fmt++ : '\0';
        if (!conv) break;

        uint64_t val = get_vararg64(c, arg_idx++);
        if (conv == 's' || conv == 'S') {
            if (conv == 'S' || is_l) {
                char tmp[256];
                utf16le_to_ascii((const uint16_t *)(uintptr_t)val, tmp, sizeof(tmp));
                out += snprintf(out, (size_t)(end - out), "%s", tmp);
            } else {
                const char *s = (const char *)(uintptr_t)val;
                out += snprintf(out, (size_t)(end - out), "%s", s ? s : "(null)");
            }
        } else if (conv == 'c') {
            *out++ = (char)(val & 0xFF);
        } else if (conv == 'p') {
            out += snprintf(out, (size_t)(end - out), "%p", (void *)(uintptr_t)val);
        } else if (conv == 'd' || conv == 'i') {
            if (is_ll) {
                spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = '\0';
                out += snprintf(out, (size_t)(end - out), spec, (long long)val);
            } else {
                spec[si++] = conv; spec[si] = '\0';
                out += snprintf(out, (size_t)(end - out), spec, (int)(int32_t)(uint32_t)val);
            }
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (is_ll) {
                spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = '\0';
                out += snprintf(out, (size_t)(end - out), spec, (unsigned long long)val);
            } else {
                spec[si++] = conv; spec[si] = '\0';
                out += snprintf(out, (size_t)(end - out), spec, (unsigned int)(uint32_t)val);
            }
        }
    }
    *out = '\0';
    RET64(c, (uint32_t)(out - dst));
}

static void hle_wsprintfW(CPU *c)
{
    uint16_t *dst       = (uint16_t *)(uintptr_t)ARG1(c);
    const uint16_t *fmt = (const uint16_t *)(uintptr_t)ARG2(c);
    if (!dst || !fmt) { RET64(c, 0); return; }
    char fmt_a[512], out_a[1024];
    utf16le_to_ascii(fmt, fmt_a, sizeof(fmt_a));

    /* Reuse wsprintfA logic into out_a, treating %s as wide in wsprintfW */
    CPU tmp_cpu = *c;
    tmp_cpu.rcx = (uint64_t)(uintptr_t)out_a;
    tmp_cpu.rdx = (uint64_t)(uintptr_t)fmt_a;
    /* Note: for %s in wsprintfW, guest passes UTF-16LE; quick inline convert */
    hle_wsprintfA(&tmp_cpu);
    uint32_t len = (uint32_t)tmp_cpu.rax;
    for (uint32_t i = 0; i <= len; i++)
        dst[i] = (uint16_t)(uint8_t)out_a[i];
    RET64(c, len);
}

static void hle_MessageBoxA(CPU *c)
{
    const char *text    = (const char *)(uintptr_t)ARG2(c);
    const char *caption = (const char *)(uintptr_t)ARG3(c);
    HLE_LOGE("[MessageBoxA] %s: %s", caption ? caption : "", text ? text : "");
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION,
                             caption ? caption : "DRAE: UDG",
                             text ? text : "", NULL);
    RET64(c, 1); /* IDOK */
}

static void hle_MessageBoxW(CPU *c)
{
    char text[512], caption[256];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG2(c), text, sizeof(text));
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG3(c), caption, sizeof(caption));
    HLE_LOGE("[MessageBoxW] %s: %s", caption, text);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION,
                             caption[0] ? caption : "DRAE: UDG", text, NULL);
    RET64(c, 1); /* IDOK */
}

/* ---- Exception filters / LoadLibrary / INI / Sync / COM / Shell ---- */
static uint64_t g_unhandled_filter = 0;

static void hle_SetUnhandledExceptionFilter(CPU *c)
{
    uint64_t prev = g_unhandled_filter;
    g_unhandled_filter = ARG1(c);
    RET64(c, prev);
}

static void hle_UnhandledExceptionFilter(CPU *c)
{
    (void)ARG1(c);
    RET64(c, 0); /* EXCEPTION_CONTINUE_SEARCH */
}

static void hle_LoadLibraryW(CPU *c)
{
    char name[256];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), name, sizeof(name));
    if (strcasecmp(name, "kernel32.dll") == 0 || strcasecmp(name, "kernel32") == 0) {
        RET64(c, KERNEL32_HMODULE);
        return;
    }
    HLE_LOGI("[LoadLibraryW] '%s' -> NULL", name);
    RET64(c, 0);
}

static void hle_LoadLibraryExW(CPU *c)
{
    hle_LoadLibraryW(c);
}

static void hle_GetPrivateProfileIntW(CPU *c)
{
    int32_t def_val = (int32_t)(uint32_t)ARG3(c);
    RET64(c, (uint64_t)(int64_t)def_val);
}

static void hle_WritePrivateProfileStringW(CPU *c)
{
    RET64(c, 1);
}

static void hle_CreateMutexW(CPU *c)  { (void)ARG1(c); RET64(c, 0x2001); }
static void hle_ReleaseMutex(CPU *c)  { (void)ARG1(c); RET64(c, 1); }

/* ---- Events & Threads synchronization ---- */
#define MAX_HLE_EVENTS    64
#define EVENT_HANDLE_BASE 0x2100ull
#define MAX_HLE_THREADS   64
#define THREAD_HANDLE_BASE 0x3001ull

typedef struct {
    int used;
    int manual_reset;
    int signaled;
    pthread_cond_t cond;
} hle_event_t;

typedef struct {
    int used;
    int done;
    int closed;
    uint32_t exit_code;
    pthread_cond_t cond;
} hle_thread_t;

static hle_event_t  g_events[MAX_HLE_EVENTS];
static hle_thread_t g_threads[MAX_HLE_THREADS];
static pthread_mutex_t g_sync_mtx = PTHREAD_MUTEX_INITIALIZER;
static __thread int g_tls_thr_slot = -1;

static int cond_wait_ms(pthread_cond_t *cond, pthread_mutex_t *mtx, uint32_t ms)
{
    if (ms == 0xFFFFFFFFu) {
        return pthread_cond_wait(cond, mtx);
    }
    if (ms == 0) {
        return ETIMEDOUT;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)((ms % 1000u) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(cond, mtx, &ts);
}

static void hle_CreateEventA(CPU *c)
{
    int manual_reset = (ARG2(c) != 0);
    int initial_state = (ARG3(c) != 0);
    pthread_mutex_lock(&g_sync_mtx);
    for (int i = 0; i < MAX_HLE_EVENTS; i++) {
        if (!g_events[i].used) {
            g_events[i].used = 1;
            g_events[i].manual_reset = manual_reset;
            g_events[i].signaled = initial_state;
            pthread_cond_init(&g_events[i].cond, NULL);
            pthread_mutex_unlock(&g_sync_mtx);
            RET64(c, EVENT_HANDLE_BASE + (uint64_t)i);
            return;
        }
    }
    pthread_mutex_unlock(&g_sync_mtx);
    RET64(c, 0);
}

static void hle_SetEvent(CPU *c)
{
    uint64_t h = ARG1(c);
    if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_HLE_EVENTS) {
        int idx = (int)(h - EVENT_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        if (g_events[idx].used) {
            g_events[idx].signaled = 1;
            pthread_cond_broadcast(&g_events[idx].cond);
        }
        pthread_mutex_unlock(&g_sync_mtx);
    }
    RET64(c, 1);
}

void hle_signal_event(uint64_t h)
{
    if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_HLE_EVENTS) {
        int idx = (int)(h - EVENT_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        if (g_events[idx].used) {
            g_events[idx].signaled = 1;
            pthread_cond_broadcast(&g_events[idx].cond);
        }
        pthread_mutex_unlock(&g_sync_mtx);
    }
}

static void hle_ResetEvent(CPU *c)
{
    uint64_t h = ARG1(c);
    if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_HLE_EVENTS) {
        int idx = (int)(h - EVENT_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        if (g_events[idx].used) {
            g_events[idx].signaled = 0;
        }
        pthread_mutex_unlock(&g_sync_mtx);
    }
    RET64(c, 1);
}

static void hle_WaitForSingleObject(CPU *c)
{
    uint64_t h  = ARG1(c);
    uint32_t ms = (uint32_t)ARG2(c);

    if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_HLE_EVENTS) {
        int idx = (int)(h - EVENT_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        int rc = 0;
        while (g_events[idx].used && !g_events[idx].signaled) {
            rc = cond_wait_ms(&g_events[idx].cond, &g_sync_mtx, ms);
            if (rc == ETIMEDOUT) break;
        }
        if (g_events[idx].used && g_events[idx].signaled) {
            if (!g_events[idx].manual_reset) {
                g_events[idx].signaled = 0;
            }
            pthread_mutex_unlock(&g_sync_mtx);
            RET64(c, 0); /* WAIT_OBJECT_0 */
            return;
        }
        pthread_mutex_unlock(&g_sync_mtx);
        RET64(c, 0x102); /* WAIT_TIMEOUT */
        return;
    }

    if (h >= THREAD_HANDLE_BASE && h < THREAD_HANDLE_BASE + MAX_HLE_THREADS) {
        int idx = (int)(h - THREAD_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        int rc = 0;
        while (g_threads[idx].used && !g_threads[idx].done) {
            rc = cond_wait_ms(&g_threads[idx].cond, &g_sync_mtx, ms);
            if (rc == ETIMEDOUT) break;
        }
        int done = (!g_threads[idx].used || g_threads[idx].done);
        pthread_mutex_unlock(&g_sync_mtx);
        RET64(c, done ? 0ull : 0x102ull);
        return;
    }

    RET64(c, 0); /* WAIT_OBJECT_0 */
}

/* ---- POSIX File I/O for KERNEL32 ---- */
#define MAX_HLE_FILES  256
#define FILE_HANDLE_BASE 0x10000ull

typedef struct {
    int used;
    int fd;
} hle_file_t;

static hle_file_t g_files[MAX_HLE_FILES];
static pthread_mutex_t g_file_mtx = PTHREAD_MUTEX_INITIALIZER;

static void get_guest_dir(char *out, size_t n)
{
    snprintf(out, n, "%s", g_guest.exe_path_a);
    char *sl = strrchr(out, '/');
    if (!sl) sl = strrchr(out, '\\');
    if (sl) *sl = '\0';
    else snprintf(out, n, ".");
}

static void resolve_win_path(const char *win_path, char *out, size_t n);
void hle_resolve_path(const char *rel, char *out, size_t n)
{
    resolve_win_path(rel, out, n);
}
static void resolve_win_path(const char *win_path, char *out, size_t n)
{
    char norm[512];
    snprintf(norm, sizeof(norm), "%s", win_path ? win_path : "");
    for (size_t i = 0; norm[i]; i++) {
        if (norm[i] == '\\') norm[i] = '/';
    }

    const char *rel = norm;
    /* Strip leading drive letter "C:/" or "./" */
    if (rel[0] && rel[1] == ':') rel += 2;
    while (rel[0] == '/') rel++;
    if (rel[0] == '.' && rel[1] == '/') rel += 2;

    /* If already starts with /storage or /sdcard or /data, keep as-is */
    if (strncmp(norm, "/storage/", 9) == 0 ||
        strncmp(norm, "/sdcard/", 8) == 0 ||
        strncmp(norm, "/data/", 6) == 0) {
        snprintf(out, n, "%s", norm);
        return;
    }

    char dir[512];
    get_guest_dir(dir, sizeof(dir));
    snprintf(out, n, "%s/%s", dir, rel);

    /* Case-insensitive fallback if exact path doesn't exist */
    if (access(out, F_OK) != 0) {
        char parent[512];
        snprintf(parent, sizeof(parent), "%s", out);
        char *last_sl = strrchr(parent, '/');
        if (last_sl) {
            *last_sl = '\0';
            const char *fname = last_sl + 1;
            DIR *d = opendir(parent);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (strcasecmp(de->d_name, fname) == 0) {
                        snprintf(out, n, "%s/%s", parent, de->d_name);
                        break;
                    }
                }
                closedir(d);
            }
        }
    }
}

static int alloc_file_handle(int fd)
{
    pthread_mutex_lock(&g_file_mtx);
    for (int i = 0; i < MAX_HLE_FILES; i++) {
        if (!g_files[i].used) {
            g_files[i].used = 1;
            g_files[i].fd   = fd;
            pthread_mutex_unlock(&g_file_mtx);
            return i;
        }
    }
    pthread_mutex_unlock(&g_file_mtx);
    return -1;
}

static int get_file_fd(uint64_t h)
{
    if (h < FILE_HANDLE_BASE || h >= FILE_HANDLE_BASE + MAX_HLE_FILES) return -1;
    int idx = (int)(h - FILE_HANDLE_BASE);
    if (!g_files[idx].used) return -1;
    return g_files[idx].fd;
}

static void hle_CloseHandle(CPU *c)
{
    uint64_t h = ARG1(c);
    if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_HLE_FILES) {
        int idx = (int)(h - FILE_HANDLE_BASE);
        pthread_mutex_lock(&g_file_mtx);
        if (g_files[idx].used) {
            close(g_files[idx].fd);
            g_files[idx].used = 0;
            g_files[idx].fd   = -1;
        }
        pthread_mutex_unlock(&g_file_mtx);
    } else if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_HLE_EVENTS) {
        int idx = (int)(h - EVENT_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        if (g_events[idx].used) {
            g_events[idx].used = 0;
            pthread_cond_destroy(&g_events[idx].cond);
        }
        pthread_mutex_unlock(&g_sync_mtx);
    } else if (h >= THREAD_HANDLE_BASE && h < THREAD_HANDLE_BASE + MAX_HLE_THREADS) {
        int idx = (int)(h - THREAD_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        if (g_threads[idx].used) {
            g_threads[idx].closed = 1;
            if (g_threads[idx].done) {
                g_threads[idx].used = 0;
                pthread_cond_destroy(&g_threads[idx].cond);
            }
        }
        pthread_mutex_unlock(&g_sync_mtx);
    }
    RET64(c, 1);
}

static void hle_GetFileAttributesA(CPU *c)
{
    const char *in = (const char *)(uintptr_t)ARG1(c);
    char path[512];
    resolve_win_path(in, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        HLE_LOGI("[GetFileAttributesA] '%s' -> NOT_FOUND", path);
        t_last_error = 2; /* ERROR_FILE_NOT_FOUND */
        RET64(c, 0xFFFFFFFFu); /* INVALID_FILE_ATTRIBUTES */
        return;
    }
    uint32_t attr = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    HLE_LOGI("[GetFileAttributesA] '%s' -> %#x", path, attr);
    RET64(c, attr);
}

static void hle_GetFileAttributesW(CPU *c)
{
    char in[512];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), in, sizeof(in));
    char path[512];
    resolve_win_path(in, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        t_last_error = 2;
        RET64(c, 0xFFFFFFFFu);
        return;
    }
    RET64(c, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
}

static uint64_t do_create_file(const char *win_path, uint32_t access_flags, uint32_t disp)
{
    char path[512];
    resolve_win_path(win_path, path, sizeof(path));

    int rd = (access_flags & 0x80000000u) != 0;
    int wr = (access_flags & 0x40000000u) != 0;
    int flags = (rd && wr) ? O_RDWR : (wr ? O_WRONLY : O_RDONLY);

    switch (disp) {
        case 1: /* CREATE_NEW */        flags |= O_CREAT | O_EXCL; break;
        case 2: /* CREATE_ALWAYS */     flags |= O_CREAT | O_TRUNC; break;
        case 3: /* OPEN_EXISTING */     break;
        case 4: /* OPEN_ALWAYS */       flags |= O_CREAT; break;
        case 5: /* TRUNCATE_EXISTING */ flags |= O_TRUNC; break;
        default: break;
    }

    int fd = open(path, flags, 0644);
    if (fd < 0) {
        HLE_LOGI("[CreateFile] '%s' (disp=%u) -> FAILED (%s)", path, disp, strerror(errno));
        t_last_error = (errno == ENOENT) ? 2 : 5;
        return (uint64_t)-1; /* INVALID_HANDLE_VALUE */
    }
    int slot = alloc_file_handle(fd);
    if (slot < 0) {
        close(fd);
        t_last_error = 4;
        return (uint64_t)-1;
    }
    HLE_LOGI("[CreateFile] '%s' -> handle=%#llx", path, (unsigned long long)(FILE_HANDLE_BASE + slot));
    t_last_error = 0;
    return FILE_HANDLE_BASE + (uint64_t)slot;
}

static void hle_CreateFileA(CPU *c)
{
    RET64(c, do_create_file((const char *)(uintptr_t)ARG1(c),
                            (uint32_t)ARG2(c), (uint32_t)ARG5(c)));
}

static void hle_CreateFileW(CPU *c)
{
    char in[512];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), in, sizeof(in));
    RET64(c, do_create_file(in, (uint32_t)ARG2(c), (uint32_t)ARG5(c)));
}

static void hle_ReadFile(CPU *c)
{
    int fd = get_file_fd(ARG1(c));
    void *buf = (void *)(uintptr_t)ARG2(c);
    uint32_t to_read = (uint32_t)ARG3(c);
    uint64_t out_rd  = ARG4(c);
    if (fd < 0 || !buf) { t_last_error = 6; RET64(c, 0); return; }
    ssize_t n = read(fd, buf, to_read);
    if (n < 0) { t_last_error = 5; if (out_rd) wr32(out_rd, 0); RET64(c, 0); return; }
    if (out_rd) wr32(out_rd, (uint32_t)n);
    RET64(c, 1);
}

static void hle_WriteFile(CPU *c)
{
    uint64_t h = ARG1(c);
    const void *buf = (const void *)(uintptr_t)ARG2(c);
    uint32_t to_write = (uint32_t)ARG3(c);
    uint64_t out_wr   = ARG4(c);
    if (h == 0x1002 || h == 0x1003) { /* stdout / stderr */
        if (out_wr) wr32(out_wr, to_write);
        RET64(c, 1);
        return;
    }
    int fd = get_file_fd(h);
    if (fd < 0 || !buf) { t_last_error = 6; RET64(c, 0); return; }
    ssize_t n = write(fd, buf, to_write);
    if (n < 0) { t_last_error = 5; if (out_wr) wr32(out_wr, 0); RET64(c, 0); return; }
    if (out_wr) wr32(out_wr, (uint32_t)n);
    RET64(c, 1);
}

static void hle_SetFilePointer(CPU *c)
{
    int fd = get_file_fd(ARG1(c));
    int32_t dist_lo = (int32_t)(uint32_t)ARG2(c);
    uint64_t hi_ptr = ARG3(c);
    uint32_t method = (uint32_t)ARG4(c);
    if (fd < 0) { t_last_error = 6; RET64(c, 0xFFFFFFFFu); return; }
    int64_t dist = dist_lo;
    if (hi_ptr) {
        int32_t hi = (int32_t)rd32(hi_ptr);
        dist = ((int64_t)hi << 32) | (uint32_t)dist_lo;
    }
    int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
    off_t pos = lseek(fd, (off_t)dist, whence);
    if (pos < 0) { t_last_error = 5; RET64(c, 0xFFFFFFFFu); return; }
    if (hi_ptr) wr32(hi_ptr, (uint32_t)((uint64_t)pos >> 32));
    RET64(c, (uint32_t)pos);
}

static void hle_SetFilePointerEx(CPU *c)
{
    int fd = get_file_fd(ARG1(c));
    int64_t dist = (int64_t)ARG2(c);
    uint64_t out_pos = ARG3(c);
    uint32_t method  = (uint32_t)ARG4(c);
    if (fd < 0) { t_last_error = 6; RET64(c, 0); return; }
    int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
    off_t pos = lseek(fd, (off_t)dist, whence);
    if (pos < 0) { t_last_error = 5; RET64(c, 0); return; }
    if (out_pos) wr64(out_pos, (uint64_t)pos);
    RET64(c, 1);
}

static void hle_GetFileSize(CPU *c)
{
    int fd = get_file_fd(ARG1(c));
    uint64_t hi_ptr = ARG2(c);
    if (fd < 0) { t_last_error = 6; RET64(c, 0xFFFFFFFFu); return; }
    struct stat st;
    if (fstat(fd, &st) != 0) { t_last_error = 5; RET64(c, 0xFFFFFFFFu); return; }
    uint64_t sz = (uint64_t)st.st_size;
    if (hi_ptr) wr32(hi_ptr, (uint32_t)(sz >> 32));
    RET64(c, (uint32_t)sz);
}

static void hle_FlushFileBuffers(CPU *c)
{
    int fd = get_file_fd(ARG1(c));
    if (fd >= 0) fsync(fd);
    RET64(c, 1);
}

static void hle_SetEndOfFile(CPU *c)
{
    int fd = get_file_fd(ARG1(c));
    if (fd < 0) { RET64(c, 0); return; }
    off_t cur = lseek(fd, 0, SEEK_CUR);
    RET64(c, (cur >= 0 && ftruncate(fd, cur) == 0) ? 1 : 0);
}

static void hle_CreateDirectoryA(CPU *c)
{
    char path[512];
    resolve_win_path((const char *)(uintptr_t)ARG1(c), path, sizeof(path));
    RET64(c, (mkdir(path, 0755) == 0 || errno == EEXIST) ? 1 : 0);
}

static void hle_CreateDirectoryW(CPU *c)
{
    char in[512], path[512];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), in, sizeof(in));
    resolve_win_path(in, path, sizeof(path));
    RET64(c, (mkdir(path, 0755) == 0 || errno == EEXIST) ? 1 : 0);
}

static void hle_DeleteFileA(CPU *c)
{
    char path[512];
    resolve_win_path((const char *)(uintptr_t)ARG1(c), path, sizeof(path));
    RET64(c, unlink(path) == 0 ? 1 : 0);
}

static void hle_DeleteFileW(CPU *c)
{
    char in[512], path[512];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), in, sizeof(in));
    resolve_win_path(in, path, sizeof(path));
    RET64(c, unlink(path) == 0 ? 1 : 0);
}

static void hle_CoInitialize(CPU *c)   { (void)ARG1(c); RET64(c, 0); /* S_OK */ }
static void hle_CoInitializeEx(CPU *c) { (void)ARG1(c); RET64(c, 0); /* S_OK */ }
static void hle_CoUninitialize(CPU *c) { RET64(c, 0); }
static void hle_CoTaskMemFree(CPU *c)  { free((void *)(uintptr_t)ARG1(c)); RET64(c, 0); }

static void hle_SHGetFolderPathW(CPU *c)
{
    /* ARG5 = pszPath (WCHAR[MAX_PATH]) */
    uint16_t *out = (uint16_t *)(uintptr_t)ARG5(c);
    if (out) {
        const char *ext = SDL_AndroidGetExternalStoragePath();
        const char *p = ext ? ext : "/sdcard/draeudg";
        size_t i = 0;
        while (i < 259 && p[i]) { out[i] = (uint16_t)(uint8_t)p[i]; i++; }
        out[i] = 0;
    }
    RET64(c, 0); /* S_OK */
}

/* ---- Steam stubs ---- */
static struct {
    uint64_t vtbl[64];
} g_fake_steam_client_vtbl, g_fake_steam_sub_vtbl;

static struct {
    uint64_t *vptr;
} g_fake_steam_client_iface, g_fake_steam_sub_iface;

static void hle_steam_client_getter(CPU *c)
{
    /* ISteamClient::GetISteam* methods return a sub-interface pointer */
    RET64(c, (uint64_t)(uintptr_t)&g_fake_steam_sub_iface);
}

static void hle_steam_sub_stub(CPU *c)
{
    if (g_trace_imports) {
        HLE_LOGI("[Steam sub vtable call] from rip=%#llx rcx=%#llx",
                 (unsigned long long)c->rip, (unsigned long long)c->rcx);
    }
    RET64(c, 1);
}

static void hle_SteamAPI_RestartAppIfNecessary(CPU *c) { RET64(c, 0); /* false = don't restart */ }
static void hle_SteamAPI_Init(CPU *c)                  { RET64(c, 1); }
static void hle_SteamAPI_Shutdown(CPU *c)              { RET64(c, 0); }
static void hle_SteamAPI_RunCallbacks(CPU *c)          { RET64(c, 0); }
static void hle_SteamAPI_RegisterCallback(CPU *c)      { RET64(c, 0); }
static void hle_SteamAPI_UnregisterCallback(CPU *c)    { RET64(c, 0); }
static void hle_SteamAPI_GetHSteamUser(CPU *c)         { RET64(c, 1); }
static void hle_SteamAPI_GetHSteamPipe(CPU *c)         { RET64(c, 1); }

static void hle_SteamInternal_ContextInit(CPU *c)
{
    uint64_t arg = ARG1(c);
    if (!arg) { RET64(c, 0); return; }
    uint64_t *fields = (uint64_t *)(uintptr_t)arg;
    uint64_t fn      = fields[0];
    uint64_t ctx_ptr = arg + 16ull;
    if (fields[1] == 0) {
        fields[1] = 1;
        if (fn >= g_guest.live_base && fn < g_guest.live_base + g_guest.size_of_image) {
            host_call_guest(fn, ctx_ptr, 0, 0, 0);
        }
    }
    RET64(c, ctx_ptr);
}

static void hle_SteamInternal_CreateInterface(CPU *c)
{
    const char *ver = (const char *)(uintptr_t)ARG1(c);
    HLE_LOGI("[SteamInternal_CreateInterface] '%s'", ver ? ver : "(null)");
    if (ver && strncmp(ver, "SteamClient", 11) == 0) {
        RET64(c, (uint64_t)(uintptr_t)&g_fake_steam_client_iface);
        return;
    }
    RET64(c, (uint64_t)(uintptr_t)&g_fake_steam_sub_iface);
}

/* ---- D3D11 / DXGI COM skeleton (bring-up & call tracing) ---- */
static void hle_d3d_ok(CPU *c)      { RET64(c, 0); /* S_OK */ }
static void hle_d3d_addref(CPU *c)  { RET64(c, 1); }
static void hle_d3d_release(CPU *c) { RET64(c, 0); }

/* ---- Threads (KERNEL32) ---- */
typedef struct { uint64_t start; uint64_t param; int slot; } hle_thr_arg_t;

static void thr_mark_done(int slot, uint32_t code)
{
    if (slot < 0 || slot >= MAX_HLE_THREADS) return;
    pthread_mutex_lock(&g_sync_mtx);
    if (g_threads[slot].used) {
        g_threads[slot].done = 1;
        g_threads[slot].exit_code = code;
        pthread_cond_broadcast(&g_threads[slot].cond);
        if (g_threads[slot].closed) {
            g_threads[slot].used = 0;
            pthread_cond_destroy(&g_threads[slot].cond);
        }
    }
    pthread_mutex_unlock(&g_sync_mtx);
}

static void *hle_thread_entry(void *p)
{
    hle_thr_arg_t *ta = (hle_thr_arg_t *)p;
    uint64_t s = ta->start, arg = ta->param;
    int slot = ta->slot;
    free(ta);
    g_tls_thr_slot = slot;
    uint64_t ret = host_call_guest(s, arg, 0, 0, 0);
    thr_mark_done(slot, (uint32_t)ret);
    return NULL;
}

static void hle_CreateThread(CPU *c)
{
    uint64_t start = ARG3(c);
    uint64_t param = ARG4(c);
    uint64_t p_tid = ARG6(c);
    hle_thr_arg_t *ta = (hle_thr_arg_t *)malloc(sizeof(*ta));
    if (!ta) { RET64(c, 0); return; }

    pthread_mutex_lock(&g_sync_mtx);
    int slot = -1;
    for (int i = 0; i < MAX_HLE_THREADS; i++) {
        if (!g_threads[i].used) {
            g_threads[i].used = 1;
            g_threads[i].done = 0;
            g_threads[i].closed = 0;
            g_threads[i].exit_code = 0x103u; /* STILL_ACTIVE */
            pthread_cond_init(&g_threads[i].cond, NULL);
            slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_sync_mtx);

    if (slot < 0) { free(ta); RET64(c, 0); return; }

    ta->start = start; ta->param = param; ta->slot = slot;
    pthread_t tid;
    if (pthread_create(&tid, NULL, hle_thread_entry, ta) != 0) {
        pthread_mutex_lock(&g_sync_mtx);
        g_threads[slot].used = 0;
        pthread_cond_destroy(&g_threads[slot].cond);
        pthread_mutex_unlock(&g_sync_mtx);
        free(ta); RET64(c, 0); return;
    }
    pthread_detach(tid);
    if (p_tid) wr32(p_tid, (uint32_t)(uintptr_t)tid);
    HLE_LOGI("[CreateThread] start=%#llx param=%#llx handle=%#llx",
             (unsigned long long)start, (unsigned long long)param,
             (unsigned long long)(THREAD_HANDLE_BASE + (uint64_t)slot));
    RET64(c, THREAD_HANDLE_BASE + (uint64_t)slot);
}

static void hle_ExitThread(CPU *c)
{
    uint32_t code = (uint32_t)ARG1(c);
    thr_mark_done(g_tls_thr_slot, code);
    pthread_exit(NULL);
}

static void hle_GetExitCodeThread(CPU *c)
{
    uint64_t h = ARG1(c);
    uint64_t p_code = ARG2(c);
    uint32_t code = 0;
    if (h >= THREAD_HANDLE_BASE && h < THREAD_HANDLE_BASE + MAX_HLE_THREADS) {
        int idx = (int)(h - THREAD_HANDLE_BASE);
        pthread_mutex_lock(&g_sync_mtx);
        if (g_threads[idx].used) {
            code = g_threads[idx].done ? g_threads[idx].exit_code : 0x103u;
        }
        pthread_mutex_unlock(&g_sync_mtx);
    }
    if (p_code) wr32(p_code, code);
    RET64(c, 1);
}
static void hle_SetThreadPriority(CPU *c) { (void)ARG1(c); RET64(c, 1); }
static void hle_GetThreadPriority(CPU *c) { (void)ARG1(c); RET64(c, 0); }
static void hle_SetThreadAffinityMask(CPU *c) { RET64(c, 1); }
static void hle_GetProcessAffinityMask(CPU *c) {
    if (ARG2(c)) wr64(ARG2(c), 0xF);
    if (ARG3(c)) wr64(ARG3(c), 0xF);
    RET64(c, 1);
}
static void hle_SetThreadExecutionState(CPU *c) { RET64(c, 0x80000000u); }

/* ---- FindFirstFileW / MoveFile / FileTime ---- */
static void hle_FindFirstFileW(CPU *c)
{
    /* ARG1=lpFileName, ARG2=lpFindFileData (WIN32_FIND_DATAW = 592 bytes) */
    char in[512], path[512];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), in, sizeof(in));
    resolve_win_path(in, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0 && ARG2(c)) {
        memset((void *)(uintptr_t)ARG2(c), 0, 592);
        wr32(ARG2(c), S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
        wr32(ARG2(c) + 32, (uint32_t)(st.st_size & 0xFFFFFFFFu));
        RET64(c, 0x20001ull);
        return;
    }
    t_last_error = 2;
    RET64(c, (uint64_t)-1);
}
static void hle_FindClose(CPU *c) { (void)ARG1(c); RET64(c, 1); }
static void hle_MoveFileA(CPU *c) {
    char p1[512], p2[512];
    resolve_win_path((const char *)(uintptr_t)ARG1(c), p1, sizeof(p1));
    resolve_win_path((const char *)(uintptr_t)ARG2(c), p2, sizeof(p2));
    RET64(c, rename(p1, p2) == 0 ? 1 : 0);
}
static void hle_MoveFileW(CPU *c) {
    char i1[512], i2[512], p1[512], p2[512];
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG1(c), i1, sizeof(i1));
    utf16le_to_ascii((const uint16_t *)(uintptr_t)ARG2(c), i2, sizeof(i2));
    resolve_win_path(i1, p1, sizeof(p1));
    resolve_win_path(i2, p2, sizeof(p2));
    RET64(c, rename(p1, p2) == 0 ? 1 : 0);
}
static void hle_FileTimeToLocalFileTime(CPU *c) {
    if (ARG1(c) && ARG2(c)) wr64(ARG2(c), rd64(ARG1(c)));
    RET64(c, 1);
}
static void hle_FileTimeToSystemTime(CPU *c) {
    if (ARG2(c)) {
        memset((void *)(uintptr_t)ARG2(c), 0, 16);
        wr16(ARG2(c) + 0, 2026); wr16(ARG2(c) + 2, 1); wr16(ARG2(c) + 6, 1);
    }
    RET64(c, 1);
}

/* ---- USER32 Windowing & Input & Dialogs ---- */
static uint64_t g_wnd_proc = 0;
static uint64_t g_dlg_user = 0;
static uint64_t g_wnd_userdata = 0;
static int      g_quit_posted = 0;
#define FAKE_HWND 0x00010001ull

static void hle_RegisterClassExW(CPU *c) {
    uint64_t wc = ARG1(c);
    if (wc) g_wnd_proc = rd64(wc + 8); /* WNDCLASSEXW::lpfnWndProc at +8 on Win64 */
    RET64(c, 0x1001);
}
static void hle_CreateWindowExW(CPU *c) {
    HLE_LOGI("[CreateWindowExW] -> HWND=%#llx", (unsigned long long)FAKE_HWND);
    RET64(c, FAKE_HWND);
}
static void hle_DestroyWindow(CPU *c)    { RET64(c, 1); }
static void hle_ShowWindow(CPU *c)       { RET64(c, 1); }
static void hle_UpdateWindow(CPU *c)     { RET64(c, 1); }
static void hle_MoveWindow(CPU *c)       { RET64(c, 1); }
static void hle_SetWindowPos(CPU *c)     { RET64(c, 1); }
static void hle_SetWindowTextA(CPU *c)   { RET64(c, 1); }
static void hle_EnableWindow(CPU *c)     { RET64(c, 1); }
static void hle_InvalidateRect(CPU *c)   { RET64(c, 1); }
static void hle_FindWindowA(CPU *c)      { RET64(c, 0); }
static void hle_AdjustWindowRect(CPU *c) { RET64(c, 1); }
static void hle_SetRect(CPU *c) {
    if (ARG1(c)) {
        wr32(ARG1(c) + 0, (uint32_t)ARG2(c)); wr32(ARG1(c) + 4, (uint32_t)ARG3(c));
        wr32(ARG1(c) + 8, (uint32_t)ARG4(c)); wr32(ARG1(c) + 12, (uint32_t)ARG5(c));
    }
    RET64(c, 1);
}
static void hle_GetWindowRect(CPU *c) {
    if (ARG2(c)) { wr32(ARG2(c)+0, 0); wr32(ARG2(c)+4, 0); wr32(ARG2(c)+8, 1280); wr32(ARG2(c)+12, 720); }
    RET64(c, 1);
}
static void hle_GetClientRect(CPU *c)    { hle_GetWindowRect(c); }
static void hle_SetWindowLongPtrW(CPU *c)
{
    int32_t idx = (int32_t)(uint32_t)ARG2(c);
    uint64_t nv = ARG3(c);
    if (idx == -4 /* GWLP_WNDPROC */)  { uint64_t o = g_wnd_proc;     g_wnd_proc = nv;     RET64(c, o); return; }
    if (idx == 0x10 /* DWLP_USER */)   { uint64_t o = g_dlg_user;     g_dlg_user = nv;     RET64(c, o); return; }
    if (idx == -21 /* GWLP_USERDATA */){ uint64_t o = g_wnd_userdata; g_wnd_userdata = nv; RET64(c, o); return; }
    RET64(c, 0);
}
static void hle_GetWindowLongPtrW(CPU *c)
{
    int32_t idx = (int32_t)(uint32_t)ARG2(c);
    if (idx == -4)   { RET64(c, g_wnd_proc);     return; }
    if (idx == 0x10) { RET64(c, g_dlg_user);     return; }
    if (idx == -21)  { RET64(c, g_wnd_userdata); return; }
    RET64(c, 0);
}
static void hle_DefWindowProcW(CPU *c)   { RET64(c, 0); }
static void hle_BeginPaint(CPU *c)       { if (ARG2(c)) memset((void*)(uintptr_t)ARG2(c), 0, 72); RET64(c, 0x5001); }
static void hle_EndPaint(CPU *c)         { RET64(c, 1); }
static void hle_FillRect(CPU *c)         { RET64(c, 1); }
static void hle_LoadIconW(CPU *c)        { RET64(c, 0x6001); }
static void hle_LoadCursorW(CPU *c)      { RET64(c, 0x6002); }
static void hle_SetCursor(CPU *c)        { RET64(c, 0x6002); }
static void hle_ShowCursor(CPU *c)       { RET64(c, 0); }
static void hle_DrawIcon(CPU *c)         { RET64(c, 1); }
static pthread_mutex_t g_mouse_mtx = PTHREAD_MUTEX_INITIALIZER;
static float g_mouse_dx = 0.0f;
static float g_mouse_dy = 0.0f;
static int   g_pc_mouse_cam = 1;
static int   g_mouse_latched_dx = 0;
static int   g_mouse_latched_dy = 0;
static int32_t g_mouse_cx = 640;
static int32_t g_mouse_cy = 360;

JNIEXPORT void JNICALL
Java_com_wheatleyinspace_draeudg_GameActivity_nativeAddMouseDelta(
    JNIEnv *env, jclass cls, jfloat dx, jfloat dy)
{
    (void)env; (void)cls;
    pthread_mutex_lock(&g_mouse_mtx);
    g_mouse_dx += (float)dx;
    g_mouse_dy += (float)dy;
    pthread_mutex_unlock(&g_mouse_mtx);
}

JNIEXPORT void JNICALL
Java_com_wheatleyinspace_draeudg_GameActivity_nativeSetMouseCamEnabled(
    JNIEnv *env, jclass cls, jboolean enabled)
{
    (void)env; (void)cls;
    pthread_mutex_lock(&g_mouse_mtx);
    g_pc_mouse_cam = enabled ? 1 : 0;
    if (!enabled) {
        g_mouse_dx = 0.0f;
        g_mouse_dy = 0.0f;
    }
    pthread_mutex_unlock(&g_mouse_mtx);
}

int hle_is_mouse_cam_enabled(void)
{
    pthread_mutex_lock(&g_mouse_mtx);
    int en = g_pc_mouse_cam;
    pthread_mutex_unlock(&g_mouse_mtx);
    return en;
}

void hle_consume_mouse_delta(float *out_dx, float *out_dy)
{
    pthread_mutex_lock(&g_mouse_mtx);
    *out_dx = g_mouse_dx;
    *out_dy = g_mouse_dy;
    g_mouse_dx = 0.0f;
    g_mouse_dy = 0.0f;
    g_mouse_latched_dx = 0;
    g_mouse_latched_dy = 0;
    pthread_mutex_unlock(&g_mouse_mtx);
}

static void hle_GetCursorPos(CPU *c)
{
    if (ARG1(c)) {
        pthread_mutex_lock(&g_mouse_mtx);
        int dx = (int)g_mouse_dx;
        int dy = (int)g_mouse_dy;
        g_mouse_latched_dx = dx;
        g_mouse_latched_dy = dy;
        int32_t cx = g_mouse_cx;
        int32_t cy = g_mouse_cy;
        pthread_mutex_unlock(&g_mouse_mtx);
        int32_t px = cx + dx;
        int32_t py = cy + dy;
        int32_t max_x = cx * 2 - 2;
        int32_t max_y = cy * 2 - 2;
        if (px < 1) px = 1; else if (max_x > 1 && px > max_x) px = max_x;
        if (py < 1) py = 1; else if (max_y > 1 && py > max_y) py = max_y;
        wr32(ARG1(c),     (uint32_t)px);
        wr32(ARG1(c) + 4, (uint32_t)py);
    }
    RET64(c, 1);
}
static void hle_SetCursorPos(CPU *c)
{
    int32_t x = (int32_t)(uint32_t)ARG1(c);
    int32_t y = (int32_t)(uint32_t)ARG2(c);
    pthread_mutex_lock(&g_mouse_mtx);
    if (x > 16 && y > 16) {
        g_mouse_cx = x;
        g_mouse_cy = y;
    }
    if (g_mouse_latched_dx != 0 || g_mouse_latched_dy != 0) {
        g_mouse_dx -= (float)g_mouse_latched_dx;
        g_mouse_dy -= (float)g_mouse_latched_dy;
        g_mouse_latched_dx = 0;
        g_mouse_latched_dy = 0;
    }
    pthread_mutex_unlock(&g_mouse_mtx);
    RET64(c, 1);
}
static void hle_ScreenToClient(CPU *c)   { RET64(c, 1); }
static void hle_ClientToScreen(CPU *c)   { RET64(c, 1); }
/* ---- Virtual PS4 DualShock 4 + Physical SDL_GameController -> XInput ---- */
static pthread_mutex_t g_pad_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_pad_pkt = 1;
static uint16_t g_pad_btns = 0;
static int16_t  g_pad_lx = 0, g_pad_ly = 0, g_pad_rx = 0, g_pad_ry = 0;
static uint8_t  g_pad_lt = 0, g_pad_rt = 0;
static volatile int g_xinput_seen = 0;

JNIEXPORT void JNICALL
Java_com_wheatleyinspace_draeudg_GameActivity_nativeSetPadState(
    JNIEnv *env, jclass cls,
    jint buttons, jint lx, jint ly, jint rx, jint ry, jint lt, jint rt)
{
    (void)env; (void)cls;
    pthread_mutex_lock(&g_pad_mtx);
    g_pad_btns = (uint16_t)(buttons & 0xFFFF);
    g_pad_lx   = (int16_t)lx;
    g_pad_ly   = (int16_t)ly;
    g_pad_rx   = (int16_t)rx;
    g_pad_ry   = (int16_t)ry;
    g_pad_lt   = (uint8_t)lt;
    g_pad_rt   = (uint8_t)rt;
    g_pad_pkt++;
    pthread_mutex_unlock(&g_pad_mtx);
}

extern volatile float g_rstick_cam_mult;
JNIEXPORT void JNICALL
Java_com_wheatleyinspace_draeudg_GameActivity_nativeSetCamBoost(
    JNIEnv *env, jclass cls, jfloat boost)
{
    (void)env; (void)cls;
    if (boost < 0.5f) boost = 0.5f;
    if (boost > 6.0f) boost = 6.0f;
    g_rstick_cam_mult = boost;
}

static void hle_GetKeyboardState(CPU *c)
{
    uint64_t buf = ARG1(c);
    if (buf) {
        uint8_t *ks = (uint8_t *)(uintptr_t)buf;
        memset(ks, 0, 256);
        if (!g_xinput_seen) {
            uint16_t b = g_pad_btns;
            if (b & 0x1010u) ks[0x0D] = 0x80; /* Cross / Options -> VK_RETURN */
            if (b & 0x2000u) ks[0x1B] = 0x80; /* Circle -> VK_ESCAPE */
            if (b & 0x0001u) ks[0x26] = 0x80; /* Up */
            if (b & 0x0002u) ks[0x28] = 0x80; /* Down */
            if (b & 0x0004u) ks[0x25] = 0x80; /* Left */
            if (b & 0x0008u) ks[0x27] = 0x80; /* Right */
        }
    }
    RET64(c, 1);
}
static void hle_GetAsyncKeyState(CPU *c) { RET64(c, 0); }
static void hle_GetSystemMetrics(CPU *c) {
    int idx = (int)(uint32_t)ARG1(c);
    if (idx == 0 || idx == 78) { RET64(c, 1280); return; }
    if (idx == 1 || idx == 79) { RET64(c, 720);  return; }
    RET64(c, 0);
}
static void hle_PeekMessageW(CPU *c) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) g_quit_posted = 1;
    }
    if (g_quit_posted && ARG1(c)) {
        memset((void *)(uintptr_t)ARG1(c), 0, 48);
        wr32(ARG1(c) + 8, 0x0012); /* WM_QUIT */
        g_quit_posted = 0;
        RET64(c, 1);
        return;
    }
    RET64(c, 0);
}
static void hle_TranslateMessage(CPU *c) { RET64(c, 0); }
static void hle_DispatchMessageW(CPU *c) { RET64(c, 0); }
static void hle_PostMessageW(CPU *c)     { RET64(c, 1); }
static void hle_PostQuitMessage(CPU *c)  { g_quit_posted = 1; RET64(c, 0); }
static void hle_SendMessageW(CPU *c)     { RET64(c, 0); }
static void hle_DialogBoxParamW(CPU *c)
{
    uint64_t dlg_proc   = ARG4(c);
    uint64_t init_param = ARG5(c);
    HLE_LOGI("[DialogBoxParamW] tmpl=%#llx proc=%#llx param=%#llx",
             (unsigned long long)ARG2(c), (unsigned long long)dlg_proc,
             (unsigned long long)init_param);
    if (dlg_proc) {
        /* Simulate WM_INITDIALOG + clicking IDOK (Launch) */
        host_call_guest(dlg_proc, FAKE_HWND, 0x0110u /* WM_INITDIALOG */, 0, init_param);
        host_call_guest(dlg_proc, FAKE_HWND, 0x0111u /* WM_COMMAND */,    1 /* IDOK */, 0);
    }
    RET64(c, 1); /* IDOK */
}
static void hle_EndDialog(CPU *c)        { RET64(c, 1); }
static void hle_GetDlgItem(CPU *c)       { RET64(c, 0x10002); }
static struct {
    int id;
    int count;
    int cur_sel;
    int ps4_idx;
} g_dlg_cbs[16];
static int g_dlg_cb_n = 0;

static void dlg_send_item_msg(CPU *c, int is_wide)
{
    int id      = (int)(uint32_t)ARG2(c);
    uint32_t msg= (uint32_t)ARG3(c);
    uint64_t wp = ARG4(c);
    uint64_t lp = ARG5(c);

    int slot = -1;
    for (int i = 0; i < g_dlg_cb_n; i++) {
        if (g_dlg_cbs[i].id == id) { slot = i; break; }
    }
    if (slot < 0 && g_dlg_cb_n < 16) {
        slot = g_dlg_cb_n++;
        g_dlg_cbs[slot].id = id;
        g_dlg_cbs[slot].count = 0;
        g_dlg_cbs[slot].cur_sel = 0;
        g_dlg_cbs[slot].ps4_idx = -1;
    }

    if (msg == 0x014Bu /* CB_RESETCONTENT */) {
        if (slot >= 0) { g_dlg_cbs[slot].count = 0; g_dlg_cbs[slot].cur_sel = 0; g_dlg_cbs[slot].ps4_idx = -1; }
        RET64(c, 0);
        return;
    }
    if (msg == 0x0143u /* CB_ADDSTRING */) {
        char txt[128] = {0};
        if (lp) {
            if (is_wide) utf16le_to_ascii((const uint16_t *)(uintptr_t)lp, txt, sizeof(txt));
            else snprintf(txt, sizeof(txt), "%s", (const char *)(uintptr_t)lp);
        }
        int idx = (slot >= 0) ? g_dlg_cbs[slot].count++ : 0;
        HLE_LOGI("[DlgCB] id=%d ADD[%d]='%s'", id, idx, txt);
        if (slot >= 0 && (strcasestr(txt, "DualShock") || strcasestr(txt, "PS4") || strcasestr(txt, "PlayStation"))) {
            g_dlg_cbs[slot].ps4_idx = idx;
            g_dlg_cbs[slot].cur_sel = idx;
            HLE_LOGI("[DlgCB] id=%d auto-selected DualShock/PS4 idx=%d!", id, idx);
        }
        RET64(c, idx);
        return;
    }
    if (msg == 0x014Eu /* CB_SETCURSEL */) {
        if (slot >= 0) {
            if (g_dlg_cbs[slot].ps4_idx >= 0) {
                g_dlg_cbs[slot].cur_sel = g_dlg_cbs[slot].ps4_idx;
            } else {
                g_dlg_cbs[slot].cur_sel = (int)(int32_t)(uint32_t)wp;
            }
        }
        RET64(c, (slot >= 0) ? g_dlg_cbs[slot].cur_sel : 0);
        return;
    }
    if (msg == 0x0147u /* CB_GETCURSEL */) {
        int sel = (slot >= 0) ? g_dlg_cbs[slot].cur_sel : 0;
        HLE_LOGI("[DlgCB] id=%d GETCURSEL -> %d", id, sel);
        RET64(c, sel);
        return;
    }
    if (msg == 0x00F0u /* BM_GETCHECK */) {
        RET64(c, 1); /* BST_CHECKED */
        return;
    }
    RET64(c, 0);
}

static void hle_SendDlgItemMessageA(CPU *c) { dlg_send_item_msg(c, 0); }
static void hle_SendDlgItemMessageW(CPU *c) { dlg_send_item_msg(c, 1); }
static void hle_CheckRadioButton(CPU *c) { RET64(c, 1); }
static struct { int id; uint32_t val; } g_dlg_ints[16];
static int g_dlg_int_n = 0;

static void hle_GetDlgItemInt(CPU *c)
{
    int id = (int)(uint32_t)ARG2(c);
    if (ARG3(c)) wr32(ARG3(c), 1); /* lpTranslated = TRUE */
    for (int i = 0; i < g_dlg_int_n; i++) {
        if (g_dlg_ints[i].id == id) { RET64(c, g_dlg_ints[i].val); return; }
    }
    RET64(c, 100); /* default 100 (volume/etc.) */
}
static void hle_SetDlgItemInt(CPU *c)
{
    int id = (int)(uint32_t)ARG2(c);
    uint32_t val = (uint32_t)ARG3(c);
    for (int i = 0; i < g_dlg_int_n; i++) {
        if (g_dlg_ints[i].id == id) { g_dlg_ints[i].val = val; RET64(c, 1); return; }
    }
    if (g_dlg_int_n < 16) {
        g_dlg_ints[g_dlg_int_n].id = id;
        g_dlg_ints[g_dlg_int_n].val = val;
        g_dlg_int_n++;
    }
    RET64(c, 1);
}

/* ---- GDI32 / OLEAUT32 / ole32 COM ---- */
static void hle_CreateSolidBrush(CPU *c) { RET64(c, 0x7001); }
static void hle_DeleteObject(CPU *c)     { RET64(c, 1); }
static void hle_CoCreateInstance(CPU *c) { if (ARG5(c)) wr64(ARG5(c), 0); RET64(c, 0x80004002u); /* E_NOINTERFACE */ }
static void hle_CoSetProxyBlanket(CPU *c){ RET64(c, 0); }

static void hle_SysAllocString(CPU *c)
{
    const uint16_t *s = (const uint16_t *)(uintptr_t)ARG1(c);
    if (!s) { RET64(c, 0); return; }
    size_t len = 0;
    while (s[len]) len++;
    uint32_t *mem = (uint32_t *)malloc(4 + (len + 1) * 2);
    if (!mem) { RET64(c, 0); return; }
    *mem = (uint32_t)(len * 2);
    uint16_t *dst = (uint16_t *)(mem + 1);
    memcpy(dst, s, (len + 1) * 2);
    RET64(c, (uint64_t)(uintptr_t)dst);
}
static void hle_SysFreeString(CPU *c)
{
    uint64_t bstr = ARG1(c);
    if (bstr) free((void *)(uintptr_t)(bstr - 4));
    RET64(c, 0);
}

/* ---- DirectInput8 & XInput stubs ---- */
static struct { uint64_t vtbl[32]; } g_di8_vtbl, g_di8_dev_vtbl;
static struct { uint64_t *vptr; } g_di8_obj, g_di8_dev_obj;

static void hle_di8_qi(CPU *c)
{
    if (ARG3(c)) wr64(ARG3(c), ARG1(c));
    RET64(c, 0); /* S_OK */
}
static void hle_di8_enum_devices(CPU *c)
{
    /* EnumDevices(this, dwDevType, lpCallback, pvRef, dwFlags) */
    uint64_t cb    = ARG3(c);
    uint64_t pvref = ARG4(c);
    if (cb) {
        uint8_t didev[1200];
        memset(didev, 0, sizeof(didev));
        uint64_t p = (uint64_t)(uintptr_t)didev;
        wr32(p + 0,  1160);        /* dwSize (sizeof(DIDEVICEINSTANCEW)) */
        wr32(p + 4,  0x09CC054Cu); /* guidInstance.Data1 */
        wr32(p + 20, 0x09CC054Cu); /* guidProduct.Data1 (Sony VID 054C / PID 09CC) */
        wr32(p + 36, 0x00010215u); /* dwDevType: DI8DEVTYPE_GAMEPAD */
        const char *name = "Wireless Controller";
        for (int i = 0; name[i]; i++) {
            wr16(p + 40  + (uint64_t)i * 2, (uint16_t)name[i]);
            wr16(p + 560 + (uint64_t)i * 2, (uint16_t)name[i]);
        }
        (void)host_call_guest(cb, p, pvref, 0, 0);
    }
    RET64(c, 0); /* DI_OK */
}
static void hle_di8_create_device(CPU *c)
{
    if (ARG3(c)) wr64(ARG3(c), (uint64_t)(uintptr_t)&g_di8_dev_obj);
    RET64(c, 0); /* DI_OK */
}
static void hle_di8_get_device_state(CPU *c)
{
    uint32_t sz  = (uint32_t)ARG2(c);
    uint64_t buf = ARG3(c);
    if (buf && sz) {
        memset((void *)(uintptr_t)buf, 0, sz);
        if (sz >= 80) {
            /* Fill DIJOYSTATE / DIJOYSTATE2 with DualShock 4 DirectInput layout */
            uint16_t btns = g_pad_btns;
            int32_t lx = 32767 + (int32_t)g_pad_lx;
            int32_t ly = 32767 - (int32_t)g_pad_ly;
            int32_t rx = 32767 + (int32_t)g_pad_rx;
            int32_t ry = 32767 - (int32_t)g_pad_ry;
            int32_t lt = (int32_t)g_pad_lt * 257;
            int32_t rt = (int32_t)g_pad_rt * 257;
            wr32(buf + 0,  (uint32_t)lx); /* lX */
            wr32(buf + 4,  (uint32_t)ly); /* lY */
            wr32(buf + 8,  (uint32_t)rx); /* lZ  (DS4 Right X) */
            wr32(buf + 12, (uint32_t)lt); /* lRx (DS4 L2) */
            wr32(buf + 16, (uint32_t)rt); /* lRy (DS4 R2) */
            wr32(buf + 20, (uint32_t)ry); /* lRz (DS4 Right Y) */

            uint32_t pov = 0xFFFFFFFFu;
            int u = (btns & 0x0001) != 0, d = (btns & 0x0002) != 0;
            int l = (btns & 0x0004) != 0, r = (btns & 0x0008) != 0;
            if (u && r) pov = 4500;
            else if (r && d) pov = 13500;
            else if (d && l) pov = 22500;
            else if (l && u) pov = 31500;
            else if (u) pov = 0;
            else if (r) pov = 9000;
            else if (d) pov = 18000;
            else if (l) pov = 27000;
            wr32(buf + 32, pov);
            wr32(buf + 36, 0xFFFFFFFFu);
            wr32(buf + 40, 0xFFFFFFFFu);
            wr32(buf + 44, 0xFFFFFFFFu);

            uint8_t *rgb = (uint8_t *)(uintptr_t)(buf + 48);
            if (btns & 0x4000) rgb[0]  = 0x80; /* Square */
            if (btns & 0x1000) rgb[1]  = 0x80; /* Cross */
            if (btns & 0x2000) rgb[2]  = 0x80; /* Circle */
            if (btns & 0x8000) rgb[3]  = 0x80; /* Triangle */
            if (btns & 0x0100) rgb[4]  = 0x80; /* L1 */
            if (btns & 0x0200) rgb[5]  = 0x80; /* R1 */
            if (g_pad_lt > 64) rgb[6]  = 0x80; /* L2 */
            if (g_pad_rt > 64) rgb[7]  = 0x80; /* R2 */
            if (btns & 0x0020) rgb[8]  = 0x80; /* Share */
            if (btns & 0x0010) rgb[9]  = 0x80; /* Options */
            if (btns & 0x0040) rgb[10] = 0x80; /* L3 */
            if (btns & 0x0080) rgb[11] = 0x80; /* R3 */
        }
    }
    RET64(c, 0);
}
static void hle_di8_get_device_data(CPU *c)
{
    if (ARG4(c)) wr32(ARG4(c), 0); /* 0 items */
    RET64(c, 0);
}
static void hle_DirectInput8Create(CPU *c)
{
    if (ARG4(c)) wr64(ARG4(c), (uint64_t)(uintptr_t)&g_di8_obj);
    HLE_LOGI("[DirectInput8Create] -> g_di8_obj");
    RET64(c, 0);
}
static SDL_GameController *g_sdl_gc = NULL;

static void hle_XInputGetState(CPU *c)
{
    if (!g_xinput_seen) {
        g_xinput_seen = 1;
        HLE_LOGI("[XInputGetState] FIRST POLL! btns=%#x", g_pad_btns);
    }
    uint32_t user_idx = (uint32_t)ARG1(c);
    uint64_t p_state  = ARG2(c);
    if (user_idx != 0) {
        if (p_state) memset((void *)(uintptr_t)p_state, 0, 16);
        RET64(c, 1167); /* ERROR_DEVICE_NOT_CONNECTED */
        return;
    }
    if (g_sdl_gc && !SDL_GameControllerGetAttached(g_sdl_gc)) {
        SDL_GameControllerClose(g_sdl_gc);
        g_sdl_gc = NULL;
    }
    if (!g_sdl_gc && (SDL_WasInit(SDL_INIT_GAMECONTROLLER) || SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0)) {
        for (int i = 0; i < SDL_NumJoysticks(); i++) {
            if (SDL_IsGameController(i)) {
                g_sdl_gc = SDL_GameControllerOpen(i);
                if (g_sdl_gc) break;
            }
        }
    }

    pthread_mutex_lock(&g_pad_mtx);
    uint32_t pkt = g_pad_pkt;
    uint16_t btns = g_pad_btns;
    uint8_t lt = g_pad_lt, rt = g_pad_rt;
    int16_t lx = g_pad_lx, ly = g_pad_ly, rx = g_pad_rx, ry = g_pad_ry;
    pthread_mutex_unlock(&g_pad_mtx);

    if (g_sdl_gc && SDL_GameControllerGetAttached(g_sdl_gc)) {
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_DPAD_UP))    btns |= 0x0001;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN))  btns |= 0x0002;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT))  btns |= 0x0004;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) btns |= 0x0008;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_START))      btns |= 0x0010;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_BACK))       btns |= 0x0020;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_LEFTSTICK))  btns |= 0x0040;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_RIGHTSTICK)) btns |= 0x0080;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) btns |= 0x0100;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER))btns |= 0x0200;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_A))          btns |= 0x1000;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_B))          btns |= 0x2000;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_X))          btns |= 0x4000;
        if (SDL_GameControllerGetButton(g_sdl_gc, SDL_CONTROLLER_BUTTON_Y))          btns |= 0x8000;
        int16_t glt = SDL_GameControllerGetAxis(g_sdl_gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7;
        int16_t grt = SDL_GameControllerGetAxis(g_sdl_gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7;
        if (glt > lt) lt = (uint8_t)glt;
        if (grt > rt) rt = (uint8_t)grt;
        int16_t glx = SDL_GameControllerGetAxis(g_sdl_gc, SDL_CONTROLLER_AXIS_LEFTX);
        int32_t gly_i = -(int32_t)SDL_GameControllerGetAxis(g_sdl_gc, SDL_CONTROLLER_AXIS_LEFTY);
        int16_t gly = (int16_t)(gly_i > 32767 ? 32767 : gly_i);
        int16_t grx = SDL_GameControllerGetAxis(g_sdl_gc, SDL_CONTROLLER_AXIS_RIGHTX);
        int32_t gry_i = -(int32_t)SDL_GameControllerGetAxis(g_sdl_gc, SDL_CONTROLLER_AXIS_RIGHTY);
        int16_t gry = (int16_t)(gry_i > 32767 ? 32767 : gry_i);
        if (abs(glx) > abs(lx)) lx = glx;
        if (abs(gly) > abs(ly)) ly = gly;
        if (abs(grx) > abs(rx)) rx = grx;
        if (abs(gry) > abs(ry)) ry = gry;
    }

    if (p_state) {
        wr32(p_state + 0,  pkt);
        wr16(p_state + 4,  btns);
        wr8(p_state + 6,   lt);
        wr8(p_state + 7,   rt);
        wr16(p_state + 8,  (uint16_t)lx);
        wr16(p_state + 10, (uint16_t)ly);
        wr16(p_state + 12, (uint16_t)rx);
        wr16(p_state + 14, (uint16_t)ry);
    }
    RET64(c, 0); /* ERROR_SUCCESS */
}

#include "wasapi_sdl.c"

/* ---- Init & dispatch ---- */
void hle64_init(void)
{
    memset(g_hle_table, 0, sizeof(g_hle_table));
    g_dyn_count = 0;

    uint64_t client_stub = alloc_dyn_hle("steam_client_getter", hle_steam_client_getter);
    uint64_t sub_stub    = alloc_dyn_hle("steam_sub_stub",      hle_steam_sub_stub);
    for (int i = 0; i < 64; i++) {
        g_fake_steam_client_vtbl.vtbl[i] = client_stub;
        g_fake_steam_sub_vtbl.vtbl[i]    = sub_stub;
    }
    g_fake_steam_client_iface.vptr = g_fake_steam_client_vtbl.vtbl;
    g_fake_steam_sub_iface.vptr    = g_fake_steam_sub_vtbl.vtbl;

    /* D3D11 / DXGI via DXVK Native */
    dxvk_bridge_init(alloc_dyn_hle);

    uint64_t d_ok      = alloc_dyn_hle("d3d_ok",      hle_d3d_ok);
    uint64_t d_addref  = alloc_dyn_hle("d3d_addref",  hle_d3d_addref);
    uint64_t d_release = alloc_dyn_hle("d3d_release", hle_d3d_release);
    wasapi_init(alloc_dyn_hle, d_ok, d_addref, d_release);

    for (int i = 0; i < 32; i++) {
        g_di8_vtbl.vtbl[i]     = d_ok;
        g_di8_dev_vtbl.vtbl[i] = d_ok;
    }
    g_di8_vtbl.vtbl[0]     = alloc_dyn_hle("di8_qi",          hle_di8_qi);
    g_di8_vtbl.vtbl[1] = d_addref;     g_di8_vtbl.vtbl[2] = d_release;
    g_di8_dev_vtbl.vtbl[0] = g_di8_vtbl.vtbl[0];
    g_di8_dev_vtbl.vtbl[1] = d_addref; g_di8_dev_vtbl.vtbl[2] = d_release;
    g_di8_vtbl.vtbl[3]     = alloc_dyn_hle("di8_create_dev",  hle_di8_create_device);
    g_di8_vtbl.vtbl[4]     = alloc_dyn_hle("di8_enum_devs",   hle_di8_enum_devices);
    g_di8_dev_vtbl.vtbl[9] = alloc_dyn_hle("di8_dev_state",   hle_di8_get_device_state);
    g_di8_dev_vtbl.vtbl[10]= alloc_dyn_hle("di8_dev_data",    hle_di8_get_device_data);
    g_di8_obj.vptr         = g_di8_vtbl.vtbl;
    g_di8_dev_obj.vptr     = g_di8_dev_vtbl.vtbl;

    reg_hle("KERNEL32.dll", "GetLastError",                        hle_GetLastError);
    reg_hle("KERNEL32.dll", "SetLastError",                        hle_SetLastError);
    reg_hle("KERNEL32.dll", "GetCurrentProcessId",                 hle_GetCurrentProcessId);
    reg_hle("KERNEL32.dll", "GetCurrentThreadId",                  hle_GetCurrentThreadId);
    reg_hle("KERNEL32.dll", "GetCurrentProcess",                   hle_GetCurrentProcess);
    reg_hle("KERNEL32.dll", "GetCurrentThread",                    hle_GetCurrentThread);
    reg_hle("KERNEL32.dll", "IsDebuggerPresent",                   hle_IsDebuggerPresent);
    reg_hle("KERNEL32.dll", "IsProcessorFeaturePresent",           hle_IsProcessorFeaturePresent);
    reg_hle("KERNEL32.dll", "EncodePointer",                       hle_EncodePointer);
    reg_hle("KERNEL32.dll", "DecodePointer",                       hle_DecodePointer);
    reg_hle("KERNEL32.dll", "GetTickCount",                        hle_GetTickCount);
    reg_hle("KERNEL32.dll", "QueryPerformanceCounter",             hle_QueryPerformanceCounter);
    reg_hle("KERNEL32.dll", "QueryPerformanceFrequency",           hle_QueryPerformanceFrequency);
    reg_hle("KERNEL32.dll", "GetSystemTimeAsFileTime",             hle_GetSystemTimeAsFileTime);
    reg_hle("KERNEL32.dll", "Sleep",                               hle_Sleep);
    reg_hle("KERNEL32.dll", "ExitProcess",                         hle_ExitProcess);
    reg_hle("KERNEL32.dll", "TerminateProcess",                    hle_TerminateProcess);
    reg_hle("KERNEL32.dll", "GetProcessHeap",                      hle_GetProcessHeap);
    reg_hle("KERNEL32.dll", "HeapAlloc",                           hle_HeapAlloc);
    reg_hle("KERNEL32.dll", "HeapReAlloc",                         hle_HeapReAlloc);
    reg_hle("KERNEL32.dll", "HeapFree",                            hle_HeapFree);
    reg_hle("KERNEL32.dll", "HeapSize",                            hle_HeapSize);
    reg_hle("KERNEL32.dll", "InitializeCriticalSection",           hle_InitializeCriticalSection);
    reg_hle("KERNEL32.dll", "InitializeCriticalSectionAndSpinCount", hle_InitializeCriticalSectionAndSpinCount);
    reg_hle("KERNEL32.dll", "DeleteCriticalSection",               hle_DeleteCriticalSection);
    reg_hle("KERNEL32.dll", "EnterCriticalSection",                hle_EnterCriticalSection);
    reg_hle("KERNEL32.dll", "LeaveCriticalSection",                hle_LeaveCriticalSection);
    reg_hle("KERNEL32.dll", "TlsAlloc",                            hle_TlsAlloc);
    reg_hle("KERNEL32.dll", "TlsGetValue",                         hle_TlsGetValue);
    reg_hle("KERNEL32.dll", "TlsSetValue",                         hle_TlsSetValue);
    reg_hle("KERNEL32.dll", "TlsFree",                             hle_TlsFree);
    reg_hle("KERNEL32.dll", "GetModuleHandleW",                    hle_GetModuleHandleW);
    reg_hle("KERNEL32.dll", "GetModuleHandleExW",                  hle_GetModuleHandleExW);
    reg_hle("KERNEL32.dll", "GetModuleFileNameA",                  hle_GetModuleFileNameA);
    reg_hle("KERNEL32.dll", "GetModuleFileNameW",                  hle_GetModuleFileNameW);
    reg_hle("KERNEL32.dll", "GetProcAddress",                      hle_GetProcAddress);
    reg_hle("KERNEL32.dll", "GetCommandLineA",                     hle_GetCommandLineA);
    reg_hle("KERNEL32.dll", "GetStartupInfoW",                     hle_GetStartupInfoW);
    reg_hle("KERNEL32.dll", "GetStdHandle",                        hle_GetStdHandle);
    reg_hle("KERNEL32.dll", "SetStdHandle",                        hle_SetStdHandle);
    reg_hle("KERNEL32.dll", "GetFileType",                         hle_GetFileType);
    reg_hle("KERNEL32.dll", "OutputDebugStringA",                  hle_OutputDebugStringA);
    reg_hle("KERNEL32.dll", "OutputDebugStringW",                  hle_OutputDebugStringW);
    reg_hle("KERNEL32.dll", "GetACP",                              hle_GetACP);
    reg_hle("KERNEL32.dll", "GetOEMCP",                            hle_GetOEMCP);
    reg_hle("KERNEL32.dll", "IsValidCodePage",                     hle_IsValidCodePage);
    reg_hle("KERNEL32.dll", "GetCPInfo",                           hle_GetCPInfo);
    reg_hle("KERNEL32.dll", "MultiByteToWideChar",                 hle_MultiByteToWideChar);
    reg_hle("KERNEL32.dll", "WideCharToMultiByte",                 hle_WideCharToMultiByte);
    reg_hle("KERNEL32.dll", "GetStringTypeW",                      hle_GetStringTypeW);
    reg_hle("KERNEL32.dll", "GetUserDefaultLCID",                  hle_GetUserDefaultLCID);
    reg_hle("KERNEL32.dll", "IsValidLocale",                       hle_IsValidLocale);
    reg_hle("KERNEL32.dll", "GetEnvironmentStringsW",              hle_GetEnvironmentStringsW);
    reg_hle("KERNEL32.dll", "FreeEnvironmentStringsW",             hle_FreeEnvironmentStringsW);
    reg_hle("KERNEL32.dll", "GetSystemInfo",                       hle_GetSystemInfo);
    reg_hle("KERNEL32.dll", "GetVersionExW",                       hle_GetVersionExW);
    reg_hle("KERNEL32.dll", "LCMapStringW",                        hle_LCMapStringW);
    reg_hle("KERNEL32.dll", "GetLocaleInfoW",                      hle_GetLocaleInfoW);
    reg_hle("KERNEL32.dll", "EnumSystemLocalesW",                  hle_EnumSystemLocalesW);
    reg_hle("KERNEL32.dll", "GetEnvironmentVariableA",             hle_GetEnvironmentVariableA);
    reg_hle("KERNEL32.dll", "GetConsoleMode",                      hle_GetConsoleMode);
    reg_hle("KERNEL32.dll", "GetConsoleCP",                        hle_GetConsoleCP);
    reg_hle("KERNEL32.dll", "WriteConsoleW",                       hle_WriteConsoleW);
    reg_hle("KERNEL32.dll", "ReadConsoleW",                        hle_ReadConsoleW);
    reg_hle("KERNEL32.dll", "RaiseException",                      hle_RaiseException);
    reg_hle("KERNEL32.dll", "SetUnhandledExceptionFilter",         hle_SetUnhandledExceptionFilter);
    reg_hle("KERNEL32.dll", "UnhandledExceptionFilter",            hle_UnhandledExceptionFilter);
    reg_hle("KERNEL32.dll", "LoadLibraryW",                        hle_LoadLibraryW);
    reg_hle("KERNEL32.dll", "LoadLibraryExW",                      hle_LoadLibraryExW);
    reg_hle("KERNEL32.dll", "GetPrivateProfileIntW",               hle_GetPrivateProfileIntW);
    reg_hle("KERNEL32.dll", "WritePrivateProfileStringW",          hle_WritePrivateProfileStringW);
    reg_hle("KERNEL32.dll", "CreateMutexW",                        hle_CreateMutexW);
    reg_hle("KERNEL32.dll", "ReleaseMutex",                        hle_ReleaseMutex);
    reg_hle("KERNEL32.dll", "CreateEventA",                        hle_CreateEventA);
    reg_hle("KERNEL32.dll", "SetEvent",                            hle_SetEvent);
    reg_hle("KERNEL32.dll", "ResetEvent",                          hle_ResetEvent);
    reg_hle("KERNEL32.dll", "WaitForSingleObject",                 hle_WaitForSingleObject);
    reg_hle("KERNEL32.dll", "CloseHandle",                         hle_CloseHandle);
    reg_hle("KERNEL32.dll", "GetFileAttributesA",                  hle_GetFileAttributesA);
    reg_hle("KERNEL32.dll", "GetFileAttributesW",                  hle_GetFileAttributesW);
    reg_hle("KERNEL32.dll", "CreateFileA",                         hle_CreateFileA);
    reg_hle("KERNEL32.dll", "CreateFileW",                         hle_CreateFileW);
    reg_hle("KERNEL32.dll", "ReadFile",                            hle_ReadFile);
    reg_hle("KERNEL32.dll", "WriteFile",                           hle_WriteFile);
    reg_hle("KERNEL32.dll", "SetFilePointer",                      hle_SetFilePointer);
    reg_hle("KERNEL32.dll", "SetFilePointerEx",                    hle_SetFilePointerEx);
    reg_hle("KERNEL32.dll", "GetFileSize",                         hle_GetFileSize);
    reg_hle("KERNEL32.dll", "FlushFileBuffers",                    hle_FlushFileBuffers);
    reg_hle("KERNEL32.dll", "SetEndOfFile",                        hle_SetEndOfFile);
    reg_hle("KERNEL32.dll", "CreateDirectoryA",                    hle_CreateDirectoryA);
    reg_hle("KERNEL32.dll", "CreateDirectoryW",                    hle_CreateDirectoryW);
    reg_hle("KERNEL32.dll", "DeleteFileA",                         hle_DeleteFileA);
    reg_hle("KERNEL32.dll", "DeleteFileW",                         hle_DeleteFileW);
    reg_hle("KERNEL32.dll", "CreateThread",                        hle_CreateThread);
    reg_hle("KERNEL32.dll", "ExitThread",                          hle_ExitThread);
    reg_hle("KERNEL32.dll", "GetExitCodeThread",                   hle_GetExitCodeThread);
    reg_hle("KERNEL32.dll", "SetThreadPriority",                   hle_SetThreadPriority);
    reg_hle("KERNEL32.dll", "GetThreadPriority",                   hle_GetThreadPriority);
    reg_hle("KERNEL32.dll", "SetThreadAffinityMask",               hle_SetThreadAffinityMask);
    reg_hle("KERNEL32.dll", "GetProcessAffinityMask",              hle_GetProcessAffinityMask);
    reg_hle("KERNEL32.dll", "SetThreadExecutionState",             hle_SetThreadExecutionState);
    reg_hle("KERNEL32.dll", "FindFirstFileW",                      hle_FindFirstFileW);
    reg_hle("KERNEL32.dll", "FindClose",                           hle_FindClose);
    reg_hle("KERNEL32.dll", "MoveFileA",                           hle_MoveFileA);
    reg_hle("KERNEL32.dll", "MoveFileW",                           hle_MoveFileW);
    reg_hle("KERNEL32.dll", "FileTimeToLocalFileTime",             hle_FileTimeToLocalFileTime);
    reg_hle("KERNEL32.dll", "FileTimeToSystemTime",                hle_FileTimeToSystemTime);

    reg_hle("SHELL32.dll", "SHGetFolderPathW",                     hle_SHGetFolderPathW);

    reg_hle("ole32.dll", "CoInitialize",                           hle_CoInitialize);
    reg_hle("ole32.dll", "CoInitializeEx",                         hle_CoInitializeEx);
    reg_hle("ole32.dll", "CoUninitialize",                         hle_CoUninitialize);
    reg_hle("ole32.dll", "CoTaskMemFree",                          hle_CoTaskMemFree);
    reg_hle("ole32.dll", "CoCreateInstance",                       wasapi_CoCreateInstance);
    reg_hle("ole32.dll", "CoSetProxyBlanket",                      hle_CoSetProxyBlanket);

    reg_hle("OLEAUT32.dll", "#2",                                  hle_SysAllocString);
    reg_hle("OLEAUT32.dll", "#6",                                  hle_SysFreeString);

    reg_hle("GDI32.dll", "CreateSolidBrush",                       hle_CreateSolidBrush);
    reg_hle("GDI32.dll", "DeleteObject",                           hle_DeleteObject);

    reg_hle("DINPUT8.dll", "DirectInput8Create",                   hle_DirectInput8Create);
    reg_hle("XINPUT9_1_0.dll", "XInputGetState",                   hle_XInputGetState);

    reg_hle("WINMM.dll", "timeGetTime",                            hle_timeGetTime);

    reg_hle("d3d11.dll", "D3D11CreateDevice",                      dxvk_bridge_D3D11CreateDevice);
    reg_hle("d3d11.dll", "D3D11CreateDeviceAndSwapChain",          dxvk_bridge_D3D11CreateDeviceAndSwapChain);
    reg_hle("dxgi.dll",  "CreateDXGIFactory",                      dxvk_bridge_CreateDXGIFactory);
    reg_hle("dxgi.dll",  "CreateDXGIFactory1",                     dxvk_bridge_CreateDXGIFactory);

    reg_hle("USER32.dll", "wsprintfA",                             hle_wsprintfA);
    reg_hle("USER32.dll", "wsprintfW",                             hle_wsprintfW);
    reg_hle("USER32.dll", "MessageBoxA",                           hle_MessageBoxA);
    reg_hle("USER32.dll", "MessageBoxW",                           hle_MessageBoxW);
    reg_hle("USER32.dll", "RegisterClassExW",                      hle_RegisterClassExW);
    reg_hle("USER32.dll", "CreateWindowExW",                       hle_CreateWindowExW);
    reg_hle("USER32.dll", "DestroyWindow",                         hle_DestroyWindow);
    reg_hle("USER32.dll", "ShowWindow",                            hle_ShowWindow);
    reg_hle("USER32.dll", "UpdateWindow",                          hle_UpdateWindow);
    reg_hle("USER32.dll", "MoveWindow",                            hle_MoveWindow);
    reg_hle("USER32.dll", "SetWindowPos",                          hle_SetWindowPos);
    reg_hle("USER32.dll", "SetWindowTextA",                        hle_SetWindowTextA);
    reg_hle("USER32.dll", "EnableWindow",                          hle_EnableWindow);
    reg_hle("USER32.dll", "InvalidateRect",                        hle_InvalidateRect);
    reg_hle("USER32.dll", "FindWindowA",                           hle_FindWindowA);
    reg_hle("USER32.dll", "AdjustWindowRect",                      hle_AdjustWindowRect);
    reg_hle("USER32.dll", "SetRect",                               hle_SetRect);
    reg_hle("USER32.dll", "GetWindowRect",                         hle_GetWindowRect);
    reg_hle("USER32.dll", "GetClientRect",                         hle_GetClientRect);
    reg_hle("USER32.dll", "SetWindowLongPtrW",                     hle_SetWindowLongPtrW);
    reg_hle("USER32.dll", "GetWindowLongPtrW",                     hle_GetWindowLongPtrW);
    reg_hle("USER32.dll", "DefWindowProcW",                        hle_DefWindowProcW);
    reg_hle("USER32.dll", "BeginPaint",                            hle_BeginPaint);
    reg_hle("USER32.dll", "EndPaint",                              hle_EndPaint);
    reg_hle("USER32.dll", "FillRect",                              hle_FillRect);
    reg_hle("USER32.dll", "LoadIconW",                             hle_LoadIconW);
    reg_hle("USER32.dll", "LoadCursorW",                           hle_LoadCursorW);
    reg_hle("USER32.dll", "SetCursor",                             hle_SetCursor);
    reg_hle("USER32.dll", "ShowCursor",                            hle_ShowCursor);
    reg_hle("USER32.dll", "DrawIcon",                              hle_DrawIcon);
    reg_hle("USER32.dll", "GetCursorPos",                          hle_GetCursorPos);
    reg_hle("USER32.dll", "SetCursorPos",                          hle_SetCursorPos);
    reg_hle("USER32.dll", "ScreenToClient",                        hle_ScreenToClient);
    reg_hle("USER32.dll", "ClientToScreen",                        hle_ClientToScreen);
    reg_hle("USER32.dll", "GetKeyboardState",                      hle_GetKeyboardState);
    reg_hle("USER32.dll", "GetAsyncKeyState",                      hle_GetAsyncKeyState);
    reg_hle("USER32.dll", "GetSystemMetrics",                      hle_GetSystemMetrics);
    reg_hle("USER32.dll", "PeekMessageW",                          hle_PeekMessageW);
    reg_hle("USER32.dll", "TranslateMessage",                      hle_TranslateMessage);
    reg_hle("USER32.dll", "DispatchMessageW",                      hle_DispatchMessageW);
    reg_hle("USER32.dll", "PostMessageW",                          hle_PostMessageW);
    reg_hle("USER32.dll", "PostQuitMessage",                       hle_PostQuitMessage);
    reg_hle("USER32.dll", "SendMessageW",                          hle_SendMessageW);
    reg_hle("USER32.dll", "DialogBoxParamW",                       hle_DialogBoxParamW);
    reg_hle("USER32.dll", "EndDialog",                             hle_EndDialog);
    reg_hle("USER32.dll", "GetDlgItem",                            hle_GetDlgItem);
    reg_hle("USER32.dll", "SendDlgItemMessageA",                   hle_SendDlgItemMessageA);
    reg_hle("USER32.dll", "SendDlgItemMessageW",                   hle_SendDlgItemMessageW);
    reg_hle("USER32.dll", "CheckRadioButton",                      hle_CheckRadioButton);
    reg_hle("USER32.dll", "GetDlgItemInt",                         hle_GetDlgItemInt);
    reg_hle("USER32.dll", "SetDlgItemInt",                         hle_SetDlgItemInt);

    reg_hle("steam_api64.dll", "SteamAPI_RestartAppIfNecessary",   hle_SteamAPI_RestartAppIfNecessary);
    reg_hle("steam_api64.dll", "SteamAPI_Init",                    hle_SteamAPI_Init);
    reg_hle("steam_api64.dll", "SteamAPI_Shutdown",                hle_SteamAPI_Shutdown);
    reg_hle("steam_api64.dll", "SteamAPI_RunCallbacks",            hle_SteamAPI_RunCallbacks);
    reg_hle("steam_api64.dll", "SteamAPI_RegisterCallback",        hle_SteamAPI_RegisterCallback);
    reg_hle("steam_api64.dll", "SteamAPI_UnregisterCallback",      hle_SteamAPI_UnregisterCallback);
    reg_hle("steam_api64.dll", "SteamAPI_GetHSteamUser",           hle_SteamAPI_GetHSteamUser);
    reg_hle("steam_api64.dll", "SteamAPI_GetHSteamPipe",           hle_SteamAPI_GetHSteamPipe);
    reg_hle("steam_api64.dll", "SteamInternal_ContextInit",        hle_SteamInternal_ContextInit);
    reg_hle("steam_api64.dll", "SteamInternal_CreateInterface",    hle_SteamInternal_CreateInterface);
}

void hle64_call(CPU *c, uint64_t sentinel_addr)
{
    uint64_t off = sentinel_addr - HLE_BASE;
    uint32_t idx = (uint32_t)(off / HLE_STRIDE);
    if ((off % HLE_STRIDE) != 0 || idx >= HLE_COUNT + g_dyn_count) {
        HLE_LOGE("Invalid HLE sentinel %#llx from rip=%#llx",
                 (unsigned long long)sentinel_addr, (unsigned long long)c->rip);
        dispatch_dump_state(c, "Invalid HLE sentinel");
        abort();
    }

    static uint8_t g_imp_seen[HLE_COUNT + HLE_DYN_MAX];

    if (idx >= HLE_COUNT) {
        uint32_t didx = idx - HLE_COUNT;
        if (g_trace_imports && !g_imp_seen[idx]) {
            g_imp_seen[idx] = 1;
            HLE_LOGI("[dyn #%u] %s from %#llx", didx, g_dyn_table[didx].name,
                     (unsigned long long)c->rip);
        }
        g_dyn_table[didx].fn(c);
        return;
    }

    const hle_import_t *imp = &recomp_imports[idx];
    if (!g_imp_seen[idx]) {
        g_imp_seen[idx] = 1;
        HLE_LOGI("[call #%u] %s!%s (rip=%#llx rcx=%#llx rdx=%#llx)",
                 idx, imp->dll, imp->name, (unsigned long long)c->rip,
                 (unsigned long long)c->rcx, (unsigned long long)c->rdx);
    }

    if (!g_hle_table[idx]) {
        HLE_LOGE("[HLE UNIMPLEMENTED] #%u %s!%s (from rip=%#llx, rcx=%#llx rdx=%#llx r8=%#llx r9=%#llx)",
                 idx, imp->dll, imp->name, (unsigned long long)c->rip,
                 (unsigned long long)c->rcx, (unsigned long long)c->rdx,
                 (unsigned long long)c->r8,  (unsigned long long)c->r9);
        fprintf(stderr,
                "\n[HLE UNIMPLEMENTED] #%u %s!%s (from rip=%#llx, rcx=%#llx rdx=%#llx r8=%#llx r9=%#llx)\n",
                idx, imp->dll, imp->name, (unsigned long long)c->rip,
                (unsigned long long)c->rcx, (unsigned long long)c->rdx,
                (unsigned long long)c->r8,  (unsigned long long)c->r9);
        dispatch_dump_state(c, imp->name);
        abort();
    }

    g_hle_table[idx](c);
}
