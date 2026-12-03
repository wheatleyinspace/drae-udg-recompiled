cmake_minimum_required(VERSION 3.22)
project(pcrecomp_android C CXX)

set(CMAKE_C_STANDARD 17)

# ---------------------------------------------------------------------------
# Paths — set via environment (build_android.sh exports these) or pass with
# -DPCRECOMP_SRC=... -DGAME_SRC=... on the cmake command line.
# ---------------------------------------------------------------------------
set(PCRECOMP_SRC "$ENV{PCRECOMP_SRC}" CACHE PATH "pcrecomp root")
if(NOT PCRECOMP_SRC)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/pcrecomp/runtime/recomp64_cpu")
        set(PCRECOMP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/pcrecomp")
    else()
        include(FetchContent)
        FetchContent_Declare(pcrecomp
            GIT_REPOSITORY https://github.com/sp00nznet/pcrecomp.git
            GIT_TAG        main
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(pcrecomp)
        set(PCRECOMP_SRC "${pcrecomp_SOURCE_DIR}")
    endif()
endif()
set(GAME_SRC     "$ENV{GAME_SRC}"     CACHE PATH "out_game/src directory")
set(SDL2_DIR     "${CMAKE_CURRENT_SOURCE_DIR}/SDL" CACHE PATH "SDL2 source staged here by build_android.sh")

# ---------------------------------------------------------------------------
# SDL2: build it from source (staged into android/app/jni/SDL by the build script)
# ---------------------------------------------------------------------------
add_subdirectory(${SDL2_DIR} ${CMAKE_CURRENT_BINARY_DIR}/SDL-build)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/adrenotools/CMakeLists.txt")
    set(ADRENOTOOLS_INC "${CMAKE_CURRENT_SOURCE_DIR}/adrenotools/include")
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/adrenotools ${CMAKE_CURRENT_BINARY_DIR}/adrenotools-build)
else()
    include(FetchContent)
    FetchContent_Declare(adrenotools
        GIT_REPOSITORY https://github.com/bylaws/libadrenotools.git
        GIT_TAG        master
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(adrenotools)
    set(ADRENOTOOLS_INC "${adrenotools_SOURCE_DIR}/include")
endif()

# ---------------------------------------------------------------------------
# Generated recomp sources: the big recomp_funcs_*.c files
# ---------------------------------------------------------------------------
file(GLOB GEN_FUNC_SRCS  CONFIGURE_DEPENDS "${PCRECOMP_SRC}/build/gen/recomp_funcs_*.c")
file(GLOB EXTRA_SRCS     CONFIGURE_DEPENDS "${GAME_SRC}/recomp_extra.c")

# ---------------------------------------------------------------------------
# Shared library loaded by SDLActivity
# ---------------------------------------------------------------------------
add_library(main SHARED

    # --- Android entry point (SDL_main) ---
    ${GAME_SRC}/main_android.c

    # --- PE loader (POSIX/mmap version, no Win32 API) ---
    ${GAME_SRC}/pe_loader64_posix.c

    # --- Dispatch (POSIX: __thread instead of __declspec(thread)) ---
    ${GAME_SRC}/dispatch64_posix.c

    # --- Win64 HLE import dispatcher ---
    ${GAME_SRC}/hle64.c

    # --- Win64 wrappers (POSIX: mmap instead of VirtualAlloc) ---
    ${GAME_SRC}/win64_wrappers_posix.c

    # --- Game-specific overrides (uses host64_posix.h via -DUSE_POSIX_HOST) ---
    ${GAME_SRC}/overrides64.c

    # --- C++ exception handling (portable, no Windows SEH) ---
    ${PCRECOMP_SRC}/runtime/recomp64_cpu/eh64.c

    # --- Generated dispatch table ---
    ${PCRECOMP_SRC}/build/gen/recomp_dispatch.c
    ${PCRECOMP_SRC}/build/gen/recomp_imports.c

    # --- Extra lifted functions (switch arms, thunks) ---
    ${EXTRA_SRCS}

    # --- Generated function bodies (the bulk of the work) ---
    ${GEN_FUNC_SRCS}
)

# ---------------------------------------------------------------------------
# Include paths
# ---------------------------------------------------------------------------
target_include_directories(main PRIVATE
    ${GAME_SRC}                                   # host64_posix.h, host_config_android.h, win32_android.h
    ${PCRECOMP_SRC}/build/gen                     # recomp_dispatch.h, recomp_funcs.h
    ${PCRECOMP_SRC}/runtime/recomp64_cpu          # cpu64.h, eh64.h
    ${SDL2_DIR}/include                           # SDL.h
    ${ADRENOTOOLS_INC}
)

# ---------------------------------------------------------------------------
# Compile options
# ---------------------------------------------------------------------------

# All sources: use the POSIX host header instead of host64.h (which needs Windows.h)
# -include injects the header as if each .c file starts with #include "host64_posix.h"
target_compile_options(main PRIVATE
    -include ${GAME_SRC}/host64_posix.h
    -DUSE_HOST64_POSIX=1
    -fno-strict-aliasing
    # Silence common warnings from generated code (same as the Windows CMakeLists)
    -w
    # Android ARM64: no special arch flags needed; NDK defaults to armv8-a
)

# The huge generated recomp_funcs_*.c files: compile with -O2 to keep binary size
# manageable (clang's default -O0 produces enormous objects).
set_source_files_properties(${GEN_FUNC_SRCS} ${EXTRA_SRCS} PROPERTIES
    COMPILE_OPTIONS "-O2;-fno-strict-aliasing"
)

# overrides64.c and win64_wrappers_posix.c include host64_posix.h which
# already pulls in win32_android.h — the -include above handles it.

# ---------------------------------------------------------------------------
# DXVK Native bridge (compiled without -include host64_posix.h to avoid Win32 typedef clashes)
# ---------------------------------------------------------------------------
set(DXVK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/dxvk)

add_library(dxvk_d3d11 SHARED IMPORTED)
set_target_properties(dxvk_d3d11 PROPERTIES
    IMPORTED_LOCATION ${DXVK_DIR}/lib/${ANDROID_ABI}/libdxvk_d3d11.so
)

add_library(dxvk_dxgi SHARED IMPORTED)
set_target_properties(dxvk_dxgi PROPERTIES
    IMPORTED_LOCATION ${DXVK_DIR}/lib/${ANDROID_ABI}/libdxvk_dxgi.so
)

add_library(dxvk_bridge STATIC ${GAME_SRC}/dxvk_bridge.cpp)
target_include_directories(dxvk_bridge PRIVATE
    ${DXVK_DIR}/include/dxvk
    ${PCRECOMP_SRC}/runtime/recomp64_cpu
    ${SDL2_DIR}/include
    ${GAME_SRC}
)
target_compile_options(dxvk_bridge PRIVATE -std=c++17 -O2 -DDXVK_NATIVE=1)

# ---------------------------------------------------------------------------
# Link
# ---------------------------------------------------------------------------
target_link_libraries(main PRIVATE
    dxvk_bridge
    dxvk_d3d11
    dxvk_dxgi
    adrenotools
    SDL2            # SDL2 built from source above
    android         # Android NDK: ANativeActivity, AAsset*, etc.
    log             # __android_log_print
    # No kernel32/user32/winmm — those are HLE-implemented
)
