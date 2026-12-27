# SPDX-License-Identifier: GPL-2.0-or-later
"""Convert a DYNASTY WARRIORS 8 XL CE PC (Steam) DLC data file to the PS4 build's format.

PC DLC models use the legacy material model (G1MG platform 'DX9', shaders STD-N / STD-CN / STD-EfN /
STD-Nb / EYE-P, materials with diffuse + normal only). The PS4 build renders characters with its
PBR shaders (PBB-AN ...), whose materials also take a PBR parameter map (type 2) and an occlusion
map (type 5). This converter:
  - G1MG: platform 'PS4'; shader names mapped (STD-N / STD-EfN -> PBB-AN, STD-CN -> PBB-ACN,
    STD-Nb -> PBB-ANbSss, alpha-cut hair -> PBAS-AN); the EYE-P submesh is left out of the draw
    lists (PS4 costumes have no eye mesh: the eyes are painted on the face); materials rebuilt with
    the PS4 slot layout; shader parameter blocks rebuilt for the new shaders; G1MF totals updated;
    the empty HAIR section PS4 models carry is added.
  - G1T: platform 11, PS4 tiling and format codes; albedo / occlusion / PBR maps made
    from the PC maps by a small network learned from models present on both platforms (nets.py).
Files that are not a [G1M, G1T] model pass through unchanged.
"""
import os, struct, subprocess, tempfile
import numpy as np
from PIL import Image, ImageFilter

import g1t_tool, line_smooth, nets

SHADER_MAP = {'EYE-P': 'PBB-AN', 'STD-N': 'PBB-AN', 'STD-EfN': 'PBB-AN', 'STD-CN': 'PBB-ACN', 'STD-Nb': 'PBB-ANbSss',
              'SHADOW': 'SHADOW', 'SDCTH': 'SDCTH'}
DROP = set()  # EYE-P was dropped before: PS4 merges the eyeballs into a PBB-AN part (base pairs)
HAIR_SHADER = 'PBAS-AN'
SKIN_SHADER = 'PBB-ANSss'  # standalone PC STD-N skin parts (hands, arms): PBB-ANSss in 28 of 31 base pairs
GRAIN = 0.55  # strength of the metal grain (metal_grain.py)
FACE = None  # face_transplant.Source, set by dw8_dlc.py: the player's own PC and PS4 game files


# Metal the map model misses, seen by eye: {item id: [box x0,y0,x1,y1 in 2048 texels]}. 511 (Lu Bu DW5): a hole
# in the shoulder mail; the same mail on the thigh plates comes out solid.
METAL_FILL = {511: [(1340, 490, 1838, 696), (1400, 696, 1784, 716)]}


# Relief drawn with so few texels that its curves are stair-steps: straightened along the lines (line_smooth.py).
# Only listed pieces: on whole costumes it scores worse than the learned map (it also wipes real fine detail).
# item -> [(x0, y0, x1, y1)] in 2048 texels. 511 = Lu Bu DW5: shoulder lion, lion mask.
LINE_SMOOTH = {511: [(1316, 345, 1840, 520), (1755, 1290, 2035, 1640)]}


def line_smooth_boxes(nrm, boxes):
    out = nrm.copy()
    for x0, y0, x1, y1 in boxes:
        X0, Y0, X1, Y1 = max(0, x0 - 48), max(0, y0 - 48), min(nrm.shape[1], x1 + 48), min(nrm.shape[0], y1 + 48)
        c = nrm[Y0:Y1, X0:X1, :2].astype(np.float32)
        v = line_smooth.smooth((c / 127.5 - 1).transpose(2, 0, 1), 11, passes=2).transpose(1, 2, 0)
        m = np.zeros(c.shape[:2], np.uint8); m[y0 - Y0:y1 - Y0, x0 - X0:x1 - X0] = 255
        m = np.asarray(Image.fromarray(m).filter(ImageFilter.GaussianBlur(5))).astype(np.float32)[..., None] / 255
        out[Y0:Y1, X0:X1, :2] = (c + ((v + 1) * 127.5 - c) * m).round().clip(0, 255).astype(np.uint8)
    return out


def metal_fill(par, diffuse, normal, boxes):
    """par (HxWx3 float, shine/G/metal): inside the boxes, steep relief that is not purple/red cloth gets the
    values of the box's own metal."""
    h, w = par.shape[:2]; blur = lambda a, r: np.asarray(Image.fromarray(np.clip(a, 0, 255).astype(np.uint8)).filter(ImageFilter.BoxBlur(r))).astype(np.float32)
    slope = blur(np.abs(normal[..., :2].astype(np.float32) - 128).max(-1), 9 * w // 1024)
    c = np.dstack([blur(diffuse[..., k], 3 * w // 1024) for k in range(3)]); cloth = (np.maximum(c[..., 0], c[..., 2]) - c[..., 1]) / (c.max(-1) + 1) > .22
    m = np.zeros((h, w), np.float32)
    for x0, y0, x1, y1 in boxes: m[y0 * h // 2048:y1 * h // 2048, x0 * w // 2048:x1 * w // 2048] = 1
    good = (m > 0) & (par[..., 2] > 200)
    if not good.any(): return par
    m = blur(m * (slope > 38) * ~cloth * 255, 2 * w // 1024)[..., None] / 255; out = par.copy()
    return out + (np.maximum(out, np.median(par[good], 0)) - out) * m


# ---------------------------------------------------------------- containers / G1M sections
def cont(b):
    n = struct.unpack_from('<I', b, 0)[0]
    return [b[o:o + s] for o, s in (struct.unpack_from('<II', b, 4 + 8 * i) for i in range(n))]


def pack(parts):
    head = struct.pack('<I', len(parts)); o = 4 + 8 * len(parts); body = b''
    for p in parts:
        head += struct.pack('<II', o, len(p)); body += p; o += len(p)
    return head + body


def g1m_split(g):
    first, = struct.unpack_from('<I', g, 12); count, = struct.unpack_from('<I', g, 20)
    o = first; out = []
    for _ in range(count):
        size, = struct.unpack_from('<I', g, o + 8); out.append(bytearray(g[o:o + size])); o += size
    return bytes(g[:first]), out


def g1m_join(head, secs):
    body = b''.join(secs); h = bytearray(head)
    struct.pack_into('<I', h, 8, len(h) + len(body)); struct.pack_into('<I', h, 20, len(secs))
    return bytes(h) + body


def magic(s):
    return bytes(s[:4][::-1]).decode('latin1')


# ---------------------------------------------------------------- G1MG parsing (raw subsections)
def g1mg_subs(s):
    n, = struct.unpack_from('<I', s, 44); o = 48; subs = []
    for _ in range(n):
        t, sz, cnt = struct.unpack_from('<III', s, o); subs.append([t, bytearray(s[o:o + sz])]); o += sz
    return bytearray(s[:48]), subs


def g1mg_join(head, subs):
    body = b''.join(b for _, b in subs); h = bytearray(head)
    struct.pack_into('<I', h, 8, 48 + len(body)); struct.pack_into('<I', h, 44, len(subs))
    return h + body


def parse_materials(b):
    n, = struct.unpack_from('<I', b, 8); o = 12; mats = []
    for _ in range(n):
        u1, tc, u2, u3 = struct.unpack_from('<4I', b, o); o += 16
        mats.append([struct.unpack_from('<6H', b, o + 12 * k) for k in range(tc)]); o += 12 * tc
    return mats


def build_materials(mats):
    body = b''
    for slots in mats:
        body += struct.pack('<4I', 0, len(slots), 1, 1) + b''.join(struct.pack('<6H', *s) for s in slots)
    return struct.pack('<3I', 0x10002, 12 + len(body), len(mats)) + body


def build_attrs():
    """G1MG 0x10001, the legacy per-submesh colour/specular table (indexed by submesh word 3).
    Every PS4 model uses only two entries: generic (all 1.0, power 10) and alpha-hair (ambient 0.3,
    specular 0.7, power 10). The PC values (specular x2, power up to 600) are not PS4 values: with
    them the in-stage lighting lost most of the body (preview fine)."""
    def entry(amb, spec):  # diffuse rgba, ambient rgb, 0x111, specular rgb, power, 0 x3, 0xffff
        return struct.pack('<4f3fI3ff3fI', 1, 1, 1, 1, amb, amb, amb, 0x111, spec, spec, spec, 10.0, 0, 0, 0, 0xffff)
    body = entry(1.0, 1.0) + entry(0.3, 0.7)
    return struct.pack('<4I', 0x10001, 16 + len(body), 2, 0x100) + body


def parse_params(b):
    n, = struct.unpack_from('<I', b, 8); o = 12; blocks = []
    for _ in range(n):
        k, = struct.unpack_from('<I', b, o); o += 4; ents = []
        for _ in range(k):
            size, = struct.unpack_from('<I', b, o); ents.append(bytes(b[o:o + size])); o += size
        blocks.append(ents)
    return blocks


def param_entry(name, btype, values):
    nm = name.encode(); nsz = (len(nm) // 4 + 1) * 4
    fmt = {1: 'f', 2: '2f', 3: '3f', 4: '4f', 5: 'i'}[btype]
    data = b''.join(struct.pack('<' + fmt, *(v if isinstance(v, tuple) else (v,))) for v in values)
    return struct.pack('<3I2H', 16 + nsz + len(data), nsz, 0, btype, len(values)) + nm.ljust(nsz, b'\0') + data


def entry_name(e):
    nsz, = struct.unpack_from('<I', e, 4)
    return e[16:16 + nsz].split(b'\0')[0].decode()


def build_params(blocks):
    body = b''
    for ents in blocks:
        body += struct.pack('<I', len(ents)) + b''.join(ents)
    return struct.pack('<3I', 0x10003, 12 + len(body), len(blocks)) + body


def parse_submeshes(b):
    n, = struct.unpack_from('<I', b, 8); o = 12; subs = []
    for _ in range(n):
        if struct.unpack_from('<I', b, o)[0] == 21:  # strand-hair entry (9 words)
            subs.append(('hair', o)); o += 36; continue
        subs.append(('mesh', o)); o += 56
    return subs


def parse_lod(b):
    n, = struct.unpack_from('<I', b, 8); o = 12; blocks = []
    for _ in range(n):
        lod, grp, gidx, c1, c2, rs, rl, u1, u2 = struct.unpack_from('<9I', b, o); o += 36
        ents = []
        for _ in range(c1 + c2):
            name = bytes(b[o:o + 16]).split(b'\0')[0].decode(); o += 16
            cloth, unk, nun, ic = struct.unpack_from('<2H2I', b, o); o += 12
            idx = list(struct.unpack_from('<%dI' % ic, b, o)) if ic else []; o += 4 * max(ic, 1)
            ents.append(dict(name=name, cloth=cloth, unk=unk, nun=nun, idx=idx))
        blocks.append(dict(head=[lod, grp, gidx, rs, rl, u1, u2], c1=c1, c2=c2, ents=ents))
    return blocks


def build_lod(blocks):
    body = b''
    for blk in blocks:
        lod, grp, gidx, rs, rl, u1, u2 = blk['head']
        body += struct.pack('<9I', lod, grp, gidx, blk['c1'], blk['c2'], rs, rl, u1, u2)
        for e in blk['ents']:
            body += e['name'].encode().ljust(16, b'\0') + struct.pack('<2H2I', e['cloth'], e['unk'], e['nun'], len(e['idx']))
            body += struct.pack('<%dI' % len(e['idx']), *e['idx']) if e['idx'] else struct.pack('<I', 0)
    return struct.pack('<3I', 0x10009, 12 + len(body), len(blocks)) + body


# ---------------------------------------------------------------- PS4-shaped geometry
def ps4_geometry(S, shader_of):
    """Two rules every PS4 model keeps (all 1889 base models checked) and the PC models break:
    a vertex buffer serves one shader only (PC packs hair cards in with the body), and the
    bSss shaders read the colour layer 1 as UBYTE4N (PC: float4). In-game the PC-shaped
    buffers drew in the menu but not in stage. shader_of: submesh index -> new shader name
    (submeshes missing from the LOD lists stay with their buffer). Edits the submesh section
    in place; returns new VB, layout and IB sections and the buffer count."""
    vsec, lsec, isec, ssec = S[0x10004], S[0x10005], S[0x10007], S[0x10008]
    n, = struct.unpack_from('<I', vsec, 8); o = 12; vbs = []
    for _ in range(n):
        u1, stride, count, u2 = struct.unpack_from('<4I', vsec, o); o += 16
        vbs.append(dict(u1=u1, u2=u2, stride=stride, data=bytes(vsec[o:o + stride * count]))); o += stride * count
    lays = parse_layouts(lsec)
    n, = struct.unpack_from('<I', isec, 8); o = 12; ibs = []
    for _ in range(n):
        cnt, dt, ex = struct.unpack_from('<3I', isec, o); o += 12
        ibs.append(dict(dt=dt, ex=ex, data=bytes(isec[o:o + cnt * dt // 8]))); o = (o + cnt * dt // 8 + 3) & ~3
    assert len(vbs) == len(lays) == len(ibs) and all(l[0] == (k,) for k, l in enumerate(lays)), 'unexpected buffer layout'
    sm = [(i, o) for i, (kind, o) in enumerate(parse_submeshes(ssec)) if kind == 'mesh']
    words = {i: list(struct.unpack_from('<14I', ssec, o)) for i, o in sm}
    for i, w in words.items():
        assert w[1] == w[7], 'submesh %d: VB %d with IB %d' % (i, w[1], w[7])

    # groups: (source buffer, shader); a buffer's first shader keeps its index, others are appended
    out = []; extra = []
    for v in range(len(vbs)):
        mine = [i for i in words if words[i][1] == v]
        first = next((shader_of[i] for i in mine if i in shader_of), None)
        groups = {first: [i for i in mine if shader_of.get(i, first) == first]}
        for i in mine:
            s = shader_of.get(i, first)
            if s != first: groups.setdefault(s, []).append(i)
        out.append((v, first, groups[first]))
        extra += [(v, s, g) for s, g in groups.items() if s != first]
    out += extra

    vparts, lparts, iparts = [], [], []
    for new, (v, shader, members) in enumerate(out):
        src = vbs[v]; bufs, attrs = lays[v]; stride = src['stride']
        rows = np.frombuffer(src['data'], np.uint8).reshape(-1, stride)
        ib = np.frombuffer(ibs[v]['data'], np.uint16 if ibs[v]['dt'] == 16 else np.uint32)
        vchunks, ichunks, vseen, iseen, base, ibase = [], [], {}, {}, 0, 0
        for i in members:
            w = words[i]
            vk = (w[10], w[11])
            if vk not in vseen:
                vseen[vk] = base; vchunks.append(rows[w[10]:w[10] + w[11]]); base += w[11]
            ik = (w[12], w[13], vk)
            if ik not in iseen:
                iseen[ik] = ibase
                ichunks.append(ib[w[12]:w[12] + w[13]].astype(np.int64) - w[10] + vseen[vk]); ibase += w[13]
            w[1] = w[7] = new; w[10] = vseen[vk]; w[12] = iseen[ik]
        rows = np.concatenate(vchunks) if vchunks else rows[:0]
        idx = np.concatenate(ichunks) if ichunks else np.zeros(0, np.int64)
        attrs = list(attrs)
        col = [a for a in attrs if a[3] == 10 and a[4] == 1 and a[2] == 3]
        if shader and 'bSss' in shader and col:
            _, off, _, _, _ = col[0]
            f = np.frombuffer(rows[:, off:off + 16].tobytes(), np.float32).reshape(-1, 4)
            u8 = np.clip(np.rint(f * 255), 0, 255).astype(np.uint8)
            rows = np.concatenate([rows[:, :off], u8, rows[:, off + 16:]], axis=1)
            attrs = [(b, o2 - 12 if o2 > off else o2, 13 if o2 == off else dt, sem, layer) for b, o2, dt, sem, layer in attrs]
            stride -= 12
        if shader and shader.startswith('PBB') and not any(a[3] == 6 for a in attrs) and len(rows):
            # normal-mapped PS4 shaders read TANG0 (float4: tangent, handedness); the PC eye mesh
            # has none -> computed from positions, normals, UVs (triangle lists)
            def f(sem, n, layer=0):
                a = [x for x in attrs if x[3] == sem and x[4] == layer][0]
                return np.frombuffer(rows[:, a[1]:a[1] + 4 * n].tobytes(), np.float32).reshape(-1, n).astype(np.float64)
            P, N, T = f(0, 3), f(3, 3), f(5, 2)
            # index buffers are triangle STRIPS (primitive type 4): odd triangles flip winding,
            # degenerate ones (repeated index) join strips
            sidx = idx.astype(np.int64); a0, a1, a2 = sidx[:-2], sidx[1:-1], sidx[2:]
            odd = (np.arange(len(a0)) % 2) == 1
            tri = np.stack([a0, np.where(odd, a2, a1), np.where(odd, a1, a2)], 1)
            tri = tri[(tri[:, 0] != tri[:, 1]) & (tri[:, 1] != tri[:, 2]) & (tri[:, 0] != tri[:, 2])]
            t_acc = np.zeros_like(P); b_acc = np.zeros_like(P)
            e1 = P[tri[:, 1]] - P[tri[:, 0]]; e2 = P[tri[:, 2]] - P[tri[:, 0]]
            d1 = T[tri[:, 1]] - T[tri[:, 0]]; d2 = T[tri[:, 2]] - T[tri[:, 0]]
            r = d1[:, 0] * d2[:, 1] - d2[:, 0] * d1[:, 1]; r = np.where(np.abs(r) < 1e-12, 1e-12, r)
            tv = (e1 * d2[:, 1:2] - e2 * d1[:, 1:2]) / r[:, None]; bv = (e2 * d1[:, 0:1] - e1 * d2[:, 0:1]) / r[:, None]
            for k in range(3):
                np.add.at(t_acc, tri[:, k], tv); np.add.at(b_acc, tri[:, k], bv)
            t = t_acc - N * (N * t_acc).sum(1, keepdims=True)
            t /= np.maximum(np.linalg.norm(t, axis=1, keepdims=True), 1e-9)
            w = np.where((np.cross(N, t) * b_acc).sum(1) < 0, -1.0, 1.0)
            tang = np.concatenate([t, w[:, None]], 1).astype(np.float32)
            rows = np.concatenate([rows, np.frombuffer(tang.tobytes(), np.uint8).reshape(len(rows), 16)], axis=1)
            attrs = attrs + [(0, stride, 3, 6, 0)]; stride += 16
            d_extra = [0]
        else:
            d_extra = []
        if idx.size: assert idx.min() >= 0 and idx.max() < len(rows)
        vparts.append(struct.pack('<4I', src['u1'], stride, len(rows), src['u2']) + rows.tobytes())
        # attribute records keep their 4th byte (read again from the source layout)
        raw = []
        lo = 12
        for k in range(v):
            lc, = struct.unpack_from('<I', lsec, lo); lo += 4 + 4 * lc
            ac, = struct.unpack_from('<I', lsec, lo); lo += 4 + 8 * ac
        lc, = struct.unpack_from('<I', lsec, lo); lo += 4 + 4 * lc
        ac, = struct.unpack_from('<I', lsec, lo); lo += 4
        d_bytes = [lsec[lo + 8 * k + 5] for k in range(ac)] + d_extra
        lp = struct.pack('<2I', 1, new) + struct.pack('<I', len(attrs))
        for (b, o2, dt, sem, layer), d in zip(attrs, d_bytes):
            lp += struct.pack('<2H4B', b, o2, dt, d, sem, layer)
        lparts.append(lp)
        it = np.uint16 if ibs[v]['dt'] == 16 else np.uint32
        ip = struct.pack('<3I', len(idx), ibs[v]['dt'], ibs[v]['ex']) + idx.astype(it).tobytes()
        iparts.append(ip + b'\0' * (-len(ip) % 4))
    for i, o in sm:
        struct.pack_into('<14I', ssec, o, *words[i])
    sec = lambda t, parts: bytearray(struct.pack('<3I', t, 12 + sum(map(len, parts)), len(parts)) + b''.join(parts))
    return sec(0x10004, vparts), sec(0x10005, lparts), sec(0x10007, iparts), len(out), out


# ---------------------------------------------------------------- vertex UVs (hair detection)
def parse_layouts(b):
    n, = struct.unpack_from('<I', b, 8); o = 12; lays = []
    for _ in range(n):
        lc, = struct.unpack_from('<I', b, o); o += 4
        bufs = struct.unpack_from('<%dI' % lc, b, o); o += 4 * lc
        ac, = struct.unpack_from('<I', b, o); o += 4; attrs = []
        for _ in range(ac):
            bid, off, dt, _d, sem, layer = struct.unpack_from('<2H4B', b, o); o += 8
            attrs.append((bid, off, dt, sem, layer))
        lays.append((bufs, attrs))
    return lays


def parse_vbs(b, base):
    n, = struct.unpack_from('<I', b, 8); o = 12; vbs = []
    for _ in range(n):
        u1, stride, count, u2 = struct.unpack_from('<4I', b, o); o += 16
        vbs.append((o, stride, count)); o += stride * count
    return vbs


def submesh_uvs(vb_sec, lay_sec, sm_words):
    vbs = parse_vbs(vb_sec, 0); lays = parse_layouts(lay_sec)
    lay = lays[sm_words[1]]
    uv = [a for a in lay[1] if a[3] == 5 and a[4] == 0 and a[2] == 1]  # TEXCOORD0, float2
    if not uv: return None
    bid, off, _, _, _ = uv[0]
    o, stride, count = vbs[lay[0][bid]]
    first, n = sm_words[10], sm_words[11]
    a = np.frombuffer(bytes(vb_sec[o:o + stride * count]), np.uint8).reshape(count, stride)
    return np.frombuffer(a[first:first + n, off:off + 8].tobytes(), np.float32).reshape(-1, 2)


# ---------------------------------------------------------------- textures
def decode(tex):
    with tempfile.TemporaryDirectory(prefix='dw8dlc') as tmp:
        p = os.path.join(tmp, 'a.png'); g1t_tool.to_png(tex, p)
        with Image.open(p) as im: return np.asarray(im.convert('RGBA'))


TEXCONV = g1t_tool.TEXCONV
PS4_SLOTS = [(2048, 2048, 10), (2048, 2048, 10), (1024, 1024, 9), (2048, 2048, 10), (1024, 512, 1), (1024, 1024, 9), (2048, 2048, 10)]
T21_SIZE = (1024, 512)  # (w, h) of the type-21 map in all 38 PS4 base models that have one


def encode(img, fmt, mips, uniform=False):
    """uniform: equal channel weights, for maps that are data (normals, params); texconv's default BC1
    weights are for colours."""
    with tempfile.TemporaryDirectory(prefix='dw8dlc') as tmp:
        src = os.path.join(tmp, 'in.png'); Image.fromarray(img, 'RGBA').save(src, compress_level=1)
        subprocess.run([TEXCONV, '-nologo', '-y'] + (['-bc', 'u'] if uniform else []) + ['-f', fmt, '-m', str(mips), '-o', tmp, src], **g1t_tool.QUIET)
        with open(os.path.join(tmp, 'in.dds'), 'rb') as f: b = f.read()
    off = 148 if b[84:88] == b'DX10' else 128
    h, w = struct.unpack_from('<II', b, 12); bs = 16 if fmt.startswith('BC3') else 8
    levels = []
    for m in range(mips):
        wb, hb = max(1, (w >> m) // 4), max(1, (h >> m) // 4); n = wb * hb * bs
        levels.append(b[off:off + n]); off += n
    return levels


def tex_record(w, h, mips, bc, levels, flag3=0, srgb=0):
    """PS4 G1T texture: 8-byte header + 12-byte extension, then tiled mips."""
    fmt = 0x62 if bc == 'BC3' else 0x60; bs = 16 if bc == 'BC3' else 8
    dims = (int(np.log2(w)) & 0xf) | ((int(np.log2(h)) & 0xf) << 4)
    hdr = bytes([mips << 4, fmt, dims, flag3, 0x00, 0x10, 0x21, 0x10]) + struct.pack('<3I', 12, 0, srgb << 24)
    data = b''
    for m in range(mips):
        wb, hb = max(1, (w >> m) // 4), max(1, (h >> m) // 4)
        data += g1t_tool.tile(levels[m], wb, hb, bs)
    return hdr + data


def build_g1t(records, normal_flags, extra):
    """extra: the global extra block that follows the offset table (its size is header word 6);
    copied from the source G1T. Leaving it out while declaring its size makes the game read the
    first texture's header as that block (wrong mip counts -> hang when the model is freed)."""
    n = len(records); toff = 0x1c + 4 * n
    o = 4 * n + len(extra); offs = []
    for r in records:
        offs.append(o); o += len(r)
    body = struct.pack('<%dI' % n, *offs) + extra + b''.join(records)
    head = struct.pack('<4s4sIIIII', b'GT1G', b'0600', toff + len(body), toff, n, 11, len(extra)) + struct.pack('<%dI' % n, *normal_flags)
    return head + body


# ---------------------------------------------------------------- conversion
def convert_model(g1m, g1t, report):
    head, secs = g1m_split(g1m)
    names = [magic(s) for s in secs]
    gi = names.index('G1MG'); fi = names.index('G1MF')
    gh, subs = g1mg_subs(secs[gi])
    if bytes(gh[12:16]) != b'DX9\0':
        raise ValueError('not a PC (DX9) model: %r' % bytes(gh[12:16]))
    gh[12:16] = b'PS4\0'
    S = {t: b for t, b in subs}

    # textures and materials
    info, texs = g1t_tool.parse(g1t)
    mats = parse_materials(S[0x10002])
    by_type = {}
    for slots in mats:
        for s in slots: by_type.setdefault(s[2], s[0])
    dif_id, nrm_id = by_type[1], by_type[3]
    diffuse = decode(texs[dif_id])
    # the PS4 build's colour, shine/metal and occlusion maps from the PC colour + normal maps and the
    # occlusion baked from the model itself (nets.py)
    import ao_bake
    nimg = decode(texs[nrm_id])
    if nimg.shape[:2] != diffuse.shape[:2]: nimg = np.asarray(Image.fromarray(nimg, 'RGBA').resize(diffuse.shape[1::-1], Image.BICUBIC))
    geo, gm = ao_bake.geo_map(g1m, w=diffuse.shape[0]); pm = nets.clean(nets.predict_maps(diffuse, nimg, geo, gm), gm)
    syn = np.zeros(diffuse.shape[:2] + (8,), np.float32); syn[..., :3] = pm[..., :3]; syn[..., 5:8] = pm[..., 3:6]; syn[..., 4] = pm[..., 6]
    boxes = METAL_FILL.get(getattr(FACE, 'item', None))
    if boxes: syn[..., 5:8] = metal_fill(syn[..., 5:8], diffuse, nimg, boxes); report.append('metal: filled by box')
    alpha_src = diffuse[..., 3]

    # submeshes: shader per submesh from the LOD lists, hair test on the diffuse alpha under its UVs
    lod = parse_lod(S[0x10009]); sm = parse_submeshes(S[0x10008])
    shader_of = {}
    for e in lod[0]['ents']:
        for i in e['idx']: shader_of[i] = e['name']
    hair = set(); skin = set()
    H, W = alpha_src.shape
    for i, (kind, o) in enumerate(sm):
        if kind != 'mesh' or shader_of.get(i) != 'STD-N': continue
        words = struct.unpack_from('<14I', S[0x10008], o)
        uv = submesh_uvs(S[0x10004], S[0x10005], words)
        if uv is None or not len(uv): continue
        px = np.clip((uv[:, 0] % 1.0) * W, 0, W - 1).astype(int); py = np.clip((uv[:, 1] % 1.0) * H, 0, H - 1).astype(int)
        # sample a 5x5 neighbourhood: hair cards have alpha-cut strands around their vertices
        a = np.concatenate([alpha_src[np.clip(py + dy, 0, H - 1), np.clip(px + dx, 0, W - 1)] for dy in (-6, 0, 6) for dx in (-6, 0, 6)])
        frac = float((a < 48).mean())
        if frac > 0.25: hair.add(i)
        c = diffuse[py, px, :3].astype(np.float32); r_, g_, b_ = c[:, 0], c[:, 1], c[:, 2]
        sk = float(((r_ > g_) & (g_ > b_) & (r_ - b_ > 25) & (r_ > 60) & ((g_ - b_) > 0.25 * (r_ - b_))).mean())
        if i not in hair and sk > 0.5: skin.add(i)
        report.append('submesh %d %s cut-alpha %.2f skin %.2f%s' % (i, shader_of.get(i), frac, sk, ' -> hair' if i in hair else ' -> skin' if i in skin else ''))

    # face transplant (build_dlc --face): the officer's PS4 base face maps; any failure keeps the
    # generated maps, never costs the costume
    face = None
    if FACE is not None:
        import face_transplant
        try:
            face = face_transplant.find(FACE, g1m, texs, diffuse, report, skin_ids=sorted(skin), hair_ids=sorted(hair))
        except Exception as e:
            report.append('face: ERROR %r, generated face kept' % (e,)); face = None

    # Texture order as in the PS4 build's character models: 0 albedo, 1 normal, 2 occlusion (type 5),
    # 3 PBR parameters (type 2), 4 blend normal (type 21), then the rest. The PS4 shaders were seen
    # to bind by this position, not by the material's texture id (first in-game test: colours wrong
    # with the PC order), so ids and positions are made to agree.
    t21_id = by_type.get(21)
    rest = [i for i in range(len(texs)) if i not in (dif_id, nrm_id, t21_id)]
    order = [('pc', dif_id), ('pc', nrm_id), ('ao', None), ('par', None)] + \
            ([('pc', t21_id)] if t21_id is not None else []) + [('pc', i) for i in rest]
    new_id = {i: k for k, (kind, i) in enumerate(order) if kind == 'pc'}
    ao_id, par_id = 2, 3
    new_mats = []
    for slots in mats:
        types = {s[2]: s for s in slots}
        out = [(0, 0, 1, 1, 4, 4), (par_id, 0, 2, 25, 4, 4), (ao_id, 0, 5, 5, 4, 4), (1, 0, 3, 0, 4, 4)]
        if 21 in types: out.append((new_id[types[21][0]], 0, 21, 0, 4, 4))
        new_mats.append(out)

    # shader parameter blocks for the new shaders
    old_params = parse_params(S[0x10003])
    blend = None
    for blk in old_params:
        nm = {entry_name(e): e for e in blk}
        if 'fBlendRatio' in nm: blend = nm
    blocks = [[]]; sp_index = {'PBB-AN': 0, 'PBB-ACN': 0}
    if hair:
        sp_index[HAIR_SHADER] = len(blocks); blocks.append([param_entry('vASp', 2, [(0.25, 2.25)])])
    if skin:  # the PS4 skin block (same values in all 15 base costumes that use PBB-ANSss)
        sp_index[SKIN_SHADER] = len(blocks); blocks.append([param_entry('fTranslucency', 1, [0.83]), param_entry('fSssWidth', 1, [0.012])])
    if any(n == 'STD-Nb' for n in shader_of.values()):
        sp_index['PBB-ANbSss'] = len(blocks)
        ents = [blend['fBlendRatio'] if blend else param_entry('fBlendRatio', 1, [0.0]),
                param_entry('fTranslucency', 1, [0.83]), param_entry('fSssWidth', 1, [0.012])]
        ents.append(blend['fBW'] if blend and 'fBW' in blend else param_entry('fBW', 4, [(0.0,) * 4] * 4))
        blocks.append(ents)

    # LOD lists: rename, split hair out, drop the eye mesh
    dropped = {i for e in lod[0]['ents'] if e['name'] in DROP for i in e['idx']}
    new_shader = {}
    for blk_i, blk in enumerate(lod):
        ents_out = []; c1_out = 0
        for k, e in enumerate(blk['ents']):
            in_c1 = k < blk['c1']
            if e['name'] in DROP: continue
            idx = [i for i in e['idx'] if i not in dropped]
            if not idx: continue
            # Hair is split out of its entry in every block alike: entry k of the shadow block
            # pairs with entry k of the draw block (same submesh lists in both platforms' models).
            h = [i for i in idx if i in hair]; k_ = [i for i in idx if i in skin]; r = [i for i in idx if i not in hair and i not in skin]
            hair_name = 'HAIR' if e['name'] == 'STD-N' else e['name']
            groups = ([(e['name'], r)] if r else []) + ([(hair_name, h)] if h else []) + ([('SKIN' if e['name'] == 'STD-N' else e['name'], k_)] if k_ else [])
            for name, ix in groups:
                if name == 'HAIR': nn = HAIR_SHADER
                elif name == 'SKIN': nn = SKIN_SHADER
                else:
                    if name not in SHADER_MAP: raise ValueError('unknown PC shader ' + name)
                    nn = SHADER_MAP[name]
                ents_out.append(dict(name=nn, cloth=e['cloth'], unk=e['unk'], nun=e['nun'], idx=ix))
                if in_c1: c1_out += 1
                if blk_i == 0:
                    for i in ix: new_shader[i] = nn
        if blk['head'][1] == 1:  # shadow group: entry position << 8
            for k, e in enumerate(ents_out): e['unk'] = k << 8
        blk['ents'] = ents_out; blk['c2'] = len(ents_out) - c1_out; blk['c1'] = c1_out

    # submesh shader-parameter indices
    smb = S[0x10008]
    for i, (kind, o) in enumerate(sm):
        if kind != 'mesh': continue
        nn = new_shader.get(i, 'PBB-AN')
        struct.pack_into('<I', smb, o + 20, sp_index.get(nn, 0))
        struct.pack_into('<I', smb, o + 12, 1 if nn.startswith('PBAS') else 0)  # 0x10001 entry

    geo = ps4_geometry(S, new_shader); n_bufs = geo[3]
    report.append('buffers: ' + ', '.join('vb%d<-vb%d %s %s' % (k, v, s, g) for k, (v, s, g) in enumerate(geo[4])))
    for k, (t, b) in enumerate(subs):
        if t == 0x10004: subs[k][1] = geo[0]
        elif t == 0x10005: subs[k][1] = geo[1]
        elif t == 0x10007: subs[k][1] = geo[2]
    for k, (t, b) in enumerate(subs):
        if t == 0x10001: subs[k][1] = bytearray(build_attrs())
        elif t == 0x10002: subs[k][1] = bytearray(build_materials(new_mats))
        elif t == 0x10003: subs[k][1] = bytearray(build_params(blocks))
        elif t == 0x10009: subs[k][1] = bytearray(build_lod(lod))
    secs[gi] = g1mg_join(gh, subs)

    # G1MF totals (word n at byte 12 + 4n)
    f = secs[fi]
    put = lambda n, v: struct.pack_into('<I', f, 12 + 4 * n, v)
    put(4, 2)  # 0x10001 entries (build_attrs)
    for w in (10, 11, 12, 15): put(w, n_bufs)  # vertex buffers, layouts, layout refs, index buffers
    put(5, len(new_mats)); put(6, len(blocks)); put(7, sum(len(b) for b in blocks))
    put(8, sum(struct.unpack_from('<I', e, 4)[0] for b in blocks for e in b))
    put(9, sum(len(e) for b in blocks for e in b))
    put(19, sum(len(b['ents']) for b in lod)); put(20, sum(len(e['idx']) for b in lod for e in b['ents']))

    if 'HAIR' not in names:
        secs.append(bytearray(b'RIAH' + b'1100' + struct.pack('<II', 16, 0)))
    g1m_out = g1m_join(head, secs)

    # textures, in the PS4 order above, at the PS4 costume sizes. In stage the game makes the
    # player costume's textures at FIXED sizes per position (all 254 PS4 costume models with a
    # type-21 map: 2048/10, 2048/10, 1024/9, 2048/10, 1024x512/1, 1024/9 [, 2048/10]) and fills
    # them from the file: PC sizes (1024) left the 2048 albedo mostly empty -> the character was
    # discarded in stage (the costume viewer takes the file's sizes, so it looked fine there).
    # PS4 slot of each texture by role: 0-3 albedo/normal/occlusion/params, 4 type-21, then the
    # rest from slot 5 on (a model without a type-21 map must not put its extras in slot 4).
    slot_of = list(range(4)) + ([4] if t21_id is not None else []) + list(range(5, 5 + len(rest)))
    def fit(img, k):
        k = slot_of[k]
        if k >= len(PS4_SLOTS): return img, img.shape[1], img.shape[0], None
        w2, h2, m2 = PS4_SLOTS[k]
        if img.shape[1] != w2 or img.shape[0] != h2:
            img = np.asarray(Image.fromarray(img, 'RGBA').resize((w2, h2), Image.BICUBIC))
        return img, w2, h2, m2
    h, w = diffuse.shape[:2]
    par = np.dstack([np.clip(syn[..., 5:8], 0, 255).astype(np.uint8), np.full((h, w), 255, np.uint8)])
    ao = np.clip(syn[..., 4], 0, 255).astype(np.uint8)
    ao = np.dstack([ao, ao, ao, np.full((h, w), 255, np.uint8)])
    records = []; flags = []
    for k, (kind, i) in enumerate(order):
        t = texs[i] if kind == 'pc' else None
        if kind == 'ao': img, bc, srgb, f3 = ao, 'BC1', 0, 0
        elif kind == 'par': img, bc, srgb, f3 = par, 'BC1', 0, 0
        elif i == dif_id:
            alb = np.clip(syn[..., :3], 0, 255).astype(np.uint8)
            a = np.where(alpha_src < 48, alpha_src, 255).astype(np.uint8)  # keep hair cuts, else opaque
            img, bc, srgb, f3 = np.dstack([alb, a]), 'BC3', 1, 0
        else: img, bc, srgb, f3 = decode(t), t['bc'], 0, t['hdr'][3]
        if kind == 'pc' and i == nrm_id and max(img.shape[:2]) <= 1024:
            # the PC map's 4x4 block steps show as contour lines on shiny metal
            if img.shape[:2] != (1024, 1024): img = np.asarray(Image.fromarray(img, 'RGBA').resize((1024, 1024), Image.BICUBIC))
            xyz = nets.predict_normals(img)
            if FACE is not None and FACE.item in LINE_SMOOTH: xyz = line_smooth_boxes(xyz, LINE_SMOOTH[FACE.item])
            img = np.dstack([xyz, np.full(xyz.shape[:2], 255, np.uint8)])
            report.append('normal map: learned 2048')
        if i == t21_id and kind == 'pc':
            # Type-21 map: 1024x512, ONE level (PC: 512x256, 7 levels): 7 levels in the file made
            # mip objects past the game's array -> hang when the model was freed.
            if face is not None and face['t21'] is not None: img = face['t21']  # the PS4 twin's own face map
            if img.shape[1::-1] != T21_SIZE: img = np.asarray(Image.fromarray(img, 'RGBA').resize(T21_SIZE, Image.BICUBIC))
            w2, h2, m2 = T21_SIZE[0], T21_SIZE[1], 1
        else:
            img, w2, h2, m2 = fit(img, k)
            if GRAIN and FACE is not None and k in (0, 1, 3):  # the PS4 metal's fine grain; the PC maps are mirror-smooth
                import metal_grain
                mt = np.asarray(Image.fromarray(np.ascontiguousarray(par[..., 2])).resize((w2, h2), Image.BICUBIC))
                img = metal_grain.add(img, {0: ((0, 0), (1, 1), (2, 2)), 1: ((0, 3), (1, 4)), 3: ((0, 5), (1, 6))}[k], mt, metal_grain.tile(FACE), GRAIN * (.6 if k == 1 else 1))
            if face is not None and k < 4:  # albedo, normal, occlusion, params: PS4 face texels
                img = face_transplant.paste(face, k, np.ascontiguousarray(img))
            if m2 is None: m2 = t['mips'] if t else texs[dif_id]['mips']
        records.append(tex_record(w2, h2, m2, bc, encode(np.ascontiguousarray(img), bc + '_UNORM', m2, uniform=kind == 'par' or (kind == 'pc' and i == nrm_id)), flag3=f3, srgb=srgb))
        flags.append(3 if kind == 'pc' and i == nrm_id else 0)
        report.append('texture %d %s %dx%d/%d' % (k, bc, w2, h2, m2))
    xo = len(info['head']) + 4 * len(texs)  # global extra block follows the offset table
    extra = g1t[xo:xo + info['ex']]
    g1t_out = build_g1t(records, flags, extra)
    report.append('shaders: ' + ', '.join('%d:%s' % kv for kv in sorted(new_shader.items())))
    report.append('dropped (eye) submeshes: %s; hair: %s' % (sorted(dropped), sorted(hair)))
    return g1m_out, g1t_out, dict(albedo=np.dstack([syn[..., :3].clip(0, 255).astype(np.uint8)]), ao=ao, par=par)


def convert_file(src):
    with open(src, 'rb') as f: b = f.read()
    report = []
    if len(b) < 8: return b, ['empty: copied'], None
    try:
        parts = cont(b)
    except Exception:
        return b, ['not a container: copied'], None
    if len(parts) != 2 or parts[0][:4] != b'_M1G' or parts[1][:4] != b'GT1G':
        return b, ['not a model: copied'], None
    g1m, g1t, previews = convert_model(parts[0], parts[1], report)
    return pack([g1m, g1t]), report, previews
