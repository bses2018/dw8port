#!/usr/bin/env bash
# Builds ucport_dlss.dll (gpu/dlss_bridge: the only code that uses the NVIDIA DLSS SDK) with MSVC
# into out/. NVIDIA's runtime (nvngx_dlss.dll, nvngx_dlssg.dll) is NOT copied anywhere: players
# download it from NVIDIA through the launcher (Game folder > Port > Install DLSS from NVIDIA).
#
# Needs Visual Studio 2022 (Build Tools) and NVIDIA's DLSS SDK, by default in refs/DLSS:
#   git clone --depth 1 --branch v310.9.16 https://github.com/NVIDIA/DLSS.git refs/DLSS
#   bash packaging/windows/build_dlss.sh            (or DLSS_SDK_ROOT=<checkout> bash ...)
# Using the SDK means accepting NVIDIA's license (refs/DLSS/LICENSE.txt).
# Run it from Git Bash with MSYS2's cmake (CMAKE_EXE=/c/msys64/clang64/bin/cmake.exe): MSBuild
# fails inside an MSYS2 shell, whose temp folder settings it cannot use.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
sdk=${DLSS_SDK_ROOT:-refs/DLSS}
[[ -f $sdk/include/nvsdk_ngx_vk.h ]] || { echo "No DLSS SDK in $sdk (see the comment at the top of this script)" >&2; exit 1; }
cmake=${CMAKE_EXE:-cmake}
msys2_root=${MSYS2_ROOT:-/c/msys64}
# Only the Vulkan headers: MSYS2's C headers must not reach MSVC.
rm -rf out/vkinclude && mkdir -p out/vkinclude
cp -r "$msys2_root/clang64/include/vulkan" "$msys2_root/clang64/include/vk_video" out/vkinclude/
"$cmake" -S gpu/dlss_bridge -B out/dlss-bridge -G "Visual Studio 17 2022" -A x64 \
    -DDLSS_SDK_ROOT="$(cygpath -m "$sdk")" -DVULKAN_INCLUDE="$(cygpath -m "$PWD/out/vkinclude")"
"$cmake" --build out/dlss-bridge --config Release
cp out/dlss-bridge/Release/ucport_dlss.dll out/
echo "DLSS bridge ready: out/ucport_dlss.dll"
