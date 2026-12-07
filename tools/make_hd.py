"""HD UI textures: larger-than-original replacements for tex_replace (textures/hd/).

python tools/make_hd.py <dump .dds> <scale 2..8> <out dir> [--sharpen 0.5]

Reads a dumped RGBA8 texture (the game's stored order), scales it with Lanczos in the gamma space
the game blends in, after dilating colour into transparent texels (no dark fringes), sharpens the
alpha edge only (no colour ringing), and writes <key>_<gameW>x<gameH>_hd.dds: RGBA8 (DXGI 28),
DX10 header, full mip chain, the same stored channel order (no swap needed: every step is
per-channel). The game's size in the name is what the loader's size filter matches
(scratchpad/agents/hd_ui.md). Needs Pillow + numpy.
"""
import argparse
import os
import struct

import numpy as np
from PIL import Image, ImageFilter


BC_FORMATS = {71: 'DXT1', 72: 'DXT1', 77: 'DXT5', 78: 'DXT5'}  # BC1, BC3 (UNORM / SRGB)


def load_rgba8(path):
    """The top mip as HxWx4 uint8 in stored order, and the DXGI format (RGBA8/BGRA8/BC1/BC3)."""
    b = open(path, 'rb').read()
    h, w = struct.unpack_from('<II', b, 12)
    dxgi = struct.unpack_from('<I', b, 128)[0]
    if dxgi in (28, 29, 87, 91):
        return np.frombuffer(b[148:148 + w * h * 4], np.uint8).reshape(h, w, 4).copy(), dxgi
    if dxgi in BC_FORMATS:
        # Pillow decodes BC1/BC3 blocks; channels stay in stored order (no swizzle applied).
        im = Image.open(path)
        im.load()
        return np.asarray(im.convert('RGBA')).copy(), dxgi
    raise ValueError(f'{path}: DXGI {dxgi} not supported (RGBA8, BGRA8, BC1, BC3)')


def encode_bc(level, fourcc):
    """One mip level as raw BC blocks (Pillow's encoder; padded to whole 4x4 blocks)."""
    import io
    h, w = level.shape[:2]
    ph, pw = (h + 3) // 4 * 4, (w + 3) // 4 * 4
    if (ph, pw) != (h, w):
        pad = np.zeros((ph, pw, 4), np.uint8)
        pad[:h, :w] = level
        pad[h:, :w] = level[-1:, :, :]
        pad[:, w:] = pad[:, w - 1:w, :]
        level = pad
    buf = io.BytesIO()
    Image.fromarray(level, 'RGBA').save(buf, 'DDS', pixel_format=fourcc)
    data = buf.getvalue()
    return data[128:] if data[84:88] != b'DX10' else data[148:]


def dilate_colour(a, passes=8):
    """Colour of transparent texels from their opaque neighbours (alpha untouched)."""
    rgb = a[..., :3].astype(np.float32)
    known = a[..., 3] > 0
    for _ in range(passes):
        if known.all():
            break
        acc = np.zeros_like(rgb)
        cnt = np.zeros(known.shape, np.float32)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            k = np.roll(np.roll(known, dy, 0), dx, 1)
            acc += np.roll(np.roll(rgb, dy, 0), dx, 1) * k[..., None]
            cnt += k
        fill = ~known & (cnt > 0)
        rgb[fill] = acc[fill] / cnt[fill][..., None]
        known = known | fill
    out = a.copy()
    out[..., :3] = np.clip(rgb, 0, 255).astype(np.uint8)
    return out


_model = None


def load_model(path):
    """An ESRGAN / DAT / HAT model (spandrel; weights only, no code from the file)."""
    global _model
    import torch
    from spandrel import ModelLoader
    _model = ModelLoader(device='cuda').load_from_file(path).eval()
    if _model.supports_half:
        _model.model.half()
    return _model


def run_model(rgb, tile=256, pad=16):
    """rgb: HxWx3 uint8 -> (H*s)x(W*s)x3 uint8 through the loaded model, in overlapping tiles."""
    import torch
    s = _model.scale
    h, w = rgb.shape[:2]
    out = np.zeros((h * s, w * s, 3), np.float32)
    half = _model.supports_half
    x_all = torch.from_numpy(rgb).cuda().permute(2, 0, 1).float().div(255)[None]
    with torch.inference_mode():
        for y0 in range(0, h, tile):
            for x0 in range(0, w, tile):
                y1, x1 = min(h, y0 + tile), min(w, x0 + tile)
                ya, xa = max(0, y0 - pad), max(0, x0 - pad)
                yb, xb = min(h, y1 + pad), min(w, x1 + pad)
                t = x_all[:, :, ya:yb, xa:xb]
                r = _model(t.half() if half else t).float().clamp(0, 1)
                r = r[0].permute(1, 2, 0).cpu().numpy()
                oy, ox = (y0 - ya) * s, (x0 - xa) * s
                out[y0 * s:y1 * s, x0 * s:x1 * s] = r[oy:oy + (y1 - y0) * s, ox:ox + (x1 - x0) * s]
    return (out * 255 + 0.5).astype(np.uint8)


def skin_mask(rgb):
    """L mask (255 = skin) of skin-coloured pixels: hue ~5-45 deg, moderate saturation, not dark;
    checked in both channel orders (character textures may be stored BGRA), feathered."""
    f = rgb.astype(np.float32) / 255.0
    best = None
    for order in ((0, 1, 2), (2, 1, 0)):
        r, g, b = f[..., order[0]], f[..., order[1]], f[..., order[2]]
        mx, mn = np.maximum(np.maximum(r, g), b), np.minimum(np.minimum(r, g), b)
        sat = np.where(mx > 0, (mx - mn) / np.maximum(mx, 1e-6), 0)
        hue = np.where(mx == r, ((g - b) / np.maximum(mx - mn, 1e-6)) * 60.0, 400.0)
        m = (hue > 5) & (hue < 45) & (sat > 0.12) & (sat < 0.65) & (mx > 0.25) & (r > g) & (g > b)
        best = m if best is None or m.sum() > best.sum() else best
    # Skin is smooth; bronze/gold armour shares its hues but is scratched and noisy: keep only
    # pixels whose local luminance spread is low.
    lum = Image.fromarray((f.mean(-1) * 255).astype(np.uint8), 'L')
    mean = np.asarray(lum.filter(ImageFilter.BoxBlur(3))).astype(np.float32)
    sq = np.asarray(Image.fromarray(np.clip((f.mean(-1) * 255) ** 2 / 255, 0, 255).astype(np.uint8),
                                    'L').filter(ImageFilter.BoxBlur(3))).astype(np.float32) * 255
    std = np.sqrt(np.maximum(sq - mean * mean, 0))
    best &= std < 9.0
    mask = Image.fromarray((best * 255).astype(np.uint8), 'L')
    mask = mask.filter(ImageFilter.MinFilter(3))  # drop isolated specks on armour
    mask = mask.filter(ImageFilter.MaxFilter(5)).filter(ImageFilter.GaussianBlur(4))
    return mask


def detail_transfer(plain, model_rgb, scale, strength):
    """plain + strength * (model - blur(model)): the original's colours, tone and shadows (low
    frequencies) with only the model's fine detail (high frequencies) on top."""
    m = np.asarray(model_rgb).astype(np.float32)
    blur = np.asarray(model_rgb.filter(ImageFilter.GaussianBlur(max(1.0, scale * 0.75)))).astype(np.float32)
    out = np.asarray(plain).astype(np.float32) + strength * (m - blur)
    return Image.fromarray(np.clip(out + 0.5, 0, 255).astype(np.uint8), 'RGB')


def upscale(a, scale, sharpen, material=False, blend=1.0, skin_ai=0.0, detail=0.0):
    """material: alpha is data (masks), not coverage: no colour dilation, alpha resized plainly.
    blend: share of the model result (the rest plain Lanczos) to keep the source's grain."""
    h, w = a.shape[:2]
    size = (w * scale, h * scale)
    if material:
        src = a
    else:
        src = dilate_colour(a)
    if _model is not None:
        # The model on colour (dilated into transparent texels) and on alpha (as grey), then to
        # the target scale (Lanczos down from the model's own scale when they differ).
        rgb = Image.fromarray(run_model(src[..., :3]), 'RGB')
        if material:
            alpha = Image.fromarray(a[..., 3], 'L').resize(size, Image.LANCZOS)
        else:
            alpha = Image.fromarray(run_model(np.repeat(a[..., 3:4], 3, axis=2))[..., 1], 'L')
        if rgb.size != size:
            rgb = rgb.resize(size, Image.LANCZOS)
        if alpha.size != size:
            alpha = alpha.resize(size, Image.LANCZOS)
        if detail > 0:
            plain = Image.fromarray(src[..., :3], 'RGB').resize(size, Image.LANCZOS)
            rgb = detail_transfer(plain, rgb, scale, detail)
        elif blend < 1.0 or material:
            plain = Image.fromarray(src[..., :3], 'RGB').resize(size, Image.LANCZOS)
            if blend < 1.0:
                rgb = Image.blend(plain, rgb, blend)
            if material:
                # Skin keeps the plain resize: the model draws eyelid/brow outlines on painted
                # faces ("make-up"). Mask: skin hues (stored order may be BGRA: test both),
                # feathered so armour edges next to skin still get the model.
                if skin_ai < 1.0:
                    skin = Image.blend(plain, rgb, skin_ai) if skin_ai > 0 else plain
                    rgb = Image.composite(skin, rgb, skin_mask(np.asarray(plain)))
    else:
        rgb = Image.fromarray(src[..., :3], 'RGB').resize(size, Image.LANCZOS)
        alpha = Image.fromarray(a[..., 3], 'L').resize(size, Image.LANCZOS)
    if sharpen > 0:
        alpha = alpha.filter(ImageFilter.UnsharpMask(radius=max(1, scale // 2),
                                                     percent=int(sharpen * 100), threshold=0))
    return np.dstack([np.asarray(rgb), np.asarray(alpha)])


def mips(top, premultiply=True):
    """premultiply: alpha is coverage (UI). Off for material textures, whose alpha is a data
    mask: dividing by a small mask value amplified rounding into red/yellow tints."""
    levels = [top]
    a = top
    while a.shape[0] > 1 or a.shape[1] > 1:
        h, w = max(1, a.shape[0] // 2), max(1, a.shape[1] // 2)
        if not premultiply:
            a = np.asarray(Image.fromarray(a, 'RGBA').resize((w, h), Image.BOX))
            levels.append(a)
            continue
        # premultiplied box-like downsample keeps edges clean
        f = a.astype(np.float32)
        f[..., :3] *= f[..., 3:] / 255.0
        img = Image.fromarray(np.clip(f, 0, 255).astype(np.uint8), 'RGBA').resize((w, h), Image.BOX)
        g = np.asarray(img).astype(np.float32)
        al = np.maximum(g[..., 3:], 1e-3)
        g[..., :3] = np.where(g[..., 3:] > 0, g[..., :3] * 255.0 / al, g[..., :3])
        a = np.clip(g, 0, 255).astype(np.uint8)
        levels.append(a)
    return levels


def save_dds(path, levels, dxgi):
    h, w = levels[0].shape[:2]
    header = [0] * 37
    header[0] = 0x20534444
    header[1] = 124
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x8 | 0x20000          # + MIPMAPCOUNT
    fourcc = BC_FORMATS.get(dxgi)
    header[3], header[4], header[7] = h, w, len(levels)
    if fourcc:
        header[2] = (header[2] & ~0x8) | 0x80000                     # LINEARSIZE, not PITCH
        header[5] = ((w + 3) // 4) * ((h + 3) // 4) * (8 if fourcc == 'DXT1' else 16)
    else:
        header[5] = w * 4
    header[19], header[20], header[21] = 32, 0x4, 0x30315844        # 'DX10'
    header[27] = 0x1000 | 0x400000 | 0x8                             # texture, mipmap, complex
    header[32], header[33], header[35] = dxgi, 3, 1                  # format, 2D, 1 layer
    with open(path, 'wb') as f:
        f.write(struct.pack('<37I', *header))
        for lv in levels:
            f.write(encode_bc(lv, fourcc) if fourcc else lv.tobytes())


TEXCONV = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'work', 'hdtools',
                       'texconv.exe')


def save_texconv(path, top, dxgi):
    """BC1/BC3 with DirectXTex texconv (max quality, full mip chain), channels as stored."""
    import subprocess, tempfile, shutil
    fmt = {71: 'BC1_UNORM', 72: 'BC1_UNORM_SRGB', 77: 'BC3_UNORM', 78: 'BC3_UNORM_SRGB'}[dxgi]
    tmp = tempfile.mkdtemp()
    try:
        src = os.path.join(tmp, 'in.dds')
        save_dds(src, [top], 28)  # RGBA8, top level only; texconv builds the mips
        subprocess.run([TEXCONV, '-nologo', '-y', '-f', fmt, '-m', '0', '-bc', 'x', '-o', tmp, src],
                       check=True, stdout=subprocess.DEVNULL)
        shutil.move(os.path.join(tmp, 'in.dds'), path)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('scale', type=int)
    ap.add_argument('out')
    ap.add_argument('--sharpen', type=float, default=0.5)
    ap.add_argument('--model', help='ESRGAN/DAT/HAT .pth/.safetensors (spandrel); else Lanczos')
    ap.add_argument('--suffix', default='hd', help='file name tag (several variants side by side)')
    ap.add_argument('--material', action='store_true', help='alpha is a data mask (model textures)')
    ap.add_argument('--blend', type=float, default=1.0, help='model share vs plain Lanczos (0..1)')
    ap.add_argument('--detail', type=float, default=0.0,
                    help='colour-preserving: plain resize + this share of the model fine detail')
    ap.add_argument('--encoder', default='pillow', choices=['pillow', 'texconv'],
                    help='BC encoder (texconv = DirectXTex, work/hdtools/texconv.exe, -bc x)')
    ap.add_argument('--skin-ai', type=float, default=0.0,
                    help='--material: model share on skin (0 = plain resize, 1 = no skin mask)')
    a = ap.parse_args()
    assert 2 <= a.scale <= 8
    if a.model:
        load_model(a.model)
    img, dxgi = load_rgba8(a.dump)
    h, w = img.shape[:2]
    key = os.path.basename(a.dump)[:16]
    top = upscale(img, a.scale, a.sharpen, a.material, a.blend, a.skin_ai, a.detail)
    os.makedirs(a.out, exist_ok=True)
    out = os.path.join(a.out, f'{key}_{w}x{h}_{a.suffix}.dds')
    if a.encoder == 'texconv' and dxgi in BC_FORMATS:
        save_texconv(out, top, dxgi)
    else:
        save_dds(out, mips(top, premultiply=not a.material), dxgi)
    print(out, f'{w}x{h} -> {w * a.scale}x{h * a.scale}')


if __name__ == '__main__':
    main()
