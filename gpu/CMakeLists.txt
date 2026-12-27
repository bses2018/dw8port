# ucport GPU library: shadPS4 video core + shader recompiler + Gnm/VideoOut
# drivers, adapted to the native_probe runtime through shims in shim/.
cmake_minimum_required(VERSION 3.24)
project(ucgpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Newer MSYS2 libc++ no longer includes these transitively, and the third-party sources
# (FidelityFX, sirit, ...) rely on it: _countof, swprintf_s, std::abort, log2, placement new.
if(WIN32)
    string(APPEND CMAKE_CXX_FLAGS " -include cstdlib -include cwchar -include cmath -include new -include cstring -include cstdint")
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Frame pointers keep the loader's thread dumps (watchdog, SIGUSR2 sampling) walkable.
add_compile_options(-fno-omit-frame-pointer)
# Source paths in the binaries (assert messages, debug info) relative to the checkout: a build
# does not carry the folder names of the machine it was made on.
get_filename_component(UC_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
add_compile_options("-ffile-prefix-map=${UC_REPO_ROOT}/=")

# ucport: link-time optimization (UC_LTO, default on) and profile-guided optimization
# (UC_PGO: off, generate = instrumented build writing into UC_PGO_DIR, use = build with that
# profile). Covers ucgpu and the static libraries linked into it. No -march: the same build
# runs on the Steam Deck.
option(UC_LTO "Link-time optimization of ucgpu" ON)
set(UC_PGO "off" CACHE STRING "Profile-guided optimization: off, generate, use")
set(UC_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pgo" CACHE PATH "Profile directory")
if (UC_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT uc_ipo_ok OUTPUT uc_ipo_error)
    if (uc_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO unavailable: ${uc_ipo_error}")
    endif()
endif()
if (UC_PGO STREQUAL "generate")
    # Atomic counters: the GPU, recording, preparation and copy threads run the same code.
    add_compile_options(-fprofile-generate=${UC_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${UC_PGO_DIR})
    add_compile_definitions(UC_PGO_GENERATE)
elseif (UC_PGO STREQUAL "use")
    # Partial training keeps unprofiled code optimized normally; counters from concurrent
    # threads can be slightly inconsistent (correction). Functions changed since the profile
    # (or built differently for it, ucgpu_init) are compiled without it.
    add_compile_options(-fprofile-use=${UC_PGO_DIR} -fprofile-partial-training
                        -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch)
endif()

find_package(Vulkan REQUIRED)
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
# ucport (Windows): MSYS2 has no magic_enum/miniz packages; the submodules are used instead.
find_package(magic_enum QUIET)
if (NOT magic_enum_FOUND)
    add_library(magic_enum INTERFACE)
    add_library(magic_enum::magic_enum ALIAS magic_enum)
    target_include_directories(magic_enum INTERFACE third_party/magic_enum/include
                                                    third_party/magic_enum/include/magic_enum)
endif()
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG QUIET)
if (NOT VulkanMemoryAllocator_FOUND)
    # MSYS2 ships the header (include/vma/vk_mem_alloc.h) without a CMake package.
    find_path(VMA_INCLUDE_DIR vk_mem_alloc.h PATH_SUFFIXES vma REQUIRED)
    add_library(VulkanMemoryAllocator INTERFACE)
    add_library(GPUOpen::VulkanMemoryAllocator ALIAS VulkanMemoryAllocator)
    target_include_directories(VulkanMemoryAllocator INTERFACE ${VMA_INCLUDE_DIR})
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
if (NOT WIN32)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz QUIET)
if (NOT miniz_FOUND)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    add_subdirectory(third_party/miniz EXCLUDE_FROM_ALL)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    add_library(miniz::miniz ALIAS miniz)
endif()
find_package(Zydis REQUIRED)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)

# ucport: FSR 3.1 temporal upscaling / frame generation, native Vulkan (MIT, FireBurn/FSR-Vulkan).
set(FFX_VK_PORTABLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FFX_VK_PORTABLE_BUILD_PROBE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/fsr-vulkan EXCLUDE_FROM_ALL)

# Host shaders -> headers (same scheme as shadPS4's host_shaders/CMakeLists.txt).
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/shadps4/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(SHADER_HEADERS "")
function(add_host_shader FILENAME SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/${FILENAME} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()
add_host_shader(color_to_ms_depth.frag color_to_ms_depth_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
add_host_shader(post_process.frag post_process_frag)
add_host_shader(camera_motion.comp camera_motion_comp)
add_host_shader(frame_gen_inputs.comp frame_gen_inputs_comp)
add_host_shader(frame_gen_ui.comp frame_gen_ui_comp)
add_host_shader(upscale_merge.comp upscale_merge_comp)
add_host_shader(upscale_reactive.comp upscale_reactive_comp)
add_host_shader(taa.comp taa_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_ldr_comp LDR_OUTPUT=1)
add_host_shader(fxaa.comp fxaa_comp)
# dw8port: HDR output (renderer_vulkan/vk_hdr.cpp)
add_host_shader(hdr_scene.comp hdr_scene_comp)
add_host_shader(hdr_scene.comp hdr_scene_1d_comp EXPOSURE_1D=1)
add_host_shader(hdr_compose.frag hdr_compose_frag)
add_host_shader(hdr_output.frag hdr_output_frag)
add_host_shader(buffer_multi_copy.comp buffer_multi_copy_comp)
add_host_shader(depth_resample.frag depth_resample_frag)
add_host_shader(depth_resample.frag depth_stencil_resample_frag HAS_STENCIL=1)
add_host_shader(depth_resample.frag depth_stencil_bits_frag STENCIL_BITS=1)
add_host_shader(camera_motion.comp camera_motion_debug_comp DEBUG_OVERLAY=1)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS shadps4/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS shadps4/shader_recompiler/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")
set(COMMON
    shadps4/common/decoder.cpp shadps4/common/error.cpp
    shadps4/common/io_file.cpp shadps4/common/native_clock.cpp shadps4/common/number_utils.cpp
    shadps4/common/path_util.cpp shadps4/common/rdtsc.cpp shadps4/common/spin_lock.cpp shadps4/common/recursive_lock.cpp
    shadps4/common/string_util.cpp shadps4/common/thread.cpp shadps4/common/signal_context.cpp
    shim/common/logging/log.cpp)
file(GLOB AVPLAYER CONFIGURE_DEPENDS shadps4/core/libraries/avplayer/*.cpp)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
file(GLOB SHIM_SOURCES CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp)
# Windows: a DLL cannot leave the runtime_* symbols for DynastyWarriors8.exe to resolve, so the
# library is static there and linked into the executable.
if (WIN32)
    set(UCGPU_KIND STATIC)
else()
    set(UCGPU_KIND SHARED)
endif()
add_library(ucgpu ${UCGPU_KIND} ${VIDEO_CORE} ${RECOMPILER} ${COMMON} ${SHIM_SOURCES}
    shadps4/core/libraries/gnmdriver/gnmdriver.cpp
    shadps4/core/libraries/videoout/driver.cpp shadps4/core/libraries/videoout/video_out.cpp
    shadps4/core/libraries/kernel/equeue.cpp ${AVPLAYER}
    shadps4/core/libraries/videodec/video_utils.cpp
    shadps4/core/libraries/videodec/videodec2.cpp shadps4/core/libraries/videodec/videodec2_impl.cpp)
add_dependencies(ucgpu host_shaders)
# ucport co-op: PS4 network and PSN libraries with the shadNet client, from shadp2p
# (github.com/Wozzardman/shadp2p, GPL-2.0), for private Bloodborne co-op servers.
find_package(Protobuf CONFIG REQUIRED)
set(SHADNET_PROTO_OUT "${CMAKE_CURRENT_BINARY_DIR}/shadnet_proto_gen")
file(MAKE_DIRECTORY "${SHADNET_PROTO_OUT}")
add_custom_command(
    OUTPUT "${SHADNET_PROTO_OUT}/shadnet.pb.cc" "${SHADNET_PROTO_OUT}/shadnet.pb.h"
    COMMAND protobuf::protoc "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/shadps4/shadnet"
            "--cpp_out=${SHADNET_PROTO_OUT}" "${CMAKE_CURRENT_SOURCE_DIR}/shadps4/shadnet/shadnet.proto"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shadps4/shadnet/shadnet.proto")
file(GLOB_RECURSE UCNET_SOURCES CONFIGURE_DEPENDS shadps4/core/libraries/network/*.cpp
    shadps4/core/libraries/np/*.cpp shadps4/shadnet/*.cpp)
# Trophies and the system dialogs stay in the C runtime; their shadPS4 versions need the
# emulator's UI layers.
list(FILTER UCNET_SOURCES EXCLUDE REGEX
    "np_trophy|trophy_ui|np_sns_facebook_dialog|np_profile_dialog/|np_commerce/")
find_package(nlohmann_json CONFIG REQUIRED)
add_library(ucnet STATIC ${UCNET_SOURCES} "${SHADNET_PROTO_OUT}/shadnet.pb.cc" ucnet/ucnet_glue.cpp)
target_include_directories(ucnet PRIVATE shim shadps4 shadps4/shadnet "${SHADNET_PROTO_OUT}"
    third_party/imgui third_party/httplib)
target_link_libraries(ucnet PRIVATE nlohmann_json::nlohmann_json)
# HTTPS (the community game server only speaks TLS) and gzip replies in cpp-httplib.
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
target_compile_definitions(ucnet PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT CPPHTTPLIB_ZLIB_SUPPORT)
target_link_libraries(ucnet PRIVATE OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
if (WIN32)
    target_sources(ucnet PRIVATE third_party/wepoll/wepoll.c)
    target_include_directories(ucnet PRIVATE third_party/wepoll)
    find_path(MINIUPNPC_INCLUDE miniupnpc.h PATH_SUFFIXES miniupnpc REQUIRED)
    find_library(MINIUPNPC_LIBRARY NAMES libminiupnpc.a miniupnpc REQUIRED)
    target_include_directories(ucnet PRIVATE "${MINIUPNPC_INCLUDE}")
    target_compile_definitions(ucnet PRIVATE MINIUPNP_STATICLIB)
    target_link_libraries(ucnet PRIVATE "${MINIUPNPC_LIBRARY}")
endif()
target_compile_definitions(ucnet PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(ucnet PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
target_link_libraries(ucnet PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    protobuf::libprotobuf)
if (WIN32)
    target_compile_definitions(ucnet PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(ucnet PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/shim/uc_win_compat.h>)
    target_link_libraries(ucnet PUBLIC ws2_32 iphlpapi bcrypt crypt32)
endif()
target_link_libraries(ucgpu PUBLIC ucnet)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and an
# embedded Cyrillic font (third_party/fonts).
target_sources(ucgpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(ucgpu PRIVATE third_party/imgui third_party/imgui/backends)
target_compile_definitions(ucgpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    UC_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf"
    UC_FONT_MEDIUM_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/BarlowCondensed-Medium.ttf"
    UC_FONT_BOLD_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/BarlowCondensed-Bold.ttf")
set_source_files_properties(shim/ucport_overlay.cpp PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/BarlowCondensed-Medium.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/BarlowCondensed-Bold.ttf")
target_include_directories(ucgpu PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include)
target_compile_definitions(ucgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(ucgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
# Runtime symbols (runtime_memory_*, runtime_process_*) resolve against the game executable.
if (NOT WIN32)
    target_link_options(ucgpu PRIVATE -Wl,--allow-shlib-undefined)
endif()
target_link_libraries(ucgpu PRIVATE ffx-vulkan::portable ffx-vulkan::fsr4-v07-vulkan
    ffx-vulkan::fsr3-vk-framegeneration-3.1.6)
target_link_libraries(ucgpu PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    tsl::robin_map GPUOpen::VulkanMemoryAllocator PkgConfig::XXHASH PkgConfig::SDL3 PkgConfig::FFMPEG miniz::miniz Zydis::Zydis sirit)
if (WIN32)
    # Guest code is entered with the System V ABI; NOMINMAX/WIN32_LEAN_AND_MEAN keep
    # <windows.h> out of the way of std::min/max and the Vulkan/SDL headers.
    target_compile_definitions(ucgpu PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(ucgpu PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/shim/uc_win_compat.h)
    target_include_directories(ucgpu PRIVATE third_party/xbyak)
    target_link_libraries(ucgpu PUBLIC Vulkan::Vulkan ws2_32 bcrypt ntdll synchronization winmm)
    target_link_libraries(ucgpu PUBLIC dxgi) # dw8port: ucport_hdr.cpp asks Windows about the display
else()
    target_link_libraries(ucgpu PUBLIC PkgConfig::X11)
endif()

# ucport (Windows): ucgpu is a static library there, so the loader and the HLE runtime are
# linked here, where CMake knows its dependencies (build.sh builds them with ninja).
if (WIN32)
    enable_language(RC)
    file(GLOB UC_RUNTIME CONFIGURE_DEPENDS ../src/runtime*.c)
    file(GLOB UC_ATRAC9 CONFIGURE_DEPENDS ../third_party/LibAtrac9/C/src/*.c)
    add_library(atrac9 STATIC ${UC_ATRAC9})
    target_compile_options(atrac9 PRIVATE -w)
    set_target_properties(atrac9 PROPERTIES C_STANDARD 99 INTERPROCEDURAL_OPTIMIZATION OFF)
    # DynastyWarriors8.exe: the game (probe.c loads the converted image, the runtime and GPU run it).
    add_executable(dw8 ../src/probe.c ${UC_RUNTIME} ../src/compat_win.c ../src/vulkan_smoke.c
        ../src/redzone.cpp ../packaging/windows/dw8.rc)
    # redzone.cpp (UC_RED_ZONE=1): Zydis decodes the game's functions, xbyak writes the trampolines.
    set_source_files_properties(../src/redzone.cpp PROPERTIES COMPILE_OPTIONS "-std=c++20")
    target_include_directories(dw8 PRIVATE third_party/xbyak)
    # Offline check of the red-zone pass on a converted image (tests/redzone_check.cpp); not the game.
    add_executable(redzone-check EXCLUDE_FROM_ALL ../tests/redzone_check.cpp ../src/redzone.cpp)
    target_include_directories(redzone-check PRIVATE ../src third_party/xbyak)
    target_link_libraries(redzone-check PRIVATE Zydis::Zydis)
    # Offline test of the job-queue rescue (tests/test_jobqueue.c); reads the converted image only.
    add_executable(jobqueue-test EXCLUDE_FROM_ALL ../tests/test_jobqueue.c ../src/runtime_jobqueue.c
        ../src/runtime_eventflag.c)
    target_include_directories(jobqueue-test PRIVATE .. ../src)
    target_link_libraries(jobqueue-test PRIVATE -pthread)
    set_target_properties(dw8 PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF OUTPUT_NAME DynastyWarriors8)
    target_compile_options(dw8 PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror -Wno-error=unused-but-set-global>)
    target_include_directories(dw8 PRIVATE .. ../src)
    target_link_libraries(dw8 PRIVATE ucgpu atrac9 onecore bcrypt ws2_32 -pthread)
    # The PS4 range (64 GiB - 1 TiB) must stay free: no high-entropy ASLR for heaps and stacks.
    # The guest main thread runs on the process stack: 16 MiB, committed (no stack probes).
    target_link_options(dw8 PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
    add_executable(dw8-gpu-capabilities ../tools/gpu_capabilities.c ../packaging/windows/dw8-gpu-capabilities.rc)
    target_link_libraries(dw8-gpu-capabilities PRIVATE Vulkan::Vulkan)
    # "Play Dynasty Warriors 8.exe": the game with the launcher's saved settings, no launcher window.
    add_executable(dw8-play WIN32 ../packaging/windows/play.c ../packaging/windows/dw8-play.rc)
    target_compile_options(dw8-play PRIVATE -municode)
    target_link_options(dw8-play PRIVATE -municode)
    # DW8Launcher.exe: Play, settings, controls, mods (tools/dw8_mods.py), saves, achievements.
    # Dear ImGui on Win32 + Direct3D 11, linked statically (runs without the MSYS2 DLLs).
    add_executable(dw8-launcher WIN32 ../launcher/windows/dw8_launcher.cpp ../launcher/windows/dw8_launcher_core.cpp
        third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp third_party/imgui/imgui_tables.cpp
        third_party/imgui/imgui_widgets.cpp third_party/imgui/backends/imgui_impl_win32.cpp
        third_party/imgui/backends/imgui_impl_dx11.cpp ../launcher/windows/dw8_launcher.rc)
    set_target_properties(dw8-launcher PROPERTIES OUTPUT_NAME DW8Launcher INTERPROCEDURAL_OPTIMIZATION OFF)
    target_include_directories(dw8-launcher PRIVATE third_party/imgui third_party/imgui/backends)
    target_compile_definitions(dw8-launcher PRIVATE UNICODE _UNICODE)
    target_compile_options(dw8-launcher PRIVATE -municode)
    target_link_options(dw8-launcher PRIVATE -municode -static)
    target_link_libraries(dw8-launcher PRIVATE d3d11 dxgi dwmapi d3dcompiler windowscodecs ole32 shell32 uuid hid)
endif()

# Explicit test targets; neither launches the game nor needs a Vulkan device.
add_executable(motion-history-test EXCLUDE_FROM_ALL ../tests/test_motion_history.cpp)
target_compile_options(motion-history-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(motion-history-test PRIVATE ..)
add_executable(ui-labels-test EXCLUDE_FROM_ALL ../tests/test_ui_labels.cpp)
target_compile_options(ui-labels-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-labels-test PRIVATE ..)
add_executable(scene-presets-test EXCLUDE_FROM_ALL ../tests/test_scene_presets.cpp)
target_compile_options(scene-presets-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(scene-presets-test PRIVATE ..)
add_executable(motion-shader-test EXCLUDE_FROM_ALL ../tests/test_motion_shaders.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(motion-shader-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(motion-shader-test PRIVATE ucgpu)
add_executable(ui-composition-test EXCLUDE_FROM_ALL ../tests/test_ui_composition.cpp)
target_compile_options(ui-composition-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-composition-test PRIVATE ..)

add_executable(scene-resolution-test EXCLUDE_FROM_ALL ../tests/test_scene_resolution.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(scene-resolution-test PRIVATE shim shadps4 third_party/gcn/include)
# The test's Vulkan-Hpp inline methods have a different set of platform extensions
# from vk_platform.cpp. Keep them local and use an explicit dispatcher in the test.
target_compile_options(scene-resolution-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_scene_resolution.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(scene-resolution-test PRIVATE ucgpu)
add_executable(taa-shader-test EXCLUDE_FROM_ALL ../tests/test_taa_shader.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(taa-shader-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(taa-shader-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_taa_shader.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(taa-shader-test PRIVATE ucgpu)
add_dependencies(taa-shader-test host_shaders)

add_executable(camera-motion-test EXCLUDE_FROM_ALL ../tests/test_camera_motion.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(camera-motion-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(camera-motion-test PRIVATE -UNDEBUG -fPIC)
target_link_libraries(camera-motion-test PRIVATE ucgpu)
add_dependencies(camera-motion-test host_shaders)

# ucport: FSR 4 benchmark outside the game (tools/fsr4_bench.cpp): ninja -C out/gpu fsr4-bench.
add_executable(upscaler-support-test EXCLUDE_FROM_ALL ../tests/test_upscaler_support.cpp
    shim/ucport_settings.cpp
    shim/ucport_cheats.cpp
    shim/ucport_passes.cpp
    shim/ucport_game.cpp
    shim/ucport_extras_settings.cpp)
target_include_directories(upscaler-support-test PRIVATE shim)
target_compile_options(upscaler-support-test PRIVATE -UNDEBUG)

add_executable(fsr4-bench EXCLUDE_FROM_ALL tools/fsr4_bench.cpp
    shadps4/video_core/renderer_vulkan/fsr411/fsr411.cpp)
target_include_directories(fsr4-bench PRIVATE shadps4/video_core/renderer_vulkan/fsr411)
target_link_libraries(fsr4-bench PRIVATE ffx-vulkan::fsr4-v07-vulkan ffx-vulkan::fsr4-v07-assets Vulkan::Vulkan)
