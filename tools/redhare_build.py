"""Red Hare swap, part 2: re-poses the DW3 Remastered Red Hare (redhare_extract.py's .npz) onto
DW8's Red Hare skeleton and writes it as DW8's body submesh in a gust_stuff export folder, ready
for g1m_import_meshes.py.

  python tools/redhare_build.py <dw3r_redhare.npz> <export folder (H_redhare)> [--keep-hair]

Re-posing: each mapped DW3R body bone gets a frame (origin = joint, axis 1 = towards the mapped
'aim' joint, axis 2 = the horse's lateral axis); a vertex moves with the linear blend of its bones'
frame-to-frame transforms (lengthwise scale = DW8 bone length / DW3R bone length). Bones without
a frame (physics chains of the mane / tail / fringe, saddle, reins, ears...) follow their nearest
mapped ancestor. Weights are renamed to the DW8 bones of the same mapping.
Output: 0.vb / 0.ib / 0.vgmap (DW8's 64-byte body format), submeshes 1-3 removed (DW8's tail-root
/ reins piece and the two cloth pieces: DW3R's model has its own), DW8's strand-hair submeshes
removed unless --keep-hair, palette 0 extended with the tail and rein bones.
"""
import glob
import json
import os
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'work',
                                'tools', 'thirdparty', 'gust_stuff'))
from lib_fmtibvb import read_fmt, read_vb, write_ib, write_vb  # noqa: E402

# DW3R body bone -> (DW8 bone, DW3R aim joint, DW8 aim joint); aim None = the parent's frame.
MAP = {
    'SK_Hips': ('bone_2', 'SK_Spine02', 'bone_12'),
    'SK_Spine01': ('bone_11', 'SK_Spine02', 'bone_12'),
    'SK_Spine02': ('bone_12', 'SK_Neck01', 'bone_14'),
    'SK_Neck01': ('bone_14', 'SK_Neck02', 'bone_15'),
    'SK_Neck02': ('bone_15', 'SK_Head', 'bone_16'),
    'SK_Head': ('bone_16', 'SK_F_Chin', 'bone_31'),
    'SK_F_Chin': ('bone_31', None, None),
    'SK_R_Ear': ('bone_41', None, None), 'SK_L_Ear': ('bone_40', None, None),
    'SK_ForeLock01': ('bone_32', None, None), 'SK_ForeLock02': ('bone_32', None, None),
    'SK_Mane01': ('bone_15', None, None), 'SK_Mane02': ('bone_15', None, None),
    'SK_Mane03': ('bone_14', None, None), 'SK_Mane04': ('bone_14', None, None),
    'SK_Tail01': ('bone_27', None, None), 'SK_Tail02': ('bone_27', None, None),
    'SK_Tail03': ('bone_27', None, None), 'SK_Tail04': ('bone_27', None, None),
    'SK_R_Reins': ('bone_39', None, None), 'SK_L_Reins': ('bone_38', None, None),
    'SK_Saddle': ('bone_12', None, None),
}
for side, dw8 in (('L', (17, 19, 21, 23, 25, 42)), ('R', (18, 20, 22, 24, 26, 43))):
    chain = ['Shoulder', 'Arm', 'ForeArm', 'Hand', 'Index01', 'Index02']
    for k, part in enumerate(chain):
        aim = (f'SK_{side}_{chain[k + 1]}', f'bone_{dw8[k + 1]}') if k + 1 < len(chain) else (None, None)
        MAP[f'SK_{side}_{part}'] = (f'bone_{dw8[k]}',) + aim
for side, dw8 in (('L', (3, 5, 7, 9, 44)), ('R', (4, 6, 8, 10, 45))):
    chain = ['UpLeg', 'Leg', 'Foot', 'Toe01', 'Toe02']
    for k, part in enumerate(chain):
        aim = (f'SK_{side}_{chain[k + 1]}', f'bone_{dw8[k + 1]}') if k + 1 < len(chain) else (None, None)
        MAP[f'SK_{side}_{part}'] = (f'bone_{dw8[k]}',) + aim
EXTRA_PALETTE = {'bone_27': 32, 'bone_38': 33, 'bone_39': 34}  # joint -> G1MM index (palette 1)
# Added to piece 1's palette (joint -> its G1MM matrix in palette 0) so the reins can blend into
# the spine / neck / head they hang from.
PART1_EXTRA = {'bone_11': 9, 'bone_12': 10, 'bone_14': 11, 'bone_15': 12, 'bone_16': 13}
INHERIT = {'SK_Tail02': 'SK_Tail01', 'SK_Tail03': 'SK_Tail01', 'SK_Tail04': 'SK_Tail01',
           'SK_Mane01': 'SK_Neck02', 'SK_Mane02': 'SK_Neck02', 'SK_Mane03': 'SK_Neck01', 'SK_Mane04': 'SK_Neck01',
           'SK_ForeLock02': 'SK_ForeLock01'}
# --tail-chain N: the tail becomes a DW8 physics bone chain (NUNO 0x30002, the engine's rope cloth,
# the same system as DW8's reins): N new bones hang from bone_27 along the baked centre line, the
# tail vertices are skinned to them in bone_27's rest space (how DW8 stores cloth pieces) and the
# tail submesh gets its own joint palette (physicsIndex 27) and a MESH_LOD entry clothID 2 /
# NUNID 2. The bones / matrices / NUNO record themselves are added to the G1M by
# tools/g1m_chain.py from the chain_spec.json written here; run it on swap.g1m BEFORE
# g1m_import_meshes.py. Needs --base-g1m (the unpatched model) for the bone count and bone_27's
# rest frame. Indices are deterministic: bones = count.., G1MM = count.. then the hips' matrix.
TAIL_ROOT, HIPS = 27, 2
# Opt-in (--rein-palette): growing palette 1 shifts the cloth palettes 2 / 3 behind it; the game
# crashed later at 0xb3e732 (a cloth object of the model never created: [r14+0x190] null).


def frame(o, aim):
    e1 = aim - o
    length = np.linalg.norm(e1)
    e1 = e1 / length
    lat = np.array([1.0, 0.0, 0.0])
    e2 = lat - e1 * (lat @ e1)
    e2 /= np.linalg.norm(e2)
    return np.stack([e1, e2, np.cross(e1, e2)], 1), length


def main():
    npz, folder = sys.argv[1], sys.argv[2]
    keep_hair = '--keep-hair' in sys.argv
    # --extend-palette: tail / reins on their own bones (palette 0 grows past 32: untested);
    # default: they ride on the hips / spine bones and the model's structure stays as DW8's.
    extend = '--extend-palette' in sys.argv
    # Weights only (the geometry still follows the tail / rein joints' positions).
    weight_bone = {} if extend else {'bone_27': 'bone_2', 'bone_38': 'bone_12', 'bone_39': 'bone_12'}
    d = np.load(npz)
    b3 = {n: p * 100.0 for n, p in zip(d['dw3r_bone_names'], d['dw3r_bone_pos'])}  # m -> cm
    parent3 = dict(zip(d['dw3r_bone_names'], d['dw3r_bone_parent']))
    b8 = dict(zip(d['dw8_bone_names'], d['dw8_bone_pos']))
    width = 48.156 / 45.27  # body half-width DW8 / DW3R

    # Per mapped DW3R bone: the affine transform DW3R rest -> DW8 rest (Blender space, cm).
    xf = {}
    for name in MAP:
        if name not in b3:
            continue
        dw8, aim3, aim8 = MAP[name]
        src = name
        while MAP.get(src, (None, None))[1] is None:  # leaf: the parent's frame, own origin
            src = parent3[src]
        R3, l3 = frame(b3[src], b3[MAP[src][1]])
        R8, l8 = frame(b8[MAP[src][0]], b8[MAP[src][2]])
        A = R8 @ np.diag([l8 / l3, width, width]) @ R3.T
        xf[name] = (A, b3[name], b8[dw8], R8 @ R3.T)

    # --chain-inherit: DW3R sub-joints of one DW8 bone (tail 02-04, mane, forelock 02) keep their
    # parent's transform. With their own origin each one pulled its strands onto the single DW8
    # joint (SK_Tail02's strands 27 units forward, Mane04's 54 units up the neck): a compressed
    # tail and a mane bunched on the upper neck.
    if '--chain-inherit' in sys.argv:
        for leaf, src in INHERIT.items():
            if leaf in xf and src in xf:
                xf[leaf] = xf[src]

    def mapped(bone):
        while bone and bone not in xf:
            bone = parent3.get(bone, '')
        return bone or 'SK_Hips'

    groups = list(d['group_names'])
    gmap = [mapped(g) for g in groups]
    pos3 = d['pos'] * 100.0
    nrm3, tan3 = d['nrm'].copy(), d['tan'].copy()
    W, Bi = d['weights'], d['bones']

    # DW3R's tail rests straight out backwards (its physics lets it fall in game); DW8 only swings
    # one tail bone, so bake a hang: rotate about the tail root, more towards the tip.
    tail_groups = np.array([gmap[g].startswith('SK_Tail') for g in range(len(groups))] + [False])
    tw = np.zeros(len(pos3), np.float32)
    for k in range(4):
        tw += np.where(tail_groups[Bi[:, k]], W[:, k], 0.0)
    # Bend along a curve (a single pivot fanned the dock's upper layers into a 'mohawk'): the tail's
    # centre line leaves the dock nearly level and turns down to almost vertical; each vertex keeps
    # its offset from that line (along the line's normal), blended in by the tail weight.
    root = b3['SK_Tail01']
    rel = pos3 - root
    theta = lambda t: np.radians(10.0 + 75.0 * np.clip(t / 60.0, 0.0, 1.0))
    s_all = np.clip(rel[:, 1], 0.0, None)
    grid = np.linspace(0.0, max(1.0, float(s_all.max())), 2048)
    th = theta(grid)
    step = np.diff(grid, prepend=0.0)
    cy, cz = np.cumsum(np.cos(th) * step), np.cumsum(-np.sin(th) * step)  # centre line (y, z)
    ang = np.interp(s_all, grid, th)
    py, pz = np.interp(s_all, grid, cy), np.interp(s_all, grid, cz)
    before = np.minimum(rel[:, 1], 0.0)  # in front of the root: straight on along the first angle
    c, s = np.cos(ang), np.sin(ang)
    bent_y = py + before * np.cos(th[0]) + rel[:, 2] * s
    bent_z = pz - before * np.sin(th[0]) + rel[:, 2] * c
    pos3 = pos3.copy()
    pos3[:, 1] = root[1] + rel[:, 1] * (1 - tw) + bent_y * tw
    pos3[:, 2] = root[2] + rel[:, 2] * (1 - tw) + bent_z * tw
    c, s = np.cos(ang * tw), np.sin(ang * tw)
    for v in (nrm3, tan3):
        y, z = v[:, 1].copy(), v[:, 2].copy()
        v[:, 1], v[:, 2] = c * y + s * z, -s * y + c * z
    print(f'tail: {int((tw > 0).sum())} vertices bent along a curve')
    chain = None
    if '--tail-chain' in sys.argv:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        from g1m_chain import sections as g1m_sections, read_skeleton, world as bone_world
        import struct
        n_chain = int(sys.argv[sys.argv.index('--tail-chain') + 1])
        base = sys.argv[sys.argv.index('--base-g1m') + 1] if '--base-g1m' in sys.argv else os.path.join(folder, '..', 'swap.g1m')
        g1m_bytes = open(base, 'rb').read()
        secs = {m: b for m, b in g1m_sections(g1m_bytes)[1]}
        sk = read_skeleton(secs[b'SM1G'])
        mm_count = struct.unpack_from('<I', secs[b'MM1G'], 12)[0]
        mats = np.frombuffer(bytes(secs[b'MM1G'][16:16 + 64 * mm_count]), np.float32).reshape(mm_count, 4, 4)
        ident = [i for i in range(mm_count) if np.allclose(mats[i], np.eye(4), atol=1e-6)]
        assert ident, 'no identity matrix in G1MM for the chain root joint'
        T_root = bone_world(sk['bones'], TAIL_ROOT)
        # chain joints along the bent centre line (DW3R space), then DW3R -> DW8 like the vertices
        tail_len = float(np.percentile(s_all[tw > 0.5], 99.5))
        s_k = np.linspace(0.0, tail_len, n_chain + 1)
        P3 = np.stack([np.full(n_chain + 1, root[0]), root[1] + np.interp(s_k, grid, cy), root[2] + np.interp(s_k, grid, cz)], 1)
        A, o3, o8, _ = xf['SK_Tail01']
        P8 = (P3 - o3) @ A.T + o8
        Pn = np.stack([P8[:, 0], P8[:, 2], -P8[:, 1]], 1)
        nb = len(sk['bones'])
        chain = {'N': n_chain, 'seg': tail_len / n_chain, 'bones': [f'bone_{nb + k}' for k in range(n_chain)],
                 'bone_ids': [nb + k for k in range(n_chain)], 'g1mm': [mm_count + k for k in range(n_chain)],
                 'hips_g1mm': mm_count + n_chain, 'ident': ident[0], 'M_root': np.linalg.inv(T_root).T,
                 'nunid': struct.unpack_from('<I', secs[b'ONUN'], 24)[0]}  # existing 0x30002 records
        params = sys.argv[sys.argv.index('--chain-params') + 1] if '--chain-params' in sys.argv else None
        spec = {'chains': [{'parent': TAIL_ROOT, 'points': Pn.tolist(), 'end': -1, 'extra': [], 'extra_joints': [HIPS],
                            'header_from': 0 if params is None else [float(x) for x in params.split(',')],
                            'radii': [float(sys.argv[sys.argv.index('--chain-radius') + 1])] * 2 if '--chain-radius' in sys.argv else [5.0, 5.0]}]}
        spec_path = os.path.join(folder, '..', 'chain_spec.json')
        json.dump(spec, open(spec_path, 'w'), indent=1)
        print(f'tail chain: {n_chain} bones {chain["bone_ids"][0]}..{chain["bone_ids"][-1]} (G1MM {chain["g1mm"][0]}.., hips {chain["hips_g1mm"]}, '
              f'root identity {chain["ident"]}, NUNID {chain["nunid"]}), length {tail_len:.1f} (DW3R units), points (native) '
              f'{np.round(Pn[0], 1)} .. {np.round(Pn[-1], 1)} -> {spec_path}')
    pos8 = np.zeros_like(pos3)
    nrm8 = np.zeros_like(nrm3)
    tan8 = np.zeros((len(pos3), 3), np.float32)
    dw8_bone = np.empty(Bi.shape, object)
    for k in range(4):
        valid = Bi[:, k] >= 0
        for gi in np.unique(Bi[valid, k]):
            sel = valid & (Bi[:, k] == gi)
            A, o3, o8, R = xf[gmap[gi]]
            w = W[sel, k:k + 1]
            pos8[sel] += w * ((pos3[sel] - o3) @ A.T + o8)
            nrm8[sel] += w * (nrm3[sel] @ R.T)
            tan8[sel] += w * (tan3[sel, :3] @ R.T)
            dw8_bone[sel, k] = MAP[gmap[gi]][0]
    nrm8 /= np.linalg.norm(nrm8, axis=1, keepdims=True) + 1e-9
    tan8 /= np.linalg.norm(tan8, axis=1, keepdims=True) + 1e-9
    # --pin-source-reins: DW3R's rein strap kept as a fixed strap over the neck (its hand end rests
    # at the withers): the rein bones folded to the spine in every piece, so the strap never
    # splits; DW8's own reins (cloth pieces) go to the hand.
    if '--pin-source-reins' in sys.argv:
        for k in range(4):
            dw8_bone[np.isin(dw8_bone[:, k].astype(str), ['bone_38', 'bone_39']), k] = 'bone_12'

    # Blender (x, y, z) -> DW8 native (x, z, -y).
    to_native = lambda v: np.stack([v[:, 0], v[:, 2], -v[:, 1]], 1)
    pos_n, nrm_n, tan_n = to_native(pos8), to_native(nrm8), to_native(tan8)

    vgmap = json.load(open(os.path.join(folder, '0.vgmap')))
    if extend:
        for j, bone in enumerate(EXTRA_PALETTE):
            vgmap[bone] = 3 * (len(vgmap))
    # Two submeshes, each under 32768 vertices (48.7k in one buffer exploded in game: indices
    # past 32767 are likely read as signed): 1 = DW3R's tail and reins on DW8's tail-root / reins
    # piece, whose palette is exactly bone_2 / bone_27 / bone_38 / bone_39 (so the tail swings with
    # the tail bone again); 0 = everything else on palette 0 (tail / reins bones folded away).
    part1_bones = {'bone_27', 'bone_38', 'bone_39'}
    score = np.zeros(len(pos3), np.float32)
    for k in range(4):
        has = np.array([b in part1_bones for b in dw8_bone[:, k]])
        score += np.where(has, W[:, k], 0.0)
    tris = d['tris']
    # DW3R draws its mane / tail / fringe cards two-sided; DW8 culls back faces: triangles whose
    # texture is cut out (alpha < 250 at the triangle's centre in the colour map, --alb <png>)
    # get a reversed copy (same vertices: 16-bit indices, the shared buffer stays < 65536).
    if '--alb' in sys.argv:
        from PIL import Image
        alpha = np.asarray(Image.open(sys.argv[sys.argv.index('--alb') + 1]).convert('RGBA'))[..., 3]
        h, w = alpha.shape
        c = d['uv'][tris].mean(1)
        px = np.clip((np.mod(c[:, 0], 1.0) * w).astype(int), 0, w - 1)
        py = np.clip((np.mod(c[:, 1], 1.0) * h).astype(int), 0, h - 1)
        cards = alpha[py, px] < 250
        tris = np.concatenate([tris, tris[cards][:, ::-1]])
        print(f'two-sided cards: {int(cards.sum())} triangles doubled')
    # Reins: a triangle touching the rein bones at all goes to piece 1 (whose palette gets the
    # spine / neck / head bones, PART1_EXTRA), so a rein is skinned the same from bit to hand. With
    # the 0.5 split the blended middle sat in piece 0 with the rein bones folded to the spine and
    # stayed at rest while the hand end followed DW8's rein bones: a gap in the reins in game.
    rein = np.zeros(len(pos3), np.float32)
    for k in range(4):
        has = np.array([b in ('bone_38', 'bone_39') for b in dw8_bone[:, k]])
        rein += np.where(has, W[:, k], 0.0)
    rein_palette = '--rein-palette' in sys.argv
    tri1 = (score[tris].max(1) > 0.5) | ((rein[tris].max(1) > 0) if rein_palette else False)
    # --drop-source-reins: DW3R's rein strap (SK_*_Reins + its physics chains C004 / C005) left
    # out; DW8's own reins (cloth pieces 2 / 3, animated to the rider's hand) stay, retextured
    # into DW3R's atlas (--remap-kept-reins).
    if '--drop-source-reins' in sys.argv:
        gnames = [str(x) for x in d['group_names']]
        src = np.zeros(len(pos3), bool)
        for k in range(4):
            src |= np.array([b >= 0 and (gnames[b].startswith(('C004_', 'C005_')) or gnames[b].endswith('_Reins'))
                             for b in Bi[:, k]]) & (W[:, k] > 0)
        keep = ~src[tris].any(1)
        print(f'source reins dropped: {int((~keep).sum())} triangles')
        tris, tri1 = tris[keep], tri1[keep]
    fmt = read_fmt(os.path.join(folder, '0.fmt'))
    # DW8's TANGENT runs along -V (its own Red Hare: 6029 of 6083 triangles) with
    # cross(normal, tangent) * w along -U; Blender's tangent runs along +U with
    # cross(normal, tangent) * w along -V. So DW8's tangent = Blender's cross(n, t) * w, same w
    # (the wrong frame lit the normal map sideways: dark blotches on the coat).
    w_sign = d['tan'][:, 3:4]
    t8 = np.cross(nrm_n, tan_n) * w_sign
    t8 /= np.linalg.norm(t8, axis=1, keepdims=True) + 1e-9
    tangent = np.concatenate([t8, w_sign], 1)
    parts = (('0', ~tri1), ('1', tri1))
    if '--no-tail' in sys.argv:  # test: the body alone (the tail piece keeps DW8's data, drawn degenerate)
        parts = parts[:1]
    for sub, mask in parts:
        t = tris[mask]
        verts, inv = np.unique(t.ravel(), return_inverse=True)
        vgmap = json.load(open(os.path.join(folder, f'{sub}.vgmap')))
        if sub == '0' and extend:
            for bone in EXTRA_PALETTE:
                vgmap[bone] = 3 * len(vgmap)
        if sub == '1' and rein_palette:
            for bone in PART1_EXTRA:
                vgmap.setdefault(bone, 3 * len(vgmap))
        fold = {} if sub == '1' or extend else weight_bone
        idx = np.zeros((len(verts), 4), np.int64)
        lost = 0.0
        if sub == '1' and chain is not None:
            # Physics tail: palette slots 0 = bone_27 (root, rest space), 1 = hips, 2.. = chain
            # bones. A vertex's tail weight (tw) is spread over the chain by its distance along
            # the DW3R tail (two bones, linear, like DW8's reins); the dock in front of the root
            # blends root -> first chain bone over 10 units; the rest of the weight stays on the
            # hips so the seam to the body piece holds.
            N, seg = chain['N'], chain['seg']
            vgmap = {'bone_27': 0, 'bone_2': 3}
            for k, b in enumerate(chain['bones']):
                vgmap[b] = 3 * (2 + k)
            ry, t = rel[verts, 1], tw[verts]
            wts4 = np.zeros((len(verts), 4), np.float32)
            for j in range(len(verts)):
                w = {1: 1.0 - t[j]}
                if ry[j] < 0:
                    f = float(np.clip(1.0 + ry[j] / 10.0, 0.0, 1.0))
                    w[0] = (1 - f) * t[j]
                    w[2] = f * t[j]
                else:
                    k = min(int(ry[j] / seg), N - 1)
                    f = 0.0 if k == N - 1 else ry[j] / seg - k
                    w[2 + k] = (1 - f) * t[j]
                    if f > 0:
                        w[3 + k] = f * t[j]
                items = sorted(((wt, s) for s, wt in w.items() if wt > 1e-6), reverse=True)[:4]
                tot = sum(wt for wt, s in items)
                for c, (wt, s) in enumerate(items):
                    idx[j, c], wts4[j, c] = 3 * s, wt / tot
            M = chain['M_root']
            P = np.c_[pos_n[verts], np.ones(len(verts))] @ M
            data = {'POSITION': P[:, :3], 'BLENDWEIGHT': wts4[:, :3], 'BLENDINDICES': idx,
                    'NORMAL': nrm_n[verts] @ M[:3, :3], 'TEXCOORD': d['uv'][verts],
                    'TANGENT': np.c_[tangent[verts, :3] @ M[:3, :3], tangent[verts, 3:]]}
            print(f'tail chain skinning: {len(verts)} vertices, hips weight {float(wts4[:, 0][idx[:, 0] == 3].sum()):.0f}, '
                  f'bone_27-space bounds {np.round(P[:, :3].min(0), 1)} .. {np.round(P[:, :3].max(0), 1)}')
        else:
            for k in range(4):
                for j, v in enumerate(verts):
                    if Bi[v, k] < 0:
                        continue
                    name = dw8_bone[v, k]
                    if sub == '1' and name not in vgmap:
                        lost += W[v, k]
                    name = fold.get(name, name) if sub == '0' else (name if name in vgmap else 'bone_2')
                    # DW8's animations swing the tail bone up and back (its own tail was strand hair
                    # that physics let fall): a rigid tail on it stuck out. --tail-swing keeps it.
                    if name == 'bone_27' and '--tail-swing' not in sys.argv:
                        name = 'bone_2'
                    idx[j, k] = vgmap[name]
            wts = W[verts, :3]
            if '--rigid' in sys.argv:  # test: every vertex on the hips bone only (palette slot 0)
                idx = np.zeros_like(idx)
                wts = np.tile(np.array([[1.0, 0.0, 0.0]], np.float32), (len(verts), 1))
            data = {'POSITION': pos_n[verts], 'BLENDWEIGHT': wts, 'BLENDINDICES': idx,
                    'NORMAL': nrm_n[verts], 'TEXCOORD': d['uv'][verts], 'TANGENT': tangent[verts]}
        vb = read_vb(os.path.join(folder, f'{sub}.vb'), fmt)
        for e in vb:
            e['Buffer'] = data[e['SemanticName']].tolist()
        write_vb(vb, os.path.join(folder, f'{sub}.vb'), fmt)
        write_ib(inv.reshape(-1, 3).tolist(), os.path.join(folder, f'{sub}.ib'), fmt)
        json.dump(vgmap, open(os.path.join(folder, f'{sub}.vgmap'), 'w'), indent=4)
        print(f'submesh {sub}: {len(verts)} vertices, {len(t)} triangles'
              + (f', weight moved to the hips (bones not in the palette): {lost:.1f}' if sub == '1' else ''))
    # Hidden DW8 pieces (the cloth pieces 2 / 3 must stay: without them the game's setup crashed at
    # 0xba4840; with an index count of 0 it drew garbage planes): they keep their triangles but all
    # their vertices sit at one point inside the body (the hips), so they draw nothing visible.
    hidden = () if '--keep-dw8-parts' in sys.argv else (('1', '2', '3') if '--no-tail' in sys.argv else ('2', '3'))
    hips = np.array([b8['bone_2'][0], b8['bone_2'][2], -b8['bone_2'][1]], np.float32)  # native axes
    for sub in hidden:
        for name in (f'{sub}.vb', f'{sub}_transformed.vb'):
            path = os.path.join(folder, name)
            fmt_path = path[:-3] + '.fmt'
            if not (os.path.exists(path) and os.path.exists(fmt_path)):
                continue
            sfmt = read_fmt(fmt_path)
            svb = read_vb(path, sfmt)
            for e in svb:
                if e['SemanticName'] == 'POSITION':
                    e['Buffer'] = [list(hips) + list(x[3:]) for x in e['Buffer']]
            write_vb(svb, path, sfmt)

    # --remap-kept-reins: DW8's rein pieces sample DW8's old texture layout (strap strip
    # u .767-.789 / v .654-.997, chain links in the metal box u .27-.6 / v 0-.29); their UVs moved
    # onto DW3R's atlas: the strap onto DW3R's rein strap (u .005-.374 / v .678-.713, rotated), the
    # links onto its dark-metal bit ring (u .148-.204 / v .514-.570).
    if '--remap-kept-reins' in sys.argv:
        def remap(uv):
            uv = np.array(uv, np.float64)
            strap = uv[:, 0] > 0.7
            u, v = uv[:, 0].copy(), uv[:, 1].copy()
            uv[strap, 0] = 0.005 + (v[strap] - 0.654) / (0.997 - 0.654) * (0.374 - 0.005)
            uv[strap, 1] = 0.6777 + (u[strap] - 0.767) / (0.789 - 0.767) * (0.7129 - 0.6777)
            uv[~strap, 0] = 0.148 + (u[~strap] - 0.27) / (0.6 - 0.27) * (0.204 - 0.148)
            uv[~strap, 1] = 0.514 + (v[~strap] - 0.0) / (0.29 - 0.0) * (0.570 - 0.514)
            return uv.tolist()
        for sub in ('2', '3'):
            for name in (f'{sub}.vb', f'{sub}_transformed.vb'):
                path = os.path.join(folder, name)
                sfmt = read_fmt(path[:-3] + '.fmt')
                svb = read_vb(path, sfmt)
                for e in svb:
                    if e['SemanticName'] == 'TEXCOORD':
                        e['Buffer'] = remap(e['Buffer'])
                write_vb(svb, path, sfmt)
        print('kept DW8 reins: UVs moved onto DW3R strap / bit ring')

    meta_path = os.path.join(folder, 'mesh_metadata.json')
    meta = json.load(open(meta_path))
    pal = [s for s in meta['sections'] if s['type'] == 'JOINT_PALETTES'][0]['data'][0]
    for bone, g1mm in (EXTRA_PALETTE.items() if extend else ()):
        pal['joints'].append({'id_referenceonly': len(pal['joints']),
                              'vgmap_id_referenceonly': 3 * len(pal['joints']), 'G1MMIndex': g1mm,
                              'physicsIndex': 0, 'jointIndex': int(bone.split('_')[1]),
                              '0x80000000_flag': 'False'})
    pal['joint_count'] = len(pal['joints'])
    pal1 = [s for s in meta['sections'] if s['type'] == 'JOINT_PALETTES'][0]['data'][1]
    have = {j['jointIndex'] for j in pal1['joints']}
    for bone, g1mm in (PART1_EXTRA.items() if rein_palette else ()):
        if int(bone.split('_')[1]) not in have:
            pal1['joints'].append({'id_referenceonly': len(pal1['joints']),
                                   'vgmap_id_referenceonly': 3 * len(pal1['joints']), 'G1MMIndex': g1mm,
                                   'physicsIndex': 0, 'jointIndex': int(bone.split('_')[1]),
                                   '0x80000000_flag': 'False'})
    pal1['joint_count'] = len(pal1['joints'])
    if chain is not None:
        # New palette after DW8's four (never resize / reorder the ones before the cloth palettes:
        # 0xb3e732 crash). Same shape as DW8's rein palettes: root joint with the identity matrix,
        # physicsIndex = the root bone (the space the vertices are stored in), chain bones with
        # their inverse bind relative to the root; plus the hips for the dock vertices.
        pals = [s for s in meta['sections'] if s['type'] == 'JOINT_PALETTES'][0]
        joints = []
        for bone, g1mm in [(TAIL_ROOT, chain['ident']), (HIPS, chain['hips_g1mm'])] + list(zip(chain['bone_ids'], chain['g1mm'])):
            joints.append({'id_referenceonly': len(joints), 'vgmap_id_referenceonly': 3 * len(joints), 'G1MMIndex': g1mm,
                           'physicsIndex': TAIL_ROOT, 'jointIndex': bone, '0x80000000_flag': 'False'})
        pals['data'].append({'id_referenceonly': len(pals['data']), 'joint_count': len(joints), 'joints': joints})
        pals['count'] = len(pals['data'])
        subs = [s for s in meta['sections'] if s['type'] == 'SUBMESH'][0]
        subs['data'][1]['bonePaletteIndex'] = len(pals['data']) - 1
        lod = [s for s in meta['sections'] if s['type'] == 'MESH_LOD'][0]
        for blk in lod['data']:
            e = [x for x in blk['lod'] if 1 in x['indices']][0]
            e['indices'] = [i for i in e['indices'] if i != 1]
            e['indexCount'] = len(e['indices'])
            unk = max(x['unknown'] for x in blk['lod'])
            blk['lod'].append({'id_referenceonly': len(blk['lod']), 'name': e['name'], 'clothID': 2, 'unknown': unk + 256 if unk else 0,
                               'NUNID': chain['nunid'], 'indexCount': 1, 'indices': [1]})
            blk['submeshCount1'] += 1
        print(f'metadata: palette {len(pals["data"]) - 1} ({len(joints)} joints) for submesh 1, MESH_LOD clothID 2 / NUNID {chain["nunid"]}')
    # DW8's own strand mane / tail (the HAIR section, 4 groups) cannot be removed (the game's part
    # list needs the groups: removing them crashed at 0xba4840): their strands get zero width.
    if not keep_hair:
        for blk in [s for s in meta['sections'] if s['type'] == 'SHADER_PARAMS'][0]['data']:
            for p in blk['shader_block']:
                # zero width alone left thin strands, width + density still a faint trace
                # (zero radius / deviation as well: the game crashed later at 0xb3e732, a hair
                # object flagged active but missing; width + density + transparent colours only)
                if p['name'] in ('fWidth', 'fDensity'):
                    p['buffer'] = [0.0]
                elif p['name'] in ('vRootColor', 'vTipColor', 'vSpecColor'):
                    p['buffer'] = [[0.0, 0.0, 0.0, 0.0]]
    if not keep_hair and '--drop-hair' in sys.argv:
        sub = [s for s in meta['sections'] if s['type'] == 'SUBMESH'][0]
        sub['hair_entries'] = []
    json.dump(meta, open(meta_path, 'w'), indent=4)
    print(f'body: {len(pos_n)} vertices, {len(d["tris"])} triangles; bounds {pos_n.min(0)} .. {pos_n.max(0)}')


if __name__ == '__main__':
    main()
