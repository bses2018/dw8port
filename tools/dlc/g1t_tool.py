# SPDX-License-Identifier: GPL-2.0-or-later
"""G1T (DW8 0060) textures: PC linear (platform 0, fmt 0x06 BC1 / 0x08 BC3) and PS4 tiled
(platform 11, fmt 0x60 BC1 / 0x62 BC3; 8x8-block tiles, Morton inside, small mips padded to a tile).
"""
import os, struct, subprocess, sys, tempfile
import numpy as np

TEXCONV = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'texconv.exe')  # Microsoft DirectXTex (MIT)
QUIET = dict(check=True, stdout=subprocess.DEVNULL, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
FMT = {0x06: ('BC1', 8, False), 0x08: ('BC3', 16, False), 0x60: ('BC1', 8, True), 0x62: ('BC3', 16, True)}
MORT = np.zeros(64, np.int64)
for x in range(8):
    for y in range(8):
        MORT[y * 8 + x] = sum((((x >> b) & 1) << (2 * b)) | (((y >> b) & 1) << (2 * b + 1)) for b in range(3))

def tiled_size(wb, hb, bs):
    return ((wb + 7) // 8) * ((hb + 7) // 8) * 64 * bs

def tile(lin, wb, hb, bs):
    tw, th = (wb + 7) // 8, (hb + 7) // 8
    src = np.frombuffer(lin, np.uint8).reshape(hb, wb, bs)
    out = np.zeros((th * tw * 64, bs), np.uint8)
    ys, xs = np.mgrid[0:hb, 0:wb]
    dst = ((ys // 8) * tw + (xs // 8)) * 64 + MORT[(ys % 8) * 8 + (xs % 8)]
    out[dst.ravel()] = src.reshape(-1, bs)
    return out.tobytes()

def untile(t, wb, hb, bs):
    tw = (wb + 7) // 8
    src = np.frombuffer(t, np.uint8).reshape(-1, bs)
    ys, xs = np.mgrid[0:hb, 0:wb]
    idx = ((ys // 8) * tw + (xs // 8)) * 64 + MORT[(ys % 8) * 8 + (xs % 8)]
    return src[idx.ravel()].tobytes()

def cont(b):
    n = struct.unpack_from('<I', b, 0)[0]
    return [b[o:o + s] for o, s in (struct.unpack_from('<II', b, 4 + 8 * i) for i in range(n))]

def find_g1t(b):
    if b[:4] == b'GT1G': return b
    for p in cont(b):
        if p[:4] == b'GT1G': return p

def parse(g):
    """-> header fields and a list of textures: dict(hdr, fmt, w, h, mips, levels=[linear bytes])."""
    _, ver, fs, toff, ntex, pf, ex = struct.unpack_from('<4s4sIIIII', g, 0)
    offs = struct.unpack_from('<%dI' % ntex, g, toff)
    texs = []
    for i in range(ntex):
        o = toff + offs[i]
        end = toff + offs[i + 1] if i + 1 < ntex else fs
        b0, fmt, dims = g[o], g[o + 1], g[o + 2]
        mips = b0 >> 4
        w, h = 1 << (dims & 0xf), 1 << (dims >> 4)
        hl = 0x14 if g[o + 7] & 0x10 else 8  # flag: 12-byte extended header
        name, bs, tiled = FMT[fmt]
        pos = o + hl; levels = []
        for m in range(mips):
            wb, hb = max(1, (w >> m) // 4), max(1, (h >> m) // 4)
            n = tiled_size(wb, hb, bs) if tiled else wb * hb * bs
            raw = g[pos:pos + n]; pos += n
            levels.append(untile(raw, wb, hb, bs) if tiled else raw)
        assert pos == end, ('size mismatch', i, pos, end)
        texs.append(dict(hdr=g[o:o + hl], fmt=fmt, w=w, h=h, mips=mips, bc=name, bs=bs, levels=levels))
    return dict(ver=ver, platform=pf, ex=ex, head=g[:toff], offs=offs), texs

def dds(t):
    """Minimal DX9-style DDS (DXT1/DXT5) with the full mip chain."""
    four = b'DXT1' if t['bc'] == 'BC1' else b'DXT5'
    hdr = struct.pack('<4sIIIIIII44xII4sIIIIIIIII', b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000,
                      t['h'], t['w'], len(t['levels'][0]), 0, t['mips'], 32, 0x4, four, 0, 0, 0, 0, 0, 0x1000 | 0x400000 | 0x8, 0, 0, 0)
    hdr += bytes(4)  # dwReserved2
    assert len(hdr) == 128
    return hdr + b''.join(t['levels'])

def to_png(t, out_png):
    with tempfile.TemporaryDirectory(prefix='dw8dlc') as tmp:
        p = os.path.join(tmp, 'x.dds')
        with open(p, 'wb') as f: f.write(dds(t))
        subprocess.run([TEXCONV, '-nologo', '-y', '-ft', 'png', '-m', '1', '-o', tmp, p], **QUIET)
        os.replace(os.path.join(tmp, 'x.png'), out_png)
