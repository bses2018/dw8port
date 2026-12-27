Dynasty Warriors 8: Xtreme Legends Complete Edition - native PC port of the PS4 version
=====================================================================================

NO GAME FILES ARE INCLUDED. You need your own decrypted dump of the PS4 game
CUSA00365 (DYNASTY WARRIORS 8: Xtreme Legends Complete Edition, version 01.00; developed
with the European release EP4108-CUSA00365_00-DW8WXLGAMEEU0000): a folder
with eboot.bin, sce_module, sce_sys, movie and LINKDATA.BIN/.IDX, LINKDATA1-3.BIN/.IDX.
This project is not affiliated with KOEI TECMO GAMES, Omega Force or Sony Interactive
Entertainment.

This is an early, experimental build. Read "Known issues" in README.md before reporting bugs.

QUICK START
1. Unzip this folder somewhere of its own, for example C:\Games\DW8 (not Program Files).
2. Double-click DW8Launcher.exe. If Windows says "Windows protected your PC", click
   "More info", then "Run anyway" (see "Is it safe?" below).
3. Under "Game folder", choose your CUSA00365 folder. The checks turn green.
4. Under "Settings", pick your resolution. Leave the frame rate at 60 FPS for your first play.
5. Press PLAY. The first start takes a few minutes before the title screen appears, because
   the game is being set up for your PC. Later starts are quick.

While playing:
- F10 on the keyboard, or L3 + R3 on a controller, opens the port's menu.
- In the game's menus, Options > GRAPHICS opens the picture settings, and QUIT GAME on the
  main menu closes the game.
- Your saves and settings are in the data folder next to the launcher. Back it up before you
  update or move the port.
- "Play Dynasty Warriors 8.exe" starts the game with your saved settings without the launcher
  (handy for Steam or a desktop shortcut).

On a slower PC, turn on "Upscaling" first (needs FSR 3.1 or DLSS as anti-aliasing). If that is not
enough, set the frame rate to 30 FPS and turn on "Frame generation": the game runs at its
full speed at 30 and the display shows 60. DLSS frame generation needs an RTX 40 or newer; FSR 3.1
works on any card.

For even motion, set the frame rate cap for your display (Settings page; applies after a restart):
- G-Sync, FreeSync or other VRR display: turn G-Sync / VRR on, V-Sync off. Frame rate = your
  refresh rate, or 60 with Frame generation on a display of 120 Hz or more.
- Other displays: V-Sync on, G-Sync / VRR off. Frame rate = your refresh rate, or exactly half of
  it with Frame generation (30 at 60 Hz, 60 at 120 Hz).
- Turn off other frame rate caps for this game (RivaTuner, NVIDIA or AMD driver). One at or just
  below the FPS the port shows causes a small hitch at regular intervals.
README.md has a table for each refresh rate under "Recommended settings".

High frame rates (90-240 FPS) are experimental: some story events and AI can break above 60.
If something does not happen when it should, go back to 60 FPS ("If you get stuck" below).

To uninstall, delete the folder.

Requirements
- Windows 10 (1903 or later) or Windows 11, 64-bit.
- A Vulkan 1.3 graphics card with a current driver.
- 16 GB of RAM recommended.
- Nothing else to install: python\ holds python.org's embeddable Python 3.15.2 (unmodified,
  signed by the Python Software Foundation), which runs the launcher's tools in tools\.
  pylibs\ holds numpy 2.5.5, Pillow 13.0.0 and ncnn 1.0.20261020 for it (the official PyPI wheels, unpacked
  unmodified), used to draw the GRAPHICS and QUIT GAME menu labels from your game's own
  pictures and to import DLC outfits.

Is it safe?
- Download the port only from the GitHub repository's Releases page. SHA256SUMS.txt lists the
  SHA-256 of every file in this folder; the release notes give the zip's.
- python\ and pylibs\ are other projects' unmodified files: README.md gives the SHA-256 of the
  python.org zip and of the three PyPI wheels they come from.
- No installer and no administrator rights. Nothing is written outside this folder (except
  the graphics driver's own shader cache): no registry entries, services or background
  programs. Delete the folder to remove it.
- The game never goes online. The launcher connects only when you ask it to: "Install DLSS
  from NVIDIA..." after you accept NVIDIA's license (download from NVIDIA's GitHub, checked by
  SHA-256), and "Build HD textures..." after you agree in its dialog (41 MB: the ncnn runtime
  from pypi.org and the 4x-UltraSharp model from its author's page on huggingface.co, each
  checked by size and SHA-256; see "HD textures" below). Nothing is uploaded.
- The programs are not code-signed, so Windows SmartScreen may warn ("More info" > "Run
  anyway") and some antivirus programs flag them. README.md explains why and how to check.

If you get stuck
- If an event, a mission objective or an ally does not trigger (for example Diao Chan not
  appearing in Escape from Luoyang), or AI, hair or cloth behave oddly: set Frame rate back to
  60 FPS (the game's original rate) AND turn G-Sync / VRR off (with VRR on, "60" runs at 57
  through the high-frame-rate patch). Then restart and load your last save. Frame rates above
  60 are experimental. Do this before reporting a bug, and say in the report whether it also
  happens at 60.
- In the game, F10 (or L3+R3 on a controller) opens the port's menu.
- Fire attacks (Chang Shan, Yellow Turban stages): parts of the fire are not drawn. This is a known
  issue (README.md).
  Display > "Large effect shaders" is on Skip by default; "Build in background" draws one more
  part of the fire after a compile of about 3 minutes or more, on a fast CPU only.
- Black screen or broken graphics after changing a setting: return to the defaults in the
  launcher, or delete data\dw8port.ini to reset the port's settings.
- The log of the last run is data\run.log; attach it to bug reports (check it for anything
  personal first, such as folder names).

NVIDIA DLSS (optional, GeForce RTX)
- DLSS is NVIDIA software and is not shipped with this port. In the launcher, "Game folder" >
  "Port" > "Install DLSS from NVIDIA..." shows NVIDIA's license; after you accept it, the
  launcher downloads nvngx_dlss.dll (and nvngx_dlssg.dll for frame generation, if you tick it) directly from NVIDIA's repository (github.com/NVIDIA/DLSS)
  into bin\ and keeps it only if it matches NVIDIA's published file. The port uses it as DLAA
  (anti-aliasing at native resolution), for upscaling and for frame generation. "Remove DLSS" deletes it again.
- bin\ucport_dlss.dll is the port's bridge to DLSS. It contains code from NVIDIA's DLSS SDK
  under the NVIDIA RTX SDKs License (licenses\NVIDIA-RTX-SDKs-LICENSE.txt); the bridge's own
  source is MIT (licenses\ucport_dlss-bridge-LICENSE.txt).
- Without DLSS, the DLAA choice falls back to AMD FSR 3.1, which works on any GPU.

Steam saves
- The launcher's "Saves" page can bring in your progress from the Steam version (gold, officers,
  weapons, story, Ambition Mode). It replaces the port's progress; the port's saves are backed up
  first. Start the port once before you import. Your Steam save is only read.

DLC outfits from Steam (optional)
- For now only the DYNASTY WARRIORS 3, 4, 5 and 6 outfit packs of the Steam version (Old Costume
  Packs) and the free Japanese voice pack are supported (the voices are not confirmed in the game
  yet). You need them installed in Steam; no DLC comes with the port.
- In the launcher: "DLC". The Steam folder is found by itself or chosen with "Browse...", your
  packs are listed, and "Import" makes the outfits on your PC from your own Steam and PS4 files.
  Both folders are only read. Nothing is downloaded or uploaded.
- Disk space: up to 2.3 GB. Any Vulkan graphics card, or the processor (slower). Cancel keeps
  the finished outfits, and the next import goes on from there.
- "Outfits on" and "Remove from the port" are on the same page.

HD textures (optional)
- Sharper menus, HUD, title banners and text for 1440p and 4K. They are made on your PC from
  your own game files: no upscaled game picture comes with the port or is downloaded. The port
  only has the list of which textures to make (tools\dw8_hd_recipe.json).
- In the launcher: "Game folder" > "Port" > "Build HD textures...". The dialog shows the
  downloads, licenses, disk space and time. It builds three levels in order (menus and HUD,
  banners and titles, text) with a progress bar for each, the time left and a Cancel button.
  Cancel keeps what is finished; the next build goes on from there. Each finished level is
  used from the game's next start.
- Downloaded once into data\hdtools\ (41 MB), only after you agree:
    ncnn 1.0.20261020, Tencent's neural-network runtime, BSD 3-Clause license, 7.3 MB,
      from https://pypi.org/project/ncnn/1.0.20261020/
    4x-UltraSharp, the upscaling model by Kim2091, license CC BY-NC-SA 4.0 (credit the
      author, non-commercial use only, share alike), 33.6 MB,
      from https://huggingface.co/Kim2091/UltraSharp
  licenses\HD-textures-NOTICE.txt lists the files and their SHA-256.
- Graphics card: any Vulkan card that runs the port (NVIDIA, AMD, Intel), about 2 GB of video
  memory. Time: 8 minutes on a GeForce RTX 4090 (measured). Weaker cards take much longer:
  several times that on a mid-range card, possibly hours on integrated graphics. Close the
  game first. Disk space: 2.3 GB.
- "HD textures" in the launcher's Settings and in the in-game menu is greyed out until at
  least one level is built. "Remove HD textures" in the launcher deletes them again.

AMD FSR 4 (optional, advanced)
- Not included. The source repository has tools\fetch_fsr4_assets.sh, which downloads FSR 4
  model files from FireBurn's Q2RTX repository on GitHub. Those files do not come from AMD
  and are not endorsed by AMD; use them at your own discretion.

Licenses
- The port is GPL-2.0-or-later (LICENSE). Third-party licenses are in licenses\.
