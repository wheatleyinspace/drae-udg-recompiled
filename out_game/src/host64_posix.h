/*
 * host64_posix.h - Android/POSIX replacement for host64.h
 */
#ifndef HOST64_POSIX_H
#define HOST64_POSIX_H

#include "win32_android.h"

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Android: load fake-TEB and custom-cpuid flags BEFORE cpu64.h */
#include "host_config_android.h"

#include "cpu64.h"           /* portable register model */
#include "recomp_dispatch.h" /* generated dispatch table + HLE_SENTINEL */

/* Custom do_cpuid for ARM64 (cpu64.h skipped its own via RECOMP_CUSTOM_CPUID) */
static inline void do_cpuid(CPU *c)
{
    uint32_t leaf = (uint32_t)c->rax;
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    switch (leaf) {
        case 0:
            eax = 0x0000000D;
            ebx = 0x756E6547; /* "Genu" */
            edx = 0x49656E69; /* "ineI" */
            ecx = 0x6C65746E; /* "ntel" */
            break;
        case 1:
            eax = 0x000906E9;
            ebx = 0x00100800;
            /* SSE3 | PCLMUL | SSSE3 | SSE4.1 | SSE4.2 | POPCNT */
            ecx = (1u<<0)|(1u<<1)|(1u<<9)|(1u<<19)|(1u<<20)|(1u<<23);
            /* FPU | MMX | SSE | SSE2 */
            edx = (1u<<0)|(1u<<23)|(1u<<25)|(1u<<26);
            break;
        default:
            break;
    }
    SET32(c->rax, eax);
    SET32(c->rbx, ebx);
    SET32(c->rcx, ecx);
    SET32(c->rdx, edx);
}

/* Lifted SSE helpers implemented in overrides64.c */
void sse_pcmpistri(void *cpu, const void *a_xmm, const void *b_xmm, uint8_t imm);
void sse_cvttpd2dq(void *dst_xmm, const void *src_xmm);
void sse_cvtpd2dq(void *dst_xmm, const void *src_xmm);

#define GUEST_STACK_SIZE     (4u * 1024u * 1024u)
#define GUEST_STACK_HEADROOM 0x400u

/* Image layout (populated by pe_load64) */
typedef struct {
    uint64_t image_base;        /* PE preferred ImageBase (0x140000000) */
    uint64_t live_base;         /* Actual mmap base */
    uint64_t size_of_image;
    uint64_t entry_point;       /* Relocated entry point VA */
    uint64_t pdata_rva;
    uint32_t pdata_size;
    void    *rsrc_handle;
    char     exe_path_a[512];
    wchar_t  exe_path_w[512];
    wchar_t  exe_dir_w[512];
} guest_image_t;

extern guest_image_t g_guest;

/* Tracing flags */
extern int g_trace_imports;
extern int g_trace_dispatch;
extern int g_allow_local_dinput8;

/* PE loader */
int  pe_load64(const char *exe_path_utf8);
const char *lookup_import_name(uint64_t addr);
void register_import_name(uint64_t addr, const char *dll, const char *name);

/* Win64 HLE dispatcher (hle64.c) */
#define HLE_DYN_MAX 128
void hle64_init(void);
void hle64_call(CPU *c, uint64_t sentinel_addr);

/* Thread CPU & guest stack */
CPU *host_get_thread_cpu(uint64_t *out_stack_lo, uint64_t *out_stack_hi);
void host_set_main_cpu(CPU *c, uint64_t stack_lo, uint64_t stack_hi);

/* Host -> guest callback */
uint64_t host_call_guest(uint64_t guest_va, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

/* Dispatch */
typedef void (*recomp_fn_t)(CPU *c);
void dispatch_init(void);

/* Overrides */
typedef int (*override_fn_t)(CPU *c);
override_fn_t lookup_override64(uint64_t static_va);
void overrides64_register_fast(recomp_fn_t *fast_tbl, uint64_t image_base, uint32_t tbl_size);

/* Diagnostics */
void dispatch_dump_state(CPU *c, const char *reason);
void recomp_todo_hit(const void *cpu, uint64_t va, const char *text);

#endif /* HOST64_POSIX_H */
