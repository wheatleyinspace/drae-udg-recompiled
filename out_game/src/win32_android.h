/*
 * win32_android.h - Minimal Win32 type/macro shims for Android.
 *
 * host64.h includes <windows.h>. On Android that header does not exist.
 * This file provides just enough typedefs and macros so that the existing
 * win64_wrappers_posix.c and dispatch64_posix.c compile cleanly.
 *
 * Keep this file minimal — only add what the compiler complains about.
 * Any Win32 API call (CreateThread, VirtualAlloc, etc.) that remains in
 * the original source is handled by POSIX equivalents in the _posix.c files.
 */
#ifndef WIN32_ANDROID_H
#define WIN32_ANDROID_H

#include <stdint.h>
#include <stddef.h>
#include <wchar.h>

/* ---- Basic Windows integer typedefs ---- */
typedef unsigned int    UINT;
typedef int             INT;
typedef int32_t         LONG;
typedef uint32_t        ULONG;
typedef uint32_t        DWORD;
typedef int             BOOL;
typedef unsigned char   BYTE;
typedef uint16_t        WORD;
typedef long long       LONGLONG;
typedef unsigned long long ULONGLONG;
typedef uint64_t        DWORD64;
typedef uint64_t        ULONG64;
typedef int64_t         LONG64;
typedef intptr_t        INT_PTR;
typedef uintptr_t       UINT_PTR;
typedef intptr_t        LONG_PTR;
typedef uintptr_t       ULONG_PTR;
typedef size_t          SIZE_T;

typedef uint16_t        WCHAR;
/* Android NDK already has wchar_t as 4-byte; we reuse it for LPWSTR */
typedef wchar_t        *LPWSTR;
typedef const wchar_t  *LPCWSTR;
typedef char           *LPSTR;
typedef const char     *LPCSTR;
typedef void           *LPVOID;
typedef const void     *LPCVOID;
typedef void           *HANDLE;
typedef void           *HMODULE;
typedef void           *HINSTANCE;
typedef void           *HWND;
typedef void           *HMENU;
typedef void           *HICON;
typedef void           *HCURSOR;
typedef void           *FARPROC;
typedef void           *PVOID;
typedef ULONG_PTR       WPARAM;
typedef LONG_PTR        LPARAM;
typedef LONG_PTR        LRESULT;

#undef TRUE
#undef FALSE
#define TRUE  1
#define FALSE 0

#define WINAPI   /* __stdcall — not needed on ARM64 */
#define CALLBACK /* __stdcall */
#define __cdecl
#define __fastcall
#define __stdcall
#define APIENTRY

/* MAX_PATH: use a generous value on Android (actual paths can be longer) */
#ifndef MAX_PATH
#define MAX_PATH 512
#endif

/* Common error codes used in wrappers */
#define ERROR_SUCCESS              0
#define ERROR_INSUFFICIENT_BUFFER  122

/* ---- CRITICAL_SECTION shim (pthreads) ---- */
#include <pthread.h>
typedef struct { pthread_mutex_t mtx; } CRITICAL_SECTION;
static inline void InitializeCriticalSection(CRITICAL_SECTION *cs) {
    pthread_mutex_init(&cs->mtx, NULL);
}
static inline void EnterCriticalSection(CRITICAL_SECTION *cs) {
    pthread_mutex_lock(&cs->mtx);
}
static inline void LeaveCriticalSection(CRITICAL_SECTION *cs) {
    pthread_mutex_unlock(&cs->mtx);
}
static inline void DeleteCriticalSection(CRITICAL_SECTION *cs) {
    pthread_mutex_destroy(&cs->mtx);
}

/* GetCurrentThreadId */
#include <unistd.h>
static inline DWORD GetCurrentThreadId(void) {
    return (DWORD)(uintptr_t)pthread_self();
}

/* ---- Thread creation shim ---- */
typedef DWORD (*LPTHREAD_START_ROUTINE)(LPVOID);
typedef void  *LPSECURITY_ATTRIBUTES;  /* unused; pass NULL */

static inline HANDLE CreateThread(
    LPSECURITY_ATTRIBUTES lpThreadAttributes,
    SIZE_T dwStackSize,
    LPTHREAD_START_ROUTINE lpStartAddress,
    LPVOID lpParameter,
    DWORD dwCreationFlags,
    DWORD *lpThreadId)
{
    (void)lpThreadAttributes; (void)dwStackSize; (void)dwCreationFlags;
    pthread_t tid;
    /* pthread_create wants void*(*)(void*); DWORD(*)(LPVOID) is compatible
     * on LP64 when DWORD is 32-bit — cast through void* to avoid warning */
    typedef void *(*pt_fn)(void *);
    if (pthread_create(&tid, NULL, (pt_fn)(void *)lpStartAddress, lpParameter) != 0)
        return NULL;
    if (lpThreadId) *lpThreadId = (DWORD)(uintptr_t)tid;
    pthread_detach(tid);    /* fire-and-forget; matches Win32 CloseHandle(thread) */
    return (HANDLE)(uintptr_t)tid;
}

static inline void ExitThread(DWORD dwExitCode) {
    (void)dwExitCode;
    pthread_exit(NULL);
}

/* ---- Stub out Windows-specific functions used in dispatch64.c ---- */
/* GetCurrentThreadId already defined above */

/* ---- wchar helpers (Android NDK has wcscmp etc.) ---- */
/* nothing extra needed */

#endif /* WIN32_ANDROID_H */
