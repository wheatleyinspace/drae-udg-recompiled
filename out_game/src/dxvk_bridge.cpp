#include <d3d11.h>
#include <dxgi1_2.h>
#include <wsi/native_sdl2.h>
#include <SDL.h>
#include <android/log.h>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <unordered_map>
#include <mutex>
#include <vector>

#include "dxvk_bridge.h"

#define DXVK_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "pcrecomp-dxvk", __VA_ARGS__)
#define DXVK_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "pcrecomp-dxvk", __VA_ARGS__)

extern "C" SDL_Window *g_sdl_window;

/* Win64 ABI helpers */
#define ARG1(c) ((c)->rcx)
#define ARG2(c) ((c)->rdx)
#define ARG3(c) ((c)->r8)
#define ARG4(c) ((c)->r9)
static inline uint64_t stack_arg(CPU *c, int idx_1based) {
    /* idx 5 -> rsp + 0x28, idx 6 -> rsp + 0x30, ... */
    uint64_t addr = c->rsp + 0x28ull + (uint64_t)(idx_1based - 5) * 8ull;
    return *(const uint64_t *)(uintptr_t)addr;
}
#define ARG5(c)  stack_arg((c), 5)
#define ARG6(c)  stack_arg((c), 6)
#define ARG7(c)  stack_arg((c), 7)
#define ARG8(c)  stack_arg((c), 8)
#define ARG9(c)  stack_arg((c), 9)
#define ARG10(c) stack_arg((c), 10)
#define ARG11(c) stack_arg((c), 11)
#define ARG12(c) stack_arg((c), 12)
#define RET64(c, v) ((c)->rax = (uint64_t)(v))

template <typename T>
static inline void wr_ptr(uint64_t addr, T val) {
    if (addr) *(uint64_t *)(uintptr_t)addr = (uint64_t)(uintptr_t)val;
}
static inline void wr_u32(uint64_t addr, uint32_t val) {
    if (addr) *(uint32_t *)(uintptr_t)addr = val;
}

enum ComKind {
    COM_UNKNOWN = 0,
    COM_D3D11_DEVICE,
    COM_D3D11_CONTEXT,
    COM_D3D11_RESOURCE,
    COM_D3D11_BUFFER,
    COM_D3D11_TEXTURE2D,
    COM_D3D11_RTV,
    COM_D3D11_DSV,
    COM_D3D11_SRV,
    COM_D3D11_UAV,
    COM_D3D11_INPUT_LAYOUT,
    COM_D3D11_VS,
    COM_D3D11_PS,
    COM_D3D11_GS,
    COM_D3D11_BLEND_STATE,
    COM_D3D11_DS_STATE,
    COM_D3D11_RS_STATE,
    COM_D3D11_SAMPLER,
    COM_D3D11_QUERY,
    COM_DXGI_DEVICE,
    COM_DXGI_ADAPTER,
    COM_DXGI_FACTORY,
    COM_DXGI_OUTPUT,
    COM_DXGI_SWAPCHAIN,
};

struct GuestCOM {
    uint64_t *vptr;
    IUnknown *real;
    ComKind   kind;
    DXGI_FORMAT orig_bc_fmt = DXGI_FORMAT_UNKNOWN;
    UINT      orig_w = 0, orig_h = 0;
};

/* ---- BC1..BC5 -> RGBA8 CPU decompressor for mobile GPUs without BCn ---- */
static inline bool is_bc_format(DXGI_FORMAT fmt, DXGI_FORMAT *out_rgba = nullptr) {
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:      if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        case DXGI_FORMAT_BC1_UNORM_SRGB: if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; return true;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:      if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        case DXGI_FORMAT_BC2_UNORM_SRGB: if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; return true;
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:      if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        case DXGI_FORMAT_BC3_UNORM_SRGB: if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; return true;
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:      if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:      if (out_rgba) *out_rgba = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        default: return false;
    }
}

static inline void rgb565_to_888(uint16_t c, uint8_t &r, uint8_t &g, uint8_t &b) {
    uint8_t r5 = (c >> 11) & 31, g6 = (c >> 5) & 63, b5 = c & 31;
    r = (r5 << 3) | (r5 >> 2);
    g = (g6 << 2) | (g6 >> 4);
    b = (b5 << 3) | (b5 >> 2);
}

static void decode_bc_alpha(const uint8_t *blk, uint8_t out_a[16]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint8_t pal[8] = { a0, a1 };
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
    } else {
        for (int i = 1; i <= 4; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
        pal[6] = 0; pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)blk[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out_a[i] = pal[(bits >> (3 * i)) & 7];
}

static void decode_bc1_color(const uint8_t *blk, bool has_punchthrough, uint8_t out_rgba[16][4]) {
    uint16_t c0 = (uint16_t)blk[0] | ((uint16_t)blk[1] << 8);
    uint16_t c1 = (uint16_t)blk[2] | ((uint16_t)blk[3] << 8);
    uint8_t pal[4][4];
    rgb565_to_888(c0, pal[0][0], pal[0][1], pal[0][2]); pal[0][3] = 255;
    rgb565_to_888(c1, pal[1][0], pal[1][1], pal[1][2]); pal[1][3] = 255;
    if (c0 > c1 || !has_punchthrough) {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)((2 * pal[0][i] + pal[1][i]) / 3);
            pal[3][i] = (uint8_t)((pal[0][i] + 2 * pal[1][i]) / 3);
        }
        pal[2][3] = 255; pal[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)((pal[0][i] + pal[1][i]) / 2);
            pal[3][i] = 0;
        }
        pal[2][3] = 255; pal[3][3] = 0;
    }
    uint32_t idx = (uint32_t)blk[4] | ((uint32_t)blk[5] << 8) | ((uint32_t)blk[6] << 16) | ((uint32_t)blk[7] << 24);
    for (int i = 0; i < 16; i++) {
        int code = (idx >> (2 * i)) & 3;
        out_rgba[i][0] = pal[code][0];
        out_rgba[i][1] = pal[code][1];
        out_rgba[i][2] = pal[code][2];
        out_rgba[i][3] = pal[code][3];
    }
}

static void decompress_bc_to_rgba8(DXGI_FORMAT fmt, UINT w, UINT h, const uint8_t *src, UINT src_pitch, uint8_t *dst, UINT dst_pitch) {
    UINT bw = (w + 3) / 4, bh = (h + 3) / 4;
    UINT bpb = (fmt == DXGI_FORMAT_BC1_TYPELESS || fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB ||
                fmt == DXGI_FORMAT_BC4_TYPELESS || fmt == DXGI_FORMAT_BC4_UNORM) ? 8 : 16;
    if (src_pitch == 0) src_pitch = bw * bpb;
    for (UINT by = 0; by < bh; by++) {
        const uint8_t *row = src + (size_t)by * src_pitch;
        for (UINT bx = 0; bx < bw; bx++) {
            const uint8_t *blk = row + (size_t)bx * bpb;
            uint8_t px[16][4];
            if (fmt == DXGI_FORMAT_BC1_TYPELESS || fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB) {
                decode_bc1_color(blk, true, px);
            } else if (fmt == DXGI_FORMAT_BC2_TYPELESS || fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC2_UNORM_SRGB) {
                decode_bc1_color(blk + 8, false, px);
                for (int i = 0; i < 16; i++) {
                    uint8_t a4 = (blk[i / 2] >> (4 * (i & 1))) & 0xF;
                    px[i][3] = (a4 << 4) | a4;
                }
            } else if (fmt == DXGI_FORMAT_BC3_TYPELESS || fmt == DXGI_FORMAT_BC3_UNORM || fmt == DXGI_FORMAT_BC3_UNORM_SRGB) {
                uint8_t a[16]; decode_bc_alpha(blk, a);
                decode_bc1_color(blk + 8, false, px);
                for (int i = 0; i < 16; i++) px[i][3] = a[i];
            } else if (fmt == DXGI_FORMAT_BC4_TYPELESS || fmt == DXGI_FORMAT_BC4_UNORM) {
                uint8_t r[16]; decode_bc_alpha(blk, r);
                for (int i = 0; i < 16; i++) { px[i][0] = r[i]; px[i][1] = r[i]; px[i][2] = r[i]; px[i][3] = 255; }
            } else { /* BC5 */
                uint8_t r[16], g[16];
                decode_bc_alpha(blk, r);
                decode_bc_alpha(blk + 8, g);
                for (int i = 0; i < 16; i++) { px[i][0] = r[i]; px[i][1] = g[i]; px[i][2] = 0; px[i][3] = 255; }
            }
            for (UINT py = 0; py < 4; py++) {
                UINT y = by * 4 + py;
                if (y >= h) break;
                uint8_t *d = dst + (size_t)y * dst_pitch + (size_t)bx * 16;
                for (UINT px_i = 0; px_i < 4; px_i++) {
                    UINT x = bx * 4 + px_i;
                    if (x >= w) break;
                    int k = (int)(py * 4 + px_i);
                    d[px_i * 4 + 0] = px[k][0];
                    d[px_i * 4 + 1] = px[k][1];
                    d[px_i * 4 + 2] = px[k][2];
                    d[px_i * 4 + 3] = px[k][3];
                }
            }
        }
    }
}

struct BcMapState {
    uint8_t *staging = nullptr;
    UINT subres = 0;
    D3D11_MAP map_type = D3D11_MAP_WRITE_DISCARD;
    UINT map_flags = 0;
    UINT w = 0, h = 0, row_pitch = 0;
};
static std::mutex g_bc_mtx;
static std::unordered_map<uint64_t, BcMapState> g_bc_maps;

static uint64_t g_vtbl_unk[8];
static uint64_t g_vtbl_dev[48];
static uint64_t g_vtbl_ctx[120];
static uint64_t g_vtbl_res[16];
static uint64_t g_vtbl_buf[16];
static uint64_t g_vtbl_tex2d[16];
static uint64_t g_vtbl_dxgi_dev[16];
static uint64_t g_vtbl_dxgi_adp[16];
static uint64_t g_vtbl_dxgi_fac[16];
static uint64_t g_vtbl_dxgi_out[20];
static uint64_t g_vtbl_dxgi_sc[20];

static uint64_t *vtbl_for(ComKind k) {
    switch (k) {
        case COM_D3D11_DEVICE:    return g_vtbl_dev;
        case COM_D3D11_CONTEXT:   return g_vtbl_ctx;
        case COM_D3D11_RESOURCE:  return g_vtbl_res;
        case COM_D3D11_BUFFER:    return g_vtbl_buf;
        case COM_D3D11_TEXTURE2D: return g_vtbl_tex2d;
        case COM_DXGI_DEVICE:     return g_vtbl_dxgi_dev;
        case COM_DXGI_ADAPTER:    return g_vtbl_dxgi_adp;
        case COM_DXGI_FACTORY:    return g_vtbl_dxgi_fac;
        case COM_DXGI_OUTPUT:     return g_vtbl_dxgi_out;
        case COM_DXGI_SWAPCHAIN:  return g_vtbl_dxgi_sc;
        default:                  return g_vtbl_unk;
    }
}

static uint64_t wrap_com(IUnknown *real, ComKind kind) {
    if (!real) return 0;
    GuestCOM *g = new GuestCOM();
    g->vptr = vtbl_for(kind);
    g->real = real;
    g->kind = kind;
    return (uint64_t)(uintptr_t)g;
}

template <typename T>
static inline T *unwrap(uint64_t ptr) {
    if (!ptr) return nullptr;
    return static_cast<T *>(((GuestCOM *)(uintptr_t)ptr)->real);
}

static inline void ascii_to_utf16le(const char *src, uint16_t *dst, int max_chars) {
    int i = 0;
    for (; i < max_chars - 1 && src[i]; i++) dst[i] = (uint16_t)(uint8_t)src[i];
    if (max_chars > 0) dst[i] = 0;
}

template <typename T>
static inline bool guid_eq(const GUID *a) {
    GUID b = __uuidof(T);
    return memcmp(a, &b, sizeof(GUID)) == 0;
}

/* ---- IUnknown (shared) ---- */
static void com_qi(CPU *c) {
    GuestCOM *g = (GuestCOM *)(uintptr_t)ARG1(c);
    const GUID *iid = (const GUID *)(uintptr_t)ARG2(c);
    uint64_t ppv = ARG3(c);
    if (!g || !g->real || !iid || !ppv) {
        if (ppv) wr_ptr(ppv, (uint64_t)0);
        RET64(c, (uint32_t)E_POINTER);
        return;
    }
    IUnknown *out = nullptr;
    HRESULT hr = g->real->QueryInterface(*iid, (void **)&out);
    if (FAILED(hr) || !out) {
        wr_ptr(ppv, (uint64_t)0);
        RET64(c, (uint32_t)hr);
        return;
    }
    ComKind k = g->kind;
    if (guid_eq<IDXGIDevice>(iid) || guid_eq<IDXGIDevice1>(iid) || guid_eq<IDXGIDevice2>(iid)) k = COM_DXGI_DEVICE;
    else if (guid_eq<IDXGIAdapter>(iid) || guid_eq<IDXGIAdapter1>(iid) || guid_eq<IDXGIAdapter2>(iid)) k = COM_DXGI_ADAPTER;
    else if (guid_eq<IDXGIFactory>(iid) || guid_eq<IDXGIFactory1>(iid) || guid_eq<IDXGIFactory2>(iid)) k = COM_DXGI_FACTORY;
    else if (guid_eq<IDXGISwapChain>(iid) || guid_eq<IDXGISwapChain1>(iid)) k = COM_DXGI_SWAPCHAIN;
    else if (guid_eq<ID3D11Texture2D>(iid))   k = COM_D3D11_TEXTURE2D;
    else if (guid_eq<ID3D11Buffer>(iid))      k = COM_D3D11_BUFFER;
    else if (guid_eq<ID3D11Resource>(iid))    k = COM_D3D11_RESOURCE;
    else if (guid_eq<ID3D11Device>(iid))      k = COM_D3D11_DEVICE;
    else if (guid_eq<ID3D11DeviceContext>(iid)) k = COM_D3D11_CONTEXT;
    else DXVK_LOGI("com_qi: unknown iid {%08x-%04x-%04x-...} keeping kind=%d", iid->Data1, iid->Data2, iid->Data3, (int)k);
    wr_ptr(ppv, wrap_com(out, k));
    RET64(c, (uint32_t)S_OK);
}

static void com_addref(CPU *c) {
    GuestCOM *g = (GuestCOM *)(uintptr_t)ARG1(c);
    if (!g || !g->real) { RET64(c, 1); return; }
    RET64(c, g->real->AddRef());
}

static void com_release(CPU *c) {
    GuestCOM *g = (GuestCOM *)(uintptr_t)ARG1(c);
    if (!g || !g->real) { RET64(c, 0); return; }
    ULONG ref = g->real->Release();
    if (ref == 0) delete g;
    RET64(c, ref);
}

static void com_unimpl(CPU *c) {
    GuestCOM *g = (GuestCOM *)(uintptr_t)ARG1(c);
    DXVK_LOGE("Unimplemented COM slot called! kind=%d rip=%#llx",
              g ? (int)g->kind : -1, (unsigned long long)c->rip);
    RET64(c, 0);
}

/* ---- ID3D11Device ---- */
static void dev_create_buffer(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11Buffer *out = nullptr;
    HRESULT hr = dev->CreateBuffer(
        (const D3D11_BUFFER_DESC *)(uintptr_t)ARG2(c),
        (const D3D11_SUBRESOURCE_DATA *)(uintptr_t)ARG3(c),
        ARG4(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG4(c)) wr_ptr(ARG4(c), wrap_com(out, COM_D3D11_BUFFER));
    RET64(c, (uint32_t)hr);
}

static void dev_create_tex2d(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    const D3D11_TEXTURE2D_DESC *in_desc = (const D3D11_TEXTURE2D_DESC *)(uintptr_t)ARG2(c);
    const D3D11_SUBRESOURCE_DATA *in_data = (const D3D11_SUBRESOURCE_DATA *)(uintptr_t)ARG3(c);
    ID3D11Texture2D *out = nullptr;

    DXGI_FORMAT rgba_fmt = DXGI_FORMAT_UNKNOWN;
    if (in_desc && is_bc_format(in_desc->Format, &rgba_fmt)) {
        D3D11_TEXTURE2D_DESC desc = *in_desc;
        desc.Format = rgba_fmt;
        UINT mips = desc.MipLevels ? desc.MipLevels : 1;
        UINT arr  = desc.ArraySize ? desc.ArraySize : 1;
        std::vector<D3D11_SUBRESOURCE_DATA> new_data;
        std::vector<std::vector<uint8_t>> bufs;
        if (in_data) {
            new_data.resize((size_t)mips * arr);
            bufs.resize((size_t)mips * arr);
            for (UINT a = 0; a < arr; a++) {
                UINT mw = desc.Width, mh = desc.Height;
                for (UINT m = 0; m < mips; m++) {
                    size_t idx = (size_t)a * mips + m;
                    bufs[idx].resize((size_t)mw * mh * 4);
                    decompress_bc_to_rgba8(
                        in_desc->Format, mw, mh,
                        (const uint8_t *)in_data[idx].pSysMem, in_data[idx].SysMemPitch,
                        bufs[idx].data(), mw * 4);
                    new_data[idx].pSysMem = bufs[idx].data();
                    new_data[idx].SysMemPitch = mw * 4;
                    new_data[idx].SysMemSlicePitch = mw * mh * 4;
                    mw = mw > 1 ? mw / 2 : 1;
                    mh = mh > 1 ? mh / 2 : 1;
                }
            }
        }
        HRESULT hr = dev->CreateTexture2D(&desc, in_data ? new_data.data() : nullptr, ARG4(c) ? &out : nullptr);
        if (SUCCEEDED(hr) && ARG4(c)) {
            uint64_t gptr = wrap_com(out, COM_D3D11_TEXTURE2D);
            GuestCOM *g = (GuestCOM *)(uintptr_t)gptr;
            if (g) { g->orig_bc_fmt = in_desc->Format; g->orig_w = in_desc->Width; g->orig_h = in_desc->Height; }
            wr_ptr(ARG4(c), gptr);
        }
        RET64(c, (uint32_t)hr);
        return;
    }

    HRESULT hr = dev->CreateTexture2D(in_desc, in_data, ARG4(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG4(c)) wr_ptr(ARG4(c), wrap_com(out, COM_D3D11_TEXTURE2D));
    RET64(c, (uint32_t)hr);
}

static void dev_create_srv(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    const D3D11_SHADER_RESOURCE_VIEW_DESC *in_desc = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)(uintptr_t)ARG3(c);
    D3D11_SHADER_RESOURCE_VIEW_DESC tmp_desc;
    DXGI_FORMAT rgba_fmt = DXGI_FORMAT_UNKNOWN;
    if (in_desc && is_bc_format(in_desc->Format, &rgba_fmt)) {
        tmp_desc = *in_desc;
        tmp_desc.Format = rgba_fmt;
        in_desc = &tmp_desc;
    }
    ID3D11ShaderResourceView *out = nullptr;
    HRESULT hr = dev->CreateShaderResourceView(
        unwrap<ID3D11Resource>(ARG2(c)), in_desc, ARG4(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG4(c)) wr_ptr(ARG4(c), wrap_com(out, COM_D3D11_SRV));
    RET64(c, (uint32_t)hr);
}

static void dev_create_uav(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11UnorderedAccessView *out = nullptr;
    HRESULT hr = dev->CreateUnorderedAccessView(
        unwrap<ID3D11Resource>(ARG2(c)),
        (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)(uintptr_t)ARG3(c),
        ARG4(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG4(c)) wr_ptr(ARG4(c), wrap_com(out, COM_D3D11_UAV));
    RET64(c, (uint32_t)hr);
}

static void dev_create_rtv(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11RenderTargetView *out = nullptr;
    HRESULT hr = dev->CreateRenderTargetView(
        unwrap<ID3D11Resource>(ARG2(c)),
        (const D3D11_RENDER_TARGET_VIEW_DESC *)(uintptr_t)ARG3(c),
        ARG4(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG4(c)) wr_ptr(ARG4(c), wrap_com(out, COM_D3D11_RTV));
    RET64(c, (uint32_t)hr);
}

static void dev_create_dsv(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11DepthStencilView *out = nullptr;
    HRESULT hr = dev->CreateDepthStencilView(
        unwrap<ID3D11Resource>(ARG2(c)),
        (const D3D11_DEPTH_STENCIL_VIEW_DESC *)(uintptr_t)ARG3(c),
        ARG4(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG4(c)) wr_ptr(ARG4(c), wrap_com(out, COM_D3D11_DSV));
    RET64(c, (uint32_t)hr);
}

static void dev_create_input_layout(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11InputLayout *out = nullptr;
    HRESULT hr = dev->CreateInputLayout(
        (const D3D11_INPUT_ELEMENT_DESC *)(uintptr_t)ARG2(c),
        (UINT)ARG3(c),
        (const void *)(uintptr_t)ARG4(c),
        (SIZE_T)ARG5(c),
        ARG6(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG6(c)) wr_ptr(ARG6(c), wrap_com(out, COM_D3D11_INPUT_LAYOUT));
    RET64(c, (uint32_t)hr);
}

static void dev_create_vs(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11VertexShader *out = nullptr;
    HRESULT hr = dev->CreateVertexShader(
        (const void *)(uintptr_t)ARG2(c),
        (SIZE_T)ARG3(c),
        unwrap<ID3D11ClassLinkage>(ARG4(c)),
        ARG5(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG5(c)) wr_ptr(ARG5(c), wrap_com(out, COM_D3D11_VS));
    RET64(c, (uint32_t)hr);
}

static void dev_create_ps(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11PixelShader *out = nullptr;
    HRESULT hr = dev->CreatePixelShader(
        (const void *)(uintptr_t)ARG2(c),
        (SIZE_T)ARG3(c),
        unwrap<ID3D11ClassLinkage>(ARG4(c)),
        ARG5(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG5(c)) wr_ptr(ARG5(c), wrap_com(out, COM_D3D11_PS));
    RET64(c, (uint32_t)hr);
}

static void dev_create_blend(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11BlendState *out = nullptr;
    HRESULT hr = dev->CreateBlendState(
        (const D3D11_BLEND_DESC *)(uintptr_t)ARG2(c),
        ARG3(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG3(c)) wr_ptr(ARG3(c), wrap_com(out, COM_D3D11_BLEND_STATE));
    RET64(c, (uint32_t)hr);
}

static void dev_create_ds_state(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11DepthStencilState *out = nullptr;
    HRESULT hr = dev->CreateDepthStencilState(
        (const D3D11_DEPTH_STENCIL_DESC *)(uintptr_t)ARG2(c),
        ARG3(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG3(c)) wr_ptr(ARG3(c), wrap_com(out, COM_D3D11_DS_STATE));
    RET64(c, (uint32_t)hr);
}

static void dev_create_rs_state(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11RasterizerState *out = nullptr;
    HRESULT hr = dev->CreateRasterizerState(
        (const D3D11_RASTERIZER_DESC *)(uintptr_t)ARG2(c),
        ARG3(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG3(c)) wr_ptr(ARG3(c), wrap_com(out, COM_D3D11_RS_STATE));
    RET64(c, (uint32_t)hr);
}

static void dev_create_sampler(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11SamplerState *out = nullptr;
    HRESULT hr = dev->CreateSamplerState(
        (const D3D11_SAMPLER_DESC *)(uintptr_t)ARG2(c),
        ARG3(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG3(c)) wr_ptr(ARG3(c), wrap_com(out, COM_D3D11_SAMPLER));
    RET64(c, (uint32_t)hr);
}

static void dev_create_query(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11Query *out = nullptr;
    HRESULT hr = dev->CreateQuery(
        (const D3D11_QUERY_DESC *)(uintptr_t)ARG2(c),
        ARG3(c) ? &out : nullptr);
    if (SUCCEEDED(hr) && ARG3(c)) wr_ptr(ARG3(c), wrap_com(out, COM_D3D11_QUERY));
    RET64(c, (uint32_t)hr);
}

static void dev_check_fmt_support(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    HRESULT hr = dev->CheckFormatSupport((DXGI_FORMAT)ARG2(c), (UINT *)(uintptr_t)ARG3(c));
    RET64(c, (uint32_t)hr);
}

static void dev_check_msaa(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    HRESULT hr = dev->CheckMultisampleQualityLevels(
        (DXGI_FORMAT)ARG2(c), (UINT)ARG3(c), (UINT *)(uintptr_t)ARG4(c));
    RET64(c, (uint32_t)hr);
}

static void dev_check_feature(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    HRESULT hr = dev->CheckFeatureSupport(
        (D3D11_FEATURE)ARG2(c), (void *)(uintptr_t)ARG3(c), (UINT)ARG4(c));
    RET64(c, (uint32_t)hr);
}

static void dev_get_feature_level(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    RET64(c, (uint32_t)dev->GetFeatureLevel());
}

static void dev_get_removed_reason(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    RET64(c, (uint32_t)dev->GetDeviceRemovedReason());
}

static void dev_get_imm_ctx(CPU *c) {
    auto *dev = unwrap<ID3D11Device>(ARG1(c));
    ID3D11DeviceContext *ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    wr_ptr(ARG2(c), wrap_com(ctx, COM_D3D11_CONTEXT));
    RET64(c, 0);
}

/* ---- ID3D11DeviceContext ---- */
template <typename T>
static inline void unwrap_array(uint64_t guest_arr, UINT count, T **out, UINT max_n) {
    if (!guest_arr || count == 0) return;
    const uint64_t *ptrs = (const uint64_t *)(uintptr_t)guest_arr;
    UINT n = count < max_n ? count : max_n;
    for (UINT i = 0; i < n; i++) out[i] = unwrap<T>(ptrs[i]);
}

static void ctx_vs_set_cb(CPU *c) {
    ID3D11Buffer *bufs[16] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, bufs, 16);
    unwrap<ID3D11DeviceContext>(ARG1(c))->VSSetConstantBuffers((UINT)ARG2(c), n, ARG4(c) ? bufs : nullptr);
    RET64(c, 0);
}
static void ctx_ps_set_srv(CPU *c) {
    ID3D11ShaderResourceView *srvs[32] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, srvs, 32);
    unwrap<ID3D11DeviceContext>(ARG1(c))->PSSetShaderResources((UINT)ARG2(c), n, ARG4(c) ? srvs : nullptr);
    RET64(c, 0);
}
static void ctx_ps_set_shader(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->PSSetShader(unwrap<ID3D11PixelShader>(ARG2(c)), nullptr, 0);
    RET64(c, 0);
}
static void ctx_ps_set_samplers(CPU *c) {
    ID3D11SamplerState *s[16] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, s, 16);
    unwrap<ID3D11DeviceContext>(ARG1(c))->PSSetSamplers((UINT)ARG2(c), n, ARG4(c) ? s : nullptr);
    RET64(c, 0);
}
static void ctx_vs_set_shader(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->VSSetShader(unwrap<ID3D11VertexShader>(ARG2(c)), nullptr, 0);
    RET64(c, 0);
}
static void ctx_draw_indexed(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->DrawIndexed((UINT)ARG2(c), (UINT)ARG3(c), (INT)ARG4(c));
    RET64(c, 0);
}
static void ctx_draw(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->Draw((UINT)ARG2(c), (UINT)ARG3(c));
    RET64(c, 0);
}
static void ctx_map(CPU *c) {
    GuestCOM *res_g = (GuestCOM *)(uintptr_t)ARG2(c);
    UINT subres = (UINT)ARG3(c);
    D3D11_MAP map_type = (D3D11_MAP)ARG4(c);
    UINT map_flags = (UINT)ARG5(c);
    D3D11_MAPPED_SUBRESOURCE *mapped = (D3D11_MAPPED_SUBRESOURCE *)(uintptr_t)ARG6(c);
    if (res_g && res_g->orig_bc_fmt != DXGI_FORMAT_UNKNOWN && mapped) {
        UINT mw = res_g->orig_w >> subres; if (!mw) mw = 1;
        UINT mh = res_g->orig_h >> subres; if (!mh) mh = 1;
        UINT bw = (mw + 3) / 4, bh = (mh + 3) / 4;
        UINT bpb = (res_g->orig_bc_fmt == DXGI_FORMAT_BC1_TYPELESS || res_g->orig_bc_fmt == DXGI_FORMAT_BC1_UNORM ||
                    res_g->orig_bc_fmt == DXGI_FORMAT_BC1_UNORM_SRGB || res_g->orig_bc_fmt == DXGI_FORMAT_BC4_TYPELESS ||
                    res_g->orig_bc_fmt == DXGI_FORMAT_BC4_UNORM) ? 8 : 16;
        UINT pitch = bw * bpb;
        uint8_t *buf = (uint8_t *)malloc((size_t)pitch * bh);
        mapped->pData = buf;
        mapped->RowPitch = pitch;
        mapped->DepthPitch = pitch * bh;
        std::lock_guard<std::mutex> lk(g_bc_mtx);
        g_bc_maps[ARG2(c)] = { buf, subres, map_type, map_flags, mw, mh, pitch };
        RET64(c, (uint32_t)S_OK);
        return;
    }
    HRESULT hr = unwrap<ID3D11DeviceContext>(ARG1(c))->Map(
        unwrap<ID3D11Resource>(ARG2(c)), subres, map_type, map_flags, mapped);
    RET64(c, (uint32_t)hr);
}
static void ctx_unmap(CPU *c) {
    GuestCOM *res_g = (GuestCOM *)(uintptr_t)ARG2(c);
    UINT subres = (UINT)ARG3(c);
    if (res_g && res_g->orig_bc_fmt != DXGI_FORMAT_UNKNOWN) {
        BcMapState st;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_bc_mtx);
            auto it = g_bc_maps.find(ARG2(c));
            if (it != g_bc_maps.end()) { st = it->second; g_bc_maps.erase(it); found = true; }
        }
        if (found && st.staging) {
            std::vector<uint8_t> rgba((size_t)st.w * st.h * 4);
            decompress_bc_to_rgba8(res_g->orig_bc_fmt, st.w, st.h, st.staging, st.row_pitch, rgba.data(), st.w * 4);
            free(st.staging);
            D3D11_MAPPED_SUBRESOURCE real_map = {};
            auto *ctx = unwrap<ID3D11DeviceContext>(ARG1(c));
            if (SUCCEEDED(ctx->Map((ID3D11Resource *)res_g->real, subres, st.map_type, st.map_flags, &real_map))) {
                for (UINT y = 0; y < st.h; y++) {
                    memcpy((uint8_t *)real_map.pData + (size_t)y * real_map.RowPitch,
                           rgba.data() + (size_t)y * st.w * 4, (size_t)st.w * 4);
                }
                ctx->Unmap((ID3D11Resource *)res_g->real, subres);
            } else {
                ctx->UpdateSubresource((ID3D11Resource *)res_g->real, subres, nullptr, rgba.data(), st.w * 4, st.w * st.h * 4);
            }
            RET64(c, 0);
            return;
        }
    }
    unwrap<ID3D11DeviceContext>(ARG1(c))->Unmap(unwrap<ID3D11Resource>(ARG2(c)), subres);
    RET64(c, 0);
}
static void ctx_ps_set_cb(CPU *c) {
    ID3D11Buffer *bufs[16] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, bufs, 16);
    unwrap<ID3D11DeviceContext>(ARG1(c))->PSSetConstantBuffers((UINT)ARG2(c), n, ARG4(c) ? bufs : nullptr);
    RET64(c, 0);
}
static void ctx_ia_set_il(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->IASetInputLayout(unwrap<ID3D11InputLayout>(ARG2(c)));
    RET64(c, 0);
}
static void ctx_ia_set_vb(CPU *c) {
    ID3D11Buffer *bufs[16] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, bufs, 16);
    unwrap<ID3D11DeviceContext>(ARG1(c))->IASetVertexBuffers(
        (UINT)ARG2(c), n, ARG4(c) ? bufs : nullptr,
        (const UINT *)(uintptr_t)ARG5(c),
        (const UINT *)(uintptr_t)ARG6(c));
    RET64(c, 0);
}
static void ctx_ia_set_ib(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->IASetIndexBuffer(
        unwrap<ID3D11Buffer>(ARG2(c)), (DXGI_FORMAT)ARG3(c), (UINT)ARG4(c));
    RET64(c, 0);
}
static void ctx_draw_indexed_inst(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->DrawIndexedInstanced(
        (UINT)ARG2(c), (UINT)ARG3(c), (UINT)ARG4(c), (INT)ARG5(c), (UINT)ARG6(c));
    RET64(c, 0);
}
static void ctx_draw_inst(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->DrawInstanced(
        (UINT)ARG2(c), (UINT)ARG3(c), (UINT)ARG4(c), (UINT)ARG5(c));
    RET64(c, 0);
}
static void ctx_ia_set_topo(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->IASetPrimitiveTopology((D3D11_PRIMITIVE_TOPOLOGY)ARG2(c));
    RET64(c, 0);
}
static void ctx_vs_set_srv(CPU *c) {
    ID3D11ShaderResourceView *srvs[16] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, srvs, 16);
    unwrap<ID3D11DeviceContext>(ARG1(c))->VSSetShaderResources((UINT)ARG2(c), n, ARG4(c) ? srvs : nullptr);
    RET64(c, 0);
}
static void ctx_vs_set_samplers(CPU *c) {
    ID3D11SamplerState *s[16] = {};
    UINT n = (UINT)ARG3(c);
    unwrap_array(ARG4(c), n, s, 16);
    unwrap<ID3D11DeviceContext>(ARG1(c))->VSSetSamplers((UINT)ARG2(c), n, ARG4(c) ? s : nullptr);
    RET64(c, 0);
}
static void ctx_begin(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->Begin(unwrap<ID3D11Asynchronous>(ARG2(c)));
    RET64(c, 0);
}
static void ctx_end(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->End(unwrap<ID3D11Asynchronous>(ARG2(c)));
    RET64(c, 0);
}
static void ctx_get_data(CPU *c) {
    HRESULT hr = unwrap<ID3D11DeviceContext>(ARG1(c))->GetData(
        unwrap<ID3D11Asynchronous>(ARG2(c)), (void *)(uintptr_t)ARG3(c), (UINT)ARG4(c), (UINT)ARG5(c));
    RET64(c, (uint32_t)hr);
}
static void ctx_om_set_rt(CPU *c) {
    ID3D11RenderTargetView *rtvs[8] = {};
    UINT n = (UINT)ARG2(c);
    unwrap_array(ARG3(c), n, rtvs, 8);
    unwrap<ID3D11DeviceContext>(ARG1(c))->OMSetRenderTargets(
        n, ARG3(c) ? rtvs : nullptr, unwrap<ID3D11DepthStencilView>(ARG4(c)));
    RET64(c, 0);
}
static void ctx_om_set_blend(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->OMSetBlendState(
        unwrap<ID3D11BlendState>(ARG2(c)), (const FLOAT *)(uintptr_t)ARG3(c), (UINT)ARG4(c));
    RET64(c, 0);
}
static void ctx_om_set_ds(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->OMSetDepthStencilState(
        unwrap<ID3D11DepthStencilState>(ARG2(c)), (UINT)ARG3(c));
    RET64(c, 0);
}
static void ctx_rs_set_state(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->RSSetState(unwrap<ID3D11RasterizerState>(ARG2(c)));
    RET64(c, 0);
}
static void ctx_rs_set_viewports(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->RSSetViewports(
        (UINT)ARG2(c), (const D3D11_VIEWPORT *)(uintptr_t)ARG3(c));
    RET64(c, 0);
}
static void ctx_rs_set_scissors(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->RSSetScissorRects(
        (UINT)ARG2(c), (const D3D11_RECT *)(uintptr_t)ARG3(c));
    RET64(c, 0);
}
static void ctx_copy_subres(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->CopySubresourceRegion(
        unwrap<ID3D11Resource>(ARG2(c)), (UINT)ARG3(c), (UINT)ARG4(c), (UINT)ARG5(c), (UINT)ARG6(c),
        unwrap<ID3D11Resource>(ARG7(c)), (UINT)ARG8(c), (const D3D11_BOX *)(uintptr_t)ARG9(c));
    RET64(c, 0);
}
static void ctx_copy_res(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->CopyResource(
        unwrap<ID3D11Resource>(ARG2(c)), unwrap<ID3D11Resource>(ARG3(c)));
    RET64(c, 0);
}
static void ctx_update_subres(CPU *c) {
    GuestCOM *res_g = (GuestCOM *)(uintptr_t)ARG2(c);
    UINT subres = (UINT)ARG3(c);
    const D3D11_BOX *box = (const D3D11_BOX *)(uintptr_t)ARG4(c);
    const void *src = (const void *)(uintptr_t)ARG5(c);
    UINT row_pitch = (UINT)ARG6(c);
    UINT depth_pitch = (UINT)ARG7(c);
    if (res_g && res_g->orig_bc_fmt != DXGI_FORMAT_UNKNOWN && src) {
        UINT mw = box ? (box->right - box->left) : (res_g->orig_w >> subres);
        UINT mh = box ? (box->bottom - box->top) : (res_g->orig_h >> subres);
        if (!mw) mw = 1; if (!mh) mh = 1;
        std::vector<uint8_t> rgba((size_t)mw * mh * 4);
        decompress_bc_to_rgba8(res_g->orig_bc_fmt, mw, mh, (const uint8_t *)src, row_pitch, rgba.data(), mw * 4);
        unwrap<ID3D11DeviceContext>(ARG1(c))->UpdateSubresource(
            (ID3D11Resource *)res_g->real, subres, box, rgba.data(), mw * 4, mw * mh * 4);
        RET64(c, 0);
        return;
    }
    unwrap<ID3D11DeviceContext>(ARG1(c))->UpdateSubresource(
        unwrap<ID3D11Resource>(ARG2(c)), subres, box, src, row_pitch, depth_pitch);
    RET64(c, 0);
}
static void ctx_clear_rtv(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->ClearRenderTargetView(
        unwrap<ID3D11RenderTargetView>(ARG2(c)), (const FLOAT *)(uintptr_t)ARG3(c));
    RET64(c, 0);
}
static void ctx_clear_dsv(CPU *c) {
    float depth = c->xmm[3].f32[0]; /* Win64 ABI: 4th arg float is in XMM3 */
    unwrap<ID3D11DeviceContext>(ARG1(c))->ClearDepthStencilView(
        unwrap<ID3D11DepthStencilView>(ARG2(c)), (UINT)ARG3(c), depth, (UINT8)ARG5(c));
    RET64(c, 0);
}
static void ctx_gen_mips(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->GenerateMips(unwrap<ID3D11ShaderResourceView>(ARG2(c)));
    RET64(c, 0);
}
static void ctx_resolve_subres(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->ResolveSubresource(
        unwrap<ID3D11Resource>(ARG2(c)), (UINT)ARG3(c),
        unwrap<ID3D11Resource>(ARG4(c)), (UINT)ARG5(c), (DXGI_FORMAT)ARG6(c));
    RET64(c, 0);
}
static void ctx_clear_state(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->ClearState();
    RET64(c, 0);
}
static void ctx_flush(CPU *c) {
    unwrap<ID3D11DeviceContext>(ARG1(c))->Flush();
    RET64(c, 0);
}

/* ---- Resource / Buffer / Texture2D ---- */
static void res_get_type(CPU *c) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    unwrap<ID3D11Resource>(ARG1(c))->GetType(&dim);
    wr_u32(ARG2(c), (uint32_t)dim);
    RET64(c, 0);
}
static void buf_get_desc(CPU *c) {
    unwrap<ID3D11Buffer>(ARG1(c))->GetDesc((D3D11_BUFFER_DESC *)(uintptr_t)ARG2(c));
    RET64(c, 0);
}
static void tex2d_get_desc(CPU *c) {
    unwrap<ID3D11Texture2D>(ARG1(c))->GetDesc((D3D11_TEXTURE2D_DESC *)(uintptr_t)ARG2(c));
    RET64(c, 0);
}

/* ---- DXGI ---- */
static void dxgi_dev_get_parent(CPU *c) {
    IDXGIAdapter *adp = nullptr;
    HRESULT hr = unwrap<IDXGIDevice>(ARG1(c))->GetParent(__uuidof(IDXGIAdapter), (void **)&adp);
    wr_ptr(ARG3(c), SUCCEEDED(hr) ? wrap_com(adp, COM_DXGI_ADAPTER) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_dev_get_adapter(CPU *c) {
    IDXGIAdapter *adp = nullptr;
    HRESULT hr = unwrap<IDXGIDevice>(ARG1(c))->GetAdapter(&adp);
    wr_ptr(ARG2(c), SUCCEEDED(hr) ? wrap_com(adp, COM_DXGI_ADAPTER) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_adp_get_parent(CPU *c) {
    IDXGIFactory *fac = nullptr;
    HRESULT hr = unwrap<IDXGIAdapter>(ARG1(c))->GetParent(__uuidof(IDXGIFactory), (void **)&fac);
    wr_ptr(ARG3(c), SUCCEEDED(hr) ? wrap_com(fac, COM_DXGI_FACTORY) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_adp_enum_outputs(CPU *c) {
    UINT idx = (UINT)ARG2(c);
    IDXGIOutput *out = nullptr;
    HRESULT hr = unwrap<IDXGIAdapter>(ARG1(c))->EnumOutputs(idx, &out);
    if (FAILED(hr) && idx == 0) {
        DXVK_LOGI("EnumOutputs(0) failed (%#x), returning fallback DXGIOutput", (unsigned)hr);
        wr_ptr(ARG3(c), wrap_com(nullptr, COM_DXGI_OUTPUT));
        /* wrap_com returns 0 for nullptr, so allocate explicitly */
        GuestCOM *g = new GuestCOM();
        g->vptr = vtbl_for(COM_DXGI_OUTPUT);
        g->real = nullptr;
        g->kind = COM_DXGI_OUTPUT;
        wr_ptr(ARG3(c), (uint64_t)(uintptr_t)g);
        RET64(c, (uint32_t)S_OK);
        return;
    }
    wr_ptr(ARG3(c), SUCCEEDED(hr) ? wrap_com(out, COM_DXGI_OUTPUT) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_adp_get_desc(CPU *c) {
    DXGI_ADAPTER_DESC d = {};
    HRESULT hr = unwrap<IDXGIAdapter>(ARG1(c))->GetDesc(&d);
    uint64_t g = ARG2(c);
    if (SUCCEEDED(hr) && g) {
        /* Win64 DXGI_ADAPTER_DESC: Description[128] is 2-byte WCHAR (256 bytes) */
        memset((void *)(uintptr_t)g, 0, 304);
        uint16_t *w = (uint16_t *)(uintptr_t)g;
        for (int i = 0; i < 127 && d.Description[i]; i++) w[i] = (uint16_t)d.Description[i];
        *(uint32_t *)(uintptr_t)(g + 256) = d.VendorId;
        *(uint32_t *)(uintptr_t)(g + 260) = d.DeviceId;
        *(uint32_t *)(uintptr_t)(g + 264) = d.SubSysId;
        *(uint32_t *)(uintptr_t)(g + 268) = d.Revision;
        *(uint64_t *)(uintptr_t)(g + 272) = (uint64_t)d.DedicatedVideoMemory;
        *(uint64_t *)(uintptr_t)(g + 280) = (uint64_t)d.DedicatedSystemMemory;
        *(uint64_t *)(uintptr_t)(g + 288) = (uint64_t)d.SharedSystemMemory;
        *(uint64_t *)(uintptr_t)(g + 296) = *(const uint64_t *)&d.AdapterLuid;
    }
    RET64(c, (uint32_t)hr);
}
static void dxgi_out_get_desc(CPU *c) {
    DXGI_OUTPUT_DESC d = {};
    HRESULT hr = unwrap<IDXGIOutput>(ARG1(c))->GetDesc(&d);
    uint64_t g = ARG2(c);
    if (SUCCEEDED(hr) && g) {
        memset((void *)(uintptr_t)g, 0, 96);
        uint16_t *w = (uint16_t *)(uintptr_t)g;
        for (int i = 0; i < 31 && d.DeviceName[i]; i++) w[i] = (uint16_t)d.DeviceName[i];
        memcpy((void *)(uintptr_t)(g + 64), &d.DesktopCoordinates, 16);
        *(uint32_t *)(uintptr_t)(g + 80) = (uint32_t)d.AttachedToDesktop;
        *(uint32_t *)(uintptr_t)(g + 84) = (uint32_t)d.Rotation;
        *(uint64_t *)(uintptr_t)(g + 88) = (uint64_t)(uintptr_t)d.Monitor;
    }
    RET64(c, (uint32_t)hr);
}
static void dxgi_out_get_modes(CPU *c) {
    IDXGIOutput *out = unwrap<IDXGIOutput>(ARG1(c));
    DXGI_FORMAT fmt = (DXGI_FORMAT)ARG2(c);
    UINT flags = (UINT)ARG3(c);
    UINT *p_num = (UINT *)(uintptr_t)ARG4(c);
    DXGI_MODE_DESC *p_desc = (DXGI_MODE_DESC *)(uintptr_t)ARG5(c);
    if (out) {
        HRESULT hr = out->GetDisplayModeList(fmt, flags, p_num, p_desc);
        if (SUCCEEDED(hr) && p_num && *p_num > 0) {
            RET64(c, (uint32_t)hr);
            return;
        }
    }
    if (p_num) *p_num = 1;
    if (p_desc) {
        memset(p_desc, 0, sizeof(DXGI_MODE_DESC));
        p_desc->Width = 1280;
        p_desc->Height = 720;
        p_desc->RefreshRate.Numerator = 60;
        p_desc->RefreshRate.Denominator = 1;
        p_desc->Format = fmt;
    }
    RET64(c, (uint32_t)S_OK);
}
static void dxgi_fac_enum_adapters(CPU *c) {
    IDXGIAdapter *adp = nullptr;
    HRESULT hr = unwrap<IDXGIFactory>(ARG1(c))->EnumAdapters((UINT)ARG2(c), &adp);
    wr_ptr(ARG3(c), SUCCEEDED(hr) ? wrap_com(adp, COM_DXGI_ADAPTER) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_fac_make_wnd_assoc(CPU *c) {
    RET64(c, (uint32_t)S_OK);
}
static void dxgi_fac_create_sc(CPU *c) {
    auto *fac = unwrap<IDXGIFactory>(ARG1(c));
    IUnknown *dev = unwrap<IUnknown>(ARG2(c));
    const DXGI_SWAP_CHAIN_DESC *in_desc = (const DXGI_SWAP_CHAIN_DESC *)(uintptr_t)ARG3(c);
    DXGI_SWAP_CHAIN_DESC desc = *in_desc;
    if (g_sdl_window) {
        desc.OutputWindow = dxvk::wsi::toHwnd(g_sdl_window);
    }
    if (desc.BufferDesc.Format == DXGI_FORMAT_UNKNOWN) {
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    if (desc.BufferDesc.Width == 0 || desc.BufferDesc.Height == 0) {
        desc.BufferDesc.Width = 1280;
        desc.BufferDesc.Height = 720;
    }
    desc.Windowed = TRUE;
    IDXGISwapChain *sc = nullptr;
    DXVK_LOGI("CreateSwapChain %ux%u fmt=%d", desc.BufferDesc.Width, desc.BufferDesc.Height, (int)desc.BufferDesc.Format);
    HRESULT hr = fac->CreateSwapChain(dev, &desc, &sc);
    DXVK_LOGI("CreateSwapChain -> hr=%#x sc=%p", (unsigned)hr, sc);
    wr_ptr(ARG4(c), SUCCEEDED(hr) ? wrap_com(sc, COM_DXGI_SWAPCHAIN) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_sc_present(CPU *c) {
    static int s_present_logged = 0;
    HRESULT hr = unwrap<IDXGISwapChain>(ARG1(c))->Present((UINT)ARG2(c), (UINT)ARG3(c));
    if (!s_present_logged) {
        s_present_logged = 1;
        DXVK_LOGI("First IDXGISwapChain::Present() -> hr=%#x", (unsigned)hr);
    }
    RET64(c, (uint32_t)hr);
}
static void dxgi_sc_get_buffer(CPU *c) {
    void *tex = nullptr;
    HRESULT hr = unwrap<IDXGISwapChain>(ARG1(c))->GetBuffer((UINT)ARG2(c), *(const GUID *)(uintptr_t)ARG3(c), &tex);
    wr_ptr(ARG4(c), SUCCEEDED(hr) ? wrap_com((IUnknown *)tex, COM_D3D11_TEXTURE2D) : 0);
    RET64(c, (uint32_t)hr);
}
static void dxgi_sc_get_desc(CPU *c) {
    DXGI_SWAP_CHAIN_DESC *out = (DXGI_SWAP_CHAIN_DESC *)(uintptr_t)ARG2(c);
    HRESULT hr = unwrap<IDXGISwapChain>(ARG1(c))->GetDesc(out);
    RET64(c, (uint32_t)hr);
}
static void dxgi_sc_resize_buffers(CPU *c) {
    HRESULT hr = unwrap<IDXGISwapChain>(ARG1(c))->ResizeBuffers(
        (UINT)ARG2(c), (UINT)ARG3(c), (UINT)ARG4(c), (DXGI_FORMAT)ARG5(c), (UINT)ARG6(c));
    RET64(c, (uint32_t)hr);
}
static void dxgi_sc_set_fs(CPU *c) { RET64(c, (uint32_t)S_OK); }
static void dxgi_sc_get_fs(CPU *c) {
    wr_u32(ARG2(c), 0);
    wr_ptr(ARG3(c), (uint64_t)0);
    RET64(c, (uint32_t)S_OK);
}

/* ---- Top-level entry points ---- */
void dxvk_bridge_D3D11CreateDevice(CPU *c) {
    IDXGIAdapter *adp = unwrap<IDXGIAdapter>(ARG1(c));
    D3D_DRIVER_TYPE drv = (D3D_DRIVER_TYPE)ARG2(c);
    UINT flags = (UINT)ARG4(c);
    const D3D_FEATURE_LEVEL *fls = (const D3D_FEATURE_LEVEL *)(uintptr_t)ARG5(c);
    UINT num_fls = (UINT)ARG6(c);
    UINT sdk_ver = (UINT)ARG7(c);
    uint64_t pp_dev = ARG8(c);
    uint64_t p_fl   = ARG9(c);
    uint64_t pp_ctx = ARG10(c);

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    DXVK_LOGI("Calling DXVK D3D11CreateDevice(flags=%#x, num_fls=%u)", flags, num_fls);
    HRESULT hr = D3D11CreateDevice(
        adp, drv, nullptr, flags, fls, num_fls, sdk_ver,
        pp_dev ? &dev : nullptr, p_fl ? &obtained : nullptr, pp_ctx ? &ctx : nullptr);
    DXVK_LOGI("D3D11CreateDevice -> hr=%#x dev=%p ctx=%p fl=%#x", (unsigned)hr, dev, ctx, (unsigned)obtained);
    if (SUCCEEDED(hr)) {
        if (pp_dev) wr_ptr(pp_dev, wrap_com(dev, COM_D3D11_DEVICE));
        if (p_fl)   wr_u32(p_fl, (uint32_t)obtained);
        if (pp_ctx) wr_ptr(pp_ctx, wrap_com(ctx, COM_D3D11_CONTEXT));
    }
    RET64(c, (uint32_t)hr);
}

void dxvk_bridge_D3D11CreateDeviceAndSwapChain(CPU *c) {
    IDXGIAdapter *adp = unwrap<IDXGIAdapter>(ARG1(c));
    D3D_DRIVER_TYPE drv = (D3D_DRIVER_TYPE)ARG2(c);
    UINT flags = (UINT)ARG4(c);
    const D3D_FEATURE_LEVEL *fls = (const D3D_FEATURE_LEVEL *)(uintptr_t)ARG5(c);
    UINT num_fls = (UINT)ARG6(c);
    UINT sdk_ver = (UINT)ARG7(c);
    const DXGI_SWAP_CHAIN_DESC *in_sc = (const DXGI_SWAP_CHAIN_DESC *)(uintptr_t)ARG8(c);
    uint64_t pp_sc  = ARG9(c);
    uint64_t pp_dev = ARG10(c);
    uint64_t p_fl   = ARG11(c);
    uint64_t pp_ctx = ARG12(c);

    DXGI_SWAP_CHAIN_DESC sc_desc = {};
    if (in_sc) {
        sc_desc = *in_sc;
        if (g_sdl_window) sc_desc.OutputWindow = dxvk::wsi::toHwnd(g_sdl_window);
        sc_desc.Windowed = TRUE;
    }

    IDXGISwapChain *sc = nullptr;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        adp, drv, nullptr, flags, fls, num_fls, sdk_ver,
        in_sc ? &sc_desc : nullptr,
        pp_sc ? &sc : nullptr, pp_dev ? &dev : nullptr,
        p_fl ? &obtained : nullptr, pp_ctx ? &ctx : nullptr);
    if (SUCCEEDED(hr)) {
        if (pp_sc)  wr_ptr(pp_sc,  wrap_com(sc, COM_DXGI_SWAPCHAIN));
        if (pp_dev) wr_ptr(pp_dev, wrap_com(dev, COM_D3D11_DEVICE));
        if (p_fl)   wr_u32(p_fl,   (uint32_t)obtained);
        if (pp_ctx) wr_ptr(pp_ctx, wrap_com(ctx, COM_D3D11_CONTEXT));
    }
    RET64(c, (uint32_t)hr);
}

void dxvk_bridge_CreateDXGIFactory(CPU *c) {
    IDXGIFactory1 *fac = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac);
    wr_ptr(ARG2(c), SUCCEEDED(hr) ? wrap_com(fac, COM_DXGI_FACTORY) : 0);
    RET64(c, (uint32_t)hr);
}

void dxvk_bridge_init(dxvk_alloc_dyn_fn alloc_fn) {
    uint64_t qi      = alloc_fn("dxvk_qi",      com_qi);
    uint64_t addref  = alloc_fn("dxvk_addref",  com_addref);
    uint64_t release = alloc_fn("dxvk_release", com_release);
    uint64_t unimpl  = alloc_fn("dxvk_unimpl",  com_unimpl);

    auto init_vtbl = [&](uint64_t *v, int n) {
        for (int i = 0; i < n; i++) v[i] = unimpl;
        v[0] = qi; v[1] = addref; v[2] = release;
    };

    init_vtbl(g_vtbl_unk,      8);
    init_vtbl(g_vtbl_dev,      48);
    init_vtbl(g_vtbl_ctx,      120);
    init_vtbl(g_vtbl_res,      16);
    init_vtbl(g_vtbl_buf,      16);
    init_vtbl(g_vtbl_tex2d,    16);
    init_vtbl(g_vtbl_dxgi_dev, 16);
    init_vtbl(g_vtbl_dxgi_adp, 16);
    init_vtbl(g_vtbl_dxgi_fac, 16);
    init_vtbl(g_vtbl_dxgi_out, 20);
    init_vtbl(g_vtbl_dxgi_sc,  20);

    /* ID3D11Device */
    g_vtbl_dev[3]  = alloc_fn("d3d_create_buf",    dev_create_buffer);
    g_vtbl_dev[5]  = alloc_fn("d3d_create_tex2d",  dev_create_tex2d);
    g_vtbl_dev[7]  = alloc_fn("d3d_create_srv",    dev_create_srv);
    g_vtbl_dev[8]  = alloc_fn("d3d_create_uav",    dev_create_uav);
    g_vtbl_dev[9]  = alloc_fn("d3d_create_rtv",    dev_create_rtv);
    g_vtbl_dev[10] = alloc_fn("d3d_create_dsv",    dev_create_dsv);
    g_vtbl_dev[11] = alloc_fn("d3d_create_il",     dev_create_input_layout);
    g_vtbl_dev[12] = alloc_fn("d3d_create_vs",     dev_create_vs);
    g_vtbl_dev[15] = alloc_fn("d3d_create_ps",     dev_create_ps);
    g_vtbl_dev[20] = alloc_fn("d3d_create_blend",  dev_create_blend);
    g_vtbl_dev[21] = alloc_fn("d3d_create_dss",    dev_create_ds_state);
    g_vtbl_dev[22] = alloc_fn("d3d_create_rs",     dev_create_rs_state);
    g_vtbl_dev[23] = alloc_fn("d3d_create_samp",   dev_create_sampler);
    g_vtbl_dev[24] = alloc_fn("d3d_create_query",  dev_create_query);
    g_vtbl_dev[29] = alloc_fn("d3d_chk_fmt",       dev_check_fmt_support);
    g_vtbl_dev[30] = alloc_fn("d3d_chk_msaa",      dev_check_msaa);
    g_vtbl_dev[33] = alloc_fn("d3d_chk_feat",      dev_check_feature);
    g_vtbl_dev[37] = alloc_fn("d3d_get_fl",        dev_get_feature_level);
    g_vtbl_dev[39] = alloc_fn("d3d_rem_reason",    dev_get_removed_reason);
    g_vtbl_dev[40] = alloc_fn("d3d_get_ctx",       dev_get_imm_ctx);

    /* ID3D11DeviceContext */
    g_vtbl_ctx[7]   = alloc_fn("ctx_vs_cb",        ctx_vs_set_cb);
    g_vtbl_ctx[8]   = alloc_fn("ctx_ps_srv",       ctx_ps_set_srv);
    g_vtbl_ctx[9]   = alloc_fn("ctx_ps_sh",        ctx_ps_set_shader);
    g_vtbl_ctx[10]  = alloc_fn("ctx_ps_samp",      ctx_ps_set_samplers);
    g_vtbl_ctx[11]  = alloc_fn("ctx_vs_sh",        ctx_vs_set_shader);
    g_vtbl_ctx[12]  = alloc_fn("ctx_draw_idx",     ctx_draw_indexed);
    g_vtbl_ctx[13]  = alloc_fn("ctx_draw",         ctx_draw);
    g_vtbl_ctx[14]  = alloc_fn("ctx_map",          ctx_map);
    g_vtbl_ctx[15]  = alloc_fn("ctx_unmap",        ctx_unmap);
    g_vtbl_ctx[16]  = alloc_fn("ctx_ps_cb",        ctx_ps_set_cb);
    g_vtbl_ctx[17]  = alloc_fn("ctx_ia_il",        ctx_ia_set_il);
    g_vtbl_ctx[18]  = alloc_fn("ctx_ia_vb",        ctx_ia_set_vb);
    g_vtbl_ctx[19]  = alloc_fn("ctx_ia_ib",        ctx_ia_set_ib);
    g_vtbl_ctx[20]  = alloc_fn("ctx_draw_ii",      ctx_draw_indexed_inst);
    g_vtbl_ctx[21]  = alloc_fn("ctx_draw_i",       ctx_draw_inst);
    g_vtbl_ctx[24]  = alloc_fn("ctx_ia_topo",      ctx_ia_set_topo);
    g_vtbl_ctx[25]  = alloc_fn("ctx_vs_srv",       ctx_vs_set_srv);
    g_vtbl_ctx[26]  = alloc_fn("ctx_vs_samp",      ctx_vs_set_samplers);
    g_vtbl_ctx[27]  = alloc_fn("ctx_begin",        ctx_begin);
    g_vtbl_ctx[28]  = alloc_fn("ctx_end",          ctx_end);
    g_vtbl_ctx[29]  = alloc_fn("ctx_getdata",      ctx_get_data);
    g_vtbl_ctx[33]  = alloc_fn("ctx_om_rt",        ctx_om_set_rt);
    g_vtbl_ctx[35]  = alloc_fn("ctx_om_blend",     ctx_om_set_blend);
    g_vtbl_ctx[36]  = alloc_fn("ctx_om_ds",        ctx_om_set_ds);
    g_vtbl_ctx[43]  = alloc_fn("ctx_rs_state",     ctx_rs_set_state);
    g_vtbl_ctx[44]  = alloc_fn("ctx_rs_vp",        ctx_rs_set_viewports);
    g_vtbl_ctx[45]  = alloc_fn("ctx_rs_scis",      ctx_rs_set_scissors);
    g_vtbl_ctx[46]  = alloc_fn("ctx_copy_sub",     ctx_copy_subres);
    g_vtbl_ctx[47]  = alloc_fn("ctx_copy_res",     ctx_copy_res);
    g_vtbl_ctx[48]  = alloc_fn("ctx_upd_sub",      ctx_update_subres);
    g_vtbl_ctx[50]  = alloc_fn("ctx_clr_rtv",      ctx_clear_rtv);
    g_vtbl_ctx[53]  = alloc_fn("ctx_clr_dsv",      ctx_clear_dsv);
    g_vtbl_ctx[54]  = alloc_fn("ctx_gen_mips",     ctx_gen_mips);
    g_vtbl_ctx[57]  = alloc_fn("ctx_resolve",      ctx_resolve_subres);
    g_vtbl_ctx[109] = alloc_fn("ctx_clr_state",    ctx_clear_state);
    g_vtbl_ctx[110] = alloc_fn("ctx_flush",        ctx_flush);

    /* Resource / Buffer / Texture2D */
    uint64_t r_type = alloc_fn("res_get_type", res_get_type);
    g_vtbl_res[7]   = r_type;
    g_vtbl_buf[7]   = r_type;
    g_vtbl_tex2d[7] = r_type;
    g_vtbl_buf[10]  = alloc_fn("buf_get_desc",   buf_get_desc);
    g_vtbl_tex2d[10]= alloc_fn("tex2d_get_desc", tex2d_get_desc);

    /* DXGI */
    g_vtbl_dxgi_dev[6]  = alloc_fn("dxgi_dev_parent",   dxgi_dev_get_parent);
    g_vtbl_dxgi_dev[7]  = alloc_fn("dxgi_dev_adapter",  dxgi_dev_get_adapter);
    g_vtbl_dxgi_adp[6]  = alloc_fn("dxgi_adp_parent",   dxgi_adp_get_parent);
    g_vtbl_dxgi_adp[7]  = alloc_fn("dxgi_adp_outputs",  dxgi_adp_enum_outputs);
    g_vtbl_dxgi_adp[8]  = alloc_fn("dxgi_adp_desc",     dxgi_adp_get_desc);
    g_vtbl_dxgi_out[7]  = alloc_fn("dxgi_out_desc",     dxgi_out_get_desc);
    g_vtbl_dxgi_out[8]  = alloc_fn("dxgi_out_modes",    dxgi_out_get_modes);
    g_vtbl_dxgi_fac[7]  = alloc_fn("dxgi_fac_adapters", dxgi_fac_enum_adapters);
    g_vtbl_dxgi_fac[8]  = alloc_fn("dxgi_fac_assoc",    dxgi_fac_make_wnd_assoc);
    g_vtbl_dxgi_fac[10] = alloc_fn("dxgi_fac_sc",       dxgi_fac_create_sc);
    g_vtbl_dxgi_sc[8]   = alloc_fn("dxgi_sc_present",   dxgi_sc_present);
    g_vtbl_dxgi_sc[9]   = alloc_fn("dxgi_sc_buf",       dxgi_sc_get_buffer);
    g_vtbl_dxgi_sc[10]  = alloc_fn("dxgi_sc_setfs",     dxgi_sc_set_fs);
    g_vtbl_dxgi_sc[11]  = alloc_fn("dxgi_sc_getfs",     dxgi_sc_get_fs);
    g_vtbl_dxgi_sc[12]  = alloc_fn("dxgi_sc_desc",      dxgi_sc_get_desc);
    g_vtbl_dxgi_sc[13]  = alloc_fn("dxgi_sc_resize",    dxgi_sc_resize_buffers);
}
