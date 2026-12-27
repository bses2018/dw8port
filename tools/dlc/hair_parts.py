# SPDX-License-Identifier: GPL-2.0-or-later
"""Which submeshes of a PC costume are hair: pieces skinned to the head bone's subtree whose colour is
the scalp's (the non-skin part of the head mesh). Alpha cut-outs alone miss opaque hair cards."""
import struct
import numpy as np
import dlc_convert as dc


def parents(g1m):
    """Parent joint of each joint (G1MS), and the G1MM -> joint index table."""
    _, secs = dc.g1m_split(bytearray(g1m)); s = bytes([x for x in secs if dc.magic(x) == 'G1MS'][0])
    off, _, n, ni, _, _ = struct.unpack_from('<IIHHHH', s, 12)
    return [struct.unpack_from('<i', s, off + 48 * j + 12)[0] for j in range(n)], struct.unpack_from('<%dH' % ni, s, 28)


def palettes(b):
    n, = struct.unpack_from('<I', b, 8); o = 12; out = []
    for _ in range(n):
        c, = struct.unpack_from('<I', b, o); o += 4
        out.append(np.frombuffer(bytes(b[o:o + 12 * c]), np.uint32).reshape(c, 3)); o += 12 * c
    return out


def bone_weights(G, words):
    """{joint: weight share} of a submesh."""
    vbs = dc.parse_vbs(G[0x10004], 0); lay = dc.parse_layouts(G[0x10005])[words[1]]
    at = {}
    for bid, off, dt, sem, layer in lay[1]:
        if sem in (1, 2) and layer == 0: at[sem] = (bid, off, dt)
    if 2 not in at: return {}
    def rd(a):
        bid, off, dt = a; o, stride, count = vbs[lay[0][bid]]
        raw = np.frombuffer(bytes(G[0x10004][o:o + stride * count]), np.uint8).reshape(count, stride)[words[10]:words[10] + words[11]]
        if dt in (0, 1, 2, 3): k = dt + 1; return np.frombuffer(raw[:, off:off + 4 * k].tobytes(), np.float32).reshape(-1, k)
        if dt in (5, 13): v = raw[:, off:off + 4].astype(np.float32); return v / 255 if dt == 13 else v
        if dt == 7: return np.frombuffer(raw[:, off:off + 8].tobytes(), np.uint16).reshape(-1, 4).astype(np.float32)
        raise ValueError('vertex format %d' % dt)
    J = rd(at[2]); W = rd(at[1]) if 1 in at else np.ones((len(J), 1), np.float32)
    k = min(J.shape[1], W.shape[1] + 1); W = np.concatenate([W, 1 - W.sum(1, keepdims=True)], 1) if W.shape[1] < J.shape[1] else W
    pal = palettes(G[0x10006])[words[2]]; tot = {}
    ji = (J[:, :W.shape[1]] / 3).astype(int)
    for c in range(ji.shape[1]):
        for j in np.unique(ji[:, c]):
            if 0 <= j < len(pal): tot[int(pal[j, 2] & 0xffff)] = tot.get(int(pal[j, 2] & 0xffff), 0) + float(W[ji[:, c] == j, c].sum())
    s = sum(tot.values()) or 1
    return {k: v / s for k, v in tot.items()}


def head_share(g1m, G, shader_of):
    """{submesh: share of its weights on the head joint or below it}, head joint."""
    par, _ = parents(g1m); sm = dc.parse_submeshes(G[0x10008]); w = {}
    for i, (k, o) in enumerate(sm):
        if k == 'mesh': w[i] = bone_weights(G, struct.unpack_from('<14I', G[0x10008], o))
    face = [i for i in w if shader_of.get(i) == 'STD-Nb' and w[i]]
    if not face: return {}, -1
    f = max(face, key=lambda i: len(w[i])); head = max(w[f], key=w[f].get)  # the face mesh hangs mostly on it
    def under(j, top):
        for _ in range(200):
            if j == top: return True
            if j < 0 or j >= len(par): return False
            j = par[j]
        return False
    return {i: sum(v for j, v in x.items() if under(j, head)) for i, x in w.items()}, head


def strands(lum, mask):
    """0..1: how much the picture under mask is parallel streaks (hair, plumes) and not a pattern.
    Structure tensor over 16 px cells; lum and mask at 1024."""
    L = np.log(lum + 8.0); gx = np.zeros_like(L); gy = np.zeros_like(L)
    gx[:, 1:-1] = L[:, 2:] - L[:, :-2]; gy[1:-1] = L[2:] - L[:-2]
    m = mask.copy()  # gradients across the piece's own border do not count
    for ax in (0, 1):
        for s in (1, -1, 2, -2): m &= np.roll(mask, s, ax)
    B = 16; H, W = (x // B * B for x in L.shape)
    cell = lambda a: (a * m)[:H, :W].reshape(H // B, B, W // B, B).sum((1, 3))
    xx, yy, xy, n = cell(gx * gx), cell(gy * gy), cell(gx * gy), cell(np.ones_like(L))
    ok = n > B * B * 0.4
    if ok.sum() < 3: ok = n > 20
    if not ok.any(): return 0.0
    c = np.sqrt((xx - yy) ** 2 + 4 * xy * xy) / (xx + yy + 0.01 * n / 256 + 1e-6)
    return float(np.average(c[ok], weights=n[ok]))
