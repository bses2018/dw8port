# SPDX-License-Identifier: GPL-2.0-or-later
"""The two small networks of the outfit converter, run with ncnn (Vulkan graphics card, else processor),
and the picture operations around them in numpy.

outfit_maps:    PC colour + normal map + baked occlusion -> PS4 colour, shine/metal and occlusion maps
outfit_normals: PC normal map (1024) -> smooth 2048 normal map
The .bin files hold learned numbers only: no pictures or models of the game."""
import os, tempfile, time
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
_ncnn = None; _gpu = -1; _nets = {}; _pools = (); device_name = 'the processor'
TILE, PAD = 512, 48  # outfit_normals sees 42 texels around each one: tiles give the same picture with less memory


def start(ncnn, cpu=False):
    global _ncnn, _gpu, _pools, device_name
    _ncnn = ncnn; _gpu = -1 if cpu or ncnn.get_gpu_count() == 0 else ncnn.get_default_gpu_index()
    device_name = ncnn.get_gpu_info(_gpu).device_name() if _gpu >= 0 else 'the processor'
    if _gpu >= 0: d = ncnn.get_gpu_device(_gpu); _pools = (ncnn.VkBlobAllocator(d), ncnn.VkStagingAllocator(d))


def stop():
    """Before the process ends: nets must go before the graphics card does."""
    global _pools
    _nets.clear(); _pools = ()
    if _ncnn is not None and _gpu >= 0: _ncnn.destroy_gpu_instance()


def to_cpu():
    global _gpu, device_name
    _nets.clear(); _gpu = -1; device_name = 'the processor'


def _net(name):
    if name not in _nets:
        n = _ncnn.Net(); n.opt.use_vulkan_compute = _gpu >= 0
        if _gpu >= 0:
            n.set_vulkan_device(_gpu); n.opt.blob_vkallocator = n.opt.workspace_vkallocator = _pools[0]; n.opt.staging_vkallocator = _pools[1]
        if n.load_param(os.path.join(HERE, name + '.param')) or n.load_model(os.path.join(HERE, name + '.bin')): raise RuntimeError(name + ' could not be loaded')
        _nets[name] = n
    return _nets[name]


class _Turn:
    """One converter process at a time on the graphics card; its memory is given back afterwards."""
    def __enter__(self):
        self.f = None
        if _gpu < 0: return
        import msvcrt
        self.f = open(os.path.join(tempfile.gettempdir(), 'dw8dlc-gpu.lock'), 'a+b')
        while True:
            try: self.f.seek(0); msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1); return
            except OSError: time.sleep(.02)

    def __exit__(self, *_):
        if not self.f: return
        import msvcrt
        for p in _pools: p.clear()
        self.f.seek(0); msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1); self.f.close()


def _once(name, a, shape):
    ex = _net(name).create_extractor()
    ex.input('data', _ncnn.Mat(a)); code, out = ex.extract('output')  # Mat only points at a: a must outlive the run
    if code != 0: raise RuntimeError('%s did not run (%d)' % (name, code))
    out = np.array(out)
    if out.shape != shape or not np.isfinite(out).all(): raise RuntimeError('%s gave no usable picture' % name)
    return out


def run(name, a, shape):
    a = np.ascontiguousarray(a, np.float32)
    try: return _once(name, a, shape)
    except RuntimeError:
        if _gpu < 0: raise
        print('@note the graphics card could not run the converter (out of memory?): this outfit and the next ones on the processor', flush=True)
        to_cpu(); return _once(name, a, shape)


def upsample2(a, cubic):
    """CxHxW, twice the size, half-pixel centres, border repeated (cubic: a = -0.75)."""
    w = np.array([[-0.03515625, 0.26171875, 0.87890625, -0.10546875], [-0.10546875, 0.87890625, 0.26171875, -0.03515625]] if cubic else [[0, .25, .75, 0], [0, .75, .25, 0]], np.float32)
    for ax in (1, 2):
        n = a.shape[ax]; i = np.arange(2 * n); b = (i - 1) // 2; r = 0
        for k in range(4):
            if w[:, k].any(): r = r + np.take(a, np.clip(b - 1 + k, 0, n - 1), ax) * w[i % 2, k].reshape((-1, 1) if ax == 1 else (1, -1))
        a = r
    return a


def predict_maps(pc, pcn, geo, gm):
    """-> float32 HxWx7 in 0..255 (colour rgb, shine/G/metal, occlusion); mean of the picture and its mirror."""
    x = np.dstack([pc, pcn[..., :3], geo, gm]).astype(np.float32).transpose(2, 0, 1) / 255; s = (7,) + x.shape[1:]
    m = x[..., ::-1].copy(); m[4] = 1 - m[4]
    with _Turn(): y = run('outfit_maps', x, s); m = run('outfit_maps', m, s)
    return ((y + m[..., ::-1]) / 2).transpose(1, 2, 0) * 255


def predict_normals(rgb):
    """uint8 HxWx3+ -> uint8 2Hx2Wx3. Blue is a constant 255 in every PS4 and PC map, not z."""
    a = rgb[..., :2].astype(np.float32).transpose(2, 0, 1) / 127.5 - 1; h, w = a.shape[1:]; s = np.array([-1, 1], np.float32).reshape(2, 1, 1)
    def f(v):
        o = upsample2(v, True)
        for y0 in range(0, h, TILE):
            for x0 in range(0, w, TILE):
                y1, x1 = min(h, y0 + TILE), min(w, x0 + TILE); ya, xa, yb, xb = max(0, y0 - PAD), max(0, x0 - PAD), min(h, y1 + PAD), min(w, x1 + PAD)
                r = run('outfit_normals', v[:, ya:yb, xa:xb], (2, 2 * (yb - ya), 2 * (xb - xa)))
                o[:, 2 * y0:2 * y1, 2 * x0:2 * x1] += r[:, 2 * (y0 - ya):2 * (y1 - ya), 2 * (x0 - xa):2 * (x1 - xa)]
        return o
    with _Turn(): y = (f(a) + f(a[..., ::-1] * s)[..., ::-1] * s) / 2
    xy = ((y.transpose(1, 2, 0) + 1) * 127.5).round().clip(0, 255).astype(np.uint8)
    return np.dstack([xy, np.full(xy.shape[:2], 255, np.uint8)])


def _box5(a):
    for ax in (0, 1):
        p = np.pad(a, [(2, 2) if k == ax else (0, 0) for k in range(a.ndim)]); n = a.shape[ax]
        a = sum(np.take(p, np.arange(k, k + n), ax) for k in range(5))
    return a


def clean(pm, gm):
    """Metal without per-texel raggedness, and texels no triangle uses filled from their neighbours (the
    network invents values there and the mip levels would mix them in)."""
    x = pm.astype(np.float32).copy(); g = (gm > 0).astype(np.float32); u = g > 0
    m = _box5(x[..., 5] * g) / np.maximum(_box5(g), 1e-4); x[..., 5] = np.where(u, m, x[..., 5])
    half = lambda a: (a[:, 0::2, 0::2] + a[:, 1::2, 0::2] + a[:, 0::2, 1::2] + a[:, 1::2, 1::2]) / 4
    x = x.transpose(2, 0, 1); lv = [(x * g, g[None])]
    while min(lv[-1][1].shape[1:]) > 1: lv.append((half(lv[-1][0]), half(lv[-1][1])))
    f = lv[-1][0] / np.maximum(lv[-1][1], 1e-6)
    for a, w in reversed(lv[:-1]): f = np.where(w > 0, a / np.maximum(w, 1e-6), upsample2(f, False))
    return f.transpose(1, 2, 0)
