#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Thread-local CPU & guest stack ---- */
typedef struct {
    CPU      cpu;
    uint64_t stack_lo;
    uint64_t stack_hi;
    int      initialized;
} thread_cpu_t;

static __declspec(thread) thread_cpu_t t_cpu;

void host_set_main_cpu(CPU *c, uint64_t stack_lo, uint64_t stack_hi)
{
    t_cpu.cpu = *c;
    t_cpu.stack_lo = stack_lo;
    t_cpu.stack_hi = stack_hi;
    t_cpu.initialized = 1;
}

CPU *host_get_thread_cpu(uint64_t *out_stack_lo, uint64_t *out_stack_hi)
{
    if (!t_cpu.initialized) {
        void *stk = VirtualAlloc(NULL, GUEST_STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!stk) {
            fprintf(stderr, "[host64] VirtualAlloc guest stack failed (err=%lu)\n", GetLastError());
            abort();
        }
        memset(&t_cpu.cpu, 0, sizeof(t_cpu.cpu));
        t_cpu.stack_lo = (uint64_t)(uintptr_t)stk;
        t_cpu.stack_hi = t_cpu.stack_lo + GUEST_STACK_SIZE;
        t_cpu.cpu.rsp = t_cpu.stack_hi - GUEST_STACK_HEADROOM;
        t_cpu.cpu.mxcsr = 0x1F80;
        t_cpu.initialized = 1;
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
    sp -= 0x20ull; /* 32-byte Win64 shadow space */
    cur->rsp = sp;
    push64(cur, 0); /* sentinel return address (rsp % 16 == 8 on entry) */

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

/* ---- Module & file wrappers ---- */
static HMODULE WINAPI wrap_GetModuleHandleW(LPCWSTR lpModuleName)
{
    if (!lpModuleName)
        return (HMODULE)(uintptr_t)g_guest.live_base;
    return GetModuleHandleW(lpModuleName);
}

static BOOL WINAPI wrap_GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE *phModule)
{
    if (!lpModuleName && !(dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS)) {
        if (phModule) *phModule = (HMODULE)(uintptr_t)g_guest.live_base;
        return TRUE;
    }
    if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) && lpModuleName) {
        uint64_t a = (uint64_t)(uintptr_t)lpModuleName;
        if (a >= g_guest.live_base && a < g_guest.live_base + g_guest.size_of_image) {
            if (phModule) *phModule = (HMODULE)(uintptr_t)g_guest.live_base;
            return TRUE;
        }
    }
    return GetModuleHandleExW(dwFlags, lpModuleName, phModule);
}

static DWORD WINAPI wrap_GetModuleFileNameA(HMODULE hModule, LPSTR lpFilename, DWORD nSize)
{
    if (!hModule || hModule == (HMODULE)(uintptr_t)g_guest.live_base || hModule == g_guest.rsrc_hmodule) {
        DWORD len = (DWORD)strlen(g_guest.exe_path_a);
        if (!lpFilename || nSize == 0) return 0;
        if (len >= nSize) {
            memcpy(lpFilename, g_guest.exe_path_a, nSize - 1);
            lpFilename[nSize - 1] = '\0';
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return nSize;
        }
        memcpy(lpFilename, g_guest.exe_path_a, len + 1);
        SetLastError(ERROR_SUCCESS);
        return len;
    }
    return GetModuleFileNameA(hModule, lpFilename, nSize);
}

static DWORD WINAPI wrap_GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize)
{
    if (!hModule || hModule == (HMODULE)(uintptr_t)g_guest.live_base || hModule == g_guest.rsrc_hmodule) {
        DWORD len = (DWORD)wcslen(g_guest.exe_path_w);
        if (!lpFilename || nSize == 0) return 0;
        if (len >= nSize) {
            memcpy(lpFilename, g_guest.exe_path_w, (nSize - 1) * sizeof(wchar_t));
            lpFilename[nSize - 1] = L'\0';
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return nSize;
        }
        memcpy(lpFilename, g_guest.exe_path_w, (len + 1) * sizeof(wchar_t));
        SetLastError(ERROR_SUCCESS);
        return len;
    }
    return GetModuleFileNameW(hModule, lpFilename, nSize);
}

static HMODULE WINAPI wrap_LoadLibraryW(LPCWSTR lpLibFileName)
{
    HMODULE h = LoadLibraryW(lpLibFileName);
    if (g_trace_imports)
        fprintf(stderr, "[LoadLibraryW] %ls -> %p\n", lpLibFileName ? lpLibFileName : L"(null)", h);
    return h;
}

static HMODULE WINAPI wrap_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
{
    HMODULE h = LoadLibraryExW(lpLibFileName, hFile, dwFlags);
    if (g_trace_imports)
        fprintf(stderr, "[LoadLibraryExW] %ls (flags=%#lx) -> %p\n",
                lpLibFileName ? lpLibFileName : L"(null)", dwFlags, h);
    return h;
}

static BOOL WINAPI wrap_EnumSystemLocalesEx(LOCALE_ENUMPROCEX lpLocaleEnumProcEx, DWORD dwFlags, LPARAM lParam, LPVOID lpReserved);
static DWORD WINAPI wrap_FlsAlloc(PFLS_CALLBACK_FUNCTION lpCallback);

static FARPROC WINAPI wrap_GetProcAddress(HMODULE hModule, LPCSTR lpProcName)
{
    if (hModule == (HMODULE)(uintptr_t)g_guest.live_base) {
        return NULL;
    }
    if ((uintptr_t)lpProcName >> 16) {
        if (strcmp(lpProcName, "EnumSystemLocalesEx") == 0)
            return (FARPROC)wrap_EnumSystemLocalesEx;
        if (strcmp(lpProcName, "FlsAlloc") == 0)
            return (FARPROC)wrap_FlsAlloc;
    }
    FARPROC p = GetProcAddress(hModule, lpProcName);
    if (g_trace_imports) {
        if ((uintptr_t)lpProcName >> 16)
            fprintf(stderr, "[GetProcAddress] %p %s -> %p\n", hModule, lpProcName, p);
        else
            fprintf(stderr, "[GetProcAddress] %p #%lu -> %p\n", hModule, (unsigned long)(uintptr_t)lpProcName, p);
    }
    return p;
}

static HMODULE rsrc_or_real(HMODULE h)
{
    if ((h == (HMODULE)(uintptr_t)g_guest.live_base || h == GetModuleHandleW(NULL)) && g_guest.rsrc_hmodule)
        return g_guest.rsrc_hmodule;
    return h;
}

static HICON WINAPI wrap_LoadIconW(HINSTANCE hInstance, LPCWSTR lpIconName)
{
    return LoadIconW(rsrc_or_real(hInstance), lpIconName);
}

static HCURSOR WINAPI wrap_LoadCursorW(HINSTANCE hInstance, LPCWSTR lpCursorName)
{
    return LoadCursorW(rsrc_or_real(hInstance), lpCursorName);
}

/* ---- Thread creation ---- */
typedef struct {
    uint64_t guest_start;
    uint64_t param;
} thread_start_t;

static DWORD WINAPI host_thread_entry(LPVOID lpParam)
{
    thread_start_t *ts = (thread_start_t *)lpParam;
    uint64_t start = ts->guest_start;
    uint64_t param = ts->param;
    free(ts);

    uint64_t r = host_call_guest(start, param, 0, 0, 0);
    return (DWORD)r;
}

static HANDLE WINAPI wrap_CreateThread(
    LPSECURITY_ATTRIBUTES lpThreadAttributes,
    SIZE_T dwStackSize,
    LPTHREAD_START_ROUTINE lpStartAddress,
    LPVOID lpParameter,
    DWORD dwCreationFlags,
    LPDWORD lpThreadId)
{
    thread_start_t *ts = (thread_start_t *)malloc(sizeof(*ts));
    ts->guest_start = (uint64_t)(uintptr_t)lpStartAddress;
    ts->param = (uint64_t)(uintptr_t)lpParameter;
    if (g_trace_imports)
        fprintf(stderr, "[CreateThread] guest_start=%#llx param=%#llx\n",
                (unsigned long long)ts->guest_start, (unsigned long long)ts->param);
    return CreateThread(lpThreadAttributes, dwStackSize, host_thread_entry, ts, dwCreationFlags, lpThreadId);
}

static void WINAPI wrap_ExitThread(DWORD dwExitCode)
{
    ExitThread(dwExitCode);
}

/* ---- Window & Dialog callbacks ---- */
static CRITICAL_SECTION g_wnd_cs;
static int g_wnd_cs_init = 0;

static void ensure_wnd_cs(void)
{
    if (!g_wnd_cs_init) {
        InitializeCriticalSection(&g_wnd_cs);
        g_wnd_cs_init = 1;
    }
}

#define MAX_WND_CLASSES 64
#define MAX_HWNDS       128

static struct {
    ATOM atom;
    wchar_t name[128];
    uint64_t guest_proc;
} g_classes[MAX_WND_CLASSES];
static int g_classes_n = 0;

static struct {
    HWND hwnd;
    uint64_t guest_proc;
} g_hwnds[MAX_HWNDS];
static int g_hwnds_n = 0;

static __declspec(thread) uint64_t t_pending_wndproc = 0;
static __declspec(thread) uint64_t t_pending_dlgproc = 0;

static void set_hwnd_proc(HWND hwnd, uint64_t proc)
{
    ensure_wnd_cs();
    EnterCriticalSection(&g_wnd_cs);
    for (int i = 0; i < g_hwnds_n; i++) {
        if (g_hwnds[i].hwnd == hwnd) {
            g_hwnds[i].guest_proc = proc;
            LeaveCriticalSection(&g_wnd_cs);
            return;
        }
    }
    if (g_hwnds_n < MAX_HWNDS) {
        g_hwnds[g_hwnds_n].hwnd = hwnd;
        g_hwnds[g_hwnds_n].guest_proc = proc;
        g_hwnds_n++;
    }
    LeaveCriticalSection(&g_wnd_cs);
}

static uint64_t get_hwnd_proc(HWND hwnd)
{
    ensure_wnd_cs();
    EnterCriticalSection(&g_wnd_cs);
    for (int i = 0; i < g_hwnds_n; i++) {
        if (g_hwnds[i].hwnd == hwnd) {
            uint64_t p = g_hwnds[i].guest_proc;
            LeaveCriticalSection(&g_wnd_cs);
            return p;
        }
    }
    LeaveCriticalSection(&g_wnd_cs);
    return 0;
}

static LRESULT CALLBACK guest_wndproc_trampoline(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    uint64_t proc = get_hwnd_proc(hwnd);
    if (!proc && t_pending_wndproc) {
        proc = t_pending_wndproc;
        set_hwnd_proc(hwnd, proc);
    }
    if (!proc)
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    return (LRESULT)host_call_guest(proc, (uint64_t)(uintptr_t)hwnd, (uint64_t)msg,
                                    (uint64_t)wParam, (uint64_t)lParam);
}

static ATOM WINAPI wrap_RegisterClassExW(const WNDCLASSEXW *lpwcx)
{
    if (!lpwcx) return 0;
    WNDCLASSEXW copy = *lpwcx;
    uint64_t guest_proc = (uint64_t)(uintptr_t)lpwcx->lpfnWndProc;
    copy.lpfnWndProc = guest_wndproc_trampoline;
    copy.hInstance = GetModuleHandleW(NULL);
    ATOM a = RegisterClassExW(&copy);
    if (a) {
        ensure_wnd_cs();
        EnterCriticalSection(&g_wnd_cs);
        if (g_classes_n < MAX_WND_CLASSES) {
            g_classes[g_classes_n].atom = a;
            if ((uintptr_t)lpwcx->lpszClassName >> 16)
                wcsncpy(g_classes[g_classes_n].name, lpwcx->lpszClassName, 127);
            else
                g_classes[g_classes_n].name[0] = L'\0';
            g_classes[g_classes_n].guest_proc = guest_proc;
            g_classes_n++;
        }
        LeaveCriticalSection(&g_wnd_cs);
    }
    if (g_trace_imports)
        fprintf(stderr, "[RegisterClassExW] guest_wndproc=%#llx atom=%#x\n",
                (unsigned long long)guest_proc, a);
    return a;
}

static HWND WINAPI wrap_CreateWindowExW(
    DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName, DWORD dwStyle,
    int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu,
    HINSTANCE hInstance, LPVOID lpParam)
{
    uint64_t proc = 0;
    ensure_wnd_cs();
    EnterCriticalSection(&g_wnd_cs);
    for (int i = 0; i < g_classes_n; i++) {
        if (((uintptr_t)lpClassName >> 16) == 0) {
            if (g_classes[i].atom == (ATOM)(uintptr_t)lpClassName) {
                proc = g_classes[i].guest_proc;
                break;
            }
        } else if (g_classes[i].name[0] && _wcsicmp(g_classes[i].name, lpClassName) == 0) {
            proc = g_classes[i].guest_proc;
            break;
        }
    }
    LeaveCriticalSection(&g_wnd_cs);

    uint64_t prev = t_pending_wndproc;
    t_pending_wndproc = proc;
    HINSTANCE inst = (hInstance == (HINSTANCE)(uintptr_t)g_guest.live_base || !hInstance)
                         ? GetModuleHandleW(NULL) : hInstance;
    HWND hw = CreateWindowExW(dwExStyle, lpClassName, lpWindowName, dwStyle,
                              X, Y, nWidth, nHeight, hWndParent, hMenu, inst, lpParam);
    t_pending_wndproc = prev;
    if (hw && proc) set_hwnd_proc(hw, proc);
    return hw;
}

static LONG_PTR WINAPI wrap_SetWindowLongPtrW(HWND hWnd, int nIndex, LONG_PTR dwNewLong)
{
    if (nIndex == GWLP_WNDPROC) {
        uint64_t old = get_hwnd_proc(hWnd);
        uint64_t nw = (uint64_t)dwNewLong;
        if (nw >= g_guest.live_base && nw < g_guest.live_base + g_guest.size_of_image) {
            set_hwnd_proc(hWnd, nw);
            return (LONG_PTR)old;
        }
    }
    return SetWindowLongPtrW(hWnd, nIndex, dwNewLong);
}

static LONG_PTR WINAPI wrap_GetWindowLongPtrW(HWND hWnd, int nIndex)
{
    if (nIndex == GWLP_WNDPROC) {
        uint64_t p = get_hwnd_proc(hWnd);
        if (p) return (LONG_PTR)p;
    }
    return GetWindowLongPtrW(hWnd, nIndex);
}

static INT_PTR CALLBACK guest_dlgproc_trampoline(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    uint64_t proc = get_hwnd_proc(hwnd);
    if (!proc && t_pending_dlgproc) {
        proc = t_pending_dlgproc;
        set_hwnd_proc(hwnd, proc);
    }
    if (!proc) return FALSE;
    return (INT_PTR)host_call_guest(proc, (uint64_t)(uintptr_t)hwnd, (uint64_t)msg,
                                    (uint64_t)wParam, (uint64_t)lParam);
}

static INT_PTR WINAPI wrap_DialogBoxParamW(
    HINSTANCE hInstance, LPCWSTR lpTemplateName, HWND hWndParent,
    DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    uint64_t prev = t_pending_dlgproc;
    t_pending_dlgproc = (uint64_t)(uintptr_t)lpDialogFunc;
    INT_PTR r = DialogBoxParamW(rsrc_or_real(hInstance), lpTemplateName, hWndParent,
                                guest_dlgproc_trampoline, dwInitParam);
    t_pending_dlgproc = prev;
    return r;
}

/* ---- EnumSystemLocalesW / EnumSystemLocalesEx / FlsAlloc ---- */
static __declspec(thread) uint64_t t_enum_locales_proc = 0;

static BOOL CALLBACK guest_enum_locales_cb(LPWSTR lpLocaleString)
{
    if (!t_enum_locales_proc) return FALSE;
    return (BOOL)host_call_guest(t_enum_locales_proc, (uint64_t)(uintptr_t)lpLocaleString, 0, 0, 0);
}

static BOOL WINAPI wrap_EnumSystemLocalesW(LOCALE_ENUMPROCW lpLocaleEnumProc, DWORD dwFlags)
{
    uint64_t prev = t_enum_locales_proc;
    t_enum_locales_proc = (uint64_t)(uintptr_t)lpLocaleEnumProc;
    BOOL r = EnumSystemLocalesW(guest_enum_locales_cb, dwFlags);
    t_enum_locales_proc = prev;
    return r;
}

static __declspec(thread) uint64_t t_enum_locales_ex_proc = 0;

static BOOL CALLBACK guest_enum_locales_ex_cb(LPWSTR lpLocaleString, DWORD dwFlags, LPARAM lParam)
{
    if (!t_enum_locales_ex_proc) return FALSE;
    return (BOOL)host_call_guest(t_enum_locales_ex_proc,
                                 (uint64_t)(uintptr_t)lpLocaleString,
                                 (uint64_t)dwFlags,
                                 (uint64_t)lParam, 0);
}

static BOOL WINAPI wrap_EnumSystemLocalesEx(LOCALE_ENUMPROCEX lpLocaleEnumProcEx, DWORD dwFlags, LPARAM lParam, LPVOID lpReserved)
{
    uint64_t prev = t_enum_locales_ex_proc;
    t_enum_locales_ex_proc = (uint64_t)(uintptr_t)lpLocaleEnumProcEx;
    BOOL r = EnumSystemLocalesEx(guest_enum_locales_ex_cb, dwFlags, lParam, lpReserved);
    t_enum_locales_ex_proc = prev;
    return r;
}

#define MAX_FLS_CBS 16
static struct {
    DWORD idx;
    uint64_t guest_cb;
} g_fls_cbs[MAX_FLS_CBS];
static int g_fls_cbs_n = 0;

static VOID WINAPI guest_fls_cb(PVOID lpFlsData)
{
    /* Best-effort: if guest registered a single FLS destructor (CRT PTD), invoke matching */
    for (int i = 0; i < g_fls_cbs_n; i++) {
        if (g_fls_cbs[i].guest_cb) {
            host_call_guest(g_fls_cbs[i].guest_cb, (uint64_t)(uintptr_t)lpFlsData, 0, 0, 0);
            return;
        }
    }
}

static DWORD WINAPI wrap_FlsAlloc(PFLS_CALLBACK_FUNCTION lpCallback)
{
    if (!lpCallback)
        return FlsAlloc(NULL);
    uint64_t cb_va = (uint64_t)(uintptr_t)lpCallback;
    if (cb_va >= g_guest.live_base && cb_va < g_guest.live_base + g_guest.size_of_image) {
        DWORD idx = FlsAlloc(guest_fls_cb);
        if (idx != FLS_OUT_OF_INDEXES && g_fls_cbs_n < MAX_FLS_CBS) {
            g_fls_cbs[g_fls_cbs_n].idx = idx;
            g_fls_cbs[g_fls_cbs_n].guest_cb = cb_va;
            g_fls_cbs_n++;
        }
        return idx;
    }
    return FlsAlloc(lpCallback);
}

/* ---- Exception / Rtl helpers ---- */
static uint64_t g_guest_unhandled_filter = 0;

static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI wrap_SetUnhandledExceptionFilter(
    LPTOP_LEVEL_EXCEPTION_FILTER lpTopLevelExceptionFilter)
{
    uint64_t prev = g_guest_unhandled_filter;
    g_guest_unhandled_filter = (uint64_t)(uintptr_t)lpTopLevelExceptionFilter;
    return (LPTOP_LEVEL_EXCEPTION_FILTER)(uintptr_t)prev;
}

static LONG WINAPI wrap_UnhandledExceptionFilter(struct _EXCEPTION_POINTERS *ExceptionInfo)
{
    (void)ExceptionInfo;
    return EXCEPTION_CONTINUE_SEARCH;
}

static PVOID WINAPI wrap_RtlPcToFileHeader(PVOID PcValue, PVOID *BaseOfImage)
{
    uint64_t pc = (uint64_t)(uintptr_t)PcValue;
    if (pc >= g_guest.live_base && pc < g_guest.live_base + g_guest.size_of_image) {
        if (BaseOfImage) *BaseOfImage = (PVOID)(uintptr_t)g_guest.live_base;
        return (PVOID)(uintptr_t)g_guest.live_base;
    }
    return RtlPcToFileHeader(PcValue, BaseOfImage);
}

static PRUNTIME_FUNCTION WINAPI wrap_RtlLookupFunctionEntry(
    DWORD64 ControlPc, PDWORD64 ImageBase, PUNWIND_HISTORY_TABLE HistoryTable)
{
    if (ControlPc >= g_guest.live_base && ControlPc < g_guest.live_base + g_guest.size_of_image && g_guest.pdata_rva) {
        uint32_t rva = (uint32_t)(ControlPc - g_guest.live_base);
        PRUNTIME_FUNCTION rf = (PRUNTIME_FUNCTION)(uintptr_t)(g_guest.live_base + g_guest.pdata_rva);
        uint32_t n = g_guest.pdata_size / sizeof(RUNTIME_FUNCTION);
        uint32_t lo = 0, hi = n;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (rva < rf[mid].BeginAddress) hi = mid;
            else if (rva >= rf[mid].EndAddress) lo = mid + 1;
            else {
                if (ImageBase) *ImageBase = g_guest.live_base;
                return &rf[mid];
            }
        }
        if (ImageBase) *ImageBase = g_guest.live_base;
        return NULL;
    }
    return RtlLookupFunctionEntry(ControlPc, ImageBase, HistoryTable);
}

/* ---- Steamworks CCallbackBase vtable wrapper ---- */
typedef struct {
    void *host_vtbl[3];
    void *obj;
    uint64_t guest_vtbl;
} steam_cb_entry_t;

#define MAX_STEAM_CBS 64
static steam_cb_entry_t g_steam_cbs[MAX_STEAM_CBS];
static int g_steam_cbs_n = 0;

static steam_cb_entry_t *find_steam_cb(void *obj)
{
    for (int i = 0; i < g_steam_cbs_n; i++) {
        if (g_steam_cbs[i].obj == obj)
            return &g_steam_cbs[i];
    }
    return NULL;
}

static void __fastcall steam_cb_run1(void *self, void *pvParam)
{
    steam_cb_entry_t *e = find_steam_cb(self);
    if (!e) return;
    uint64_t fn = *(uint64_t *)(uintptr_t)(e->guest_vtbl + 0);
    host_call_guest(fn, (uint64_t)(uintptr_t)self, (uint64_t)(uintptr_t)pvParam, 0, 0);
}

static void __fastcall steam_cb_run2(void *self, void *pvParam, int bIOFailure, uint64_t hSteamAPICall)
{
    steam_cb_entry_t *e = find_steam_cb(self);
    if (!e) return;
    uint64_t fn = *(uint64_t *)(uintptr_t)(e->guest_vtbl + 8);
    host_call_guest(fn, (uint64_t)(uintptr_t)self, (uint64_t)(uintptr_t)pvParam,
                    (uint64_t)(bIOFailure ? 1 : 0), hSteamAPICall);
}

static int __fastcall steam_cb_size(void *self)
{
    steam_cb_entry_t *e = find_steam_cb(self);
    if (!e) return 0;
    uint64_t fn = *(uint64_t *)(uintptr_t)(e->guest_vtbl + 16);
    return (int)host_call_guest(fn, (uint64_t)(uintptr_t)self, 0, 0, 0);
}

typedef void(__cdecl *steam_reg_cb_t)(void *pCallback, int iCallback);
static steam_reg_cb_t g_real_SteamAPI_RegisterCallback = NULL;

typedef void *(__cdecl *steam_ctx_init_t)(void *pContextInitData);
static steam_ctx_init_t g_real_SteamInternal_ContextInit = NULL;

#define MAX_STEAM_CTX 16
static struct {
    void *ctx_ptr;
    uint64_t guest_fn;
} g_steam_ctx[MAX_STEAM_CTX];
static int g_steam_ctx_n = 0;

static void __fastcall steam_ctx_init_cb(void *ctx)
{
    for (int i = 0; i < g_steam_ctx_n; i++) {
        if (g_steam_ctx[i].ctx_ptr == ctx) {
            host_call_guest(g_steam_ctx[i].guest_fn, (uint64_t)(uintptr_t)ctx, 0, 0, 0);
            return;
        }
    }
}

static void *__cdecl wrap_SteamInternal_ContextInit(void *pContextInitData)
{
    if (pContextInitData) {
        uint64_t *fields = (uint64_t *)pContextInitData;
        uint64_t fn = fields[0];
        if (fn >= g_guest.live_base && fn < g_guest.live_base + g_guest.size_of_image) {
            void *ctx_ptr = (void *)(fields + 2);
            int found = 0;
            for (int i = 0; i < g_steam_ctx_n; i++) {
                if (g_steam_ctx[i].ctx_ptr == ctx_ptr) { found = 1; break; }
            }
            if (!found && g_steam_ctx_n < MAX_STEAM_CTX) {
                g_steam_ctx[g_steam_ctx_n].ctx_ptr = ctx_ptr;
                g_steam_ctx[g_steam_ctx_n].guest_fn = fn;
                g_steam_ctx_n++;
            }
            fields[0] = (uint64_t)(uintptr_t)steam_ctx_init_cb;
        }
    }
    return g_real_SteamInternal_ContextInit ? g_real_SteamInternal_ContextInit(pContextInitData) : NULL;
}

static void __cdecl wrap_SteamAPI_RegisterCallback(void *pCallback, int iCallback)
{
    if (pCallback && g_steam_cbs_n < MAX_STEAM_CBS) {
        uint64_t guest_vtbl = *(uint64_t *)pCallback;
        steam_cb_entry_t *e = find_steam_cb(pCallback);
        if (!e) {
            e = &g_steam_cbs[g_steam_cbs_n++];
            e->obj = pCallback;
            e->guest_vtbl = guest_vtbl;
            e->host_vtbl[0] = (void *)steam_cb_run1;
            e->host_vtbl[1] = (void *)steam_cb_run2;
            e->host_vtbl[2] = (void *)steam_cb_size;
        }
        *(uint64_t *)pCallback = (uint64_t)(uintptr_t)e->host_vtbl;
        if (g_trace_imports)
            fprintf(stderr, "[SteamAPI_RegisterCallback] obj=%p id=%d guest_vtbl=%#llx\n",
                    pCallback, iCallback, (unsigned long long)guest_vtbl);
    }
    if (g_real_SteamAPI_RegisterCallback)
        g_real_SteamAPI_RegisterCallback(pCallback, iCallback);
}

void *resolve_import_wrapper(const char *dll, const char *name, void *real_fn)
{
    if (_stricmp(dll, "KERNEL32.dll") == 0) {
        if (strcmp(name, "GetModuleHandleW") == 0)            return (void *)wrap_GetModuleHandleW;
        if (strcmp(name, "GetModuleHandleExW") == 0)          return (void *)wrap_GetModuleHandleExW;
        if (strcmp(name, "GetModuleFileNameA") == 0)          return (void *)wrap_GetModuleFileNameA;
        if (strcmp(name, "GetModuleFileNameW") == 0)          return (void *)wrap_GetModuleFileNameW;
        if (strcmp(name, "LoadLibraryW") == 0)                return (void *)wrap_LoadLibraryW;
        if (strcmp(name, "LoadLibraryExW") == 0)              return (void *)wrap_LoadLibraryExW;
        if (strcmp(name, "GetProcAddress") == 0)              return (void *)wrap_GetProcAddress;
        if (strcmp(name, "CreateThread") == 0)                return (void *)wrap_CreateThread;
        if (strcmp(name, "ExitThread") == 0)                  return (void *)wrap_ExitThread;
        if (strcmp(name, "EnumSystemLocalesW") == 0)          return (void *)wrap_EnumSystemLocalesW;
        if (strcmp(name, "SetUnhandledExceptionFilter") == 0) return (void *)wrap_SetUnhandledExceptionFilter;
        if (strcmp(name, "UnhandledExceptionFilter") == 0)    return (void *)wrap_UnhandledExceptionFilter;
        if (strcmp(name, "RtlPcToFileHeader") == 0)           return (void *)wrap_RtlPcToFileHeader;
        if (strcmp(name, "RtlLookupFunctionEntry") == 0)      return (void *)wrap_RtlLookupFunctionEntry;
    } else if (_stricmp(dll, "USER32.dll") == 0) {
        if (strcmp(name, "RegisterClassExW") == 0)            return (void *)wrap_RegisterClassExW;
        if (strcmp(name, "CreateWindowExW") == 0)             return (void *)wrap_CreateWindowExW;
        if (strcmp(name, "DialogBoxParamW") == 0)             return (void *)wrap_DialogBoxParamW;
        if (strcmp(name, "SetWindowLongPtrW") == 0)           return (void *)wrap_SetWindowLongPtrW;
        if (strcmp(name, "GetWindowLongPtrW") == 0)           return (void *)wrap_GetWindowLongPtrW;
        if (strcmp(name, "LoadIconW") == 0)                   return (void *)wrap_LoadIconW;
        if (strcmp(name, "LoadCursorW") == 0)                 return (void *)wrap_LoadCursorW;
    } else if (_stricmp(dll, "steam_api64.dll") == 0) {
        if (strcmp(name, "SteamAPI_RegisterCallback") == 0) {
            g_real_SteamAPI_RegisterCallback = (steam_reg_cb_t)real_fn;
            return (void *)wrap_SteamAPI_RegisterCallback;
        }
        if (strcmp(name, "SteamInternal_ContextInit") == 0) {
            g_real_SteamInternal_ContextInit = (steam_ctx_init_t)real_fn;
            return (void *)wrap_SteamInternal_ContextInit;
        }
    }
    return real_fn;
}
