// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: frame analyzer. Creating the file named by UC_CAPTURE_TRIGGER records the next full
// frame: every render pass (targets, depth, draw count, shaders, sampled textures) and compute
// dispatch, in order, plus the buffer that was presented. Input for placing a temporal
// upscaler (scene color, depth, motion vectors, UI) in Bloodborne's frame.

#pragma once

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

#include "common/types.h"

namespace VideoCore {
struct ImageInfo;
}

namespace Vulkan {

class FrameCapture {
public:
    /// VideoOut thread, per flip: frame boundary, presented buffer, trigger file check.
    static void OnFlip(VAddr presented_address);

    /// VideoOut: a display buffer the game registered. A pass drawing into one starts a frame
    /// in the GPU command stream (the flip itself runs a frame behind).
    static void AddDisplayBuffer(VAddr address);
    static bool IsDisplayBuffer(VAddr address);

    /// GPU thread: whether passes are being looked at (armed or recording; cheap).
    static bool Active() {
        return state.load(std::memory_order_relaxed) != Idle;
    }
    /// UC_CAPTURE_LIGHT=file: per flip, one line with the frame's draw and dispatch counts and
    /// the dispatches of up to 4 watched compute shaders (UC_CAPTURE_WATCH=hex,hex,...), for
    /// finding frames that skip work without the cost of a full capture.
    static bool Light() {
        return light_file != nullptr;
    }
    static bool DrawRecords() {
        return draw_records;
    }
    /// GPU thread, at every draw/dispatch: starts or ends a recording at frame boundaries.
    static void Poll();

    static void BeginPass(const VideoCore::ImageInfo* const* colors, u32 num_colors,
                          const VideoCore::ImageInfo* depth);
    static void Draw(u64 vs_hash, u64 ps_hash, u32 num_indices, u32 num_instances);
    static void Dispatch(u64 cs_hash, u32 x, u32 y, u32 z);
    static void Sampled(const VideoCore::ImageInfo& info, bool storage);
    /// Contents of a bound buffer (first 1 KiB), kept for small passes and a pass's first draw.
    static void Buffer(u64 stage_hash, u32 slot, VAddr address, const void* data, u64 size);
    /// Same for guest memory, read through the backing view (no page faults; GPU-written
    /// bytes show the guest copy).
    static void BufferGuest(u64 stage_hash, u32 slot, VAddr address, u64 size);
    /// A guest-to-GPU upload the buffer cache made while binding (draw records: " U@addr/size").
    static void Upload(VAddr address, u64 size);
    static void Note(const char* text);
    /// Draw records: a token appended to the current draw's record (text unused).
    static void Note(std::nullptr_t, const char* token);

private:
    enum : u32 { Idle, Armed, Recording };
    static inline std::atomic<u32> state{Idle};
    static inline std::FILE* light_file{nullptr};
    /// UC_CAPTURE_DRAWS=1: a record per draw (bound buffers: address, size, content hash) in a
    /// second file per captured frame, for comparing consecutive frames draw by draw.
    static inline bool draw_records{false};
    static inline u64 watch_hashes[4]{};
    static inline std::atomic<u32> light_draws{0}, light_dispatches{0}, light_watch[4]{};
    static void LightInit();
    static inline int burst_left{0};
    static inline std::atomic<u64> flips{0};
    static inline std::atomic<VAddr> last_presented{0};
};

} // namespace Vulkan
