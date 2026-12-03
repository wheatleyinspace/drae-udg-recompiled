#!/bin/bash
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq meson ninja-build glslang-tools pkg-config git

NDK_TC=/opt/android-sdk-linux/ndk/27.2.12479018/toolchains/llvm/prebuilt/linux-x86_64
API=29

mkdir -p /tmp/pkgconfig
SDL2_LIBDIR=/src/android/app/build/intermediates/merged_native_libs/debug/mergeDebugNativeLibs/out/lib/arm64-v8a
cat > /tmp/pkgconfig/sdl2.pc <<EOF
prefix=/opt/SDL2-2.32.10
includedir=\${prefix}/include
libdir=${SDL2_LIBDIR}

Name: sdl2
Description: Simple DirectMedia Layer
Version: 2.32.10
Libs: -L\${libdir} -lSDL2
Cflags: -I\${includedir}
EOF
export PKG_CONFIG_PATH=/tmp/pkgconfig
export PKG_CONFIG_LIBDIR=/tmp/pkgconfig

cat > /tmp/android-arm64.txt <<EOF
[binaries]
c = '${NDK_TC}/bin/aarch64-linux-android${API}-clang'
cpp = '${NDK_TC}/bin/aarch64-linux-android${API}-clang++'
ar = '${NDK_TC}/bin/llvm-ar'
strip = '${NDK_TC}/bin/llvm-strip'
pkgconfig = 'pkg-config'

[built-in options]
c_args = ['-fPIC']
cpp_args = ['-fPIC', '-Wno-error']
c_link_args = ['-static-libstdc++']
cpp_link_args = ['-static-libstdc++', '-ldl', '-llog', '-landroid']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

if [ ! -d /tmp/dxvk/.git ]; then
    git clone --recursive --depth 1 --branch v2.5.3 https://github.com/doitsujin/dxvk.git /tmp/dxvk
fi

cd /tmp/dxvk
# Patch DXVK Native SDL2 WSI for Android:
# 1. Android packages libSDL2.so (not libSDL2-2.0.so.0)
sed -i 's/libSDL2-2\.0\.so\.0/libSDL2.so/g' src/wsi/sdl2/wsi_platform_sdl2.cpp
# 2. Default to SDL2 WSI if DXVK_WSI_DRIVER is unset (since libdxvk_dxgi.so loads before SDL_main)
python3 -c '
p = "src/wsi/wsi_platform.cpp"
s = open(p).read()
s = s.replace("DXVK_WSI_DRIVER environment variable unset", "Defaulting DXVK_WSI_DRIVER to SDL2")
s = s.replace("if (wsiDriver.empty()) {\n      Logger::warn", "if (wsiDriver.empty()) {\n      wsiDriver = \"SDL2\";\n    }\n    if (false) {\n      Logger::warn")
open(p, "w").write(s)

import re
p2 = "src/d3d11/d3d11_device.cpp"
s2 = open(p2).read()
s2 = re.sub(r"(enabled\.([a-zA-Z0-9_.]+))\s*=\s*VK_TRUE;", r"\1 = supported.\2;", s2)
open(p2, "w").write(s2)

# 3. Make VK_EXT_robustness2 optional for mobile GPUs (Mali-G720)
p3 = "src/dxvk/dxvk_extensions.h"
s3 = open(p3).read()
s3 = s3.replace("VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,                       DxvkExtMode::Required", "VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,                       DxvkExtMode::Optional")
open(p3, "w").write(s3)

p4 = "src/dxvk/dxvk_adapter.cpp"
s4 = open(p4).read()
s4 = s4.replace("enabledFeatures.extRobustness2.robustBufferAccess2 = VK_TRUE;", "enabledFeatures.extRobustness2.robustBufferAccess2 = m_deviceFeatures.extRobustness2.robustBufferAccess2;")
s4 = s4.replace("enabledFeatures.extRobustness2.nullDescriptor = VK_TRUE;", "enabledFeatures.extRobustness2.nullDescriptor = m_deviceFeatures.extRobustness2.nullDescriptor;")
open(p4, "w").write(s4)

# 4. Avoid VK_NULL_HANDLE in VkWriteDescriptorSet when nullDescriptor is unsupported (Mali-G720)
p5 = "src/dxvk/dxvk_swapchain_blitter.cpp"
s5 = open(p5).read()
s5 = s5.replace(
    "    if (m_gammaView) {\n      gammaDescriptor.imageView = m_gammaView->handle();\n      gammaDescriptor.imageLayout = m_gammaView->image()->info().layout;\n    }",
    "    if (m_gammaView) {\n      gammaDescriptor.imageView = m_gammaView->handle();\n      gammaDescriptor.imageLayout = m_gammaView->image()->info().layout;\n    } else {\n      gammaDescriptor = imageDescriptor;\n    }"
)
open(p5, "w").write(s5)

p6 = "src/dxvk/dxvk_context.cpp"
s6 = open(p6).read()
s6 = s6.replace("descriptorInfo.buffer.buffer = VK_NULL_HANDLE;", "descriptorInfo.buffer.buffer = m_common->dummyResources().bufferHandle();")
s6 = s6.replace("buffers[i] = VK_NULL_HANDLE;", "buffers[i] = m_common->dummyResources().bufferHandle();")
open(p6, "w").write(s6)

# 5. Do not recreate swapchain on VK_SUBOPTIMAL_KHR (Android preTransform causes suboptimal every frame -> 20fps lag)
p7 = "src/d3d11/d3d11_swapchain.cpp"
s7 = open(p7).read()
s7 = s7.replace("while (status != VK_SUCCESS) {", "while (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) {")
s7 = s7.replace("if (status != VK_SUCCESS)\n      RecreateSwapChain();", "if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)\n      RecreateSwapChain();")
open(p7, "w").write(s7)

# 6. Support custom libvulkan.so handle via DXVK_VK_HANDLE (for libadrenotools / Turnip on Adreno)
p8 = "src/vulkan/vulkan_loader.cpp"
s8 = open(p8).read()
s8 = s8.replace(
    "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {",
    """  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {
    if (const char* h = ::getenv("DXVK_VK_HANDLE")) {
      HMODULE library = reinterpret_cast<HMODULE>(std::strtoull(h, nullptr, 16));
      if (library) {
        auto proc = GetProcAddress(library, "vkGetInstanceProcAddr");
        if (proc) {
          Logger::info(str::format("Vulkan: Found vkGetInstanceProcAddr in DXVK_VK_HANDLE @ 0x", std::hex, reinterpret_cast<uintptr_t>(proc)));
          return std::make_pair(nullptr, reinterpret_cast<PFN_vkGetInstanceProcAddr>(proc));
        }
      }
    }"""
)
open(p8, "w").write(s8)
'
rm -rf /tmp/dxvk-build /tmp/dxvk-out
meson setup /tmp/dxvk-build \
    --cross-file /tmp/android-arm64.txt \
    --buildtype release \
    --prefix /tmp/dxvk-out \
    -Denable_d3d8=false \
    -Denable_d3d9=false \
    -Denable_d3d10=false \
    -Denable_d3d11=true \
    -Denable_dxgi=true \
    -Ddxvk_native_wsi=sdl2

ninja -C /tmp/dxvk-build -j"$(nproc)"
ninja -C /tmp/dxvk-build install

OUT=/src/android/app/jni/dxvk
mkdir -p "$OUT/lib/arm64-v8a" "$OUT/include"
cp -r /tmp/dxvk-out/include/* "$OUT/include/"
cp /tmp/dxvk-out/lib/*.so "$OUT/lib/arm64-v8a/" 2>/dev/null || cp /tmp/dxvk-out/lib/aarch64-linux-android/*.so "$OUT/lib/arm64-v8a/" 2>/dev/null || find /tmp/dxvk-out -name "*.so" -exec cp {} "$OUT/lib/arm64-v8a/" \;
ls -la "$OUT/lib/arm64-v8a"
