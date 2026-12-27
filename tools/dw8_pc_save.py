# SPDX-License-Identifier: GPL-2.0-or-later
"""Bring a Steam save of Dynasty Warriors 8: Xtreme Legends Complete Edition into the port.

    python dw8_pc_save.py find                                     list the Steam saves on this PC
    python dw8_pc_save.py show    [save.dat]                       check a save and show what is in it
    python dw8_pc_save.py convert [save.dat] --user <user folder> --out APP.BIN   write a file, change nothing else
    python dw8_pc_save.py import  [save.dat] --user <user folder>  back up the port's saves, then replace the save
    python dw8_pc_save.py status  [save.dat] --user <user folder>  both saves in short, for the launcher

Without save.dat the newest Steam save found is used. The Steam save is only ever read.

What is copied: all progress (gold, officers, weapons, story, Ambition Mode). What is not: the
settings and the local score rankings (the port's own are kept, as the game's PS3 / Vita cross-save
does) and a battle suspended half-way (its data differs between PC and PS4). Both games read and write the progress with the same
fields at the same places; only the version number and the PC's two scrambling layers differ.
"""
import argparse
import array
import ctypes
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

MASK = 0xFFFFFFFF
PC_FILE = 0xB7F49            # u16 checksum, u16 seed, scrambled save
PC_VERSION = 0x190227F0      # the PC game refuses anything newer; so do we
PC_OTHER = 0xA28A7 + 4       # Dynasty Warriors 8 without Xtreme Legends
PS4_FILE = 0xD0F45
PS4_VERSION = 0x131002F0
SETTINGS = slice(0x4, 0xE4)
RANKINGS = slice(0x1FF2D, 0x20895)   # 100 score entries; the starting scores differ between PC and PS4
PROGRESS_END = 0x20895       # after it: the suspended battle, first byte 0 = none
GOLD, KOS, OFFICERS, OFFICER_SIZE = 0x105, 0x109, 0x7FC9, 72


class SaveError(Exception):
    """A plain sentence for the player."""


def decode(raw):
    """Steam save.dat -> plain save. Checks both checksums."""
    if len(raw) == PC_OTHER:
        raise SaveError("This looks like a save of Dynasty Warriors 8 without Xtreme Legends; only Xtreme Legends "
                        "Complete Edition saves can be converted.")
    if len(raw) != PC_FILE:
        raise SaveError(f"This is not a Dynasty Warriors 8 XL save from Steam ({len(raw)} bytes, expected {PC_FILE}).")
    want, seed = struct.unpack_from("<HH", raw)
    body = raw[4:]
    # Outer layer: 32-bit words XORed with every third value of a generator; the odd byte left over
    # uses the low 8 bits of the same generator, started again from the seed.
    mul, add = 1, 0
    for _ in range(3):
        mul, add = mul * 0x5B1A7851 & MASK, (add * 0x5B1A7851 + 0xCE4E) & MASK
    words = array.array("I", body[:len(body) // 4 * 4])
    if sys.byteorder == "big":
        words.byteswap()
    state = seed
    for i in range(len(words)):
        state = (state * mul + add) & MASK
        words[i] ^= state
    if sys.byteorder == "big":
        words.byteswap()
    data = bytearray(words.tobytes())
    small = seed & 0xFF
    for b in body[len(data):]:
        small = (small * mul + add) & 0xFF
        data.append(b ^ small)
    if sum(struct.unpack(f"<{len(data) // 2}H", data[:len(data) // 2 * 2])) & 0xFFFF != want:
        raise SaveError("The Steam save is damaged (its checksum does not match).")
    # Inner layer: every byte but the last, which holds the sum of the others.
    state = 0x13100200
    for i in range(len(data) - 1):
        state = (state * 0x41C64E6D + 0x3039) & MASK
        data[i] ^= state >> 16 & 0xFF
    if sum(data[:-1]) & 0xFF != data[-1]:
        print("Note: the save's second checksum does not match. The Steam game ignores this, so it is only a warning.",
              file=sys.stderr)
    version = struct.unpack_from("<I", data)[0]
    if version & 0xFF != 0xF0 or version > PC_VERSION:
        raise SaveError(f"This Steam save has an unknown version ({version:#x}).")
    return bytes(data)


def check_port_save(data):
    if len(data) != PS4_FILE or struct.unpack_from("<I", data)[0] != PS4_VERSION:
        raise SaveError("The port's current save is not in the expected format, so it was left alone.")


def convert(plain, port_save):
    """Plain Steam save + the port's current save (for its settings and rankings) -> APP.BIN."""
    out = bytearray(PS4_FILE)
    out[:PROGRESS_END] = plain[:PROGRESS_END]
    struct.pack_into("<I", out, 0, PS4_VERSION)
    check_port_save(port_save)
    for part in (SETTINGS, RANKINGS):        # the two parts the game's own cross-save leaves alone
        out[part] = port_save[part]
    return bytes(out)


def summary(save):
    gold, kos = (struct.unpack_from("<I", save, o)[0] for o in (GOLD, KOS))
    levels = [save[OFFICERS + OFFICER_SIZE * i + 0x17] + 1 for i in range(100)]
    return gold, kos, max(levels), sum(1 for v in levels if v > 1)


def describe(save):
    gold, kos, top, trained = summary(save)
    return f"gold {gold:,}, total KOs {kos:,}, highest officer level {top}, officers above level 1: {trained}"


def documents():
    """The Documents folder(s), also when OneDrive or the user moved it."""
    found = []
    if os.name == "nt":
        buf = ctypes.create_unicode_buffer(260)
        if ctypes.windll.shell32.SHGetFolderPathW(None, 5, None, 0, buf) == 0:
            found.append(Path(buf.value))
    for name in ("OneDrive", "USERPROFILE"):
        if os.environ.get(name):
            found.append(Path(os.environ[name]) / "Documents")
    return found


def find_saves():
    saves = {}
    for base in documents():
        for path in base.glob("TecmoKoei/*/Savedata/save.dat"):
            saves[os.path.normcase(str(path.resolve()))] = path
    good = [p for p in saves.values() if p.stat().st_size in (PC_FILE, PC_OTHER)]
    return sorted(good, key=lambda p: p.stat().st_mtime, reverse=True)


def game_running():
    if os.name != "nt":
        return False
    try:
        run = subprocess.run(["tasklist", "/FI", "IMAGENAME eq DynastyWarriors8.exe"], capture_output=True,
                             text=True, errors="replace", timeout=10, creationflags=0x08000000)
    except (OSError, subprocess.SubprocessError):
        run = None
    if run is None or run.returncode or not run.stdout.strip():
        raise SaveError("Could not check whether the game is running, so nothing was changed.")
    return "dynastywarriors8.exe" in run.stdout.lower()


def back_up(user):
    """Same folder layout as tools/dw8_save_backup.py, which can list and restore it. "-before-restore"
    keeps the game's automatic clean-up of old backups away from it."""
    source, root = user / "savedata", user / "savedata_backups"
    files = sorted(p for p in source.rglob("*") if p.is_file()) if source.is_dir() else []
    if not files:
        return None
    stamp, k = time.strftime("%Y%m%d-%H%M%S"), 2
    name = f"{stamp}-before-restore"
    while (root / name).exists():
        name, k = f"{stamp}-{k}-before-restore", k + 1
    temp = root / (name + ".tmp")
    shutil.copytree(source, temp / "savedata")
    for p in files:
        if (temp / "savedata" / p.relative_to(source)).read_bytes() != p.read_bytes():
            raise SaveError("The backup of the current save did not match, so nothing was changed.")
    lines = [f"{p.relative_to(source).as_posix()} {p.stat().st_size} {int(p.stat().st_mtime)}\n" for p in files]
    (temp / "manifest.txt").write_text("".join(lines), encoding="utf-8", newline="\n")
    temp.rename(root / name)
    return root / name


def import_save(plain, user, log=print):
    if game_running():
        raise SaveError("Dynasty Warriors 8 is running. Close it first, or it would overwrite the imported save.")
    title = user / "savedata" / "1" / "CUSA00365"
    target = title / "SAVEDATA00" / "APP.BIN"
    if not target.is_file():
        raise SaveError("The port has no save yet. Start the game once and let it create its save data, then import.")
    current = target.read_bytes()
    new = convert(plain, current)                       # refuses before anything is written
    log("Save in the port now: " + describe(current))
    backup = back_up(user)
    log(f"Backup of the port's saves: {backup}")
    log(f"  to undo: python tools/dw8_save_backup.py restore {backup.name}")
    temp = target.with_name("APP.BIN.import")
    try:
        temp.write_bytes(new)
        if temp.read_bytes() != new:
            raise SaveError("Writing the save failed; the old one is still in place.")
        os.replace(temp, target)
    finally:
        temp.unlink(missing_ok=True)
    log("Imported: " + describe(new))
    log("Your settings and score rankings were kept.")
    return backup


def status(path, user):
    """What the launcher's Saves page shows, one "@word text" line each. Changes nothing."""
    port = user / "savedata" / "1" / "CUSA00365" / "SAVEDATA00" / "APP.BIN"
    if port.is_file():
        data = port.read_bytes()
        try:
            check_port_save(data)
            print("@port " + describe(data))
        except SaveError as e:
            print(f"@porterror {e}")
    try:
        if path is None:
            path = next(iter(find_saves()), None)
            if path is None:
                return
        if not path.is_file():
            raise SaveError(f"There is no file {path}.")
        print(f"@save {time.strftime('%Y-%m-%d %H:%M', time.localtime(path.stat().st_mtime))} {path}")
        plain = decode(path.read_bytes())
        print("@steam " + describe(plain))
        if plain[PROGRESS_END]:
            print("@suspended")
    except (SaveError, OSError) as e:
        print(f"@error {e}")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("command", choices=["find", "show", "convert", "import", "status"])
    p.add_argument("save", nargs="?", type=Path)
    p.add_argument("--user", type=Path, help="the port's user folder (the one with savedata in it)")
    p.add_argument("--out", type=Path)
    a = p.parse_args(argv)
    if a.command in ("import", "convert", "status") and not a.user:
        p.error(f"{a.command} needs --user")
    if a.command == "convert" and not a.out:
        p.error("convert needs --out")
    try:
        if a.command == "status":
            status(a.save, a.user)
            return 0
        if a.command == "find" or a.save is None:
            found = find_saves()
            if not found:
                raise SaveError(r"No Steam save found. It is normally Documents\TecmoKoei\Dynasty Warriors 8\Savedata\save.dat"
                                "; choose the file yourself if it is somewhere else.")
            if a.command == "find":
                for path in found:
                    print(f"{time.strftime('%Y-%m-%d %H:%M', time.localtime(path.stat().st_mtime))}  {path}")
                return 0
            a.save = found[0]
        if not a.save.is_file():
            raise SaveError(f"There is no file {a.save}.")
        plain = decode(a.save.read_bytes())
        print(f"Steam save: {a.save}\n  " + describe(plain))
        if plain[PROGRESS_END]:
            print("  A battle is suspended in this save; it cannot be carried over. Finish it on Steam first to keep it.")
        if a.command == "convert":
            if a.out.exists():
                raise SaveError(f"{a.out} already exists; choose another name.")
            current = a.user / "savedata" / "1" / "CUSA00365" / "SAVEDATA00" / "APP.BIN"
            if not current.is_file():
                raise SaveError("The port has no save yet. Start the game once so it creates one.")
            a.out.write_bytes(convert(plain, current.read_bytes()))
            print(f"Written: {a.out}")
        elif a.command == "import":
            import_save(plain, a.user)
        return 0
    except (SaveError, OSError) as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
