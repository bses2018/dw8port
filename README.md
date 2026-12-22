# Dynasty Warriors 8: Xtreme Legends Complete Edition — native PC port of the PS4 version

A native Windows port of the PS4 version of *Dynasty Warriors 8: Xtreme Legends Complete
Edition* (CUSA00365). The game's own x86-64 code runs as a Windows process; its graphics are
translated to Vulkan by a modified shadPS4 renderer. It is not an emulator.

The PS4 version has higher-resolution textures than the original PC release, plus GPU strand
hair, light probes and GPU particles. This port adds 4K, high frame rates and modern
anti-aliasing on top.

> **No game files are included.** You need your own decrypted dump of CUSA00365, the base game
> `01.00`, from a PS4 you own. The port was developed with the European release (content ID
> `EP4108-CUSA00365_00-DW8WXLGAMEEU0000`); other regions are untested. Do not ask for game files or links to them.
> This project is not affiliated with KOEI TECMO GAMES, Omega Force or Sony Interactive
> Entertainment.

**Status: early and experimental.** The game boots, and Story and Free mode battles,
cutscenes and menus are playable. Not every stage has been tested. Read [Known issues](#known-issues) before you play, and
[If you get stuck](#if-you-get-stuck) when something does not happen.

## Quick start

**You need:**
- A Windows 10 or 11 PC with a graphics card from the last few years (NVIDIA, AMD or Intel)
  and an up-to-date graphics driver.
- Your own copy of the PS4 game, dumped from your own PS4: the folder named `CUSA00365`.
  This project does not provide game files and cannot help you get them.

**Then:**
1. Download the zip from the **Releases** page on the right, and unzip it into a folder of
   its own, for example `C:\Games\DW8`. Avoid `Program Files`.
2. Double-click **`DW8Launcher.exe`**. If Windows says "Windows protected your PC", click
   **More info**, then **Run anyway** (see [Is it safe to download?](#is-it-safe-to-download)).
3. Under **Game folder**, choose your `CUSA00365` folder. The checks turn green.
4. Under **Settings**, pick your resolution, and leave the frame rate at **60 FPS** for your
   first play.
5. Press **PLAY**. The first start takes a few minutes before the title screen appears,
   because the game is being set up for your PC. Later starts are quick.

**While playing:**
- Press **Insert** on the keyboard, or **L3 + R3** on a controller, to open the port's menu.
- In the game's own menus, **Options > GRAPHICS** opens the picture settings, and
  **QUIT GAME** on the main menu closes the game.
- Your saves and settings are in the `data` folder next to the launcher. Back it up before
  you update or move the port.

**Optional extras, both in the launcher under Game folder > Port:**
- **Install DLSS from NVIDIA:** sharper anti-aliasing on GeForce RTX cards.
- **Build HD textures:** sharper menus and text for 1440p and 4K, made from your own game
  files. Takes about 10 minutes on a fast graphics card, longer on slower ones.

**High frame rates (90-240 FPS) are experimental.** They look smoother, but some story events
and AI can break above 60. If something does not happen when it should, go back to 60 FPS
(see [If you get stuck](#if-you-get-stuck)). Feel free to experiment, and report what you find.

**To uninstall,** delete the folder. Nothing is installed anywhere else.

## Features

- **Gameplay and presentation:** title, menus, saves, Story and Free mode battles, cutscenes, and
  full audio (BGM, voices, 5.1 output).
- **Resolution:** native 1080p, 1440p and 4K. The game's render targets are resized; the image
  is not a stretched 1080p one. 21:9, 32:9 and 16:10 are experimental.
- **Frame rate:** the original 60, or 90, 120, 144, 165 or 240 FPS. Timers and game speed are
  scaled to match. G-Sync/VRR mode is available, and a V-Sync switch (off by default) for
  monitors without one forced by the graphics driver.
- **Anti-aliasing at native resolution:**
  - FXAA, TAA and AMD FSR 3.1 native AA (MIT, any GPU).
  - NVIDIA DLAA, optional. The launcher installs DLSS from NVIDIA; see [NVIDIA DLSS](#nvidia-dlss).
  - The port renders at native resolution; upscaling and frame generation are off in this port.
- **HD textures, optional:** sharper menus, HUD, banners and text for high resolutions, made on
  your PC from your own game files; see [HD textures](#hd-textures-optional).
- **Port menu:** Insert, or L3+R3 on a controller, opens the port's in-game menu.
- **Launcher:** game folder checks, graphics settings, keyboard/mouse bindings, save backups,
  achievements, mods, and a "Play" shortcut for Steam.
- **Input:** controller via SDL3 (PlayStation, Xbox and Switch pads); keyboard and mouse with
  mouse look.

## Playing

1. Download the latest release zip from **Releases** and unpack it anywhere you can write to
   (not Program Files).
2. Start `DW8Launcher.exe`. On **Game folder**, pick your CUSA00365 folder. It must hold
   `eboot.bin`, `sce_module`, `sce_sys`, `movie` and `LINKDATA.BIN/.IDX` to
   `LINKDATA3.BIN/.IDX`.
3. Choose resolution, frame rate and anti-aliasing, then press **PLAY**.
   - The first PLAY takes a few minutes longer: the launcher converts the game and collects
     its shaders, then the game builds about 440 shaders for your GPU before the title screen.
     This happens again only after a driver or port update. Effects that are not in the
     shipped list can still stutter once, the first time they appear.
   - `Play Dynasty Warriors 8.exe` starts the game with the saved settings without the
     launcher.

**Requirements:**
- Windows 10 (1903+) or 11, 64-bit.
- A Vulkan 1.3 GPU with a current driver.
- 16 GB RAM recommended. There is no tested minimum spec yet.

Nothing else needs installing: the launcher's Python tools run on the copy of Python included
in `python\` (with numpy and Pillow in `pylibs\`). Settings (`dw8port.ini`), saves, shader caches and mods live in `data\` next to
the launcher.

## Is it safe to download?

Only download the port from this repository's **Releases** page. Here is everything the release
does, so you can check it yourself:

- **What is in the zip:**
  - `DW8Launcher.exe`, `Play Dynasty Warriors 8.exe` and `bin\DynastyWarriors8.exe`, built from
    the source in this repository (GPL-2.0). You can build them yourself
    ([packaging/windows/README.md](packaging/windows/README.md)).
  - `bin\*.dll`: unmodified libraries from [MSYS2](https://www.msys2.org) (SDL3, FFmpeg, ...),
    listed with their licences in `licenses\msys2\`, and `bin\ucport_dlss.dll`, the DLSS
    bridge built from `gpu/dlss_bridge`.
  - `python\`: python.org's official
    [embeddable Python](https://www.python.org/downloads/windows/) 3.15.2, unmodified. Its
    program files are signed by the Python Software Foundation, and the zip it comes from has
    SHA-256 `d012f3aa29cf07436dae8aea1fec0fd195c2612a0b059b1f915ae0afb9ad1f62`, as published
    by python.org.
  - `pylibs\`: [numpy](https://pypi.org/project/numpy/2.5.5/) 2.5.5 and
    [Pillow](https://pypi.org/project/pillow/13.0.0/) 13.0.0, the official wheels from PyPI
    for that Python, unpacked unmodified. Two tools use them
    (`tools\graphics_tab.py`: it draws the GRAPHICS and QUIT GAME menu labels from your game's
    own pictures; `tools\dw8_hd_textures.py`: the optional [HD textures](#hd-textures-optional)). Their program files are not code-signed by their projects (only Microsoft's
    C++ runtime inside numpy is), so check the wheels instead: `numpy-2.5.5-cp315-cp315-win_amd64.whl` has SHA-256
    `ae9cfe4e985139c5f2db69d4310de7348bd0abc02cfdc06991c4419065f6fdca` and
    `pillow-13.0.0-cp315-cp315-win_amd64.whl` has
    `d4737f50d23ddd11d6685faacbb9252887dde0bc7997127757247983d74399d6`, as PyPI lists them, and
    the `RECORD` file in each `*.dist-info` folder lists the SHA-256 of every file.
  - `tools\*.py` and `scripts\*.py`: plain-text Python scripts you can read before running.
  - `SHA256SUMS.txt`: the SHA-256 of every file in the release. Each release's notes give the
    zip's own SHA-256.
- **No installer, no administrator rights:** nothing is installed. No registry entries,
  services or scheduled tasks are created, and nothing keeps running after you close the
  launcher and the game. Everything it writes stays inside its own folder (`data\`; DLSS goes
  into `bin\`). Delete the folder to remove it completely. The one thing outside it is your
  graphics driver's own shader cache, which the driver keeps for every game.
- **Your game files are only read:** the converted copy of the game code, settings, saves and
  caches are written to `data\`. If you use shadPS4, the launcher also reads its trophy key
  (`%APPDATA%\shadPS4\keys.json`) to show achievement names; it never changes it.
- **Network:**
  - The launcher connects to the internet only when you ask it to, in two places. The first is
    **Install DLSS from NVIDIA...**, after you accept NVIDIA's license. It then runs
    `tools\dw8_dlss.py`, which downloads NVIDIA's file from NVIDIA's GitHub repository and
    keeps it only if its SHA-256 matches NVIDIA's release.
  - The second is **Build HD textures...**, after you agree in its dialog. It then runs
    `tools\dw8_hd_textures.py`, which downloads the upscaler into `data\hdtools\` (41 MB):
    the [ncnn](https://pypi.org/project/ncnn/1.0.20261020/) wheel from PyPI and the
    [4x-UltraSharp](https://huggingface.co/Kim2091/UltraSharp) model from its author's
    repository on Hugging Face. Each file is kept only if its size and SHA-256 match the
    values pinned in that script (listed under [HD textures](#hd-textures-optional)). Nothing
    is uploaded, and the HD textures are made and kept on your PC.
  - The game does not go online. It contains PS4 network library code inherited from other
    ports, but that code stays switched off: only the `UC_ONLINE=1` environment variable turns
    it on, and the launcher never sets it.
  - Discord status (off by default) talks only to the Discord app on your PC, through its
    local pipe.
- **Windows warnings:** the executables are not code-signed (a certificate costs money and
  would carry a real name). Windows SmartScreen may say "Windows protected your PC" (choose
  **More info > Run anyway**), and some antivirus programs flag new, unsigned programs. The
  game also does things an antivirus may find unusual: it runs the PS4 game's code in its own
  process, maps executable memory and handles its own memory faults. You can scan the zip on
  [VirusTotal](https://www.virustotal.com) or build the port yourself.

The port was developed against this `eboot.bin` (a fake-signed SELF, 15,106,355 bytes):
```
SHA-256 652b784e1e9929811e3a61fb95e1c342288730d1aac8d32d5ca428fa63094f27
```
The port patches the game's code at fixed addresses, so other versions or regions will not work
correctly. A dump made with a different tool may have a different hash and still be the same
game. If yours differs and the game misbehaves, say so in your report.

## If you get stuck

Frame rates above 60 FPS are the newest and least tested part of the port. If a story event,
an objective, an ally or a cutscene does not trigger, or AI, hair or cloth behave oddly:

1. Set **Frame rate** to **60 FPS**, in the launcher or the in-game port menu.
2. Turn **G-Sync / VRR** **off**. With VRR on, "60" actually runs at 57 FPS through the
   high-frame-rate patch.
3. Restart the game and load your last save.

**Fixed in 0.1.2:** in *Escape from Luoyang* (Wei story), Diao Chan did not appear or did not
lead you on above 60 FPS. When something else breaks, try 60 FPS first. In a bug report, say
whether it also happens at 60.

If the picture is broken after changing settings, close the game and delete `data\dw8port.ini`
to return to the defaults. With "Native menu entries" on in the launcher (the default), the
game's own **Options > GRAPHICS** entry (in place of the PS4's NETWORK) opens the port's
picture settings and the main menu has **QUIT GAME**; the GRAPHICS page also has
**Restore Defaults** (1080p, 60 FPS, VRR off,
anti-aliasing off).

## Known issues

- **Story triggers and AI above 60 FPS:** since 0.1.2 the AI's timed decisions and the units
  out of sight run at the PS4's 60 Hz pace at any frame rate, while in-engine cutscenes keep
  their own timing. This fixed Escape from Luoyang. Other triggers or AI behaviour (a summoned
  horse that does not come, officers that struggle to reach you) may still be affected; please
  report them, and say whether they also happen at 60.
- **Physics above 60 FPS:** hair, capes, reins and weapon trails can move too fast, jitter or
  update every other frame. At 60 they look as on PS4.
- **Slowdown:** if the PC cannot hold the chosen frame rate, the game slows down, as it does on
  PS4. Pick a rate your PC holds.
- **Fire attacks (Chang Shan, Lu Bu's story, the Yellow Turban stages):**
  - **Frame rate:** since 0.1.1 the GPU reads the buffers the game rewrites every frame
    straight from shared memory, as on the PS4, instead of trapping every write. In the Chang
    Shan fire this took about 40 FPS to about 80-90 at 4K on an RTX 4090. It is on by default;
    if particles or effects look wrong, turn off "Shared GPU memory (fire performance fix)" in
    the launcher (Settings > Launch options) and please report it. Needs a GPU with
    `VK_EXT_external_memory_host` (NVIDIA and AMD have it); without it the game runs as before.
    Since 0.1.2 the first minute of a battle no longer drops to about 50 FPS while the shared
    buffers are found: the fire holds about 80-90 from the start.
  - **Missing particles:** some fire particles are drawn by the PS4's stream-out hardware,
    which the port does not emulate yet, so they are not drawn.
  - **Large fire shader (Display > Large effect shaders):** one fire compute shader is so
    large (10 MB once translated) that the graphics driver needs about 3 minutes to compile
    it (measured on an RTX 4090; slower CPUs take longer). Earlier builds froze the game while
    it compiled. Now it never blocks the game:
    - **Skip (default):** that part of the fire effect is not drawn. Nothing else changes.
    - **Build in background:** the first time a stage uses it, it compiles on a low-priority
      thread and appears once ready, part-way through the stage. It is then saved, so later
      starts load it at once (until the next driver update).
- **Shader stutter:** shaders not in the shipped list (`shaders/recipe.zip`) compile the first
  time they appear, which can stutter once. The list only holds shaders recorded in play
  (about 440 of the game's 568), because a shader can only be built once the game has drawn
  with it.
- **1440p/4K image:** some shimmering, and slight softness at 4K because the post filter assumes
  1080p. Bloom and depth of field use fixed low-resolution buffers. Faint tile seams show on
  some static menu backgrounds.
- **Anti-aliasing:** TAA Classic is blurry and TAA Sharp is barely tested. FSR 3.1 and DLAA can
  ghost on horse tails and manes. Anti-aliasing is off in split screen.
- **Strand hair:** horse tails and manes break apart with `object_motion=1` in `dw8port.ini`.
  Keep it at 0, the default.
- **Ultrawide, 16:10 and split screen:** new and untested. The HUD is centred or stretched,
  not anchored to the edges, and a second controller may not be recognised.
- **Audio:** reverb and music ducking under speech are missing.
- **Movies:** the startup logos are skipped on purpose. Story movies come from 720p sources and
  look soft.
- **Keyboard and mouse:** on-screen prompts still show controller buttons. Xbox and Switch
  button glyphs and the controller pictures are not generated automatically; see
  `tools/make_glyphs.py`.
- **MODS tab:** experimental, and the horse imports are unfinished. Leave "Use mods" off.
- **Native menu entries:** the GRAPHICS and QUIT GAME labels are drawn for the English menus of
  the European 01.00 game. With another version or language the entries still work but can keep
  the game's own labels (NETWORK, IMPORT). They can be turned off in the launcher.

## NVIDIA DLSS

DLSS is NVIDIA software and is not shipped with this port.

**Installing it:**
1. In the launcher, go to **Game folder > Port > Install DLSS from NVIDIA...**. The launcher
   shows where the files come from and links NVIDIA's license.
2. After you accept the license, it downloads `nvngx_dlss.dll` directly from NVIDIA's
   repository ([github.com/NVIDIA/DLSS](https://github.com/NVIDIA/DLSS), release `v310.9.16`).
   The port uses it as DLAA (anti-aliasing at native resolution).
3. Each file goes into `bin\` only if its SHA-256 matches NVIDIA's published file.

**Removing it:** **Remove DLSS** deletes the files again.

**Without DLSS:** the DLAA choice falls back to FSR 3.1. A GeForce RTX card is
required for DLSS.

**What the release does ship:**
- `bin\ucport_dlss.dll`, the port's bridge to DLSS. Its source (`gpu/dlss_bridge`) is MIT.
- The built DLL contains code from NVIDIA's DLSS SDK under the NVIDIA RTX SDKs License,
  included in the release as `licenses\NVIDIA-RTX-SDKs-LICENSE.txt`.

## HD textures (optional)

The game's menus, HUD, title banners and text were drawn for 1080p. The launcher can make
larger versions of them (2x or 4x) for 1440p and 4K.

- **Made on your PC, from your own game files.** No upscaled game picture comes with the port
  or is downloaded. The release only holds a list of which textures to make
  (`tools\dw8_hd_recipe.json`: 655 keys and their places in the game's archives). The launcher
  reads those textures from your `LINKDATA` files, enlarges them with an AI upscaler on your
  graphics card and saves them in `data\user\textures\hd\`.
- **How:** in the launcher, **Game folder > Port > Build HD textures...**. The dialog shows what
  will be downloaded, the licenses, the disk space and the time. Three levels are built in
  order of how visible they are: menus and HUD (520 textures), banners and titles (134), text
  (1). The launcher shows a progress bar for each, the time left, and a **Cancel** button.
  Cancelling keeps what is finished and the next build goes on from there. Every finished
  level is used from the game's next start.
- **What is downloaded** (41 MB, only after you agree, each file checked by size and SHA-256):

  | File | From | License | Size | SHA-256 |
  |---|---|---|---|---|
  | `ncnn-1.0.20261020-cp315-cp315-win_amd64.whl`: Tencent's neural-network runtime (Vulkan) | [PyPI](https://pypi.org/project/ncnn/1.0.20261020/) | BSD-3-Clause | 7.3 MB | `88b831ae1208a70cfbbc2003933619c65cd8ccca5dc6bd31872fe525ac29a975` |
  | `4x-UltraSharp-fp16.bin`: the upscaling model by Kim2091 | [Kim2091/UltraSharp](https://huggingface.co/Kim2091/UltraSharp) on Hugging Face, folder `NCNN`, commit `920fe218` | [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/) | 33.4 MB | `713ce69a8642b1907cc24da7573560dcc933faf0c74e48ab0b3b379245618701` |
  | `4x-UltraSharp-fp16.param`: its network description | the same | the same | 0.2 MB | `0332002123306541c803cd675280eee7f9cdd96f0804a47129f86ebbf9ed4174` |

  The model's license allows non-commercial use only, asks you to credit its author and to
  share adaptations under the same license. It is licensed to you by its author, not under this
  port's license.
- **Graphics card:** any card with Vulkan that runs the port (NVIDIA, AMD, Intel). The upscaler
  uses about 2 GB of video memory. Without a Vulkan card it runs on the processor, which is
  very slow.
- **Time:** 8 minutes for everything on a GeForce RTX 4090 (measured: menus and HUD 7 min 10 s,
  banners 50 s, text 1 s). Weaker cards take much longer: expect several times that on a
  mid-range card and possibly hours on integrated graphics. The launcher measures your card
  when the build starts and shows the time left. Close the game first.
- **Disk space:** 2.3 GB for the textures, plus the 41 MB download.
- **Using them:** **Settings > HD textures** in the launcher, or **HD textures** in the in-game
  menu. Both are greyed out until at least one level is built. HD textures use more video
  memory than the originals (the port caps them at 4 GB).
- **Removing them:** **Remove HD textures** in the launcher, or delete
  `data\user\textures\hd\` and `data\hdtools\`.
- Only the European `CUSA00365` 01.00 files are known to the list. A texture that is not where
  the list expects it is left out, never replaced by a wrong one.

## AMD FSR 4 (advanced, optional)

FSR 4 is not included. `tools/fetch_fsr4_assets.sh` can download an FSR 4 asset set from
**FireBurn's [Q2RTX](https://github.com/FireBurn/Q2RTX) repository**.

> These files are **not** from AMD and are not distributed or endorsed by AMD. Their author built
> them from FSR 4 source code that AMD briefly published under the MIT license. Downloading
> them is your own decision.

FSR 3.1, DLSS, TAA and native rendering do not need them.

## Building from source

See [packaging/windows/README.md](packaging/windows/README.md):

1. `git config --global core.longpaths true`, clone with `--recursive` into a short folder,
   then `bash build.sh` with MSYS2 CLANG64.
2. Optionally, the DLSS bridge with Visual Studio and NVIDIA's SDK.
3. `bash packaging/windows/package.sh` for the release zip.

## Reporting bugs

Open an issue with:
- your GPU and driver;
- the resolution, frame rate, VRR and anti-aliasing settings;
- whether the problem also happens at 60 FPS with VRR off;
- `data\run.log` from the run. Check the log for anything personal, such as folder names,
  before you attach it.

[CONTRIBUTING.md](CONTRIBUTING.md) lists the open technical problems and where to start.

## Credits and license

This port stands on the work of:
- [shadPS4](https://github.com/shadps4-emu/shadPS4);
- deadinside28's [bbport](https://github.com/deadinside28/bloodborne_pc);
- Supermedo's [Windows port](https://github.com/Supermedo/bloodborne_pc) and
  [uncharted_pc](https://github.com/Supermedo/uncharted_pc);
- IFreemz's DLSS bridge;
- FireBurn's FSR-Vulkan;
- [zmod](https://github.com/Fragonite/zmod), as the reference for frame-time scaling.

The full list and the third-party licenses are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The port is licensed under **GPL-2.0-or-later** (`LICENSE`). *Dynasty Warriors* is a trademark of
KOEI TECMO GAMES CO., LTD. PlayStation is a trademark of Sony Interactive Entertainment. NVIDIA
and DLSS are trademarks of NVIDIA Corporation; AMD and FSR are trademarks of Advanced Micro
Devices, Inc. All are used only to describe compatibility.
