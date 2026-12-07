"""Builds the shader recipe the port ships (shaders/recipe.zip) from a shader cache.

A cache the port wrote while the game was played (user/cache/CUSA00365) holds, per shader
permutation, a .meta (the shader's description and the draw state it was translated for) and its
SPIR-V (.spv, made for that GPU), and a .key per pipeline. The recipe keeps the .meta and .key
entries: no game code and nothing that depends on the GPU. At a player's first start the port
translates them again for their GPU from the game's own shaders (tools/dw8_gcn_shaders.py;
PrebuildFromRecipe in gpu/shadps4/video_core/renderer_vulkan/vk_pipeline_serialization.cpp).
After the CTR port's tools/shader_recipe.py (github.com/Ryu7w7/OCTR-NitroFueled-PC).

A cache numbers each shader's permutations in the order it met them: caches of different sessions
or players cannot be combined file by file, so a recipe is always one cache's entries.

Only complete entries are kept: a vertex shader with a fetch shader needs its vertex-buffer
descriptors (the "SHRP" block at the end of the .meta, recorded since 2026-10-19; older entries are
completed at their next use in play), or the prebuild cannot translate it and skips it, and so every
pipeline using it. --keep-incomplete keeps them anyway.

    python tools/dw8_shader_recipe.py <cache folder> --out shaders/recipe.zip
    python tools/dw8_shader_recipe.py <cache folder> --out shaders/recipe.zip --update
        (writes only when the cache has more usable shaders or pipelines than the recipe)
"""
import argparse
import re
import struct
import sys
import zipfile
from pathlib import Path

META = re.compile(r'0x[0-9a-f]{16}\.meta$')
KEY = re.compile(r'[gc]_0x[0-9a-f]{16}\.key$')
# StageSpecialization::Serialize writes the resource bitset as a string of MaxStageResources (128)
# '0'/'1' characters (u64 length first); the fetch shader data size (u64) follows it.
BITSET = re.compile(rb'[01]{128}')
SHARPS_MAGIC = b'SHRP'
SHARP_BYTES = 24  # ReplaySharp: u32 ptr_index, u32 dword_offset, 4 x u32
MAX_SHARPS = 64


def meta_complete(blob):
    """True when the prebuild can translate this entry: no fetch shader, or the fetch shader's
    vertex-buffer descriptors were recorded."""
    m = BITSET.search(blob, 24)
    if not m or m.start() < 32 or struct.unpack_from('<Q', blob, m.start() - 8)[0] != 128:
        return True  # unknown layout: left to the prebuild's own checks
    has_fetch = struct.unpack_from('<Q', blob, m.end())[0] != 0
    if not has_fetch:
        return True
    tail = max(0, len(blob) - 8 - SHARP_BYTES * MAX_SHARPS)
    return blob.rfind(SHARPS_MAGIC, tail) >= 0


def key_refs(blob, names):
    """The shader permutations (meta names) a .key refers to: its stage hashes (graphics) or its
    permutation hash (compute), found as aligned u64 values."""
    found = set()
    for o in range(8, len(blob) - 7, 8):
        name = '0x%016x' % struct.unpack_from('<Q', blob, o)[0]
        if name in names:
            found.add(name)
    return found


def select(entries, keep_incomplete):
    """entries: {name: bytes} of .meta and .key files -> (metas, keys, stats)."""
    metas = {n: b for n, b in entries.items() if n.endswith('.meta')}
    keys = {n: b for n, b in entries.items() if n.endswith('.key')}
    complete = {n for n, b in metas.items() if meta_complete(b)}
    names = {n[:-5] for n in metas}
    usable_names = {n[:-5] for n in complete}
    good_keys = set()
    dangling = 0
    for n, b in keys.items():
        refs = key_refs(b, names)
        if not refs:
            dangling += 1  # its shaders are not in this cache (another cache generation)
            continue
        if refs <= usable_names:
            good_keys.add(n)
    stats = {'metas': len(metas), 'complete': len(complete), 'keys': len(keys),
             'usable_keys': len(good_keys), 'dangling_keys': dangling}
    if keep_incomplete:
        return metas, keys, stats
    return ({n: metas[n] for n in sorted(complete)}, {n: keys[n] for n in sorted(good_keys)},
            stats)


def read_cache(cache):
    return {f.name: f.read_bytes() for f in sorted(cache.iterdir())
            if META.match(f.name) or KEY.match(f.name)}


def read_zip(path):
    with zipfile.ZipFile(path) as z:
        return {n: z.read(n) for n in z.namelist() if META.match(n) or KEY.match(n)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('cache', help='a shader cache folder (user/cache/CUSA00365)')
    p.add_argument('--out', required=True)
    p.add_argument('--update', action='store_true',
                   help='write only when the cache gives more usable shaders or pipelines than --out has')
    p.add_argument('--keep-incomplete', action='store_true',
                   help='keep entries the prebuild cannot translate (old behaviour)')
    a = p.parse_args()
    cache = Path(a.cache)
    if not cache.is_dir():
        sys.exit(f'{cache}: not a folder')
    entries = read_cache(cache)
    if not any(n.endswith('.meta') for n in entries):
        sys.exit(f'{cache}: no shader entries')
    metas, keys, stats = select(entries, a.keep_incomplete)
    versions = {}
    for b in metas.values():
        if len(b) >= 8:
            v = struct.unpack('<II', b[:8])
            versions[v] = versions.get(v, 0) + 1
    out = Path(a.out)
    print(f'{cache}: {stats["metas"]} shaders ({stats["complete"]} complete), {stats["keys"]} pipelines '
          f'({stats["usable_keys"]} usable, {stats["dangling_keys"]} without their shaders)')
    if a.update and out.is_file():
        try:
            _, _, old = select(read_zip(out), False)
        except (OSError, zipfile.BadZipFile):
            old = {'complete': -1, 'usable_keys': -1}
        if stats['complete'] <= old['complete'] and stats['usable_keys'] <= old['usable_keys']:
            print(f'{out}: up to date ({old["complete"]} shaders, {old["usable_keys"]} pipelines)')
            return
    out.parent.mkdir(parents=True, exist_ok=True)
    temp = out.with_suffix('.tmp')
    with zipfile.ZipFile(temp, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name in list(metas) + list(keys):
            info = zipfile.ZipInfo(name, date_time=(2026, 1, 1, 0, 0, 0))  # same bytes for the same cache
            info.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(info, (metas.get(name) or keys.get(name)))
    temp.replace(out)
    print(f'{out}: {len(metas)} shaders, {len(keys)} pipelines, {out.stat().st_size // 1024} KB '
          f'(meta/binary versions: {versions})')


if __name__ == '__main__':
    main()
