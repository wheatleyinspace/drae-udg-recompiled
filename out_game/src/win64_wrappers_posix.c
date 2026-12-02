/*
 * win64_wrappers_posix.c - Android/POSIX port of win64_wrappers.c
 *
 * Changes vs. the original:
 *   - __declspec(thread)  →  __thread
 *   - VirtualAlloc / GetLastError  →  mmap / strerror(errno)
 *   - Windows-only wrapper functions (RegisterClassExW, CreateWindowExW, …)
 *     are stubbed out or omitted — the guest runs through the HLE layer
 *     (win32hle) on Android, so these wrappers are never called.
 *   - Steam, FLS, exception-filter wrappers kept as stubs so the IAT
 *     resolver can still reference them without link errors.
 *   - bridge_call64() (MASM) does not exist; imports handled by HLE.
 */

#include "host64_posix.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <errno.h>

/* Per-thread fake TEB (declared extern in host_config_android.h) */
__thread fake_teb_t g_fake_teb;

/* ---- Thread-local CPU & guest stack ---- */
typedef struct {
    CPU      cpu;
    uint64_t stack_lo;
    uint64_t stack_hi;
    int      initialized;
} thread_cpu_t;

static __thread thread_cpu_t t_cpu;

void host_set_main_cpu(CPU *c, uint64_t stack_lo, uint64_t stack_hi)
{
    t_cpu.cpu          = *c;
    t_cpu.stack_lo     = stack_lo;
    t_cpu.stack_hi     = stack_hi;
    t_cpu.initialized  = 1;
    fake_teb_set_stack(stack_lo, stack_hi);
}

CPU *host_get_thread_cpu(uint64_t *out_stack_lo, uint64_t *out_stack_hi)
{
    if (!t_cpu.initialized) {
        void *stk = mmap(NULL, GUEST_STACK_SIZE,
                         PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (stk == MAP_FAILED) {
            fprintf(stderr, "[host64] mmap guest stack failed: %s\n", strerror(errno));
            abort();
        }
        memset(&t_cpu.cpu, 0, sizeof(t_cpu.cpu));
        t_cpu.stack_lo       = (uint64_t)(uintptr_t)stk;
        t_cpu.stack_hi       = t_cpu.stack_lo + GUEST_STACK_SIZE;
        t_cpu.cpu.rsp        = t_cpu.stack_hi - GUEST_STACK_HEADROOM;
        t_cpu.cpu.mxcsr      = 0x1F80;
        t_cpu.initialized    = 1;
        fake_teb_set_stack(t_cpu.stack_lo, t_cpu.stack_hi);
    }
    if (out_stack_lo) *out_stack_lo = t_cpu.stack_lo;
    if (out_stack_hi) *out_stack_hi = t_cpu.stack_hi;
    return &t_cpu.cpu;
}

uint64_t host_call_guest(uint64_t guest_va, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    CPU *cur = host_get_thread_cpu(NULL, NULL);
    CPU saved = *cur;

    uint64_t sp = (cur->rsp - 0x40ull) & ~(uint64_t)0xFull;
    sp -= 0x20ull; /* 32-byte Win64 shadow space (kept: guest ABI is Win64) */
    cur->rsp = sp;
    push64(cur, 0); /* sentinel return address */

    cur->rcx = a1;
    cur->rdx = a2;
    cur->r8  = a3;
    cur->r9  = a4;
    cur->rip = guest_va;

    dispatch(cur, guest_va);

    uint64_t ret = cur->rax;
    *cur = saved;
    return ret;
}

/* ---- Thread creation ---- */
typedef struct {
    uint64_t guest_start;
    uint64_t param;
} thread_start_t;

static void *host_thread_entry(void *arg)
{
    thread_start_t *ts = (thread_start_t *)arg;
    uint64_t start = ts->guest_start;
    uint64_t param = ts->param;
    free(ts);
    host_call_guest(start, param, 0, 0, 0);
    return NULL;
}

/* wrap_CreateThread: used by resolve_import_wrapper */
static HANDLE wrap_CreateThread_posix(
    LPSECURITY_ATTRIBUTES lpThreadAttributes,
    SIZE_T dwStackSize,
    LPTHREAD_START_ROUTINE lpStartAddress,
    LPVOID lpParameter,
    DWORD dwCreationFlags,
    DWORD *lpThreadId)
{
    (void)lpThreadAttributes; (void)dwStackSize; (void)dwCreationFlags;
    thread_start_t *ts = (thread_start_t *)malloc(sizeof(*ts));
    if (!ts) return NULL;
    ts->guest_start = (uint64_t)(uintptr_t)lpStartAddress;
    ts->param       = (uint64_t)(uintptr_t)lpParameter;
    if (g_trace_imports)
        fprintf(stderr, "[CreateThread] guest_start=%#llx param=%#llx\n",
                (unsigned long long)ts->guest_start, (unsigned long long)ts->param);
    pthread_t tid;
    if (pthread_create(&tid, NULL, host_thread_entry, ts) != 0) {
        free(ts);
        return NULL;
    }
    pthread_detach(tid);
    if (lpThreadId) *lpThreadId = (DWORD)(uintptr_t)tid;
    return (HANDLE)(uintptr_t)tid;
}

static void wrap_ExitThread_posix(DWORD dwExitCode)
{
    (void)dwExitCode;
    pthread_exit(NULL);
}

/* ---- TLS / FLS stubs ----
 * On Android the guest's CRT FLS usage goes through the HLE layer. These
 * stubs prevent link errors if the resolver path is ever hit. */
static DWORD wrap_FlsAlloc_posix(void *lpCallback)
{
    (void)lpCallback;
    /* Allocate a pthread key as a rough equivalent */
    pthread_key_t key;
    if (pthread_key_create(&key, NULL) != 0) return 0xFFFFFFFFu;
    return (DWORD)key;
}

/* ---- Exception stubs ---- */
static uint64_t g_guest_unhandled_filter = 0;

static void *wrap_SetUnhandledExceptionFilter_posix(void *lpFilter)
{
    void *prev = (void *)(uintptr_t)g_guest_unhandled_filter;
    g_guest_unhandled_filter = (uint64_t)(uintptr_t)lpFilter;
    return prev;
}

static int wrap_UnhandledExceptionFilter_posix(void *ExceptionInfo)
{
    (void)ExceptionInfo;
    return 0; /* EXCEPTION_CONTINUE_SEARCH */
}

/* RtlLookupFunctionEntry / RtlPcToFileHeader: used for C++ EH unwinding.
 * On Android the guest's EH is handled by eh64.c via a setjmp table;
 * the SEH unwinder path should never be reached. Stub returns NULL. */
static void *wrap_RtlPcToFileHeader_posix(void *PcValue, void **BaseOfImage)
{
    uint64_t pc = (uint64_t)(uintptr_t)PcValue;
    if (pc >= g_guest.live_base && pc < g_guest.live_base + g_guest.size_of_image) {
        if (BaseOfImage) *BaseOfImage = (void *)(uintptr_t)g_guest.live_base;
        return (void *)(uintptr_t)g_guest.live_base;
    }
    if (BaseOfImage) *BaseOfImage = NULL;
    return NULL;
}

static void *wrap_RtlLookupFunctionEntry_posix(uint64_t ControlPc,
                                               uint64_t *ImageBase,
                                               void *HistoryTable)
{
    (void)HistoryTable;
    if (ControlPc >= g_guest.live_base &&
        ControlPc <  g_guest.live_base + g_guest.size_of_image) {
        if (ImageBase) *ImageBase = g_guest.live_base;
    } else {
        if (ImageBase) *ImageBase = 0;
    }
    return NULL; /* no RUNTIME_FUNCTION table on Android */
}

/* ---- Module path stubs ----
 * On Android the "module" is a loose .exe file on external storage.
 * GetModuleHandleW(NULL) → return the guest live_base cast as HMODULE. */
static HMODULE wrap_GetModuleHandleW_posix(LPCWSTR lpModuleName)
{
    if (!lpModuleName)
        return (HMODULE)(uintptr_t)g_guest.live_base;
    return NULL; /* other modules: not loaded natively */
}

static BOOL wrap_GetModuleHandleExW_posix(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE *phModule)
{
    (void)dwFlags;
    if (!lpModuleName) {
        if (phModule) *phModule = (HMODULE)(uintptr_t)g_guest.live_base;
        return TRUE;
    }
    if (phModule) *phModule = NULL;
    return FALSE;
}

static DWORD wrap_GetModuleFileNameA_posix(HMODULE hModule, LPSTR lpFilename, DWORD nSize)
{
    (void)hModule;
    if (!lpFilename || nSize == 0) return 0;
    DWORD len = (DWORD)strlen(g_guest.exe_path_a);
    if (len >= nSize) {
        memcpy(lpFilename, g_guest.exe_path_a, nSize - 1);
        lpFilename[nSize - 1] = '\0';
        return nSize;
    }
    memcpy(lpFilename, g_guest.exe_path_a, len + 1);
    return len;
}

static DWORD wrap_GetModuleFileNameW_posix(HMODULE hModule, LPWSTR lpFilename, DWORD nSize)
{
    (void)hModule;
    if (!lpFilename || nSize == 0) return 0;
    DWORD len = (DWORD)wcslen(g_guest.exe_path_w);
    if (len >= nSize) {
        memcpy(lpFilename, g_guest.exe_path_w, (nSize - 1) * sizeof(wchar_t));
        lpFilename[nSize - 1] = L'\0';
        return nSize;
    }
    memcpy(lpFilename, g_guest.exe_path_w, (len + 1) * sizeof(wchar_t));
    return len;
}

/* GetProcAddress: on Android no real DLLs; return NULL for unknown symbols */
static FARPROC wrap_GetProcAddress_posix(HMODULE hModule, LPCSTR lpProcName)
{
    (void)hModule;
    if (g_trace_imports) {
        if ((uintptr_t)lpProcName >> 16)
            fprintf(stderr, "[GetProcAddress] %s -> NULL (Android stub)\n", lpProcName);
        else
            fprintf(stderr, "[GetProcAddress] #%lu -> NULL (Android stub)\n",
                    (unsigned long)(uintptr_t)lpProcName);
    }
    return NULL;
}

/* LoadLibraryW / LoadLibraryExW: stubs (no Win32 DLLs on Android) */
static HMODULE wrap_LoadLibraryW_posix(LPCWSTR lpLibFileName)
{
    if (g_trace_imports)
        fprintf(stderr, "[LoadLibraryW] -> NULL (Android)\n");
    return NULL;
}
static HMODULE wrap_LoadLibraryExW_posix(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
{
    (void)lpLibFileName; (void)hFile; (void)dwFlags;
    return NULL;
}

/* ---- Steam stubs ---- */
static void *g_real_SteamAPI_RegisterCallback = NULL;
static void *g_real_SteamInternal_ContextInit  = NULL;

static void wrap_SteamAPI_RegisterCallback_posix(void *pCallback, int iCallback)
{
    /* Steam is not available on Android; silently ignore */
    (void)pCallback; (void)iCallback;
}
static void *wrap_SteamInternal_ContextInit_posix(void *pContextInitData)
{
    (void)pContextInitData;
    return NULL;
}

/* ---- resolve_import_wrapper ---- */
void *resolve_import_wrapper(const char *dll, const char *name, void *real_fn)
{
    /* Use case-insensitive compare for DLL names */
#define MATCH_DLL(d) (strcasecmp(dll, d) == 0)
#define MATCH_FN(n)  (strcmp(name, n) == 0)

    if (MATCH_DLL("KERNEL32.dll") || MATCH_DLL("kernel32.dll")) {
        if (MATCH_FN("GetModuleHandleW"))            return (void *)wrap_GetModuleHandleW_posix;
        if (MATCH_FN("GetModuleHandleExW"))          return (void *)wrap_GetModuleHandleExW_posix;
        if (MATCH_FN("GetModuleFileNameA"))          return (void *)wrap_GetModuleFileNameA_posix;
        if (MATCH_FN("GetModuleFileNameW"))          return (void *)wrap_GetModuleFileNameW_posix;
        if (MATCH_FN("LoadLibraryW"))                return (void *)wrap_LoadLibraryW_posix;
        if (MATCH_FN("LoadLibraryExW"))              return (void *)wrap_LoadLibraryExW_posix;
        if (MATCH_FN("GetProcAddress"))              return (void *)wrap_GetProcAddress_posix;
        if (MATCH_FN("CreateThread"))                return (void *)wrap_CreateThread_posix;
        if (MATCH_FN("ExitThread"))                  return (void *)wrap_ExitThread_posix;
        if (MATCH_FN("FlsAlloc"))                    return (void *)wrap_FlsAlloc_posix;
        if (MATCH_FN("SetUnhandledExceptionFilter")) return (void *)wrap_SetUnhandledExceptionFilter_posix;
        if (MATCH_FN("UnhandledExceptionFilter"))    return (void *)wrap_UnhandledExceptionFilter_posix;
        if (MATCH_FN("RtlPcToFileHeader"))           return (void *)wrap_RtlPcToFileHeader_posix;
        if (MATCH_FN("RtlLookupFunctionEntry"))      return (void *)wrap_RtlLookupFunctionEntry_posix;
    } else if (MATCH_DLL("steam_api64.dll")) {
        if (MATCH_FN("SteamAPI_RegisterCallback")) {
            g_real_SteamAPI_RegisterCallback = real_fn;
            return (void *)wrap_SteamAPI_RegisterCallback_posix;
        }
        if (MATCH_FN("SteamInternal_ContextInit")) {
            g_real_SteamInternal_ContextInit = real_fn;
            return (void *)wrap_SteamInternal_ContextInit_posix;
        }
    }

#undef MATCH_DLL
#undef MATCH_FN
    return real_fn;
}
