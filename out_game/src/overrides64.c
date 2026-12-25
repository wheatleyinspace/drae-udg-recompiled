#ifdef USE_HOST64_POSIX
#include "host64_posix.h"
#else
#include "host64.h"
#endif
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef USE_HOST64_POSIX
#include "android_mp4.h"
#include <android/log.h>
#define OV_MP4_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "udg-mp4", __VA_ARGS__)
#endif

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

#ifdef USE_HOST64_POSIX
static uint64_t g_ov_image_base = 0x140000000ull;
#define OV_GVA(rva) (g_ov_image_base + (uint64_t)(rva))

extern void L_000140115BC0(CPU *c);
extern int  hle_is_mouse_cam_enabled(void);
extern void hle_consume_mouse_delta(float *out_dx, float *out_dy);
static void ov_fast_mouse_cam(CPU *c)
{
    if (!hle_is_mouse_cam_enabled()) {
        L_000140115BC0(c);
        return;
    }
    uint32_t frame_cur  = rd32(OV_GVA(0x833CBC));
    uint32_t frame_prev = rd32(OV_GVA(0x8342B8));
    if (frame_cur != frame_prev) {
        wr32(OV_GVA(0x8342B8), frame_cur);
        float dx = 0.0f, dy = 0.0f;
        hle_consume_mouse_delta(&dx, &dy);
        if (dx != 0.0f || dy != 0.0f) {
            float d0 = rdss(OV_GVA(0x20D74C));
            float m0 = rdss(OV_GVA(0x20E330));
            float d1 = rdss(OV_GVA(0x20D73C));
            if (fabsf(d0) < 1e-4f) d0 = 1.0f;
            if (fabsf(m0) < 1e-4f) m0 = 1.0f;
            if (fabsf(d1) < 1e-4f) d1 = 100.0f;
            float nx = dx / d0;
            float ny = -dy / d0;
            float angle = atan2f(ny, nx);
            float mag = hypotf(nx, ny) * m0 * (50.0f / d1);
            wrss(OV_GVA(0x803524), angle);
            wrss(OV_GVA(0x803528), mag);
        } else {
            wrss(OV_GVA(0x803528), 0.0f);
        }
    }
    c->rsp += 8;
}

extern void L_00014010DA20(CPU *c); /* CpkRead(path, buf, size) */
extern void L_00014010DDA0(CPU *c); /* FileExists(path) */
extern void L_00014010DF10(CPU *c); /* MovieStart(path) */
extern void L_00014010E010(CPU *c); /* MovieStop() */
extern void L_00014010E040(CPU *c); /* MovieWaitStop() */
extern void L_00014010E0F0(CPU *c); /* MovieUpdate() */
extern void L_00014010E2A0(CPU *c); /* MovieDestroy() */
extern void L_00014010DEB0(CPU *c); /* MoviePause(char) */
extern void L_000140128DF0(CPU *c); /* MapTex(void** ptr, uint32_t* size, uint32_t* pitch) */
extern void L_000140128E90(CPU *c); /* UnmapTex() */
extern void L_000140113390(CPU *c); /* KeepAwake(char) */
extern void L_00014011FA00(CPU *c); /* FrameTimer(void*) */

static int g_mp4_custom = 0;

static inline void call_guest_helper(CPU *c, recomp_fn_t fn)
{
    c->rsp -= 0x30ull;
    wr64(c->rsp, 0);
    fn(c);
    c->rsp += 0x28ull;
}

static void build_cpk_mp4_path(const char *in_path, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!in_path || !*in_path) return;

    char norm[256];
    snprintf(norm, sizeof(norm), "%s", in_path);
    for (size_t i = 0; norm[i]; i++) {
        if (norm[i] == '\\') norm[i] = '/';
    }

    const char *slash = strrchr(norm, '/');
    const char *fname = slash ? (slash + 1) : norm;

    char video[128];
    snprintf(video, sizeof(video), "%s", fname);
    char *dot = strrchr(video, '.');
    if (dot) *dot = '\0';
    if (!video[0]) return;

    char chap[64] = "000";
    if (slash && slash > norm) {
        const char *p = slash - 1;
        while (p > norm && *(p - 1) != '/') p--;
        size_t len = (size_t)(slash - p);
        if (len > 0 && len < sizeof(chap)) {
            memcpy(chap, p, len);
            chap[len] = '\0';
        }
    } else {
        const char *us = strrchr(video, '_');
        if (us && us[1] >= '0' && us[1] <= '9') {
            chap[0] = us[1]; chap[1] = '0'; chap[2] = '0'; chap[3] = '\0';
        }
    }

    snprintf(out, out_sz, "data/%s/%s.mp4", chap, video);
}

static int64_t cpk_get_mp4_size(CPU *c, const char *cpk_path)
{
    if (!cpk_path || !*cpk_path) return 0;
    if (rd64(OV_GVA(0x804278ull)) == 0) return 0; /* CpkBinder not initialized */

    uint64_t saved_rcx = c->rcx, saved_rdx = c->rdx, saved_r8 = c->r8, saved_r9 = c->r9, saved_rax = c->rax;
    c->rcx = (uint64_t)(uintptr_t)cpk_path;
    call_guest_helper(c, L_00014010DDA0);
    int64_t sz = (int64_t)c->rax;
    c->rcx = saved_rcx; c->rdx = saved_rdx; c->r8 = saved_r8; c->r9 = saved_r9; c->rax = saved_rax;
    return sz;
}

extern void hle_resolve_path(const char *rel, char *out, size_t n);

static void load_movie_srt(CPU *c, const char *mp4_path)
{
    if (!mp4_path || !*mp4_path) return;
    char base_no_ext[256];
    snprintf(base_no_ext, sizeof(base_no_ext), "%s", mp4_path);
    char *dot = strrchr(base_no_ext, '.');
    if (!dot) return;
    *dot = '\0';

    const char *slash = strrchr(base_no_ext, '/');
    const char *fname = slash ? (slash + 1) : base_no_ext;
    char chap[64] = "";
    if (slash && slash > base_no_ext) {
        const char *p = slash - 1;
        while (p > base_no_ext && *(p - 1) != '/') p--;
        size_t len = (size_t)(slash - p);
        if (len > 0 && len < sizeof(chap)) {
            memcpy(chap, p, len);
            chap[len] = '\0';
        }
    }

    static const char *const kExts[] = { ".ru.srt", ".srt" };
    char cand[320];
    char resolved[512];
    for (int e = 0; e < 2; e++) {
        const char *ext = kExts[e];
        const char *disk_fmts[] = {
            "%s%s",
            "en/%s%s",
            "en/a5/%s%s",
            NULL
        };
        for (int i = 0; disk_fmts[i]; i++) {
            snprintf(cand, sizeof(cand), disk_fmts[i], base_no_ext, ext);
            resolved[0] = '\0';
            hle_resolve_path(cand, resolved, sizeof(resolved));
            if (resolved[0] && android_mp4_load_srt_file(resolved)) {
                OV_MP4_LOGI("Loaded SRT from disk: %s", resolved);
                return;
            }
        }
        if (chap[0]) {
            snprintf(cand, sizeof(cand), "subtitles/%s/%s%s", chap, fname, ext);
            resolved[0] = '\0';
            hle_resolve_path(cand, resolved, sizeof(resolved));
            if (resolved[0] && android_mp4_load_srt_file(resolved)) {
                OV_MP4_LOGI("Loaded SRT from disk: %s", resolved);
                return;
            }
        }
        const char *flat_fmts[] = { "subtitles/%s%s", "subs/%s%s", "%s%s", NULL };
        for (int i = 0; flat_fmts[i]; i++) {
            snprintf(cand, sizeof(cand), flat_fmts[i], fname, ext);
            resolved[0] = '\0';
            hle_resolve_path(cand, resolved, sizeof(resolved));
            if (resolved[0] && android_mp4_load_srt_file(resolved)) {
                OV_MP4_LOGI("Loaded SRT from disk: %s", resolved);
                return;
            }
        }
    }

    for (int e = 0; e < 2; e++) {
        char srt_path[256];
        snprintf(srt_path, sizeof(srt_path), "%s%s", base_no_ext, kExts[e]);
        int64_t srt_sz = cpk_get_mp4_size(c, srt_path);
        if (srt_sz > 0 && srt_sz <= 4 * 1024 * 1024) {
            void *sbuf = malloc((size_t)srt_sz);
            if (sbuf) {
                uint64_t saved_rcx = c->rcx, saved_rdx = c->rdx, saved_r8 = c->r8, saved_r9 = c->r9, saved_rax = c->rax;
                c->rcx = (uint64_t)(uintptr_t)srt_path;
                c->rdx = (uint64_t)(uintptr_t)sbuf;
                c->r8  = (uint64_t)srt_sz;
                call_guest_helper(c, L_00014010DA20);
                int64_t sread = (int64_t)c->rax;
                c->rcx = saved_rcx; c->rdx = saved_rdx; c->r8 = saved_r8; c->r9 = saved_r9; c->rax = saved_rax;
                if (sread > 0 && android_mp4_load_srt_mem(sbuf, (size_t)sread)) {
                    OV_MP4_LOGI("Loaded SRT from CPK: %s (%lld bytes)", srt_path, (long long)sread);
                    free(sbuf);
                    return;
                }
                free(sbuf);
            }
        }
    }
}

static void end_custom_mp4(void)
{
    android_mp4_close();
    g_mp4_custom = 0;
    wr32(OV_GVA(0x806018ull), 0); /* State = 0 */
    OV_MP4_LOGI("custom playback finished");
}

static void clear_movie_texture(CPU *c)
{
    void *ptr = NULL;
    uint32_t size = 0, pitch = 0;
    uint64_t saved_rcx = c->rcx, saved_rdx = c->rdx, saved_r8 = c->r8, saved_r9 = c->r9, saved_rax = c->rax;
    c->rcx = (uint64_t)(uintptr_t)&ptr;
    c->rdx = (uint64_t)(uintptr_t)&size;
    c->r8  = (uint64_t)(uintptr_t)&pitch;
    call_guest_helper(c, L_000140128DF0);
    if (ptr) {
        if (size) memset(ptr, 0, size);
        call_guest_helper(c, L_000140128E90);
    }
    c->rcx = saved_rcx; c->rdx = saved_rdx; c->r8 = saved_r8; c->r9 = saved_r9; c->rax = saved_rax;
}

static void ov_fast_movie_file_exists(CPU *c)
{
    const char *in_path = (const char *)(uintptr_t)c->rcx;
    if (in_path && (strstr(in_path, ".usm") || strstr(in_path, "movie"))) {
        char mp4_path[256];
        build_cpk_mp4_path(in_path, mp4_path, sizeof(mp4_path));
        int64_t sz = cpk_get_mp4_size(c, mp4_path);
        if (sz > 0) {
            c->rax = (uint64_t)sz;
            c->rsp += 8;
            return;
        }
    }
    L_00014010DDA0(c);
}

static void ov_fast_movie_start(CPU *c)
{
    const char *in_path = (const char *)(uintptr_t)c->rcx;
    if (!in_path) {
        L_00014010DF10(c);
        return;
    }

    char mp4_path[256];
    build_cpk_mp4_path(in_path, mp4_path, sizeof(mp4_path));
    int64_t sz = cpk_get_mp4_size(c, mp4_path);
    if (sz <= 0) {
        OV_MP4_LOGI("Start(%s): %s not found in CPK, fallback to CRI", in_path, mp4_path);
        L_00014010DF10(c);
        return;
    }

    if (g_mp4_custom) end_custom_mp4();
    call_guest_helper(c, L_00014010E040); /* WaitStop */
    call_guest_helper(c, L_00014010E2A0); /* Destroy */
    clear_movie_texture(c);

    /* In Danganronpa UDG: data/enj/... = Japanese voiceover (Track 1), data/en/... = English voiceover (Track 0) */
    char low_in[256];
    snprintf(low_in, sizeof(low_in), "%s", in_path);
    for (size_t i = 0; low_in[i]; i++) {
        if (low_in[i] == '\\') low_in[i] = '/';
        else if (low_in[i] >= 'A' && low_in[i] <= 'Z') low_in[i] = (char)(low_in[i] - 'A' + 'a');
    }
    int is_enj = (strstr(low_in, "/enj/") != NULL || strncmp(low_in, "enj/", 4) == 0);
    int audio_track = is_enj ? 1 : 0;

    /* Fast zero-copy path: stream directly from uncompressed CPK via (fd, offset, size) */
    int ok = android_mp4_open_cpk(mp4_path, audio_track, 100, 0);
    int64_t read_bytes = 0;

    if (!ok) {
        void *buf = malloc((size_t)sz);
        if (!buf) {
            c->rcx = (uint64_t)(uintptr_t)in_path;
            L_00014010DF10(c);
            return;
        }

        c->rcx = (uint64_t)(uintptr_t)mp4_path;
        c->rdx = (uint64_t)(uintptr_t)buf;
        c->r8  = (uint64_t)sz;
        call_guest_helper(c, L_00014010DA20); /* CpkRead */
        read_bytes = (int64_t)c->rax;

        if (read_bytes > 0) {
            ok = android_mp4_open_mem(buf, (size_t)read_bytes, audio_track, 100, 0);
        }
        free(buf);
    }

    if (!ok) {
        OV_MP4_LOGI("Start(%s): open_mem failed (%lld), fallback to CRI", in_path, (long long)read_bytes);
        c->rcx = (uint64_t)(uintptr_t)in_path;
        L_00014010DF10(c);
        return;
    }

    OV_MP4_LOGI("Start(%s) -> CPK %s (%s, track=%d)", in_path, mp4_path,
                read_bytes > 0 ? "mem" : "direct", audio_track);
    if (audio_track == 1) {
        load_movie_srt(c, mp4_path);
    }
    g_mp4_custom = 1;
    wr32(OV_GVA(0x806018ull), 1); /* State = 1 */
    uint16_t flag = rd16(OV_GVA(0x802B76ull));
    wr16(OV_GVA(0x805FE2ull), flag);
    c->rax = flag;
    c->rsp += 8;
}

static void ov_fast_movie_update(CPU *c)
{
    if (!g_mp4_custom) {
        L_00014010E0F0(c);
        return;
    }

    uint32_t st = rd32(OV_GVA(0x806018ull));
    uint32_t in = rd32(OV_GVA(0x80352Cull));
    if ((in & 0x2000000u) && (st >> 16) == 0x100u) {
        end_custom_mp4();
        clear_movie_texture(c);
        c->rax = 0;
        c->rsp += 8;
        return;
    }

    if (android_mp4_is_finished()) {
        end_custom_mp4();
        clear_movie_texture(c);
        c->rax = 0;
        c->rsp += 8;
        return;
    }

    if (android_mp4_has_frame()) {
        void *dst = NULL;
        uint32_t size = 0, pitch = 0;
        c->rcx = (uint64_t)(uintptr_t)&dst;
        c->rdx = (uint64_t)(uintptr_t)&size;
        c->r8  = (uint64_t)(uintptr_t)&pitch;
        call_guest_helper(c, L_000140128DF0); /* MapTex */
        if (dst && pitch && size) {
            uint32_t uv = rd32(OV_GVA(0x805FFCull));
            int vw = (int)((uv & 0xFFFFu) / 16u);
            int vh = (int)(((uv >> 16) & 0xFFFFu) / 16u);
            if (vw <= 0 || vh <= 0) { vw = 1280; vh = 720; }
            android_mp4_pop_frame((uint8_t *)dst, pitch, vw, vh, 1, 0);
        }
        if (dst) {
            call_guest_helper(c, L_000140128E90); /* UnmapTex */
        }
    }

    c->rcx = 0;
    call_guest_helper(c, L_000140113390); /* KeepAwake(0) */
    c->rcx = OV_GVA(0x805FD8ull);
    call_guest_helper(c, L_00014011FA00); /* FrameTimer(TimerObj) */
    c->rax = 0;
    c->rsp += 8;
}

static void ov_fast_movie_stop(CPU *c)
{
    OV_MP4_LOGI("MovieStop(custom=%d)", g_mp4_custom);
    if (g_mp4_custom) {
        end_custom_mp4();
        clear_movie_texture(c);
        c->rax = 0;
        c->rsp += 8;
        return;
    }
    L_00014010E010(c);
}

static void ov_fast_movie_wait(CPU *c)
{
    OV_MP4_LOGI("MovieWaitStop(custom=%d)", g_mp4_custom);
    if (g_mp4_custom) {
        end_custom_mp4();
        clear_movie_texture(c);
    }
    L_00014010E040(c);
}

static void ov_fast_movie_destroy(CPU *c)
{
    OV_MP4_LOGI("MovieDestroy(custom=%d)", g_mp4_custom);
    if (g_mp4_custom) {
        end_custom_mp4();
        clear_movie_texture(c);
    }
    L_00014010E2A0(c);
}

static void ov_fast_movie_pause(CPU *c)
{
    uint8_t arg = (uint8_t)c->rcx;
    c->rcx = arg;
    call_guest_helper(c, L_00014010DEB0);
    if (g_mp4_custom) {
        int paused = ((rd32(OV_GVA(0x806018ull)) >> 8) & 0xFFu) == 1u;
        OV_MP4_LOGI("MoviePause(arg=%u -> paused=%d)", (unsigned)arg, paused);
        android_mp4_set_paused(paused);
    }
    c->rsp += 8;
}
#endif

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
#ifdef USE_HOST64_POSIX
        { 0x140115BC0ull, ov_fast_mouse_cam },
        { 0x14010DDA0ull, ov_fast_movie_file_exists },
        { 0x14010DF10ull, ov_fast_movie_start },
        { 0x14010E0F0ull, ov_fast_movie_update },
        { 0x14010E010ull, ov_fast_movie_stop },
        { 0x14010E040ull, ov_fast_movie_wait },
        { 0x14010E2A0ull, ov_fast_movie_destroy },
        { 0x14010DEB0ull, ov_fast_movie_pause },
#endif
    };
#ifdef USE_HOST64_POSIX
    g_ov_image_base = image_base;
#endif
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
