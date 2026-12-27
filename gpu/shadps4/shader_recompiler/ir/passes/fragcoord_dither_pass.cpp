// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: from dw8xl-pc-port daa76bf (their GitHub #19), SANCTUARY_FRAGCOORD_DITHER renamed to
// UC_FRAGCOORD_DITHER and OFF by default here (UC_FRAGCOORD_DITHER=1 turns it on).
//
// Some pixel shaders build a per-pixel 2x2 parity/dither mask from FragCoord, e.g.
// fract(fma(0.5, FragCoord.x, -0.25)) -> bitcast -> bitwise and 0x7fffffff, which gives +/-0.25
// on alternating columns/rows. The backend emits FragCoord scaled by native / scene size so that
// screen-space UVs and texelFetch stay in guest pixels. At a scale other than 1 the parity beats
// against the raster grid: at 0.75 (their 1920 -> 2560) 2-pixel columns become an 8-pixel
// sawtooth (stripes on the horses and other character surfaces).
// When a FragCoord component flows through float arithmetic into fract, that chain is switched
// to the unscaled raster coordinate (FragCoordRaw): the dither stays a crisp 2x2 raster pattern
// at any resolution, while UV/texelFetch arithmetic keeps using the scaled coordinate.
//
// ucport: in this port the scale is exactly 1 unless the scene draws into reduced proxies (a
// reduced-scene upscaling mode, not reachable in the DW8 build today): output_res is a game
// patch, so the game itself renders at that size.
// DW8 shaders matched offline: 0xe191a2c1a113173e, 0xf7e773b567c225f1.
// Shader::Profile::fragcoord_dither_raw keys the shader cache (UcFragCoordDither).

#include <atomic>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"

namespace Shader {
// ucport: the flag took a former padding byte of Profile; profile.bin in every existing cache
// holds 0 there, so the default (off) still matches it and no cache is rebuilt.
static_assert(sizeof(Profile) == 64, "Shader::Profile layout changed: see profile.h");
} // namespace Shader

namespace Shader::Optimization {

namespace {

bool IsQuantize(IR::Opcode op) {
    switch (op) {
    // Only fract: floor/trunc/float-to-int of FragCoord usually address guest-sized textures
    // (texelFetch), which must keep the scaled coordinate.
    case IR::Opcode::FPFract32:
        return true;
    default:
        return false;
    }
}

bool IsCoordinateArithmetic(IR::Opcode op) {
    switch (op) {
    case IR::Opcode::FPFma32:
    case IR::Opcode::FPAdd32:
    case IR::Opcode::FPSub32:
    case IR::Opcode::FPMul32:
    case IR::Opcode::FPDiv32:
    case IR::Opcode::FPNeg32:
    case IR::Opcode::FPAbs32:
    case IR::Opcode::FPMin32:
    case IR::Opcode::FPMax32:
    case IR::Opcode::FPClamp32:
    case IR::Opcode::FPSaturate32:
    case IR::Opcode::SelectF32:
        return true;
    default:
        return false;
    }
}

bool IsFragCoord(IR::Inst* inst) {
    return inst->GetOpcode() == IR::Opcode::GetAttribute &&
           inst->Arg(0).Attribute() == IR::Attribute::FragCoord && inst->Arg(1).U32() < 2;
}

} // namespace

void FragCoordDitherPass(IR::Program& program) {
    if (program.info.sw_stage != SwStage::Fragment) {
        return;
    }
    struct Edge {
        IR::Inst* user;
        u32 arg;
        IR::Inst* root;
    };
    std::vector<Edge> edges;
    std::unordered_set<IR::Inst*> visited;
    std::vector<IR::Inst*> work;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (IsQuantize(inst.GetOpcode()) && visited.insert(&inst).second) {
                work.push_back(&inst);
            }
        }
    }
    // Walk backwards from each fract through float arithmetic; a GetAttribute FragCoord (x or y)
    // reached this way feeds a dither/parity use.
    while (!work.empty()) {
        IR::Inst* user = work.back();
        work.pop_back();
        for (size_t arg = 0; arg < user->NumArgs(); ++arg) {
            const IR::Value value{user->Arg(arg)};
            if (value.IsImmediate()) {
                continue;
            }
            IR::Inst* src = value.TryInst();
            if (!src) {
                continue;
            }
            if (IsFragCoord(src)) {
                edges.push_back({user, static_cast<u32>(arg), src});
                continue;
            }
            if (IsCoordinateArithmetic(src->GetOpcode()) && visited.insert(src).second) {
                work.push_back(src);
            }
        }
    }
    if (edges.empty()) {
        return;
    }
    // Give each FragCoord root an unscaled twin and use it only on the dither edges, so the
    // same attribute can still feed scaled screen-space UVs elsewhere in the shader.
    std::unordered_map<IR::Inst*, IR::Value> raw_of;
    for (const Edge& edge : edges) {
        IR::Inst* root = edge.root;
        auto it = raw_of.find(root);
        if (it == raw_of.end()) {
            auto it_next = IR::Block::InstructionList::s_iterator_to(*root);
            ++it_next;
            IR::IREmitter ir{*root->GetParent(), it_next};
            const IR::Value raw{ir.GetAttribute(IR::Attribute::FragCoordRaw, root->Arg(1).U32())};
            it = raw_of.emplace(root, raw).first;
        }
        edge.user->SetArg(edge.arg, it->second);
    }
    static std::atomic<u32> logged{0}; // shaders are translated on several threads
    if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
        std::printf("Shader: fragcoord dither on raw raster coords, %u attribute(s), %u use(s) "
                    "in %016llx\n",
                    static_cast<u32>(raw_of.size()), static_cast<u32>(edges.size()),
                    static_cast<unsigned long long>(program.info.pgm_hash));
        std::fflush(stdout);
    }
}

} // namespace Shader::Optimization
