"""Which imports of the game would reach the port's "unsupported import" trap.

Usage: python tools/coverage.py analysis/imports.tsv [link.json] > analysis/missing.tsv
Provided = a name in a RuntimeExport table or name check of src/*.c, or a NID registered by the
GPU library's shadPS4 sources (LIB_FUNCTION), or (with link.json) bound to the game's libc/Fios2.
"""
import csv, glob, json, re, sys
rows = list(csv.DictReader(open(sys.argv[1], encoding='utf-8'), delimiter='\t'))
names, nids = set(), set()
for path in glob.glob('src/*.c'):
    text = open(path, encoding='utf-8', errors='replace').read()
    names |= set(re.findall(r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)"\s*,', text))
    nids |= {m.split('#')[0] for m in re.findall(r'"([A-Za-z0-9+\-]{11})#[^"]*"', text)}
cm = open('gpu/CMakeLists.txt', encoding='utf-8').read()
for path in glob.glob('gpu/shadps4/core/libraries/**/*.cpp', recursive=True) + glob.glob('gpu/ucnet/**/*.cpp', recursive=True):
    nids |= set(re.findall(r'LIB_FUNCTION\("([^"]+)"', open(path, encoding='utf-8', errors='replace').read()))
unresolved = None
if len(sys.argv) > 2:
    unresolved = {n.split('#')[0] for n in json.load(open(sys.argv[2]))['unresolved_imports']}
w = csv.writer(sys.stdout, delimiter='\t', lineterminator='\n')
w.writerow(['file', 'library', 'nid', 'name'])
seen = set()
for r in rows:
    if r['file'] not in ('eboot.bin', 'libc.prx', 'libSceFios2.prx'):
        continue
    if r['nid'] in seen or r['name'] in names or r['nid'] in nids:
        continue
    if unresolved is not None and r['nid'] not in unresolved:
        continue  # bound natively to libc.prx / libSceFios2.prx
    seen.add(r['nid'])
    w.writerow([r['file'], r['library'], r['nid'], r['name']])
