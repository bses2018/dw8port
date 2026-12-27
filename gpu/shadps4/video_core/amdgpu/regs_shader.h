// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include "common/assert.h"
#include "common/types.h"
#include "shader_recompiler/params.h"

/// The runtime's unprotected view of guest memory (src/runtime_memory.c): 0 when not mapped.
extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);

namespace AmdGpu {

static constexpr u32 NUM_USER_DATA = 16;

using UserData = std::array<u32, NUM_USER_DATA>;

struct BinaryInfo {
    static constexpr std::array<u8, 7> signature_ref = {0x4f, 0x72, 0x62, 0x53,
                                                        0x68, 0x64, 0x72}; // OrbShdr

    std::array<u8, sizeof(signature_ref)> signature;
    u8 version;
    u32 pssl_or_cg : 1;
    u32 cached : 1;
    u32 type : 4;
    u32 source_type : 2;
    u32 length : 24;
    u8 chunk_usage_base_offset_in_dw;
    u8 num_input_usage_slots;
    u8 is_srt : 1;
    u8 is_srt_used_info_valid : 1;
    u8 is_extended_usage_info : 1;
    u8 reserved2 : 5;
    u8 reserved3;
    u64 shader_hash;
    u32 crc32;

    bool Valid() const {
        return signature == signature_ref;
    }
};

enum class FpRoundMode : u32 {
    NearestEven = 0,
    PlusInf = 1,
    MinInf = 2,
    ToZero = 3,
};

enum class FpDenormMode : u32 {
    InOutFlush = 0,
    InAllowOutFlush = 1,
    InFlushOutAllow = 2,
    InOutAllow = 3,
};

struct ShaderProgram {
    u64 address : 40;
    struct {
        u32 num_vgprs : 6;
        u32 num_sgprs : 4;
        u32 priority : 2;
        FpRoundMode fp_round_mode32 : 2;
        FpRoundMode fp_round_mode64 : 2;
        FpDenormMode fp_denorm_mode32 : 2;
        FpDenormMode fp_denorm_mode64 : 2;
        u32 : 4;
        u32 vgpr_comp_cnt : 2;
        u32 : 6;
        u32 scratch_en : 1;
        u32 num_user_regs : 5;
        u32 : 1;
        u32 oc_lds_en : 1;
    } settings;
    UserData user_data;

    template <typename T = u8*>
    const T Address() const {
        return std::bit_cast<T>(address << 8);
    }

    [[nodiscard]] u32 NumVgprs() const {
        // Each increment allocates 4 registers, where 0 = 4 registers.
        return (settings.num_vgprs + 1) * 4;
    }
};

struct VsOutputConfig {
    u32 : 1;
    u32 export_count_min_one : 5;
    u32 half_pack : 1;

    u32 NumExports() const {
        return export_count_min_one + 1;
    }
};

struct PsInputControl {
    u32 input_offset : 5;
    u32 use_default : 1;
    u32 : 2;
    u32 default_value : 2;
    u32 flat_shade : 1;
};

struct PsInput {
    u32 persp_sample_ena : 1;
    u32 persp_center_ena : 1;
    u32 persp_centroid_ena : 1;
    u32 persp_pull_model_ena : 1;
    u32 linear_sample_ena : 1;
    u32 linear_center_ena : 1;
    u32 linear_centroid_ena : 1;
    u32 line_stipple_tex_ena : 1;
    u32 pos_x_float_ena : 1;
    u32 pos_y_float_ena : 1;
    u32 pos_z_float_ena : 1;
    u32 pos_w_float_ena : 1;
    u32 front_face_ena : 1;
    u32 ancillary_ena : 1;
    u32 sample_coverage_ena : 1;
    u32 pos_fixed_pt_ena : 1;

    bool operator==(const PsInput&) const = default;
};

struct BarycentricControl {
    u32 : 24;
    u32 front_face_all_bits : 1;
};
static_assert(sizeof(BarycentricControl) == sizeof(u32));

enum class ShaderExportComp : u32 {
    None = 0,
    OneComp = 1,
    TwoComp = 2,
    FourCompCompressed = 3,
    FourComp = 4,
};

struct ShaderPosFormat {
    ShaderExportComp pos0 : 4;
    ShaderExportComp pos1 : 4;
    ShaderExportComp pos2 : 4;
    ShaderExportComp pos3 : 4;
};

enum class ShaderExportFormat : u32 {
    Zero = 0,
    R_32 = 1,
    GR_32 = 2,
    AR_32 = 3,
    ABGR_FP16 = 4,
    ABGR_UNORM16 = 5,
    ABGR_SNORM16 = 6,
    ABGR_UINT16 = 7,
    ABGR_SINT16 = 8,
    ABGR_32 = 9,
};

struct ColorExportFormat {
    u32 raw;

    [[nodiscard]] ShaderExportFormat GetFormat(const u32 buf_idx) const {
        return static_cast<ShaderExportFormat>((raw >> (buf_idx * 4)) & 0xfu);
    }
};

struct ComputeProgram {
    u32 dispatch_initiator;
    u32 dim_x;
    u32 dim_y;
    u32 dim_z;
    u32 start_x;
    u32 start_y;
    u32 start_z;
    struct {
        u16 full;
        u16 partial;
    } num_thread_x, num_thread_y, num_thread_z;
    u32 pad0;
    u32 max_wave_id : 12;
    u64 address : 40;
    std::array<u32, 4> pad1;
    struct {
        u32 num_vgprs : 6;
        u32 num_sgprs : 4;
        u32 : 2;
        FpRoundMode fp_round_mode32 : 2;
        FpRoundMode fp_round_mode64 : 2;
        FpDenormMode fp_denorm_mode32 : 2;
        FpDenormMode fp_denorm_mode64 : 2;
        u32 : 12;
        u32 scratch_en : 1;
        u32 num_user_regs : 5;
        u32 : 1;
        u32 tgid_enable : 3;
        u32 : 5;
        u32 lds_dwords : 9;
    } settings;
    u32 pad2;
    u32 resource_limits;
    std::array<u32, 42> pad3;
    UserData user_data;

    template <typename T = u8*>
    const T Address() const {
        return std::bit_cast<T>(address << 8);
    }

    u32 SharedMemSize() const noexcept {
        // lds_dwords is in units of 128 dwords. We return bytes.
        return settings.lds_dwords * 128 * 4;
    }

    u32 NumWorkgroups() const noexcept {
        return dim_x * dim_y * dim_z;
    }

    bool IsTgidEnabled(u32 i) const noexcept {
        return (settings.tgid_enable >> i) & 1;
    }
};

/// ucport: from dw8xl-pc-port c4b74c7 (FindBinaryInfo): nullptr when the memory holds no shader.
static constexpr const BinaryInfo* FindBinaryInfo(const u32* code) {
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    if (code[0] == token_mov_vcchi) {
        const auto* info = std::bit_cast<const BinaryInfo*>(code + (code[1] + 1) * 2);
        if (info->Valid()) {
            return info;
        }
    }
    constexpr u32 search_limit = 0x4000;
    const u32* end = code + search_limit;
    for (const u32* it = code; it < end; ++it) {
        if (const BinaryInfo* info = std::bit_cast<const BinaryInfo*>(it); info->Valid()) {
            return info;
        }
    }
    return nullptr;
}

static constexpr const BinaryInfo& SearchBinaryInfo(const u32* code) {
    const BinaryInfo* info = FindBinaryInfo(code);
    if (!info) {
        UNREACHABLE_MSG("Shader binary info not found.");
    }
    return *info;
}

/// dw8port: the binary info read through the backing view of guest memory. Shader code is written
/// by the CPU only, but it can share a page with data the GPU writes (a Dynasty Warriors 8 fire
/// effect): reading it at the guest address downloaded the GPU's data at every draw (1,200
/// readbacks a second, the frame rate halved). Falls back to the guest address when unmapped.
/// ucport: nullopt when the memory holds no shader (dw8xl-pc-port c4b74c7, GitHub #33 there).
inline std::optional<BinaryInfo> FindBinaryInfoBacked(const u32* code) {
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    const auto read = [](const u32* at, void* data, u64 size) {
        return runtime_memory_read_backing(reinterpret_cast<uintptr_t>(at), data, size) != 0;
    };
    u32 head[2];
    if (!read(code, head, sizeof(head))) {
        const BinaryInfo* found = FindBinaryInfo(code);
        return found ? std::optional<BinaryInfo>{*found} : std::nullopt;
    }
    BinaryInfo info;
    if (head[0] == token_mov_vcchi && read(code + (head[1] + 1) * 2, &info, sizeof(info)) &&
        info.Valid()) {
        return info;
    }
    // Without the vcc_hi token the info is searched for: where it was found is remembered per
    // code address (checked again by its signature) so later draws read only the info.
    struct Found {
        const u32* code;
        u32 head[2];
        u32 offset_dw;
    };
    thread_local std::array<Found, 64> found{};
    auto& slot = found[(reinterpret_cast<uintptr_t>(code) >> 8) % found.size()];
    if (slot.code == code && slot.head[0] == head[0] && slot.head[1] == head[1] &&
        read(code + slot.offset_dw, &info, sizeof(info)) && info.Valid()) {
        return info;
    }
    constexpr u32 search_limit = 0x4000;
    constexpr u32 chunk = 1024;
    constexpr u32 info_dw = (sizeof(BinaryInfo) + 3) / 4;
    std::array<u32, chunk + info_dw> words;
    for (u32 offset = 0; offset < search_limit; offset += chunk) {
        if (!read(code + offset, words.data(), sizeof(words))) {
            break;
        }
        for (u32 i = 0; i < chunk; ++i) {
            std::memcpy(&info, &words[i], sizeof(info));
            if (info.Valid()) {
                slot = {code, {head[0], head[1]}, offset + i};
                return info;
            }
        }
    }
    const BinaryInfo* direct = FindBinaryInfo(code);
    return direct ? std::optional<BinaryInfo>{*direct} : std::nullopt;
}

inline BinaryInfo SearchBinaryInfoBacked(const u32* code) {
    const auto info = FindBinaryInfoBacked(code);
    if (!info) {
        UNREACHABLE_MSG("Shader binary info not found.");
    }
    return *info;
}

static constexpr Shader::ShaderParams GetParams(const auto& sh) {
    const auto* code = sh.template Address<u32*>();
    const BinaryInfo bininfo = SearchBinaryInfoBacked(code);
    return {
        .user_data = sh.user_data,
        .code = std::span{code, bininfo.length / sizeof(u32)},
        .hash = bininfo.shader_hash,
    };
}

/// ucport: from dw8xl-pc-port c4b74c7: GetParams, or nullopt when the program address holds no
/// shader at all (the game rewrites shaders in its pools); GetParams stops the game then. The
/// draw paths use this with the shader memory guard on and skip that draw (vk_gpu_submit.h).
static std::optional<Shader::ShaderParams> TryGetParams(const auto& sh) {
    const auto* code = sh.template Address<u32*>();
    const auto bininfo = code ? FindBinaryInfoBacked(code) : std::nullopt;
    if (!bininfo) {
        return std::nullopt;
    }
    return Shader::ShaderParams{
        .user_data = sh.user_data,
        .code = std::span{code, bininfo->length / sizeof(u32)},
        .hash = bininfo->shader_hash,
    };
}

} // namespace AmdGpu
