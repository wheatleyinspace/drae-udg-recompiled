#ifndef HOST64_H
#define HOST64_H

#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include "cpu64.h"
#include "recomp_dispatch.h"

#define GUEST_STACK_SIZE (4u * 1024u * 1024u)
#define GUEST_STACK_HEADROOM 0x400u

/* Image layout populated by pe_load64() */
typedef struct {
    uint64_t image_base;       /* PE preferred ImageBase (0x140000000) */
    uint64_t live_base;        /* Actual VirtualAlloc base */
    uint64_t size_of_image;
    uint64_t entry_point;      /* Relocated entry point VA */
    uint64_t pdata_rva;
    uint32_t pdata_size;
    HMODULE  rsrc_hmodule;     /* LoadLibraryExW(..., LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE) */
    char     exe_path_a[MAX_PATH];
    wchar_t  exe_path_w[MAX_PATH];
    wchar_t  exe_dir_w[MAX_PATH];
} guest_image_t;

extern guest_image_t g_guest;

/* Tracing & config flags */
extern int g_trace_imports;
extern int g_trace_dispatch;
extern int g_allow_local_dinput8;

/* MASM Win64 native call bridge */
extern void bridge_call64(CPU *c, uint64_t fn);

/* PE loader & import table */
int  pe_load64(const wchar_t *exe_path);
const char *lookup_import_name(uint64_t addr);
void register_import_name(uint64_t addr, const char *dll, const char *name);

/* Import wrapper resolver */
void *resolve_import_wrapper(const char *dll, const char *name, void *real_fn);

/* Thread CPU & guest stack management */
CPU *host_get_thread_cpu(uint64_t *out_stack_lo, uint64_t *out_stack_hi);
void host_set_main_cpu(CPU *c, uint64_t stack_lo, uint64_t stack_hi);

/* Host -> guest callback invocation (reentrant on current thread's CPU) */
uint64_t host_call_guest(uint64_t guest_va, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

/* Fast O(1) dispatch table init */
typedef void (*recomp_fn_t)(CPU *c);
void dispatch_init(void);

/* Overrides for CRT / problematic lifted functions */
typedef int (*override_fn_t)(CPU *c);
override_fn_t lookup_override64(uint64_t static_va);
void overrides64_register_fast(recomp_fn_t *fast_tbl, uint64_t image_base, uint32_t tbl_size);

/* Diagnostics & crash dump */
void dispatch_dump_state(CPU *c, const char *reason);
void recomp_todo_hit(const void *cpu, uint64_t va, const char *text);

#endif /* HOST64_H */
