// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <chrono>

// Uncharted: pre-rendered cutscenes show one video frame per game frame, timed for 60 FPS, so
// above 60 they play fast. The video decoder notes each decode; the present thread holds the
// frame rate at MovieFps while a video was decoded recently.
namespace UcMovie {

inline constexpr unsigned MovieFps = 60;

inline std::atomic<long long> last_decode_ns{0};

inline long long NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// sceVideodec2Decode: a video frame was decoded.
inline void NoteDecode() {
    last_decode_ns.store(NowNs(), std::memory_order_relaxed);
}

/// The game's video frame buffers (decoder output), for the renderer to recognise them.
inline constexpr unsigned FrameSlots = 32;
/// Bumped when a frame buffer or its frame size is first seen: memoized texture lookups made
/// before (without the frame layout fix) are redone (TextureCache::RegistryGeneration).
inline std::atomic<unsigned long long> generation{0};
inline std::atomic<unsigned long long> frame_begin[FrameSlots]{}, frame_end[FrameSlots]{};
inline std::atomic<unsigned> frame_slots{0};

inline void NoteFrameBuffer(unsigned long long address, unsigned long long size) {
    for (unsigned i = 0; i < FrameSlots; ++i) {
        if (frame_begin[i].load(std::memory_order_relaxed) == address) {
            return;
        }
    }
    const unsigned slot = frame_slots.fetch_add(1, std::memory_order_relaxed) % FrameSlots;
    frame_end[slot].store(address + size, std::memory_order_relaxed);
    frame_begin[slot].store(address, std::memory_order_relaxed);
    generation.fetch_add(1, std::memory_order_release);
}

inline std::atomic<unsigned> frame_width[FrameSlots]{}, frame_height[FrameSlots]{};

/// After a decode: the frame written to the buffer at `address` (NV12: luma with a 64-aligned
/// pitch over 16-aligned rows, then chroma with the same pitch; Videodec::CopyNV12Data).
inline void NoteFrameLayout(unsigned long long address, unsigned width, unsigned height) {
    for (unsigned i = 0; i < FrameSlots; ++i) {
        if (frame_begin[i].load(std::memory_order_relaxed) == address) {
            if (frame_width[i].exchange(width, std::memory_order_relaxed) != width ||
                frame_height[i].exchange(height, std::memory_order_relaxed) != height) {
                generation.fetch_add(1, std::memory_order_release);
            }
            return;
        }
    }
}

struct FrameLayout {
    unsigned long long base;
    unsigned width, height, pitch, aligned_height;
};

/// The size of the decoded frames (any buffer), false before the first decode.
inline bool LastFrameSize(unsigned& width, unsigned& height) {
    for (unsigned i = 0; i < FrameSlots; ++i) {
        width = frame_width[i].load(std::memory_order_relaxed);
        height = frame_height[i].load(std::memory_order_relaxed);
        if (width && height) {
            return true;
        }
    }
    return false;
}

/// The decoded frame whose buffer holds `address`.
inline bool FindFrame(unsigned long long address, FrameLayout& out) {
    for (unsigned i = 0; i < FrameSlots; ++i) {
        const unsigned long long begin = frame_begin[i].load(std::memory_order_relaxed);
        if (begin && address >= begin && address < frame_end[i].load(std::memory_order_relaxed)) {
            const unsigned width = frame_width[i].load(std::memory_order_relaxed);
            const unsigned height = frame_height[i].load(std::memory_order_relaxed);
            if (!width || !height) {
                return false;
            }
            out = {begin, width, height, (width + 63) & ~63u, (height + 15) & ~15u};
            return true;
        }
    }
    return false;
}

/// Whether `address` lies in a video frame buffer.
inline bool InFrameBuffer(unsigned long long address) {
    for (unsigned i = 0; i < FrameSlots; ++i) {
        const unsigned long long begin = frame_begin[i].load(std::memory_order_relaxed);
        if (begin && address >= begin && address < frame_end[i].load(std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

/// A video is playing (a frame was decoded in the last 250 ms).
inline bool Playing() {
    const long long last = last_decode_ns.load(std::memory_order_relaxed);
    return last && NowNs() - last < 250'000'000;
}

} // namespace UcMovie
