// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_set>

#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/ucport_fragcoord_dither.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_gpu_submit.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "ucport_passes.h"
#include "ucport_settings.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

namespace {

// dw8port: shaders whose SPIR-V is over PipelineCache::OversizedModuleWords, by program hash:
// built in (seen in Dynasty Warriors 8) and remembered in <user dir>/shader_skip.txt, so they
// are never translated again (the translation itself takes tens of seconds).
std::mutex oversized_mutex;
std::unordered_set<u64>& OversizedHashes() {
    static std::unordered_set<u64> hashes = [] {
        std::unordered_set<u64> h = {
            0x725a5bff798e6c30ull, // fire effect (Yellow Turban stage, "fire attack"): 9 MB
        };
        if (FILE* f = std::fopen(Common::FS::PathToUTF8String(
                                     Common::FS::GetUserPath(Common::FS::PathType::UserDir) /
                                     "shader_skip.txt")
                                     .c_str(),
                                 "r")) {
            unsigned long long v;
            while (std::fscanf(f, "%llx", &v) == 1) {
                h.insert(v);
            }
            std::fclose(f);
        }
        return h;
    }();
    return hashes;
}

bool KnownOversized(u64 hash) {
    std::scoped_lock lock{oversized_mutex};
    return OversizedHashes().contains(hash);
}

void RememberOversized(u64 hash) {
    std::scoped_lock lock{oversized_mutex};
    if (!OversizedHashes().insert(hash).second) {
        return;
    }
    if (FILE* f = std::fopen(Common::FS::PathToUTF8String(
                                 Common::FS::GetUserPath(Common::FS::PathType::UserDir) /
                                 "shader_skip.txt")
                                 .c_str(),
                             "a")) {
        std::fprintf(f, "%016llx\n", static_cast<unsigned long long>(hash));
        std::fclose(f);
    }
}

} // namespace

bool IsKnownOversizedShader(u64 hash) {
    return KnownOversized(hash);
}

/// dw8port: an oversized compute shader made ready on a background thread (StartBigShader).
/// `translate`: its GCN program is translated there too (first encounter); the translation
/// asks the GPU thread to walk the game's resource tables at a dispatch (WantTables).
/// Otherwise its SPIR-V came from the shader cache or was just translated.
struct BigShaderJob {
    enum State : int { Running, WantTables, Ready };
    std::atomic<int> state{Running};
    std::mutex mutex;
    std::condition_variable cv;
    bool translate = false;
    u64 perm_hash = 0;
    std::vector<u32> code;
    std::vector<u32> user_data; ///< what info.user_data points to (owned)
    std::optional<Shader::Info> info;
    Shader::RuntimeInfo runtime_info{};
    std::vector<u32> spv;
    vk::ShaderModule module;
    std::unique_ptr<ComputePipeline> pipeline;
    double translate_s = 0, compile_s = 0;
};

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                             SwStage l_stage) {
    auto& info = sel.runtime_infos[u32(l_stage)];
    const auto& regs = (*sel.regs);
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = sel.infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.motion_vectors = sel.motion;
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        info.hw.fs.motion_vectors = sel.motion ? 1 : sel.motion_mask ? 2 : 0;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = sel.graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    sel.regs = &liverpool->regs;
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        // ucport: older NVIDIA (Pascal) has no barycentrics; UC_INTERP_INT_FIX=0/1 overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* env = std::getenv("UC_INTERP_INT_FIX")) {
                return env[0] == '1';
            }
            return !instance.IsFragmentShaderBarycentricSupported() &&
                   instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        }(),
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        // ucport: from dw8xl-pc-port daa76bf (#19), off unless UC_FRAGCOORD_DITHER=1.
        .fragcoord_dither_raw = [] {
            const bool on = Shader::UcFragCoordDither();
            if (on) {
                std::printf("GPU: FragCoord dither on raw raster coords: on "
                            "(UC_FRAGCOORD_DITHER=1, own shader cache folder)\n");
            }
            return on;
        }(),
    };
    WarmUp();

    auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique({});
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    pipeline_cache = std::move(cache);
}

PipelineCache::~PipelineCache() = default;

// ucport: shader/pipeline compile time on the GPU thread, reported by UC_FRAME_STATS.
std::atomic<u64> g_bb_compile_ns;
std::atomic<u32> g_bb_compiles;
namespace {
struct CompileTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
        g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count());
        ++g_bb_compiles;
    }
};
} // namespace

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& worker_sel) {
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (worker_sel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(worker_sel) && !worker_sel.worker->failed;
}

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared) {
    if (prepared.state.load(std::memory_order_acquire) != PreparedDraw::Ready ||
        prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.num_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        if (!pgm || !pgm->Address<u32*>()) {
            return nullptr;
        }
        // ucport: shader memory guard: the regular path skips the draw and reports it.
        const auto found = UcGpuSubmit::ShaderGuard() ? AmdGpu::TryGetParams(*pgm)
                                                      : AmdGpu::GetParams(*pgm);
        if (!found) {
            return nullptr;
        }
        const auto& params = *found;
        if (params.hash != stage.hash) {
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.program)->info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        if (info.pgm_base != stage.pgm_base || info.flattened_ud_buf.size() != stage.flat_size) {
            return nullptr;
        }
        const u32 flat_bytes = stage.flat_size * sizeof(u32);
        if (std::memcmp(info.flattened_ud_buf.data(), stage.flat, flat_bytes) != 0) {
            // ucport (flicker): Uncharted rewrites object transforms its depth pre-pass draws
            // reference soon after submitting them (a PS4 GPU reads them first; this thread
            // runs ~4 ms behind the submit). The worker walked the tables earlier, nearer the
            // submit: its words are the frame's. Words the GPU wrote (downloaded by this walk)
            // keep this thread's values: the worker could not have read them.
            static const bool early_tables = [] {
                // dw8port: opt-in (UC_EARLY_TABLES=1); an Uncharted flicker fix that made
                // Uncharted 2/3 textures flicker, untested for Dynasty Warriors 8.
                const char* env = std::getenv("UC_EARLY_TABLES");
                return env && env[0] == '1';
            }();
            if (!early_tables || UcWalkerPatch::DmaTables()) {
                return nullptr;
            }
            boost::container::small_vector<std::pair<u32, u32>, 16> keep;
            for (const u32 dw : info.gpu_written_flat_dw) {
                if (dw < stage.flat_size) {
                    keep.emplace_back(dw, info.flattened_ud_buf[dw]);
                }
            }
            std::memcpy(info.flattened_ud_buf.data(), stage.flat, flat_bytes);
            for (const auto& [dw, value] : keep) {
                info.flattened_ud_buf[dw] = value;
            }
            UcStats::early_tables.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto it = graphics_pipelines.find(prepared.key);
    return it != graphics_pipelines.end() ? it->second.get() : nullptr;
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared) {
    used_prepared = nullptr;
    if (prepared) {
        if (const auto* pipeline = TryPreparedPipeline(*prepared)) {
            used_prepared = prepared;
            return pipeline;
        }
    }
    sel.draw_indirect_params = params;
    if (!RefreshGraphicsKey(sel)) {
        return nullptr;
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        GraphicsPipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false);

        RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (sel.infos[stage]) {
                    auto& m = sel.modules[stage];
                    module_related_pipelines[m].emplace_back(sel.graphics_key);
                }
            }
        }
        sel.fetch_shader.reset();
    }
    return it->second.get();
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    // ucport: UC_SKIP_FILLED_SIZE (vk_gpu_submit.h, from dw8xl-pc-port a0dd480).
    if (UcGpuSubmit::SkipDispatch(sel.infos[0]->pgm_hash)) {
        return nullptr;
    }
    // dw8port: Display > Large effect shaders: Skip (applied live).
    if (!big_pipelines.empty() && UcSettings::Get().large_shaders.load(std::memory_order_relaxed) &&
        big_pipelines.contains(compute_key.value)) {
        return nullptr;
    }
    if (oversized_modules.contains(static_cast<VkShaderModule>(sel.modules[0]))) {
        // dw8port: see NoteModuleSize; the dispatch is skipped until the background job is done.
        return ServiceBigShader();
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        ComputePipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *sel.infos[0],
                                                       sel.modules[0], sdata, false);
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = sel.modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    return it->second.get();
}

void PipelineCache::StartBigShader(const Shader::Info& info, const Shader::RuntimeInfo& runtime_info,
                                   std::span<const u32> code, vk::ShaderModule module,
                                   u64 perm_hash) {
    big_pipelines.insert(perm_hash);
    if (big_jobs.contains(perm_hash)) {
        return;
    }
    if (UcSettings::Get().large_shaders.load() == 1) {
        std::printf("Shader %#llx: skipped (Display > Large effect shaders)\n",
                    static_cast<unsigned long long>(info.pgm_hash));
        return;
    }
    auto job = std::make_shared<BigShaderJob>();
    job->translate = !module;
    job->perm_hash = perm_hash;
    job->info.emplace(info);
    job->user_data.assign(info.user_data.begin(), info.user_data.end());
    job->info->user_data = job->user_data;
    job->runtime_info = runtime_info;
    job->code.assign(code.begin(), code.end());
    job->module = module;
    big_jobs.emplace(perm_hash, job);
    std::printf("Shader %#llx: %s in the background (its effect is skipped until then)\n",
                static_cast<unsigned long long>(info.pgm_hash),
                job->translate ? "translating and compiling" : "compiling");

    std::thread([this, job] {
        Common::SetCurrentThreadName("BigShader");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        using Clock = std::chrono::steady_clock;
        const auto t0 = Clock::now();
        if (job->translate) {
            Shader::flat_buf_override = {[](Shader::Info&, void* ctx) {
                                             auto& j = *static_cast<BigShaderJob*>(ctx);
                                             std::unique_lock lk{j.mutex};
                                             j.state = BigShaderJob::WantTables;
                                             j.cv.wait(lk, [&] {
                                                 return j.state != BigShaderJob::WantTables;
                                             });
                                         },
                                         job.get()};
            Shader::Pools pools;
            const auto program =
                Shader::TranslateProgram(job->code, pools, *job->info, job->runtime_info, profile);
            Shader::Backend::Bindings binding{};
            job->spv = Shader::Backend::SPIRV::EmitSPIRV(profile, job->runtime_info, program, binding);
            Shader::flat_buf_override = {};
            job->module = CompileSPV(job->spv, instance.GetDevice());
        }
        const auto t1 = Clock::now();

        // The pipeline gets a Vulkan pipeline cache of its own, kept on disk: drivers may not
        // keep a pipeline this large in their own cache, and creating it again takes minutes.
        const auto cache_path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                                fmt::format("big_{:016x}.vkpc", job->perm_hash);
        std::vector<char> cache_data;
        if (std::ifstream f{cache_path, std::ios::binary | std::ios::ate}) {
            cache_data.resize(static_cast<size_t>(f.tellg()));
            f.seekg(0);
            f.read(cache_data.data(), static_cast<std::streamsize>(cache_data.size()));
        }
        const auto device = instance.GetDevice();
        const vk::PipelineCacheCreateInfo cache_ci = {
            .initialDataSize = cache_data.size(),
            .pInitialData = cache_data.data(),
        };
        auto [cache_result, cache] = device.createPipelineCacheUnique(cache_ci);
        ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
                   vk::to_string(cache_result));
        ComputePipelineKey key{};
        key.value = job->perm_hash;
        ComputePipeline::SerializationSupport sdata{};
        job->pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                          *cache, key, *job->info, job->module,
                                                          sdata, true);
        if (auto [result, data] = device.getPipelineCacheData(*cache);
            result == vk::Result::eSuccess && data.size() > cache_data.size()) {
            std::ofstream{cache_path, std::ios::binary}.write(
                reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        const auto t2 = Clock::now();
        job->translate_s = std::chrono::duration<double>(t1 - t0).count();
        job->compile_s = std::chrono::duration<double>(t2 - t1).count();
        job->state.store(BigShaderJob::Ready, std::memory_order_release);
    }).detach();
}

const ComputePipeline* PipelineCache::ServiceBigShader() {
    const auto it_job = big_jobs.find(compute_key.value);
    if (it_job == big_jobs.end()) {
        return nullptr;
    }
    const auto job_ref = it_job->second; // RefreshComputeKey below may start other jobs
    auto& job = *job_ref;
    const int state = job.state.load(std::memory_order_acquire);
    if (state == BigShaderJob::WantTables) {
        // The translation reads resource descriptors: walk the tables of this dispatch.
        const auto params = AmdGpu::GetParams(liverpool->GetCsRegs());
        {
            std::scoped_lock lk{job.mutex};
            job.user_data.assign(params.user_data.begin(), params.user_data.end());
            job.info->user_data = job.user_data;
            job.info->pgm_base = params.Base();
            job.info->RefreshFlatBuf();
            job.state = BigShaderJob::Running;
        }
        job.cv.notify_one();
        return nullptr;
    }
    if (state != BigShaderJob::Ready) {
        return nullptr;
    }

    const auto it_pgm = program_cache.find(sel.infos[0]->pgm_hash);
    ASSERT(it_pgm != program_cache.end());
    Program* program = it_pgm->second.get();
    const vk::ShaderModule old_module = sel.modules[0];
    oversized_modules.erase(static_cast<VkShaderModule>(old_module));
    if (job.translate) {
        // The placeholder permutation becomes the translated program.
        const auto it_perm = std::ranges::find(program->modules, old_module, &Program::Module::module);
        ASSERT(it_perm != program->modules.end());
        const size_t perm_idx = std::distance(program->modules.begin(), it_perm);
        const auto params = AmdGpu::GetParams(liverpool->GetCsRegs());
        {
            std::unique_lock lk{programs_mutex};
            program->info = *job.info;
            program->info.user_data = params.user_data;
            program->info.pgm_base = params.Base();
            program->info.RefreshFlatBuf();
            program->info_template = std::make_unique<Shader::Info>(program->info);
        }
        const auto& runtime_info = BuildRuntimeInfo(sel, HwStage::Compute, SwStage::Compute);
        auto spec = Shader::StageSpecialization(program->info, runtime_info, profile, {});
        RegisterShaderMeta(program->info, spec.fetch_shader_data, spec, job.perm_hash, perm_idx);
        RegisterShaderBinary(std::move(job.spv), program->info.pgm_hash, perm_idx);
        {
            std::unique_lock lk{programs_mutex};
            *it_perm = Program::Module{job.module, std::move(spec)};
        }
        instance.GetDevice().destroyShaderModule(old_module);
        RefreshComputeKey();
    }
    const u64 hash = sel.infos[0]->pgm_hash;
    if (sel.modules[0] != job.module || compute_key.value != job.perm_hash) {
        LOG_WARNING(Render_Vulkan, "Compute shader {:#x}: background pipeline no longer matches",
                    hash);
        big_jobs.erase(job.perm_hash);
        return nullptr;
    }
    job.pipeline->RebindStage(SwStage::Compute, sel.infos[0]);
    auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    it.value() = std::move(job.pipeline);
    ComputePipeline::SerializationSupport sdata{};
    RegisterPipelineData(compute_key, sdata);
    std::printf("Shader %#llx: ready (translated in %.1f s, compiled in %.1f s)\n",
                static_cast<unsigned long long>(hash), job.translate_s, job.compile_s);
    big_jobs.erase(job.perm_hash);
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    bool motion_possible = false;
    bool mask_possible = false;
    {
        u32 bound = 0;
        for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
            bound += (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) ? 1 : 0;
        }
        // dw8port: DW8's G-buffer has 3 targets (Uncharted's 5+).
        const bool gbuffer_like = bound >= 3 && !regs.color_buffers[Shader::MotionVectors::Output] &&
                                  regs.depth_buffer.DepthValid() &&
                                  regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled();
        motion_possible = Shader::MotionVectors::positions_address != 0 && gbuffer_like &&
                          regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
        // dw8port: the strand hair (horse tails and manes, character hair) is the only
        // tessellation + geometry pipeline in DW8's G-buffer (capture 2026-10-21: 5 stages,
        // ps b5592ca7). Its fragment shader marks the motion attachment (hair mask) instead.
        mask_possible = Shader::MotionVectors::mask_enabled && gbuffer_like &&
                        regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs;
    }
    sel.motion = false;
    sel.motion_mask = false;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
        if (vs) {
            // Shaders with a bone palette (motion_history.h). Small skeletons (weapons,
            // props) also include static world pieces: the rasterizer gives those
            // history only while their constants change.
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                if (buffer.Valid() && buffer.GetStride() == 16 &&
                    Motion::ClassifyBufferDw8(buffer.GetSize()) != Motion::BufferRole::Other) {
                    sel.motion = true;
                    break;
                }
            }
        }
        // UC_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes
        // and the selection, to find animated models that the size rule leaves out.
        static const bool select_log = [] {
            const char* value = std::getenv("UC_MOTION_SELECT_LOG");
            return value && value[0] == '1';
        }();
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        // Keep the old broad path available for visual A/B tests.
        static const bool all_motion = [] {
            const char* value = std::getenv("UC_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        if (all_motion) {
            sel.motion = true;
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }
    if (mask_possible) {
        sel.motion_mask = true;
        static std::mutex mask_log_mutex;
        static std::unordered_set<u64> mask_logged;
        {
            const auto* ps = sel.infos[static_cast<u32>(Shader::SwStage::Fragment)];
            std::scoped_lock lock{mask_log_mutex};
            if (ps && mask_logged.insert(ps->pgm_hash).second) {
                std::printf("Hair mask: tessellation/geometry G-buffer pipeline, ps %016llx\n",
                            static_cast<unsigned long long>(ps->pgm_hash));
            }
        }
        if (!RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    if (sel.motion || sel.motion_mask) {
        constexpr u32 mv = Shader::MotionVectors::Output;
        key.motion_vectors = sel.motion ? 1 : 2; // 2: hair mask only (no vertex history)
        key.mrt_mask |= 1u << mv;
        key.num_color_attachments = mv + 1;
        auto& color_buffer = key.color_buffers[mv];
        color_buffer.data_format = AmdGpu::DataFormat::Format32_32_32_32;
        color_buffer.num_format = AmdGpu::NumberFormat::Float;
        color_buffer.swizzle = AmdGpu::IdentityMapping;
        key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        key.color_samples[mv] = 1;
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;
    sel.fetch_shader = std::nullopt;

    Shader::Backend::Bindings binding{};
    // ucport: shader memory guard (vk_gpu_submit.h): a stage whose memory held no code skips the
    // whole draw (set only where the guard took the place of an assertion).
    bool no_code = false;
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto found = UcGpuSubmit::ShaderGuard() ? AmdGpu::TryGetParams(*pgm)
                                                      : AmdGpu::GetParams(*pgm);
        if (!found) {
            UcGpuSubmit::ReportMissingShader(pgm->Address<const void*>(), "no shader binary info");
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            no_code = true;
            return false;
        }
        const auto& params = *found;
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader_;
        std::tie(sel.infos[stage_out_idx], sel.modules[stage_out_idx], fetch_shader_,
                 key.stage_hashes[stage_out_idx]) =
            GetProgram(sel, stage_in, stage_out, params, binding);
        if (!sel.infos[stage_out_idx] && !sel.worker) {
            // Only the shader memory guard makes GetProgram return nothing here (CompileModule).
            no_code = true;
            return false;
        }
        if (fetch_shader_) {
            sel.fetch_shader = fetch_shader_;
        }
        return true;
    };

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);
    if (no_code) {
        return false;
    }

    const auto* fs_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            // dw8port: logged once (every draw of a Dynasty Warriors 8 fire effect).
            static bool gs_logged = false;
            if (!std::exchange(gs_logged, true)) {
                LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported (on-chip GS or "
                                           "stream-out), skipping these draws");
            }
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            // dw8port: logged once (every draw of a Dynasty Warriors 8 fire effect).
            static bool gs_logged = false;
            if (!std::exchange(gs_logged, true)) {
                LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported (on-chip GS or "
                                           "stream-out), skipping these draws");
            }
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        if (no_code) {
            return false;
        }
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }

    const auto* vs_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    if (!UcGpuSubmit::ShaderGuard()) {
        const auto cs_params = AmdGpu::GetParams(cs_pgm);
        std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value) =
            GetProgram(sel, HwStage::Compute, SwStage::Compute, cs_params, binding);
        return true;
    }
    // ucport: shader memory guard (vk_gpu_submit.h): no shader there, or a program whose memory
    // held words that are no instruction (GetProgram returns nothing): the dispatch is skipped.
    const auto cs_found = AmdGpu::TryGetParams(cs_pgm);
    if (!cs_found) {
        UcGpuSubmit::ReportMissingShader(cs_pgm.Address<const void*>(), "no compute shader binary info");
        return false;
    }
    std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, *cs_found, binding);
    return sel.infos[0] != nullptr;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    // ucport: shader memory guard (vk_gpu_submit.h, from dw8xl-pc-port 7f63c1e): a program whose
    // memory holds words that are no instruction (the game rewrites shaders in its pools) is not
    // translated and not cached: the draw is skipped and the shader read again by the next one.
    // With the guard off HoldsIllegalWords is false (the decoder stops the game instead). A
    // shader known to be oversized is not decoded on this thread (see below).
    const u32 illegal_before = Shader::Gcn::IllegalInstructionCount();
    if (!KnownOversized(info.pgm_hash) &&
        Shader::Gcn::HoldsIllegalWords(code.data(), code.size())) {
        UcGpuSubmit::ReportMissingShader(code.data(), "words that are no instruction");
        return {};
    }
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer;

    // dw8port: a shader known to be oversized is not translated here (its translation alone
    // took 26 s: the fire effect / Yellow Turban stage hang). A compute shader is translated and
    // compiled on a background thread; its dispatches are skipped until then.
    const bool compute = info.hw_stage == HwStage::Compute;
    if (KnownOversized(info.pgm_hash)) {
        vk::ShaderModule module = CompileSPV(PlaceholderSpirv(), instance.GetDevice());
        NoteModuleSize(module, OversizedModuleWords + 1);
        if (compute) {
            StartBigShader(info, runtime_info, code, {}, HashCombine(info.pgm_hash, perm_idx));
        }
        return module;
    }

    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    if (UcGpuSubmit::ShaderGuard() && Shader::Gcn::IllegalInstructionCount() != illegal_before) {
        // ucport: its fetch shader held no code and had no earlier good parse (fetch_shader.cpp).
        UcGpuSubmit::ReportMissingShader(code.data(), "fetch shader without code");
        return {};
    }
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    const size_t words = is_patched ? patch->size() : spv.size();
    if (words > OversizedModuleWords && compute && !is_patched) {
        // dw8port: the driver compiles it on a background thread (minutes for megabytes of
        // SPIR-V); its dispatches are skipped until then (NoteModuleSize).
        std::printf("Shader %#llx: %zu MB of SPIR-V\n",
                    static_cast<unsigned long long>(info.pgm_hash), words * 4 >> 20);
        RememberOversized(info.pgm_hash);
        module = CompileSPV(spv, instance.GetDevice());
        StartBigShader(info, runtime_info, {}, module, HashCombine(info.pgm_hash, perm_idx));
    } else if (words > OversizedModuleWords) {
        // dw8port: its dispatches are skipped (NoteModuleSize); the driver gets a placeholder,
        // not megabytes of SPIR-V (a 27 s stall on a Yellow Turban stage).
        std::printf("Shader %#llx: %zu MB of SPIR-V, not compiled (its dispatches are skipped)\n",
                    static_cast<unsigned long long>(info.pgm_hash), words * 4 >> 20);
        RememberOversized(info.pgm_hash);
        module = CompileSPV(PlaceholderSpirv(), instance.GetDevice());
    } else if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        module = CompileSPV(spv, instance.GetDevice());
    }
    NoteModuleSize(module, words);

    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

PipelineCache::Result PipelineCache::GetProgram(PipelineSelection& sel, HwStage hw_stage,
                                                SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    auto runtime_info = BuildRuntimeInfo(sel, hw_stage, sw_stage);
    if (hw_stage == HwStage::Fragment && params.hash == UcPasses::Dw8DofCocHash) {
        // dw8port: the depth of field strength, a shader variant per 10% step.
        runtime_info.hw.fs.dw8_dof_reduce =
            static_cast<u8>(10 - std::lround(UcPasses::DofStrength() * 10.0f));
    }
    if (sel.worker) {
        // ucport: draw-preparation worker: look up only, with the worker's own Info copy.
        auto& worker = *sel.worker;
        std::shared_lock lk{programs_mutex};
        const auto found_program = program_cache.find(params.hash);
        if (found_program == program_cache.end() || !found_program->second->info_template) {
            worker.failed = true;
            return {};
        }
        const Program* program = found_program->second.get();
        auto [it_info, new_info] = worker.infos.try_emplace(program, *program->info_template);
        auto& info = it_info->second;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        // The walk of resource tables and the fetch shader parse read guest memory through
        // pointers in the registers; ahead of the GPU thread that memory may already be
        // reused. A fault returns here (runtime_fault_recover) and the draw is left to the GPU
        // thread. A jump out of the specialization leaks its partial allocations (rare).
        sigjmp_buf recover;
        if (sigsetjmp(recover, 0)) {
            worker.failed = true;
            return {};
        }
        runtime_fault_recover = &recover;
        info.RefreshFlatBuf();
        auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        runtime_fault_recover = nullptr;
        const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
        if (it == program->modules.end()) {
            worker.failed = true;
            return {};
        }
        info.AddBindings(binding);
        const size_t perm_idx = std::distance(program->modules.begin(), it);
        worker.stages.push_back(
            {program, params.hash, hw_stage, info.pgm_base, &info.flattened_ud_buf});
        return std::make_tuple(&info, it->module, it->spec.fetch_shader_data,
                               HashCombine(params.hash, perm_idx));
    }

    auto it_pgm = program_cache.find(params.hash); // this thread is the only writer
    if (it_pgm == program_cache.end()) {
        auto new_program = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto start = binding;
        const auto module =
            CompileModule(new_program->info, runtime_info, params.code, 0, binding);
        if (!module) {
            return {}; // ucport: shader memory guard: nothing cached, the draw is skipped
        }
        auto spec = Shader::StageSpecialization(new_program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(new_program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        new_program->AddPermut(module, std::move(spec));
        new_program->info_template = std::make_unique<Shader::Info>(new_program->info);
        Program* program = new_program.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
        }
        return std::make_tuple(&program->info, module, program->modules[0].spec.fetch_shader_data,
                               perm_hash);
    }

    auto& program = it_pgm.value();
    if (!program->info_template) {
        // Programs loaded by the pipeline cache warm-up get their template on first use.
        std::unique_lock lk{programs_mutex};
        program->info_template = std::make_unique<Shader::Info>(program->info);
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // ucport: consecutive draws of a program almost always use the same permutation.
    auto it = program->last_used < program->modules.size() &&
                      program->modules[program->last_used].spec == spec
                  ? program->modules.begin() + program->last_used
                  : std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it != program->modules.end()) {
        program->last_used = std::distance(program->modules.begin(), it);
    }
    if (it == program->modules.end()) {
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);
        if (!module) {
            return {}; // ucport: shader memory guard: nothing cached, the draw is skipped
        }

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        std::unique_lock lk{programs_mutex};
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
        if (!metas_without_sharps.empty() && metas_without_sharps.erase(perm_hash)) {
            // dw8port: this draw's descriptors complete the entry for the shader prebuild.
            RegisterShaderMeta(info, it->spec.fetch_shader_data, it->spec, perm_hash, perm_idx);
        }
    }
    return std::make_tuple(&program->info, module,
                           program->modules[perm_idx].spec.fetch_shader_data, perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan
