#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

guest_image_t g_guest;
int64_t g_image_delta = 0;
extern uint64_t es3_eh_image_base;

#define MAX_IMP_MAP 512
static struct {
    uint64_t addr;
    char label[128];
} g_imp_map[MAX_IMP_MAP];
static int g_imp_map_n = 0;

void register_import_name(uint64_t addr, const char *dll, const char *name)
{
    if (!addr || g_imp_map_n >= MAX_IMP_MAP) return;
    g_imp_map[g_imp_map_n].addr = addr;
    snprintf(g_imp_map[g_imp_map_n].label, sizeof(g_imp_map[0].label), "%s!%s", dll, name);
    g_imp_map_n++;
}

const char *lookup_import_name(uint64_t addr)
{
    for (int i = 0; i < g_imp_map_n; i++) {
        if (g_imp_map[i].addr == addr)
            return g_imp_map[i].label;
    }
    return NULL;
}

static HMODULE load_guest_dll(const char *dll)
{
    if (!g_allow_local_dinput8 && _stricmp(dll, "DINPUT8.dll") == 0) {
        wchar_t sysdir[MAX_PATH], path[MAX_PATH];
        GetSystemDirectoryW(sysdir, MAX_PATH);
        swprintf(path, MAX_PATH, L"%ls\\dinput8.dll", sysdir);
        HMODULE h = LoadLibraryW(path);
        if (h) {
            fprintf(stderr, "[pe64] loaded System32 dinput8.dll (skipped local mod proxy)\n");
            return h;
        }
    }

    /* Try game directory first (e.g. steam_api64.dll) */
    wchar_t wdll[MAX_PATH], full[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, dll, -1, wdll, MAX_PATH);
    swprintf(full, MAX_PATH, L"%ls\\%ls", g_guest.exe_dir_w, wdll);
    if (GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES) {
        HMODULE h = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) return h;
    }

    return LoadLibraryA(dll);
}

static int apply_relocations(uint64_t live_base, uint64_t image_base,
                             uint32_t reloc_rva, uint32_t reloc_sz)
{
    int64_t delta = (int64_t)(live_base - image_base);
    if (delta == 0 || !reloc_rva || !reloc_sz) return 0;

    uint32_t off = 0;
    while (off + 8 <= reloc_sz) {
        const IMAGE_BASE_RELOCATION *blk =
            (const IMAGE_BASE_RELOCATION *)(uintptr_t)(live_base + reloc_rva + off);
        if (blk->SizeOfBlock < 8) break;
        uint32_t cnt = (blk->SizeOfBlock - 8) / 2;
        const uint16_t *entries = (const uint16_t *)(blk + 1);
        for (uint32_t i = 0; i < cnt; i++) {
            uint16_t e = entries[i];
            uint16_t type = e >> 12;
            uint16_t rva_off = e & 0x0FFFu;
            uint8_t *slot = (uint8_t *)(uintptr_t)(live_base + blk->VirtualAddress + rva_off);
            if (type == IMAGE_REL_BASED_DIR64) {
                uint64_t v;
                memcpy(&v, slot, 8);
                v = (uint64_t)((int64_t)v + delta);
                memcpy(slot, &v, 8);
            } else if (type == IMAGE_REL_BASED_HIGHLOW) {
                uint32_t v;
                memcpy(&v, slot, 4);
                v = (uint32_t)((int32_t)v + (int32_t)delta);
                memcpy(slot, &v, 4);
            }
        }
        off += blk->SizeOfBlock;
    }
    return 0;
}

int pe_load64(const wchar_t *exe_path)
{
    HANDLE hf = CreateFileW(exe_path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[pe64] failed to open %ls (err=%lu)\n", exe_path, GetLastError());
        return -1;
    }

    LARGE_INTEGER fsz;
    GetFileSizeEx(hf, &fsz);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz.QuadPart);
    DWORD rd = 0;
    if (!raw || !ReadFile(hf, raw, (DWORD)fsz.QuadPart, &rd, NULL) || rd != (DWORD)fsz.QuadPart) {
        fprintf(stderr, "[pe64] failed to read PE file\n");
        CloseHandle(hf);
        free(raw);
        return -1;
    }
    CloseHandle(hf);

    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)raw;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        fprintf(stderr, "[pe64] bad DOS signature\n");
        free(raw);
        return -1;
    }
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(raw + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        fprintf(stderr, "[pe64] not a PE32+ image\n");
        free(raw);
        return -1;
    }

    uint64_t pref_base = nt->OptionalHeader.ImageBase;
    uint64_t soi = nt->OptionalHeader.SizeOfImage;
    uint32_t entry_rva = nt->OptionalHeader.AddressOfEntryPoint;

    void *mem = VirtualAlloc((void *)(uintptr_t)pref_base, (SIZE_T)soi,
                             MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        fprintf(stderr, "[pe64] VirtualAlloc at %#llx failed (err=%lu), relocating...\n",
                (unsigned long long)pref_base, GetLastError());
        mem = VirtualAlloc(NULL, (SIZE_T)soi, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (!mem) {
        fprintf(stderr, "[pe64] VirtualAlloc(%llu) failed completely (err=%lu)\n",
                (unsigned long long)soi, GetLastError());
        free(raw);
        return -1;
    }

    uint64_t live_base = (uint64_t)(uintptr_t)mem;
    memcpy(mem, raw, nt->OptionalHeader.SizeOfHeaders);

    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (sec[i].SizeOfRawData && sec[i].PointerToRawData) {
            uint32_t copy_sz = sec[i].SizeOfRawData;
            if (sec[i].VirtualAddress + copy_sz > soi)
                copy_sz = (uint32_t)(soi - sec[i].VirtualAddress);
            memcpy((uint8_t *)mem + sec[i].VirtualAddress,
                   raw + sec[i].PointerToRawData, copy_sz);
        }
    }

    g_guest.image_base = pref_base;
    g_guest.live_base = live_base;
    g_guest.size_of_image = soi;
    g_guest.entry_point = live_base + entry_rva;
    g_guest.pdata_rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress;
    g_guest.pdata_size = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size;

    GetFullPathNameW(exe_path, MAX_PATH, g_guest.exe_path_w, NULL);
    WideCharToMultiByte(CP_ACP, 0, g_guest.exe_path_w, -1, g_guest.exe_path_a, MAX_PATH, NULL, NULL);
    wcscpy(g_guest.exe_dir_w, g_guest.exe_path_w);
    wchar_t *slash = wcsrchr(g_guest.exe_dir_w, L'\\');
    if (!slash) slash = wcsrchr(g_guest.exe_dir_w, L'/');
    if (slash) *slash = L'\0';

    g_image_delta = (int64_t)(live_base - pref_base);
    es3_eh_image_base = live_base;

    if (g_image_delta != 0) {
        const IMAGE_DATA_DIRECTORY *rel = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        apply_relocations(live_base, pref_base, rel->VirtualAddress, rel->Size);
    }

    g_guest.rsrc_hmodule = LoadLibraryExW(
        g_guest.exe_path_w, NULL,
        LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!g_guest.rsrc_hmodule) {
        fprintf(stderr, "[pe64] warning: could not load .rsrc datafile handle (err=%lu)\n",
                GetLastError());
    }

    /* Resolve IAT */
    int resolved = 0, failed = 0;
    const char *last_dll = NULL;
    HMODULE h_dll = NULL;
    for (uint32_t i = 0; i < HLE_COUNT; i++) {
        const hle_import_t *imp = &recomp_imports[i];
        if (!last_dll || _stricmp(last_dll, imp->dll) != 0) {
            last_dll = imp->dll;
            h_dll = load_guest_dll(imp->dll);
            if (!h_dll) {
                fprintf(stderr, "[pe64] failed to load DLL %s (err=%lu)\n",
                        imp->dll, GetLastError());
            }
        }
        void *real_fn = NULL;
        if (h_dll) {
            if (imp->name[0] == '#') {
                uintptr_t ord = (uintptr_t)atoi(imp->name + 1);
                real_fn = (void *)GetProcAddress(h_dll, (LPCSTR)ord);
            } else {
                real_fn = (void *)GetProcAddress(h_dll, imp->name);
            }
        }
        void *fn = resolve_import_wrapper(imp->dll, imp->name, real_fn);
        if (!fn) {
            fprintf(stderr, "[pe64] UNRESOLVED import %s!%s\n", imp->dll, imp->name);
            failed++;
        } else {
            resolved++;
            register_import_name((uint64_t)(uintptr_t)fn, imp->dll, imp->name);
        }
        uint64_t slot_va = live_base + (imp->slot - pref_base);
        *(uint64_t *)(uintptr_t)slot_va = (uint64_t)(uintptr_t)fn;
    }

    free(raw);
    fprintf(stderr, "[pe64] mapped %ls at %#llx (delta=%lld, size=%#llx, entry=%#llx, imports=%d/%d)\n",
            g_guest.exe_path_w,
            (unsigned long long)live_base,
            (long long)g_image_delta,
            (unsigned long long)soi,
            (unsigned long long)g_guest.entry_point,
            resolved, resolved + failed);
    return failed ? -1 : 0;
}
