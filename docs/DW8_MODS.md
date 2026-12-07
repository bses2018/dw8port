# Mods and the launcher (Dynasty Warriors 8)

## Launcher

`out/DW8Launcher.exe` (built with the port: `bash build.sh`) is a small Windows app next to
`DynastyWarriors8.exe`:

| Page | What it does |
|---|---|
| Play | Checks that everything is in place and starts the game exactly as `work/boot.sh` does (environment, game patch file, shader prebuild), plus the mods overlay. Shows the preparation steps and the game's `run.log`. |
| Game folder | Choose and check your own dump of CUSA00365 (eboot.bin, param.sfo title and version, the four LINKDATA archives); the port, data folder, DLSS files, HD pack; the Python and library folders it uses. |
| Settings | The in-game menu's settings (`dw8port.ini`, the same keys and values): resolution (16:9, 21:9, 32:9, 16:10), HUD layout on wide screens, frame rate, G-Sync/VRR, frame pacing, anti-aliasing (Off/FXAA/TAA/FSR 3.1/DLAA), DLSS model, TAA mode, hair anti-ghosting, anisotropic filtering, HD textures, DW3R ground, depth of field, large effect shaders, field of view, button icons, menu artwork, achievement notices, Discord status, save backups; and the launcher's own launch options. |
| Controllers | Connected controllers; which controller button does each game action (`pad.*` in `input.ini`); invert camera. |
| Keyboard | Rebinds keys and mouse buttons (`key.*` in `input.ini`, the file the in-game KEYBOARD tab edits); mouse look and sensitivity. |
| Mods | This mod library (below): switch, toggles, load order, install from a folder or .zip, check. |
| Saves | The saves in `user/savedata`; backups in `user/savedata_backups` (the layout of the game's own start-up backups and `tools/dw8_save_backup.py`): back up now with a label, the game's `save_backups` setting, restore (backs the current saves up first, as `-before-restore`) and delete. |
| Achievements | Reads `user/achievements.json` (`tools/dw8_achievements.py`: id, name, description, grade, hidden, icon, unlocked_at / unlocked_unix) with the trophy pictures in `user/achievements/`. |

Command line: `DW8Launcher.exe --play` starts the game with the saved settings without a window
(the in-game "Apply and restart" uses `--play --restarted`; `dw8-play.exe` runs `--play`);
`--play --dry-run` prepares everything and writes the command and environment to
`<data>/launcher.log` without starting anything; `--screenshot <dir>` renders every page to PNG.

Files: `<data>/launcher.ini` (the launcher's own settings), `<data>/launcher.log` (the last
start's preparation). The data folder is `work/` next to `dw8_pc` (or `DW8_DATA_DIR`).

## Mods

A mod replaces entries of the game's archives (`LINKDATA*.IDX/.BIN`). The game files are never
changed: at every start the enabled mods are merged into one overlay folder,
`<data>/out/linkdata_mods`, which the port reads through `UC_LINKDATA_MODS`
(`src/runtime_file.c`).

```text
work/user/
  mods.json                     switches and load order (the launcher writes it)
  mods/
    <Mod name>/
      mod.json                  optional manifest
      LINKDATA1/960.bin         replaces entry 960 of LINKDATA1
      LINKDATA3/12.bin          (any number of entries, any archive)
      preview.png               optional picture for the launcher
```

An entry file is the entry as the game reads it, decompressed: what
`python tools/linkdata_mod.py extract <game> LINKDATA1 960 out.bin` gives for the original.

`mod.json`:

```json
{
  "format": 1,
  "name": "Red Hare (DW3 Remastered)",
  "author": "...",
  "version": "4",
  "description": "What it changes.",
  "game": "CUSA00365",
  "entries": {"LINKDATA1/960.bin": "Red Hare: model and textures"},
  "requires": {"model_pool": "0x380000,0x40000"},
  "env": {}
}
```

- `entries` is optional documentation; the folders are what counts (a listed entry that is
  missing is reported).
- `requires.model_pool`: larger models need a larger model GPU pool block
  (`tools/dw8_patches.py modelpool=<vertex block>[,<index block>]`, `DW8_MODEL_POOL`). With
  several mods the largest vertex and the largest index block are used (never below the game's
  0x69000 / 0x19000).
- `env`: other variables the game needs; when two mods set the same one, the later wins.

Load order: `mods.json` `{"enabled": true, "order": [...], "disabled": [...]}`. New folders are
added at the end, enabled. When two enabled mods replace the same entry, the one lower in the
list wins and the conflict is printed (launcher Mods page and `launcher.log`).

Tool (`tools/dw8_mods.py`, Python 3, no extra packages):

```sh
python tools/dw8_mods.py list                      # the library, its problems
python tools/dw8_mods.py build                     # merge into <data>/out/linkdata_mods; prints ENV lines
python tools/dw8_mods.py create --name NAME --entry LINKDATA1/960=file.bin [--model-pool 0x380000,0x40000] [--disabled]
python tools/dw8_mods.py install <folder or .zip>
python tools/dw8_mods.py set --enable NAME | --disable NAME | --order A,B | --enabled 0
```

`build` is quick when nothing changed (a stamp of the mods' files and the game index in
`mods_build.json`). Each replacement is stored uncompressed, 0x80-aligned, past the end of the
game's `.BIN`, exactly as `tools/linkdata_mod.py build`.

Without the launcher: `python tools/dw8_mods.py build`, then start with the printed variables,
e.g. `UC_LINKDATA_MODS='<data>\out\linkdata_mods' DW8_MODEL_POOL=0x380000,0x40000 bash work/boot.sh`.

Mods made from other games (such as the Red Hare from DYNASTY WARRIORS 3: Complete Edition
Remastered, `tools/redhare_*.py`) are built on your PC from your own copy of that game; they are
user data in `work/user/mods` and are never part of the port.
