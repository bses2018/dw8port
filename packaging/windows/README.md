# Building the port on Windows

Players: download the release zip instead (see the main [README](../../README.md)); this page is
for building from source.

## Toolchain

Install [MSYS2](https://www.msys2.org) (`winget install MSYS2.MSYS2`), open the **MSYS2
CLANG64** shell and install the toolchain and libraries:

```bash
pacman -S --needed git patch unzip \
  mingw-w64-clang-x86_64-{toolchain,cmake,ninja,pkgconf,python} \
  mingw-w64-clang-x86_64-{vulkan-headers,vulkan-loader,vulkan-memory-allocator,glslang} \
  mingw-w64-clang-x86_64-{sdl3,fmt,boost,robin-map,xxhash,ffmpeg,zydis} \
  mingw-w64-clang-x86_64-{spirv-tools,spirv-headers,spirv-cross} \
  mingw-w64-clang-x86_64-{protobuf,openssl,zlib,miniupnpc,nlohmann-json}
```

You also need a Windows [Python 3](https://www.python.org) to run the launcher from the source
tree (it runs the tools in `tools/` before each start; `pip install pillow numpy` for the
texture and glyph tools). The release package brings its own (below).

## Build

FSR-Vulkan has very long generated file names: enable long paths in Git first and clone into a
short folder (for example `C:\src\dw8port`):

```bash
git config --global core.longpaths true
git clone --recursive <this repository> dw8port && cd dw8port
bash build.sh      # out/DynastyWarriors8.exe, out/DW8Launcher.exe, out/dw8-play.exe
```

Run `build.sh` from **Git Bash** with the CLANG64 tools first on `PATH`, or from the CLANG64
shell. If `windres` fails with "Unable to create temp file", use Git Bash:

```bash
PATH=/c/msys64/clang64/bin:/c/msys64/usr/bin:$PATH MSYSTEM=CLANG64 bash build.sh
```

`out/DW8Launcher.exe` works straight from the source tree: it finds the port folder (the one with
`tools/dw8_patches.py`), uses `out/DynastyWarriors8.exe`, and keeps settings, saves, shader caches
and mods in `data/` (`DW8_DATA_DIR` overrides).

## DLSS bridge (optional)

`gpu/dlss_bridge` (`ucport_dlss.dll`, MIT) is the only code that uses NVIDIA's DLSS (NGX) SDK.
It is built separately with Visual Studio 2022 (Build Tools are enough) against NVIDIA's SDK:

```bash
git clone --depth 1 --branch v310.9.16 https://github.com/NVIDIA/DLSS.git refs/DLSS
CMAKE_EXE=/c/msys64/clang64/bin/cmake.exe bash packaging/windows/build_dlss.sh   # from Git Bash
```

Using the SDK means accepting NVIDIA's license (`refs/DLSS/LICENSE.txt`). The script puts only
the bridge into `out/`. NVIDIA's runtime (`nvngx_dlss.dll`, `nvngx_dlssg.dll`) is never copied or
packaged: the launcher's **Install DLSS from NVIDIA** button downloads it from NVIDIA's repository
after the player accepts NVIDIA's license, and checks each file's SHA-256.

## Release package

```bash
bash packaging/windows/package.sh    # dist/dw8port-windows/ and dist/dw8port-windows-<version>.zip
```

The package holds the launcher, `Play Dynasty Warriors 8.exe`, `bin/` (the game executable,
the CLANG64 DLLs it loads and, when built, `ucport_dlss.dll` with NVIDIA's license next to it in
`licenses/`), the Python tools, python.org's embeddable Python in `python/` (downloaded once
into `refs/python`, checked against python.org's SHA-256 and the files' signatures, shipped
unmodified), numpy and Pillow in `pylibs/` (the PyPI wheels for that Python, downloaded once
into `refs/wheels`, checked against their pinned SHA-256, unpacked unmodified), the shader recipe, the licenses, the readmes and `SHA256SUMS.txt`. It never holds
game files, NVIDIA runtime DLLs or FSR 4 assets.

## Notes on the Windows build

| Topic | How it works |
|---|---|
| Guest TLS | `mov rax, fs:[0]` is rewritten to `gs:[0x1480 + 8*slot]` (the TEB's `TlsSlots[slot]`); each guest thread keeps its TCB there. The slot is claimed first thing in `main`. |
| Guest memory | A pagefile-backed section; the PS4 range 64 GiB-1 TiB is reserved as one placeholder and views replace placeholders (`VirtualAlloc2`/`MapViewOfFile3`, as in shadPS4). |
| Address space | `--disable-high-entropy-va`: heaps and thread stacks stay out of the PS4 range. |
| Faults | Vectored exception handler; `uc_setjmp`/`uc_longjmp` (`src/compat_win.c`) restore the Win64 callee-saved registers without SEH unwinding. |
| Thread stacks | Fully committed (guest code has no stack probes); the main thread stack is 16 MiB. |
| Timers | High-resolution waitable timers (`compat_sleep_ns`). |
| Linking | `libucgpu.a` is linked into `DynastyWarriors8.exe` by CMake (`gpu/CMakeLists.txt`) with a manifest for UTF-8 and long paths. |
| Source paths | `-ffile-prefix-map` makes source paths in the binaries relative to the checkout. |
