// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <unordered_map>
#include <vector>
#include "ucport_toggles.h"
#include "common/assert.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "video_core/renderer_vulkan/vk_gpu_submit.h"

namespace Shader::Gcn {

/**
 * s_load_dwordx4 s[8:11], s[2:3], 0x00
 * s_load_dwordx4 s[12:15], s[2:3], 0x04
 * s_load_dwordx4 s[16:19], s[2:3], 0x08
 * s_waitcnt     lgkmcnt(0)
 * buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
 * buffer_load_format_xyz v[8:10], v0, s[12:15], 0 idxen
 * buffer_load_format_xy v[12:13], v0, s[16:19], 0 idxen
 * s_waitcnt     0
 * s_setpc_b64   s[0:1]

 * s_load_dwordx4  s[4:7], s[2:3], 0x0
 * s_waitcnt       lgkmcnt(0)
 * buffer_load_format_xyzw v[4:7], v0, s[4:7], 0 idxen
 * s_load_dwordx4  s[4:7], s[2:3], 0x8
 * s_waitcnt       lgkmcnt(0)
 * buffer_load_format_xyzw v[8:11], v0, s[4:7], 0 idxen
 * s_waitcnt       vmcnt(0) & expcnt(0) & lgkmcnt(0)
 * s_setpc_b64     s[0:1]

 * A normal fetch shader looks like the above, the instructions are generated
 * using input semantics on cpu side. Load instructions can either be separate or interleaved
 * We take the reverse way, extract the original input semantics from these instructions.
 **/

static bool IsTypedBufferLoad(const Gcn::GcnInst& inst) {
    return inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_X ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XY ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XYZ ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XYZW;
}

extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);

namespace {
/// dw8port: whether the code at `code` still equals `copy`, read through the runtime's backing
/// view of guest memory: fetch shaders can share pages with GPU-written data (a Dynasty Warriors
/// 8 fire effect), and comparing at the guest address downloaded the GPU's data at every draw.
bool SameCode(const u32* code, const std::vector<u32>& copy) {
    thread_local std::vector<u32> now;
    now.resize(copy.size());
    if (runtime_memory_read_backing(reinterpret_cast<uintptr_t>(code), now.data(),
                                    now.size() * sizeof(u32))) {
        return now == copy;
    }
    return std::memcmp(code, copy.data(), copy.size() * sizeof(u32)) == 0;
}
} // namespace

const u32* GetFetchShaderCode(const Info& info, u32 sgpr_base) {
    const u32* code;
    std::memcpy(&code, &info.UserData()[sgpr_base], sizeof(code));
    return code;
}

std::optional<FetchShaderData> ParseFetchShader(const Shader::Info& info) {
    if (!info.has_fetch_shader) {
        return std::nullopt;
    }

    if (Info::replay) [[unlikely]] {
        return *Info::replay->fetch; // dw8port: the shader prebuild's recorded parse
    }
    const auto* code = GetFetchShaderCode(info, info.fetch_shader_sgpr_base);

    // ucport: the pipeline cache parses the fetch shader on every draw. Results are cached
    // per thread by code address and revalidated against a copy of the code, which is
    // much cheaper than decoding it again.
    struct CachedParse {
        std::vector<u32> code;
        FetchShaderData data;
    };
    thread_local std::unordered_map<const u32*, CachedParse> cache;
    if (const auto it = cache.find(code);
        !UcToggle::Disabled(UcToggle::FetchShaderCache) && it != cache.end() &&
        SameCode(code, it->second.code)) {
        return it->second.data;
    }

    FetchShaderData data{};
    const u32 illegal_before = IllegalInstructionCount();
    const bool guard = UcGpuSubmit::ShaderGuard();
    GcnCodeSlice code_slice(code, code + std::numeric_limits<u32>::max());
    GcnDecodeContext decoder;

    struct VsharpLoad {
        u32 dword_offset{};
        u32 base_sgpr{};
    };
    std::array<VsharpLoad, 104> loads{};

    u32 semantic_index = 0;
    while (!code_slice.atEnd()) {
        const auto inst = decoder.decodeInstruction(code_slice);
        data.size += inst.length;

        if (inst.opcode == Opcode::S_SETPC_B64) {
            break;
        }
        if (guard && inst.opcode == Opcode::S_ENDPGM &&
            IllegalInstructionCount() != illegal_before) {
            break; // ucport: no fetch shader code there (see decodeInstruction)
        }

        if (inst.inst_class == InstClass::ScalarMemRd) {
            loads[inst.dst[0].code] = VsharpLoad{inst.control.smrd.offset, inst.src[0].code * 2};
            continue;
        }

        if (inst.opcode == Opcode::V_ADD_I32) {
            const auto vgpr = inst.dst[0].code;
            const auto sgpr = s8(inst.src[0].code);
            switch (vgpr) {
            case 0: // V0 is always the vertex offset
                data.vertex_offset_sgpr = sgpr;
                break;
            case 3: // V3 is always the instance offset
                data.instance_offset_sgpr = sgpr;
                break;
            default:
                UNREACHABLE();
            }
        }

        if (inst.inst_class == InstClass::VectorMemBufFmt) {
            // SRSRC is in units of 4 SPGRs while SBASE is in pairs of SGPRs
            const u32 base_sgpr = inst.src[2].code * 4;
            auto& attrib = data.attributes.emplace_back();
            attrib.semantic = semantic_index++;
            attrib.dest_vgpr = inst.src[1].code;
            attrib.num_elements = inst.control.mubuf.count;
            attrib.sgpr_base = loads[base_sgpr].base_sgpr;
            attrib.dword_offset = loads[base_sgpr].dword_offset;
            attrib.inst_offset = inst.control.mtbuf.offset;
            attrib.instance_data = inst.src[0].code;
            if (IsTypedBufferLoad(inst)) {
                attrib.data_format = inst.control.mtbuf.dfmt;
                attrib.num_format = inst.control.mtbuf.nfmt;
            }
        }
    }

    // ucport: from dw8xl-pc-port 7f63c1e (GitHub #32 there). The game builds fetch shaders in its
    // own memory pools and may rewrite one while draws that use it are still queued. A parse that
    // read words that are no instruction (only with the shader memory guard; else the decoder
    // stopped the game) gets the last good parse of that address, the cache entry the copy check
    // above refused; with none it goes on without those inputs and is not cached (the caller's
    // compile sees the count and skips the draw).
    if (IllegalInstructionCount() != illegal_before) {
        if (const auto it = cache.find(code); it != cache.end()) {
            IllegalInstructionCount() = illegal_before;
            return it->second.data;
        }
        return data;
    }
    if (cache.size() >= 4096) {
        cache.clear();
    }
    cache[code] = CachedParse{std::vector<u32>(code, code_slice.position()), data};
    return data;
}

} // namespace Shader::Gcn
