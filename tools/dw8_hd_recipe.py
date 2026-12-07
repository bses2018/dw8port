#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Writes tools/dw8_hd_recipe.json: WHICH textures the launcher's "Build HD textures" makes larger
and where each one is in the game files. A developer tool (the release ships only its output).

  python tools/dw8_hd_recipe.py <game dir> <hd set dir> [out.json]

<hd set dir> is a developer's textures/hd folder: only its file names and DDS headers are read
(key, the game's size, the scale, the kind of file); no picture of the game goes into the recipe,
just keys (hashes), sizes and places, like shaders/recipe.zip. Every G1T texture of the four
LINKDATA archives is hashed with the port's replacement key (TexReplace::Key) to find the place of
each key: archive, entry, the parts down to the G1T, the texture's number in it.

Kinds:  ui      RGBA8 menu and HUD textures: the model on colour and on alpha     (level 1)
        vector  the minimap arrow, drawn by tools/make_arrow_hd.py                (level 1)
        banner  BC1/BC3 title and stage-name banners: the model, same format      (level 2)
        font    the text atlas: alpha scaled and steepened, no model              (level 3)
Textures of the set that are not in the archives (pictures the game makes while it runs: video
frames, render targets, composed name plates) are left out and listed.

The pip package xxhash makes the scan take a minute; without it the port's own XXH3
(tools/dw8_game_textures.py, numpy) is used and it takes much longer.
"""
import json
import os
import struct
import sys
from multiprocessing import Pool

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import linkdata_mod  # noqa: E402

ARCHIVES = ('LINKDATA', 'LINKDATA1', 'LINKDATA2', 'LINKDATA3')
# G1T format code -> (the port's format family = DXGI code, bytes per element, pixels per element side)
FORMATS = {0x0a: (28, 4, 1), 0x60: (71, 8, 4), 0x62: (77, 16, 4)}
FONT_KEY = '66e0518b135d5ea9'
LEVELS = {'ui': 1, 'vector': 1, 'banner': 2, 'font': 3}
_M = (1 << 64) - 1


def _hasher():
    try:
        import xxhash
        return xxhash.xxh3_64_intdigest
    except ImportError:
        import dw8_game_textures
        return dw8_game_textures.xxh3_64


def stored_size(code, width, height):
    """Bytes of a texture's first level as the PS4 stores it: whole 8x8 tiles of elements."""
    _, element, side = FORMATS[code]
    columns, rows = max(width // side, 8), max(height // side, 8)
    return columns * rows * element


def _g1t(blob, where, wanted, hash64, out):
    try:
        table, count = struct.unpack_from('<II', blob, 12)
        offsets = struct.unpack_from(f'<{count}I', blob, table)
    except struct.error:
        return
    for index in range(count):
        pos = table + offsets[index]
        head = blob[pos:pos + 8]
        if len(head) < 8:
            return
        code = head[1]
        width, height = 1 << (head[2] & 15), 1 << (head[2] >> 4)
        pos += 8
        if head[7] >= 0x10:
            pos += struct.unpack_from('<I', blob, pos)[0]
        if code not in FORMATS:
            continue
        size = stored_size(code, width, height)
        data = blob[pos:pos + size]
        if len(data) != size or size <= 240:
            continue
        shape = (width << 32 | height << 8 | FORMATS[code][0]) * 0x9E3779B97F4A7C15
        key = f'{(hash64(data) ^ shape) & _M:016x}'
        if key in wanted:
            out.append((key, where[0], where[1], list(where[2:]), index, width, height, code))


def _walk(blob, where, wanted, hash64, out, depth=0):
    if len(blob) < 16 or depth > 4:
        return
    if blob[:4] == b'\x00\x00\x08\x00':                 # a part compressed once more
        try:
            blob = linkdata_mod.unz(blob)
        except (struct.error, IndexError):
            return
    if blob[:4] == b'GT1G':
        _g1t(blob, where, wanted, hash64, out)
        return
    count = struct.unpack_from('<I', blob, 0)[0]         # a container: count, offset/size pairs
    if not 0 < count < 20000 or 4 + 8 * count > len(blob):
        return
    pairs = struct.unpack_from(f'<{2 * count}I', blob, 4)
    if any(pairs[2 * k] + pairs[2 * k + 1] > len(blob) or (pairs[2 * k + 1] and pairs[2 * k] < 4 + 8 * count)
           for k in range(count)):
        return
    for k in range(count):
        offset, size = pairs[2 * k], pairs[2 * k + 1]
        if size:
            _walk(blob[offset:offset + size], where + (k,), wanted, hash64, out, depth + 1)


def _scan(job):
    game, archive, wanted = job
    hash64 = _hasher()
    out = []
    index = open(os.path.join(game, archive + '.IDX'), 'rb').read()
    for entry in range(len(index) // 32):
        if not struct.unpack_from('<Q', index, entry * 32 + 16)[0]:
            continue
        try:
            blob = linkdata_mod.entry(game, archive, entry)
        except (struct.error, IndexError, OSError):
            continue
        _walk(blob, (archive, entry), wanted, hash64, out)
    return out


def read_set(folder):
    """{key: (kind, scale, the game's width, height)} of a textures/hd folder."""
    textures = {}
    for name in sorted(os.listdir(folder)):
        parts = name[:-4].split('_')
        if not name.endswith('.dds') or len(parts) < 3 or len(parts[0]) != 16:
            continue
        key = parts[0].lower()
        width, height = map(int, parts[1].split('x'))
        head = open(os.path.join(folder, name), 'rb').read(148)
        hd_height, hd_width = struct.unpack_from('<II', head, 12)
        dxgi = struct.unpack_from('<I', head, 128)[0]
        scale = hd_width // width
        if hd_width != width * scale or hd_height != height * scale or not 2 <= scale <= 8:
            print(f'{name}: not a whole 2..8x of {width}x{height}, left out')
            continue
        kind = ('vector' if parts[2] == 'vector' else 'font' if key == FONT_KEY
                else 'ui' if dxgi in (28, 29, 87, 91) else 'banner')
        textures[key] = (kind, scale, width, height)
    return textures


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    game, folder = sys.argv[1], sys.argv[2]
    out_path = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                 'dw8_hd_recipe.json')
    wanted = read_set(folder)
    with Pool(len(ARCHIVES)) as pool:
        found = [row for rows in pool.map(_scan, [(game, a, set(wanted)) for a in ARCHIVES]) for row in rows]
    place = {}
    for row in sorted(found, key=lambda r: (ARCHIVES.index(r[1]), r[2], r[3], r[4])):
        place.setdefault(row[0], row)                    # the first place of a texture stored several times
    rows, missing = [], []
    for key, (kind, scale, width, height) in sorted(wanted.items()):
        if key not in place:
            missing.append(f'{key} {width}x{height} {kind}')
            continue
        _, archive, entry, parts, index, w, h, code = place[key]
        if (w, h) != (width, height):
            missing.append(f'{key} {width}x{height} {kind}: the game has {w}x{h}')
            continue
        rows.append([key, LEVELS[kind], kind, scale, archive, entry, parts, index, width, height, code])
    rows.sort(key=lambda r: (r[1], r[0]))
    recipe = {
        'version': 1,
        'game': 'CUSA00365 01.00',
        'levels': {'1': 'Menus and HUD', '2': 'Banners and titles', '3': 'Text'},
        'columns': ['key', 'level', 'kind', 'scale', 'archive', 'entry', 'parts', 'texture', 'width', 'height',
                    'g1t format'],
        'textures': rows,
    }
    with open(out_path, 'w', newline='\n') as f:
        f.write('{\n')
        for name in ('version', 'game', 'levels', 'columns'):
            f.write(f' {json.dumps(name)}: {json.dumps(recipe[name])},\n')
        f.write(' "textures": [\n')
        f.write(',\n'.join('  ' + json.dumps(row, separators=(',', ':')) for row in rows))
        f.write('\n ]\n}\n')
    counts = {}
    for row in rows:
        counts[row[2]] = counts.get(row[2], 0) + 1
    print(f'{len(rows)} of {len(wanted)} textures of the set are in the game files: {counts} -> {out_path}')
    print(f'{len(missing)} not in the game files (made while the game runs):')
    for line in missing:
        print('  ' + line)


if __name__ == '__main__':
    main()
