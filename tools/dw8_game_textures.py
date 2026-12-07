#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The game's own menu textures, read from the player's game files (for tools/graphics_tab.py).

The port names a replacement texture by a key of the texture as the game stores it
(gpu/shadps4/video_core/texture_cache/tex_replace.cpp, TexReplace::Key):

    XXH3_64(first level, as stored) ^ ((width << 32 | height << 8 | format family) * 0x9E3779B97F4A7C15)

The menu textures are in G1T files inside LINKDATA entries whose parts are compressed once more
(the archive's zlib chunk format again), stored PS4-tiled: 8x8 tiles of elements (4x4 blocks for
BC1/BC3, pixels for RGBA8) in row order, the 64 elements of a tile in Morton order. With the
place of a texture known, its key is checked here before it is used, so another version of the
game leaves the port's replacement out instead of drawing a wrong one.

  python tools/dw8_game_textures.py <game dir> [out dir]     checks the known textures; with an
                                                           out dir also writes them as .dds

numpy and Pillow are needed (the release has them in pylibs/).
"""
import io
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import linkdata_mod  # noqa: E402

# G1T format codes of the PS4 version -> (DXGI format, the port's format family, bytes per
# element, pixels per element side, the format's name in a dump's file name).
FORMATS = {0x0a: (28, 28, 4, 1, 'R8G8B8A8Unorm'),
           0x60: (71, 71, 8, 4, 'Bc1RgbaUnormBlock'),
           0x62: (77, 77, 16, 4, 'Bc3UnormBlock')}
BY_DXGI = {dxgi: v for v in FORMATS.values() for dxgi in (v[0],)}

# key: (archive, entry, part of the entry, texture number in the part's G1T, width, height).
# Found by hashing every texture of the archives (European CUSA00365 01.00).
SOURCES = {
    '399800c9f80b59ef': ('LINKDATA', 7, 0, 229, 4096, 2048),      # the menus' list labels (English)
    'd9c0be36b17d8f33': ('LINKDATA', 11020, 0, 9, 2048, 512),     # main menu: IMPORT, highlighted
    '9932d94b4940e717': ('LINKDATA', 11020, 0, 59, 1024, 512),    # main menu: IMPORT, plain
}

# ---- XXH3 (64 bits, seed 0, the default secret; inputs over 240 bytes) -------------------------
_SECRET = bytes.fromhex(
    'b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671f'
    'cb79e64eccc0e578825ad07dccff7221b8084674f743248ee03590e6813a264c'
    '3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8'
    'a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364'
    'eac5ac8334d3ebc3c581a0fffa1363eb170ddd51b7f0da49d316552629d4689e'
    '2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e')
_P32_1, _P32_2, _P32_3 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D
_P64_1, _P64_2, _P64_3, _P64_4, _P64_5 = (0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9,
                                          0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5)
_M = (1 << 64) - 1
_STRIPE_KEYS = [struct.unpack_from('<8Q', _SECRET, 8 * n) for n in range(16)]
_SCRAMBLE = struct.unpack_from('<8Q', _SECRET, 128)
_LAST = struct.unpack_from('<8Q', _SECRET, 121)
_MERGE = struct.unpack_from('<8Q', _SECRET, 11)


def xxh3_64(data):
    """XXH3_64bits(data). Within a 1024-byte block the eight accumulators only take sums, so numpy
    adds up whole blocks at once and Python does the scramble between them."""
    import numpy as np
    n = len(data)
    if n <= 240:
        raise ValueError('xxh3_64: inputs over 240 bytes only')
    acc = [_P32_3, _P64_1, _P64_2, _P64_3, _P64_4, _P32_2, _P64_5, _P32_1]
    blocks = (n - 1) // 1024
    tail = ((n - 1) - 1024 * blocks) // 64
    keys = np.array(_STRIPE_KEYS, np.uint64)
    swap = [1, 0, 3, 2, 5, 4, 7, 6]

    def sums(words, k):
        mixed = words ^ k
        return ((mixed & np.uint64(0xFFFFFFFF)) * (mixed >> np.uint64(32)) + words[..., swap]).sum(-2, dtype=np.uint64)

    with np.errstate(over='ignore'):
        if blocks:
            for add in sums(np.frombuffer(data, '<u8', blocks * 128).reshape(blocks, 16, 8), keys).tolist():
                for i in range(8):
                    a = (acc[i] + add[i]) & _M
                    acc[i] = ((a ^ (a >> 47) ^ _SCRAMBLE[i]) * _P32_1) & _M
        if tail:
            add = sums(np.frombuffer(data, '<u8', tail * 8, blocks * 1024).reshape(tail, 8), keys[:tail]).tolist()
            acc = [(a + b) & _M for a, b in zip(acc, add)]
    last = struct.unpack_from('<8Q', data, n - 64)
    for i in range(8):
        mixed = last[i] ^ _LAST[i]
        acc[i ^ 1] = (acc[i ^ 1] + last[i]) & _M
        acc[i] = (acc[i] + (mixed & 0xFFFFFFFF) * (mixed >> 32)) & _M
    h = (n * _P64_1) & _M
    for i in range(4):
        p = (acc[2 * i] ^ _MERGE[2 * i]) * (acc[2 * i + 1] ^ _MERGE[2 * i + 1])
        h = (h + ((p & _M) ^ (p >> 64))) & _M
    h ^= h >> 37
    h = (h * 0x165667919E3779F9) & _M
    return h ^ (h >> 32)


def texture_key(stored, width, height, family):
    """The port's replacement key (TexReplace::Key) of a texture's first level as stored."""
    shape = (width << 32 | height << 8 | family) * 0x9E3779B97F4A7C15
    return (xxh3_64(stored) ^ shape) & _M


# ---- The game files ---------------------------------------------------------------------------
def entry_part(game, archive, entry, part):
    """Part `part` of an archive entry that is a container (u32 count, then offset/size pairs),
    decompressed when it is a compressed blob of its own."""
    data = linkdata_mod.entry(game, archive, entry)
    count = struct.unpack_from('<I', data, 0)[0]
    if part >= count or 4 + 8 * count > len(data):
        raise ValueError(f'{archive}:{entry}: no part {part}')
    offset, size = struct.unpack_from('<II', data, 4 + 8 * part)
    blob = data[offset:offset + size]
    if blob[:4] == b'\x00\x00\x08\x00':        # 0x80000-byte zlib chunks, as the archive's own
        blob = linkdata_mod.unz(blob)
    return blob


def g1t_texture(g1t, index):
    """(format code, width, height, levels, the first level's stored bytes) of a G1T's texture."""
    if g1t[:4] != b'GT1G':
        raise ValueError('not a G1T')
    table, count = struct.unpack_from('<II', g1t, 12)
    if index >= count:
        raise ValueError(f'G1T: no texture {index}')
    pos = table + struct.unpack_from('<I', g1t, table + 4 * index)[0]
    head = g1t[pos:pos + 8]
    levels, code = head[0] >> 4, head[1]
    width, height = 1 << (head[2] & 15), 1 << (head[2] >> 4)
    pos += 8
    if head[7] >= 0x10:                          # an extended header, its size first
        pos += struct.unpack_from('<I', g1t, pos)[0]
    if code not in FORMATS:
        raise ValueError(f'G1T texture {index}: format {code:#x} not handled')
    _, _, element, side, _ = FORMATS[code]
    size = (width // side) * (height // side) * element
    if pos + size > len(g1t):
        raise ValueError(f'G1T texture {index}: data past the end')
    return code, width, height, levels, g1t[pos:pos + size]


_MORTON = [sum((((x >> b) & 1) << (2 * b)) | (((y >> b) & 1) << (2 * b + 1)) for b in range(3))
           for y in range(8) for x in range(8)]


def untile(stored, columns, rows, element):
    """PS4-tiled elements (columns x rows of `element` bytes, both multiples of 8) in row order."""
    import numpy as np
    if columns % 8 or rows % 8:
        raise ValueError('untile: sizes in whole tiles only')
    tiles = np.frombuffer(stored, np.uint8).reshape(rows // 8, columns // 8, 64, element)
    tiles = tiles[:, :, _MORTON, :].reshape(rows // 8, columns // 8, 8, 8, element)
    return np.ascontiguousarray(tiles.transpose(0, 2, 1, 3, 4)).reshape(rows, columns, element)


class Texture:
    """A texture of the game: `linear` holds its first level in row order (BC blocks or RGBA
    pixels, numpy rows x columns x element bytes), as a dump or a replacement file holds it."""

    def __init__(self, key, width, height, dxgi, linear):
        self.key, self.width, self.height, self.dxgi, self.linear = key, width, height, dxgi, linear
        self.format_name = BY_DXGI[dxgi][4]

    @property
    def file_name(self):
        return f'{self.key}_{self.width}x{self.height}_{self.format_name}.dds'

    def image(self):
        """The pixels as a Pillow RGBA image, in the stored channel order."""
        from PIL import Image
        if self.dxgi == 28:
            return Image.frombuffer('RGBA', (self.width, self.height), self.linear.tobytes(), 'raw', 'RGBA', 0, 1)
        return decode_bc(self.linear.tobytes(), self.width, self.height, self.dxgi)


def load(game, key):
    """The texture with the port's key `key` (16 hex digits) from the game files; ValueError when
    it is not at its known place (another version of the game) or the key is not known."""
    if key not in SOURCES:
        raise ValueError(f'{key}: not a known texture')
    archive, entry, part, index, width, height = SOURCES[key]
    code, w, h, _, stored = g1t_texture(entry_part(game, archive, entry, part), index)
    dxgi, family, element, side, _ = FORMATS[code]
    if (w, h) != (width, height):
        raise ValueError(f'{key}: {archive}:{entry} texture {index} is {w}x{h}, not {width}x{height}')
    found = f'{texture_key(stored, w, h, family):016x}'
    if found != key:
        raise ValueError(f'{key}: {archive}:{entry} texture {index} has key {found} (another version of the game?)')
    return Texture(key, w, h, dxgi, untile(stored, w // side, h // side, element))


def load_dump(path):
    """A texture from one of the port's own dump files (UC_TEX_DUMP=1; DX10 header, one level)."""
    import numpy as np
    data = open(path, 'rb').read()
    if data[:4] != b'DDS ' or data[84:88] != b'DX10':
        raise ValueError(f'{path}: not a dump of the port')
    height, width = struct.unpack_from('<II', data, 12)
    dxgi = struct.unpack_from('<I', data, 128)[0]
    if dxgi not in BY_DXGI:
        raise ValueError(f'{path}: DXGI format {dxgi} not handled')
    _, _, element, side, _ = BY_DXGI[dxgi]
    rows, columns = height // side, width // side
    linear = np.frombuffer(data, np.uint8, rows * columns * element, 148).reshape(rows, columns, element)
    return Texture(os.path.basename(path)[:16].lower(), width, height, dxgi, linear)


# ---- DDS --------------------------------------------------------------------------------------
_FOURCC = {71: b'DXT1', 77: b'DXT5'}


def _legacy_header(width, height, dxgi):
    head = bytearray(128)
    blocks = ((width + 3) // 4) * ((height + 3) // 4) * BY_DXGI[dxgi][2]
    struct.pack_into('<4s7I', head, 0, b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000, height, width, blocks, 0, 1)
    struct.pack_into('<II4s', head, 76, 32, 0x4, _FOURCC[dxgi])
    struct.pack_into('<I', head, 108, 0x1000)
    return bytes(head)


def decode_bc(blocks, width, height, dxgi):
    """BC1/BC3 blocks (row order) -> a Pillow RGBA image."""
    from PIL import Image
    image = Image.open(io.BytesIO(_legacy_header(width, height, dxgi) + blocks))
    image.load()
    return image.convert('RGBA')


def _alpha_block(values):
    """BC3 alpha of n blocks (n x 16 values 0..255): (endpoint 0, endpoint 1, n x 16 indices).
    Both layouts are tried per block (eight steps; six steps plus exact 0 and 255), each refined by
    a least-squares fit of the end points to its indices, and the closer one is kept."""
    import numpy as np
    v = values.astype(np.float32)
    n = len(v)

    def palette(a0, a1, eight):
        a0, a1 = a0.astype(np.float32)[:, None], a1.astype(np.float32)[:, None]
        if eight:
            w = np.array([7, 0, 6, 5, 4, 3, 2, 1], np.float32) / 7
            return a0 * w + a1 * (1 - w)
        w = np.array([5, 0, 4, 3, 2, 1], np.float32) / 5
        pal = a0 * w + a1 * (1 - w)
        return np.concatenate([pal, np.zeros((n, 1), np.float32), np.full((n, 1), 255, np.float32)], 1)

    def fit(a0, a1, eight):
        best = None
        for _ in range(3):
            pal = np.floor(palette(a0, a1, eight) + 0.5)
            dist = np.abs(v[:, :, None] - pal[:, None, :])
            index = dist.argmin(2)
            error = (np.take_along_axis(dist, index[:, :, None], 2)[..., 0] ** 2).sum(1)
            if best is None:
                best = [a0.copy(), a1.copy(), index, error]
            else:
                better = error < best[3]
                for slot, value in enumerate((a0, a1, index, error)):
                    best[slot][better] = value[better]
            # Least squares: value ~ w * a0 + (1 - w) * a1 over the pixels on the ramp.
            steps = 7 if eight else 5
            w = np.where(index == 0, 1.0, np.where(index == 1, 0.0, (steps + 1 - index) / steps)).astype(np.float32)
            used = (index < steps + 1).astype(np.float32)
            sww, sw, s1 = (w * w * used).sum(1), (w * used).sum(1), used.sum(1)
            swv, sv = (w * v * used).sum(1), (v * used).sum(1)
            # Normal equations in (a0 - a1, a1).
            det = sww * s1 - sw * sw
            ok = det > 1e-3
            d = np.where(ok, (swv * s1 - sw * sv) / np.where(ok, det, 1), 0)
            base = np.where(ok, (sww * sv - sw * swv) / np.where(ok, det, 1), 0)
            n0 = np.clip(np.floor(base + d + 0.5), 0, 255)
            n1 = np.clip(np.floor(base + 0.5), 0, 255)
            good = ok & ((n0 > n1) if eight else (n0 < n1))
            a0, a1 = np.where(good, n0, a0), np.where(good, n1, a1)
        return best

    hi, lo = v.max(1), v.min(1)
    eight = fit(np.where(hi > lo, hi, np.minimum(lo + 1, 255)), np.where(hi > lo, lo, np.maximum(np.minimum(lo + 1, 255) - 1, 0)), True)
    flat = eight[0] <= eight[1]                       # 255 everywhere: 255/255 reads as the six-step layout
    inner = np.where((v > 0) & (v < 255), v, np.nan)
    with np.errstate(all='ignore'):
        import warnings
        with warnings.catch_warnings():
            warnings.simplefilter('ignore')
            ilo, ihi = np.nanmin(inner, 1), np.nanmax(inner, 1)
    none = np.isnan(ilo)
    ilo, ihi = np.where(none, 0, ilo), np.where(none, 255, ihi)
    same = ilo >= ihi
    ilo, ihi = np.where(same, np.maximum(ilo - 1, 0), ilo), np.where(same, np.minimum(np.maximum(ilo - 1, 0) + 1, 255), ihi)
    six = fit(ilo, ihi, False)
    use_six = (six[3] < eight[3]) | flat
    return (np.where(use_six, six[0], eight[0]).astype(np.uint8), np.where(use_six, six[1], eight[1]).astype(np.uint8),
            np.where(use_six[:, None], six[2], eight[2]).astype(np.uint64))


def _colour_block(rgb, weight):
    """BC1 four-colour blocks of n blocks (n x 16 x 3 colours, n x 16 weights): (c0, c1 as 565
    words, n x 16 indices). End points along the weighted principal axis, then refined by
    least squares on the chosen indices."""
    import numpy as np
    c = rgb.astype(np.float32)
    w = weight.astype(np.float32)[..., None]
    total = w.sum(1)
    mean = (c * w).sum(1) / total
    d = c - mean[:, None, :]
    cov = np.einsum('nki,nkj->nij', d * w, d)
    axis = np.ones((len(c), 3), np.float32)
    for _ in range(8):
        axis = np.einsum('nij,nj->ni', cov, axis)
        axis /= np.maximum(np.linalg.norm(axis, axis=1, keepdims=True), 1e-6)
    proj = (d * axis[:, None, :]).sum(2)
    e0 = mean + axis * proj.max(1, keepdims=True)
    e1 = mean + axis * proj.min(1, keepdims=True)

    def quantise(e):
        e = np.clip(e, 0, 255)
        r = np.floor(e[:, 0] * 31 / 255 + 0.5).astype(np.int64)
        g = np.floor(e[:, 1] * 63 / 255 + 0.5).astype(np.int64)
        b = np.floor(e[:, 2] * 31 / 255 + 0.5).astype(np.int64)
        return r << 11 | g << 5 | b

    def expand(q):
        r, g, b = q >> 11, (q >> 5) & 63, q & 31
        return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], 1).astype(np.float32)

    ramp = np.array([1, 0, 2 / 3, 1 / 3], np.float32)       # index -> share of c0
    best = None
    for _ in range(4):
        q0, q1 = quantise(e0), quantise(e1)
        p0, p1 = expand(q0), expand(q1)
        pal = p0[:, None, :] * ramp[None, :, None] + p1[:, None, :] * (1 - ramp)[None, :, None]
        dist = ((c[:, :, None, :] - pal[:, None, :, :]) ** 2).sum(3)
        index = dist.argmin(2)
        error = (np.take_along_axis(dist, index[:, :, None], 2)[..., 0] * w[..., 0]).sum(1)
        if best is None:
            best = [q0, q1, index, error]
        else:
            better = error < best[3]
            for slot, value in enumerate((q0, q1, index, error)):
                best[slot][better] = value[better]
        s = ramp[index][..., None]
        saa, sab, sbb = (w * s * s).sum(1), (w * s * (1 - s)).sum(1), (w * (1 - s) * (1 - s)).sum(1)
        ra, rb = (w * s * c).sum(1), (w * (1 - s) * c).sum(1)
        det = saa * sbb - sab * sab
        ok = (det > 1e-4)
        det = np.where(ok, det, 1)
        e0 = np.where(ok, (ra * sbb - rb * sab) / det, p0)
        e1 = np.where(ok, (rb * saa - ra * sab) / det, p1)
    q0, q1, index, _ = best
    swap = q0 < q1                                     # c0 > c1 as words: the four-colour layout everywhere
    q0, q1 = np.where(swap, q1, q0), np.where(swap, q0, q1)
    index = np.where(swap[:, None], np.array([1, 0, 3, 2])[index], index)
    index = np.where((q0 == q1)[:, None], 0, index)
    return q0.astype(np.uint64), q1.astype(np.uint64), index.astype(np.uint64)


def encode_bc(image, dxgi):
    """A Pillow RGBA image or an RGBA array (sizes multiples of 4) -> BC3 blocks in row order.
    The colours of see-through pixels count for little, visible ones in full."""
    import numpy as np
    if dxgi != 77:
        raise ValueError('encode_bc: BC3 only')
    a = np.asarray(image.convert('RGBA') if hasattr(image, 'convert') else image, np.uint8)
    h, w = a.shape[:2]
    if w % 4 or h % 4 or a.shape[2] != 4:
        raise ValueError('encode_bc: RGBA in whole blocks only')
    px = a.reshape(h // 4, 4, w // 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(-1, 16, 4)
    a0, a1, ai = _alpha_block(px[..., 3])
    c0, c1, ci = _colour_block(px[..., :3], np.maximum(px[..., 3].astype(np.float32), 12.0))
    out = np.zeros((len(px), 16), np.uint8)
    out[:, 0], out[:, 1] = a0, a1
    bits = (ai << (3 * np.arange(16, dtype=np.uint64))).sum(1, dtype=np.uint64)
    for k in range(6):
        out[:, 2 + k] = (bits >> np.uint64(8 * k)) & np.uint64(255)
    out[:, 8], out[:, 9] = c0 & np.uint64(255), c0 >> np.uint64(8)
    out[:, 10], out[:, 11] = c1 & np.uint64(255), c1 >> np.uint64(8)
    bits = (ci << (2 * np.arange(16, dtype=np.uint64))).sum(1, dtype=np.uint64)
    for k in range(4):
        out[:, 12 + k] = (bits >> np.uint64(8 * k)) & np.uint64(255)
    return out.tobytes()


def write_dds(path, width, height, dxgi, payload):
    """One level with a DX10 header, exactly as the port writes its dumps (WriteDds) and reads
    replacements (ParseDds): the DXGI format names the stored bytes, no channel masks involved."""
    _, _, element, side, _ = BY_DXGI[dxgi]
    block = side > 1
    size = (width // side) * (height // side) * element
    if len(payload) != size:
        raise ValueError(f'{path}: {len(payload)} bytes, {size} expected')
    head = [0] * 37
    head[0] = 0x20534444                       # 'DDS '
    head[1] = 124
    head[2] = 0x1 | 0x2 | 0x4 | 0x1000 | (0x80000 if block else 0x8)
    head[3], head[4] = height, width
    head[5] = size if block else width * element
    head[7] = 1
    head[19], head[20], head[21] = 32, 0x4, 0x30315844   # pixel format: FOURCC 'DX10'
    head[27] = 0x1000
    head[32], head[33], head[35] = dxgi, 3, 1            # DX10: format, TEXTURE2D, one image
    tmp = path + '.part'
    with open(tmp, 'wb') as f:
        f.write(struct.pack('<37I', *head))
        f.write(payload)
    os.replace(tmp, path)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    game = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else None
    bad = 0
    for key in SOURCES:
        try:
            t = load(game, key)
        except (ValueError, OSError, struct.error) as error:
            print(f'{key}: {error}')
            bad += 1
            continue
        print(f'{key}: {t.width}x{t.height} {t.format_name} found')
        if out:
            os.makedirs(out, exist_ok=True)
            write_dds(os.path.join(out, t.file_name), t.width, t.height, t.dxgi, t.linear.tobytes())
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
