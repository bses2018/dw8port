# SPDX-License-Identifier: GPL-2.0-or-later
"""Occlusion map of a character from its own geometry (the PS4 maps are baked that way).

Every texel gets its 3D point and normal from the triangles that use it; from many directions the
model's surface samples are splatted into a depth buffer, and a texel is lit from a direction when
nothing lies in front of it. Result: cosine-weighted share of the sky it sees, 0..1."""
import os, struct
from concurrent.futures import ThreadPoolExecutor
import numpy as np
import dlc_convert as dc, face_index as fi


def attribute(G, words, sem):
    vbs = dc.parse_vbs(G[0x10004], 0); lay = dc.parse_layouts(G[0x10005])[words[1]]
    a = [x for x in lay[1] if x[3] == sem and x[4] == 0]
    if not a: return None
    bid, off, dt, _, _ = a[0]; o, stride, count = vbs[lay[0][bid]]
    raw = np.frombuffer(bytes(G[0x10004][o:o + stride * count]), np.uint8).reshape(count, stride)[words[10]:words[10] + words[11]]
    if dt in (1, 2, 3): k = dt + 1; v = np.frombuffer(raw[:, off:off + 4 * k].tobytes(), np.float32).reshape(-1, k)
    elif dt in (10, 11): v = np.frombuffer(raw[:, off:off + 2 * (2 if dt == 10 else 4)].tobytes(), np.float16).reshape(len(raw), -1).astype(np.float32)
    else: raise ValueError('vertex format %d for semantic %d' % (dt, sem))
    return v[:, :3]


def triangles(ix, prim):
    if prim == 4:
        t = np.stack([ix[:-2], ix[1:-1], ix[2:]], 1); t[1::2] = t[1::2][:, [1, 0, 2]]
    else: t = ix[:len(ix) // 3 * 3].reshape(-1, 3)
    return t[(t[:, 0] != t[:, 1]) & (t[:, 1] != t[:, 2]) & (t[:, 0] != t[:, 2])]


def texels(g1m, w):
    """(texel index, 3D point, normal, submesh) for every texel use on a w x w map."""
    subs, _, G = fi.model_parts(g1m); sm = dc.parse_submeshes(G[0x10008]); T, P, N, I = [], [], [], []
    for i, (name, uv, ix, prim) in subs.items():
        words = struct.unpack_from('<14I', G[0x10008], sm[i][1])
        p, n = attribute(G, words, 0), attribute(G, words, 3)
        t = triangles(ix, prim); t = t[(t.min(1) >= 0) & (t.max(1) < len(uv))]
        for a, b, c in t:
            q = uv[[a, b, c]] * w - 0.5; lo = np.floor(q.min(0)).astype(int); hi = np.ceil(q.max(0)).astype(int)
            if (hi - lo).max() > w: continue
            x, y = np.meshgrid(np.arange(lo[0], hi[0] + 1), np.arange(lo[1], hi[1] + 1))
            d = (q[1, 1] - q[2, 1]) * (q[0, 0] - q[2, 0]) + (q[2, 0] - q[1, 0]) * (q[0, 1] - q[2, 1])
            if abs(d) < 1e-6: continue
            u = ((q[1, 1] - q[2, 1]) * (x - q[2, 0]) + (q[2, 0] - q[1, 0]) * (y - q[2, 1])) / d
            v = ((q[2, 1] - q[0, 1]) * (x - q[2, 0]) + (q[0, 0] - q[2, 0]) * (y - q[2, 1])) / d
            k = (u >= -.02) & (v >= -.02) & (u + v <= 1.02)
            if not k.any(): continue
            B = np.stack([u[k], v[k], 1 - u[k] - v[k]], 1).astype(np.float32)
            T.append((y[k] % w) * w + x[k] % w); P.append(B @ p[[a, b, c]]); N.append(B @ n[[a, b, c]]); I.append(np.full(k.sum(), i))
    n = np.concatenate(N); n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-6)
    return np.concatenate(T), np.concatenate(P), n, np.concatenate(I)


THREADS = max(1, int(os.environ.get('DW8_DLC_THREADS', 2)))
CHUNK = 1 << 14  # points per step: small enough that the arrays stay in the processor's cache


def bake(g1m, w=1024, dirs=256, res=400, bias=2.5, skip=()):
    """-> (w x w float 0..1, NaN where no triangle; the use of the texel that sees most counts)."""
    t, p, n, sub = texels(g1m, w); f4 = np.float32
    k = np.arange(dirs) + .5; phi = np.pi * (1 + 5 ** .5) * k; cz = 1 - 2 * k / dirs
    D = np.stack([np.cos(phi) * np.sqrt(1 - cz ** 2), cz, np.sin(phi) * np.sqrt(1 - cz ** 2)], 1).astype(f4)
    p = p.astype(f4); n = n.astype(f4); lo, hi = p.min(0), p.max(0); px = f4((hi - lo).max() * 1.05 / res); q = p - (hi + lo) / 2
    solid = ~np.isin(sub, list(skip)); every = bool(solid.all()); S = int(res * 1.6); C = [slice(o, o + CHUNK) for o in range(0, len(p), CHUNK)]

    def part(ds):
        acc = np.zeros(len(p), f4); tot = np.zeros(len(p), f4); cell = np.empty(len(p), np.int32); z = np.empty(len(p), f4); off = f4(res * .8)
        for d in ds:
            up = np.array([0, 1, 0] if abs(d[1]) < .9 else [1, 0, 0], f4); a = np.cross(up, d); a /= np.linalg.norm(a); b = np.cross(d, a)
            M = np.stack([a / px, b / px, d], 1); buf = np.full(S * S, -1e9, f4)
            for c in C:
                r = q[c] @ M; ij = (r[:, :2] + off).astype(np.int32); np.clip(ij, 0, S - 1, out=ij); h = ij[:, 0] * S + ij[:, 1]; cell[c] = h; z[c] = r[:, 2]
                if every: np.maximum.at(buf, h, r[:, 2])
                else: g = solid[c]; np.maximum.at(buf, h[g], r[g, 2])
            for c in C:  # a texel facing away adds nothing
                cos = np.maximum(n[c] @ d, 0); near = buf[cell[c]] - px * f4(bias) * (1 + 1 / np.maximum(cos, f4(.2)))
                acc[c] += cos * (z[c] >= near); tot[c] += cos
        return acc, tot
    with ThreadPoolExecutor(THREADS) as ex: R = list(ex.map(part, [D[i::THREADS] for i in range(THREADS)]))
    acc = sum(r[0] for r in R); tot = sum(r[1] for r in R)
    out = np.full(w * w, -1, f4); np.maximum.at(out, t, acc / np.maximum(tot, f4(1e-6))); out = out.reshape(w, w); out[out < 0] = np.nan
    return out


def geo_map(g1m, w=1024):
    """(occlusion uint8, mask uint8): cloth simulated at run time has no rest position -> no value."""
    subs, _, _ = fi.model_parts(g1m)
    b = bake(g1m, w=w, skip=[i for i, v in subs.items() if v[0] and v[0].split('-')[-1].startswith('AC') or v[0] == 'STD-CN'])
    m = ~np.isnan(b); return (np.nan_to_num(b, nan=1.0) * 255).round().astype(np.uint8), (m * 255).astype(np.uint8)
