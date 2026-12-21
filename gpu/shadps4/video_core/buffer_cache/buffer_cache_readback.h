// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// ucport: BufferCache::Readback, moved here unchanged from buffer_cache.cpp so that
// buffer_cache_shared.cpp (hot buffer readbacks) can queue the same jobs.

#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace VideoCore {

struct BufferCache::Readback {
    VAddr window{};
    DownloadCopies copies;
    Vulkan::StagingBufferRef staging{};
    VAddr arena_base{};
    u64 write_seq{};
    u64 tick{};
    bool busy{};
    int fast_slot{-1}; ///< ucport: copied on the readback queue (FastReadbackSlot)
};

} // namespace VideoCore
