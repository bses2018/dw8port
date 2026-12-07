"""Adds physics bone chains (DW8 "NUNO" type 0x30002, the engine's rope / tail / tassel cloth) to a
DW8 G1M (version 0036, NUNO version 0024): new bones in G1MS, their inverse-bind matrices in G1MM,
one NUNO record per chain and the G1MF header counts. The geometry side (a joint palette whose
joints carry physicsIndex = root bone, a MESH_LOD entry with clothID 2 / NUNID = chain index,
vertices in the root bone's rest space) is done by the mesh tool (redhare_build.py --tail-chain).

  python tools/g1m_chain.py <in.g1m> <out.g1m> <spec.json>

spec.json: {"chains": [{"parent": 27,                    # root bone (its world matrix drives the chain)
                        "points": [[x,y,z], ...],         # N+1 joint positions, model space, root first,
                                                          # last = the free tip (not a bone)
                        "end": -1,                        # -1 = free end; a bone index pins the tip
                        "radii": [[ry, rz], ...] | [ry, rz],  # per control point (unknown physics
                                                          # per-point pair; DW8 uses ~1-9)
                        "extra": [6],                     # trailing u32 list (COLL collider refs?)
                        "header_from": 0 | [64 bytes as 16 floats/ints]  # physics params, copied
                                                          # from an existing chain record
                       }]}
Writes <out.g1m> and <spec>.out.json ({"chains": [{"bones": [...], "g1mm": [...], "nunid": k}]}).

Formats (checked against DW8's own Red Hare, see STATUS.md "NUNO chain"):
  G1MS: u32 jointDataOffset, u32 0, u16 bones, u16 ids, u16 layer (= 1 + chains), u16 0, u16 ids[],
    u16 last non-physics bone, u16 per chain (bones - 1), pad to 16, then bones (48 B): f3 scale,
    i32 parent, f4 quaternion xyzw, f4 position; world = parent @ local (column vectors, [R | p]).
  G1MM (64 B, row-major, translation in the last row) = inverse(world)^T for body palettes; cloth
    palettes store inverse(inverse(root) @ bone)^T with the root bone itself as the identity.
  NUNO record (0x50 B header): u32 parent, u32 end (-1 free), u32 npoints, u32 nextra, 64 B
    physics params; then npoints x {u32 bone, 3 x u32 0, f32 segment length, f32, f32, f32 0};
    then nextra x u32.
  G1MF words: 4 and 34 total bones, 6 G1MM count, 26 chain count, 27 total extra u32s, 28 total
    control points.
"""
import json
import struct
import sys

import numpy as np


def sections(d):
    fs, hs, res, ns = struct.unpack_from('<IIII', d, 8)
    o = hs
    out = []
    for i in range(ns):
        sz = struct.unpack_from('<I', d, o + 8)[0]
        out.append([d[o:o + 4], bytearray(d[o:o + sz])])
        o += sz
    return d[:hs], out


def qmat(q):
    x, y, z, w = q
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                     [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                     [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def matq(R):
    """Rotation matrix -> quaternion (x, y, z, w)."""
    t = np.trace(R)
    if t > 0:
        s = np.sqrt(t + 1.0) * 2
        return np.array([(R[2, 1] - R[1, 2]) / s, (R[0, 2] - R[2, 0]) / s, (R[1, 0] - R[0, 1]) / s, 0.25 * s])
    i = int(np.argmax(np.diag(R)))
    j, k = (i + 1) % 3, (i + 2) % 3
    s = np.sqrt(1.0 + R[i, i] - R[j, j] - R[k, k]) * 2
    q = np.zeros(4)
    q[i] = 0.25 * s
    q[j] = (R[j, i] + R[i, j]) / s
    q[k] = (R[k, i] + R[i, k]) / s
    q[3] = (R[k, j] - R[j, k]) / s
    return q


def read_skeleton(g1ms):
    jdo, unk = struct.unpack_from('<II', g1ms, 12)
    jc, jic, layer, pad = struct.unpack_from('<HHHH', g1ms, 20)
    ids = list(struct.unpack_from('<%dH' % jic, g1ms, 28))
    # after the ids: u16 last non-physics bone, then one u16 per physics chain (bones - 1); `layer`
    # counts them (1 + chains). Checked on 10 DW8 models (reins, braids, tassels).
    groups = list(struct.unpack_from('<%dH' % layer, g1ms, 28 + 2 * jic))
    bones = []
    for i in range(jc):
        p = jdo + 48 * i
        sc = struct.unpack_from('<3f', g1ms, p)
        par = struct.unpack_from('<i', g1ms, p + 12)[0]
        q = struct.unpack_from('<4f', g1ms, p + 16)
        pos = struct.unpack_from('<4f', g1ms, p + 32)
        bones.append({'scale': sc, 'parent': par, 'q': q, 'pos': pos})
    return {'unk': unk, 'pad': pad, 'ids': ids, 'groups': groups, 'bones': bones}


def write_skeleton(magic, version, sk):
    ids, groups = sk['ids'], sk['groups']
    head = (struct.pack('<HHHH', len(sk['bones']), len(ids), len(groups), sk['pad'])
            + struct.pack('<%dH' % len(ids), *ids) + struct.pack('<%dH' % len(groups), *groups))
    jdo = 28 + len(head) - 8
    jdo = (jdo + 15) & ~15
    body = b''.join(struct.pack('<3fi4f4f', *b['scale'], b['parent'], *b['q'], *b['pos']) for b in sk['bones'])
    payload = struct.pack('<II', jdo, sk['unk']) + head
    payload += b'\0' * (jdo - 12 - len(payload))
    payload += body
    return magic + version + struct.pack('<I', 12 + len(payload)) + payload


def local(b):
    L = np.eye(4)
    L[:3, :3] = qmat(b['q']) @ np.diag(b['scale'])
    L[:3, 3] = b['pos'][:3]
    return L


def world(bones, i):
    b = bones[i]
    return local(b) if b['parent'] < 0 else world(bones, b['parent']) @ local(b)


def frame(x_dir):
    x = x_dir / np.linalg.norm(x_dir)
    ref = np.eye(3)[int(np.argmin(np.abs(x)))]  # the axis least aligned with the chain
    z = np.cross(x, ref)
    z /= np.linalg.norm(z)
    y = np.cross(z, x)
    return np.stack([x, y, z], 1)


def add_chains(d, spec):
    """The G1M bytes `d` with the chains of `spec` added: (new bytes, report)."""
    header, secs = sections(d)
    sec = {m: b for m, b in secs}
    g1mf, g1ms, g1mm, nuno = sec[b'FM1G'], sec[b'SM1G'], sec[b'MM1G'], sec[b'ONUN']
    sk = read_skeleton(g1ms)
    nbones0 = len(sk['bones'])
    mm_count = struct.unpack_from('<I', g1mm, 12)[0]
    mats = list(np.frombuffer(bytes(g1mm[16:16 + 64 * mm_count]), np.float32).reshape(mm_count, 4, 4))
    # NUNO: one 0x30002 subchunk expected
    nsub = struct.unpack_from('<I', nuno, 12)[0]
    p = 16
    records = []
    chunk_at = None
    for s in range(nsub):
        typ, sz, cnt = struct.unpack_from('<III', nuno, p)
        if typ == 0x30002:
            chunk_at = p
            r = p + 12
            for e in range(cnt):
                parent, end, npts, nextra = struct.unpack_from('<IIII', nuno, r)
                size = 0x50 + 32 * npts + 4 * nextra
                records.append(bytes(nuno[r:r + size]))
                r += size
            chunk_end = p + sz
        p += sz
    if chunk_at is None:
        sys.exit('no NUNO 0x30002 subchunk to extend (adding one is not implemented)')
    report = {'chains': []}
    new_records = []
    tot_pts = tot_extra = 0
    for ch in spec['chains']:
        root = int(ch['parent'])
        pts = np.array(ch['points'], np.float64)
        n = len(pts) - 1
        T_root = world(sk['bones'], root)
        bone_ids = []
        prev_T = T_root
        prev_idx = root
        for k in range(n):
            T = np.eye(4)
            T[:3, :3] = frame(pts[k + 1] - pts[k])
            T[:3, 3] = pts[k]
            L = np.linalg.inv(prev_T) @ T
            q = matq(L[:3, :3])
            idx = len(sk['bones'])
            sk['bones'].append({'scale': (1.0, 1.0, 1.0), 'parent': prev_idx, 'q': tuple(q), 'pos': tuple(L[:3, 3]) + (1.0,)})
            sk['ids'].append(idx)
            mats.append((np.linalg.inv(np.linalg.inv(T_root) @ T)).T.astype(np.float32))
            bone_ids.append(idx)
            prev_T, prev_idx = T, idx
        sk['groups'].append(n - 1)
        # extra joints skinned in the root's space (e.g. the hips next to a tail): inverse bind
        # relative to the root, for a joint palette entry alongside the chain
        extra_g1mm = {}
        for j in ch.get('extra_joints', []):
            mats.append((np.linalg.inv(np.linalg.inv(T_root) @ world(sk['bones'], int(j)))).T.astype(np.float32))
            extra_g1mm[int(j)] = len(mats) - 1
        g1mm_ids = list(range(len(mats) - n - len(extra_g1mm), len(mats) - len(extra_g1mm)))
        # physics header
        hf = ch.get('header_from', 0)
        if isinstance(hf, int):
            params = records[hf][0x10:0x50]
        else:
            params = struct.pack('<16I', *[struct.unpack('<I', struct.pack('<f', v))[0] if isinstance(v, float) else v for v in hf])
        extra = [int(x) for x in ch.get('extra', [])]
        end = int(ch.get('end', -1)) & 0xffffffff
        rec = struct.pack('<IIII', root, end, n, len(extra)) + params
        radii = ch.get('radii', [5.0, 5.0])
        for k in range(n):
            ry, rz = (radii[k] if isinstance(radii[0], (list, tuple)) else radii)
            seg = float(np.linalg.norm(pts[k + 1] - pts[k]))
            rec += struct.pack('<IIIIffff', bone_ids[k], 0, 0, 0, seg, float(ry), float(rz), 0.0)
        rec += struct.pack('<%dI' % len(extra), *extra)
        new_records.append(rec)
        tot_pts += n
        tot_extra += len(extra)
        report['chains'].append({'parent': root, 'bones': bone_ids, 'g1mm': g1mm_ids, 'nunid': len(records) + len(new_records) - 1,
                                 'extra_g1mm': extra_g1mm, 'root_identity_g1mm': next((i for i, m in enumerate(mats) if np.allclose(m, np.eye(4), atol=1e-6)), None),
                                 'segments': [float(np.linalg.norm(pts[k + 1] - pts[k])) for k in range(n)]})
        print(f'chain: root bone {root}, {n} bones {bone_ids[0]}..{bone_ids[-1]}, G1MM {g1mm_ids[0]}..{g1mm_ids[-1]}, NUNID {report["chains"][-1]["nunid"]}, '
              f'segments {[round(s, 1) for s in report["chains"][-1]["segments"]]}')
    # rebuild sections
    new_g1ms = write_skeleton(b'SM1G', bytes(g1ms[4:8]), sk)
    body = b''.join(m.astype(np.float32).tobytes() for m in mats)
    new_g1mm = b'MM1G' + bytes(g1mm[4:8]) + struct.pack('<II', 16 + len(body), len(mats)) + body
    typ, sz, cnt = struct.unpack_from('<III', nuno, chunk_at)
    added = b''.join(new_records)
    new_chunk = struct.pack('<III', typ, sz + len(added), cnt + len(new_records)) + bytes(nuno[chunk_at + 12:chunk_end]) + added
    new_nuno = bytearray(bytes(nuno[:chunk_at]) + new_chunk + bytes(nuno[chunk_end:]))
    struct.pack_into('<I', new_nuno, 8, len(new_nuno))
    f = list(struct.unpack_from('<%dI' % (len(g1mf) // 4), g1mf))
    nb = len(sk['bones'])
    assert f[4] == nbones0 and f[6] == mm_count, (f[4], f[6])
    f[4] = nb
    if f[34] == nbones0:
        f[34] = nb
    f[6] = len(mats)
    f[26] += len(new_records)
    f[27] += tot_extra
    f[28] += tot_pts
    new_g1mf = struct.pack('<%dI' % len(f), *f)
    out = bytearray(header)
    for m, b in secs:
        b = {b'FM1G': new_g1mf, b'SM1G': new_g1ms, b'MM1G': new_g1mm, b'ONUN': bytes(new_nuno)}.get(m, bytes(b))
        out += b
    struct.pack_into('<I', out, 8, len(out))
    print(f'bones {nbones0} -> {nb}, G1MM {mm_count} -> {len(mats)}, NUNO records {len(records)} -> {len(records) + len(new_records)}, '
          f'G1MS {len(g1ms)} -> {len(new_g1ms)} B, NUNO {len(nuno)} -> {len(new_nuno)} B')
    return bytes(out), report


def main():
    src, dst, spec_path = sys.argv[1:4]
    out, report = add_chains(open(src, 'rb').read(), json.load(open(spec_path)))
    open(dst, 'wb').write(out)
    json.dump(report, open(spec_path[:-5] + '.out.json', 'w'), indent=1)
    print(dst)


if __name__ == '__main__':
    main()
