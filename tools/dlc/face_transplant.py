# SPDX-License-Identifier: GPL-2.0-or-later
"""Face transplant for converted DLC costumes: the face (head mesh + eyes) of a DLC costume is its
officer's base face, so its maps are taken from that officer's PS4 base costume instead of being
generated from the PC diffuse: albedo, normal, occlusion, PBR parameters and the type-21 face map.

Found per costume:
  DLC -> PC base costume whose diffuse texels under the head mask are the same (mean abs diff),
  PC base -> its PS4 twin by normal-map correlation.
Pasted only where all of these hold, so changed parts (new hair, face paint, helmets) keep the
generated maps:
  - the DLC head / eye submeshes cover the texel (UV raster, dilated for filtering),
  - the DLC diffuse equals the PC base diffuse there (the DLC really uses the base face),
  - the PS4 twin's submeshes cover it too (its texel is real data).
"""
import json, os, struct
import numpy as np
from PIL import Image, ImageDraw, ImageFilter
import dlc_convert as dc, g1t_tool, face_index as fi, hair_parts
import linkdata_mod

PC_MATCH_MIN = 0.30    # fraction of the DLC head texels equal to the PC base's (thumbnails)
TWIN_CORR_MIN = 0.80   # normal-map correlation, PC base vs PS4 twin
HEAD_IN_MIN = 0.85    # one head UV raster (DLC / PS4 twin) mostly inside the other: DLC heads may
                      # add or hide parts (helmets, hoods), so not an IoU
HEAD_CORR_SURE = 0.90 # normal maps inside the shared head, DLC vs PS4 twin: same face
HEAD_CORR_MIN = 0.80  # ...or this with SAME_SURE of the head texels equal to the PC base
SKIN_SAME_MIN = 0.70  # fraction of the base face's skin texels the DLC kept, for the albedo
SAME_SURE = 0.75      # (all-costume run: weaker pairs pointed at other officers)
TEXEL_TOL = 12         # per-texel max channel diff for "same as the base" (BC compression noise)
FACE_SHADERS = ('STD-Nb', 'EYE-P')
PS4_SLOT_TYPE = [1, 3, 5, 2]  # slot 0..3: albedo, normal, occlusion, params (material texture types)


class Source:
    item = None

    def __init__(self, ps4_dir, pc_dir):
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'base_costumes.json'), encoding='utf-8') as f: z = json.load(f)
        self.ps4 = ps4_dir; self.pc = pc_dir; self.pc_set = set(z['pc']); self.ps4_at = {i: arch for arch, ids in z['ps4'].items() for i in ids}
        with open(os.path.join(pc_dir, 'LINKDATA.IDX'), 'rb') as f: self.pc_idx = f.read()

    def pc_entry(self, i):
        off, size, cs, fl = struct.unpack_from('<QQQQ', self.pc_idx, i * 32)
        b = sum(i >= x for x in fi.PC_BOUNDS)
        with open(os.path.join(self.pc, 'LINKDATA%d.BIN' % b), 'rb') as f:
            f.seek(off); d = f.read(cs)
        return linkdata_mod.unz(d) if fl else d

    def ps4_entry(self, arch, i):
        return linkdata_mod.entry(self.ps4, arch, i)


def _types(mats):
    by = {}
    for slots in mats:
        for s in slots: by.setdefault(s[2], s[0])
    return by


def _dilate(m, px):
    """Binary dilation by a (2px+1)^2 square: separable running max (log steps), fast at 2048."""
    if px <= 0: return m
    m = m.copy()
    for ax in (0, 1):
        done = 0; step = 1
        while done < px:
            k = min(step, px - done)
            a = m.copy()
            if ax == 0: a[k:] |= m[:-k]; a[:-k] |= m[k:]
            else: a[:, k:] |= m[:, :-k]; a[:, :-k] |= m[:, k:]
            m = a; done += k; step *= 2
    return m


def _resize_mask(m, w, h):
    return np.asarray(Image.fromarray((m * 255).astype(np.uint8)).resize((w, h), Image.BILINEAR)).astype(np.float32) / 255.0


def _islands(m, cell, seed=None, min_cells=0):
    """Cells (cell x cell texels) of m in 4-connected groups that have at least min_cells occupied
    cells (a quarter set) and, with seed, touch a seed cell (seed: bool mask, same size as m)."""
    h, w = m.shape; gh, gw = h // cell, w // cell
    grid = lambda x: x[:gh * cell, :gw * cell].reshape(gh, cell, gw, cell).mean((1, 3))
    occ = grid(m) > 0.25
    sd = grid(_dilate(seed, cell)) > 0 if seed is not None else None
    keep = np.zeros_like(occ); seen = np.zeros_like(occ)
    for y0 in range(gh):
        for x0 in range(gw):
            if not occ[y0, x0] or seen[y0, x0]: continue
            stack = [(y0, x0)]; seen[y0, x0] = True; comp = []
            while stack:
                y, x = stack.pop(); comp.append((y, x))
                for y2, x2 in ((y + 1, x), (y - 1, x), (y, x + 1), (y, x - 1)):
                    if 0 <= y2 < gh and 0 <= x2 < gw and occ[y2, x2] and not seen[y2, x2]:
                        seen[y2, x2] = True; stack.append((y2, x2))
            if len(comp) >= min_cells and (sd is None or any(sd[y, x] for y, x in comp)):
                for y, x in comp: keep[y, x] = True
    full = np.zeros((h, w), bool)
    full[:gh * cell, :gw * cell] = np.repeat(np.repeat(keep, cell, 0), cell, 1)
    return full


def _close_open(m, px):
    m = ~_dilate(~_dilate(m, px), px)      # close: fill pinholes
    return _dilate(~_dilate(~m, px), px)   # open: drop specks


def _corr(a, b, m):
    a = a[m].astype(np.float32).ravel(); b = b[m].astype(np.float32).ravel()
    if len(a) < 100: return 0.0
    a = (a - a.mean()) / (a.std() + 1e-6); b = (b - b.mean()) / (b.std() + 1e-6)
    return float((a * b).mean())


def _skin_tone(c):
    r, g, b = c[..., 0], c[..., 1], c[..., 2]
    return (r > g) & (g > b) & (r - b > 25) & (r > 60) & ((g - b) > 0.25 * (r - b))


# ---------------------------------------------------------------- v4: match by officer
# First PC entry of each officer's base costumes (officer = (item - 250) // 16, the game's own
# order). The PS4 build's entries are the same models at most two entries lower.
OFFICER_PC = dict(enumerate([703, 709, 712, 715, 719, 722, 725, 728, 732, 735, 738, 741, 745, 748, 751, 754, 757,
                             760, 763, 766, 769, 773, 776, 779, 783, 786, 789, 792, 795, 798, 801, 804, 807, 810,
                             813, 816, 819, 822, 825, 829, 832, 835, 838, 841, 844, 848]))
OFFICER_PC.update({56: 892, 57: 895, 59: 901, 60: 904})
TILE = (384, 256)            # the head's corner of the 1024 texture, same place in every costume
INNER = (125, 70, 260, 190)  # eyes, brows, nose, mouth inside it
FACE_MATCH_MIN = 0.70        # facial detail, DLC vs PC base (own officer: 0.73 with a new beard, else 0.87+)
BEARD, PAINT, HEAD_ALL = (95, 75, 290, 192), (90, 30, 295, 192), (0, 0, 384, 205)
# Costumes whose DLC face really has other ART than the base game's (all 177 looked at side by
# side): kept from the DLC, as (kind, box). Everything else that differs is painted-in helmet and
# collar shadow, which the PS4 albedo rightly does not have.
#   art: texels whose detail differs in the box; hair: all non-skin in the box; dark: texels much
#   darker than the base (hair colour); tile: the box
OWN_ART = {
    272: [('art', (85, 15, 185, 165))],                                          # Dian Wei: tattoo
    461: [('art', BEARD)], 477: [('art', BEARD)], 479: [('art', BEARD)],         # Zhuge Liang, Liu Bei
    653: [('art', HEAD_ALL)], 654: [('art', HEAD_ALL)], 655: [('art', HEAD_ALL)], 656: [('art', HEAD_ALL)],  # Huang Gai
    717: [('art', BEARD)], 718: [('art', BEARD)], 719: [('art', BEARD)],         # Sun Quan
    829: [('art', BEARD)], 830: [('art', BEARD)], 831: [('art', BEARD)],         # Yuan Shao
    845: [('art', (85, 0, 300, 100))], 848: [('art', (85, 0, 300, 70))],         # Zhang Jiao: forehead
    909: [('art', PAINT)], 910: [('art', PAINT)], 911: [('art', PAINT)], 912: [('art', PAINT)],  # Meng Huo
    752: [('hair', (0, 0, 384, 150))], 1200: [('dark', (0, 0, 384, 150))],       # Huang Zhong, Zhurong DW6: hair
    448: [('tile', (0, 0, 60, 97)), ('tile', (320, 0, 384, 97))],                # Zhang Fei DW6: strands
    688: [('tile', (0, 0, 129, 65))], 736: [('art', (80, 0, 290, 60))],          # Ling Tong, Ma Chao DW6
}


def _blur(x, sig):
    r = int(3 * sig); k = np.exp(-np.arange(-r, r + 1) ** 2 / (2 * sig * sig)); k /= k.sum()
    for ax in (0, 1):
        pad = [(0, 0)] * x.ndim; pad[ax] = (r, r); y = np.pad(x, pad, mode='edge')
        x = sum(w * np.take(y, range(i, i + x.shape[ax]), axis=ax) for i, w in enumerate(k))
    return x


def _rgb(img, w, h, flt=Image.BICUBIC):
    """RGB resize. Never resize the RGBA image: PIL premultiplies, texels with alpha 0 turn black
    (the PS4 albedo's alpha is not opacity)."""
    im = Image.fromarray(np.ascontiguousarray(img[..., :3]))
    return np.asarray(im if im.size == (w, h) else im.resize((w, h), flt))


def _tile(img):
    return _rgb(img, 1024, 1024, Image.BOX if img.shape[1] > 1024 else Image.BICUBIC)[:TILE[1], :TILE[0]]


def _lum(a):
    return np.log(a.astype(np.float32).mean(-1) + 10)


def _detail(a):  # facial detail without smooth shading
    L = _lum(a); return _blur(L, 1.0) - _blur(L, 6.0)


def _ncc(a, b):
    x0, y0, x1, y1 = INNER; a = a[y0:y1, x0:x1]; b = b[y0:y1, x0:x1]; a = a - a.mean(); b = b - b.mean()
    return float((a * b).sum() / np.sqrt((a * a).sum() * (b * b).sum() + 1e-9))


def _own_art(item, d, b, q):
    """bool TILE mask of the DLC's own art (see OWN_ART); d, b, q: DLC, PC base, PS4 tiles."""
    out = np.zeros(TILE[::-1], bool); hard = out.copy()
    for kind, (x0, y0, x1, y1) in OWN_ART.get(item, []):
        box = np.zeros_like(out); box[y0:y1, x0:x1] = True
        if kind == 'tile': hard |= box; continue
        if kind == 'hair':
            m = ~(_skin_tone(_blur(b.astype(np.float32), 2.0)) & _skin_tone(_blur(q.astype(np.float32), 2.0)))
            x0, y0, x1, y1 = INNER; m[y0:y1, x0:x1] = False
            out |= _close_open(m & box, 3); continue
        if kind == 'dark':
            m = _blur(_lum(b) - _lum(d), 2.0) > 0.3
            x0, y0, x1, y1 = INNER; m[y0:y1, x0:x1] = False
            out |= _close_open(m & box, 4); continue
        # shading is d = b * smooth: compare d with b * blur(d) / blur(b), locally
        ld, lb = d.astype(np.float32).mean(-1), b.astype(np.float32).mean(-1); sd, sb = _blur(ld, 8.0), _blur(lb, 8.0)
        hd = _blur(ld, 1.0) - sd; hb = (_blur(lb, 1.0) - sb) * (sd + 4) / (sb + 4)
        rms = np.sqrt(_blur((hd - hb) ** 2, 4.0))
        nc = _blur(hd * hb, 5.0) / np.sqrt(_blur(hd * hd, 5.0) * _blur(hb * hb, 5.0) + 1e-3)
        sat = lambda a: (lambda x: x / x.sum(-1, keepdims=True))(_blur(a.astype(np.float32) + 12, 2.0))
        m = _close_open((nc < 0.8) & (rms > 2.5), 5) | _close_open((np.abs(sat(d) - sat(b)).max(-1) > 0.075) & (rms > 2.0), 2)
        out |= m & box
    return out, hard


def _islands_uv(subs, pick, w):
    """int32 raster of the UV islands (vertex-connected triangles) of the submeshes passing pick."""
    im = Image.new('I', (w, w), 0); dr = ImageDraw.Draw(im); n = 0
    for nm, U, ix, prim in subs.values():
        if not pick(nm): continue
        t = np.stack([ix[:-2], ix[1:-1], ix[2:]], 1) if prim == 4 else ix[:len(ix) // 3 * 3].reshape(-1, 3)
        t = t[(t[:, 0] != t[:, 1]) & (t[:, 1] != t[:, 2]) & (t[:, 0] != t[:, 2]) & (t.max(1) < len(U)) & (t.min(1) >= 0)]
        lab = np.arange(len(U))
        while True:  # label propagation over triangles
            m = lab[t].min(1); new = lab.copy()
            for c in range(3): np.minimum.at(new, t[:, c], m)
            new = new[new]
            if (new == lab).all(): break
            lab = new
        P = U.astype(np.float64) * w
        ids = {}
        for a, b, c in t:
            k = ids.setdefault(int(lab[a]), n + len(ids) + 1)
            dr.polygon([tuple(P[a]), tuple(P[b]), tuple(P[c])], fill=k)
        n += len(ids)
    return np.asarray(im), n


# ---------------------------------------------------------------- v5: hair, skin, exact twins
# PC bases whose PS4 twin has no scalp texture (flat grey, always under a hat): never the source, the
# officer's other bases have the same face
FLAT_SCALP = {755, 793, 794, 812, 814, 815}
PS4_NECK = {365}  # Sun Shangxiang DW3: the body draws the neck below the face; the rule leaves hard edges on others (432)
SKIN_AO = 238  # median occlusion of DLC skin after _once(): the DLC skin has its shade painted in already
HAIR_PAR, HAIR_AO = (25, 12, 0), 251  # medians of the PS4 base costumes' cut-out hair (47 pairs)


def _hair_ids(g1m, diffuse, cut_ids):
    """Hair submeshes: on the head's joints, and cut-out or drawn as parallel strands."""
    subs, _, G = fi.model_parts(g1m)
    share, head = hair_parts.head_share(g1m, G, {i: v[0] for i, v in subs.items()})
    lum = _rgb(diffuse, 1024, 1024, Image.BOX).astype(np.float32).mean(-1); out = set()
    for i, v in subs.items():
        if v[0] not in ('STD-N', 'STD-CN') or share.get(i, 0) < 0.7: continue
        if i in cut_ids or hair_parts.strands(lum, fi.uv_mask({i: v}, lambda n: True, 1024)) >= 0.45: out.add(i)
    return out


def _skin_weight(raw, ref, sure, maybe):
    """0..1 per texel: how much it is skin, by closeness to the face skin's hue with free shading.
    sure: raster of skin submeshes (wide tolerance); maybe: raster of mixed ones: only large smooth
    areas of the face's own hue (cloth of a skin-like colour has a pattern or another hue)."""
    x = raw[::2, ::2].astype(np.float32); a = _blur(x, 1.5) + 6; r = np.asarray(ref, np.float32) + 6
    d = np.maximum(np.abs(np.log(a[..., 0] / a[..., 1]) - np.log(r[0] / r[1])), np.abs(np.log(a[..., 1] / a[..., 2]) - np.log(r[1] / r[2])))
    l = a.mean(-1) / r.mean(); sure = sure[::2, ::2]; maybe = maybe[::2, ::2] & ~sure
    L = np.log(x.mean(-1) + 8); rough = np.sqrt(_blur((L - _blur(L, 3.0)) ** 2, 5.0))
    ok = sure & (d < 0.30) & (l > 0.12) & (l < 2.1)
    ok = _close_open(ok, 3); ok = ~_dilate(~_dilate(ok, 8), 8) & sure & (d < 0.42)
    mb = maybe & (d < 0.16) & (l > 0.5) & (l < 1.5) & (rough < 0.05)
    mb = _dilate(~_dilate(~mb, 10), 10)           # nothing narrower than 20 texels
    mb = ~_dilate(~_dilate(mb, 4), 4) & maybe
    if mb.any(): mb &= _islands(mb, 8, min_cells=40)
    w = _blur((ok | mb).astype(np.float32), 2.5)
    return np.repeat(np.repeat(w, 2, 0), 2, 1), ok, mb


def _once(ao, w):
    """Occlusion for skin that comes from the DLC albedo. A real PS4 skin pairs its darker occlusion
    with an albedo 1.26-1.40x the face's (Sun Shangxiang 728-730: albedo x occlusion 0.92-0.99 of the
    face); the DLC albedo has that shade painted in, so the generated map would darken it twice (0.62).
    One factor per costume, so its median reaches SKIN_AO; maps already that light stay as they are."""
    k = w > 0.5
    if k.sum() < 200: return ao
    s = min(1.0, (255 - SKIN_AO) / max(255.0 - float(np.median(ao[k])), 1.0))
    return ao * (1 - w[..., None]) + (255 - (255 - ao) * s) * w[..., None]


def _gain(a, b, m, lo, hi):
    return [float(np.clip((np.median(b[..., c][m]) + 3) / (np.median(a[..., c][m]) + 3), lo, hi)) for c in range(3)]


def find(src, g1m, texs, diffuse, report, skin_ids=(), hair_ids=()):
    """Face maps for a DLC model (src.item = its item id), or None: dict(masks={slot: float 2048x2048},
    slots={slot: RGBA}, t21=RGBA or None, skin / hair = float weights of what comes from the DLC texture
    itself, g_skin / g_hair = their PC -> PS4 gains)."""
    subs, mats, _ = fi.model_parts(g1m); dby = _types(mats)
    off = (src.item - 250) // 16
    if off not in OFFICER_PC: report.append('face: officer %d not in the table' % off); return None
    lo = OFFICER_PC[off]; hi = min([v for v in OFFICER_PC.values() if v > lo], default=lo + 3)

    def load(b):
        p = dc.cont(b); sb, m, _ = fi.model_parts(p[0]); _, t = g1t_tool.parse(p[1]); by = _types(m)
        return dict(subs=sb, tex=t, by=by, dif=dc.decode(t[by[1]]))
    d_t = _tile(diffuse); d_h = _detail(d_t)
    head_t = fi.uv_mask(subs, lambda n: n in fi.HEAD, 1024)[:TILE[1], :TILE[0]]
    far = lambda a, b: float(np.abs(_lum(a) - _lum(b))[head_t].mean())
    pcs = [(i, load(src.pc_entry(i))) for i in range(lo, hi) if i in src.pc_set and i not in FLAT_SCALP]
    for _, m in pcs: m['t'] = _tile(m['dif']); m['h'] = _detail(m['t'])
    # hair against skin, not overall brightness (helmet shade); near-equal ones: the officer's first
    def off_by(a, b): d = (_lum(a) - _lum(b))[head_t]; return float(np.abs(d - np.median(d)).mean())
    nc = {i: _ncc(d_h, m['h']) for i, m in pcs}; sc = {i: nc[i] - 0.2 * off_by(m['t'], d_t) for i, m in pcs}
    # a tie is < 0.005 of detail: Zhurong's tattooed base is 0.01 off. Meng Huo (paint is the DLC's own
    # art anyway): his main outfit's face and tone rather than the slightly closer, lighter second one
    t1, t2 = (0.03, 0.03) if off == 41 else (0.005, 0.01)
    top = max(sc, key=sc.get); pc_i = min(i for i in sc if sc[i] >= sc[top] - t2 and nc[i] >= nc[top] - t1); P = dict(pcs)[pc_i]; s1 = _ncc(d_h, P['h'])
    if s1 < FACE_MATCH_MIN: report.append('face: no base face matches (best PC %d, %.2f)' % (pc_i, s1)); return None
    # the PS4 twin of PC entry i is entry i - 1 for every officer (normal maps 0.72-1.00, others ~0)
    qs = [(i, load(src.ps4_entry(src.ps4_at[i], i))) for i in ([pc_i - 1] if pc_i - 1 in src.ps4_at else range(lo - 1, hi)) if i in src.ps4_at]
    qs = [(i, m) for i, m in qs if all(t in m['by'] for t in PS4_SLOT_TYPE)]
    for _, m in qs: m['t'] = _tile(m['dif']); m['h'] = _detail(m['t'])
    ps4_i, Q = max(qs, key=lambda x: _ncc(P['h'], x[1]['h']) - 0.3 * far(x[1]['t'], P['t'])); s2 = _ncc(P['h'], Q['h'])
    if s2 < 0.70: report.append('face: PC base %d has no PS4 twin (best %d, %.2f)' % (pc_i, ps4_i, s2)); return None

    W = 2048
    up = lambda x: _rgb(x, W, W).astype(np.int16)
    same_a = np.abs(up(P['dif']) - up(diffuse)).max(-1) <= TEXEL_TOL
    pn = dc.decode(P['tex'][P['by'][3]]); qn = dc.decode(Q['tex'][Q['by'][3]])
    same_n = np.abs(up(pn) - up(dc.decode(texs[dby[3]]))).max(-1) <= TEXEL_TOL
    cover = _dilate(fi.uv_mask(Q['subs'], lambda n: True, W), 6)
    face0 = fi.uv_mask(subs, lambda n: n in FACE_SHADERS, W); face = _dilate(face0, 6)
    corner = np.zeros((W, W), bool); corner[:TILE[1] * 2, :TILE[0] * 2] = True

    # the DLC's own art, eased into the PS4 face
    own_t, hard_t = _own_art(src.item, d_t, P['t'], Q['t'])
    grow = np.asarray(Image.fromarray((own_t * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(7)).filter(ImageFilter.GaussianBlur(3)).resize((TILE[0] * 2, TILE[1] * 2), Image.BILINEAR)).astype(np.float32) / 255
    own = np.zeros((W, W), np.float32); own[:TILE[1] * 2, :TILE[0] * 2] = np.maximum(grow, np.repeat(np.repeat(hard_t, 2, 0), 2, 1))

    # other pieces of the texture the DLC took over unchanged (hair strands, neck): whole UV islands
    # only, where the DLC equals the PC base and both builds' layouts agree; else none of the piece
    B = 64
    small = lambda im: _rgb(im, B, B, Image.BOX).astype(np.float32)[..., :2]
    agree = np.abs(small(pn) - small(qn)).max(-1) < 10
    agree = np.repeat(np.repeat(agree, W // B, 0), W // B, 1)
    isl, n = _islands_uv(subs, lambda nm: nm not in FACE_SHADERS, W)
    ok = same_a & same_n & agree & cover
    cnt = np.bincount(isl.ravel(), minlength=n + 1); good = np.bincount(isl.ravel(), ok.ravel(), minlength=n + 1)
    take = good >= 0.97 * np.maximum(cnt, 1); take[0] = False; take &= cnt >= 400
    extra = take[isl]; other_used = (isl > 0) & ~extra
    extra = _dilate(extra, 4) & ~_dilate(other_used, 1) & cover & ~face

    # texels of the head's corner that another, changed piece also uses stay the DLC's
    clash = other_used & face0 & ~same_a
    other_used_nonskin = fi.uv_mask({i: v for i, v in subs.items() if v[0] not in FACE_SHADERS and i not in set(skin_ids)}, lambda n: True, W)
    m = ((face & cover & corner) | extra)
    x0, y0, x1, y1 = INNER; pt, qt = P['t'].astype(np.float32), Q['t'].astype(np.float32)
    inner = np.zeros(TILE[::-1], bool); inner[y0:y1, x0:x1] = True
    ps, qsk = _skin_tone(pt), _skin_tone(qt)
    both = inner & ps & qsk
    if both.sum() < 1500: both = inner
    g_skin = _gain(pt, qt, both, 0.7, 2.0); ref_pc = np.median(pt[both], 0); ref_ps4 = np.median(qt[both], 0)
    # the DLC's own skin hue (Meng Huo DW5 differs from his base); brightness from the base face, the
    # DLC tile has helmet shade painted in
    dt = d_t.astype(np.float32); ds = inner & _skin_tone(dt) & ~hard_t  # own art included: without it a painted face leaves a few odd texels
    ref = np.median(dt[ds], 0) if ds.sum() >= 300 else ref_pc
    hue = np.clip((ref_pc / ref_pc.mean()) / (ref / ref.mean()), 0.8, 1.25); g_skin = [float(np.clip(g * h, 0.7, 2.0)) for g, h in zip(g_skin, hue)]
    ref = ref / ref.mean() * ref_pc.mean()
    qa = _rgb(Q['dif'], W, W).astype(np.float32); qb = _blur(qa[:TILE[1] * 2, :TILE[0] * 2], 3.0)
    lum_ok = np.abs(np.log((qb.mean(-1) + 1) / ref_ps4.mean())) < 0.45
    neck = np.zeros((W, W), bool); neck[:TILE[1] * 2, :TILE[0] * 2] = _close_open(_skin_tone(qb) & lum_ok, 4)
    neck &= face & ~cover & corner & ~clash
    scalp = (_dilate(~ps, 3) == ~ps) & ~ps & ~qsk & head_t & (pt.mean(-1) > 6) & (qt.mean(-1) > 3)
    g_hair = float(np.mean(_gain(pt, qt, scalp, 0.8, 1.5))) if scalp.sum() > 1500 else 1.07
    m_all = m; m = m | neck
    # the strip below the face, when a skin part of the body draws it: the PS4 twin's clean neck
    # (the DLC's has collar shade painted in)
    s0 = _dilate(fi.uv_mask({i: v for i, v in subs.items() if i in set(skin_ids)}, lambda n: True, W), 4)
    strip = np.zeros((W, W), bool); strip[:TILE[1] * 2, :TILE[0] * 2] = _close_open(_skin_tone(qb) & lum_ok, 4)
    strip &= s0 & corner & ~face & ~other_used_nonskin & (src.item in PS4_NECK)
    m = m | strip
    sm = np.asarray(Image.fromarray((m * 255).astype(np.uint8)).filter(ImageFilter.GaussianBlur(1.5))).astype(np.float32) / 255.0
    m_a = np.minimum(sm * 2.0, 1.0) * m * (1 - own)
    m_n = _close_open(same_n & face & cover, 8) & face & cover & corner | extra
    m_n = m_n * (1 - own)
    # occlusion and params: the DLC's own art is still hair and skin, so the PS4 face's materials fit
    # it (the generated ones marked hair as metal); only foreign tiles keep theirs
    hard = np.zeros((W, W), bool); hard[:TILE[1] * 2, :TILE[0] * 2] = np.repeat(np.repeat(hard_t, 2, 0), 2, 1)
    m_p = (m_all & ~hard).astype(np.float32)
    slots = {s: dc.decode(Q['tex'][Q['by'][t]]) for s, t in enumerate(PS4_SLOT_TYPE)}
    t21 = None
    if 21 in dby and 21 in P['by'] and 21 in Q['by']:
        a = dc.decode(texs[dby[21]]).astype(np.int16); b = dc.decode(P['tex'][P['by'][21]]).astype(np.int16)
        if a.shape == b.shape and np.abs(a - b).mean() < 2.0: t21 = dc.decode(Q['tex'][Q['by'][21]])
    hid = _hair_ids(g1m, diffuse, set(hair_ids))
    rast = lambda pick: _dilate(fi.uv_mask({i: v for i, v in subs.items() if pick(i, v[0])}, lambda n: True, W), 3)
    raw = _rgb(diffuse, W, W)
    hair = rast(lambda i, n: i in hid)
    # skin submeshes: the converter's (light skin) and those of the face's hue and smooth (dark skin, hands;
    # measured: skin parts hue <= 0.13, cloth and leather >= 0.17 or much rougher)
    s4 = _blur(raw[::4, ::4].astype(np.float32), 1.0); a4 = s4 + 6; r4 = ref + 6; L4 = np.log(s4.mean(-1) + 8)
    d4 = np.maximum(np.abs(np.log(a4[..., 0] / a4[..., 1]) - np.log(r4[0] / r4[1])), np.abs(np.log(a4[..., 1] / a4[..., 2]) - np.log(r4[1] / r4[2])))
    l4 = a4.mean(-1) / r4.mean(); ro4 = np.sqrt(_blur((L4 - _blur(L4, 3.0)) ** 2, 4.0)); more = set()
    for i, v in subs.items():
        if v[0] != 'STD-N' or i in hid or i in set(skin_ids): continue
        k = fi.uv_mask({i: v}, lambda n: True, W // 4)
        if k.sum() > 500 and np.median(d4[k]) <= 0.15 and np.percentile(d4[k], 85) <= 0.22 and np.median(ro4[k]) <= 0.09 and 0.4 < np.median(l4[k]) < 1.9: more.add(i)
    sure = rast(lambda i, n: i in (set(skin_ids) | more) - hid)
    maybe = rast(lambda i, n: n in ('STD-N', 'STD-Nb') and i not in hid)
    hair_w = _blur((hair & ~sure).astype(np.float32)[::2, ::2], 1.0); hair_w = np.repeat(np.repeat(hair_w, 2, 0), 2, 1) * (hair & ~sure)
    skin_w, ok_s, ok_m = _skin_weight(raw, ref, sure, maybe & ~hair); skin_w = np.maximum(skin_w * (1 - hair_w), _blur(strip.astype(np.float32), 1.5) if strip.any() else 0)
    # deep painted-in shade on skin (PS4 albedos have none): lifted halfway, smooth, skin only
    w4 = skin_w[::4, ::4]; l4s = _blur(raw[::4, ::4].astype(np.float32).mean(-1) * w4, 6.0) / np.maximum(_blur(w4, 6.0), 0.02)
    lift = np.clip(0.7 * ref.mean() / np.maximum(l4s, 1.0), 1.0, 4.0) ** 0.6; lift[w4 < 0.02] = 1.0
    lift = np.asarray(Image.fromarray(lift.astype(np.float32)).resize((W, W), Image.BILINEAR))
    report.append('face: skin gain %s, hair gain %.2f on submeshes %s; skin %.1f%% + %.1f%% in mixed parts (dark-skin submeshes %s), hair %.1f%% of the texture, neck %.0f%% of the head, strip %.2f%% of the texture'
                  % (' '.join('%.2f' % v for v in g_skin), g_hair, sorted(hid), 100 * float(ok_s.mean()), 100 * float(ok_m.mean()), sorted(more), 100 * float((hair_w > .5).mean()), 100 * neck[face0].mean(), 100 * strip.mean()))
    report.append('face: PC base %d (detail %.2f) -> PS4 %s %d (%.2f); PS4 face on %.0f%% of the head, own art %.0f%%, other pieces %.1f%% of the texture, clash %.1f%% of the head, other maps %.0f%% of the head, type-21 %s'
                  % (pc_i, s1, src.ps4_at[ps4_i], ps4_i, s2, 100 * (m_a[face0] > .5).mean(), 100 * (own[face0] > .5).mean(), 100 * extra.mean(),
                     100 * clash[face0].mean(), 100 * (m_n[face0] > .5).mean(), 'PS4' if t21 is not None else 'generated'))
    m_n = m_n.astype(np.float32)
    return dict(masks={0: m_a.astype(np.float32), 1: m_n, 2: m_p, 3: m_p}, slots=slots, t21=t21, skin=skin_w, lift=lift, hair=hair_w, g_skin=g_skin,
                g_hair=g_hair, own=own, hard=hard, raw=raw, report=report)


def paste(face, slot, img):
    """img (RGBA uint8 at its PS4 slot size) with the PS4 twin's texels pasted under the slot's mask.
    Albedo: RGB only (the converter's alpha keeps the cut-outs the PC mesh needs). The skin parts of
    the body and the DLC's own face art come from the DLC texture itself, scaled per channel by what
    turns this costume's PC face skin into its PS4 face skin: same tone as the face, no neck step."""
    if face is None or slot not in face['slots']: return img
    h, w = img.shape[:2]
    mk = face['masks'][slot]
    if not mk.any(): return img
    m = _resize_mask(mk, w, h) if mk.shape != (h, w) else mk
    q = face['slots'][slot]
    if q.shape[:2] != (h, w):
        q = np.dstack([_rgb(q, w, h), np.full((h, w), 255, np.uint8)])
    src = img.astype(np.float32); q = q.astype(np.float32)
    if slot == 3 and face['hard'].any():  # foreign tiles are hair strands: not metal
        src[..., 2][face['hard'] if (h, w) == face['hard'].shape else _resize_mask(face['hard'], w, h) > 0.5] = 0
    if slot == 0:
        q[..., 3] = src[..., 3]
        raw = face['raw'].astype(np.float32); assert raw.shape[:2] == (h, w)
        ws = np.maximum(face['skin'], face['own'] * (1 - face['hair']))[..., None]; wh = face['hair'][..., None]
        src[..., :3] = src[..., :3] * (1 - ws) + np.clip(raw * face['lift'][..., None] * np.array(face['g_skin'], np.float32), 0, 255) * ws
        src[..., :3] = src[..., :3] * (1 - wh) + np.clip(raw * face['g_hair'], 0, 255) * wh
    if slot in (2, 3) and face['hair'].any():  # hair: the base game's occlusion (hardly any) and shine
        wh = (face['hair'] if (h, w) == face['hair'].shape else np.asarray(Image.fromarray(face['hair']).resize((w, h), Image.BILINEAR)))[..., None]
        src[..., :3] = src[..., :3] * (1 - wh) + np.array(HAIR_PAR if slot == 3 else (HAIR_AO,) * 3, np.float32) * wh
    if slot == 2 and face['skin'].any():
        ws = face['skin'] if (h, w) == face['skin'].shape else np.asarray(Image.fromarray(face['skin'].astype(np.float32)).resize((w, h), Image.BILINEAR))
        src[..., :3] = _once(src[..., :3], ws)
    out = src * (1 - m[..., None]) + q * m[..., None]
    return np.clip(out + 0.5, 0, 255).astype(np.uint8)
