// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <miniz.h>
#include "common/hash.h"
#include "common/serdes.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/recompiler.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
// ucport: UC_DMA_TABLES compiles shaders differently: its cache entries carry other versions
// (switching the mode rebuilds the cache instead of loading the other mode's shaders).
static const u32 ModeOffset = UcWalkerPatch::DmaTables() ? 1000u : 0u;
static const u32 ShaderBinaryVersion = 7u + ModeOffset; // ucport: interpolated integer fix (Pascal)
static const u32 ShaderMetaVersion = 10u + ModeOffset; // ucport: SRT dma_mask_base_dw
static const u32 PipelineKeyVersion = 5u + ModeOffset; // ucport: Info layout (needs_native)
} // namespace Serialization

namespace Vulkan {

/// dw8port: set while the shader prebuild reads recipe entries (see PrebuildFromRecipe).
thread_local bool g_prebuild_reading = false;

/// dw8port: starts the vertex-buffer descriptor block at the end of a .meta ("SHRP"). Older
/// entries end before it (some with one stray byte, so its presence is not the end of data).
constexpr u32 SharpsMagic = 0x50524853;

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    // dw8port (after the CTR port): the vertex buffer descriptors the fetch shader reads through a
    // pointer in the user data. Translation reads them (number conversion and swizzle), so the
    // shader prebuild needs them to translate this permutation again away from the game. Older
    // entries end before this block (LoadShaderMeta).
    std::vector<Shader::Info::ReplaySharp> sharps;
    if (fetch_shader_data) {
        for (const auto& attrib : fetch_shader_data->attributes) {
            const auto buffer = info.ReadUdReg<AmdGpu::Buffer>(attrib.sgpr_base, attrib.dword_offset);
            Shader::Info::ReplaySharp sharp{attrib.sgpr_base, attrib.dword_offset, {}};
            std::memcpy(sharp.dwords.data(), &buffer, std::min(sizeof(buffer), sizeof(sharp.dwords)));
            sharps.push_back(sharp);
        }
    }
    Serialization::Writer extra{ar};
    extra.Write(SharpsMagic);
    extra.Write(static_cast<u32>(sharps.size()));
    for (const auto& sharp : sharps) {
        extra.Write(&sharp, sizeof(sharp));
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx,
                    std::optional<std::vector<Shader::Info::ReplaySharp>>* sharps = nullptr) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);

    spec.Deserialize(ar);
    info.Deserialize(ar);
    if (sharps) {
        // dw8port: absent in entries written before the descriptors were recorded.
        sharps->reset();
        u32 magic{};
        if (ar.Remaining() >= 2 * sizeof(u32)) {
            Serialization::Reader{ar}.Read(magic);
        }
        if (magic == SharpsMagic) {
            Serialization::Reader extra{ar};
            u32 count{};
            extra.Read(count);
            if (count > 64 || ar.Remaining() < count * sizeof(Shader::Info::ReplaySharp)) {
                return false;
            }
            auto& list = sharps->emplace(count);
            for (auto& sharp : list) {
                extra.Read(&sharp, sizeof(sharp));
            }
        }
    }

    // Motion vertex shaders embed session-local buffer device addresses. They must be
    // recompiled for the current allocation, never loaded from a previous process.
    if (info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_vectors) {
        return false;
    }

    // dw8port (from the CTR port): only the vertex stage carries a fetch shader. Stages are loaded
    // in SwStage order (vertex before geometry): an unconditional assignment let a geometry stage
    // clear the fetch shader the vertex stage had just set, and preloaded pipelines with a geometry
    // shader were built without vertex inputs.
    if (spec.fetch_shader_data) {
        fetch_shader_data = spec.fetch_shader_data;
    }
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    // dw8port: a load that failed halfway (a motion vertex shader is never reused) left its stages
    // here, and the next pipeline without a pixel shader was built with the failed one's: the
    // strand hair's setup draw stopped writing and tails stretched across the screen.
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        return false;
    }

    if (oversized_modules.contains(static_cast<VkShaderModule>(sel.modules[0]))) {
        // dw8port: creating it can take minutes: on a background thread.
        StartBigShader(*sel.infos[0], {}, {}, sel.modules[0], compute_key.value);
        sel.infos.fill(nullptr);
        sel.modules.fill(nullptr);
        return true;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    it.value() =
        std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile, *pipeline_cache,
                                          compute_key, *sel.infos[0], sel.modules[0], sdata, true);

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    // dw8port: a load that failed halfway (a motion vertex shader is never reused) left its stages
    // here, and the next pipeline without a pixel shader was built with the failed one's: the
    // strand hair's setup draw stopped writing and tails stretched across the screen.
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    sel.graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            return false;
        }
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    ASSERT(is_new);

    it.value() = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
        sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    std::optional<std::vector<Shader::Info::ReplaySharp>> sharps;
    if (!LoadShaderMeta(ar, program->info, sel.fetch_shader, spec, perm_idx, &sharps)) {
        return false;
    }
    if (program->info.has_fetch_shader && !sharps) {
        metas_without_sharps.insert(HashCombine(program->info.pgm_hash, u64{perm_idx}));
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.empty()) {
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        // dw8port: an oversized module's dispatches are skipped (NoteModuleSize): a compute
        // shader's until its pipeline is compiled in the background (LoadComputePipeline), a
        // graphics stage gets a placeholder.
        const bool placeholder = spv.size() > OversizedModuleWords &&
                                 program->info.hw_stage != Shader::HwStage::Compute;
        module = CompileSPV(placeholder ? PlaceholderSpirv() : std::span<const u32>(spv),
                            instance.GetDevice());
        NoteModuleSize(module, spv.size());
        it_pgm.value() = std::move(program);
    } else {
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module;
        } else {
            module = CompileSPV(spv, instance.GetDevice());
        }
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;

    return true;
}

// dw8port: the shader prebuild, after the CTR port's (github.com/Ryu7w7/OCTR-NitroFueled-PC,
// SacredFire). A new player's first battles stop for tens to hundreds of milliseconds whenever a
// shader or pipeline is met for the first time. A recipe (UC_SHADER_RECIPE: a zip of the .meta and
// .key entries of long play sessions; no game code, and nothing in it depends on the GPU) and the
// GCN code of the game's shaders from the player's own files (tools/dw8_gcn_shaders.py,
// UC_GCN_SHADERS) let the first start on a GPU and driver translate every recipe entry again with
// this GPU's profile, check it with the driver and save it in the player's cache, which WarmUp then
// loads as always. Shaders the player's cache already has stay as they are, and a pipeline the
// driver rejects is left out: the game compiles anything missing during play, as before.
namespace {

std::filesystem::path EnvPath(const char* name) {
#ifdef _WIN32
    const std::wstring wide(name, name + std::strlen(name));
    const wchar_t* value = _wgetenv(wide.c_str());
#else
    const char* value = std::getenv(name);
#endif
    return value && *value ? std::filesystem::path{value} : std::filesystem::path{};
}

bool ReadWhole(const std::filesystem::path& path, std::vector<u8>& out) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(file), {});
    return true;
}

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream file{path};
    return file ? std::string(std::istreambuf_iterator<char>(file), {}) : std::string{};
}

void WriteText(const std::filesystem::path& path, const std::string& text, bool append = false) {
    std::ofstream file{path, append ? std::ios::app : std::ios::trunc};
    file << text;
}

/// tools/dw8_gcn_shaders.py: "BBGCN002", u32 count, u32 0, count x {u64 hash, u32 offset,
/// u32 bytes, u32 type, u32 0}, then the code of each shader. A geometry shader and its copy
/// shader (type 6) share a hash: copy shaders are kept apart.
struct GcnPack {
    static constexpr u32 CopyShaderType = 6;
    std::vector<u8> data;
    std::unordered_map<u64, std::span<const u32>> code;
    std::unordered_map<u64, std::span<const u32>> copy_code;

    bool Load(const std::filesystem::path& path) {
        constexpr size_t EntrySize = 24;
        if (!ReadWhole(path, data) || data.size() < 16 ||
            std::memcmp(data.data(), "BBGCN002", 8) != 0) {
            return false;
        }
        u32 count{};
        std::memcpy(&count, data.data() + 8, sizeof(count));
        if (16 + u64{count} * EntrySize > data.size()) {
            return false;
        }
        for (u32 i = 0; i < count; ++i) {
            const u8* entry = data.data() + 16 + u64{i} * EntrySize;
            u64 hash{};
            u32 offset{}, bytes{}, type{};
            std::memcpy(&hash, entry, 8);
            std::memcpy(&offset, entry + 8, 4);
            std::memcpy(&bytes, entry + 12, 4);
            std::memcpy(&type, entry + 16, 4);
            if (offset % 4 || bytes % 4 || bytes == 0 || u64{offset} + bytes > data.size()) {
                return false;
            }
            const std::span shader{reinterpret_cast<const u32*>(data.data() + offset), bytes / 4};
            (type == CopyShaderType ? copy_code : code).emplace(hash, shader);
        }
        return true;
    }
};

} // namespace

void PipelineCache::PrebuildFromRecipe() {
    auto& db = Storage::DataBase::Instance();
    const auto dir = db.FolderPath();
    const auto recipe_path = EnvPath("UC_SHADER_RECIPE");
    const auto gcn_path = EnvPath("UC_GCN_SHADERS");
    if (dir.empty() || recipe_path.empty() || gcn_path.empty()) {
        return;
    }
    std::vector<u8> recipe;
    mz_zip_archive zip{};
    if (!ReadWhole(recipe_path, recipe) ||
        !mz_zip_reader_init_mem(&zip, recipe.data(), recipe.size(), 0)) {
        std::printf("Shaders: the shader recipe %s could not be read\n",
                    recipe_path.string().c_str());
        return;
    }
    struct ZipEnd {
        mz_zip_archive* zip;
        ~ZipEnd() {
            mz_zip_reader_end(zip);
        }
    } zip_end{&zip};
    const u32 files = mz_zip_reader_get_num_files(&zip);

    // This recipe with this build's formats: done once per cache (a new GPU, driver or port build
    // clears the cache, and so the marker).
    u64 id = 0xcbf29ce484222325ull ^ (u64{Serialization::ShaderBinaryVersion} << 40) ^
             (u64{Serialization::ShaderMetaVersion} << 20) ^ Serialization::PipelineKeyVersion;
    for (u32 i = 0; i < files; ++i) {
        mz_zip_archive_file_stat stat{};
        if (mz_zip_reader_file_stat(&zip, i, &stat)) {
            id = (id ^ stat.m_crc32 ^ (u64{stat.m_uncomp_size} << 32)) * 0x100000001b3ull;
        }
    }
    recipe_id = id;
    const std::string id_text = fmt::format("{:016x}", id);
    const auto marker = dir / "recipe.done";
    if (ReadText(marker).starts_with(id_text)) {
        return; // prepared before
    }

    // An entry that stopped the game while it was translated is left out from then on.
    const auto attempt = dir / "recipe.attempt";
    const auto bad_list = dir / "recipe.bad";
    std::unordered_set<u32> bad;
    if (const auto text = ReadText(attempt); text.starts_with(id_text + " ")) {
        WriteText(bad_list, text + "\n", true);
    }
    {
        std::ifstream list{bad_list};
        std::string line_id;
        u32 index{};
        while (list >> line_id >> index) {
            if (line_id == id_text) {
                bad.insert(index);
            }
        }
    }

    GcnPack pack;
    if (!pack.Load(gcn_path)) {
        std::printf("Shaders: no game shaders at %s; the recipe waits for the next start\n",
                    gcn_path.string().c_str());
        return;
    }

    // Programs the player's cache already has (entries of this build's format): theirs stay,
    // and recipe pipelines using them are left out, so no permutation lists get mixed.
    std::unordered_set<u64> own;
    std::unordered_set<std::string> own_keys;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const auto name = entry.path().filename().string();
        if (name.ends_with(".key")) {
            own_keys.insert(name);
            continue;
        }
        if (!name.ends_with(".spv")) {
            continue;
        }
        char* end{};
        const u64 pgm = std::strtoull(name.c_str(), &end, 16);
        if (!end || *end != '_') {
            continue;
        }
        const u64 perm = std::strtoull(end + 1, nullptr, 10);
        std::ifstream meta{dir / fmt::format("{:#018x}.meta", HashCombine(pgm, perm)),
                           std::ios::binary};
        u32 versions[2]{};
        if (meta.read(reinterpret_cast<char*>(versions), sizeof(versions)) &&
            versions[0] == Serialization::ShaderMetaVersion &&
            versions[1] == Serialization::ShaderBinaryVersion) {
            own.insert(pgm);
        }
    }

    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    const auto started = Clock::now();
    u32 metas = 0;
    for (u32 i = 0; i < files; ++i) {
        char name[MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE]{};
        mz_zip_reader_get_filename(&zip, i, name, sizeof(name));
        metas += std::string_view{name}.ends_with(".meta");
    }
    // UC_SHADER_RECIPE_THREADS=N (default 1: one thread, as before): the translations run on N
    // threads, each with its own pools and recorded draw state (Shader::Info::replay is per
    // thread). The driver check and the cache writes stay on this thread.
    u32 threads = 1;
    if (const auto env = EnvPath("UC_SHADER_RECIPE_THREADS").string(); !env.empty()) {
        threads = std::clamp<u32>(static_cast<u32>(std::strtoul(env.c_str(), nullptr, 10)), 1u,
                                  32u);
    }
    std::printf("Shaders: preparing %u shaders of the recipe for this GPU (once%s)\n", metas,
                threads > 1 ? fmt::format(", {} threads", threads).c_str() : "");
    std::fflush(stdout);

    // Three steps: (1) this thread reads the entries and keeps those this cache lacks and the
    // game's files provide; (2) they are translated (this thread, or the worker threads);
    // (3) this thread has the driver check each module and saves the entry.
    struct Job {
        u32 index{}; ///< zip entry (recipe.attempt / recipe.bad)
        u64 perm_hash{};
        size_t perm_idx{};
        Shader::Info rec{}; ///< as recorded
        Shader::StageSpecialization spec{};
        std::optional<std::vector<Shader::Info::ReplaySharp>> sharps;
        Shader::RuntimeInfo runtime_info{};
        std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
        std::span<const u32> code;
        std::optional<Shader::Info> info; ///< as translated
        std::vector<u32> spv;
        bool same = false;
    };
    std::deque<Job> jobs; // stable addresses: the replay and the user data point into them
    std::unordered_set<u64> built; // permutation hashes saved by this pass
    u32 n_built = 0, n_theirs = 0, n_missing = 0, n_skipped = 0, n_failed = 0, n_big = 0;
    for (u32 i = 0; i < files; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat) ||
            !std::string_view{stat.m_filename}.ends_with(".meta")) {
            continue;
        }
        if (bad.contains(i)) {
            ++n_failed;
            continue;
        }
        const u64 perm_hash = std::strtoull(stat.m_filename, nullptr, 16);
        std::vector<u8> blob(stat.m_uncomp_size);
        if (!mz_zip_reader_extract_to_mem(&zip, i, blob.data(), blob.size(), 0)) {
            ++n_skipped;
            continue;
        }
        Shader::Info rec{};
        std::optional<Shader::Gcn::FetchShaderData> fetch{};
        Shader::StageSpecialization spec{};
        size_t perm_idx{};
        std::optional<std::vector<Shader::Info::ReplaySharp>> sharps;
        g_prebuild_reading = true;
        Serialization::Archive ar{std::move(blob)};
        const bool loaded = LoadShaderMeta(ar, rec, fetch, spec, perm_idx, &sharps);
        g_prebuild_reading = false;
        const u64 pgm = rec.pgm_hash;
        if (!loaded || HashCombine(pgm, u64{perm_idx}) != perm_hash ||
            rec.flattened_ud_buf.size() < Shader::ShaderParams::NumShaderUserData ||
            (rec.has_fetch_shader && (!spec.fetch_shader_data || !sharps)) ||
            // Tessellation constants are read from game memory while translating.
            rec.sw_stage == Shader::SwStage::TessellationControl ||
            rec.sw_stage == Shader::SwStage::TessellationEval) {
            ++n_skipped;
            continue;
        }
        if (own.contains(pgm)) {
            ++n_theirs;
            continue;
        }
        if (IsKnownOversizedShader(pgm)) {
            ++n_big; // minutes to compile: made in the background when the game meets it
            continue;
        }
        const auto code = pack.code.find(pgm);
        if (code == pack.code.end()) {
            ++n_missing;
            continue;
        }
        auto runtime_info = spec.runtime_info;
        if (rec.hw_stage == Shader::HwStage::Geometry) {
            // A geometry shader's translation reads its copy shader (recorded as a game address).
            const auto copy = pack.copy_code.find(runtime_info.hw.gs.vs_copy_hash);
            if (copy == pack.copy_code.end()) {
                ++n_missing;
                continue;
            }
            runtime_info.hw.gs.vs_copy = copy->second;
        }
        Job& job = jobs.emplace_back();
        job.index = i;
        job.perm_hash = perm_hash;
        job.perm_idx = perm_idx;
        job.rec = rec;
        job.spec = spec;
        job.sharps = sharps;
        job.runtime_info = runtime_info;
        job.code = code->second;
        std::copy_n(job.rec.flattened_ud_buf.begin(), job.user_data.size(),
                    job.user_data.begin());
    }

    // recipe.attempt names the entries being translated: should the game die in one, the next
    // start leaves them out (recipe.bad).
    std::mutex attempt_mutex;
    std::unordered_set<u32> in_flight;
    const auto write_attempt = [&] { // attempt_mutex held
        std::string text;
        for (const u32 index : in_flight) {
            text += fmt::format("{} {}\n", id_text, index);
        }
        WriteText(attempt, text);
    };
    std::atomic<u32> next_job{0}, done_jobs{0};
    std::mutex report_mutex;
    auto last_report = started;
    const auto translate_jobs = [&](Shader::Pools& job_pools) {
        for (;;) {
            const u32 k = next_job.fetch_add(1);
            if (k >= jobs.size()) {
                return;
            }
            Job& job = jobs[k];
            {
                std::scoped_lock lock{attempt_mutex};
                in_flight.insert(job.index);
                write_attempt();
            }
            const Shader::ShaderParams params{
                .user_data = job.user_data, .code = job.code, .hash = job.rec.pgm_hash};
            job.info.emplace(job.rec.hw_stage, job.rec.sw_stage, params);
            const Shader::Info::Replay replay{
                &job.rec.flattened_ud_buf, &job.spec.fetch_shader_data,
                job.sharps ? std::span<const Shader::Info::ReplaySharp>{*job.sharps}
                           : std::span<const Shader::Info::ReplaySharp>{}};
            Shader::Info::replay = &replay;
            auto binding = job.spec.start;
            {
                auto program = Shader::TranslateProgram(job.code, job_pools, *job.info,
                                                        job.runtime_info, profile);
                job.spv = Shader::Backend::SPIRV::EmitSPIRV(profile, job.runtime_info, program,
                                                            binding);
            }
            job_pools.ReleaseContents();
            Shader::Info::replay = nullptr;

            // The program must come out as recorded (its resources are what the specialization
            // and the pipelines were made for).
            const auto& info = *job.info;
            const auto& rec = job.rec;
            job.same = !job.spv.empty() && !replay.missed && !info.translation_failed &&
                       info.buffers.size() == rec.buffers.size() &&
                       info.images.size() == rec.images.size() &&
                       info.samplers.size() == rec.samplers.size() &&
                       info.fmasks.size() == rec.fmasks.size() &&
                       info.ud_mask.mask == rec.ud_mask.mask &&
                       info.has_fetch_shader == rec.has_fetch_shader &&
                       info.flattened_ud_buf.size() == rec.flattened_ud_buf.size();
            {
                std::scoped_lock lock{attempt_mutex};
                in_flight.erase(job.index);
                write_attempt();
            }
            const u32 n = done_jobs.fetch_add(1) + 1;
            std::scoped_lock lock{report_mutex};
            if (const auto now = Clock::now(); now - last_report >= 2s) {
                last_report = now;
                const double elapsed = std::chrono::duration<double>(now - started).count();
                std::printf("Shaders: %u of %zu translated, %.0f s (about %.0f s left)\n", n,
                            jobs.size(), elapsed, elapsed * double(jobs.size() - n) / n);
                std::fflush(stdout);
            }
        }
    };
    if (threads > 1 && jobs.size() > 1) {
        std::vector<std::thread> workers;
        const size_t count = std::min<size_t>(threads, jobs.size());
        for (size_t t = 0; t < count; ++t) {
            workers.emplace_back([&] {
                Shader::Pools job_pools;
                translate_jobs(job_pools);
            });
        }
        for (auto& worker : workers) {
            worker.join();
        }
    } else {
        translate_jobs(pools);
    }

    for (Job& job : jobs) {
        if (!job.same || job.spv.size() > OversizedModuleWords) {
            ++n_failed;
            continue;
        }
        // WarmUp takes a module as it is: the driver checks it here.
        auto [result, module] = instance.GetDevice().createShaderModule(
            {.codeSize = job.spv.size() * sizeof(u32), .pCode = job.spv.data()});
        if (result != vk::Result::eSuccess) {
            ++n_failed;
            continue;
        }
        instance.GetDevice().destroyShaderModule(module);

        // RegisterShaderMeta reads the fetch shader's descriptors: from the recording.
        const Shader::Info::Replay replay{
            &job.rec.flattened_ud_buf, &job.spec.fetch_shader_data,
            job.sharps ? std::span<const Shader::Info::ReplaySharp>{*job.sharps}
                       : std::span<const Shader::Info::ReplaySharp>{}};
        Shader::Info::replay = &replay;
        RegisterShaderMeta(*job.info, job.spec.fetch_shader_data, job.spec, job.perm_hash,
                           job.perm_idx);
        Shader::Info::replay = nullptr;
        RegisterShaderBinary(std::move(job.spv), job.rec.pgm_hash, job.perm_idx);
        built.insert(job.perm_hash);
        ++n_built;
    }
    jobs.clear();
    std::filesystem::remove(attempt, ec);
    db.Flush();
    const auto translated = Clock::now();

    // The recipe's pipelines whose shaders were all prepared here. Each is created once now (the
    // driver keeps it in its own cache): one the driver rejects is not saved.
    u32 n_keys = 0, n_keys_skipped = 0;
    for (u32 i = 0; i < files; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat) ||
            !std::string_view{stat.m_filename}.ends_with(".key")) {
            continue;
        }
        const std::string name{stat.m_filename};
        if (own_keys.contains(name)) {
            continue;
        }
        std::vector<u8> blob(stat.m_uncomp_size);
        if (!mz_zip_reader_extract_to_mem(&zip, i, blob.data(), blob.size(), 0)) {
            ++n_keys_skipped;
            continue;
        }
        bool usable = false, compute = false;
        {
            Serialization::Archive ar{std::vector<u8>{blob}};
            Serialization::Reader reader{ar};
            u32 version{}, is_compute{};
            reader.Read(version);
            reader.Read(is_compute);
            compute = is_compute != 0;
            if (version == Serialization::PipelineKeyVersion) {
                if (compute) {
                    ComputePipelineKey key{};
                    key.Deserialize(ar);
                    usable = built.contains(key.value) && !compute_pipelines.contains(key);
                } else {
                    GraphicsPipelineKey key{};
                    key.Deserialize(ar);
                    usable = !graphics_pipelines.contains(key);
                    for (const u64 hash : key.stage_hashes) {
                        usable &= hash == 0 || built.contains(hash);
                    }
                }
            }
        }
        if (!usable) {
            ++n_keys_skipped;
            continue;
        }
        bool created = false;
        {
            Serialization::Archive ar{std::vector<u8>{blob}};
            Serialization::Reader reader{ar};
            u32 version{}, is_compute{};
            reader.Read(version);
            reader.Read(is_compute);
            created = compute ? LoadComputePipeline(ar) : LoadGraphicsPipeline(ar);
        }
        sel.infos.fill(nullptr);
        sel.modules.fill(nullptr);
        sel.fetch_shader.reset();
        if (!created) {
            ++n_keys_skipped;
            continue;
        }
        db.Save(Storage::BlobType::PipelineKey, name.substr(0, name.size() - 4), std::move(blob));
        ++n_keys;
        if (const auto now = Clock::now(); now - last_report >= 2s) {
            last_report = now;
            std::printf("Shaders: %u pipelines created, %.0f s\n", n_keys,
                        std::chrono::duration<double>(now - translated).count());
            std::fflush(stdout);
        }
    }
    db.Flush();

    // Everything is created again from the cache by WarmUp (fast now: the driver has them).
    graphics_pipelines.clear();
    compute_pipelines.clear();
    std::unordered_set<VkShaderModule> modules;
    for (const auto& [_, program] : program_cache) {
        if (!program) {
            continue;
        }
        for (const auto& permutation : program->modules) {
            if (permutation.module) {
                modules.insert(VkShaderModule(permutation.module));
            }
        }
    }
    for (const VkShaderModule module : modules) {
        instance.GetDevice().destroyShaderModule(vk::ShaderModule{module});
    }
    program_cache.clear();
    oversized_modules.clear();
    metas_without_sharps.clear();

    WriteText(marker, id_text + "\n");
    const auto now = std::chrono::steady_clock::now();
    std::printf("Shaders: recipe prepared in %.1f s: %u shaders in %.1f s (%u already in the cache, "
                "%u not in this game's files, %u not usable, %u failed, %u large ones left for the "
                "background), %u pipelines in %.1f s (%u left out)\n",
                std::chrono::duration<double>(now - started).count(), n_built,
                std::chrono::duration<double>(translated - started).count(), n_theirs, n_missing,
                n_skipped, n_failed, n_big, n_keys,
                std::chrono::duration<double>(now - translated).count(), n_keys_skipped);
    std::fflush(stdout);
}

void PipelineCache::WarmUp() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    const auto warmup_started = std::chrono::steady_clock::now();

    Storage::DataBase::Instance().Open();

    // Check if cache is compatible
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        // dw8port: a new cache gets the recipe's shaders and pipelines first.
        if (!EmulatorSettings.IsPipelineCacheArchived()) {
            PrebuildFromRecipe();
            LoadCachedPipelines(warmup_started);
        }
        return;
    }
    if (profile_data.size() != sizeof(Shader::Profile)) {
        LOG_WARNING(Render, "Pipeline cache profile has unexpected size ({} != {})",
                    profile_data.size(), sizeof(Shader::Profile));
    }
    Shader::Profile cached_profile{};
    if (profile_data.size() == sizeof(Shader::Profile)) {
        std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
    }
    if (profile_data.size() != sizeof(Shader::Profile) || cached_profile != profile) {
        // ucport: upstream closed the cache for the session here, so it was never rewritten
        // and every later session compiled every shader again (stutters on each new area).
        // Start a fresh cache for this build and GPU instead.
        LOG_WARNING(Render, "Pipeline cache isn't compatible with current system: rebuilding it");
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();
        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        if (!EmulatorSettings.IsPipelineCacheArchived()) {
            PrebuildFromRecipe();
            LoadCachedPipelines(warmup_started);
        }
        return;
    }

    // dw8port: a cache without this recipe gets the shaders it lacks (once per recipe).
    PrebuildFromRecipe();
    LoadCachedPipelines(warmup_started);
}

void PipelineCache::LoadCachedPipelines(std::chrono::steady_clock::time_point warmup_started) {
    u32 num_pipelines{};
    u32 num_total_pipelines{};

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;

            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            bool result{};
            if (is_compute) {
                result = LoadComputePipeline(ar);
            } else {
                result = LoadGraphicsPipeline(ar);
            }

            if (result) {
                ++num_pipelines;
            }
        });

    LOG_INFO(Render, "Preloaded {} pipelines", num_pipelines);
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s (at start, before the window)",
                num_pipelines, num_total_pipelines,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - warmup_started)
                    .count());
    std::puts("");
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        const auto code = ar.CurrPtr();
        ar.Advance(walker_func_size);
        // dw8port: the shader prebuild reads recipe entries only to translate them again; their
        // walkers would fill the walker code buffer for nothing.
        walker_func = Vulkan::g_prebuild_reading ? nullptr : RegisterWalkerCode(code, walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (fetch_shader_data) {
        spec.Write(sizeof(*fetch_shader_data));
        fetch_shader_data->Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
