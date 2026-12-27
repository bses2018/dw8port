# Credits and third-party notices

This port is licensed under the GNU General Public License v2.0 or later (`LICENSE`). It
contains no game files and no code or data from KOEI TECMO GAMES, Omega Force or Sony
Interactive Entertainment; players supply their own dump of the game.

## Where it comes from

| Project | What this port uses | License |
|---|---|---|
| [shadPS4](https://github.com/shadps4-emu/shadPS4) | The GPU translation (shader recompiler, Vulkan renderer, Gnm/VideoOut) under `gpu/shadps4`, modified | GPL-2.0-or-later |
| [bbport](https://github.com/deadinside28/bloodborne_pc) by deadinside28 | The native-port runtime (loader, HLE libraries, GPU pipeline) this project started from | GPL-2.0-or-later |
| [Supermedo's Windows port](https://github.com/Supermedo/bloodborne_pc) and [uncharted_pc](https://github.com/Supermedo/uncharted_pc) | The Windows build, launcher ideas, frame generation and the Uncharted port this DW8 port was forked from | GPL-2.0-or-later |
| [shadPS4-Bloodborne-DLSS-FSR](https://github.com/IFreemz/shadPS4-Bloodborne-DLSS-FSR) by IFreemz | The original DLSS bridge (`gpu/dlss_bridge`) | MIT |
| [OCTR-NitroFueled-PC](https://github.com/Ryu7w7/OCTR-NitroFueled-PC) by Ryu7w7 | The design of the launcher window (`launcher/windows`) | GPL-2.0-or-later |
| [dw8xl-pc-port](https://github.com/worrycloud23/dw8xl-pc-port) by worrycloud23 | The shared guest memory fix for the fire effects (`gpu/shadps4/video_core/buffer_cache/buffer_cache_shared.cpp` and its hooks) and the heat haze pass with upscaling (`gpu/shadps4/video_core/renderer_vulkan/vk_scene_resolution.cpp`), adapted | GPL-2.0-or-later |
| [zmod](https://github.com/Fragonite/zmod) by Fragonite | Reference for how the PC version's frame-time scaling behaves (no code copied) | - |

## Libraries

| Library | Where | License |
|---|---|---|
| [FSR-Vulkan](https://github.com/FireBurn/FSR-Vulkan) (AMD FidelityFX FSR 3.1 on Vulkan) | `gpu/third_party/fsr-vulkan` (submodule, patches in `gpu/patches`) | MIT |
| [Dear ImGui](https://github.com/ocornut/imgui) | `gpu/third_party/imgui` (submodule) | MIT |
| [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9) | `third_party/LibAtrac9` (submodule) | MIT |
| [stb_vorbis](https://github.com/nothings/stb) by Sean Barrett | `third_party/stb` (the Japanese voice import, `tools/voice`) | MIT or public domain |
| [magic_enum](https://github.com/Neargye/magic_enum) | submodule | MIT |
| [miniz](https://github.com/richgel999/miniz) | submodule | MIT |
| [xbyak](https://github.com/herumi/xbyak) | submodule | BSD-3-Clause |
| [sirit](https://github.com/shadps4-emu/sirit) | `gpu/third_party/sirit` | BSD-3-Clause |
| [half](https://half.sourceforge.net) | `gpu/third_party/half` | MIT |
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) | `gpu/third_party/httplib` | MIT |
| [wepoll](https://github.com/piscisaureus/wepoll) | `gpu/third_party/wepoll` | BSD-2-Clause |
| [RenderDoc in-app API header](https://github.com/baldurk/renderdoc) | `gpu/third_party/renderdoc` | MIT |
| Barlow Condensed, DejaVu Sans fonts | `gpu/third_party/fonts` | SIL OFL 1.1, Bitstream Vera |
| SDL3, FFmpeg, Vulkan loader, protobuf, OpenSSL, zlib, ... | MSYS2 CLANG64 packages, shipped as DLLs in release builds | their own licenses (`licenses/` in the release) |
| [Python](https://www.python.org) 3.15.2, embeddable package for Windows | `python/` in release builds, unmodified from python.org | PSF License Agreement and the licenses of its bundled parts (`python/LICENSE.txt`, also `licenses/Python-LICENSE.txt`) |
| [Pillow](https://python-pillow.github.io) 13.0.0, PyPI wheel for Windows | `pylibs/` in release builds, unmodified from PyPI | MIT-CMU, and the licenses of the libraries built into the wheel (FreeType, libjpeg-turbo, zlib-ng, libpng, ...), all in `licenses/Pillow-LICENSE.txt` |
| [ncnn](https://github.com/Tencent/ncnn) 1.0.20261020, PyPI wheel for Windows | `pylibs/` in release builds, unmodified from PyPI (runs the DLC outfit converter) | BSD-3-Clause, with the zlib and BSD-2-Clause notices of its parts (`licenses/ncnn-LICENSE.txt`) |
| [DirectXTex](https://github.com/microsoft/DirectXTex) texconv, release may2026 | `tools/dlc/texconv.exe` in release builds, unmodified from Microsoft | MIT (`licenses/DirectXTex-LICENSE.txt`) |
| [numpy](https://numpy.org) 2.5.5, PyPI wheel for Windows | `pylibs/` in release builds, unmodified from PyPI | BSD-3-Clause, and the licenses of its bundled parts (OpenBLAS, LAPACK, GCC runtime libraries, ...), in `licenses/numpy/` |

## HD textures (optional, made on the player's PC)

- No upscaled game picture and no upscaler is part of this repository or of its releases. The
  launcher's **Build HD textures...** (`tools/dw8_hd_textures.py`) makes the HD textures on the
  player's PC from the player's own game files. `tools/dw8_hd_recipe.json` only lists which
  textures (keys, sizes and places in the game's archives).
- For that it downloads, only after the player agrees in the launcher and pinned by size and
  SHA-256:
  - [ncnn](https://github.com/Tencent/ncnn) 1.0.20261020 by Tencent, the official wheel from
    [PyPI](https://pypi.org/project/ncnn/1.0.20261020/): BSD-3-Clause, with the zlib and
    BSD-2-Clause notices of its parts (`licenses/ncnn-LICENSE.txt` in the release).
  - [4x-UltraSharp](https://huggingface.co/Kim2091/UltraSharp) by Kim2091, the NCNN files from
    the author's repository: [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/)
    (attribution, non-commercial, share-alike). It is licensed to the player by its author, not
    under this project's licenses.
- `licenses/HD-textures-NOTICE.txt` in the release lists the files, addresses and hashes. This
  project is not affiliated with or endorsed by Tencent or Kim2091.

## NVIDIA DLSS

- `gpu/dlss_bridge` is MIT-licensed source. Built, `ucport_dlss.dll` contains object code from
  NVIDIA's DLSS (NGX) SDK, which is licensed by NVIDIA Corporation under the
  [NVIDIA RTX SDKs License](https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt), not under the MIT
  or GPL licenses. Release packages include that license next to the bridge.
- NVIDIA's runtime DLLs (`nvngx_dlss.dll`, `nvngx_dlssg.dll`) are not part of this repository
  or of its releases. The launcher downloads them from NVIDIA's repository
  ([github.com/NVIDIA/DLSS](https://github.com/NVIDIA/DLSS), pinned release, SHA-256 checked)
  only after the player accepts NVIDIA's license.
- NVIDIA and DLSS are trademarks of NVIDIA Corporation. This project is not affiliated with or
  endorsed by NVIDIA.

## AMD FSR

- FSR 3.1 comes from FSR-Vulkan (MIT). AMD, FidelityFX and FSR are trademarks of Advanced
  Micro Devices, Inc. This project is not affiliated with or endorsed by AMD.
- FSR 4: no FSR 4 files are included. `tools/fetch_fsr4_assets.sh` can download an FSR 4
  asset set from **FireBurn's [Q2RTX](https://github.com/FireBurn/Q2RTX) repository**. Those files
  are **not** from AMD and are not distributed or endorsed by AMD; their author built them from
  FSR 4 source code that AMD briefly published under the MIT license. Downloading them is the
  user's own choice.
- `tools/fsr4cap` builds an FSR 4.1 asset set from AMD DLLs the user already has; nothing of
  AMD's is downloaded or shipped by it.
