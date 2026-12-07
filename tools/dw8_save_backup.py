# SPDX-License-Identifier: GPL-2.0-or-later
"""Save backups of the port (work/agents/extras.md): list, make, restore.

    python tools/dw8_save_backup.py list    [--user work/user]
    python tools/dw8_save_backup.py backup  [--user work/user]          a backup now
    python tools/dw8_save_backup.py restore <name | latest> [--user work/user] [--force]

The saves are <user>/savedata (savedata/1/CUSA00365/SAVEDATA00 and its .sce_sys). Backups are
<user>/savedata_backups/<YYYYMMDD-HHMMSS>/savedata plus manifest.txt ("path size mtime" per file),
the same layout the runtime makes at each start with save_backups=N in dw8port.ini
(src/runtime_savebackup.c). A restore first copies the current saves to
<YYYYMMDD-HHMMSS>-before-restore (never removed automatically), then replaces savedata whole. It
refuses while DynastyWarriors8.exe runs (the game would overwrite the restored saves); --force
skips that check.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

NAME = re.compile(r"^\d{8}-\d{6}(-\d+)?(-before-restore)?$")


def manifest(root):
    """Same text as the runtime's manifest(): files sorted per folder, "rel size mtime" lines."""
    lines = []

    def walk(rel):
        folder = root / rel if rel else root
        try:
            names = sorted(os.listdir(folder))
        except OSError:
            return
        for name in names:
            sub = f"{rel}/{name}" if rel else name
            st = (root / sub).stat()
            if (root / sub).is_dir():
                walk(sub)
            else:
                lines.append(f"{sub} {st.st_size} {int(st.st_mtime)}\n")
    walk("")
    return "".join(lines)


def backups(root):
    if not root.is_dir():
        return []
    return sorted((p for p in root.iterdir() if p.is_dir() and NAME.match(p.name)), key=lambda p: p.name,
                  reverse=True)


def size_of(path):
    return sum(f.stat().st_size for f in path.rglob("*") if f.is_file())


def game_running():
    if os.name != "nt":
        return False
    try:
        out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq DynastyWarriors8.exe"], capture_output=True,
                             text=True, timeout=10).stdout
    except (OSError, subprocess.SubprocessError):
        return False
    return "DynastyWarriors8.exe" in out


def make_backup(user, suffix=""):
    source, root = user / "savedata", user / "savedata_backups"
    text = manifest(source)
    if not text:
        print("No saves to back up.")
        return None
    root.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    name, k = stamp + suffix, 2
    while (root / name).exists():
        name, k = f"{stamp}-{k}{suffix}", k + 1
    temp = root / (name + ".tmp")
    shutil.rmtree(temp, ignore_errors=True)
    shutil.copytree(source, temp / "savedata")
    (temp / "manifest.txt").write_text(text, encoding="utf-8", newline="\n")
    temp.rename(root / name)
    print(f"Backup: {root / name} ({size_of(root / name) // 1024} KB)")
    return root / name


def cmd_list(user):
    found = backups(user / "savedata_backups")
    current = manifest(user / "savedata")
    if not found:
        print("No backups yet.")
    for b in found:
        try:
            same = (b / "manifest.txt").read_text(encoding="utf-8") == current
        except OSError:
            same = False
        print(f"{b.name:32s} {size_of(b) // 1024:6d} KB{'  (same as the current saves)' if same else ''}")
    return 0


def cmd_restore(user, which, force):
    found = backups(user / "savedata_backups")
    pick = None
    if which == "latest":
        pick = next((b for b in found if not b.name.endswith("-before-restore")), None)
    else:
        pick = next((b for b in found if b.name == which), None)
    if pick is None or not (pick / "savedata").is_dir():
        print(f"No backup named {which!r} (see: list).")
        return 1
    if not force and game_running():
        print("DynastyWarriors8.exe is running: close the game first (or --force).")
        return 1
    saves = user / "savedata"
    if saves.is_dir() and manifest(saves):
        make_backup(user, "-before-restore")
    incoming, outgoing = user / "savedata.restore.tmp", user / "savedata.old.tmp"
    shutil.rmtree(incoming, ignore_errors=True)
    shutil.rmtree(outgoing, ignore_errors=True)
    shutil.copytree(pick / "savedata", incoming)
    if saves.exists():
        saves.rename(outgoing)
    incoming.rename(saves)
    shutil.rmtree(outgoing, ignore_errors=True)
    print(f"Restored {pick.name} -> {saves}")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("command", choices=["list", "backup", "restore"])
    p.add_argument("name", nargs="?", default="latest")
    p.add_argument("--user", default=str(Path(__file__).resolve().parents[2] / "work" / "user"))
    p.add_argument("--force", action="store_true")
    a = p.parse_args(argv)
    user = Path(a.user)
    if a.command == "list":
        return cmd_list(user)
    if a.command == "backup":
        return 0 if make_backup(user) else 1
    return cmd_restore(user, a.name, a.force)


if __name__ == "__main__":
    sys.exit(main())
