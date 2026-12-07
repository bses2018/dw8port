"""Red Hare swap, part 3: DW3R's textures into the DW8 package's G1T (PS4 tiling), and the
package rebuilt with the swapped model.

  python tools/redhare_textures.py <entry.bin (original)> <swap.g1m> <dw3r texture dir> <out entry.bin>

DW8's Red Hare G1T (4 x 2048, 10 mips): 0 colour + cutout alpha (BC3), 1 normal, 2 occlusion,
3 specular/metal colour (BC1; metal armour blue-purple, coat dark red). Built from DW3R's
H0059_HORSE2 alb (RGBA), nml, orm (R occlusion, G roughness, B metal). BCn via DirectXTex
texconv, then each mip tiled as on PS4 (8x8-block tiles, Morton order inside, tiles row-major,
small mips padded to one tile: agents/retile_test.py, byte-exact against the game's data).
"""
import os
import struct
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

TEXCONV = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'work', 'hdtools', 'texconv.exe')
MORT = np.zeros(64, np.int64)
for x in range(8):
    for y in range(8):
        MORT[y * 8 + x] = sum((((x >> b) & 1) << (2 * b)) | (((y >> b) & 1) << (2 * b + 1)) for b in range(3))


def retile(lin, wb, hb, bs):
    tw, th = (wb + 7) // 8, (hb + 7) // 8
    src = np.frombuffer(lin, np.uint8).reshape(hb, wb, bs)
    out = np.zeros((th * tw * 64, bs), np.uint8)
    ys, xs = np.mgrid[0:hb, 0:wb]
    dst = ((ys // 8) * tw + (xs // 8)) * 64 + MORT[(ys % 8) * 8 + (xs % 8)]
    out[dst.ravel()] = src.reshape(-1, bs)
    return out.tobytes()


def encode(rgba, fmt, mips):
    """BC1/BC3 mip chain (linear block data per level) through texconv."""
    tmp = tempfile.mkdtemp()
    src = os.path.join(tmp, 'in.png')
    Image.fromarray(rgba, 'RGBA').save(src)
    subprocess.run([TEXCONV, '-nologo', '-y', '-f', fmt, '-m', str(mips), '-bc', 'x', '-o', tmp, src],
                   check=True, stdout=subprocess.DEVNULL)
    b = open(os.path.join(tmp, 'in.dds'), 'rb').read()
    off = 148 if b[84:88] == b'DX10' else 128
    h, w = struct.unpack_from('<II', b, 12)
    bs = 16 if fmt.startswith('BC3') else 8
    levels = []
    for m in range(mips):
        wb, hb = max(1, (w >> m) // 4), max(1, (h >> m) // 4)
        n = wb * hb * bs
        levels.append((b[off:off + n], wb, hb, bs))
        off += n
    return levels


# DW3R's material (H0059_HORSE2_body): detail normal maps tiled over masked regions, detail colour
# = white placeholders (relief only). (mask texture, detail normal, tiling).
DETAILS = [('dt_iron00', '00_iron/DetailMap_ironv_iron17_v6', 30),
           ('dt_leather00', '01_leather/DetailMap_leather_02', 30),
           ('dt_clothdirt', '02_cloth/DetailMap_linen_05_02', 40),
           ('dt_leather01', '06_fur/DetailMap_Fur01_nml', 20),
           ('dt_leather02', '06_fur/DetailMap_Fur01_nml', 20)]


def bake_detail_normals(nml, tex_dir):
    """The detail normals blended into the base normal map (UDN: xy added, z kept), as DW8 has one
    normal map. At 2048 the 20-40x tiling leaves 50-100 px per detail tile."""
    common = os.path.join(tex_dir, '..', '..', '..', '98_Texture')
    n = nml[..., :3].astype(np.float32) / 127.5 - 1.0
    size = nml.shape[0]
    ys, xs = np.mgrid[0:size, 0:size]
    for mask_name, detail_name, tiling in DETAILS:
        mpath = os.path.join(tex_dir, f'H0059_HORSE2_{mask_name}.png')
        dpath = os.path.join(common, detail_name + '.png')
        if not (os.path.exists(mpath) and os.path.exists(dpath)):
            print('detail skipped:', mask_name)
            continue
        mask = np.asarray(Image.open(mpath).convert('L').resize((size, size)), np.float32) / 255
        det = np.asarray(Image.open(dpath).convert('RGB'), np.float32) / 127.5 - 1.0
        dh, dw = det.shape[:2]
        # Each output texel samples the detail map at (uv * tiling); a box filter over the area
        # one texel covers would be better, the plain sample is enough at this density.
        sx = ((xs + 0.5) / size * tiling * dw).astype(np.int64) % dw
        sy = ((ys + 0.5) / size * tiling * dh).astype(np.int64) % dh
        d = det[sy, sx]
        n[..., 0] += d[..., 0] * mask
        n[..., 1] += d[..., 1] * mask
    n /= np.linalg.norm(n, axis=2, keepdims=True) + 1e-6
    out = nml.copy()
    out[..., :3] = np.clip((n + 1.0) * 127.5, 0, 255).astype(np.uint8)
    return out


def main():
    entry, g1m_path, tex_dir, out = sys.argv[1:5]
    d = bytearray(open(entry, 'rb').read())
    n = struct.unpack_from('<I', d, 0)[0]
    ents = struct.unpack_from('<%dI' % (2 * n), d, 4)
    g = ents[2]
    g1t = bytearray(d[g:g + ents[3]])
    _, ver, fs, toff, ntex, pf, ex = struct.unpack_from('<4s4sIIIII', g1t, 0)
    offs = struct.unpack_from('<%dI' % ntex, g1t, toff)

    load = lambda name: np.asarray(Image.open(os.path.join(tex_dir, f'H0059_HORSE2_{name}.png')).convert('RGBA').resize((2048, 2048), Image.LANCZOS))
    alb, nml, orm = load('alb'), load('nml'), load('orm')
    # DW8 multiplies by this baked-shading map; DW3R's orm.R is black over large body areas (not a
    # plain occlusion term), which made the horse black in game: a flat light grey for now.
    occ = np.full((2048, 2048, 3), 210, np.uint8)
    metal = orm[..., 2:3].astype(np.float32) / 255
    # DW8 Red Hare tex3 measured: coat ~(31, 5, 0), metal armour ~(156, 8, 251).
    coat, armour = np.array([31, 5, 0], np.float32), np.array([156, 8, 251], np.float32)
    spec = (coat * (1 - metal) + armour * metal).astype(np.uint8)
    opaque = np.full((2048, 2048, 1), 255, np.uint8)
    nml = bake_detail_normals(nml, tex_dir)
    images = [(alb, 'BC3_UNORM'), (np.concatenate([nml[..., :3], opaque], 2), 'BC1_UNORM'),
              (np.concatenate([occ, opaque], 2), 'BC1_UNORM'), (np.concatenate([spec, opaque], 2), 'BC1_UNORM')]
    for i, (img, fmt) in enumerate(images):
        mips = g1t[toff + offs[i]] >> 4
        pos = toff + offs[i] + 0x14
        data = b''.join(retile(*lv) for lv in encode(img, fmt, mips))
        end = toff + offs[i + 1] if i + 1 < ntex else fs
        assert pos + len(data) == end, (i, len(data), end - pos)
        g1t[pos:pos + len(data)] = data
        print(f'texture {i}: {fmt}, {mips} mips, {len(data)} bytes')

    g1m = open(g1m_path, 'rb').read()
    pack = struct.pack('<5I', 2, 20, len(g1m), 20 + len(g1m), len(g1t)) + g1m + bytes(g1t)
    open(out, 'wb').write(pack)
    print(f'{out}: {len(pack)} bytes')


if __name__ == '__main__':
    main()
