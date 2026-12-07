"""Frees a horse's mesh tail from DW8's animations (imported models: WARRIORS OROCHI 4 and the like).

DW8's own horses draw their tail as strand hair: nothing of theirs is skinned to bones 28-30, and
DW8's animations pose bone 27 and its children for that hair only. A tail modelled on those bones,
as WO4's are, collapses into a stub and a thin line. Two fixes:

  rigid_tail()    the bones' palette entries point at the hips: the tail keeps its modelled shape
                  and follows the hips. No new parts, nothing that can upset the game.
  physics_tail()  the tail's mesh islands move to a submesh of their own, skinned to a new free
                  physics chain (NUNO 0x30002, the engine's rope, see g1m_chain.py) hanging from
                  the hips. Everything is appended: existing palettes keep their size and order
                  (changing them crashes at guest 0xb3e732), and the emptied body keeps its
                  vertices, only its tail triangles go.

Formats: STATUS.md "NUNO CHAIN FORMAT DECODED". Cloth vertices live in the root bone's rest space.
"""
import struct

import numpy as np

import g1m_chain

# Hips, then the tail's bones on the rig DW8 and WO4 share.
ROOT = 2
DOCK = 27
TAIL = (28, 29, 30)
# The engine's usual free-chain family (hair and coat chains on the hips use it). Field 9 is two
# u16 (2, 1); field 11 is the 1/60 step. No colliders: the tail hangs clear of the rump capsule.
PARAMS = [2.0, 1.0, 0.0, 8.0, 8.0, 8.0, 2.0, 1.0, 60.0, 0x00010002, 0.0, 1.0 / 60.0, 0.0, 1.0, 0.0, 0.0]
# Half widths the chain's points are simulated with, root to tip.
RADII = [[10.0, 8.0], [14.0, 10.0], [16.0, 12.0], [12.0, 8.0]]


def sections(g):
    first, = struct.unpack_from('<I', g, 12)
    count, = struct.unpack_from('<I', g, 20)
    out = []
    o = first
    for _ in range(count):
        size, = struct.unpack_from('<I', g, o + 8)
        out.append([g[o:o + 4][::-1].decode('latin1'), bytearray(g[o:o + size])])
        o += size
    return bytes(g[:first]), out


def join(head, secs):
    out = bytearray(head)
    for _, s in secs:
        out += s
    struct.pack_into('<I', out, 8, len(out))
    return bytes(out)


def first_block(g1mg):
    o = 16
    while struct.unpack_from('<I', g1mg, o)[0] >> 16 != 1:
        o += 4
    return o


class Geometry:
    """The G1MG blocks as lists of entries, for appending."""

    def __init__(self, g1mg):
        o = first_block(g1mg)
        self.head = bytearray(g1mg[:o])
        count, = struct.unpack_from('<I', g1mg, o - 4)
        self.blocks = []
        for _ in range(count):
            kind, size, entries = struct.unpack_from('<III', g1mg, o)
            self.blocks.append([kind, entries, bytes(g1mg[o + 12:o + size])])
            o += size
        self.vb = self._split(0x10004, self._vb_size)
        self.attrs = self._split(0x10005, self._attr_size)
        self.palettes = self._split(0x10006, lambda b, p: 4 + 12 * struct.unpack_from('<I', b, p)[0])
        self.ib = self._split(0x10007, self._ib_size)
        self.submeshes = self._split(0x10008, lambda b, p: 56)
        lod = self._block(0x10009)
        self.lods = []
        p = 0
        for _ in range(lod[1]):
            header = list(struct.unpack_from('<9I', lod[2], p))
            p += 36
            items = []
            for _ in range(header[3] + header[4]):
                n, = struct.unpack_from('<I', lod[2], p + 24)
                size = 28 + 4 * max(n, 1)
                items.append(bytes(lod[2][p:p + size]))
                p += size
            self.lods.append([header, items])

    def _block(self, kind):
        return next(b for b in self.blocks if b[0] == kind)

    def _split(self, kind, size_of):
        b = self._block(kind)
        out = []
        p = 0
        for _ in range(b[1]):
            n = size_of(b[2], p)
            out.append(b[2][p:p + n])
            p += n
        return out

    @staticmethod
    def _vb_size(b, p):
        stride, count = struct.unpack_from('<II', b, p + 4)
        return 16 + stride * count

    @staticmethod
    def _attr_size(b, p):
        buffers, = struct.unpack_from('<I', b, p)
        attrs, = struct.unpack_from('<I', b, p + 4 + 4 * buffers)
        return 8 + 4 * buffers + 8 * attrs

    @staticmethod
    def _ib_size(b, p):
        count, bits = struct.unpack_from('<II', b, p)
        return (12 + count * bits // 8 + 3) & ~3

    def palette(self, i):
        b = self.palettes[i]
        n, = struct.unpack_from('<I', b, 0)
        return [struct.unpack_from('<III', b, 4 + 12 * k) for k in range(n)]

    def layout(self, i):
        """Attribute block i: {semantic: (offset, data type)}."""
        b = self.attrs[i]
        buffers, = struct.unpack_from('<I', b, 0)
        attrs, = struct.unpack_from('<I', b, 4 + 4 * buffers)
        out = {}
        for k in range(attrs):
            _, offset, kind, _, semantic, layer = struct.unpack_from('<HHBBBB', b, 8 + 4 * buffers + 8 * k)
            if layer == 0:
                out[semantic] = (offset, kind)
        return out

    def build(self):
        for kind, entries in ((0x10004, self.vb), (0x10005, self.attrs), (0x10006, self.palettes),
                              (0x10007, self.ib), (0x10008, self.submeshes)):
            b = self._block(kind)
            b[1], b[2] = len(entries), b''.join(entries)
        lod = self._block(0x10009)
        body = bytearray()
        for header, items in self.lods:
            header[3] = len(items) - header[4]
            body += struct.pack('<9I', *header) + b''.join(items)
        lod[2] = bytes(body)
        out = bytearray(self.head)
        for kind, entries, payload in self.blocks:
            out += struct.pack('<III', kind, 12 + len(payload), entries) + payload
        struct.pack_into('<I', out, 8, len(out))
        return out


def body_submesh(geo):
    """(submesh index, its 14 words) of the one ordinary submesh skinned to the tail bones."""
    found = []
    for i, s in enumerate(geo.submeshes):
        words = struct.unpack('<14I', s)
        if words[0] == 21:
            raise SystemExit('strand-hair submeshes in the model: not handled')
        joints = [j for _, _, j in geo.palette(words[2])]
        if all(t in joints for t in TAIL):
            found.append((i, words))
    if len(found) != 1:
        raise SystemExit(f'expected one submesh on the tail bones, found {len(found)}')
    return found[0]


def tail_islands(tris, heavy, count):
    """Vertices of the mesh islands that touch the tail (weights on its bones)."""
    parent = np.arange(count)

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a
    for a, b, c in tris:
        ra = find(a)
        parent[find(b)] = ra
        parent[find(c)] = ra
    roots = np.array([find(i) for i in range(count)])
    touched = set(roots[heavy].tolist())
    return np.isin(roots, list(touched))


def physics_tail(g1m):
    head, secs = sections(g1m)
    sec = dict((n, s) for n, s in secs)
    geo = Geometry(sec['G1MG'])
    body_index, words = body_submesh(geo)
    attr_index, palette_index = words[1], words[2]
    vb_index, ib_index = words[1], words[7]
    if words[9] != 3 or words[10] != 0 or words[12] != 0:
        raise SystemExit('the body is expected as a triangle list at the start of its buffers')
    layout = geo.layout(attr_index)
    expected = {0: 2, 1: 2, 2: None, 3: 2, 6: 3}    # float3 position, weights, normal; float4 tangent
    for semantic, kind in expected.items():
        if semantic not in layout or (kind is not None and layout[semantic][1] != kind):
            raise SystemExit(f'body vertex layout not handled: {layout}')
    raw = geo.vb[vb_index]
    stride, count = struct.unpack_from('<II', raw, 4)
    verts = np.frombuffer(raw, np.uint8, stride * count, 16).reshape(count, stride).copy()

    def field(semantic, width):
        return np.frombuffer(verts[:, layout[semantic][0]:layout[semantic][0] + width].tobytes(), np.float32).reshape(count, width // 4)
    pos = field(0, 12).astype(np.float64)
    w3 = field(1, 12).astype(np.float64)
    weights = np.column_stack([w3, 1 - w3.sum(1)])
    indices = verts[:, layout[2][0]:layout[2][0] + 4].astype(np.int64) // 3
    palette = geo.palette(palette_index)
    joints = np.array([e[2] for e in palette])[indices]
    index_count, bits = struct.unpack_from('<II', geo.ib[ib_index], 0)
    if bits != 16 or index_count != words[13]:
        raise SystemExit('the body is expected to fill a 16-bit index buffer')
    tris = np.frombuffer(geo.ib[ib_index], np.uint16, index_count, 12).reshape(-1, 3)
    tail_joints = (DOCK, *TAIL)
    weighted = np.isin(joints, tail_joints) & (weights > 0)
    inside = tail_islands(tris, weighted.any(1), count)
    if inside.sum() > count // 2:
        raise SystemExit('the tail is joined to the body mesh: not handled')

    # The chain: bones 28, 29, 30, with 30's long reach split in two for a softer swing.
    skeleton = g1m_chain.read_skeleton(sec['G1MS'])['bones']
    world = {j: g1m_chain.world(skeleton, j) for j in (ROOT, *TAIL)}
    p0, p1, p2 = (world[j][:3, 3] for j in TAIL)
    direction = (p2 - p1) / np.linalg.norm(p2 - p1)
    tips = (pos[inside] - p2) @ direction
    reach = float(np.percentile(tips, 99.5))
    points = [p0, p1, p2, p2 + direction * reach / 2, p2 + direction * reach]
    others = sorted(set(joints[inside][weights[inside] > 0].tolist()) - {ROOT, *tail_joints})
    spec = {'chains': [{'parent': ROOT, 'points': [p.tolist() for p in points], 'end': -1, 'radii': RADII,
                        'extra': [], 'header_from': PARAMS, 'extra_joints': others}]}
    new_g1m, report = g1m_chain.add_chains(join(head, secs), spec)
    chain = report['chains'][0]
    head, secs = sections(new_g1m)
    sec = dict((n, s) for n, s in secs)
    identity = chain['root_identity_g1mm']
    if identity is None:
        raise SystemExit('no identity matrix in G1MM to root the chain on')

    # Palette: the root, the chain, any other joints in the same islands.
    entries = [(identity, ROOT, ROOT)]
    entries += [(m, ROOT, b) for m, b in zip(chain['g1mm'], chain['bones'])]
    extra_g1mm = {int(k): v for k, v in chain['extra_g1mm'].items()}
    entries += [(extra_g1mm[j], ROOT, j) for j in others]
    slot = {ROOT: 0, DOCK: 0, TAIL[0]: 1, TAIL[1]: 2}
    for i, j in enumerate(others):
        slot[j] = 5 + i
    split_at = reach / 2

    new_ids = np.nonzero(inside)[0]
    remap = -np.ones(count, np.int64)
    remap[new_ids] = np.arange(len(new_ids))
    out = verts[new_ids].copy()
    root_inv = np.linalg.inv(world[ROOT])
    rotation = root_inv[:3, :3]
    if not np.allclose(rotation @ rotation.T, np.eye(3), atol=1e-4):
        raise SystemExit('the root bone is scaled: not handled')

    def put(row, semantic, values):
        o = layout[semantic][0]
        row[o:o + 4 * len(values)] = np.frombuffer(np.array(values, np.float32).tobytes(), np.uint8)
    tangent_at = layout[6][0]
    for row, v in zip(out, new_ids):
        acc = {}
        along = float((pos[v] - p2) @ direction)
        share = float(np.clip((split_at + 8.0 - along) / 16.0, 0.0, 1.0))
        for j, w in zip(joints[v], weights[v]):
            if w <= 0:
                continue
            if j == TAIL[2]:
                acc[3] = acc.get(3, 0.0) + w * share
                acc[4] = acc.get(4, 0.0) + w * (1 - share)
            else:
                acc[slot[int(j)]] = acc.get(slot[int(j)], 0.0) + w
        top = sorted(((w, s) for s, w in acc.items() if w > 1e-4), reverse=True)[:4]
        total = sum(w for w, _ in top)
        top = [(w / total, s) for w, s in top] + [(0.0, 0)] * (4 - len(top))
        put(row, 1, [top[0][0], top[1][0], top[2][0]])
        o = layout[2][0]
        row[o:o + 4] = [s * 3 for _, s in top]
        put(row, 0, (rotation @ pos[v] + root_inv[:3, 3]).tolist())
        normal = np.frombuffer(row[layout[3][0]:layout[3][0] + 12].tobytes(), np.float32).astype(np.float64)
        put(row, 3, (rotation @ normal).tolist())
        tangent = np.frombuffer(row[tangent_at:tangent_at + 16].tobytes(), np.float32).astype(np.float64)
        put(row, 6, [*(rotation @ tangent[:3]).tolist(), float(tangent[3])])

    tail_tri = inside[tris].all(1)
    if (inside[tris].any(1) != tail_tri).any():
        raise SystemExit('a triangle crosses the tail split')
    new_tris = remap[tris[tail_tri]].astype(np.uint16)
    keep = tris[~tail_tri]

    def ib_entry(array, unknown):
        data = array.astype(np.uint16).tobytes()
        return struct.pack('<III', array.size, 16, unknown) + data + b'\0' * (-len(data) & 3)
    unknown, = struct.unpack_from('<I', geo.ib[ib_index], 8)
    geo = Geometry(sec['G1MG'])
    geo.ib[ib_index] = ib_entry(keep, unknown)
    new_vb = len(geo.vb)
    vb_head = struct.unpack_from('<4I', geo.vb[vb_index], 0)
    geo.vb.append(struct.pack('<4I', vb_head[0], stride, len(out), vb_head[3]) + out.tobytes())
    attr = bytearray(geo.attrs[attr_index])
    if struct.unpack_from('<I', attr, 0)[0] != 1:
        raise SystemExit('multi-stream vertices: not handled')
    struct.pack_into('<I', attr, 4, new_vb)
    new_attr = len(geo.attrs)
    geo.attrs.append(bytes(attr))
    new_palette = len(geo.palettes)
    geo.palettes.append(struct.pack('<I', len(entries)) + b''.join(struct.pack('<III', *e) for e in entries))
    new_ib = len(geo.ib)
    geo.ib.append(ib_entry(new_tris.ravel(), unknown))
    body = list(words)
    body[13] = keep.size
    geo.submeshes[body_index] = struct.pack('<14I', *body)
    tail = list(words)
    tail[1], tail[2], tail[7], tail[11], tail[13] = new_attr, new_palette, new_ib, len(out), new_tris.size
    new_submesh = len(geo.submeshes)
    geo.submeshes.append(struct.pack('<14I', *tail))
    for group, (header, items) in enumerate(geo.lods):
        name = next(it[:16] for it in items if struct.unpack_from('<I', it, 28)[0] == body_index)
        tag = new_submesh << 8 if group else 0
        items.append(name + struct.pack('<HHIII', 2, tag, chain['nunid'], 1, new_submesh))
        header[6] += len(chain['g1mm']) + len(others)    # the range counts the G1MM matrices
    g1mg = geo.build()

    g1mf = bytearray(sec['G1MF'])
    f = list(struct.unpack_from('<%dI' % (len(g1mf) // 4), g1mf))
    for word in (13, 14, 15, 16, 18, 19, 20):
        f[word] += 1
    f[17] += len(entries)
    f[22] += len(geo.lods)
    f[23] += len(geo.lods)
    g1mf = struct.pack('<%dI' % len(f), *f)
    secs = [[n, {'G1MG': g1mg, 'G1MF': g1mf}.get(n, s)] for n, s in secs]
    print(f'physics tail: {len(out)} vertices, {new_tris.size // 3} triangles, submesh {new_submesh}, palette '
          f'{new_palette} ({len(entries)} joints), chain {chain["bones"]}, reach {reach:.1f}, other joints {others}, '
          f'body triangles {tris.shape[0]} -> {keep.shape[0]}')
    return join(head, secs)


def rigid_tail(g1m):
    head, secs = sections(g1m)
    sec = dict((n, s) for n, s in secs)
    geo = Geometry(sec['G1MG'])
    _, words = body_submesh(geo)
    palette = geo.palette(words[2])
    root = next(e for e in palette if e[2] == ROOT)
    entries = [root if e[2] in (DOCK, *TAIL) else e for e in palette]
    geo.palettes[words[2]] = struct.pack('<I', len(entries)) + b''.join(struct.pack('<III', *e) for e in entries)
    g1mg = geo.build()
    print('rigid tail: the tail bones of the body palette now follow the hips')
    return join(head, [[n, g1mg if n == 'G1MG' else s] for n, s in secs])
