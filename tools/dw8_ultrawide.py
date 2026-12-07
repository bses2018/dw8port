"""Non-16:9 output (21:9, 32:9, 16:10) for Dynasty Warriors 8: the game patches (ultrawide agent, 2026-11-06).

Used by dw8_patches.py (`hud=centred|stretched` together with `scene=WxH`); nothing here runs for
a 16:9 size unless asked. The resolution patch already sizes every target, viewport and camera
preset from W x H; what it leaves at 16:9 is:

3D projection (Hor+): the battle camera's aspect is the preset viewport's w/h (view setup 0x967ca0:
  vdivss at 0x967d22 / 0x967ec2 -> SetPerspective 0xb85560 -> camera +0x14c -> projection
  0xb84d90), so it already widens with the presets. The camera constructors (0x9789a0, 0x978ba0,
  0x9790xx) load a 16/9 constant from their parameter tables (ASPECT_TABLES) and the event /
  cutscene view resets write 16/9 (32/9 for the two 1920x540 split views) as immediates
  (ASPECT_IMMEDIATES): all become W/H (2W/H). The vertical FOV stays the game's; for a narrower
  aspect (16:10) the menu's FOV scale keeps the horizontal FOV instead (ucport_aspect.h).

2D (HUD, menus, text, movies: a 1920x1080 layout): the two resolution caves map 1920x1080 units to
  the whole target, which stretches the HUD on a wide screen. Here the 2D unit space becomes
  Wv x Hv = the output's aspect at 1080 lines (2560x1080 at 21:9, 3840x1080 at 32:9, 1920x1200 at
  16:10), and the layout's 1920x1080 is placed in its middle (hud=centred: a 16:9 safe area, movies
  and full-screen menus pillarboxed) or stretched over it (hud=stretched: the old behaviour):
  - 2D constant {2/w, -2/h, -1, 1} at 0xb3d95a: {2/Wv, -2/Hv} (cave A) and the x/y offsets
    inserted at 0xb3d9aa from data constants: {-1920/Wv, 1080/Hv} (cave B), only when the viewport
    is the full render size (offscreen 2D keeps its own size, as before).
  - screen scissor at 0xb3d9ed: virtual rect * (W/Wv, H/Hv) + the safe area's offset (cave C).
  - world-to-screen for overlays (0x96ee27: markers, over-head health bars in layout units): the x
    constant 0xf60fe0 = 0.5*Wv/W and y 0xf60fe4 = -0.5*Hv/H give ndc * {Wv/2, -Hv/2}; the offsets,
    which the game takes from the same x constant times the viewport, are made from their own
    constants in cave D: w * 0.5*1920/W and h * 0.5*1080/H (960, 540 for a full view; exact for any
    aspect, where the previous patch's y offset was only exact at 16:9).
  The movie caves (a 1920x1080 quad for a full-size target) are unchanged: centred they pillarbox.

Caves live in the zero padding after the movie caves (UW_AREA); each site's original bytes are
checked. See work/agents/ultrawide.md.
"""
import math
import struct

ASPECT_169 = 0x3FE38E39     # 16/9 as a float
ASPECT_329 = 0x40638E39     # 32/9: the two-player split views (1920x540 each)
# Camera parameter tables {.., near, far, aspect, 1.0} read by the view constructors
# (0x978a04 -> 0xf612c4, 0x978c07 -> 0xf612dc, 0x979132 -> 0xf612f0): the float address.
ASPECT_TABLES = [0xF612C4, 0xF612DC, 0xF612F0]
# mov dword [view+0x1cc], 16/9 (= camera +0x14c) at event start/end, after the view heights of
# dw8_patches.VIEW_HEIGHTS: (immediate address, original)
ASPECT_IMMEDIATES = [
    (0x7302D8, ASPECT_169), (0x7305AA, ASPECT_169), (0x731240, ASPECT_169), (0x740973, ASPECT_169),
    (0x73125D, ASPECT_329),
]

UW_AREA = (0x1123D80, 0x1124000)    # zero padding after dw8_patches.MOVIE_AREA, before CAVE_AREA
CAVE_A = 0x1123D80                  # 2D constant scale (0x50 code + data)
CAVE_B = 0x1123E00                  # 2D constant offsets
CAVE_C = 0x1123E60                  # 2D screen scissor
CAVE_D = 0x1123F40                  # overlay screen matrix offsets

# (site, original bytes, return address)
SITE_A = (0xB3D95A, 'c4c17a2acf c4c17a2ac6 c5fa1015c8344300 c5fa101dc4344300 c5e25ec0 c5ea5ec9', 0xB3D97C)
SITE_B = (0xB3D9AA, 'c4e3792105 88344300 20 c4e3792105 82344300 30', 0xB3D9BE)
SITE_C = (0xB3D9ED, '488b706c 4c8b4074 bf50ac0000 49037d10 418d0c30 49c1e820 4889f2 48c1ea20 4101d0 eb1a',
          0xB3DA2C)
SITE_D = (0x96EE6F, 'c5fa1193e0010000', 0x96EE83)
SCREEN_MATRIX = 0xF60FE0            # {0.5, -0.5}: dw8_patches.SCREEN_MATRIX

HUD_MODES = ('centred', 'stretched')


class Layout:
    """The 2D unit space and the 1920x1080 layout's place in it for a W x H output."""

    def __init__(self, w, h, mode):
        if mode not in HUD_MODES:
            raise ValueError(f'hud mode {mode!r}: one of {HUD_MODES}')
        self.w, self.h, self.mode = w, h, mode
        self.aspect = w / h
        if mode == 'stretched':
            self.wv, self.hv = 1920.0, 1080.0
        elif self.aspect >= 16 / 9:
            self.wv, self.hv = 1080.0 * w / h, 1080.0
        else:
            self.wv, self.hv = 1920.0, 1920.0 * h / w
        # 2D unit -> pixel: x * sx + ox (stretched: sx != sy; centred: sx == sy, the safe area offset)
        self.sx, self.sy = w / self.wv, h / self.hv
        self.ox, self.oy = (self.wv - 1920.0) / 2 * self.sx, (self.hv - 1080.0) / 2 * self.sy
        # The 2D constant's offsets (layout x = 0 -> ndc -1920/Wv; y = 0 -> ndc 1080/Hv)
        self.ndc_x, self.ndc_y = -1920.0 / self.wv, 1080.0 / self.hv

    def __str__(self):
        return (f'{self.w}x{self.h} ({self.aspect:.3f}:1), 2D units {self.wv:g}x{self.hv:g}, '
                f'layout {self.mode} at +({self.ox:g}, {self.oy:g}) px')


class Asm:
    """A few x86-64 forms with rip-relative data in a cave: code first, then the data words."""

    def __init__(self, base):
        self.base = base
        self.code = bytearray()
        self.fixups = []        # (code offset of the disp32, data name, instruction end offset)
        self.labels = {}
        self.jumps = []         # (offset of the rel8, label)
        self.data = []          # (name, bytes)

    def at(self):
        return self.base + len(self.code)

    def emit(self, hexbytes):
        self.code += bytes.fromhex(hexbytes.replace(' ', ''))

    def rip(self, prefix, name, suffix=''):
        """prefix + disp32(name) + suffix, the displacement from the instruction's end."""
        self.emit(prefix)
        self.fixups.append((len(self.code), name, len(self.code) + 4 + len(bytes.fromhex(suffix))))
        self.code += b'\0\0\0\0'
        self.emit(suffix)

    def jne(self, label):
        self.emit('75')
        self.jumps.append((len(self.code), label))
        self.code += b'\0'

    def label(self, name):
        self.labels[name] = len(self.code)

    def jmp(self, target):
        self.emit('e9')
        self.code += struct.pack('<i', target - (self.at() + 4))

    def value(self, name, raw):
        self.data.append((name, raw))

    def f32(self, name, value):
        self.value(name, struct.pack('<f', value))

    def u32(self, name, value):
        self.value(name, struct.pack('<I', value))

    def build(self):
        while len(self.code) % 16:
            self.code += b'\xcc'
        offsets, blob = {}, bytearray()
        for name, raw in self.data:
            offsets[name] = len(self.code) + len(blob)
            blob += raw
        for at, name, end in self.fixups:
            struct.pack_into('<i', self.code, at, offsets[name] - end)
        for at, label in self.jumps:
            rel = self.labels[label] - (at + 1)
            assert 0 <= rel < 128, (label, rel)
            self.code[at] = rel
        return bytes(self.code + blob)


def cave_a(lay):
    """2D constant scale: {2/Wv, -2/Hv} for a full-size viewport (r14d = w, r15d = h), else 2/w, -2/h."""
    a = Asm(CAVE_A)
    a.emit('c4c17a2acf')                    # vcvtsi2ss xmm1, xmm0, r15d   (h)
    a.emit('c4c17a2ac6')                    # vcvtsi2ss xmm0, xmm0, r14d   (w)
    a.rip('c5f82e05', 'w')                  # vucomiss xmm0, [w]
    a.jne('keep')
    a.rip('c5f82e0d', 'h')                  # vucomiss xmm1, [h]
    a.jne('keep')
    a.rip('c5fa1005', 'wv')                 # vmovss xmm0, [Wv]
    a.rip('c5fa100d', 'hv')                 # vmovss xmm1, [Hv]
    a.label('keep')
    a.rip('c5fa1015', 'm2')                 # vmovss xmm2, [-2.0]
    a.rip('c5fa101d', 'p2')                 # vmovss xmm3, [2.0]
    a.emit('c5e25ec0')                      # vdivss xmm0, xmm3, xmm0
    a.emit('c5ea5ec9')                      # vdivss xmm1, xmm2, xmm1
    a.jmp(SITE_A[2])
    for name, v in (('w', lay.w), ('h', lay.h), ('wv', lay.wv), ('hv', lay.hv), ('m2', -2.0), ('p2', 2.0)):
        a.f32(name, v)
    return a.build()


def cave_b(lay):
    """2D constant offsets (z, w): the layout's for a full-size viewport, else the game's -1, 1."""
    a = Asm(CAVE_B)
    a.emit('4181fe' + struct.pack('<I', lay.w).hex())    # cmp r14d, W
    a.jne('keep')
    a.emit('4181ff' + struct.pack('<I', lay.h).hex())    # cmp r15d, H
    a.jne('keep')
    a.rip('c4e3792105', 'zx', '20')         # vinsertps xmm0, xmm0, [ndc_x], 0x20
    a.rip('c4e3792105', 'zy', '30')         # vinsertps xmm0, xmm0, [ndc_y], 0x30
    a.jmp(SITE_B[2])
    a.label('keep')
    a.rip('c4e3792105', 'm1', '20')         # vinsertps xmm0, xmm0, [-1.0], 0x20
    a.rip('c4e3792105', 'p1', '30')         # vinsertps xmm0, xmm0, [1.0], 0x30
    a.jmp(SITE_B[2])
    for name, v in (('zx', lay.ndc_x), ('zy', lay.ndc_y), ('m1', -1.0), ('p1', 1.0)):
        a.f32(name, v)
    return a.build()


def cave_c(lay):
    """Screen scissor: a full-size viewport's rect (2D units) scaled and offset into pixels."""
    a = Asm(CAVE_C)
    a.emit('488b706c')                      # mov rsi, [rax+0x6c]   {x, y}
    a.emit('4c8b4074')                      # mov r8, [rax+0x74]    {w, h}
    a.emit('4889f2')                        # mov rdx, rsi
    a.emit('48c1ea20')                      # shr rdx, 32           edx = y
    a.emit('418d0c30')                      # lea ecx, [r8+rsi]     ecx = x + w
    a.emit('49c1e820')                      # shr r8, 32            r8d = h
    a.emit('4101d0')                        # add r8d, edx          r8d = y + h
    a.emit('c5fa2a4064')                    # vcvtsi2ss xmm0, xmm0, [rax+0x64]  viewport w
    a.rip('c5f82e05', 'w')                  # vucomiss xmm0, [W]
    a.jne('keep')
    a.emit('c5fa2a4068')                    # vcvtsi2ss xmm0, xmm0, [rax+0x68]  viewport h
    a.rip('c5f82e05', 'h')                  # vucomiss xmm0, [H]
    a.jne('keep')
    a.emit('c5fa2ac6')                      # vcvtsi2ss xmm0, xmm0, esi
    a.emit('c5f22aca')                      # vcvtsi2ss xmm1, xmm1, edx
    a.emit('c5ea2ad1')                      # vcvtsi2ss xmm2, xmm2, ecx
    a.emit('c4c1622ad8')                    # vcvtsi2ss xmm3, xmm3, r8d
    a.rip('c5fa5905', 'sx')                 # vmulss xmm0, xmm0, [sx]
    a.rip('c5ea5915', 'sx')                 # vmulss xmm2, xmm2, [sx]
    a.rip('c5f2590d', 'sy')                 # vmulss xmm1, xmm1, [sy]
    a.rip('c5e2591d', 'sy')                 # vmulss xmm3, xmm3, [sy]
    a.rip('c5fa5805', 'ox')                 # vaddss xmm0, xmm0, [ox]
    a.rip('c5ea5815', 'ox')                 # vaddss xmm2, xmm2, [ox]
    a.rip('c5f2580d', 'oy')                 # vaddss xmm1, xmm1, [oy]
    a.rip('c5e2581d', 'oy')                 # vaddss xmm3, xmm3, [oy]
    a.emit('c5fa2df0')                      # vcvtss2si esi, xmm0
    a.emit('c5fa2dd1')                      # vcvtss2si edx, xmm1
    a.emit('c5fa2dca')                      # vcvtss2si ecx, xmm2
    a.emit('c57a2dc3')                      # vcvtss2si r8d, xmm3
    a.label('keep')
    a.emit('bf50ac0000')                    # mov edi, 0xac50
    a.emit('49037d10')                      # add rdi, [r13+0x10]
    a.jmp(SITE_C[2])                        # the setScreenScissor call
    for name, v in (('w', lay.w), ('h', lay.h), ('sx', lay.sx), ('sy', lay.sy), ('ox', lay.ox), ('oy', lay.oy)):
        a.f32(name, v)
    return a.build()


def cave_d(lay):
    """Overlay screen matrix offsets: w * 0.5*1920/W and h * 0.5*1080/H (layout units)."""
    a = Asm(CAVE_D)
    a.emit('c5fa109368020000')              # vmovss xmm2, [rbx+0x268]      viewport w
    a.rip('c5ea5915', 'kx')                 # vmulss xmm2, xmm2, [kx]
    a.emit('c5fa1193e0010000')              # vmovss [rbx+0x1e0], xmm2      x offset
    a.rip('c5e2590d', 'ky')                 # vmulss xmm1, xmm3, [ky]       xmm3 = viewport h
    a.emit('c5fa118be4010000')              # vmovss [rbx+0x1e4], xmm1      y offset
    a.jmp(SITE_D[2])
    a.f32('kx', 0.5 * 1920 / lay.w)
    a.f32('ky', 0.5 * 1080 / lay.h)
    return a.build()


def check(image, at, original, what):
    original = bytes.fromhex(original.replace(' ', ''))
    if bytes(image[at:at + len(original)]) != original:
        raise SystemExit(f'{what} at {at:#x}: unexpected {bytes(image[at:at + len(original)]).hex(" ")}')
    return len(original)


def hook(desc, site, original, cave):
    """A jmp to the cave in place of the site's instructions (the rest int3)."""
    jump = b'\xe9' + struct.pack('<i', cave - (site + 5))
    return (f"{desc} jump", site, jump + b'\xcc' * (len(bytes.fromhex(original.replace(' ', ''))) - 5))


def patches(image, w, h, mode):
    """The patch list (description, offset, bytes) for a W x H output with the HUD mode."""
    lay = Layout(w, h, mode)
    if any(image[UW_AREA[0]:UW_AREA[1]]):
        raise SystemExit(f'ultrawide cave area {UW_AREA[0]:#x} is not empty')
    out = []
    # 3D: the hard-coded aspects.
    aspect = struct.pack('<f', w / h)
    for at in ASPECT_TABLES:
        check(image, at, struct.pack('<I', ASPECT_169).hex(), 'camera table aspect')
        out.append((f"camera table aspect {at:#x}", at, aspect))
    for at, original in ASPECT_IMMEDIATES:
        # mov dword [reg+0x1cc], imm32: the immediate is the instruction's last 4 bytes
        if image[at - 6] != 0xC7 or bytes(image[at - 4:at]) != b'\xcc\x01\x00\x00':
            raise SystemExit(f'view aspect immediate at {at:#x}: unexpected {bytes(image[at - 6:at + 4]).hex(" ")}')
        check(image, at, struct.pack('<I', original).hex(), 'view aspect immediate')
        value = 2 * w / h if original == ASPECT_329 else w / h
        out.append((f"view aspect immediate {at:#x}", at, struct.pack('<f', value)))
    # 2D: the caves and their hooks.
    for desc, site, build, cave, limit in (("2D constant scale", SITE_A, cave_a, CAVE_A, CAVE_B),
                                           ("2D constant offsets", SITE_B, cave_b, CAVE_B, CAVE_C),
                                           ("2D scissor", SITE_C, cave_c, CAVE_C, CAVE_D),
                                           ("overlay screen offsets", SITE_D, cave_d, CAVE_D, UW_AREA[1])):
        at, original, back = site
        check(image, at, original, desc)
        code = build(lay)
        assert cave + len(code) <= limit, (desc, hex(cave + len(code)))
        out.append((f"{desc} cave", cave, code))
        out.append(hook(desc, at, original, cave))
    # Overlay screen matrix scales (the offsets come from cave D).
    if struct.unpack_from('<ff', image, SCREEN_MATRIX) != (0.5, -0.5):
        raise SystemExit(f'screen matrix constants at {SCREEN_MATRIX:#x}: unexpected')
    out.append(("screen matrix scale", SCREEN_MATRIX, struct.pack('<ff', 0.5 * lay.wv / w, -0.5 * lay.hv / h)))
    return out


def fov_factor(w, h, fov_deg=60.0):
    """The FOV scale that keeps 16:9's horizontal FOV on a narrower output (1.0 at 16:9 and wider)."""
    aspect = w / h
    if aspect >= 16 / 9:
        return 1.0
    half = math.radians(fov_deg / 2)
    return 2 * math.degrees(math.atan(math.tan(half) * (16 / 9) / aspect)) / fov_deg


if __name__ == '__main__':
    import sys
    for arg in sys.argv[1:]:
        w, h = (int(v) for v in arg.split('x'))
        for mode in HUD_MODES:
            print(Layout(w, h, mode), f'fov x{fov_factor(w, h):.4f}')
