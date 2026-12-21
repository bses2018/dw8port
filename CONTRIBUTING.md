# Contributing

Help is most useful on the concrete problems below. Each one lists what is already known, so
you can start from there instead of from zero. Addresses are in the CUSA00365 01.00 `eboot.bin`.

## Ground rules

- **No game data.** Never commit game files, dumps, extracted textures, game text or
  screenshots of copyrighted material beyond what a bug report needs.
- **No proprietary SDK files.** Never commit NVIDIA or AMD SDK files, or DLLs. The DLSS SDK is
  only fetched into the git-ignored `refs/` (see `packaging/windows/README.md`).
- **Keep the defaults safe.** New features stay off by default until they are tested: 60 FPS,
  VRR off, `object_motion=0`.
- **Report the frame rate.** Say which frame rate you tested at; most open bugs depend on it.

## Tools

The `tools/` folder has the investigation tools used so far:

| Tool | What it does |
|---|---|
| `disasm.py` | Game code disassembly |
| `threadstacks.py` | Hangs |
| `guestmem.py`, `memscan.py` | Guest memory |
| `rd_passes.py`, `rd_hot_pixel.py`, `rd_draw_images.py` | RenderDoc captures |
| `dw8_patches.py` | Every code patch the port applies: resolution, frame rate, HUD, and the `fpsx=` bisect switches for the high-frame-rate patch set |

The game's output, frame statistics included, goes to `data\run.log`.

## Open problems

### 1. Story triggers above 60 FPS (Escape from Luoyang)

Above 60 FPS, Diao Chan does not spawn, or spawns and does not lead the player on.

- **Ruled out:** `fpsx=raw` (no step or delta-time patches) fails too. So the cause is the
  higher logic rate meeting something that runs in real time, not a missed float patch.
- **Spawn path:** `[0x1191570]` → `0x4c00e0` → worker `0x4c08c0` → `0x4bf5d0`.
- **When she does spawn,** her follow AI oscillates.

### 2. AI regression at high frame rates

**Suspect:** `FPS_BATTLE_FRAME` (`0x4955E7`). It makes the counter at
`[0x1191540]+0x60f98` advance 60 times a second.

**Next step:** build without it and compare officer pathing and horse summoning.

### 3. Cloth, reins and trails above 60 FPS

- **Cloth:** `0xac7950` is a 60 Hz substep accumulator.
- **Reins:** they pass a constant 1/60.
- **Existing attempts:**
  - `DW8_PHYSICS120=1`, the delta-time fix, is off by default.
  - `physics120hz` over-damps.
- **Likely direction:** interpolate the 60 Hz result.
- **Weapon trails:** not located yet.

### 4. Fire attack cost

The particle writer `0xd839f0` fills a 2.6 MB vertex ring. The result was 25-35k write faults
per second, plus about 1000 readbacks per second from `0xbbf040`.

- **Fixed in 0.1.1 (shared guest memory, adapted from dw8xl-pc-port):** buffers the CPU keeps
  writing are imported for the GPU with `VK_EXT_external_memory_host` through the untracked
  view of guest memory (`buffer_cache_shared.cpp`, `UC_SHARED_BUFFERS`, default 2; 1 = only
  GPU-written buffers, 0 = off). Mode 2 also shares the faulting read-only vertex ring. Chang
  Shan fire, 4K, RTX 4090: about 25k write faults/s -> under 1k, 38-55 -> 79-89 FPS. The GPU is
  still idle 30-45% there, so more is left.
- **Tried without success before that:** a pinned pool and a write window.
- **Also tried:** syncing only each draw's vertices, and skipping the large fire shader
  (`0x725a5bff798e6c30`, "Large effect shaders: Skip", set before the stage): no change, so
  that shader is not the cost.
- **Still missing:** stream-out draws need `VK_EXT_transform_feedback`.
- **Large fire shader:** 743 KB of GCN with about 111k phis, 10 MB of SPIR-V; NVIDIA's driver
  takes 168-212 s to compile it (phis as variables and `spirv-opt -O` did not help). It is
  skipped by default; "Build in background" compiles it off the game thread. A smaller
  translation of it would let it join the shader prebuild.

### 5. Motion vectors for strand hair

Strand hair is drawn by tessellation and geometry-shader pipelines. `motion_possible`
(`vk_pipeline_cache.cpp`) only accepts vertex-shader-only pipelines, so hair gets no object
motion. This is why `object_motion` stays 0.

### 6. 4K softness

The composite anti-aliasing uses 1/1920 texel offsets from a heap block of post-process
parameters. The bloom and depth-of-field targets are fixed at 1280x720 and 640x360.

### 7. Audio

Ngs2 reverb and the ducking modules are not applied (`src/runtime_ngs2.c`).

### 8. Second controller

`src/runtime_pad.c` opens only user 1, so split screen needs a second pad.

### 9. zmod parity

The off-screen unit modulo and the dialogue updater are not ported. Use
[zmod](https://github.com/Fragonite/zmod)'s `zmod_dw8xlce_frame_time.cpp` as a reference for
behaviour; the PS4 addresses differ.

## Upstream

The GPU code is a modified shadPS4. One fix here is worth sending upstream:
`shader_recompiler/ir/force_degamma.h` applies the sampler `force_degamma` only to 8-bit unorm
formats. Applying it to float formats caused dark scenes and a red glow.
