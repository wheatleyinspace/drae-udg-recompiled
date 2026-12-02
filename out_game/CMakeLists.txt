cmake_minimum_required(VERSION 3.20)
project(udg_recomp VERSION 0.1.0 LANGUAGES C ASM_MASM)

set(CMAKE_C_STANDARD 17)

if(NOT MSVC)
    message(FATAL_ERROR "This host targets MSVC x64 (uses MASM bridge64.asm and Win64 ABI).")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "udg_recomp is a 64-bit target! Configure with -A x64 (or x64 vcvars).")
endif()

set(PCRECOMP "$ENV{PCRECOMP_SRC}" CACHE PATH "pcrecomp root")
if(NOT PCRECOMP)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/pcrecomp/runtime/recomp64_cpu")
        set(PCRECOMP "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/pcrecomp")
    else()
        include(FetchContent)
        FetchContent_Declare(pcrecomp
            GIT_REPOSITORY https://github.com/sp00nznet/pcrecomp.git
            GIT_TAG        main
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(pcrecomp)
        set(PCRECOMP "${pcrecomp_SOURCE_DIR}")
    endif()
endif()

# Place host EXE away from guest ImageBase (0x140000000) so VirtualAlloc at
# 0x140000000 succeeds with g_image_delta == 0.
add_link_options(/BASE:0x180000000 /DYNAMICBASE:NO /FIXED:NO /STACK:8388608)

add_compile_options($<$<COMPILE_LANGUAGE:C>:/W2> $<$<COMPILE_LANGUAGE:C>:/wd4996> $<$<COMPILE_LANGUAGE:C>:/wd4244> $<$<COMPILE_LANGUAGE:C>:/wd4146> $<$<COMPILE_LANGUAGE:C>:/wd4102> $<$<COMPILE_LANGUAGE:C>:/wd4101> $<$<COMPILE_LANGUAGE:C>:/wd4267> $<$<COMPILE_LANGUAGE:C>:/wd4018>)

add_executable(udg_recomp
    src/main.c
    src/pe_loader64.c
    src/dispatch64.c
    src/win64_wrappers.c
    src/overrides64.c
    src/bridge64.asm
    "${PCRECOMP}/runtime/recomp64_cpu/eh64.c"
    "${PCRECOMP}/build/gen/recomp_dispatch.c"
    "${PCRECOMP}/build/gen/recomp_imports.c"
)

file(GLOB GEN_OPT_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/opt_gen/*.c")
if(NOT GEN_OPT_SRCS)
    message(FATAL_ERROR "Run gen_opt_sources.py before configuring CMake (missing ${CMAKE_CURRENT_BINARY_DIR}/opt_gen/*.c)")
endif()
target_sources(udg_recomp PRIVATE ${GEN_OPT_SRCS})
set_source_files_properties(${GEN_OPT_SRCS} PROPERTIES COMPILE_OPTIONS "/w;/FI${CMAKE_CURRENT_SOURCE_DIR}/src/host_config.h")

target_include_directories(udg_recomp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${PCRECOMP}/build/gen"
    "${PCRECOMP}/runtime/recomp64_cpu"
)

target_link_libraries(udg_recomp PRIVATE
    kernel32
    user32
    gdi32
    shell32
    ole32
    oleaut32
    winmm
    dbghelp
)
