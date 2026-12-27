// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: speculative draw preparation on worker threads (see vk_draw_prep.h).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ucport_threads.h"
#include "ucport_draw_cost.h"
#include "ucport_toggles.h"
#include "common/thread.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include <xxhash.h>

namespace Vulkan {

namespace {

bool IsDirectDraw(AmdGpu::PM4ItOpcode opcode) {
    using AmdGpu::PM4ItOpcode;
    return opcode == PM4ItOpcode::DrawIndex2 || opcode == PM4ItOpcode::DrawIndexOffset2 ||
           opcode == PM4ItOpcode::DrawIndexAuto;
}

/// Walks the type-3 packets of a command buffer (type-2 padding skipped).
template <typename Func>
void ForEachPacket(std::span<const u32> commands, Func&& func) {
    for (size_t at = 0; at < commands.size();) {
        const auto* header = reinterpret_cast<const AmdGpu::PM4Header*>(commands.data() + at);
        if (header->type == 2) {
            ++at;
            continue;
        }
        if (header->type != 3) {
            return;
        }
        const size_t words = header->type3.NumWords() + 1;
        if (at + words > commands.size()) {
            return;
        }
        func(header);
        at += words;
    }
}

u32 DefaultWorkerCount() {
    if (const char* env = std::getenv("UC_PREP_WORKERS")) {
        return static_cast<u32>(std::clamp(std::atoi(env), 0, 16));
    }
    // Workers are SCHED_IDLE and claim whole buffers, so more of them only use more idle
    // cores: half the hardware threads (Steam Deck 4, 16-thread desktop 8).
    return std::clamp<u32>(UcThreads::Available() / 2, 1, 8);
}

/// Flattened user data of one submission: chunks never move, so the GPU thread can read a
/// prepared draw's data while the worker keeps appending.
struct FlatArena {
    static constexpr size_t ChunkWords = 16 * 1024;
    std::vector<std::unique_ptr<u32[]>> chunks;
    size_t used = ChunkWords;

    const u32* Append(const std::vector<u32>& data) {
        return AppendArray(data.data(), data.size());
    }

    /// Trivially copyable elements, 8-byte aligned (sharps hold u64 bit fields).
    template <typename T>
    const T* AppendArray(const T* data, size_t count) {
        static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 8);
        const size_t words = (count * sizeof(T) + sizeof(u32) - 1) / sizeof(u32);
        used = (used + 1) & ~size_t(1);
        if (chunks.empty() || words > ChunkWords - std::min(used, ChunkWords)) {
            chunks.push_back(std::make_unique<u32[]>(std::max(ChunkWords, words)));
            used = 0;
        }
        u32* dst = chunks.back().get() + used;
        if (count) {
            std::memcpy(dst, data, count * sizeof(T));
        }
        used += words;
        return reinterpret_cast<const T*>(dst);
    }
};

/// Reads the stage's resource sharps from the worker's flattened user data, so the GPU thread
/// only binds them (the sharp fetches and texture-description hashing were ~7% of it).
void PrepareResources(const Shader::Info& info, PreparedStage& stage, FlatArena& arena) {
    thread_local std::vector<AmdGpu::Image> images;
    thread_local std::vector<u64> hashes;
    thread_local std::vector<AmdGpu::Sampler> samplers;
    thread_local std::vector<AmdGpu::Buffer> buffers;
    images.clear();
    hashes.clear();
    samplers.clear();
    buffers.clear();
    for (const auto& res : info.images) {
        images.push_back(res.GetSharp(info));
        hashes.push_back(ImageDescHash(images.back(), res));
    }
    for (const auto& res : info.samplers) {
        samplers.push_back(res.GetSharp(info));
    }
    for (const auto& res : info.buffers) {
        buffers.push_back(res.IsSpecial() ? AmdGpu::Buffer::Null() : res.GetSharp(info));
    }
    stage.image_sharps = arena.AppendArray(images.data(), images.size());
    stage.image_hashes = arena.AppendArray(hashes.data(), hashes.size());
    stage.sampler_sharps = arena.AppendArray(samplers.data(), samplers.size());
    stage.buffer_sharps = arena.AppendArray(buffers.data(), buffers.size());
    stage.num_images = static_cast<u32>(images.size());
    stage.num_samplers = static_cast<u32>(samplers.size());
    stage.num_buffers = static_cast<u32>(buffers.size());
}

/// Rasterizer::BindVertexBuffers' pure part (GraphicsPipeline::GetVertexInputs for the dynamic
/// vertex input path, and the merge of the stream memory into ranges).
void PrepareVertexInputs(const Shader::Info& vs, const Shader::Gcn::FetchShaderData& fetch,
                         const AmdGpu::Regs& regs, PreparedVertexInputs& out, FlatArena& arena) {
    using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
    thread_local std::vector<vk::VertexInputAttributeDescription2EXT> attributes;
    thread_local std::vector<vk::VertexInputBindingDescription2EXT> bindings;
    thread_local std::vector<AmdGpu::Buffer> buffers;
    thread_local std::vector<PreparedVertexInputs::Range> ranges, merged;
    thread_local std::vector<u8> range_index;
    attributes.clear();
    bindings.clear();
    buffers.clear();
    ranges.clear();
    merged.clear();
    range_index.clear();
    for (const auto& attrib : fetch.attributes) {
        const auto step_rate = attrib.GetStepRate();
        const auto buffer = attrib.GetSharp(vs);
        // The V# may come from user data the guest is still writing: an unknown format leaves
        // the inputs to the GPU thread, which reads them once the draw is submitted (the
        // assertion in SurfaceFormat stopped the process here).
        const vk::Format format =
            LiverpoolToVK::TrySurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        if (format == vk::Format::eUndefined &&
            buffer.GetDataFmt() != AmdGpu::DataFormat::FormatInvalid) {
            out.valid = false;
            return;
        }
        attributes.push_back({
            .location = attrib.semantic,
            .binding = attrib.semantic,
            .format = format,
            .offset = 0,
        });
        bindings.push_back({
            .binding = attrib.semantic,
            .stride = buffer.GetStride(),
            .inputRate = step_rate == InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                           : vk::VertexInputRate::eInstance,
            .divisor = step_rate == InstanceIdType::OverStepRate0 ? regs.vgt_instance_step_rate_0
                       : step_rate == InstanceIdType::OverStepRate1
                           ? regs.vgt_instance_step_rate_1
                           : 1u,
        });
        buffers.push_back(buffer);
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.push_back({buffer.base_address, buffer.base_address + buffer.GetSize()});
        }
    }
    std::ranges::sort(ranges, {}, &PreparedVertexInputs::Range::base);
    for (const auto& range : ranges) {
        if (merged.empty() || merged.back().end < range.base) {
            merged.push_back(range);
        } else {
            merged.back().end = std::max(merged.back().end, range.end);
        }
    }
    for (const auto& buffer : buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto it = std::ranges::find_if(merged, [&](const auto& range) {
                return buffer.base_address >= range.base && buffer.base_address < range.end;
            });
            range_index.push_back(static_cast<u8>(it - merged.begin()));
        }
    }
    out.attributes = arena.AppendArray(attributes.data(), attributes.size());
    out.bindings = arena.AppendArray(bindings.data(), bindings.size());
    out.buffers = arena.AppendArray(buffers.data(), buffers.size());
    out.range_index = arena.AppendArray(range_index.data(), range_index.size());
    out.ranges = arena.AppendArray(merged.data(), merged.size());
    out.count = static_cast<u32>(attributes.size());
    out.num_ranges = static_cast<u32>(merged.size());
    out.buffers_hash =
        buffers.empty() ? 0 : XXH3_64bits(buffers.data(), buffers.size() * sizeof(AmdGpu::Buffer));
    out.valid = true;
}

} // namespace

namespace {
/// dw8port (UC_PREP_POOL): the command copy and the per-draw slots of
/// finished submissions, reused by the next ones. Dynasty Warriors 8 submits ~1,700 draws per
/// buffer: megabytes allocated, zeroed and freed per frame on the game's submit thread (fresh
/// pages every time). A reused slot only needs its state back at Pending: every other field is
/// read after the state says Ready, which a worker stores after writing them.
struct PrepPool {
    struct Entry {
        std::vector<u32> commands;
        std::unique_ptr<PreparedDraw[]> draws;
        u32 capacity{};
    };
    std::mutex mutex;
    std::vector<Entry> entries;
};
PrepPool& Pool() {
    static PrepPool* const pool = new PrepPool; // never destroyed: submissions may outlive exit
    return *pool;
}
constexpr size_t MaxPooled = 8;
} // namespace

DrawPreparation::Submission::~Submission() {
    if (!pooled) {
        return;
    }
    auto& pool = Pool();
    std::scoped_lock lk{pool.mutex};
    if (pool.entries.size() < MaxPooled) {
        pool.entries.push_back({std::move(commands), std::move(draws), draws_capacity});
    }
}

DrawPreparation::DrawPreparation(PipelineCache& pipeline_cache_)
    : pipeline_cache{pipeline_cache_} {
    worker_count = DefaultWorkerCount();
    segment_draws = worker_count ? UcDrawCost::PrepSegment() : 0;
    if (segment_draws) {
        std::printf("GPU: draw preparation in segments of %u draws (UC_PREP_SEGMENT)\n",
                    segment_draws);
    }
    if (worker_count) {
        scanner = std::jthread([this](std::stop_token stop) { ScannerLoop(stop); });
    }
    for (u32 i = 0; i < worker_count; ++i) {
        workers.emplace_back([this, i](std::stop_token stop) { WorkerLoop(stop, i); });
    }
    std::printf("GPU: draw preparation workers: %u (+1 scanner, %u hardware threads)\n",
                worker_count, UcThreads::Available());
    if (UcDrawCost::LazyVertexRange() || UcDrawCost::FastIndexScan() || UcDrawCost::PrepPool()) {
        std::printf("GPU: draw cost switches: lazy vertex range %d, fast index scan %d, "
                    "preparation pool %d (UC_DRAW_COST / UC_LAZY_VERTEX_RANGE / "
                    "UC_FAST_INDEX_SCAN / UC_PREP_POOL)\n",
                    int(UcDrawCost::LazyVertexRange()), int(UcDrawCost::FastIndexScan()),
                    int(UcDrawCost::PrepPool()));
    }
}

DrawPreparation::~DrawPreparation() {
    for (auto& worker : workers) {
        worker.request_stop();
    }
    if (scanner.joinable()) {
        scanner.request_stop();
    }
    cv.notify_all();
    workers.clear();
    scanner = {};
}

std::shared_ptr<DrawPreparation::Submission> DrawPreparation::Build(
    std::span<const u32> commands) {
    if (!Enabled()) {
        return {};
    }
    auto submission = std::make_shared<Submission>();
    static const bool pooling = UcDrawCost::PrepPool();
    PrepPool::Entry reused;
    if (pooling) {
        // The smallest entry whose command copy is large enough, else the largest (it grows).
        auto& pool = Pool();
        std::scoped_lock lk{pool.mutex};
        auto best = pool.entries.end();
        for (auto it = pool.entries.begin(); it != pool.entries.end(); ++it) {
            if (best == pool.entries.end()) {
                best = it;
                continue;
            }
            const bool fits = it->commands.capacity() >= commands.size();
            const bool best_fits = best->commands.capacity() >= commands.size();
            if (fits != best_fits ? fits
                                  : fits == (it->commands.capacity() < best->commands.capacity())) {
                best = it;
            }
        }
        if (best != pool.entries.end()) {
            reused = std::move(*best);
            pool.entries.erase(best);
        }
        submission->pooled = true;
        submission->commands = std::move(reused.commands);
    }
    submission->commands.assign(commands.begin(), commands.end());
    // dw8port (UC_PREP_SEGMENT): the word offsets of every segment_draws-th draw packet. A
    // segment starts at such a packet (so each holds a draw) and the last one ends where the
    // packet walk ends: the segments cover exactly the packets a walk of the whole buffer sees.
    std::vector<std::pair<u32, u32>> starts; // word, first draw
    const u32* base = submission->commands.data();
    u32 walked_end = 0;
    ForEachPacket(submission->commands, [&](const AmdGpu::PM4Header* header) {
        if (segment_draws) {
            const u32 at = static_cast<u32>(reinterpret_cast<const u32*>(header) - base);
            if (IsDirectDraw(header->type3.opcode) && submission->num_draws != 0 &&
                submission->num_draws % segment_draws == 0) {
                starts.emplace_back(at, submission->num_draws);
            }
            walked_end = at + header->type3.NumWords() + 1;
        }
        submission->num_draws += IsDirectDraw(header->type3.opcode);
    });
    if (reused.draws && reused.capacity >= submission->num_draws) {
        submission->draws = std::move(reused.draws);
        submission->draws_capacity = reused.capacity;
        for (u32 i = 0; i < submission->num_draws; ++i) {
            // (draw_cost2: the counts and the vertex flag too, so that a slot never shows the
            // previous submission's stages or vertex inputs, whose memory is freed, even to
            // a reader that looked before the state.)
            auto& draw = submission->draws[i];
            draw.num_stages = 0;
            draw.vertex.valid = false;
            draw.state.store(PreparedDraw::Pending, std::memory_order_relaxed);
        }
    } else {
        submission->draws = std::make_unique<PreparedDraw[]>(submission->num_draws);
        submission->draws_capacity = submission->num_draws;
    }
    if (!starts.empty()) {
        submission->num_segments = static_cast<u32>(starts.size()) + 1;
        submission->segments = std::make_unique<Segment[]>(submission->num_segments);
        for (u32 i = 0; i < submission->num_segments; ++i) {
            auto& segment = submission->segments[i];
            segment.begin_word = i ? starts[i - 1].first : 0;
            segment.first_draw = i ? starts[i - 1].second : 0;
            segment.end_word = i < starts.size() ? starts[i].first : walked_end;
            segment.num_draws =
                (i < starts.size() ? starts[i].second : submission->num_draws) -
                segment.first_draw;
        }
    }
    return submission;
}

void DrawPreparation::Enqueue(u64 seq, std::shared_ptr<Submission> submission) {
    if (!submission) {
        return;
    }
    submission->seq = seq;
    {
        std::scoped_lock lk{mutex};
        submissions.push_back(std::move(submission));
    }
    cv.notify_all();
}

void DrawPreparation::BeginSubmission(u64 seq, const AmdGpu::Regs& regs, u64 reg_checksum) {
    current_draw = 0;
    current.reset();
    if (!Enabled()) {
        return;
    }
    if (segment_draws) {
        gpu_draw.store(0, std::memory_order_relaxed);
    }
    gpu_seq.store(seq, std::memory_order_release);
    std::scoped_lock lk{mutex};
    if (!baseline_ready) {
        initial_regs = std::make_unique<AmdGpu::Regs>(regs);
        tail_regs = std::make_unique<AmdGpu::Regs>(regs);
        initial_checksum = tail_checksum = reg_checksum;
        baseline_seq = tail_seq = seq;
        baseline_ready = true;
        cv.notify_all();
    }
    // Idle helpers can starve on a busy CPU. Rather than queueing without bound, restart
    // them from the GPU thread's own state (one register copy) once the scanner lags.
    constexpr u64 MaxScanLag = 64;
    if (!submissions.empty() && seq > tail_seq + MaxScanLag &&
        submissions.front()->seq < seq && !submissions.front()->scanned.load()) {
        *tail_regs = regs;
        tail_seq = seq;
        tail_checksum = reg_checksum;
        while (!submissions.empty() && submissions.front()->seq < seq) {
            submissions.pop_front();
        }
        ++rebases;
        cv.notify_all();
    }
    if (!submissions.empty() && seq >= submissions.front()->seq &&
        seq - submissions.front()->seq < submissions.size()) {
        current = submissions[seq - submissions.front()->seq];
    }
}

void DrawPreparation::EndSubmission() {
    if (current) {
        current->gpu_done.store(true, std::memory_order_release);
        current.reset();
    }
    if (Enabled()) {
        Collect();
    }
}

const PreparedDraw* DrawPreparation::NextDraw() {
    if (!current || current_draw >= current->num_draws) {
        return nullptr;
    }
    const PreparedDraw* draw = &current->draws[current_draw++];
    if (segment_draws) {
        gpu_draw.store(current_draw, std::memory_order_relaxed);
    }
    if (UcToggle::Disabled(UcToggle::DrawPreparation)) {
        return nullptr;
    }
    return draw;
}

void DrawPreparation::Collect() {
    std::scoped_lock lk{mutex};
    while (!submissions.empty()) {
        const auto& front = submissions.front();
        if (!baseline_ready || !front->gpu_done.load(std::memory_order_acquire)) {
            break;
        }
        if (front->seq >= baseline_seq) {
            // Its delta moves the restart state to the start of the next buffer.
            if (!front->scanned.load(std::memory_order_acquire)) {
                break;
            }
            front->delta.Apply(*tail_regs);
            tail_seq = front->seq + 1;
            tail_checksum = front->end_checksum;
        }
        submissions.pop_front();
    }
}

void DrawPreparation::ScannerLoop(std::stop_token stop) {
    Common::SetCurrentThreadName("uc:DrawScan");
    UcThreads::MakeBackground();
    std::unique_ptr<AmdGpu::Regs> regs;
    u64 checksum = 0;
    u64 next_seq = 0;
    {
        std::unique_lock lk{mutex};
        cv.wait(lk, stop, [&] { return baseline_ready; });
        if (stop.stop_requested()) {
            return;
        }
        regs = std::make_unique<AmdGpu::Regs>(*initial_regs);
        checksum = initial_checksum;
        next_seq = baseline_seq;
    }
    AmdGpu::RegDirty dirty;
    while (!stop.stop_requested()) {
        std::shared_ptr<Submission> submission;
        {
            std::unique_lock lk{mutex};
            cv.wait(lk, stop, [&] {
                return next_seq < tail_seq ||
                       (!submissions.empty() && submissions.back()->seq >= next_seq);
            });
            if (stop.stop_requested()) {
                return;
            }
            if (next_seq < tail_seq) {
                // Rebased by the GPU thread: continue from its state.
                *regs = *tail_regs;
                checksum = tail_checksum;
                next_seq = tail_seq;
                continue;
            }
            // Unscanned buffers are only collected by a rebase, so `next_seq` is still queued.
            submission = submissions[next_seq - submissions.front()->seq];
        }
        submission->start_checksum = checksum;
        dirty.Clear();
        // UC_PREP_SEGMENT_VERIFY=1 (diagnostic): the segmented scan against a plain one.
        static const bool verify = [] {
            const char* env = std::getenv("UC_PREP_SEGMENT_VERIFY");
            return env && env[0] == '1';
        }();
        std::unique_ptr<AmdGpu::Regs> verify_start;
        if (verify && submission->num_segments) {
            verify_start = std::make_unique<AmdGpu::Regs>(*regs);
        }
        if (submission->num_segments) {
            // dw8port (UC_PREP_SEGMENT): segment by segment, each published as soon as it is
            // scanned; the buffer's own delta (the union, values at the end) as before.
            AmdGpu::RegDirty segment_dirty;
            for (u32 i = 0; i < submission->num_segments; ++i) {
                auto& segment = submission->segments[i];
                segment.start_checksum = checksum;
                if (verify) {
                    segment.start_regs_hash =
                        XXH3_64bits(regs->reg_array.data(), regs->reg_array.size() * sizeof(u32));
                }
                segment_dirty.Clear();
                ForEachPacket(std::span<const u32>{submission->commands}.subspan(
                                  segment.begin_word, segment.end_word - segment.begin_word),
                              [&](const AmdGpu::PM4Header* header) {
                                  AmdGpu::Liverpool::ApplyGraphicsRegisterPacket(
                                      *regs, header, checksum, &segment_dirty);
                              });
                segment.delta.Capture(*regs, segment_dirty);
                dirty.blocks |= segment_dirty.blocks;
                dirty.reset |= segment_dirty.reset;
                {
                    std::scoped_lock lk{mutex};
                    segment.scanned.store(true, std::memory_order_release);
                }
                cv.notify_all();
            }
        } else {
            ForEachPacket(submission->commands, [&](const AmdGpu::PM4Header* header) {
                AmdGpu::Liverpool::ApplyGraphicsRegisterPacket(*regs, header, checksum, &dirty);
            });
        }
        submission->delta.Capture(*regs, dirty);
        submission->end_checksum = checksum;
        if (verify_start) {
            static u64 checked = 0, bad_walk = 0, bad_deltas = 0, bad_whole = 0;
            const size_t bytes = regs->reg_array.size() * sizeof(u32);
            auto plain = std::make_unique<AmdGpu::Regs>(*verify_start);
            u64 plain_checksum = submission->start_checksum;
            ForEachPacket(submission->commands, [&](const AmdGpu::PM4Header* header) {
                AmdGpu::Liverpool::ApplyGraphicsRegisterPacket(*plain, header, plain_checksum);
            });
            bad_walk += plain_checksum != checksum ||
                        std::memcmp(plain->reg_array.data(), regs->reg_array.data(), bytes) != 0;
            *plain = *verify_start;
            for (u32 i = 0; i < submission->num_segments; ++i) {
                submission->segments[i].delta.Apply(*plain);
            }
            bad_deltas += std::memcmp(plain->reg_array.data(), regs->reg_array.data(), bytes) != 0;
            *plain = *verify_start;
            submission->delta.Apply(*plain);
            bad_whole += std::memcmp(plain->reg_array.data(), regs->reg_array.data(), bytes) != 0;
            if ((++checked & 511) == 0) {
                std::printf("Draw preparation segments: %llu buffers verified; mismatches: walk "
                            "%llu, segment deltas %llu, buffer delta %llu; workers started %llu "
                            "segments, %llu with registers differing from the scanner's\n",
                            static_cast<unsigned long long>(checked),
                            static_cast<unsigned long long>(bad_walk),
                            static_cast<unsigned long long>(bad_deltas),
                            static_cast<unsigned long long>(bad_whole),
                            static_cast<unsigned long long>(verify_segments.load()),
                            static_cast<unsigned long long>(verify_state_mismatches.load()));
            }
        }
        {
            std::scoped_lock lk{mutex};
            submission->scanned.store(true, std::memory_order_release);
        }
        ++next_seq;
        cv.notify_all();
    }
}

void DrawPreparation::WorkerLoop(std::stop_token stop, u32 index) {
    Common::SetCurrentThreadName(("uc:DrawPrep" + std::to_string(index)).c_str());
    UcThreads::MakeBackground();
    auto regs = std::make_unique<AmdGpu::Regs>();
    constexpr u64 NoPosition = ~0ull;
    u64 position = NoPosition; ///< `regs` holds the state at the start of this buffer
    // dw8port (UC_PREP_SEGMENT): ... or at the start of this segment of it (0: its start).
    u32 position_segment = 0;
    constexpr u32 WholeBuffer = ~0u;
    u32 target_segment = WholeBuffer;
    struct PathStep {
        std::shared_ptr<Submission> submission;
        u32 first, last; ///< segment deltas [first, last); WholeBuffer: the buffer's delta
    };
    std::vector<PathStep> segment_path;
    PipelineSelection sel{};
    sel.regs = regs.get();
    PrepWorker prep_worker{};
    sel.worker = &prep_worker;
    FlatArena arena;
    std::vector<std::shared_ptr<Submission>> path;

    // The nearest scanned buffer the GPU thread has not reached and no worker has claimed.
    const auto claimable = [&]() -> std::shared_ptr<Submission> {
        const u64 gpu = gpu_seq.load(std::memory_order_acquire);
        for (const auto& submission : submissions) {
            if (submission->num_segments) {
                // dw8port (UC_PREP_SEGMENT): the first scanned, unclaimed segment the GPU
                // thread has not passed. Segments are scanned in order.
                if (submission->seq < gpu || submission->seq < tail_seq) {
                    continue;
                }
                const u32 passed =
                    submission->seq == gpu ? gpu_draw.load(std::memory_order_relaxed) : 0;
                for (u32 i = 0; i < submission->num_segments; ++i) {
                    auto& segment = submission->segments[i];
                    if (!segment.scanned.load(std::memory_order_acquire)) {
                        return {};
                    }
                    if (!segment.claimed.load(std::memory_order_relaxed) &&
                        segment.first_draw + segment.num_draws > passed) {
                        target_segment = i;
                        return submission;
                    }
                }
                continue;
            }
            if (submission->seq >= gpu && submission->seq >= tail_seq &&
                submission->scanned.load(std::memory_order_acquire) &&
                !submission->claimed.load(std::memory_order_relaxed)) {
                target_segment = WholeBuffer;
                return submission;
            }
        }
        return {};
    };

    while (!stop.stop_requested()) {
        std::shared_ptr<Submission> target;
        {
            std::unique_lock lk{mutex};
            // gpu_seq moves without the lock: keep the candidate the predicate found.
            cv.wait(lk, stop, [&] {
                target = baseline_ready ? claimable() : nullptr;
                return target != nullptr;
            });
            if (stop.stop_requested() || !target) {
                return;
            }
            const bool segmented = target_segment != WholeBuffer;
            if (segmented) {
                target->segments[target_segment].claimed.store(true, std::memory_order_relaxed);
            } else {
                target->claimed.store(true, std::memory_order_relaxed);
            }
            // Buffers between this worker's state and the target: their deltas. A position
            // already collected (or past the target) restarts from the queue's tail state.
            if (position == NoPosition || position < tail_seq || position > target->seq ||
                (position == target->seq && position_segment != 0 &&
                 (!segmented || position_segment > target_segment))) {
                *regs = *tail_regs;
                position = tail_seq;
                position_segment = 0;
            }
            const u64 front = submissions.front()->seq;
            path.clear();
            segment_path.clear();
            if (!segment_draws) {
                for (u64 seq = position; seq < target->seq; ++seq) {
                    path.push_back(submissions[seq - front]);
                }
            } else {
                // dw8port (UC_PREP_SEGMENT): the rest of the buffer the state is inside of,
                // whole buffers up to the target, then the target's segments before the
                // claimed one. All of them are scanned: the scanner works in order.
                u32 from = position_segment;
                for (u64 seq = position; seq < target->seq; ++seq) {
                    const auto& step = submissions[seq - front];
                    segment_path.push_back(
                        {step, from ? from : WholeBuffer, from ? step->num_segments : WholeBuffer});
                    from = 0;
                }
                if (segmented && target_segment > from) {
                    segment_path.push_back({target, from, target_segment});
                }
            }
        }
        for (const auto& step : path) {
            step->delta.Apply(*regs);
        }
        path.clear();
        for (const auto& step : segment_path) {
            if (step.first == WholeBuffer) {
                step.submission->delta.Apply(*regs);
            } else {
                for (u32 i = step.first; i < step.last; ++i) {
                    step.submission->segments[i].delta.Apply(*regs);
                }
            }
        }
        segment_path.clear();
        Segment* const segment =
            target_segment != WholeBuffer ? &target->segments[target_segment] : nullptr;
        u64 checksum = segment ? segment->start_checksum : target->start_checksum;
        u32 ordinal = segment ? segment->first_draw : 0;
        if (segment) {
            // UC_PREP_SEGMENT_VERIFY=1: the registers this worker reached the segment with
            // (through the deltas) against the scanner's. The GPU thread cannot check this:
            // its checksum covers the packets, not the worker's register copy. A mismatch
            // leaves the segment unprepared.
            static const bool verify = [] {
                const char* env = std::getenv("UC_PREP_SEGMENT_VERIFY");
                return env && env[0] == '1';
            }();
            if (verify) {
                verify_segments.fetch_add(1, std::memory_order_relaxed);
                if (XXH3_64bits(regs->reg_array.data(), regs->reg_array.size() * sizeof(u32)) !=
                    segment->start_regs_hash) {
                    verify_state_mismatches.fetch_add(1, std::memory_order_relaxed);
                    position = NoPosition; // restart from the queue's tail state next time
                    position_segment = 0;
                    continue;
                }
            }
        }
        arena = FlatArena{};
        const std::span<const u32> packets =
            segment ? std::span<const u32>{target->commands}.subspan(
                          segment->begin_word, segment->end_word - segment->begin_word)
                    : std::span<const u32>{target->commands};
        ForEachPacket(packets, [&](const AmdGpu::PM4Header* header) {
            AmdGpu::Liverpool::ApplyGraphicsRegisterPacket(*regs, header, checksum);
            if (!IsDirectDraw(header->type3.opcode)) {
                return;
            }
            // dw8port (UC_PREP_SEGMENT): nor are the draws of this buffer the GPU thread has
            // already taken (they stay Pending: it selected them itself).
            if (segment_draws && target->seq == gpu_seq.load(std::memory_order_acquire) &&
                ordinal < gpu_draw.load(std::memory_order_relaxed)) {
                ++ordinal;
                return;
            }
            // Past the GPU thread the draws are no longer worth preparing.
            if (ordinal < target->num_draws &&
                target->seq >= gpu_seq.load(std::memory_order_acquire)) {
                auto& draw = target->draws[ordinal];
                prep_worker.stages.clear();
                prep_worker.failed = false;
                sel.draw_indirect_params = {};
                if (pipeline_cache.PrepareGraphicsPipeline(sel)) {
                    draw.reg_checksum = checksum;
                    draw.key = sel.graphics_key;
                    draw.num_stages = static_cast<u32>(prep_worker.stages.size());
                    for (u32 i = 0; i < draw.num_stages; ++i) {
                        const auto& stage = prep_worker.stages[i];
                        draw.stages[i] = {
                            .program = stage.program,
                            .hash = stage.hash,
                            .hw_stage = stage.hw_stage,
                            .pgm_base = stage.pgm_base,
                            .flat = arena.Append(*stage.flat),
                            .flat_size = static_cast<u32>(stage.flat->size()),
                        };
                        PrepareResources(prep_worker.infos.at(stage.program), draw.stages[i],
                                         arena);
                    }
                    draw.vertex.valid = false;
                    const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
                    if (vs && sel.fetch_shader) {
                        PrepareVertexInputs(*vs, *sel.fetch_shader, *regs, draw.vertex, arena);
                    }
                    draw.state.store(PreparedDraw::Ready, std::memory_order_release);
                } else {
                    draw.state.store(PreparedDraw::Unavailable, std::memory_order_release);
                }
            }
            ++ordinal;
        });
        // The arena's chunks live as long as the submission.
        if (segment) {
            segment->flat_chunks = std::move(arena.chunks);
            position = target->seq;
            position_segment = target_segment + 1;
            if (position_segment == target->num_segments) {
                ++position;
                position_segment = 0;
            }
        } else {
            target->flat_chunks = std::move(arena.chunks);
            position = target->seq + 1;
            position_segment = 0;
        }
    }
}

void DrawPreparation::Count(bool was_used) {
    ++(was_used ? used : unused);
    static const bool stats = std::getenv("UC_FRAME_STATS") != nullptr;
    // The clock is read every 1024 draws: per draw it was 8% of the GPU thread.
    if (!stats || ((used + unused) & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5)) {
        return;
    }
    window = now;
    std::printf("Draw preparation: %llu prepared pipelines used, %llu not (%u workers, "
                "%llu scanner rebases)\n",
                static_cast<unsigned long long>(used), static_cast<unsigned long long>(unused),
                worker_count, static_cast<unsigned long long>(rebases));
    used = unused = 0;
}

} // namespace Vulkan
