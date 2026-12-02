#ifdef USE_HOST64_POSIX
#include "host64_posix.h"
#else
#include "host64.h"
#endif
#include <math.h>
#include <string.h>
#include <stdio.h>

static int ov_chkstk(CPU *c)
{
    /* L_0001401ED100: guest stack is pre-committed (MEM_COMMIT | MEM_RESERVE).
     * Verify we remain within the thread's guest stack bounds. */
    uint64_t lo = 0, hi = 0;
    host_get_thread_cpu(&lo, &hi);
    if (lo && c->rsp - c->rax < lo) {
        fprintf(stderr, "[chkstk] guest stack overflow: rsp=%#llx rax=%#llx lo=%#llx\n",
                (unsigned long long)c->rsp, (unsigned long long)c->rax, (unsigned long long)lo);
        dispatch_dump_state(c, "guest stack overflow");
        abort();
    }
    c->rsp += 8;
    return 1;
}

static int ov_cxx_throw(CPU *c)
{
    /* L_0001401F2F54: _CxxThrowException(void *obj, _ThrowInfo *ti) */
    uint64_t ret_pc = pop64(c);
    if (!es3_eh_throw(c, ret_pc, c->rcx, c->rdx)) {
        /* Uncaught in guest frames: restore return address and let lifted CRT raise */
        push64(c, ret_pc);
        return 0;
    }
    return 1;
}

static int ov_memset(CPU *c)
{
    /* L_0001401EBAC0: void *memset(void *dst, int val, size_t n) */
    void *dst = (void *)(uintptr_t)c->rcx;
    int val = (int)(uint8_t)c->rdx;
    size_t n = (size_t)c->r8;
    memset(dst, val, n);
    c->rax = c->rcx;
    c->rsp += 8;
    return 1;
}

static int ov_memcpy(CPU *c)
{
    /* L_0001401ED510: void *memcpy/memmove(void *dst, const void *src, size_t n) */
    void *dst = (void *)(uintptr_t)c->rcx;
    const void *src = (const void *)(uintptr_t)c->rdx;
    size_t n = (size_t)c->r8;
    memmove(dst, src, n);
    c->rax = c->rcx;
    c->rsp += 8;
    return 1;
}

static int ov_memcmp(CPU *c)
{
    /* L_0001401EE600: int memcmp(const void *a, const void *b, size_t n) */
    const void *a = (const void *)(uintptr_t)c->rcx;
    const void *b = (const void *)(uintptr_t)c->rdx;
    size_t n = (size_t)c->r8;
    int r = memcmp(a, b, n);
    c->rax = (uint64_t)(int64_t)(r < 0 ? -1 : (r > 0 ? 1 : 0));
    c->rsp += 8;
    return 1;
}

static int ov_cosf(CPU *c)
{
    /* L_0001401EBC60: float cosf(float x) */
    c->xmm[0].f32[0] = cosf(c->xmm[0].f32[0]);
    c->rsp += 8;
    return 1;
}

static int ov_sinf(CPU *c)
{
    /* L_0001401EBF60: float sinf(float x) */
    c->xmm[0].f32[0] = sinf(c->xmm[0].f32[0]);
    c->rsp += 8;
    return 1;
}

void sse_cvttpd2dq(void *dst_xmm, const void *src_xmm)
{
    const XMM *s = (const XMM *)src_xmm;
    XMM *d = (XMM *)dst_xmm;
    int32_t a = sse_cvtt_i32(s->f64[0]);
    int32_t b = sse_cvtt_i32(s->f64[1]);
    d->i32[0] = a;
    d->i32[1] = b;
    d->u64[1] = 0;
}

void sse_cvtpd2dq(void *dst_xmm, const void *src_xmm)
{
    const XMM *s = (const XMM *)src_xmm;
    XMM *d = (XMM *)dst_xmm;
    int32_t a = sse_cvtt_i32(nearbyint(s->f64[0]));
    int32_t b = sse_cvtt_i32(nearbyint(s->f64[1]));
    d->i32[0] = a;
    d->i32[1] = b;
    d->u64[1] = 0;
}

void sse_pcmpistri(void *cpu, const void *a_xmm, const void *b_xmm, uint8_t imm)
{
    CPU *c = (CPU *)cpu;
    const XMM *a = (const XMM *)a_xmm;
    const XMM *b = (const XMM *)b_xmm;
    int word = (imm & 1) != 0;
    int sgn  = (imm & 2) != 0;
    int agg  = (imm >> 2) & 3;
    int pol  = (imm >> 4) & 3;
    int msb  = (imm >> 6) & 1;
    int n    = word ? 8 : 16;

    int32_t va[16], vb[16];
    int len_a = n, len_b = n;
    for (int i = 0; i < n; i++) {
        va[i] = word ? (sgn ? (int32_t)a->i16[i] : (int32_t)a->u16[i])
                     : (sgn ? (int32_t)a->i8[i]  : (int32_t)a->u8[i]);
        vb[i] = word ? (sgn ? (int32_t)b->i16[i] : (int32_t)b->u16[i])
                     : (sgn ? (int32_t)b->i8[i]  : (int32_t)b->u8[i]);
        if (len_a == n && va[i] == 0) len_a = i;
        if (len_b == n && vb[i] == 0) len_b = i;
    }

    uint32_t res1 = 0;
    for (int i = 0; i < n; i++) {
        int bit = 0;
        if (agg == 0) { /* Equal Any */
            if (i < len_b) {
                for (int j = 0; j < len_a; j++) {
                    if (va[j] == vb[i]) { bit = 1; break; }
                }
            }
        } else if (agg == 1) { /* Ranges */
            if (i < len_b) {
                for (int j = 0; j + 1 < len_a; j += 2) {
                    if (vb[i] >= va[j] && vb[i] <= va[j + 1]) { bit = 1; break; }
                }
            }
        } else if (agg == 2) { /* Equal Each */
            if (i < len_a && i < len_b) bit = (va[i] == vb[i]);
            else if (i >= len_a && i >= len_b) bit = 1;
        } else { /* Equal Ordered */
            bit = 1;
            for (int j = 0; j < len_a; j++) {
                if (i + j >= len_b) { bit = 0; break; }
                if (va[j] != vb[i + j]) { bit = 0; break; }
            }
        }
        if (bit) res1 |= (1u << i);
    }

    uint32_t res2 = res1;
    uint32_t mask_all = (1u << n) - 1u;
    if (pol == 1) res2 = res1 ^ mask_all;
    else if (pol == 3) res2 = res1 ^ ((1u << len_b) - 1u);
    res2 &= mask_all;

    uint32_t idx = (uint32_t)n;
    if (res2) {
        if (msb) {
            for (int i = n - 1; i >= 0; i--) { if ((res2 >> i) & 1) { idx = (uint32_t)i; break; } }
        } else {
            for (int i = 0; i < n; i++) { if ((res2 >> i) & 1) { idx = (uint32_t)i; break; } }
        }
    }
    SET32(c->rcx, idx);
    c->cf = (res2 != 0) ? 1 : 0;
    c->zf = (len_b < n) ? 1 : 0;
    c->sf = (len_a < n) ? 1 : 0;
    c->of = res2 & 1;
    c->af = 0;
    c->pf = 0;
}

extern void E_00014014F700(CPU *c);
extern void E_0001401F0900(CPU *c);
extern void E_0001401EEB50(CPU *c);
extern void E_0001401F0F20(CPU *c);
extern void E_0001401F17A0(CPU *c);
extern void E_0001401EDB30(CPU *c);
extern void E_0001401EF6AC(CPU *c);
extern void E_0001401FEF08(CPU *c);

static int ov_E_00014014F700(CPU *c) { E_00014014F700(c); return 1; }
static int ov_E_0001401F0900(CPU *c) { E_0001401F0900(c); return 1; }
static int ov_E_0001401EEB50(CPU *c) { E_0001401EEB50(c); return 1; }
static int ov_E_0001401F0F20(CPU *c) { E_0001401F0F20(c); return 1; }
static int ov_E_0001401F17A0(CPU *c) { E_0001401F17A0(c); return 1; }
static int ov_E_0001401EDB30(CPU *c) { E_0001401EDB30(c); return 1; }
static int ov_E_0001401EF6AC(CPU *c) { E_0001401EF6AC(c); return 1; }
static int ov_E_0001401FEF08(CPU *c) { E_0001401FEF08(c); return 1; }

extern void L_0001401F2F54(CPU *c);

static void ov_fast_chkstk(CPU *c)  { ov_chkstk(c); }
static void ov_fast_memset(CPU *c)  { ov_memset(c); }
static void ov_fast_memcpy(CPU *c)  { ov_memcpy(c); }
static void ov_fast_memcmp(CPU *c)  { ov_memcmp(c); }
static void ov_fast_cosf(CPU *c)    { ov_cosf(c); }
static void ov_fast_sinf(CPU *c)    { ov_sinf(c); }
static void ov_fast_cxx_throw(CPU *c)
{
    if (!ov_cxx_throw(c))
        L_0001401F2F54(c);
}

extern void L_0001401CBF5C(CPU *c);
static void ov_fast_cri_err(CPU *c)
{
    const char *msg = (c->rdx >= 0x10000ull) ? (const char *)(uintptr_t)c->rdx : "<null>";
    fprintf(stderr, "[CriErr] level=%u msg='%s' r8=%#llx r9=%#llx rsp=%#llx\n",
            (unsigned)(uint32_t)c->rcx, msg,
            (unsigned long long)c->r8, (unsigned long long)c->r9,
            (unsigned long long)c->rsp);
    if ((uint32_t)c->rcx == 0) {
        for (int i = 0; i < 16; i++) {
            uint64_t v = rd64(c->rsp + (uint64_t)i * 8ull);
            if (v >= 0x140001000ull && v < 0x140210000ull) {
                fprintf(stderr, "  [CriErr stack +%#x] %#llx\n", i * 8, (unsigned long long)v);
            }
        }
    }
    L_0001401CBF5C(c);
}

static void ov_fast_is_xinput_device(CPU *c)
{
    c->rax = 1;
    c->rsp += 8;
}

volatile float g_rstick_cam_mult = 2.5f;
extern void L_000140115AF0(CPU *c);
static void ov_fast_norm_stick(CPU *c)
{
    uint64_t ret_va = rd64(c->rsp);
    uint64_t out_mag_va = rd64(c->rsp + 0x28ull);
    L_000140115AF0(c);
    if (out_mag_va >= 0x10000ull &&
        (ret_va == 0x140116BADull || ret_va == 0x140116BFDull || ret_va == 0x140116C29ull)) {
        float mag = rdss(out_mag_va);
        if (mag > 0.0f) {
            wrss(out_mag_va, mag * g_rstick_cam_mult);
        }
    }
}

void overrides64_register_fast(recomp_fn_t *fast_tbl, uint64_t image_base, uint32_t tbl_size)
{
    static const struct {
        uint64_t va;
        recomp_fn_t fn;
    } entries[] = {
        { 0x1401ED100ull, ov_fast_chkstk },
        { 0x1401F2F54ull, ov_fast_cxx_throw },
        { 0x1401EBAC0ull, ov_fast_memset },
        { 0x1401ED510ull, ov_fast_memcpy },
        { 0x1401EE600ull, ov_fast_memcmp },
        { 0x1401EBC60ull, ov_fast_cosf },
        { 0x1401EBF60ull, ov_fast_sinf },
        { 0x14014F700ull, E_00014014F700 },
        { 0x1401F0900ull, E_0001401F0900 },
        { 0x1401EEB50ull, E_0001401EEB50 },
        { 0x1401F0F20ull, E_0001401F0F20 },
        { 0x1401F17A0ull, E_0001401F17A0 },
        { 0x1401EDB30ull, E_0001401EDB30 },
        { 0x1401EF6ACull, E_0001401EF6AC },
        { 0x1401FEF08ull, E_0001401FEF08 },
        { 0x1401CBF5Cull, ov_fast_cri_err },
        { 0x1401156F0ull, ov_fast_is_xinput_device },
        { 0x140115AF0ull, ov_fast_norm_stick },
    };
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        uint64_t off = entries[i].va - image_base;
        if (off < tbl_size)
            fast_tbl[off] = entries[i].fn;
    }
}

override_fn_t lookup_override64(uint64_t static_va)
{
    switch (static_va) {
    case 0x1401ED100ull: return ov_chkstk;
    case 0x1401F2F54ull: return ov_cxx_throw;
    case 0x1401EBAC0ull: return ov_memset;
    case 0x1401ED510ull: return ov_memcpy;
    case 0x1401EE600ull: return ov_memcmp;
    case 0x1401EBC60ull: return ov_cosf;
    case 0x1401EBF60ull: return ov_sinf;
    case 0x14014F700ull: return ov_E_00014014F700;
    case 0x1401F0900ull: return ov_E_0001401F0900;
    case 0x1401EEB50ull: return ov_E_0001401EEB50;
    case 0x1401F0F20ull: return ov_E_0001401F0F20;
    case 0x1401F17A0ull: return ov_E_0001401F17A0;
    case 0x1401EDB30ull: return ov_E_0001401EDB30;
    case 0x1401EF6ACull: return ov_E_0001401EF6AC;
    case 0x1401FEF08ull: return ov_E_0001401FEF08;
    default: return NULL;
    }
}
