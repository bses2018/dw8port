# SPDX-License-Identifier: GPL-2.0-or-later
"""Submeshes, materials and texture-coordinate rasters of a character model; which archive entries are
the base-game officer costumes (base_costumes.json: entry numbers only)."""
import json, os, struct
import numpy as np
from PIL import Image, ImageDraw
import dlc_convert as dc

HEAD = ('STD-Nb', 'PBB-ANbSss', 'PBB-ACcrNbSss')  # PC head; PS4 heads (some officers: ACcr)
PC_BOUNDS = [540, 14936, 15685]
ARCHS = ['LINKDATA', 'LINKDATA1', 'LINKDATA2', 'LINKDATA3']


def model_parts(g1m):
    """(submeshes {i: (shader, uv, strip indices)}, materials, G1MG subs) of a G1M."""
    head, secs = dc.g1m_split(bytearray(g1m))
    G = dict(dc.g1mg_subs([s for s in secs if dc.magic(s) == 'G1MG'][0])[1])
    lod = dc.parse_lod(G[0x10009]); names = {i: e['name'] for e in lod[0]['ents'] for i in e['idx']}
    I = G[0x10007]; n, = struct.unpack_from('<I', I, 8); o = 12; ibs = []
    for _ in range(n):
        cnt, dt, ex = struct.unpack_from('<3I', I, o); o += 12
        ibs.append(np.frombuffer(bytes(I[o:o + cnt * dt // 8]), np.uint16 if dt == 16 else np.uint32))
        o = (o + cnt * dt // 8 + 3) & ~3
    out = {}
    for i, (k, so) in enumerate(dc.parse_submeshes(G[0x10008])):
        if k != 'mesh': continue
        w = struct.unpack_from('<14I', G[0x10008], so)
        U = dc.submesh_uvs(G[0x10004], G[0x10005], w)
        if U is None: continue
        ix = ibs[w[7]][w[12]:w[12] + w[13]].astype(np.int64) - w[10]
        out[i] = (names.get(i), U, ix, w[9])
    return out, dc.parse_materials(G[0x10002]), G


def uv_mask(subs, pick, w, h=None):
    """Raster of the UV triangles of the submeshes whose shader name passes pick."""
    h = h or w
    im = Image.new('L', (w, h), 0); d = ImageDraw.Draw(im)
    for nm, U, ix, prim in subs.values():
        if not pick(nm): continue
        if prim == 4: tris = [(ix[k], ix[k + 1], ix[k + 2]) for k in range(len(ix) - 2)]
        else: tris = [tuple(ix[k:k + 3]) for k in range(0, len(ix) - 2, 3)]
        for t in tris:
            if t[0] == t[1] or t[1] == t[2] or t[0] == t[2]: continue
            if max(t) >= len(U) or min(t) < 0: continue
            d.polygon([(float(U[k][0]) * w, float(U[k][1]) * h) for k in t], fill=255)
    return np.asarray(im) > 0
