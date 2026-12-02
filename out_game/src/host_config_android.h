/*
 * host_config_android.h - Android/ARM64 overrides for cpu64.h contracts.
 *
 * Included BEFORE cpu64.h via host64_posix.h.
 * Defines RECOMP_CUSTOM_GS and RECOMP_CUSTOM_CPUID so cpu64.h skips its
 * x86-64 inline-asm %gs and MSVC __cpuidex definitions.
 */
#ifndef HOST_CONFIG_ANDROID_H
#define HOST_CONFIG_ANDROID_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

/* Tell cpu64.h we provide rd_gs* / wr_gs* and do_cpuid */
#define RECOMP_CUSTOM_GS    1
#define RECOMP_CUSTOM_CPUID 1

/* ---- Fake TEB (replaces %gs segment on x86-64) ---- */
#define FAKE_TEB_SIZE 0x2000 /* 8 KB covers TEB + TlsExpansionSlots offsets */

typedef struct {
    uint8_t raw[FAKE_TEB_SIZE];
} fake_teb_t;

extern __thread fake_teb_t g_fake_teb;

static inline uint64_t rd_gs64(uint64_t off) {
    if (off + 8 > FAKE_TEB_SIZE) return 0;
    uint64_t v; memcpy(&v, g_fake_teb.raw + off, 8); return v;
}
static inline uint32_t rd_gs32(uint64_t off) {
    if (off + 4 > FAKE_TEB_SIZE) return 0;
    uint32_t v; memcpy(&v, g_fake_teb.raw + off, 4); return v;
}
static inline void wr_gs64(uint64_t off, uint64_t v) {
    if (off + 8 > FAKE_TEB_SIZE) return;
    memcpy(g_fake_teb.raw + off, &v, 8);
}
static inline void wr_gs32(uint64_t off, uint32_t v) {
    if (off + 4 > FAKE_TEB_SIZE) return;
    memcpy(g_fake_teb.raw + off, &v, 4);
}

/* Populate TEB self-pointer and stack bounds for the current thread. */
static inline void fake_teb_set_stack(uint64_t stack_lo, uint64_t stack_hi) {
    wr_gs64(0x08, stack_hi);                        /* StackBase  */
    wr_gs64(0x10, stack_lo);                        /* StackLimit */
    wr_gs64(0x30, (uint64_t)(uintptr_t)&g_fake_teb); /* Self (NtCurrentTeb) */
}

/* ---- RECOMP_TODO ---- */
void recomp_todo_hit(const void *cpu, uint64_t va, const char *text);

#ifndef RECOMP_TODO
#define RECOMP_TODO(va, text) recomp_todo_hit(c, (uint64_t)(va), (text))
#endif

#endif /* HOST_CONFIG_ANDROID_H */
