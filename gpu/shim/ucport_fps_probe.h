// dw8port (fps_audit 2026-12-21): a once-a-second log of the game's logic rates for the
// frame-rate work (tools/dw8_patches.py fps=N, fpsx=...). OFF unless DW8_FPS_PROBE is set.
#pragma once

namespace UcFpsProbe {

/// Every presented frame. Does nothing unless DW8_FPS_PROBE=1 (or =<officer id>, e.g. 15).
void Tick();

} // namespace UcFpsProbe
