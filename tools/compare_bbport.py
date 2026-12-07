"""Compare the Uncharted imports with what bbport (Bloodborne port) implements.

Usage: python compare_bbport.py <imports.tsv> <bloodborne_pc dir> <aerolib.inl> <bb_imports.tsv> > coverage.tsv
Adds columns: status (bbport | game-module | missing), and whether Bloodborne itself imports it.
"""
import csv
import glob
import os
import re
import sys

imports_tsv, bb_dir, aerolib, bb_imports_tsv = sys.argv[1:5]

name_to_nids = {}
for m in re.finditer(r'STUB\(\s*"([^"]+)"\s*,\s*([^)\s]+)\s*\)', open(aerolib, encoding="utf-8").read()):
    name_to_nids.setdefault(m.group(2), set()).add(m.group(1))

implemented = set()
for path in glob.glob(os.path.join(bb_dir, "src", "runtime*.c")):
    for s in re.findall(r'"([^"\n]+)"', open(path, encoding="utf-8", errors="replace").read()):
        if "#" in s:
            implemented.add(s.split("#")[0])
        else:
            implemented |= name_to_nids.get(s, set())
for path in glob.glob(os.path.join(bb_dir, "gpu", "shadps4", "core", "libraries", "**", "*.cpp"), recursive=True):
    implemented |= set(re.findall(r'LIB_FUNCTION\("([^"]+)"', open(path, encoding="utf-8", errors="replace").read()))

bb_nids = {r["nid"] for r in csv.DictReader(open(bb_imports_tsv, encoding="utf-8"), delimiter="\t")}

# Imports satisfied by the game's own bundled modules (sce_module), linked natively as bbport does.
GAME_MODULES = {"libc", "libSceFios2"}

rows = list(csv.DictReader(open(imports_tsv, encoding="utf-8"), delimiter="\t"))
w = csv.writer(sys.stdout, delimiter="\t", lineterminator="\n")
w.writerow(list(rows[0].keys()) + ["status", "bloodborne_imports"])
for r in rows:
    if r["module"] in GAME_MODULES:
        status = "game-module"
    elif r["nid"] in implemented:
        status = "bbport"
    else:
        status = "missing"
    w.writerow(list(r.values()) + [status, "yes" if r["nid"] in bb_nids else "no"])
