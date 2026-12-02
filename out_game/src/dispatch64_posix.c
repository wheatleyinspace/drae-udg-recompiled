/*
 * dispatch64_posix.c - Android/POSIX port of dispatch64.c
 *
 * Changes vs. the original:
 *   - __declspec(thread)  →  __thread
 *   - GetCurrentThreadId()  →  declared in win32_android.h via pthread_self()
 *   - bridge_call64() removed: on Android all imports go through the HLE layer
 *     (pe_loader64_posix.c resolves every IAT entry to a host function pointer).
 *     If an un-shimmed native address is ever dispatched we abort with a message.
 */

#include "host64_posix.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CS_MAX_DEPTH        2048
#define TRAIL_SIZE          64
#define FAST_DISPATCH_SIZE  0x210000u

typedef struct {
    uint64_t target;
    uint64_t caller_rip;
} trail_entry_t;

typedef struct {
    uint64_t      cs[CS_MAX_DEPTH];
    int           cs_depth;
    trail_entry_t trail[TRAIL_SIZE];
    uint32_t      trail_idx;
} dispatch_tls_t;

/* __thread replaces __declspec(thread) */
static __thread dispatch_tls_t t_disp;

static recomp_fn_t g_fast_fn[FAST_DISPATCH_SIZE];
static int g_fast_init = 0;

int  es3_cs_depth_get(void)      { return t_disp.cs_depth; }
void es3_cs_depth_set(int d)
{
    if (d >= 0 && d <= CS_MAX_DEPTH)
        t_disp.cs_depth = d;
}

extern const recomp_entry_t recomp_extra_table[];
extern const uint32_t       recomp_extra_count;

void dispatch_init(void)
{
    uint64_t base = g_guest.image_base;
    memset(g_fast_fn, 0, sizeof(g_fast_fn));
    for (uint32_t i = 0; i < recomp_dispatch_count; i++) {
        uint64_t off = recomp_dispatch_table[i].va - base;
        if (off < FAST_DISPATCH_SIZE)
            g_fast_fn[off] = recomp_dispatch_table[i].fn;
    }
    for (uint32_t i = 0; i < recomp_extra_count; i++) {
        uint64_t off = recomp_extra_table[i].va - base;
        if (off < FAST_DISPATCH_SIZE)
            g_fast_fn[off] = recomp_extra_table[i].fn;
    }
    overrides64_register_fast(g_fast_fn, base, FAST_DISPATCH_SIZE);
    g_fast_init = 1;
}

static const recomp_entry_t *bsearch_table(const recomp_entry_t *tbl,
                                            uint32_t count, uint64_t static_va)
{
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint64_t v = tbl[mid].va;
        if      (static_va < v) hi = mid;
        else if (static_va > v) lo = mid + 1;
        else return &tbl[mid];
    }
    return NULL;
}

static const recomp_entry_t *bsearch_dispatch(uint64_t static_va)
{
    const recomp_entry_t *e = bsearch_table(recomp_dispatch_table,
                                             recomp_dispatch_count, static_va);
    if (!e)
        e = bsearch_table(recomp_extra_table, recomp_extra_count, static_va);
    return e;
}

void dispatch_dump_state(CPU *c, const char *reason)
{
    fprintf(stderr, "\n=== %s ===\n", reason);
    if (c) {
        fprintf(stderr, "RIP=%#llx RSP=%#llx RBP=%#llx\n",
                (unsigned long long)c->rip,
                (unsigned long long)c->rsp,
                (unsigned long long)c->rbp);
        fprintf(stderr, "RAX=%#llx RCX=%#llx RDX=%#llx RBX=%#llx\n",
                (unsigned long long)c->rax, (unsigned long long)c->rcx,
                (unsigned long long)c->rdx, (unsigned long long)c->rbx);
        fprintf(stderr, "RSI=%#llx RDI=%#llx R8=%#llx R9=%#llx\n",
                (unsigned long long)c->rsi, (unsigned long long)c->rdi,
                (unsigned long long)c->r8,  (unsigned long long)c->r9);
        fprintf(stderr, "R10=%#llx R11=%#llx R12=%#llx R13=%#llx R14=%#llx R15=%#llx\n",
                (unsigned long long)c->r10, (unsigned long long)c->r11,
                (unsigned long long)c->r12, (unsigned long long)c->r13,
                (unsigned long long)c->r14, (unsigned long long)c->r15);
    }
    dispatch_tls_t *td = &t_disp;
    fprintf(stderr, "Guest call stack (depth=%d):\n", td->cs_depth);
    int start = td->cs_depth > 24 ? td->cs_depth - 24 : 0;
    for (int i = td->cs_depth - 1; i >= start; i--)
        fprintf(stderr, "  #%02d %#llx\n", i, (unsigned long long)td->cs[i]);
    fprintf(stderr, "Recent dispatches:\n");
    for (int i = 0; i < 16; i++) {
        uint32_t idx = (td->trail_idx - 1 - (uint32_t)i) & (TRAIL_SIZE - 1);
        trail_entry_t *e = &td->trail[idx];
        if (!e->target) continue;
        const char *imp = lookup_import_name(e->target);
        fprintf(stderr, "  [-%02d] from %#llx -> %#llx%s%s\n",
                i,
                (unsigned long long)e->caller_rip,
                (unsigned long long)e->target,
                imp ? " " : "", imp ? imp : "");
    }
    fflush(stderr);
}

void recomp_todo_hit(const void *cpu_ptr, uint64_t va, const char *text)
{
    CPU *c = (CPU *)cpu_ptr;
    char buf[256];
    snprintf(buf, sizeof(buf), "RECOMP_TODO hit at %#llx: %s",
             (unsigned long long)va, text ? text : "?");
    dispatch_dump_state(c, buf);
    abort();
}

static int is_in_static_image(uint64_t addr)
{
    return addr >= g_guest.image_base &&
           addr <  g_guest.image_base + g_guest.size_of_image;
}

void dispatch(CPU *c, uint64_t target)
{
    if (!target) {
        dispatch_dump_state(c, "dispatch(NULL)");
        abort();
    }

    dispatch_tls_t *td = &t_disp;
    uint32_t tidx = td->trail_idx++ & (TRAIL_SIZE - 1);
    td->trail[tidx].target     = target;
    td->trail[tidx].caller_rip = c->rip;

    uint64_t live_off = target - g_guest.live_base;
    if (g_fast_init && live_off < FAST_DISPATCH_SIZE) {
        recomp_fn_t fn = g_fast_fn[live_off];
        if (fn) {
            uint64_t static_va = g_guest.image_base + live_off;
            if (g_trace_dispatch)
                fprintf(stderr, "[disp] tid=%lu %#llx -> %#llx\n",
                        (unsigned long)GetCurrentThreadId(),
                        (unsigned long long)c->rip,
                        (unsigned long long)static_va);
            if (td->cs_depth < CS_MAX_DEPTH)
                td->cs[td->cs_depth++] = static_va;
            else
                td->cs_depth++;
            fn(c);
            if (td->cs_depth > 0) td->cs_depth--;
            return;
        }
    }

    uint64_t static_va = 0;
    int is_guest = 0;
    if (live_off < g_guest.size_of_image) {
        static_va = g_guest.image_base + live_off;
        is_guest  = 1;
    } else if (g_image_delta != 0 && is_in_static_image(target)) {
        static_va = target;
        is_guest  = 1;
    }

    if (!is_guest) {
        if (target >= HLE_BASE &&
            target <  HLE_BASE + (uint64_t)(HLE_COUNT + HLE_DYN_MAX) * HLE_STRIDE) {
            hle64_call(c, target);
            c->rsp += 8; /* pop return address pushed by lifted call */
            return;
        }
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "non-guest non-HLE target %#llx",
                 (unsigned long long)target);
        dispatch_dump_state(c, buf);
        abort();
    }

    if (g_trace_dispatch)
        fprintf(stderr, "[disp] tid=%lu %#llx -> %#llx\n",
                (unsigned long)GetCurrentThreadId(),
                (unsigned long long)c->rip,
                (unsigned long long)static_va);

    override_fn_t ov = lookup_override64(static_va);
    if (ov && ov(c))
        return;

    const recomp_entry_t *e = bsearch_dispatch(static_va);
    if (!e) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "uncatalogued guest target %#llx (static %#llx)",
                 (unsigned long long)target, (unsigned long long)static_va);
        dispatch_dump_state(c, buf);
        abort();
    }

    if (td->cs_depth < CS_MAX_DEPTH)
        td->cs[td->cs_depth++] = static_va;
    else
        td->cs_depth++;

    e->fn(c);

    if (td->cs_depth > 0) td->cs_depth--;
}

void dispatch_jmp(CPU *c, uint64_t target)
{
    dispatch(c, target);
}
