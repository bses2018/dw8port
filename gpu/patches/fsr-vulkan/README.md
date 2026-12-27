# Local changes to gpu/third_party/fsr-vulkan

The submodule points at upstream FireBurn/FSR-Vulkan (`c64f093`). `build.sh` applies the
patches here to its working tree when they are not applied yet:

- `0001-...`: `UC_FSR4_PROFILE` (GPU time per FSR 4 pass) and `UC_FSR4_STATS` (driver
  statistics of each pass) in the FSR 4 v07 provider.
- `0002-...`: `#include <mutex>` in the FFX Vulkan backend; libc++ (the Windows MSYS2 CLANG64
  build) does not include it transitively.
- `0003-...`: a memory barrier before every compute pass of the FSR 3.1 bridge. Without it
  optical flow's scene-change detection read a half-built histogram and frame interpolation
  returned a copy of the current frame (frame generation showed every frame twice).
- `0004-...`: FSR 3.1 frame generation retires each frame's constant buffers and descriptor sets.
  Without it about 2 MiB of graphics memory stayed allocated for every generated frame at 4K.
