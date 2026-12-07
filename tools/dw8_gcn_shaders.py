"""The game's GPU shaders (GCN code) from the player's own game files, for the shader prebuild.

The port can ship a shader recipe (the shaders and pipelines met in long play sessions, without game
code) and translate it for the player's GPU at the first start (PrebuildFromRecipe in
gpu/shadps4/video_core/renderer_vulkan/vk_pipeline_serialization.cpp). The code itself comes from
here: every PS4 shader carries its binary info ("OrbShdr", with the hash the port knows it by, and its
type: a geometry shader and its copy shader, type 6, share a hash). Dynasty Warriors 8 keeps 40 in
eboot.bin and the rest in LINKDATA entries (some zlib-compressed, some inside nested containers).

    python tools/dw8_gcn_shaders.py <game folder (CUSA00365)> <out folder>

writes <out>/gcn_shaders.bin, again only when the game files change:
    "BBGCN002", u32 count, u32 0, count x {u64 hash, u32 offset, u32 bytes, u32 type, u32 0},
    then the code.
<out>/gcn_shaders.json remembers the files' sizes and times and which LINKDATA entries hold shaders,
so later runs (and a rebuild after an update) read only those entries.
"""
import json
import os
import struct
import sys
import zlib
from pathlib import Path

FORMAT = 1
SIG = b'OrbShdr'
TOKEN = 0xBEEB03FF  # s_mov_b32 vcc_hi, imm: the first instruction; the info is (imm + 1) * 8 bytes on
ENDPGM = struct.pack('<I', 0xBF810000)
ARCHIVES = ['LINKDATA', 'LINKDATA1', 'LINKDATA2', 'LINKDATA3']


def unz(h):
    """A compressed LINKDATA entry: u32 chunk size, u32 chunks, u32 total, chunk sizes, then the
    chunks (u32 length, zlib data; 0x80 aligned). A chunk that is not zlib is stored."""
    _, n, _ = struct.unpack_from('<III', h, 0)
    sizes = struct.unpack_from('<%dI' % n, h, 12)
    p = (12 + 4 * n + 0x7f) & ~0x7f
    out = bytearray()
    for sz in sizes:
        ln = struct.unpack_from('<I', h, p)[0]
        try:
            out += zlib.decompress(h[p + 4:p + 4 + ln])
        except zlib.error:
            out += h[p:p + sz]
        p = (p + sz + 0x7f) & ~0x7f
    return bytes(out)


def is_compressed(b):
    if len(b) < 0x84:
        return False
    csz, n, tot = struct.unpack_from('<III', b, 0)
    if not (0 < n < 4096 and csz in (0x4000, 0x8000, 0x10000, 0x20000) and tot > 0):
        return False
    p = (12 + 4 * n + 0x7f) & ~0x7f
    return p + 5 <= len(b) and b[p + 4] == 0x78


def nested(d, depth=0):
    """Blobs of a container (u32 count, count x {u32 offset, u32 size}), decompressed, two levels."""
    if len(d) < 8:
        return
    n = struct.unpack_from('<I', d, 0)[0]
    if not (0 < n < 5000) or 4 + 8 * n > len(d):
        return
    ents = struct.unpack_from('<%dI' % (2 * n), d, 4)
    for k in range(n):
        o, s = ents[2 * k], ents[2 * k + 1]
        if s == 0 or o + s > len(d) or o < 4 + 8 * n - 8:
            continue
        b = d[o:o + s]
        if is_compressed(b):
            try:
                b = unz(b)
            except (zlib.error, struct.error):
                continue
        yield b
        if depth < 2 and b[:4] != b'GT1G':
            yield from nested(b, depth + 1)


def shaders_in(data, found):
    """Adds {(hash, type): code} of the shaders in `data`. The code is the binary info's length in
    bytes up to its last s_endpgm; when the code starts with the vcc_hi token, that start must
    agree."""
    added = 0
    at = data.find(SIG)
    while at >= 0:
        bits, = struct.unpack_from('<I', data, at + 8)
        length = bits >> 8
        shader_hash, = struct.unpack_from('<Q', data, at + 16)
        shader_type = (bits >> 2) & 0xf
        end = data.rfind(ENDPGM, max(0, at - length - 0x100), at)
        start = end + 4 - length if end >= 0 else -1
        token_start = -1
        for back in range(8, min(at, 0x400) + 1, 4):
            s = at - back
            w0, w1 = struct.unpack_from('<II', data, s)
            if w0 == TOKEN and s + (w1 + 1) * 8 == at:
                token_start = s
                break
        if token_start >= 0 and start != token_start:
            start = -1
        if start >= 0 and length % 4 == 0 and length and (shader_hash, shader_type) not in found:
            found[(shader_hash, shader_type)] = data[start:start + length]
            added += 1
        at = data.find(SIG, at + 1)
    return added


class Archive:
    def __init__(self, game, name):
        self.idx = (game / (name + '.IDX')).read_bytes()
        self.n = len(self.idx) // 32
        self.f = open(game / (name + '.BIN'), 'rb')

    def get(self, i):
        off, size, cs, flag = struct.unpack_from('<QQQQ', self.idx, i * 32)
        if size == 0 or size > 256 << 20:
            return None
        self.f.seek(off)
        h = self.f.read(cs)
        return unz(h) if flag else h


def scan_entry(archive, i, found):
    try:
        d = archive.get(i)
    except (zlib.error, struct.error, OSError):
        return 0
    if d is None:
        return 0
    added = shaders_in(d, found)
    if SIG not in d:
        for b in nested(d):
            added += shaders_in(b, found)
    return added


def stamp(game):
    files = ['eboot.bin'] + [a + ext for a in ARCHIVES for ext in ('.BIN', '.IDX')]
    return [[f, (game / f).stat().st_size, (game / f).stat().st_mtime_ns] for f in files
            if (game / f).is_file()]


def build(game, out):
    game, out = Path(game), Path(out)
    target = out / 'gcn_shaders.bin'
    stamp_file = out / 'gcn_shaders.json'
    current = stamp(game)
    try:
        old = json.loads(stamp_file.read_text())
    except (OSError, ValueError):
        old = {}
    if target.is_file() and old.get('format') == FORMAT and old.get('files') == current:
        return 0

    found = {}
    shaders_in((game / 'eboot.bin').read_bytes(), found)
    # Entries known to hold shaders first: when they still give every shader of the last scan,
    # the full scan (minutes: every entry decompressed) is not needed.
    hints = old.get('entries', {}) if old.get('format') == FORMAT else {}
    entries = {}
    for name, indices in hints.items():
        if not (game / (name + '.BIN')).is_file():
            continue
        archive = Archive(game, name)
        for i in indices:
            if i < archive.n and scan_entry(archive, i, found):
                entries.setdefault(name, []).append(i)
    if not hints or len(found) < old.get('count', 0):
        found = {}
        entries = {}
        shaders_in((game / 'eboot.bin').read_bytes(), found)
        for name in ARCHIVES:
            if not (game / (name + '.BIN')).is_file():
                continue
            archive = Archive(game, name)
            print(f'Game shaders: reading {name} ({archive.n} entries)...', flush=True)
            for i in range(archive.n):
                if scan_entry(archive, i, found):
                    entries.setdefault(name, []).append(i)

    out.mkdir(parents=True, exist_ok=True)
    items = sorted(found.items())
    header = bytearray(b'BBGCN002' + struct.pack('<II', len(items), 0))
    offset = len(header) + 24 * len(items)
    table = bytearray()
    blob = bytearray()
    for (shader_hash, shader_type), code in items:
        table += struct.pack('<QIIII', shader_hash, offset + len(blob), len(code), shader_type, 0)
        blob += code
    temp = target.with_suffix('.tmp')
    temp.write_bytes(bytes(header + table + blob))
    temp.replace(target)
    stamp_file.write_text(json.dumps({'format': FORMAT, 'files': current, 'count': len(items),
                                      'entries': entries}))
    print(f'Game shaders: {len(items)} shaders ({len(blob) // 1024} KB) -> {target}')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(build(sys.argv[1], sys.argv[2]))
