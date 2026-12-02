/*
 * pe_loader64_posix.c - Android/POSIX port of pe_loader64.c
 *
 * Replaces:
 *   CreateFileW / ReadFile / CloseHandle  → open/read/close (POSIX)
 *   VirtualAlloc                          → mmap(MAP_ANONYMOUS)
 *   GetProcAddress / LoadLibraryW         → HLE resolution only
 *   WideChar path ops                     → UTF-8 paths (Android)
 *   LoadLibraryExW(...LOAD_AS_DATAFILE)   → not needed on Android
 *
 * On Android there are NO real Win32 DLLs to dlopen. Every import is
 * resolved through the win32hle layer: resolve_import_wrapper() returns
 * the HLE function pointer, or NULL for truly unsupported imports (which
 * get a self-naming stub in permissive mode).
 *
 * IAT slots from recomp_imports[] are written as sentinel values
 * HLE_SENTINEL(i) which dispatch() catches and calls the matching shim.
 * Alternatively (and simpler) we write the actual host function pointer
 * directly — dispatch64_posix.c calls it via (hle_fn_t)target.
 */

#include "host64_posix.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <wchar.h>
#include <locale.h>
#include <android/log.h>

#define PE_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "pcrecomp", __VA_ARGS__)
#define PE_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "pcrecomp", __VA_ARGS__)

/* Defined in win64_wrappers_posix.c (fake TEB TLS instance) */
/* extern __thread fake_teb_t g_fake_teb; — via host64_posix.h */

guest_image_t  g_guest;
int64_t        g_image_delta = 0;
extern uint64_t es3_eh_image_base;   /* from eh64.c */

/* Tracing flags (set by main_android.c or env vars) */
int g_trace_imports      = 0;
int g_trace_dispatch     = 0;
int g_allow_local_dinput8 = 0;

/* ---- Import name registry ---- */
#define MAX_IMP_MAP 512
static struct {
    uint64_t addr;
    char     label[128];
} g_imp_map[MAX_IMP_MAP];
static int g_imp_map_n = 0;

void register_import_name(uint64_t addr, const char *dll, const char *name)
{
    if (!addr || g_imp_map_n >= MAX_IMP_MAP) return;
    g_imp_map[g_imp_map_n].addr = addr;
    snprintf(g_imp_map[g_imp_map_n].label,
             sizeof(g_imp_map[0].label), "%s!%s", dll, name);
    g_imp_map_n++;
}

const char *lookup_import_name(uint64_t addr)
{
    for (int i = 0; i < g_imp_map_n; i++)
        if (g_imp_map[i].addr == addr)
            return g_imp_map[i].label;
    return NULL;
}

/* ---- PE relocation ---- */
/* Minimal PE32+ structs (not pulling in <windows.h>) */
#pragma pack(push, 1)
typedef struct { uint16_t e_magic; uint8_t _pad[58]; int32_t e_lfanew; } DOS_HDR;
typedef struct { uint32_t VirtualAddress; uint32_t Size; } DATA_DIR;
typedef struct {
    uint16_t Machine, NumberOfSections;
    uint32_t TimeDateStamp, PointerToSymbolTable, NumberOfSymbols;
    uint16_t SizeOfOptionalHeader, Characteristics;
} FILE_HDR;
typedef struct {
    uint16_t  Magic;
    uint8_t   MajorLinkerVersion, MinorLinkerVersion;
    uint32_t  SizeOfCode, SizeOfInitializedData, SizeOfUninitializedData;
    uint32_t  AddressOfEntryPoint;
    uint32_t  BaseOfCode;
    uint64_t  ImageBase;
    uint32_t  SectionAlignment, FileAlignment;
    uint16_t  MajorOperatingSystemVersion, MinorOperatingSystemVersion;
    uint16_t  MajorImageVersion, MinorImageVersion;
    uint16_t  MajorSubsystemVersion, MinorSubsystemVersion;
    uint32_t  Win32VersionValue;
    uint32_t  SizeOfImage, SizeOfHeaders;
    uint32_t  CheckSum;
    uint16_t  Subsystem, DllCharacteristics;
    uint64_t  SizeOfStackReserve, SizeOfStackCommit;
    uint64_t  SizeOfHeapReserve, SizeOfHeapCommit;
    uint32_t  LoaderFlags, NumberOfRvaAndSizes;
    DATA_DIR  DataDirectory[16];
} OPT_HDR64;
typedef struct {
    uint32_t Signature;
    FILE_HDR FileHeader;
    OPT_HDR64 OptionalHeader;
} NT_HDR64;
typedef struct {
    char     Name[8];
    uint32_t VirtualSize, VirtualAddress;
    uint32_t SizeOfRawData, PointerToRawData;
    uint32_t PointerToRelocations, PointerToLinenumbers;
    uint16_t NumberOfRelocations, NumberOfLinenumbers;
    uint32_t Characteristics;
} SEC_HDR;
typedef struct { uint32_t VirtualAddress, SizeOfBlock; } BASE_RELOC;
#pragma pack(pop)

#define DOS_SIG   0x5A4D
#define NT_SIG    0x00004550
#define OPT64_MAG 0x020B
#define REL_DIR   5
#define EXC_DIR   3
#define IMAGE_REL_BASED_DIR64   10
#define IMAGE_REL_BASED_HIGHLOW 3

static int apply_relocations(uint64_t live, uint64_t pref,
                              uint32_t reloc_rva, uint32_t reloc_sz)
{
    int64_t delta = (int64_t)(live - pref);
    if (!delta || !reloc_rva || !reloc_sz) return 0;
    uint32_t off = 0;
    while (off + 8 <= reloc_sz) {
        const BASE_RELOC *blk = (const BASE_RELOC *)(uintptr_t)(live + reloc_rva + off);
        if (blk->SizeOfBlock < 8) break;
        uint32_t cnt = (blk->SizeOfBlock - 8) / 2;
        const uint16_t *ents = (const uint16_t *)(blk + 1);
        for (uint32_t i = 0; i < cnt; i++) {
            uint16_t type = ents[i] >> 12;
            uint16_t roff = ents[i] & 0x0FFF;
            uint8_t *slot = (uint8_t *)(uintptr_t)(live + blk->VirtualAddress + roff);
            if (type == IMAGE_REL_BASED_DIR64) {
                uint64_t v; memcpy(&v, slot, 8);
                v = (uint64_t)((int64_t)v + delta);
                memcpy(slot, &v, 8);
            } else if (type == IMAGE_REL_BASED_HIGHLOW) {
                uint32_t v; memcpy(&v, slot, 4);
                v = (uint32_t)((int32_t)v + (int32_t)delta);
                memcpy(slot, &v, 4);
            }
        }
        off += blk->SizeOfBlock;
    }
    return 0;
}

/* ---- UTF-8 path → wchar_t (Android: wchar_t is 4 bytes) ---- */
static void utf8_to_wchar(const char *src, wchar_t *dst, size_t n)
{
    /* Use mbstowcs with C locale — good enough for ASCII paths */
    mbstowcs(dst, src, n);
}

/* ---- Main PE loader ---- */
int pe_load64(const char *exe_path_utf8)
{
    /* 1. Read the whole file (POSIX open, fallback to SDL_RWops for APK assets) */
    uint8_t *raw = NULL;
    size_t fsz = 0;
    int fd = open(exe_path_utf8, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        fstat(fd, &st);
        fsz = (size_t)st.st_size;
        PE_LOGI("[pe64] opened %s (size=%zu)", exe_path_utf8, fsz);
        if (fsz < 256) {
            PE_LOGE("[pe64] file too small: %zu bytes", fsz);
            close(fd); return -1;
        }
        raw = (uint8_t *)malloc(fsz);
        if (!raw) {
            PE_LOGE("[pe64] malloc(%zu) failed", fsz);
            close(fd); return -1;
        }
        size_t got = 0;
        while (got < fsz) {
            ssize_t n = read(fd, raw + got, fsz - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        close(fd);
        if (got != fsz) {
            PE_LOGE("[pe64] short read: %zu/%zu (%s)", got, fsz, strerror(errno));
            free(raw); return -1;
        }
    } else {
        PE_LOGI("[pe64] open(%s) failed (%s), trying SDL_RWFromFile...",
                exe_path_utf8, strerror(errno));
        SDL_RWops *rw = SDL_RWFromFile(exe_path_utf8, "rb");
        if (!rw) {
            PE_LOGE("[pe64] SDL_RWFromFile(%s) failed: %s", exe_path_utf8, SDL_GetError());
            return -1;
        }
        Sint64 rsz = SDL_RWsize(rw);
        if (rsz <= 0) {
            PE_LOGE("[pe64] SDL_RWsize=%lld", (long long)rsz);
            SDL_RWclose(rw); return -1;
        }
        fsz = (size_t)rsz;
        raw = (uint8_t *)malloc(fsz);
        if (!raw || SDL_RWread(rw, raw, 1, fsz) != fsz) {
            PE_LOGE("[pe64] SDL_RWread failed");
            SDL_RWclose(rw); free(raw); return -1;
        }
        SDL_RWclose(rw);
    }

    /* 2. Parse headers */
    const DOS_HDR *dos = (const DOS_HDR *)raw;
    if (dos->e_magic != DOS_SIG) {
        PE_LOGE("[pe64] bad DOS signature: 0x%04x", dos->e_magic);
        free(raw); return -1;
    }
    if (dos->e_lfanew < 0 || (size_t)dos->e_lfanew + sizeof(NT_HDR64) > fsz) {
        PE_LOGE("[pe64] bad e_lfanew: %d", dos->e_lfanew);
        free(raw); return -1;
    }
    const NT_HDR64 *nt = (const NT_HDR64 *)(raw + dos->e_lfanew);
    if (nt->Signature != NT_SIG || nt->OptionalHeader.Magic != OPT64_MAG) {
        PE_LOGE("[pe64] not a PE32+ image (sig=0x%08x magic=0x%04x)",
                nt->Signature, nt->OptionalHeader.Magic);
        free(raw); return -1;
    }

    uint64_t pref_base  = nt->OptionalHeader.ImageBase;
    uint64_t soi        = nt->OptionalHeader.SizeOfImage;
    uint32_t entry_rva  = nt->OptionalHeader.AddressOfEntryPoint;

    /* 3. Map memory — try preferred base first, fall back to anywhere.
     * Note: lifted code runs as native AArch64 C, so guest pages never need
     * PROT_EXEC (avoids Android W^X / SELinux restrictions). */
    void *mem = mmap((void *)(uintptr_t)pref_base, (size_t)soi,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED || (uint64_t)(uintptr_t)mem != pref_base) {
        if (mem != MAP_FAILED) munmap(mem, (size_t)soi);
        fprintf(stderr, "[pe64] preferred base %#llx unavailable, relocating...\n",
                (unsigned long long)pref_base);
        mem = mmap(NULL, (size_t)soi,
                   PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (mem == MAP_FAILED) {
        PE_LOGE("[pe64] mmap(%llu) failed: %s",
                (unsigned long long)soi, strerror(errno));
        free(raw); return -1;
    }

    uint64_t live_base = (uint64_t)(uintptr_t)mem;

    /* 4. Copy headers + sections */
    memcpy(mem, raw, nt->OptionalHeader.SizeOfHeaders);
    const SEC_HDR *sec = (const SEC_HDR *)((const uint8_t *)&nt->OptionalHeader +
                                           nt->FileHeader.SizeOfOptionalHeader);
    uint16_t nsec = nt->FileHeader.NumberOfSections;
    for (uint16_t i = 0; i < nsec; i++) {
        if (sec[i].SizeOfRawData && sec[i].PointerToRawData) {
            uint32_t csz = sec[i].SizeOfRawData;
            if (sec[i].VirtualAddress + csz > soi)
                csz = (uint32_t)(soi - sec[i].VirtualAddress);
            memcpy((uint8_t *)mem + sec[i].VirtualAddress,
                   raw + sec[i].PointerToRawData, csz);
        }
    }

    /* 5. Fill guest_image_t */
    g_guest.image_base    = pref_base;
    g_guest.live_base     = live_base;
    g_guest.size_of_image = soi;
    g_guest.entry_point   = live_base + entry_rva;
    g_guest.pdata_rva     = nt->OptionalHeader.DataDirectory[EXC_DIR].VirtualAddress;
    g_guest.pdata_size    = nt->OptionalHeader.DataDirectory[EXC_DIR].Size;
    g_guest.rsrc_handle   = NULL;

    snprintf(g_guest.exe_path_a, sizeof(g_guest.exe_path_a), "%s", exe_path_utf8);
    utf8_to_wchar(exe_path_utf8, g_guest.exe_path_w,
                  sizeof(g_guest.exe_path_w) / sizeof(wchar_t));

    /* exe_dir = dirname of exe_path */
    snprintf((char*)g_guest.exe_dir_w, sizeof(g_guest.exe_dir_w), "%s", exe_path_utf8);
    /* Reuse as a char buffer to find the last separator, then widen */
    char dir_tmp[512];
    snprintf(dir_tmp, sizeof(dir_tmp), "%s", exe_path_utf8);
    char *sl = strrchr(dir_tmp, '/');
    if (!sl) sl = strrchr(dir_tmp, '\\');
    if (sl) *sl = '\0';
    utf8_to_wchar(dir_tmp, g_guest.exe_dir_w,
                  sizeof(g_guest.exe_dir_w) / sizeof(wchar_t));

    g_image_delta    = (int64_t)(live_base - pref_base);
    es3_eh_image_base = live_base;

    /* 6. Relocations */
    if (g_image_delta != 0) {
        const DATA_DIR *rel = &nt->OptionalHeader.DataDirectory[REL_DIR];
        apply_relocations(live_base, pref_base, rel->VirtualAddress, rel->Size);
    }

    /* 7. Bind IAT to HLE sentinels (HLE_SENTINEL(i)).
     * dispatch64_posix.c routes [HLE_BASE .. HLE_BASE + HLE_COUNT*HLE_STRIDE)
     * to hle64_call(c, target). Any unimplemented import aborts cleanly with
     * its exact DLL!Name when first reached at runtime.
     */
    for (uint32_t i = 0; i < HLE_COUNT; i++) {
        const hle_import_t *imp = &recomp_imports[i];
        uint64_t sentinel = HLE_SENTINEL(i);
        uint64_t slot_va  = live_base + (imp->slot - pref_base);
        *(uint64_t *)(uintptr_t)slot_va = sentinel;
        register_import_name(sentinel, imp->dll, imp->name);
    }

    free(raw);
    PE_LOGI("[pe64] mapped %s at %#llx (delta=%lld, size=%#llx, entry=%#llx, iat_slots=%u)",
            exe_path_utf8,
            (unsigned long long)live_base,
            (long long)g_image_delta,
            (unsigned long long)soi,
            (unsigned long long)g_guest.entry_point,
            (unsigned)HLE_COUNT);
    return 0;
}
