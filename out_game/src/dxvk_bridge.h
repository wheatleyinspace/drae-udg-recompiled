#pragma once
#include "cpu64.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t (*dxvk_alloc_dyn_fn)(const char *name, void (*fn)(CPU *c));

void dxvk_bridge_init(dxvk_alloc_dyn_fn alloc_fn);
void dxvk_bridge_D3D11CreateDevice(CPU *c);
void dxvk_bridge_D3D11CreateDeviceAndSwapChain(CPU *c);
void dxvk_bridge_CreateDXGIFactory(CPU *c);

#ifdef __cplusplus
}
#endif
