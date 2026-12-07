// ucport: UC_SAMPLE_PROFILE=<file> - a sampling profiler for the renderer's own threads. The
// GPU command thread and the draw recording thread register themselves; a sampler thread
// suspends each about 1000 times a second, walks its stack (x64 unwind tables) and appends the
// frames to <file> as "thread module+offset ..." lines (tools/sample_report.py symbolizes them).
// Windows only; elsewhere these are no-ops.
#pragma once

namespace UcSampler {

/// The calling thread is sampled under `name` (a short tag, e.g. "A" or "B").
void RegisterCurrentThread(const char* name);

} // namespace UcSampler
