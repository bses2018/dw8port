// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: from dw8xl-pc-port a0dd480 (split submissions, filled-size dispatch skip) and
// 7f63c1e / c4b74c7 (shader memory without code). Every switch is read once from the
// environment; all are off by default except the shader memory guard (see ShaderGuard).

#pragma once

#include "common/types.h"

namespace Vulkan {
class Scheduler;
}

namespace UcGpuSubmit {

/// UC_SPLIT_SUBMIT=1 (or =<draws>, 50..100000; 1 means 500): the recorded work goes to the GPU
/// every N draws instead of once per game submission, so the GPU starts on the first part
/// while the rest is still recorded (dw8xl-pc-port saw 52 -> 60 FPS in a heavy battle).
/// 0 when off.
u32 SplitDraws();

/// Counts a recorded draw or dispatch and flushes the scheduler every SplitDraws() of them in
/// the same submission. Call on the thread that records (the draw recording thread with the
/// draw pipe, else the GPU command thread), right after the draw was recorded.
void MaybeSplit(Vulkan::Scheduler& scheduler);

/// UC_SKIP_FILLED_SIZE=1: Dynasty Warriors 8's one-thread compute shader that turns a fire
/// emitter's stream-out filled size into the vertex count of the indirect draw that renders
/// its particles. Stream-out is not emulated (those GS draws are skipped), so its result is
/// meant to be no vertices; the ~100 dispatches a frame (~0.7 ms GPU in barriers) are
/// skipped. True when this dispatch is to be skipped.
bool SkipDispatch(u64 pgm_hash);

/// dw8port: Rasterizer::SkipEmptyStreamOut, counted for the 10 s line. Recording thread.
enum class EmptyStreamOut { JobSkipped, DrawSkipped, KeptLayout, KeptGpuData, KeptNotEmpty, Count };
void CountEmptyStreamOut(EmptyStreamOut what);

/// The shader memory guard (default on; UC_SHADER_MEMORY_GUARD=0 restores the old stop).
/// A program address whose memory holds no shader, or shader words that are no instruction,
/// stopped the game with an assertion (exit 23). With the guard such a draw or dispatch is
/// skipped instead, and a cut-off program is never cached. Every branch it adds sits where
/// an assertion ended the process before, so the default build behaves the same otherwise.
bool ShaderGuard();

/// Logs (rate-limited) a draw or dispatch skipped by the shader memory guard.
void ReportMissingShader(const void* address, const char* what);

} // namespace UcGpuSubmit
