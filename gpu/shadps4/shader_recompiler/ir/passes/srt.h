// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <boost/container/set.hpp>
#include <boost/container/small_vector.hpp>
#include "common/types.h"

namespace Serialization {
struct Archive;
}

namespace Shader {

using PFN_SrtWalker = void PS4_SYSV_ABI (*)(const u32* /*user_data*/, u32* /*flat_dst*/);
PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size);
/// ucport: whether `code` is inside the generated resource table walkers.
bool IsSrtWalkerCode(const void* code);

struct Info;
/// dw8port: guards the walker code buffer: a translation may run on a background thread.
std::mutex& SrtCodegenMutex();
/// dw8port: set on a background translation's thread: called instead of Info::RefreshFlatBuf
/// when the walker is generated (the GPU thread walks the game's tables at a dispatch).
struct FlatBufOverride {
    void (*fill)(Info& info, void* ctx);
    void* ctx;
};
inline thread_local FlatBufOverride flat_buf_override{};

struct PersistentSrtInfo {
    // Special case when fetch shader uses step rates.
    struct SrtSharpReservation {
        u32 sgpr_base;
        u32 dword_offset;
        u32 num_dwords;
    };

    PFN_SrtWalker walker_func{};
    size_t walker_func_size{};
    u32 flattened_bufsize_dw = 16; // NumUserDataRegs
    /// ucport (UC_DMA_TABLES): first word of the bitmask after the flattened tables; a set bit
    /// marks a word the GPU wrote, which the shader reads from GPU memory. 0: no bitmask.
    u32 dma_mask_base_dw = 0;

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader
