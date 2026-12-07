// SPDX-FileCopyrightText: Copyright 2026 IFreemz (shadps4_dlss bridge), ucport contributors
// SPDX-License-Identifier: MIT
//
// C interface between ucport and ucport_dlss.dll. The port contains no NVIDIA code: it loads the
// bridge at run time when it is present (next to uncharted.exe, with nvngx_dlss.dll) and keeps
// its other upscalers when it is absent. Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR.

#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// 2: DLSS Frame Generation (the FrameGen* members; an ABI 1 bridge has DLSS only).
// 3: UcDlssEvaluate::bias_mask (dw8port: the strand hair mask as DLSS's bias current colour
//    mask). An ABI 2 bridge ignores the appended member.
#define UCPORT_DLSS_BRIDGE_ABI 3

typedef void (*UcDlssLogFn)(int warning, const char* message);

typedef struct UcDlssImage {
    VkImage image;
    VkImageView view;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width;
    uint32_t height;
} UcDlssImage;

typedef struct UcDlssFeature {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    int32_t quality; // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    int32_t depth_inverted;
    uint32_t preset; // NVSDK_NGX_DLSS_Hint_Render_Preset value, 0 = driver default
    int32_t hdr;     // 1: linear HDR colour with automatic exposure, 0: tonemapped colour
} UcDlssFeature;

typedef struct UcDlssEvaluate {
    UcDlssImage color;  // sampled
    UcDlssImage depth;  // sampled, hardware depth
    UcDlssImage motion; // sampled, render-resolution pixels, current to previous
    UcDlssImage output; // storage, general layout
    float jitter_x;
    float jitter_y;
    int32_t reset;
    float frame_ms;
    float sharpness; // 0..1; 0 leaves the output unsharpened
    // ABI 3: sampled R8 at render size, 1 where the current colour should be trusted over the
    // history (strand hair without motion vectors); image null for none.
    UcDlssImage bias_mask;
} UcDlssEvaluate;

// DLSS Frame Generation (nvngx_dlssg.dll): frames between two finished frames.
typedef struct UcDlssgFeature {
    uint32_t width;         // backbuffer: input and output colour
    uint32_t height;
    VkFormat format;
    uint32_t render_width;  // depth and motion vectors
    uint32_t render_height;
} UcDlssgFeature;

typedef struct UcDlssgEvaluate {
    UcDlssImage backbuffer; // sampled, general layout: the finished frame (UI included)
    UcDlssImage depth;      // sampled, hardware depth values (a depth or R32F image)
    UcDlssImage motion;     // sampled, render-resolution pixels, current to previous
    UcDlssImage output;     // storage, general layout: the generated frame
    UcDlssImage hudless;    // sampled: the backbuffer before the UI; image null when none
    float jitter_x;         // render pixels
    float jitter_y;
    float camera_near;
    float camera_far;
    float camera_fov;       // vertical, radians
    int32_t depth_inverted;
    int32_t reset;
    uint32_t multi_frame_count; // frames generated for this pair (1: 2x .. 3: 4x)
    uint32_t multi_frame_index; // 1 .. multi_frame_count, in order
} UcDlssgEvaluate;

typedef struct UcDlssApi {
    uint32_t abi;
    // UTF-16 paths: the directory with nvngx_dlss.dll, and a writable data directory.
    int32_t (*Configure)(const wchar_t* dll_directory, const wchar_t* data_directory,
                         UcDlssLogFn log);
    // Vulkan extensions NGX needs (DLSS and, when the GPU has it, Frame Generation). The arrays
    // stay valid until Shutdown.
    int32_t (*InstanceExtensions)(uint32_t* count, const VkExtensionProperties** extensions);
    int32_t (*DeviceExtensions)(VkInstance instance, VkPhysicalDevice physical, uint32_t* count,
                                const VkExtensionProperties** extensions);
    int32_t (*Initialize)(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          PFN_vkGetInstanceProcAddr get_instance_proc,
                          PFN_vkGetDeviceProcAddr get_device_proc);
    int32_t (*CreateFeature)(VkCommandBuffer command, const UcDlssFeature* feature);
    int32_t (*Evaluate)(VkCommandBuffer command, const UcDlssEvaluate* evaluate);
    // The caller must have waited for the GPU work that used the feature.
    void (*ReleaseFeature)(void);
    void (*Shutdown)(void);
    // ABI 2. Frames Frame Generation can make per pair of rendered frames after Initialize:
    // 0 unavailable, 1 (2x), 3 (up to 4x, GeForce RTX 50).
    int32_t (*FrameGenMaxCount)(void);
    int32_t (*FrameGenCreate)(VkCommandBuffer command, const UcDlssgFeature* feature);
    // Call multi_frame_count times per rendered frame, multi_frame_index 1, 2, ...
    int32_t (*FrameGenEvaluate)(VkCommandBuffer command, const UcDlssgEvaluate* evaluate);
    // The caller must have waited for the GPU work that used the feature.
    void (*FrameGenRelease)(void);
} UcDlssApi;

typedef const UcDlssApi* (*UcDlssGetApiFn)(void);

#ifdef __cplusplus
}
#endif
