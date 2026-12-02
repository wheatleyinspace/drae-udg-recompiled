#pragma once
#include "host64_posix.h"

typedef uint64_t (*wasapi_alloc_dyn_fn)(const char *name, void (*fn)(CPU *c));

void wasapi_init(wasapi_alloc_dyn_fn alloc_fn, uint64_t d_ok, uint64_t d_addref, uint64_t d_release);
void wasapi_CoCreateInstance(CPU *c);
