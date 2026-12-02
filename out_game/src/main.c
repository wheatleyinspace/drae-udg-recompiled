#include "host64.h"
#include <timeapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_trace_imports = 0;
int g_trace_dispatch = 0;
int g_allow_local_dinput8 = 0;
extern int g_eh_trace;

static LONG CALLBACK host_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    /* Ignore C++ / debugger / thread-naming informational exceptions */
    if (code == 0xE06D7363u || code == 0x406D1388u ||
        code == EXCEPTION_BREAKPOINT || code == DBG_PRINTEXCEPTION_C ||
        code == DBG_PRINTEXCEPTION_WIDE_C) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    fprintf(stderr, "\n[CRASH] Exception %#08lx at host RIP=%p",
            code, ep->ExceptionRecord->ExceptionAddress);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        fprintf(stderr, " (%s %#llx)",
                ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    }
    fprintf(stderr, "\n");
    CPU *c = host_get_thread_cpu(NULL, NULL);
    dispatch_dump_state(c, "Unhandled host/guest fault");
    return EXCEPTION_CONTINUE_SEARCH;
}

static const wchar_t *default_exe_path(void)
{
    static const wchar_t *candidates[] = {
        L"game.exe",
        L"D:\\Games\\Steam2\\steamapps\\common\\Danganronpa Another Episode Ultra Despair Girls\\game.exe",
    };
    for (int i = 0; i < 2; i++) {
        if (GetFileAttributesW(candidates[i]) != INVALID_FILE_ATTRIBUTES)
            return candidates[i];
    }
    return candidates[1];
}

int wmain(int argc, wchar_t **argv)
{
    const wchar_t *exe_path = NULL;
    int no_chdir = 0;

    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"--trace-imports") == 0) g_trace_imports = 1;
        else if (wcscmp(argv[i], L"--trace-dispatch") == 0) g_trace_dispatch = 1;
        else if (wcscmp(argv[i], L"--eh-trace") == 0) g_eh_trace = 1;
        else if (wcscmp(argv[i], L"--no-chdir") == 0) no_chdir = 1;
        else if (wcscmp(argv[i], L"--allow-local-dinput8") == 0) g_allow_local_dinput8 = 1;
        else if (wcscmp(argv[i], L"--exe") == 0 && i + 1 < argc) exe_path = argv[++i];
    }

    if (!exe_path) {
        const wchar_t *env = _wgetenv(L"PCRECOMP_GAME_EXE");
        exe_path = (env && *env) ? env : default_exe_path();
    }

    AddVectoredExceptionHandler(1, host_veh);

    if (pe_load64(exe_path) != 0) {
        fprintf(stderr, "[main] pe_load64 failed\n");
        return 1;
    }

    dispatch_init();
    timeBeginPeriod(1);

    if (!no_chdir && g_guest.exe_dir_w[0]) {
        SetCurrentDirectoryW(g_guest.exe_dir_w);
    }

    if (!GetEnvironmentVariableW(L"SteamAppId", NULL, 0)) {
        SetEnvironmentVariableW(L"SteamAppId", L"555950");
    }

    void *stk = VirtualAlloc(NULL, GUEST_STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!stk) {
        fprintf(stderr, "[main] VirtualAlloc guest stack failed\n");
        return 1;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    uint64_t stack_lo = (uint64_t)(uintptr_t)stk;
    uint64_t stack_hi = stack_lo + GUEST_STACK_SIZE;
    cpu.rsp = (stack_hi - GUEST_STACK_HEADROOM) & ~(uint64_t)0xFull;
    cpu.mxcsr = 0x1F80;
    host_set_main_cpu(&cpu, stack_lo, stack_hi);

    CPU *c = host_get_thread_cpu(NULL, NULL);
    push64(c, 0); /* sentinel return address for entry point */
    fprintf(stderr, "[main] entering guest at %#llx (rsp=%#llx)\n",
            (unsigned long long)g_guest.entry_point, (unsigned long long)c->rsp);
    dispatch(c, g_guest.entry_point);
    timeEndPeriod(1);

    fprintf(stderr, "[main] guest returned with rax=%#llx\n", (unsigned long long)c->rax);
    return (int)c->rax;
}
