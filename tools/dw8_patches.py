"""Write a patch file (BBPATCH2, src/probe.c apply_patches) for Dynasty Warriors 8 (CUSA00365).

Usage: python dw8_patches.py <converted out dir> <patches.bin> [render=WxH] [display=WxH]
  render=WxH   the engine's render size (graphics device config: the second size pair)
  targets=WxH  render targets created with literal 1920x1080 sizes (scene targets and others)
  display=WxH  the display buffers (the first pair: front buffers handed to VideoOut)
  fps=N        N FPS (30-360) with the game speed kept (see FPS_AREA)
  scene=WxH    hard-coded viewports, camera presets and screen-fraction divisors
  fov          a live field-of-view scale the menu sets (see FOV_SCALE)
  physics120   with fps>60: cloth updates fed a fixed 1/60 get the logic frame's dt (see physics120_patches)
  physics120probe  physics120 + counters on the cloth solver (read with tools/dw8_live.py read)
  physics120hz[=N]  cloth substep rate raised to N Hz (default: the fps), see physics120hz_patches
  fpsx=a,b,..  frame-rate test switches (also env DW8_FPSX), all OFF by default; see FPSX. New 2026-12-21:
               ai60 (the AI tick only on step frames), offscreen60 (the off-screen unit simulation
               only on step frames), logic60 (both), noaiclock (battle counter every frame again),
               probe (AI tick counters for DW8_FPS_PROBE)
               sched60 = schedai,schedoff,schedcd (only the counter-scheduled decisions and tick
               countdowns skip step-0 frames; ai60 / logic60 broke the game in the 2026-12-21 test,
               see the notes above SCHED_CAVE)
               2026-12-22 (notes above EV_CAVE):
               sched60e = schedai,schedoff,schedev,evstep (the 60 Hz AI schedulers with event scenes
               left as in the default build); schedev (the sched / gate caves pass through while an
               event scene is set up, loading, playing or ending; not the schedoff ones); evstep (an event's actor table reads
               the real vsync, not the 0/1 step, when the scene starts); schedxMASK (hex: leave the
               schedai sites of that mask out, for bisecting; bits in the notes above EV_CAVE)
               DEFAULT since 2026-12-22: with fps above 60, sched60e is on unless a scheduler / AI
               test token is given; nosched60e leaves it out (see fps_default_tokens)
               2026-12-23 (notes above SCENE_DT_CAVE), evdt and evcap on by default:
               galdt (gallery event viewer only: the playing scene's dt is the frame's dt every
               frame, not the one sample latched at scene start); evdt (the same for every scene,
               in stage too)
               evcap (2026-12-24, notes above CAP_FLAG): the port can switch the logic to exactly 60 FPS
               while a cutscene plays (it slows its vblank to 60 Hz at the same time)
  hud=centred|stretched  with scene=WxH of another aspect than 16:9: Hor+ projection and the HUD
               layout centred in a 16:9 area or stretched (tools/dw8_ultrawide.py)
Every patch checks the original bytes in the converted image (boot.bin) first and refuses to
write anything that does not match, so a wrong offset or a different eboot fails loudly.

The graphics device of KTGL is created from a config built on the stack at 0x921085 (main
init): {display 1920x1080, 3 buffers, ...} then {render 1920x1080, ...}, heap sizes, flags.
"""
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import disasm  # noqa: E402
import dw8_ultrawide  # noqa: E402  (non-16:9 outputs: hud=)
import dw8_native_menu  # noqa: E402  (graphicstab: the game's own menu entries)

# (description, instruction address, immediate offset in the instruction, original value)
# Each size is a pair (width, height). 'display' and 'render' are the graphics device config;
# 'targets' are render targets created with literal sizes: `mov esi, 1920; mov edx, 1080; call`.
SIZE_SITES = {
    'display': [[("display width", 0x921085, 6, 1920), ("display height", 0x92108F, 6, 1080)]],
    'render': [[("render width", 0x9210D5, 6, 1920), ("render height", 0x9210DF, 6, 1080)]],
    'targets': [
        [("scene targets width (0x6ead20)", 0x6E7AFC, 1, 1920), ("scene targets height", 0x6E7B01, 1, 1080)],
        [("target width (0x95b650)", 0x97FCF6, 1, 1920), ("target height", 0x97FCFB, 1, 1080)],
        [("texture 0 width (0xb46a50)", 0x6A3299, 1, 1920), ("texture 0 height", 0x6A329E, 1, 1080)],
        [("texture 1 width (0xb46a50)", 0x6A32DB, 1, 1920), ("texture 1 height", 0x6A32E0, 1, 1080)],
        [("texture 2 width (0xb46a50)", 0x6A331E, 1, 1920), ("texture 2 height", 0x6A3323, 1, 1080)],
    ],
}
# The opcode bytes each kind of site starts with (mov [rbp-x], imm32 / mov esi|edx, imm32).
OPCODES = {6: (b'\xc7\x85',), 1: (b'\xbe', b'\xba')}

# The scene size the game hard-codes besides the targets: (description, address, format), each
# holding a (width, height) pair, patched in place ('<II' ints or '<ff' floats).
SCENE_SITES = [
    # Full-screen viewports {w, h, x, y, zmin, zmax} for the SetViewport at 0xb3b840:
    # movabs rax, (1080 << 32) | 1920 after the per-view loops of the frame.
    ("frame viewport (0x557ae2)", 0x557AE4, '<II'),
    ("frame viewport (0x5593fb)", 0x5593FD, '<II'),
    # Not patched (2026-10-20): the rectangles {0, 0, 1920, 1080} at 0xdeedf0 / 0xdeee10 are the
    # quads of full-screen textured 2D draws (0x9277a5: the movie texture to the screen;
    # 0x928008), not clears. The 2D constant cave already maps 1920x1080 units to the full
    # target, so 3840x2160 here drew the movies twice too large (their top-left quarter).
    # Camera presets {fov, near, far, x, y, w, h} (0x967e78, 0x96820d, 0x96faf0): the scene
    # views' viewports.
    ("camera preset 0", 0xDF8F04, '<ff'),
    ("camera preset 1", 0xDF8F20, '<ff'),
    ("camera preset (0xdf8f60)", 0xDF8F74, '<ff'),
    # Viewport / (1920, 1080): screen fractions for shader constants, after GetViewport 0xb3b800.
    ("viewport fraction (0x945b9d)", 0xF5F7B8, '<ff'),
    ("viewport fraction (0x95c514)", 0xF60E78, '<ff'),
    ("viewport fraction (0x981218)", 0xF61490, '<ff'),
]
# Camera viewports initialised with immediates: mov dword [reg+w], 1920.0 ; mov dword [reg+h],
# 1080.0 (the imm32 is the instruction's last 4 bytes): (description, w insn, w size, h insn,
# h size). Event/cutscene cameras copy only x, y, w into the view (0x9804bc), so a view left at
# the default 1080.0 height drew cutscenes and the pause backdrop in the top half.
CAMERA_IMMEDIATES = [
    ("view viewport init (0x978adc)", 0x978ADC, 10, 0x978AE6, 10),
    ("view viewport init (0x978cc6)", 0x978CC6, 10, 0x978CD0, 10),
    ("view viewport init (0x9791f1)", 0x9791F1, 10, 0x9791FB, 10),
    ("camera viewport init (0x866a14)", 0x866A14, 10, 0x866A1E, 10),
    ("camera viewport init (0x85242c)", 0x85242C, 10, 0x852436, 10),
    ("camera viewport init (0x86e3a4)", 0x86E3A4, 11, 0x86E3AF, 11),
]
# The main view's height alone, set when events/cutscenes start and end (with the 16:9 aspect at
# +0x1cc): mov dword [view+0x2ec], 1080.0 (540.0 for two-player split screen). Found with
# UC_WATCH=148e860:2ec. (description, insn, original height; the imm32 is at insn + 6)
VIEW_HEIGHTS = [
    ("event view height (0x7302c8)", 0x7302C8, 1080.0),
    ("event view height (0x73059a)", 0x73059A, 1080.0),
    ("event view height (0x731230)", 0x731230, 1080.0),
    ("event view height (0x740963)", 0x740963, 1080.0),
    ("split-screen view height (0x73124d)", 0x73124D, 540.0),
]
# Two-player split screen (splitscreen agent, 2026-11-06): the view setup 0x967ca0 (split != 0)
# reads two presets {fov, near, far, x, y, w, h} at 0xdf8eb0 (top: {0, 0, 1920, 540}) and
# 0xdf8ecc (bottom: {0, 540, 1920, 540}) and copies x, y, w, h straight into each view's
# viewport (split == 0 uses the three 1920x1080 presets that follow, in SCENE_SITES). They were
# left at 1920x540 at larger sizes while the view height at 0x73124d already said H/2, so each
# player's view filled only a 1920 x H/2 corner of the W x H targets: a quarter of a 4K screen.
# (description, address of {x, y, w, h}, original, new for W x H)
SPLIT_PRESETS = [
    ("split-screen view top (0xdf8ebc)", 0xDF8EBC, (0, 0, 1920, 540), lambda w, h: (0, 0, w, h / 2)),
    ("split-screen view bottom (0xdf8ed8)", 0xDF8ED8, (0, 540, 1920, 540), lambda w, h: (0, h / 2, w, h / 2)),
]

# The 2D (HUD, menus, text) layout is in 1920x1080 units. On PS4 the 2D draws set a viewport of
# the whole target and the device's viewport apply (0xb3d4b0) derives the 2D shader constant
# {2/w, -2/h, -1, 1} and the screen scissor from it, so on a larger target the HUD sat in the
# top-left 1920x1080. Two caves in the zero padding at the end of the text segment (nothing
# refers to it) keep the virtual 1920x1080 whenever the viewport is the full render size;
# offscreen 2D (the 512x512 minimap texture) keeps its own size. Assembled with llvm-mc.
# (description, site, original bytes at the site, return address, cave, code, jmp offset, data)
# The data (floats, appended after the code at +code length) is filled per resolution.
CAVES = [
    # 0xb3d95a: vcvtsi2ss xmm1, xmm0, r15d ; vcvtsi2ss xmm0, xmm0, r14d        (h, w)
    #   vucomiss xmm0, [rw] ; jne keep ; vucomiss xmm1, [rh] ; jne keep
    #   vmovss xmm0, [1920.0] ; vmovss xmm1, [1080.0]
    # keep: vmovss xmm2, [-2.0] ; vmovss xmm3, [2.0] ; vdivss xmm0, xmm3, xmm0
    #   vdivss xmm1, xmm2, xmm1 ; jmp 0xb3d97c
    ("2D constant", 0xB3D95A, 'c4c17a2acfc4c17a2ac6c5fa1015c8344300c5fa101dc4344300c5e25ec0c5ea5ec9',
     0xB3D97C, 0x1124000,
     'c4c17a2acfc4c17a2ac6c5f82e053e000000751ac5f82e0d380000007510c5fa'
     '100532000000c5fa100d2e000000c5fa10152a000000c5fa101d26000000c5e2'
     '5ec0c5ea5ec9e9000000000f1f440000', 0x46,
     lambda w, h: (w, h, 1920, 1080, -2, 2)),
    # 0xb3d9ed (scissor enabled): rsi = [rax+0x6c] {x, y}, r8 = [rax+0x74] {w, h};
    #   edx = y ; ecx = x + w ; r8d = y + h
    #   if viewport [rax+0x64], [rax+0x68] == render size: scale esi, edx, ecx, r8d by
    #   (w / 1920, h / 1080) (vcvtsi2ss, vmulss, vcvtss2si)
    #   mov edi, 0xac50 ; add rdi, [r13+0x10] ; jmp 0xb3da2c (setScreenScissor call)
    ("2D scissor", 0xB3D9ED, '488b706c4c8b4074bf50ac000049037d10418d0c3049c1e8204889f248c1ea204101d0eb1a',
     0xB3DA2C, 0x1124080,
     '488b706c4c8b40744889f248c1ea20418d0c3049c1e8204101d0c5fa2a4064c5'
     'f82e05690000007550c5fa2a4068c5f82e055e0000007541c5fa2ac6c5f22aca'
     'c5ea2ad1c4c1622ad8c5fa590547000000c5ea59153f000000c5f2590d3b0000'
     '00c5e2591d33000000c5fa2df0c5fa2dd1c5fa2dcac57a2dc3bf50ac00004903'
     '7d10e900000000660f1f840000000000', 0x82,
     lambda w, h: (w, h, w / 1920, h / 1080)),
]
CAVE_AREA = (0x1124000, 0x1124120)

# Movies (sceAvPlayer, pre-rendered cutscenes): two movie functions each draw the frame into a
# texture of the movie's size (1280x720) and then that texture to the screen. All four draws make
# their quad the size of the target they draw to, in pixels: {0, 0, target width (u16 +0x20), height (+0x22)}, UV 0..1.
# On the full-size target the 2D caves above make 2D units 1920x1080, so at 4K the movie was
# drawn twice too large from the top-left (only its top-left quarter visible: "zoomed in").
# Like the 2D constant cave: a target of the render size gets a 1920x1080 quad; any other size
# (offscreen) keeps its own. (description, site, original bytes, cave, code builder)
# Diagnostics: each cave also records the last target size it saw (u16 w, u16 h) and its number
# (u8) in the cheat block's spare bytes (MOVIE_SEEN, writable; read live with tools/dw8_live.py).
MOVIE_SEEN = 0x1123010


def _movie_seen(at, w_reg, h_reg, index):
    # mov word [rip+d], w_reg ; mov word [rip+d], h_reg ; mov byte [rip+d], index (at: address)
    regs = {'ecx': 0x0D, 'eax': 0x05, 'edx': 0x15}
    code = b'\x66\x89' + bytes([regs[w_reg]]) + struct.pack('<i', MOVIE_SEEN - (at + 7))
    code += b'\x66\x89' + bytes([regs[h_reg]]) + struct.pack('<i', MOVIE_SEEN + 2 - (at + 14))
    code += b'\xc6\x05' + struct.pack('<i', MOVIE_SEEN + 4 - (at + 21)) + bytes([index])
    return code


def _movie_cave_a(w, h, cave, index):
    # src rax; w -> ecx, h -> eax; stores [rbp-0x68], [rbp-0x64]
    head = bytes.fromhex('0fb74820 0fb74022')
    return (head + _movie_seen(cave + len(head), 'ecx', 'eax', index) +
            b'\x81\xf9' + struct.pack('<I', w) +
            b'\x75\x11' + b'\x3d' + struct.pack('<I', h) + b'\x75\x0a' +
            bytes.fromhex('b980070000 b838040000 894d98 89459c'))


def _movie_cave_b(w, h, cave, index):
    # src rcx; w -> edx, h -> ecx; stores [rbp-0x88], [rbp-0x84]
    head = bytes.fromhex('0fb75120 0fb74922')
    return (head + _movie_seen(cave + len(head), 'edx', 'ecx', index) +
            b'\x81\xfa' + struct.pack('<I', w) +
            b'\x75\x12' + b'\x81\xf9' + struct.pack('<I', h) + b'\x75\x0a' +
            bytes.fromhex('ba80070000 b938040000 899578ffffff 898d7cffffff'))


MOVIE_CAVES = [
    ("movie quad (0xc4be8b)", 0xC4BE8B, '0fb748 20 894d98 0fb740 22 89459c', 0x1123C00, _movie_cave_a),
    ("movie quad (0xc4e03b)", 0xC4E03B, '0fb748 20 894d98 0fb740 22 89459c', 0x1123C60, _movie_cave_a),
    ("movie quad (0xc4c0b2)", 0xC4C0B2, '0fb751 20 899578ffffff 0fb749 22 898d7cffffff', 0x1123CC0,
     _movie_cave_b),
    ("movie quad (0xc4e223)", 0xC4E223, '0fb751 20 899578ffffff 0fb749 22 898d7cffffff', 0x1123D20,
     _movie_cave_b),
]
MOVIE_AREA = (0x1123C00, 0x1123D80)

# ---- Frame rate (fps=120): the game runs one logic frame per vblank (the port's vblank at 120 Hz,
# UC_VBLANK_HZ) and scales its steps by the int "vsync interval" global (frames per 60 Hz tick;
# 1 at 60 FPS, 2 at 30). At 120 FPS a step is half a 60 Hz tick:
#  - float uses (85 sites: vcvtsi2ss of the global, motion/physics) load dt = vsync * 60/fps;
#  - the global itself becomes a per-frame integer step that averages vsync * 60/fps
#    (acc += 60 * vsync; step = acc / fps; acc %= fps), so the ~700 integer timers (mission timer, HUD,
#    countdowns) keep 60 Hz; the real vsync lives in the cave for the limiter and the divisions;
#  - the "frames per second" globals (setters at 0xa181e0 / 0xa18230) say 120.
# The step is updated at the start of every logic frame (FPS_FRAME). Cf. zmod (PC): fractional dt for the FILD sites, gated timers.
FPS_AREA = (0x1122000, 0x1123000)  # zero padding at the end of the text segment, unreferenced
VSYNC = 0x113F83C                   # the game's int vsync interval
FPS_DATA = 0x1122000                # +0 real vsync, +4 accumulator, +8 float dt, +12 float 60/fps
FPS_TICK = 0x1122040                # the per-frame hook
FPS_STUBS = 0x1122100               # one stub per float site
# Variable frame pacing (the menu's "Frame pacing: Variable"): the hook's time-based path, after the
# float stubs (they end at 0x1122730). See fps_variable_code.
FPS_VAR = 0x1122800
# The game's one-logic-frame function: FrameStepLoop runs it in battle (0x9226cd/0x922704), the
# main thread in menus (0x760355; the pause menu stops FrameStepLoop's loop).
FPS_FRAME = 0x921EB0
# vcvtsi2ss xmmN, xmmM, r64 (5 bytes) of the global: (address, N)
FPS_FLOAT_SITES = [
    (0x575955, 0), (0x575A35, 1), (0x575D3E, 0), (0x575D90, 0), (0x576119, 0), (0x583F05, 1),
    (0x584B13, 0), (0x5850C5, 0), (0x5875CB, 2), (0x587657, 2), (0x5879DE, 2), (0x5894C7, 1),
    (0x58958A, 0), (0x5896F9, 0), (0x5897CC, 0), (0x589D09, 0), (0x58D8F7, 4), (0x58EECC, 2),
    (0x58EF39, 2), (0x58EF75, 1), (0x58F0CB, 2), (0x58F14C, 0), (0x58F19F, 2), (0x58F1FB, 2),
    (0x5A8F7C, 4), (0x5A905D, 4), (0x5A950A, 3), (0x5A95D5, 1), (0x5A9B95, 0), (0x5B6ADF, 0),
    (0x5B78D1, 1), (0x5BDA6D, 0), (0x5C22F0, 0), (0x5CA074, 0), (0x5CA0C1, 0), (0x5CA7BA, 2),
    (0x5CA7F8, 2), (0x5CBB90, 1), (0x5E1221, 0), (0x5E1292, 0), (0x5E55E9, 1), (0x5E6D04, 0),
    (0x5E7018, 0), (0x5EA121, 0), (0x5EB51F, 0), (0x601146, 0), (0x6051B3, 1), (0x60C263, 1),
    (0x61BB1D, 1), (0x61D200, 0), (0x61E2C1, 0), (0x624137, 2), (0x625D02, 2), (0x6473D9, 0),
    (0x648593, 2), (0x648EA8, 2), (0x64C654, 2), (0x67E8A1, 2), (0x67E96B, 0), (0x67EAD3, 0),
    (0x685E04, None), (0x6F1C15, None), (0x6F2166, None), (0x6F24C4, None), (0x6F35D4, None),
    (0x726AC0, None), (0x72F7AD, None), (0x72FB8C, None), (0x7310AF, None), (0x73110C, None),
    (0x734010, None), (0x74591E, None), (0x759097, None), (0x75A939, None), (0x78D929, None),
    (0x78DAA9, None), (0x78DAE9, None), (0x7BE15C, None), (0x81AF20, None), (0x9293F3, None),
    (0x945729, None), (0x9667EA, None), (0x9705F4, None), (0xD17BF8, None), (0xD1805B, None),
    # 2026-10-21 : conversions the first scan missed
    # (the loaded register reused, or the global read later in the function): a battle object's
    # tweens (0x58ed60 -> vtable+0x38), a per-player slot countdown, init caches, event item time,
    # and view 1's dt in the view manager. They saw 0/1 alternating instead of 60/fps.
    (0x58EFC1, 1), (0x58EFE8, 1), (0x58F002, 1), (0x58F01C, 1), (0x58F036, 1), (0x58F050, 1),
    (0x58F06A, 1), (0x58F084, 1), (0x61B9DB, 1), (0x6F21D0, 0), (0x6F25D3, 0), (0x6F365C, 0),
    (0x735C87, 0), (0x97066B, 0),
]
# lea reg, [rip + vsync] sites that must see the real vsync (7 bytes, disp32 at +3): the two
# setters' writes, the limiters' wait counts, and divisions by it (round-robins, 60 / vsync).
FPS_REAL_SITES = [0xA1820A, 0xA18230, 0x9226D6, 0x5566B9,
                  0x4954B4, 0x49582B, 0x49CB36, 0x49CBBC, 0x56A334, 0x56A6D2, 0x4DE8BD,
                  # Cutscene pre-roll on the BackRead thread (0x72c380): steps event time by the step
                  # sampled once; a 0 there spun forever ("loading" hang, Luoyang opening cutscene).
                  0x72C548]
# Stage timers (the stage script's 16 timers at [0x11915a0]+0x25b68; running flags at +0x40): 0x52c3c0
# does `if (running[i]) value[i] += step`, and starting a timer stores the vsync interval of that
# moment as its running flag. That is 1 or 2 on the PS4; the 0/1 step above 60 FPS left a timer that
# was started on a step-0 frame stopped for good, so script events that wait for it never came
# (Lu Bu's eunuchs stage: He Jin does not die). The starts store the real vsync; the timers still
# advance by the step, 60 a second. The two resets, the constructor, both forms of the script's
# "start timer" command, and the setter (flag * vsync). `nostagetimer` leaves it out.
FPS_STAGE_TIMER_SITES = [0x4D7869, 0x537129, 0x52BAA2, 0x50EA20, 0x528188, 0x50EA40]
# The battle frame counter (battle+0x60f98, the AI's timebase: waits, time-outs, round-robins) is
# advanced by max(step, 1) every battle frame, i.e. 117 times a second at 117 FPS: every AI wait
# lasted half as long (Luoyang: Diao Chan never arrived at the gate). A step of 0 now skips it:
#   mov eax, [rip+vsync]; test eax, eax; jz <epilogue 0x495613>; xor esi, esi; inc esi
# in place of lea rax, [rip+vsync]; mov eax, [rax]; mov esi, 1 (14 bytes; the cmp/cmova/div follow).
FPS_BATTLE_FRAME = 0x4955E7
FPS_BATTLE_FRAME_ORIG = bytes.fromhex('488d054ea2ca008b00be01000000')
# The mission timer rounds itself to a multiple of vsync with a div (0x4dfefd), meaningless with
# a step of 0: the div becomes nops (edx stays 0, no rounding).
FPS_TIMER_DIV = 0x4DFEFD
# mov eax, 60 in the setters: frames per second = 60 / vsync
FPS_PER_SECOND = [0xA181E9, 0xA18239]

# Bisection switches, all OFF by default:
# DW8_FPSX=raw,nostep,nofloat,floats=LO-HI,gate  or  the argument fpsx=a,b,... of this script.
FPSX = {t for t in os.environ.get('DW8_FPSX', '').split(',') if t}
FPSX_ALIASES = {'logic60': ('ai60', 'offscreen60'),     # fps_audit 2026-12-21
                'sched60': ('schedai', 'schedoff', 'schedcd'),
                'sched60e': ('schedai', 'schedoff', 'schedev', 'evstep')}   # cutscene_ai 2026-12-22
FPSX_SPAWN_CAVE = 0x1122C80         # spawn caves (2 x 0x20), after the gate caves (0x1122C00..C80)
FPSX_GATE_CAVE = 0x1122C00          # free (zero) cave after the float stubs / FPS_VAR code; 0x80 bytes
FPSX_GATE_G1 = 0x4952A0             # 9 bytes: lea rax, [rip+vsync]; mov eax, [rax]  (group scheduler)
FPSX_GATE_G1_ORIG = bytes.fromhex('488d0595a5ca008b00')
FPSX_GATE_G1_SKIP = 0x4953CA        # first instruction after the group scheduler's two loops
FPSX_GATE_G2 = 0x49446F             # 11 bytes: mov [rbp-0x30], rdx; lea r14, [r15+0x25bc0] (unit think schedule)
FPSX_GATE_G2_ORIG = bytes.fromhex('488955d04d8db7c05b0200')


def fpsx_has(*names):
    return any(n in FPSX or any(n in FPSX_ALIASES[t] for t in FPSX if t in FPSX_ALIASES) for n in names)


def fpsx_float_enabled(index):
    """Whether FPS_FLOAT_SITES[index] gets its dt stub (nofloat / raw: none; floats=LO-HI: a range)."""
    if fpsx_has('nofloat', 'raw'):
        return False
    for tok in FPSX:
        m = re.fullmatch(r'floats=(\d+)-(\d+)', tok)
        if m:
            return int(m.group(1)) <= index < int(m.group(2))
    return True


class WRITABLE:
    """A patch entry that makes [offset, +length) writable (probe.c: offset bit 63, no data)."""
    def __init__(self, length):
        self.length = length

    def hex(self):
        return f'(writable, {self.length} bytes)'


def rel32(at, size, target):
    return struct.pack('<i', target - (at + size))


def fps_variable_code(real, acc_tsc, dt, scale, inv_tick, last_dt, missed, back):
    """FPS_VAR: rax = elapsed tsc, rcx = tsc per 60 Hz tick (from the hook). The elapsed time is
    clamped to the real vsync (dt <= real ticks, so the step stays 0..real as before); the integer
    step comes from the tsc accumulator (exact division: 60 steps per second of real time); dt =
    elapsed in 60 Hz ticks, snapped to today's exact real * 60/fps within +-10 % (a frame that made
    its vblank behaves exactly as when locked). Ends with jmp back (the hook's tail)."""
    t = FPS_VAR
    code = bytearray()
    labels, short = {}, []
    def emit(b_, fix=None):
        at = t + len(code)
        if fix:
            target, disp_at = fix
            b_ = bytearray(b_)
            b_[disp_at:disp_at + 4] = rel32(at, len(b_), target)
        code.extend(b_)
    def jshort(op, label):
        code.extend(op + b'\0')
        short.append((len(code), label))
    consts = {}
    emit(b'\x44\x8b\x1d\0\0\0\0', (real, 3))                           # mov r11d, [real vsync]
    emit(b'\x4c\x0f\xaf\xd9')                                       # imul r11, rcx (max elapsed)
    emit(b'\x4c\x39\xd8')                                           # cmp rax, r11
    emit(b'\x49\x0f\x47\xc3')                                       # cmova rax, r11
    emit(b'\x49\x89\xc3')                                           # mov r11, rax
    emit(b'\x48\x03\x05\0\0\0\0', (acc_tsc, 3))                        # add rax, [tsc remainder]
    emit(b'\x31\xd2')                                               # xor edx, edx
    emit(b'\x48\xf7\xf1')                                           # div rcx
    emit(b'\x48\x89\x15\0\0\0\0', (acc_tsc, 3))                        # mov [tsc remainder], rdx
    emit(b'\x89\x05\0\0\0\0', (VSYNC, 2))                              # mov [vsync], eax (step)
    emit(b'\xc4\x41\x82\x2a\xfb')                                   # vcvtsi2ss xmm15, xmm15, r11
    emit(b'\xc5\x02\x59\x3d\0\0\0\0', (inv_tick, 4))                   # vmulss xmm15, [60/tsc Hz]
    emit(b'\xc5\x0a\x2a\x35\0\0\0\0', (real, 4))                       # vcvtsi2ss xmm14, [real]
    emit(b'\xc5\x0a\x59\x35\0\0\0\0', (scale, 4))                      # vmulss xmm14, [60/fps]
    consts['c0_9'] = len(code)
    emit(b'\xc5\x0a\x59\x2d\0\0\0\0')                                # vmulss xmm13, xmm14, [0.9]
    emit(b'\xc4\x41\x78\x2f\xfd')                                   # vcomiss xmm15, xmm13
    jshort(b'\x72', 'store')                                         # jb store (early: measured)
    consts['c1_1'] = len(code)
    emit(b'\xc5\x0a\x59\x2d\0\0\0\0')                                # vmulss xmm13, xmm14, [1.1]
    emit(b'\xc4\x41\x78\x2f\xfd')                                   # vcomiss xmm15, xmm13
    jshort(b'\x77', 'late')                                          # ja late
    emit(b'\xc4\x41\x78\x28\xfe')                                   # vmovaps xmm15, xmm14 (snap)
    jshort(b'\xeb', 'store')                                         # jmp store
    labels['late'] = len(code)
    emit(b'\xff\x05\0\0\0\0', (missed, 2))                             # late: inc dword [late frames]
    labels['store'] = len(code)
    emit(b'\xc5\x7a\x11\x3d\0\0\0\0', (dt, 4))                        # store: vmovss [dt], xmm15
    emit(b'\xc5\x7a\x11\x3d\0\0\0\0', (last_dt, 4))                   # vmovss [last dt], xmm15
    emit(b'\xe9\0\0\0\0', (back, 1))                                   # jmp back
    for end, label in short:
        rel = labels[label] - end
        assert -128 <= rel < 128
        code[end - 1] = rel & 0xff
    while len(code) % 4:
        code.append(0xcc)
    c09, c11 = len(code), len(code) + 4
    code.extend(struct.pack('<ff', 0.9, 1.1))
    for at, target in ((consts['c0_9'], c09), (consts['c1_1'], c11)):  # rip-relative to the constants
        code[at + 4:at + 8] = rel32(t + at, 8, t + target)
    assert t + len(code) <= FPS_AREA[1]
    return bytes(code)


def fpsx_spawn_patches(image, out):
    """`spawnsync` / `spawn60`: the unit spawn manager (M = [0x1191570]) picks the units to create on a
    worker thread (job 0x4c08c0, kicked by 0xa1d700 at the end of the per-frame prepare 0x4c00e0) and the
    main thread consumes its request list in 0x4bf5d0, every logic frame.
      spawnsync: the prepare's tail jump 0xa1d700 (0x4c058e) goes to the job itself: it runs on the main
                 thread (no worker, no race, no kick that can be lost or coalesced).
      spawn60:   the prepare (call at 0x54fa78) and the consumer (call at 0x54f7e4) are skipped on step 0
                 frames: both run at 60 Hz instead of 117."""
    cave = FPSX_SPAWN_CAVE
    if any(image[cave:cave + 0x40]):
        sys.exit(f'spawn cave at {cave:#x} is not empty')
    for desc, off, data in out:
        if isinstance(data, (bytes, bytearray)) and off < cave + 0x40 and cave < off + len(data):
            sys.exit(f'spawn cave overlaps "{desc}"')
    patches = []
    if fpsx_has('spawnsync'):
        at = 0x4C058E
        if bytes(image[at:at + 5]) != bytes.fromhex('e96dd15500'):      # jmp 0xa1d700 (kick the worker)
            sys.exit(f'spawnsync at {at:#x}: unexpected {bytes(image[at:at + 5]).hex(" ")}')
        if bytes(image[0x4C08C0:0x4C08C2]) != b'\x55\x48' or image[0x4C0910] != 0xC3:
            sys.exit('spawn job 0x4c08c0: unexpected')
        patches.append(("spawn sync: run the job on the main thread", at, b'\xe9' + rel32(at, 5, 0x4C08C0)))
    if fpsx_has('spawn60'):
        for k, (at, target, orig) in enumerate(((0x54FA78, 0x4C00E0, 'e86306f7ff'),
                                                 (0x54F7E4, 0x4BF5D0, 'e8e7fdf6ff'))):
            if bytes(image[at:at + 5]) != bytes.fromhex(orig):
                sys.exit(f'spawn60 at {at:#x}: unexpected {bytes(image[at:at + 5]).hex(" ")}')
            c = cave + 0x20 * k
            code = bytearray()
            code += b'\x8b\x05' + rel32(c + len(code), 6, VSYNC)                 # mov eax, [vsync]  (6)
            code += b'\x85\xc0'                                                  # test eax, eax     (2)
            code += b'\x74\x05'                                                  # jz ret            (2)
            code += b'\xe9' + rel32(c + len(code), 5, target)                    # jmp target        (5)
            code += b'\xc3'                                                      # ret               (1)
            assert len(code) == 16
            patches.append((f"spawn60 cave {k}", c, bytes(code)))
            patches.append((f"spawn60 call {at:#x}", at, b'\xe8' + rel32(at, 5, c)))
    return patches


def fpsx_gate_patches(image, out):
    """`gate`: skip the counter-scheduled work of a tick on its step-0 frames (see the module notes).
    Two caves (19 and 45 bytes) at FPSX_GATE_CAVE and +0x20; reads the step with a plain mov (no stack use)."""
    cave = FPSX_GATE_CAVE
    if any(image[cave:cave + 0x80]):
        sys.exit(f'gate cave at {cave:#x} is not empty')
    for desc, off, data in out:
        if isinstance(data, (bytes, bytearray)) and off < cave + 0x80 and cave < off + len(data):
            sys.exit(f'gate cave overlaps "{desc}"')
    patches = []
    # G1: eax = step; if it is 0 skip both 60-slot loops (0x4952a0..0x4953c9), else go on at 0x4952a9.
    at = FPSX_GATE_G1
    if bytes(image[at:at + 9]) != FPSX_GATE_G1_ORIG:
        sys.exit(f'gate G1 at {at:#x}: unexpected {bytes(image[at:at + 9]).hex(" ")}')
    c = bytearray()
    c += b'\x8b\x05' + rel32(cave + len(c), 6, sched_step())                   # mov eax, [vsync]       (6)
    c += b'\x85\xc0'                                                           # test eax, eax          (2)
    c += b'\x0f\x84' + rel32(cave + len(c), 6, FPSX_GATE_G1_SKIP)              # jz 0x4953ca            (6)
    c += b'\xe9' + rel32(cave + len(c), 5, at + 9)                             # jmp 0x4952a9           (5)
    assert len(c) == 19 and len(c) <= 0x20
    if not sched_left_out(12):
        patches.append(("gate G1 cave", cave, bytes(c)))
        patches.append(("gate G1 jump", at, b'\xe9' + rel32(at, 5, cave) + b'\xcc' * 4))   # 5 + 4 = 9 bytes
    # G2: after the three schedule locals are stored ([rbp-0x38] = c%30, [rbp-0x34] = c%6, rdx = c%60 for
    # [rbp-0x30]), on a step of 0 make all three 0x100 (an index i%60 / i%6 / i%30 is never equal): no
    # unit is picked on the second frame of a tick.  eax is dead here (imul eax,eax,0x3c; sub edx,eax).
    at = FPSX_GATE_G2
    if bytes(image[at:at + 11]) != FPSX_GATE_G2_ORIG:
        sys.exit(f'gate G2 at {at:#x}: unexpected {bytes(image[at:at + 11]).hex(" ")}')
    c2 = cave + 0x20
    c = bytearray()
    c += b'\x8b\x05' + rel32(c2 + len(c), 6, sched_step())                     # mov eax, [vsync]       (6)
    c += b'\x85\xc0'                                                           # test eax, eax          (2)
    c += b'\x75\x13'                                                           # jnz L (+19)            (2)
    c += b'\xc7\x45\xc8\x00\x01\x00\x00'                                       # mov dword [rbp-0x38], 0x100 (7)
    c += b'\xc7\x45\xcc\x00\x01\x00\x00'                                       # mov dword [rbp-0x34], 0x100 (7)
    c += b'\xba\x00\x01\x00\x00'                                               # mov edx, 0x100         (5)
    c += b'\x48\x89\x55\xd0'                                                   # L: mov [rbp-0x30], rdx (4)
    c += b'\x4d\x8d\xb7\xc0\x5b\x02\x00'                                       # lea r14, [r15+0x25bc0] (7)
    c += b'\xe9' + rel32(c2 + len(c), 5, at + 11)                              # jmp 0x49447a           (5)
    assert len(c) == 45 and len(c) <= 0x30
    if not sched_left_out(13):
        patches.append(("gate G2 cave", c2, bytes(c)))
        patches.append(("gate G2 jump", at, b'\xe9' + rel32(at, 5, c2) + b'\xcc' * 6))     # 5 + 6 = 11 bytes
    return patches


# ---- frame-rate audit 2026-12-21: test switches, off unless named (sched60e: see fps_default_tokens)
# ai60:  the battle AI layer runs once per 60 Hz tick, as on the PS4, instead of once per rendered
#        frame: its two entry points return at once on a frame whose step is 0.
#          0x494130  AI "pre": unit loop 0x4943c0 (think round-robins i%60 / i%6 / i%30), 0x4948c0, and
#                    0x494da0 (spreaders + every AI object's action handler, 0x4ad210 / 0x4ad5a0)
#          0x4951f0  AI "post": squad loops, the per-unit loops 0x434330 / 0x48a2b0 / 0x486f60, the slot
#                    round-robin and the battle counter (battle+0x60f98) increment
#        Everything in there is scheduled by the battle counter or the step, so a step-0 frame only
#        repeated the previous frame's schedule (each counter value was seen on two frames).
#        A superset of `gate` (which only skips the two think schedulers).
# noaiclock: leaves FPS_BATTLE_FRAME out (the battle counter advances every frame again, ~fps per
#        second): the A/B test for the "AI regression".
# probe: counts the calls of both entry points on step frames and on step-0 frames in AI_DATA
#        (the port prints them once a second with DW8_FPS_PROBE=1, gpu/shim/ucport_fps_probe.cpp).
# offscreen60: the per-unit simulation of the 600 unit records (0x54c480: 0x56a270 "is it this unit's
#        turn" + 0x56a410 off-screen movement / battles, scheduled by counter % 60 and not scaled by
#        the step or dt anywhere below them) only on step frames; at 120 FPS it ran twice per tick
#        (zmod's "off-screen battle / movement tick rate" on PC).
# logic60 = ai60 + offscreen60.
#        IN-GAME RESULT 2026-12-21: ai60 (alone or in logic60) BREAKS the game: units flicker and barely
#        move, in-engine cutscenes run behind their audio. Both entry points also drive per-frame
#        actor work, so whole-entry gating is wrong; kept only as a reference. Use sched60.
# sched60: the narrow version. Only the decisions the game makes once per value of the battle counter
#        (`counter % N == phase` schedulers and round-robins) are skipped on a step-0 frame, where the
#        counter still has the value of the frame before; every per-frame update keeps running:
#          gate G1 / G2    squad schedulers of 0x4951f0; think schedule of 0x4943c0 (i%60, i%6, i%30)
#          0x495488        slot round-robin of 0x4951f0 (-> 0x49cbf0)
#          0x4967a8/966    per-object every-60 / every-30 work of 0x496720
#          0x43085c/897    0x430430: flag time-out (counter % 72) and the seconds countdown [x+0xab]
#          0x54c560        off-screen unit turn 0x56a270 (all its work is behind the turn test)
#          0x56a6a6        off-screen movement turn inside 0x56a410 (the per-frame sync around it stays)
#          0x56acbe        off-screen battle turn inside 0x56abc0
#          0x48a3cf/422    0x48a2b0 (600 units): turn flag, seconds countdown [x+0xa5]
#        and the three think-interval countdowns that are decremented once per call (not by the step):
#          0x48a459        0x48a2b0: [x+0x94]        0x43451f / 0x434532   0x434330 (255): [x+0xb0], [x+0x9c]
#        Each cave: [the displaced compare; jne skip;] cmp dword [step], 0; je skip; displaced code; jmp back,
#        where `skip` is the game's own "not this turn" / "still counting" target.
#        sched60 = schedai (the AI-layer schedulers) + schedoff (the three off-screen sites) + schedcd
#        (the three countdowns), for bisecting. Not with noaiclock (phases would be missed).
AI_CAVE = 0x1122900                 # two 0x40-byte caves; free between FPS_VAR (< 0x1122900) and the gate caves (0x1122C00)
SCHED_CAVE = 0x1122A40              # sched60: 12 x 0x20 bytes (free 0x1122a20..0x1122c00)
# (group, site, displaced bytes, skip target, bytes of the displaced compare before its jne (or None: the
#  site is before the compare, the displaced code runs after the step test), displaced code after the test)
SCHED_SITES = [
    ('schedai', 0x495488, '8b88980f0600', 0x495520, None, '8b88980f0600'),          # mov ecx, [rax+0x60f98]
    ('schedoff', 0x56A6A6, '418bb7980f0600', 0x56A681, None, '418bb7980f0600'),     # mov esi, [r15+0x60f98]
    ('schedoff', 0x56ACBE, '418b85980f0600', 0x56AEF2, None, '418b85980f0600'),     # mov eax, [r13+0x60f98]
    ('schedai', 0x4967A8, '0f85a0010000', 0x49694E, '', ''),                        # jne 0x49694e
    ('schedai', 0x496966, '0f853c010000', 0x496AA8, '', ''),                        # jne 0x496aa8
    ('schedai', 0x43085C, '39d1750c25ffdfffff', 0x43086C, '39d1', '25ffdfffff'),    # cmp ecx, edx; jne; and eax, ~0x2000
    ('schedai', 0x430897, '39d17509fec8', 0x4308A4, '39d1', 'fec8'),                # cmp ecx, edx; jne; dec al
    ('schedai', 0x48A3CF, '80889000000004', 0x48A3D6, None, '80889000000004'),      # or byte [rax+0x90], 4
    ('schedai', 0x48A422, '8a88a5000000', 0x48A63D, None, '8a88a5000000'),          # mov cl, [rax+0xa5]
    ('schedcd', 0x48A459, 'ffc9898894000000', 0x48A63D, None, 'ffc9898894000000'),  # dec ecx; mov [rax+0x94], ecx (jne follows)
    ('schedcd', 0x43451F, 'ffc9668988b0000000', 0x434528, None, 'ffc9668988b0000000'),  # dec ecx; mov [rax+0xb0], cx
    ('schedcd', 0x434532, 'ffc989889c000000', 0x434686, None, 'ffc989889c000000'),  # dec ecx; mov [rax+0x9c], ecx (jne follows)
]
OFF_CAVE = 0x1122980                # two 0x20-byte caves (offscreen60), below AI_DATA
OFF_SITES = [(0x54C560, 0x56A270, 'e80bdd0100'), (0x54C56D, 0x56A410, 'e89ede0100')]
AI_DATA = 0x1122A00                 # 4 x u32: pre on step frames, pre on step-0 frames, post on step, post on step-0
AI_END = 0x1122A20
AI_ENTRIES = [0x494130, 0x4951F0]
AI_ENTRY_ORIG = bytes.fromhex('554889e54157')      # push rbp; mov rbp, rsp; push r15


# ---- event scenes 2026-12-22: sched60e is the default above 60 FPS (see fps_default_tokens) -----
# What the game does itself: the battle flags (qword at EV_FLAGS, the object 0x546890 returns) carry
# "AI suspended" bits. 0x494130 skips the unit think loop 0x4943c0 (gate G2, 0x430430, 0x496720) while
# any of 0x441802000 is set, 0x4951f0 skips the squad loops (gate G1), 0x434330 x255 and 0x48a2b0 x600
# while 0x1800000 is set. The event code sets them: 0x400000000 at stage set-up when the stage has an
# opening scene (0x72f237) and in the briefing (0x7400a6), 0x1000000 in the briefing (0x74084c),
# 0x800000 when a scene's data is loaded (0x7302f0, scene state 2 -> 3); the scene's end clears them
# (0x72ff5c / 0x72ff6e). The scene manager is [EV_MANAGER]; its state is at +0x22468 (0 idle, 2
# loading + fade, 3 loaded, 4 start, 5 / 6 playing, 7 end, 8-11 and 13 clean-up, 12 none for this
# stage, -1 not set up); scene time +0x22470 advances by the float dt +0x22474 (float sites 0x72FB8C,
# 0x7310AF, 0x73110C), so a scene's own clock never depended on the gated sites.
# schedev: the caves of schedai / schedcd / gate read EV_STEP instead of the step (the schedoff caves
#        keep the step: off-screen turns alone were in sync in game, and 60 Hz is right for them). The
#        frame hook writes it: the step, but 1 on a step-0 frame while a scene is active (one of the
#        three flags above, or scene state 2-11 / 13 with the battle running). So from the stage's
#        set-up until its opening scene is over, and during every later scene, no AI-layer cave
#        skips anything: the AI layer runs exactly as in the default build there.
# evstep: 0x728fd0 (scene start, state 4) decides for each entry of the scene's actor table whether
#        the actor is bound to a battle unit, with `float(vsync) > float(limit)` (0x729316 / 0x729372;
#        vsync is 1 or 2 on the PS4, never 0). The patched global is the 0/1 step, so a scene that
#        starts on a step-0 frame binds actors a PS4 never binds (limit 0), about every second start,
#        whatever the fpsx tokens are. evstep makes that read the real vsync (as FPS_REAL_SITES).
# schedxMASK: hex mask of schedai sites to leave out, for bisecting: bit k = SCHED_SITES[k] (k = 0,
#        3..8 are the schedai ones), 0x1000 = gate G1, 0x2000 = gate G2.
EV_CAVE = 0x1122780                 # free 0x1122730..0x1122800 (after the float stubs): the hook's tail with schedev
EV_STEP = 0x11227FC                 # u32, in the page FPS_DATA makes writable (the loader protects whole pages)
EV_FLAGS = 0x1195B48                # the battle flags (static storage behind [0x11915b0])
EV_FLAGS_MASK = 0x401800000         # 0x800000 | 0x1000000 | 0x400000000
EV_MANAGER = 0x1342E40              # -> scene manager, state at +0x22468
EV_ACTOR_STEP = 0x729316            # lea rax, [rip + vsync] in 0x728fd0


def sched_step():
    """The address the sched / gate caves test: the step, or its event-aware copy with schedev."""
    return EV_STEP if fpsx_has('schedev') else VSYNC


def sched_left_out(bit):
    for tok in FPSX:
        m = re.fullmatch(r'schedx([0-9a-fA-F]+)', tok)
        if m and int(m.group(1), 16) >> bit & 1:
            return True
    return False


def fpsx_event_step_code(back_to, prologue):
    """schedev: the tail of the frame hook (after `inc [frames]`, both pacing modes come through it).
    rax, rcx and the flags are free there (see fps_patches); rdi is kept."""
    c = bytearray()
    short = []
    def rip(b_, target, disp_at):
        b_ = bytearray(b_)
        b_[disp_at:disp_at + 4] = rel32(EV_CAVE + len(c), len(b_), target)
        c.extend(b_)
    def jshort(op, label):
        c.extend(op + b'\0')
        short.append((len(c), label))
    labels = {}
    rip(b'\x8b\x05\0\0\0\0', VSYNC, 2)                               # mov eax, [step]
    c.extend(b'\x85\xc0')                                            # test eax, eax
    jshort(b'\x75', 'store')                                         # jnz store
    c.extend(b'\x48\xb9' + struct.pack('<Q', EV_FLAGS_MASK))          # movabs rcx, mask
    rip(b'\x48\x85\x0d\0\0\0\0', EV_FLAGS, 3)                        # test [flags], rcx
    jshort(b'\x75', 'one')                                           # jnz one (AI suspended for a scene)
    rip(b'\xf6\x05\0\0\0\0\x0a', EV_FLAGS + 1, 2)                    # test byte [flags+1], 0xa (the game's
    jshort(b'\x74', 'store')                                         # jz store   own test at 0x743c79)
    rip(b'\x48\x8b\x0d\0\0\0\0', EV_MANAGER, 3)                      # mov rcx, [scene manager]
    c.extend(b'\x48\x85\xc9')                                        # test rcx, rcx
    jshort(b'\x74', 'store')                                         # jz store
    c.extend(b'\x8b\x89' + struct.pack('<I', 0x22468))                # mov ecx, [rcx+0x22468] (state)
    c.extend(b'\x83\xf9\x0d')                                        # cmp ecx, 13
    jshort(b'\x74', 'one')                                           # je one
    c.extend(b'\x83\xe9\x02')                                        # sub ecx, 2
    c.extend(b'\x83\xf9\x09')                                        # cmp ecx, 9
    jshort(b'\x77', 'store')                                         # ja store (state 0, 1, 12, -1)
    labels['one'] = len(c)
    c.extend(b'\xff\xc0')                                            # one: inc eax (0 -> 1)
    labels['store'] = len(c)
    rip(b'\x89\x05\0\0\0\0', EV_STEP, 2)                             # store: mov [event step], eax
    c.extend(prologue)                                                # the displaced prologue
    rip(b'\xe9\0\0\0\0', back_to, 1)                                  # jmp back
    for end, label in short:
        rel = labels[label] - end
        assert 0 <= rel < 128
        c[end - 1] = rel
    assert EV_CAVE + len(c) <= EV_STEP and EV_STEP + 4 <= FPS_AREA[1]
    assert EV_STEP >> 12 == FPS_DATA >> 12                            # writable with the fps data
    return bytes(c)


# Scene clock (2026-12-23). The scene manager ([EV_MANAGER])
# keeps its dt at +0x22474 and adds it to the scene time +0x22470 every frame while a scene plays
# (state 5, 0x730b40: 0x730b81 / 0x730bf6 pass it to the steps, 0x730c03 adds it). The game writes
# that dt only once, when the scene starts (0x7458b0 at 0x74591e, after setting vsync 1) and when
# it resumes from pause (0x7310af / 0x73110c): float(vsync), a constant on the PS4. Here those
# float sites read the frame's dt, and with variable pacing that is the MEASURED time of the last
# frame (snapped to 60/fps only within +-10 %, clamped to 1.0): one slow frame at the start latches
# up to 1.0 = 1.95x at 117 FPS for the whole scene. The gallery's event viewer (0x747430 sets
# [GALLERY_FLAG] = 1) starts its scene right after the stage load (no briefing to wait for, a 60-
# frame pre-fade), in the post-load warm-up.
# galdt: in state 5, while [GALLERY_FLAG] is set, +0x22474 is refreshed from the frame's dt (FPS_DATA
#        + 8) before the scene uses it: the scene clock follows the frames' real time. Stage scenes
#        are untouched (the flag is only set inside 0x747430).
# evdt:  the same without the flag test (every scene, in stage too).
SCENE_DT_CAVE = 0x1122CC0           # free 0x1122cc0..0x1122d00 (after the spawn caves, before PHYS_DATA)
SCENE_DT_SITE = 0x730B81            # vmovss xmm0, [rbx+0x22474]; vmovss [rbp-0x20], xmm0 (13 bytes)
SCENE_DT_ORIG = bytes.fromhex('c5fa108374240200c5fa1145e0')
GALLERY_FLAG = 0x1342E79            # byte: 1 while the gallery plays an event (0x747897 .. 0x747926)


def fpsx_scene_dt_patches(image, out):
    """`galdt` / `evdt`: see the notes above SCENE_DT_CAVE."""
    at, cave = SCENE_DT_SITE, SCENE_DT_CAVE
    if bytes(image[at:at + len(SCENE_DT_ORIG)]) != SCENE_DT_ORIG:
        sys.exit(f'scene dt at {at:#x}: unexpected {bytes(image[at:at + 13]).hex(" ")}')
    if any(image[cave:cave + 0x40]):
        sys.exit(f'scene dt cave at {cave:#x} is not empty')
    for desc, start, data in out:
        if not isinstance(data, WRITABLE) and start < cave + 0x40 and cave < start + len(data):
            sys.exit(f'scene dt cave overlaps "{desc}"')
    c = bytearray()
    if not fpsx_has('evdt'):                                        # galdt: gallery only
        c += b'\x80\x3d' + rel32(cave, 7, GALLERY_FLAG) + b'\x00'    # cmp byte [gallery], 0   (7)
        c += b'\x74\x10'                                            # je keep                 (2)
    c += b'\xc5\xfa\x10\x05' + rel32(cave + len(c), 8, FPS_DATA + 8)  # vmovss xmm0, [dt]     (8)
    c += b'\xc5\xfa\x11\x83\x74\x24\x02\x00'                        # vmovss [rbx+0x22474], xmm0 (8)
    c += SCENE_DT_ORIG                                              # keep: the displaced code (13)
    c += b'\xe9' + rel32(cave + len(c), 5, at + len(SCENE_DT_ORIG))  # jmp 0x730b8e
    assert len(c) <= 0x40
    return [("scene dt cave (galdt / evdt)", cave, bytes(c)),
            ("scene dt site 0x730b81", at, b'\xe9' + rel32(at, 5, cave) + b'\xcc' * (len(SCENE_DT_ORIG) - 5))]


# Below 60 FPS (2026-12-25) the same switch raises the menus to 60: the vblank goes up instead of down.
# evcap (2026-12-24): with a patch file made for more than 60 FPS
# the port slows its vblank to 60 Hz while a cutscene plays (gpu/shim/ucport_cutscene.h) and sets CAP_FLAG:
#   1  the frame hook does what the game does at 60: step = the real vsync, dt = float(real vsync), and
#      the float FPS global = 60 / vsync, whatever the pacing mode is and however long the frame took;
#   2  the port's request to end that: the FPS global goes back to fps / vsync (as the patched setters
#      write it), the flag to 4 and the frame goes on with the usual step code;
#   4  not capped (the value in the file: tells the port that these patches can do it).
CAP_FLAG = FPS_DATA + 0x3C          # u32, the last free one of the writable fps data
CAP_IDLE = 4
CAP_CAVE = 0x11228A0                # 0x60 bytes free after the FPS_VAR code (ends 0x1122894)
CAP_CAVE2 = 0x11229C0               # 0x40 bytes free between OFF_CAVE and AI_DATA
FPS_FLOAT = 0x113F844               # float FPS (its setters write N / vsync)


def fpsx_cap_patches(image, out, fps, real, dt, resume, back):
    """`evcap`: see the notes above CAP_FLAG. At its entry rax = elapsed tsc (kept), rcx, rdx, r11 and
    xmm13-15 are free; the flags are those of `cmp [CAP_FLAG], 3` (below)."""
    for cave, size in ((CAP_CAVE, 0x60), (CAP_CAVE2, 0x40)):
        if any(image[cave:cave + size]):
            sys.exit(f'cutscene cap cave at {cave:#x} is not empty')
        for desc, start, data in out:
            if not isinstance(data, WRITABLE) and start < cave + size and cave < start + len(data):
                sys.exit(f'cutscene cap cave overlaps "{desc}"')
    c60, cn = CAP_CAVE2 + 0x38, CAP_CAVE2 + 0x3C
    def build(cave, parts):
        c = bytearray()
        for b_, target, at in parts:
            b_ = bytearray(b_)
            if target is not None:
                b_[at:at + 4] = rel32(cave + len(c), len(b_), target)
            c += b_
        return bytes(c)
    z = b'\0\0\0\0'
    div = (b'\xc4\x41\x0a\x5e\xf7', None, 0)                        # vdivss xmm14, xmm14, xmm15
    store = (b'\xc5\x7a\x11\x35' + z, FPS_FLOAT, 4)                 # vmovss [fps float], xmm14
    a = build(CAP_CAVE, [
        (b'\x83\x3d' + z + b'\x02', CAP_FLAG, 2),                    # cmp dword [flag], 2
        (b'\xc5\x02\x2a\x3d' + z, real, 4),                         # vcvtsi2ss xmm15, [real]
        (b'\x0f\x84' + z, CAP_CAVE2, 2),                            # je restore
        (b'\xc5\x7a\x11\x3d' + z, dt, 4),                           # vmovss [dt], xmm15
        (b'\x8b\x0d' + z, real, 2),                                 # mov ecx, [real]
        (b'\x89\x0d' + z, VSYNC, 2),                                # mov [vsync], ecx (step)
        (b'\xc5\x7a\x10\x35' + z, c60, 4),                          # vmovss xmm14, [60.0]
        div, store,
        (b'\xe9' + z, back, 1)])                                    # jmp back
    b = build(CAP_CAVE2, [
        (b'\xc7\x05' + z + struct.pack('<I', CAP_IDLE), CAP_FLAG, 2),  # restore: mov dword [flag], 4
        (b'\xc5\x7a\x10\x35' + z, cn, 4),                           # vmovss xmm14, [fps]
        div, store,
        (b'\xe9' + z, resume, 1)])                                  # jmp resume (the usual step code)
    assert len(a) <= 0x60 and len(b) <= 0x38
    b = b.ljust(0x38, b'\xcc') + struct.pack('<ff', 60.0, float(fps))
    return [("cutscene cap", CAP_CAVE, a), ("cutscene cap restore", CAP_CAVE2, b)]


def fpsx_offscreen_patches(image, out, count=2):
    """`offscreen60`: both calls go through a cave that returns 0 on a step-0 frame (al = 0 is "not this
    unit's turn" for the first; the second's result is unused)."""
    if any(image[OFF_CAVE:OFF_CAVE + 0x40]):
        sys.exit(f'offscreen cave at {OFF_CAVE:#x} is not empty')
    for desc, off, data in out:
        if isinstance(data, (bytes, bytearray)) and off < OFF_CAVE + 0x40 and OFF_CAVE < off + len(data):
            sys.exit(f'offscreen cave overlaps "{desc}"')
    patches = []
    for k, (at, target, orig) in enumerate(OFF_SITES[:count]):   # sched60: the first only
        if bytes(image[at:at + 5]) != bytes.fromhex(orig) or at + 5 + struct.unpack_from('<i', image, at + 1)[0] != target:
            sys.exit(f'offscreen60 at {at:#x}: unexpected {bytes(image[at:at + 5]).hex(" ")}')
        c = OFF_CAVE + 0x20 * k
        code = bytearray()
        code += b'\x8b\x05' + rel32(c, 6, VSYNC)                               # mov eax, [vsync] (the step)
        code += b'\x85\xc0'                                                    # test eax, eax
        code += b'\x74\x05'                                                    # jz zero
        code += b'\xe9' + rel32(c + 10, 5, target)                             # jmp target (it returns to the caller)
        code += b'\x31\xc0\xc3'                                                # zero: xor eax, eax; ret
        assert len(code) == 18
        patches.append((f"offscreen60 cave {k}", c, bytes(code)))
        patches.append((f"offscreen60 call {at:#x}", at, b'\xe8' + rel32(at, 5, c)))
    return patches


def fpsx_sched_patches(image, out):
    """`sched60` (schedai / schedoff / schedcd): see the notes above SCHED_CAVE. No register is used. The
    flags the code after a site needs are those of the displaced instructions, run last in the cave (the
    jne after a countdown reads its dec)."""
    if fpsx_has('noaiclock'):
        sys.exit('sched60 needs the 60 Hz battle counter: not with noaiclock')
    end = SCHED_CAVE + 0x20 * len(SCHED_SITES)
    if any(image[SCHED_CAVE:end]):
        sys.exit(f'sched cave at {SCHED_CAVE:#x} is not empty')
    for desc, off, data in out:
        if isinstance(data, (bytes, bytearray)) and off < end and SCHED_CAVE < off + len(data):
            sys.exit(f'sched cave overlaps "{desc}"')
    patches = []
    for k, (group, at, orig, skip, pre, post) in enumerate(SCHED_SITES):
        if not fpsx_has(group) or sched_left_out(k):
            continue
        orig = bytes.fromhex(orig)
        if bytes(image[at:at + len(orig)]) != orig:
            sys.exit(f'sched60 at {at:#x}: unexpected {bytes(image[at:at + len(orig)]).hex(" ")}')
        c = SCHED_CAVE + 0x20 * k
        code = bytearray()
        if pre is not None:
            code += bytes.fromhex(pre)                                         # the displaced compare, if any
            code += b'\x0f\x85' + rel32(c + len(code), 6, skip)                # jne skip (the game's own test)
        step = VSYNC if group == 'schedoff' else sched_step()             # off-screen turns: always 60 Hz
        code += b'\x83\x3d' + rel32(c + len(code), 7, step) + b'\x00'           # cmp dword [step], 0
        code += b'\x0f\x84' + rel32(c + len(code), 6, skip)                    # je skip
        code += bytes.fromhex(post)                                            # displaced code
        code += b'\xe9' + rel32(c + len(code), 5, at + len(orig))              # jmp back
        assert len(code) <= 0x20
        patches.append((f"sched60 cave {at:#x}", c, bytes(code)))
        patches.append((f"sched60 site {at:#x}", at, b'\xe9' + rel32(at, 5, c) + b'\xcc' * (len(orig) - 5)))
    return patches


def fpsx_ai_patches(image, out):
    """`ai60` / `probe`: see AI_CAVE. eax is free at both entries (not an argument, caller-saved)."""
    gate, probe = fpsx_has('ai60'), fpsx_has('probe')
    if any(image[AI_CAVE:AI_END]):
        sys.exit(f'ai cave at {AI_CAVE:#x} is not empty')
    for desc, off, data in out:
        if isinstance(data, (bytes, bytearray)) and off < AI_END and AI_CAVE < off + len(data):
            sys.exit(f'ai cave overlaps "{desc}"')
    patches = []
    if probe:
        patches.append(("ai probe data", AI_DATA, bytes(16)))
        patches.append(("ai probe data writable", AI_DATA, WRITABLE(16)))
    for k, at in enumerate(AI_ENTRIES):
        if bytes(image[at:at + 6]) != AI_ENTRY_ORIG:
            sys.exit(f'ai entry {at:#x}: unexpected {bytes(image[at:at + 6]).hex(" ")}')
        c = AI_CAVE + 0x40 * k
        code = bytearray()
        code += b'\x8b\x05' + rel32(c + len(code), 6, VSYNC)                    # mov eax, [vsync] (the step)
        code += b'\x85\xc0'                                                    # test eax, eax
        zero = (b'\xff\x05' + rel32(c + 10, 6, AI_DATA + 8 * k + 4) if probe else b'') + (b'\xc3' if gate else b'')
        if probe and not gate:
            zero += b'\xeb\x06'                                                # jmp over the step counter
        code += b'\x75' + bytes([len(zero)])                                   # jnz run
        code += zero                                                           # step 0: [count], [ret]
        if probe:
            code += b'\xff\x05' + rel32(c + len(code), 6, AI_DATA + 8 * k)     # run: inc dword [calls on step frames]
        code += AI_ENTRY_ORIG                                                  # the displaced prologue
        code += b'\xe9' + rel32(c + len(code), 5, at + 6)                      # jmp entry + 6
        assert len(code) <= 0x40
        patches.append((f"ai tick cave {at:#x}", c, bytes(code)))
        patches.append((f"ai tick entry {at:#x}", at, b'\xe9' + rel32(at, 5, c) + b'\xcc'))
    return patches


# sched60e is the default above 60 FPS (2026-12-22, tested in game: Luoyang opening scene in sync,
# Diao Chan arrives and leads). Any explicit scheduler / AI test token replaces it (bisecting), and
# nosched60e leaves it out. At 60 FPS and below the step is never 0, so nothing changes there.
FPS_DEFAULT_OFF = ('nosched60e', 'noaiclock', 'raw', 'nostep', 'ai60', 'logic60', 'offscreen60', 'gate')


def fps_default_tokens(fps):
    if fps > 60 and not any(t in FPS_DEFAULT_OFF or t.startswith('sched') or t == 'evstep' for t in FPSX):
        FPSX.add('sched60e')
    # Cutscenes (2026-12-25): evdt (the scene clock follows the frames) and evcap (cutscenes at 60 FPS, and
    # menus at 60 with the 30 FPS setting) are on too; noevdt / noevcap leave them out.
    if not any(t in ('raw', 'nostep') for t in FPSX):
        if 'noevdt' not in FPSX and 'galdt' not in FPSX:
            FPSX.add('evdt')
        if 'noevcap' not in FPSX:
            FPSX.add('evcap')


def fps_patches(image, fps):
    """The frame rate patches (see FPS_AREA), any rate from 30 to 360."""
    if not 30 <= fps <= 360:
        sys.exit(f'fps={fps}: use 30 to 360')
    fps_default_tokens(fps)
    if any(image[FPS_AREA[0]:FPS_AREA[1]]):
        sys.exit('fps code cave is not empty')
    out = []
    real, acc, dt, scale = FPS_DATA, FPS_DATA + 4, FPS_DATA + 8, FPS_DATA + 12
    # +0x10.. variable frame pacing (see FPS_VAR): mode, logic frames, last tsc, tsc remainder,
    # tsc per 60 Hz tick (0 until the shim calibrates it), 60 / tsc Hz, last dt, late frames
    mode, frames, last_tsc, acc_tsc = FPS_DATA + 0x10, FPS_DATA + 0x14, FPS_DATA + 0x18, FPS_DATA + 0x20
    tick_tsc, inv_tick, last_dt, missed = FPS_DATA + 0x28, FPS_DATA + 0x30, FPS_DATA + 0x34, FPS_DATA + 0x38
    out.append(("fps data", FPS_DATA, struct.pack('<IIff', 1, 0, 60.0 / fps, 60.0 / fps) + bytes(44) +
                struct.pack('<I', CAP_IDLE if fpsx_has('evcap') and fps > 60 or fpsx_has('evcap') and fps <= 45 else 0)))
    # the data is written by the game and the shim: its page is made writable by the loader
    out.append(("fps data writable", FPS_DATA, WRITABLE(64)))
    # the per-frame hook
    t = FPS_TICK
    code = bytearray()
    labels, fixes = {}, []
    def emit(b_, fix=None):
        nonlocal code
        at = t + len(code)
        if fix:
            target, disp_at = fix
            b_ = bytearray(b_)
            b_[disp_at:disp_at + 4] = rel32(at, len(b_), target)
        code += b_
    def jump(op, label):
        """A short (1 opcode byte) or near (e9 / 0f 8x) jump to a label of this block."""
        code.extend(op + (b'\0' if len(op) == 1 and op[0] != 0xe9 else b'\0\0\0\0'))
        fixes.append((len(code), label))
    # At the entry of the frame function (0x921eb0, before its prologue): only rdi carries an
    # argument (rax, rcx, rdx, r11, xmm13-15 and the flags are free); no calls (rsp is misaligned
    # by 8 here), then the displaced prologue and back.
    # Variable pacing first: elapsed time since the last logic frame (rdtsc).
    emit(b'\x0f\x31')                                               # rdtsc
    emit(b'\x48\xc1\xe2\x20')                                       # shl rdx, 32
    emit(b'\x48\x09\xd0')                                           # or rax, rdx
    emit(b'\x4c\x8b\x1d\0\0\0\0', (last_tsc, 3))                       # mov r11, [last tsc]
    emit(b'\x48\x89\x05\0\0\0\0', (last_tsc, 3))                       # mov [last tsc], rax
    emit(b'\x4c\x29\xd8')                                           # sub rax, r11 (elapsed)
    cap_resume = None
    if fpsx_has('evcap') and fps > 60 or fpsx_has('evcap') and fps <= 45:
        emit(b'\x83\x3d\0\0\0\0\x03', (CAP_FLAG, 2))                   # cmp dword [cap flag], 3
        emit(b'\x0f\x82\0\0\0\0', (CAP_CAVE, 2))                      # jb CAP_CAVE (1: capped, 2: end it)
        cap_resume = t + len(code)
    emit(b'\x48\x8b\x0d\0\0\0\0', (tick_tsc, 3))                       # mov rcx, [tsc per tick]
    emit(b'\x48\x85\xc9')                                           # test rcx, rcx
    jump(b'\x74', 'locked')                                          # jz locked (not calibrated)
    # Not at 30 FPS: FPS_VAR allows one 60 Hz tick a frame at most (half speed there); the locked
    # path below makes exactly two, as the game's own 30 FPS step does.
    if fps > 45:
        emit(b'\x83\x3d\0\0\0\0\x00', (mode, 2))                       # cmp dword [mode], 0
        emit(b'\x0f\x85\0\0\0\0', (FPS_VAR, 2))                         # jne FPS_VAR
    labels['locked'] = len(code)
    # Locked: acc += 60 * vsync; the step is how many times acc passed fps (60/fps 60 Hz ticks a
    # frame)
    emit(b'\x8b\x05\0\0\0\0', (real, 2))                            # mov eax, [real]
    emit(b'\x6b\xc0\x3c')                                           # imul eax, eax, 60
    emit(b'\x03\x05\0\0\0\0', (acc, 2))                             # add eax, [acc]
    emit(b'\x45\x31\xdb')                                           # xor r11d, r11d
    emit(b'\x3d' + struct.pack('<I', fps))                          # loop: cmp eax, fps
    emit(b'\x72\x0a')                                               #   jb done
    emit(b'\x2d' + struct.pack('<I', fps))                          #   sub eax, fps
    emit(b'\x41\xff\xc3')                                           #   inc r11d
    emit(b'\xeb\xef')                                               #   jmp loop
    emit(b'\x89\x05\0\0\0\0', (acc, 2))                             # done: mov [acc], eax
    # fpsx nostep/raw: mov dword [vsync], 1 (10 bytes: c7 05 rel32 imm32) instead of mov [vsync], r11d (7)
    emit(*((b'\xc7\x05\0\0\0\0\x01\0\0\0', (VSYNC, 2)) if fpsx_has('nostep', 'raw')
           else (b'\x44\x89\x1d\0\0\0\0', (VSYNC, 3))))                       # mov [vsync], r11d
    emit(b'\xc5\x02\x2a\x3d\0\0\0\0', (real, 4))                    # vcvtsi2ss xmm15, [real]
    emit(b'\xc5\x02\x59\x3d\0\0\0\0', (scale, 4))                   # vmulss xmm15, [60/fps]
    emit(b'\xc5\x7a\x11\x3d\0\0\0\0', (dt, 4))                      # vmovss [dt], xmm15
    back = t + len(code)
    emit(b'\xff\x05\0\0\0\0', (frames, 2))                          # back: inc dword [frames]
    prologue = image[FPS_FRAME:FPS_FRAME + 6]
    if prologue != b'\x55\x48\x89\xe5\x41\x57':                     # push rbp; mov rbp, rsp; push r15
        sys.exit(f'frame function at {FPS_FRAME:#x}: unexpected {prologue.hex(" ")}')
    if fpsx_has('schedev'):                                         # cutscene_ai: the tail moves to EV_CAVE
        emit(b'\xe9\0\0\0\0', (EV_CAVE, 1))                           # jmp EV_CAVE (event step, prologue, jmp back)
    else:
        emit(prologue)
        emit(b'\xe9\0\0\0\0', (FPS_FRAME + 6, 1))                   # jmp back
    for end, label in fixes:
        if code[end - 2] in (0x74, 0x72, 0x77, 0xeb) and len(code) >= end:
            code[end - 1] = (labels[label] - end) & 0xff
    assert t + len(code) <= FPS_STUBS
    out.append(("fps per-frame step", t, bytes(code)))
    out.append(("fps variable pacing", FPS_VAR, fps_variable_code(real, acc_tsc, dt, scale, inv_tick,
                                                                last_dt, missed, back)))
    if cap_resume:
        out += fpsx_cap_patches(image, out, fps, real, dt, cap_resume, back)
    out.append(("fps frame hook", FPS_FRAME, b'\xe9' + rel32(FPS_FRAME, 5, t) + b'\xcc'))
    # float sites: vmovss xmmN, [dt]; jmp back
    stub = FPS_STUBS
    for site_index, (at, n) in enumerate(FPS_FLOAT_SITES):
        if not fpsx_float_enabled(site_index):
            continue
        # vcvtsi2ss xmmN, xmmM, r64: VEX3 c4 [R X B 00001] [W=1 vvvv L=0 pp=F3] 2a [11 N r]
        b0, b1, b2, b3, b4 = image[at:at + 5]
        if b0 != 0xC4 or b1 & 0x1F != 1 or b2 & 0x87 != 0x82 or b3 != 0x2A or b4 >> 6 != 3:
            sys.exit(f'float site {at:#x}: unexpected {image[at:at + 5].hex(" ")}')
        reg = (0 if b1 & 0x80 else 8) | (b4 >> 3 & 7)
        if n is not None and n != reg:
            sys.exit(f'float site {at:#x}: xmm{reg}, expected xmm{n}')
        if reg > 7:
            sys.exit(f'float site {at:#x}: xmm{reg} needs a 3-byte VEX')
        s = bytearray(b'\xc5\xfa\x10' + bytes([0x05 | reg << 3]) + rel32(stub, 8, dt))
        s += b'\xe9' + rel32(stub + 8, 5, at + 5)
        out.append((f"fps float site {at:#x}", stub, bytes(s)))
        out.append((f"fps float site {at:#x} jump", at, b'\xe9' + rel32(at, 5, stub)))
        stub += 16
    assert stub <= FPS_AREA[1]
    if fpsx_has('schedev'):
        assert stub <= EV_CAVE
        out.append(("event step (schedev)", EV_CAVE, fpsx_event_step_code(FPS_FRAME + 6, bytes(prologue))))
        out.append(("event step value", EV_STEP, struct.pack('<I', 1)))
    # real vsync readers
    for at in FPS_REAL_SITES + ([EV_ACTOR_STEP] if fpsx_has('evstep') else []) + \
            (FPS_STAGE_TIMER_SITES if fps > 60 and not fpsx_has('nostagetimer') else []):
        lea = image[at:at + 7]
        if lea[1] != 0x8D or (lea[2] & 0xC7) != 0x05 or \
                at + 7 + struct.unpack_from('<i', lea, 3)[0] != VSYNC:
            sys.exit(f'vsync lea at {at:#x}: unexpected {lea.hex(" ")}')
        out.append((f"real vsync {at:#x}", at + 3, rel32(at, 7, real)))
    if image[FPS_TIMER_DIV:FPS_TIMER_DIV + 2] != b'\xf7\xf7':
        sys.exit('mission timer div: unexpected')
    out.append(("mission timer rounding off", FPS_TIMER_DIV, b'\x90\x90'))
    at = FPS_BATTLE_FRAME
    if image[at:at + 14] != FPS_BATTLE_FRAME_ORIG:
        sys.exit('battle frame counter: unexpected')
    skip = 0x495613 - (at + 10)
    if not fpsx_has('noaiclock'):
        out.append(("battle frame counter skips step 0", at,
                    b'\x8b\x05' + rel32(at, 6, VSYNC) + b'\x85\xc0\x74' + bytes([skip]) +
                    b'\x31\xf6\xff\xc6'))
    for at in FPS_PER_SECOND:
        if image[at:at + 5] != b'\xb8\x3c\0\0\0':
            sys.exit(f'frames per second at {at:#x}: unexpected')
        out.append(("frames per second", at + 1, struct.pack('<I', fps)))
    if fpsx_has('gate', 'schedai'):
        out += fpsx_gate_patches(image, out)
    if fpsx_has('spawnsync', 'spawn60'):
        out += fpsx_spawn_patches(image, out)
    if fpsx_has('ai60', 'probe'):
        out += fpsx_ai_patches(image, out)
    if fpsx_has('offscreen60', 'schedoff'):
        out += fpsx_offscreen_patches(image, out, 2 if fpsx_has('offscreen60') else 1)
    if fpsx_has('schedai', 'schedoff', 'schedcd'):
        out += fpsx_sched_patches(image, out)
    if fpsx_has('galdt', 'evdt'):                                    # gallery_cutscene 2026-12-23
        out += fpsx_scene_dt_patches(image, out)
    return out
# ---- Field of view (fov): a scale on the scene views' vertical FOV (view +0x274, degrees),
# written live by the menu (gpu/shim: runtime_patch_variable(FOV_SCALE)). It applies where the
# view turns the FOV into the projection's radians (0x96edf2, view +0x148 for the camera's
# projection 0xb84d90) and where it derives the culling FOV (0x97dcd5), never to +0x274 itself:
# the camera blends that read it back (0x97b35a) keep the game's values. Cameras that set +0x148
# themselves (0x98a3b4..: events) keep theirs.
FOV_SCALE = 0x1124140               # float, 1.0 = the game's FOV (after the 2D caves)
FOV_SITES = [
    # vmulss xmm0, xmm0, [deg->rad] (8 bytes): (site, constant, cave)
    (0x96EDF2, 0xF60FDC, 0x1124150),
    (0x97DCD5, 0xF613B4, 0x1124170),
]
FOV_END = 0x11241D4                 # the end of the text segment


def fov_patches(image):
    if any(image[FOV_SCALE:FOV_END]):
        sys.exit(f'fov code cave at {FOV_SCALE:#x} is not empty')
    out = [("fov scale", FOV_SCALE, struct.pack('<f', 1.0)),
           ("fov scale writable", FOV_SCALE, WRITABLE(4))]
    for site, const, cave in FOV_SITES:
        original = b'\xc5\xfa\x59\x05' + rel32(site, 8, const)
        if image[site:site + 8] != original:
            sys.exit(f'fov site {site:#x}: unexpected {image[site:site + 8].hex(" ")}')
        code = (b'\xc5\xfa\x59\x05' + rel32(cave, 8, const) +             # vmulss xmm0, [deg->rad]
                b'\xc5\xfa\x59\x05' + rel32(cave + 8, 8, FOV_SCALE) +     # vmulss xmm0, [scale]
                b'\xe9' + rel32(cave + 16, 5, site + 8))                  # jmp back
        assert cave + len(code) <= FOV_END
        out.append((f"fov cave {site:#x}", cave, code))
        out.append((f"fov jump {site:#x}", site, b'\xe9' + rel32(site, 5, cave) + b'\xcc' * 3))
    return out


# ---- Cheats (cheats): hooks the menu's cheat options switch through a data block it writes
# (gpu/shim/ucport_cheats.cpp; offsets below must match it). Found from the FLiNG PC trainer's
# scripts and the PS4 code:
#  - AddUnitHp(unit index edi, float amount xmm0) at 0x549fc0 (the PC trainer's damage hook;
#    found with UC_WATCH on the player's HP): HP = clamp(HP + amount, 0, max), officers'
#    damage scaled. Damage to the enemy side is multiplied (or made -99999: super damage);
#    damage to the players is divided by the defense multiplier; to their allies, dropped.
#    (Unit::AddHp at 0x502840 is not it: two callers, healing.)
#  - Officer::AddExp(record rdi, gain esi, ...) at 0x6b9c10 (level-ups, then EXP +0x70): the
#    gain is multiplied, or 999999 (infinite EXP).
#  - Officer::Skill(record rdi, index esi) at 0x6ba690 (the officer screens read it): the record
#    is kept, for the menu's officer editor.
CHEAT_DATA = 0x1123000      # +0 side, +4 super damage, +5 allies no damage, +6 infinite EXP,
                            # +8/+0xc the players' unit indices, +0x18 damage x, +0x1c defense x,
                            # +0x20 EXP x, +0x24 -99999.0, +0x28 officer record
CHEAT_DATA_SIZE = 0x30
CHEAT_CODE = 0x1123040
CHEAT_END = 0x1123B80       # START_MOUNT_CAVE, then MOVIE_CAVES
# Starting mount (Story / Musou): battle setup 0x548950 builds the player's fixed mount record from
# the officer's default kind (officer table +0x2a, read by 0x6d6740 at 0x5489e8) with 0x6bfb60
# (rdi = r15, esi = kind) and puts it in stable slot 0x58 | (player != 0) (r12d = player index),
# which 0x54b590 makes the spawn use in Story/Musou. For player 1 the cave replaces the kind with
# the menu's choice (byte CHEAT_DATA + 0x17; 0xff = the game's own) when it is a valid kind (< 0x11).
START_MOUNT_SITE = 0x5489ED     # mov rdi, r15 ; mov esi, eax (5 bytes) -> back at 0x5489f2
START_MOUNT_CAVE = 0x1123B80
START_MOUNT_KIND = 0x1123017
CHEAT_DAMAGE = 0x549FC0     # vmovaps xmm1, xmm0; vxorps xmm0, xmm0, xmm0 (8 bytes)
CHEAT_STATE = 0x1191580     # -> battle state (units at +0xa5f20, 0x30 each)
CHEAT_EXP = 0x6B9C10        # push rbp; mov rbp, rsp; push r15 (6 bytes)
CHEAT_OFFICER = 0x6BA690    # cmp esi, 3; ja +9 (5 bytes)


class Asm:
    """A few bytes of code at a fixed address: rip-relative operands and jumps to absolute
    targets, short jumps to labels."""
    def __init__(self, org):
        self.org, self.items, self.labels = org, [], {}

    def label(self, name):
        self.items.append(('label', name))

    def raw(self, b):
        self.items.append(('raw', bytes(b)))

    def rip(self, op, target, tail=b''):
        """op (through the ModRM byte), disp32 to target, then tail (an immediate)."""
        self.items.append(('rip', bytes(op), target, bytes(tail)))

    def j8(self, op, name):
        self.items.append(('j8', op, name))

    def j32(self, op, target):
        self.items.append(('j32', bytes(op), target))

    def assemble(self):
        def size(it):
            return {'label': 0, 'raw': len(it[1]) if it[0] == 'raw' else 0,
                    'rip': len(it[1]) + 4 + len(it[3]) if it[0] == 'rip' else 0,
                    'j8': 2, 'j32': len(it[1]) + 4 if it[0] == 'j32' else 0}[it[0]]
        at = self.org
        for it in self.items:
            if it[0] == 'label':
                self.labels[it[1]] = at
            at += size(it)
        out, at = bytearray(), self.org
        for it in self.items:
            n = size(it)
            if it[0] == 'raw':
                out += it[1]
            elif it[0] == 'rip':
                out += it[1] + struct.pack('<i', it[2] - (at + n)) + it[3]
            elif it[0] == 'j8':
                d = self.labels[it[2]] - (at + 2)
                assert -128 <= d < 128
                out += bytes([it[1], d & 0xFF])
            elif it[0] == 'j32':
                out += it[1] + struct.pack('<i', it[2] - (at + n))
            at += n
        return bytes(out)


# ---- Weapon affinity (affinity=neutral, affinity=flinch) ------------------------------------
# After the affinity options of zmod, the PC mod by Fragonite (ideas by tetsuo9999); found again in
# the PS4 code, no code taken. 0x45a030(player, target's element) returns the entry of the 3 x 3 table
# at 0xde12f0: 0 / 2 = one side has the advantage, 1 = neutral (also what the game itself returns
# without the table when a battle flag is set). Its callers: damage, the advantage effects, flinching.
#   neutral: always 1.
#   flinch:  the table stays, but an officer with the advantage over the player's weapon can flinch
#            (0x591000 returned "no" for a 2 before its other checks).
AFFINITY_LOAD = 0x45A1D4            # mov eax, [rax + rcx*4] (3 bytes)
AFFINITY_FLINCH = 0x5910BC          # je 0x5911cd (6 bytes)


def affinity_patches(image, mode):
    at, original, new = {'neutral': (AFFINITY_LOAD, '8b0488', '6a0158'),           # push 1; pop rax
                         'flinch': (AFFINITY_FLINCH, '0f840b010000', '660f1f440000')}[mode]   # nop
    if image[at:at + len(original) // 2] != bytes.fromhex(original):
        sys.exit(f'weapon affinity at {at:#x}: unexpected {image[at:at + 6].hex(" ")}')
    return [(f'weapon affinity {mode}', at, bytes.fromhex(new))]


def cheat_patches(image):
    if any(image[CHEAT_DATA:CHEAT_END]):
        sys.exit(f'cheat code cave at {CHEAT_DATA:#x} is not empty')
    D = CHEAT_DATA
    side, onehit, allies, infexp, p0, p1 = D, D + 4, D + 5, D + 6, D + 8, D + 0xC
    dmgmul, defmul, expmul, onehit_value, officer = D + 0x18, D + 0x1C, D + 0x20, D + 0x24, D + 0x28
    # reserved u64 at +0x10: +0x10..+0x14 movie diagnostics (MOVIE_SEEN), +0x17 starting mount.
    data = struct.pack('<IBBBBIIQffffQ', 0xFFFFFFFF, 0, 0, 0, 0, 0xFFFFFFFF, 0xFFFFFFFF, 0xFF << 56,
                       1.0, 1.0, 1.0, -99999.0, 0)
    assert len(data) == CHEAT_DATA_SIZE
    out = [("cheat data", D, data), ("cheat data writable", D, WRITABLE(CHEAT_DATA_SIZE))]
    for site, original in ((CHEAT_DAMAGE, 'c5f828c8c5f857c0'), (CHEAT_EXP, '554889e54157'),
                           (CHEAT_OFFICER, '83fe037709')):
        if image[site:site + len(original) // 2] != bytes.fromhex(original):
            sys.exit(f'cheat site {site:#x}: unexpected {image[site:site + 8].hex(" ")}')

    a = Asm(CHEAT_CODE)
    # AddUnitHp(unit index edi, amount xmm0): only damage (amount < 0) changes; rax, rcx and
    # xmm1 are the function's own scratch registers.
    a.label('dmg')
    a.raw(b'\xc5\xf0\x57\xc9')                    # vxorps xmm1, xmm1, xmm1
    a.raw(b'\xc5\xf8\x2e\xc1')                    # vucomiss xmm0, xmm1
    a.j8(0x73, 'dmg_done')                         # jae done
    a.raw(b'\x81\xff\xc7\x00\x00\x00')            # cmp edi, 199
    a.j8(0x77, 'dmg_done')                         # ja done
    a.rip(b'\x48\x8b\x05', CHEAT_STATE)           # mov rax, [battle state]
    a.raw(b'\x48\x85\xc0')                        # test rax, rax
    a.j8(0x74, 'dmg_done')
    a.raw(b'\x89\xf9')                            # mov ecx, edi
    a.raw(b'\x48\x8d\x0c\x49')                    # lea rcx, [rcx + rcx*2]
    a.raw(b'\x48\xc1\xe1\x04')                    # shl rcx, 4
    a.raw(b'\x8b\x84\x08\x24\x5f\x0a\x00')        # mov eax, [rax + rcx + 0xa5f24] (side)
    a.rip(b'\x3b\x05', side)                      # cmp eax, [side]
    a.j8(0x75, 'dmg_enemy')                        # jne enemy
    a.rip(b'\x3b\x3d', p0)                        # cmp edi, [player 0's unit]
    a.j8(0x74, 'dmg_player')
    a.rip(b'\x3b\x3d', p1)                        # cmp edi, [player 1's unit]
    a.j8(0x74, 'dmg_player')
    a.rip(b'\x80\x3d', allies, b'\x00')           # cmp byte [allies], 0
    a.j8(0x75, 'dmg_zero')
    a.label('dmg_player')
    a.rip(b'\xc5\xfa\x5e\x05', defmul)            # vdivss xmm0, xmm0, [defense x]
    a.j8(0xEB, 'dmg_done')
    a.label('dmg_zero')
    a.raw(b'\xc5\xf8\x57\xc0')                    # vxorps xmm0, xmm0, xmm0
    a.j8(0xEB, 'dmg_done')
    a.label('dmg_enemy')
    a.rip(b'\xc5\xfa\x59\x05', dmgmul)            # vmulss xmm0, xmm0, [damage x]
    a.rip(b'\x80\x3d', onehit, b'\x00')           # cmp byte [super damage], 0
    a.j8(0x74, 'dmg_done')
    a.rip(b'\xc5\xfa\x5d\x05', onehit_value)      # vminss xmm0, xmm0, [-99999]
    a.label('dmg_done')
    a.raw(b'\xc5\xf8\x28\xc8')                    # vmovaps xmm1, xmm0 (displaced)
    a.raw(b'\xc5\xf8\x57\xc0')                    # vxorps xmm0, xmm0, xmm0 (displaced)
    a.j32(b'\xe9', CHEAT_DAMAGE + 8)
    # Officer::AddExp: only gains (esi > 0) change; xmm15 is free at the call.
    a.label('exp')
    a.raw(b'\x85\xf6')                            # test esi, esi
    a.j8(0x7E, 'exp_done')                         # jle done
    a.rip(b'\x80\x3d', infexp, b'\x00')           # cmp byte [infinite EXP], 0
    a.j8(0x74, 'exp_mul')
    a.raw(b'\xbe\x3f\x42\x0f\x00')                # mov esi, 999999
    a.j8(0xEB, 'exp_done')
    a.label('exp_mul')
    a.raw(b'\xc5\x02\x2a\xfe')                    # vcvtsi2ss xmm15, xmm15, esi
    a.rip(b'\xc5\x02\x59\x3d', expmul)            # vmulss xmm15, xmm15, [EXP x]
    a.raw(b'\xc4\xc1\x7a\x2c\xf7')                # vcvttss2si esi, xmm15
    a.label('exp_done')
    a.raw(b'\x55\x48\x89\xe5\x41\x57')            # push rbp; mov rbp, rsp; push r15 (displaced)
    a.j32(b'\xe9', CHEAT_EXP + 6)
    # Officer::Skill: keep the record.
    a.label('officer')
    a.rip(b'\x48\x89\x3d', officer)               # mov [officer], rdi
    a.raw(b'\x83\xfe\x03')                        # cmp esi, 3 (displaced)
    a.j32(b'\x0f\x87', CHEAT_OFFICER + 5 + 9)     # ja (the original's target)
    a.j32(b'\xe9', CHEAT_OFFICER + 5)
    code = a.assemble()
    assert CHEAT_CODE + len(code) <= CHEAT_END
    out.append(("cheat code", CHEAT_CODE, code))
    # Starting mount (see START_MOUNT_SITE).
    if image[START_MOUNT_SITE:START_MOUNT_SITE + 5] != bytes.fromhex('4c89ff89c6'):
        sys.exit(f'starting mount site at {START_MOUNT_SITE:#x}: unexpected code')
    c = START_MOUNT_CAVE
    cave = bytes.fromhex('4c89ff 89c6 4585e4 7510')                  # mov rdi,r15; mov esi,eax; test r12d,r12d; jnz back
    cave += b'\x80\x3d' + struct.pack('<i', START_MOUNT_KIND - (c + 17)) + b'\x11'  # cmp byte [kind], 0x11
    cave += b'\x73\x07'                                                # jae back
    cave += b'\x0f\xb6\x35' + struct.pack('<i', START_MOUNT_KIND - (c + 26))     # movzx esi, byte [kind]
    cave += b'\xe9' + struct.pack('<i', (START_MOUNT_SITE + 5) - (c + 31))     # back: jmp 0x5489f2
    assert len(cave) == 31 and c + len(cave) <= 0x1123C00
    out.append(("starting mount cave", c, cave))
    out.append(("starting mount jump", START_MOUNT_SITE,
                b'\xe9' + struct.pack('<i', c - (START_MOUNT_SITE + 5))))
    for site, label, length in ((CHEAT_DAMAGE, 'dmg', 8), (CHEAT_EXP, 'exp', 6),
                                (CHEAT_OFFICER, 'officer', 5)):
        jump = b'\xe9' + rel32(site, 5, a.labels[label])
        out.append((f"cheat jump {site:#x}", site, jump + b'\xcc' * (length - 5)))
    return out


# ---- Cloth / physics at 120 FPS (physics120) ---------------
# The cloth system (hair, capes, skirts: G1M NUNO/NUNV/NUNS objects, system update 0xac1e20 and
# its worker twin 0xac2340) calls one update per cloth type with the dt in SECONDS in xmm0:
#   0xac61e0 0xacbe30 0xad28d0 0xad9d10 0xad5fc0, each starting
#   vxorps xmm1,xmm1,xmm1 ; vucomiss xmm1,xmm0 ; jae <skip: only track the root>   (c5f057c9 c5f82ec8 73 xx)
# The steady-state solver (0xac7950) is a substep accumulator (n = floor((dt + rest) * rate), rate
# 60 Hz in the NUNV data) so a CORRECT dt is already handled at any frame rate. But some callers pass
# a FIXED 1/60: the mount reins (0x63ca98, vmovss xmm0,[0xf540b4]) and possibly the recorded cloth
# command. At 120 FPS that is one 1/60 step per 1/120 s: twice as fast. Fix: a dt of exactly
# 0x3c888889 becomes dt_global * (1/60) (the logic frame's seconds; the animation path computes
# the same product at 0x61e2e6). Any other dt (slow motion, 0) passes unchanged.
# Counters (readable live): PHYS_DATA+4 = how many updates were fixed (0 => the dt was right),
# PHYS_DATA+8 = solver steps (probe), PHYS_DATA+0xc = the last dt the solver got (probe).
PHYS_ARGS = []
PHYS_DATA = 0x1122D00      # +0 float 1/60 (0x3c888889), +4 u32 fixed updates, +8 u32 solver calls, +0xc float last solver dt
PHYS_CAVE = 0x1122D20      # five 0x30-byte caves, the probe cave at PHYS_CAVE + 0xf0
PHYS_END = 0x1122E40       # inside FPS_AREA, after FPS_VAR code (ends < 0x1122900) and the gate cave (0x1122C00..0x1122C80)
PHYS_CLOTH_SITES = [0xAC61F4, 0xACBE41, 0xAD28E5, 0xAD9D21, 0xAD5FD7]
PHYS_CLOTH_ORIG = bytes.fromhex('c5f057c9c5f82ec873')    # vxorps xmm1; vucomiss xmm1,xmm0; jae (opcode only)
PHYS_SOLVER = 0xAC7950                                   # ClothStep(this, a, b, xmm0 = dt)
PHYS_SOLVER_ORIG = bytes.fromhex('554889e54157')         # push rbp; mov rbp,rsp; push r15


def physics120_patches(image, existing, probe):
    """Caves for the dt fix (and the solver counters when probe). existing = the patches so far."""
    if not any(d == "fps data" for d, _, _ in existing):
        print('physics120: no fps patch (60 FPS): nothing to do')
        return []
    if any(image[PHYS_DATA:PHYS_END]):
        sys.exit(f'physics120 area at {PHYS_DATA:#x} is not empty')
    for desc, off, data in existing:
        if isinstance(data, (bytes, bytearray)) and off < PHYS_END and PHYS_DATA < off + len(data):
            sys.exit(f'physics120 area overlaps "{desc}"')
    dt = FPS_DATA + 8
    out = [("physics120 data", PHYS_DATA, struct.pack('<IIII', 0x3C888889, 0, 0, 0)),
           ("physics120 data writable", PHYS_DATA, WRITABLE(16))]
    for i, site in enumerate(PHYS_CLOTH_SITES):
        if image[site:site + 9] != PHYS_CLOTH_ORIG:
            sys.exit(f'physics120 cloth entry {site:#x}: unexpected {image[site:site + 9].hex(" ")}')
        c = PHYS_CAVE + 0x30 * i
        code = bytearray()
        # off 0  (8): vucomiss xmm0, [1/60]        ZF=1 only for exactly 0x3c888889
        code += b'\xc5\xf8\x2e\x05' + rel32(c + 0, 8, PHYS_DATA)
        # off 8  (2): jne L (+0x18 -> off 34)
        code += b'\x75\x18'
        # off 10 (2): jp L (unordered = NaN: leave it) (+0x16 -> off 34)
        code += b'\x7a\x16'
        # off 12 (8): vmovss xmm0, [dt global]      frames (60 Hz ticks) of this logic frame
        code += b'\xc5\xfa\x10\x05' + rel32(c + 12, 8, dt)
        # off 20 (8): vmulss xmm0, xmm0, [1/60]     -> seconds
        code += b'\xc5\xfa\x59\x05' + rel32(c + 20, 8, PHYS_DATA)
        # off 28 (6): inc dword [fixed updates]
        code += b'\xff\x05' + rel32(c + 28, 6, PHYS_DATA + 4)
        # off 34 (4): L: vxorps xmm1, xmm1, xmm1    (the displaced instructions)
        code += b'\xc5\xf0\x57\xc9'
        # off 38 (4): vucomiss xmm1, xmm0           (flags for the original jae at site + 8)
        code += b'\xc5\xf8\x2e\xc8'
        # off 42 (5): jmp site + 8                  (the original jae)
        code += b'\xe9' + rel32(c + 42, 5, site + 8)
        assert len(code) == 47 and len(code) <= 0x30, len(code)
        out.append((f"physics120 cloth entry cave {site:#x}", c, bytes(code)))
        # 8 bytes at the site: jmp cave (5) + 3 int3 (the old vucomiss tail, never executed)
        out.append((f"physics120 cloth entry jump {site:#x}", site, b'\xe9' + rel32(site, 5, c) + b'\xcc' * 3))
    if probe:
        if image[PHYS_SOLVER:PHYS_SOLVER + 6] != PHYS_SOLVER_ORIG:
            sys.exit(f'physics120 solver {PHYS_SOLVER:#x}: unexpected {image[PHYS_SOLVER:PHYS_SOLVER + 6].hex(" ")}')
        c = PHYS_CAVE + 0xF0
        code = bytearray()
        # off 0  (8): vmovss [last solver dt], xmm0
        code += b'\xc5\xfa\x11\x05' + rel32(c + 0, 8, PHYS_DATA + 0xC)
        # off 8  (6): inc dword [solver calls]
        code += b'\xff\x05' + rel32(c + 8, 6, PHYS_DATA + 8)
        # off 14 (6): the displaced prologue push rbp; mov rbp, rsp; push r15
        code += PHYS_SOLVER_ORIG
        # off 20 (5): jmp solver + 6
        code += b'\xe9' + rel32(c + 20, 5, PHYS_SOLVER + 6)
        assert len(code) == 25 and c + len(code) <= PHYS_END
        out.append(("physics120 solver probe cave", c, bytes(code)))
        out.append(("physics120 solver probe jump", PHYS_SOLVER, b'\xe9' + rel32(PHYS_SOLVER, 5, c) + b'\xcc'))
    return out


# ---- Cloth substep rate (physics120hz) ------------
# Each cloth object keeps its substep rate R in [obj+0x168] (60 Hz in the NUNV data); the solver does
# n = round((dt + rest) * R) substeps of h = 1/R per call, so at 117 FPS n alternates 1,0,1,0 and the
# cloth only changes every other frame. These are the 8 stores of R (constructors and the parameter
# setters of the five cloth types); each gets R = max(R, rate) when R > 0, flags preserved:
#   pushfq; vucomiss xmmN,[0.0]; jbe skip; vmaxss xmmN,xmmN,[rate]; inc [count]; skip: popfq; <the store>; jmp back
# (site, original store bytes, xmm register number)
PHYS2_DATA = 0x1122E40     # +0 float 0.0, +4 float rate, +8 u32 rates raised
PHYS2_CAVE = 0x1122E50     # 8 caves of 0x30
PHYS2_END = 0x1122FD0
PHYS2_SITES = [
    (0xAC4D01, bytes.fromhex('c4c17a118d68010000'), 1),   # vmovss [r13+0x168], xmm1   (type A ctor)
    (0xACAE72, bytes.fromhex('c5fa118368010000'), 0),     # vmovss [rbx+0x168], xmm0   (type B ctor)
    (0xAD1FF4, bytes.fromhex('c5fa118368010000'), 0),     # (type C ctor)
    (0xAD2651, bytes.fromhex('c5fa118368010000'), 0),     # (type C parameter setter)
    (0xAD5618, bytes.fromhex('c4c17a118568010000'), 0),   # vmovss [r13+0x168], xmm0   (type E ctor)
    (0xAD5D24, bytes.fromhex('c5fa118368010000'), 0),     # (type E parameter setter)
    (0xAD8EF8, bytes.fromhex('c5fa118368010000'), 0),     # (type D ctor)
    (0xAD95A1, bytes.fromhex('c5fa118368010000'), 0),     # (type D parameter setter)
]


def physics120hz_patches(image, existing, rate=None):
    """rate = substep Hz (default: the fps of the fps patch)."""
    fps = None
    for desc, off, data in existing:
        if desc == "frames per second" and isinstance(data, (bytes, bytearray)):
            fps = struct.unpack('<I', data)[0]
    if fps is None:
        print('physics120hz: no fps patch (60 FPS): nothing to do')
        return []
    rate = float(rate if rate else fps)
    if any(image[PHYS2_DATA:PHYS2_END]):
        sys.exit(f'physics120hz area at {PHYS2_DATA:#x} is not empty')
    for desc, off, data in existing:
        if isinstance(data, (bytes, bytearray)) and off < PHYS2_END and PHYS2_DATA < off + len(data):
            sys.exit(f'physics120hz area overlaps "{desc}"')
    out = [("physics120hz data", PHYS2_DATA, struct.pack('<ffI', 0.0, rate, 0) + bytes(4)),
           ("physics120hz data writable", PHYS2_DATA, WRITABLE(16))]
    for i, (site, orig, reg) in enumerate(PHYS2_SITES):
        if image[site:site + len(orig)] != orig:
            sys.exit(f'physics120hz rate store {site:#x}: unexpected {image[site:site + len(orig)].hex(" ")}')
        c = PHYS2_CAVE + 0x30 * i
        code = bytearray()
        code += b'\x9c'                                                           # off 0   pushfq
        code += bytes([0xC5, 0xF8, 0x2E, 0x05 | reg << 3]) + rel32(c + 1, 8, PHYS2_DATA)    # off 1  vucomiss xmmN, [0.0]
        code += b'\x76\x0e'                                                       # off 9   jbe skip (R <= 0 or NaN: leave it)
        code += bytes([0xC5, 0x80 | (~reg & 15) << 3 | 0x02, 0x5F, 0x05 | reg << 3]) + \
            rel32(c + 11, 8, PHYS2_DATA + 4)                                       # off 11  vmaxss xmmN, xmmN, [rate]
        code += b'\xff\x05' + rel32(c + 19, 6, PHYS2_DATA + 8)                     # off 19  inc dword [raised]
        code += b'\x9d'                                                           # off 25  skip: popfq
        code += orig                                                               # off 26  the displaced store
        code += b'\xe9' + rel32(c + 26 + len(orig), 5, site + len(orig))           # jmp back
        assert len(code) in (39, 40) and len(code) <= 0x30
        out.append((f"physics120hz rate cave {site:#x}", c, bytes(code)))
        out.append((f"physics120hz rate jump {site:#x}", site,
                    b'\xe9' + rel32(site, 5, c) + b'\xcc' * (len(orig) - 5)))
    assert PHYS2_CAVE + 0x30 * len(PHYS2_SITES) <= PHYS2_END
    return out


# World-to-screen for 2D overlays (enemy health bars, markers): the views' screen matrix is
# built at 0x96ee27 from the viewport size times these (0.5, -0.5), only used there; scaled to
# the 1920x1080 layout. (The y offset also uses the 0.5: exact for 16:9 sizes.)
SCREEN_MATRIX = (0xF60FE0, 0.5, -0.5)

def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out_dir, path = sys.argv[1], sys.argv[2]
    image, *_ = disasm.load(out_dir)
    patches = []
    hud_mode = None
    for arg in sys.argv[3:]:
        if arg.startswith('fpsx='):
            FPSX.update(t for t in arg[5:].split(',') if t)
        elif arg.startswith('hud='):
            hud_mode = arg[4:]      # applied with scene=WxH (ultrawide agent, 2026-11-06)
    for arg in sys.argv[3:]:
        if arg.startswith('fpsx=') or arg.startswith('hud='):
            continue
        if arg == 'fov':
            patches += fov_patches(image)
            continue
        if arg == 'cheats':
            patches += cheat_patches(image)
            continue
        if arg in ('affinity=neutral', 'affinity=flinch'):
            patches += affinity_patches(image, arg[9:])
            continue
        if arg == 'graphicstab':
            # Options > GRAPHICS opens the port's menu, main menu > QUIT GAME (tools/dw8_native_menu.py)
            patches += dw8_native_menu.patches(image, WRITABLE)
            continue
        m = re.fullmatch(r'modelpool=(0x[0-9a-fA-F]+|\d+),(0x[0-9a-fA-F]+|\d+)', arg)
        if m:
            # modelpool=<vertex block>,<index block>: also the index-data block (0x19000), the
            # fifth dword of the same descriptors (mov dword [rbp-0x30] / [rbp-0x38], 0x19000).
            size, isize = int(m.group(1), 0), int(m.group(2), 0)
            for site, isite in ((0x631D4D, 0x631D6D), (0x663D1E, 0x663D3A)):
                assert struct.unpack_from('<I', image, site + 3)[0] == 0x69000, hex(site)
                assert image[isite:isite + 2] == b'\xc7\x45' and \
                    struct.unpack_from('<I', image, isite + 3)[0] == 0x19000, hex(isite)
                patches.append((f"model pool vertex block {site:#x}", site + 3, struct.pack('<I', size)))
                patches.append((f"model pool index block {isite:#x}", isite + 3, struct.pack('<I', isize)))
            continue
        m = re.fullmatch(r'modelpool=(0x[0-9a-fA-F]+|\d+)', arg)
        if m:
            # Model swaps (tools/redhare_*.py): the GPU memory pool whose vertex-data block is
            # 0x69000 bytes per model (pool descriptors built at 0x631d4d / 0x663d1e: mov dword
            # [rbp-x], 0x69000; the index data follows the block, so larger vertex buffers ran
            # into it). The block size is raised for both descriptors.
            size = int(m.group(1), 0)
            for site in (0x631D4D, 0x663D1E):
                assert image[site:site + 2] == b'\xc7\x45' and \
                    struct.unpack_from('<I', image, site + 3)[0] == 0x69000, hex(site)
                patches.append((f"model pool vertex block {site:#x}", site + 3, struct.pack('<I', size)))
            continue
        if arg in ('physics120', 'physics120probe') or re.fullmatch(r'physics120hz(=\d+)?', arg):
            PHYS_ARGS.append(arg)       # applied after the loop (needs the fps patch's data)
            continue
        m = re.fullmatch(r'fps=(\d+)', arg)
        if m:
            if int(m.group(1)) != 60:
                patches += fps_patches(image, int(m.group(1)))
            continue
        m = re.fullmatch(r'viewports=(\d+)x(\d+)', arg)
        if m:
            # Viewport sizes stored as two floats in one 64-bit constant:
            # movabs r64, 0x4487000044f00000 (1920.0f, 1080.0f) at camera/scene/UI setup.
            w, h = int(m.group(1)), int(m.group(2))
            packed = struct.pack('<ff', 1920.0, 1080.0)
            new = struct.pack('<ff', float(w), float(h))
            text = [(a, s) for a, s, f in disasm.load(out_dir)[2] if f & 1]
            for mm in re.finditer(re.escape(packed), bytes(image)):
                at = mm.start() - 2
                if not any(a <= at < a + s for a, s in text):
                    continue
                if image[at] not in (0x48, 0x49) or not 0xB8 <= image[at + 1] <= 0xBF:
                    continue
                patches.append((f"viewport size at {at:#x}", at + 2, new))
            continue
        m = re.fullmatch(r'scene=(\d+)x(\d+)', arg)
        if m:
            w, h = int(m.group(1)), int(m.group(2))
            for desc, at, fmt in SCENE_SITES:
                original, new = struct.pack(fmt, 1920, 1080), struct.pack(fmt, w, h)
                if image[at:at + 8] != original:
                    sys.exit(f'{desc} at {at:#x}: expected {original.hex(" ")}, found {image[at:at + 8].hex(" ")}')
                patches.append((desc, at, new))
            for desc, wat, wsize, hat, hsize in CAMERA_IMMEDIATES:
                for at, size, original, value in ((wat, wsize, 1920.0, w), (hat, hsize, 1080.0, h)):
                    imm = at + size - 4
                    if image[at] not in (0xC7, 0x41) or struct.unpack_from('<f', image, imm)[0] != original:
                        sys.exit(f'{desc} at {at:#x}: unexpected {image[at:at + size].hex(" ")}')
                    patches.append((desc, imm, struct.pack('<f', value)))
            for desc, at, original in VIEW_HEIGHTS:
                if image[at:at + 4] not in (b'\xc7\x80\xec\x02', b'\xc7\x83\xec\x02') or \
                        struct.unpack_from('<f', image, at + 6)[0] != original:
                    sys.exit(f'{desc} at {at:#x}: unexpected {image[at:at + 10].hex(" ")}')
                patches.append((desc, at + 6, struct.pack('<f', original * h / 1080)))
            for desc, at, original, new in SPLIT_PRESETS:
                if struct.unpack_from('<4f', image, at) != tuple(float(v) for v in original):
                    sys.exit(f'{desc} at {at:#x}: unexpected {image[at:at + 16].hex(" ")}')
                patches.append((desc, at, struct.pack('<4f', *(float(v) for v in new(w, h)))))
            if hud_mode:
                # Another aspect than 16:9 (ultrawide agent): Hor+ projection, the 2D layout
                # centred or stretched, exact overlay offsets (tools/dw8_ultrawide.py).
                patches += dw8_ultrawide.patches(image, w, h, hud_mode)
                print(f'ultrawide: {dw8_ultrawide.Layout(w, h, hud_mode)}')
            if any(image[CAVE_AREA[0]:CAVE_AREA[1]]):
                sys.exit(f'code cave at {CAVE_AREA[0]:#x} is not empty')
            for desc, site, original, back, cave, code, jmp, data in CAVES if not hud_mode else ():
                original = bytes.fromhex(original)
                if image[site:site + len(original)] != original:
                    sys.exit(f'{desc} at {site:#x}: unexpected code')
                code = bytearray.fromhex(code)
                struct.pack_into('<i', code, jmp + 1, back - (cave + jmp + 5))
                values = data(w, h)
                code += struct.pack(f'<{len(values)}f', *values)
                assert cave + len(code) <= CAVE_AREA[1]
                patches.append((f"{desc} cave", cave, bytes(code)))
                jump = b'\xe9' + struct.pack('<i', cave - (site + 5))
                patches.append((f"{desc} jump", site, jump + b'\xcc' * (len(original) - len(jump))))
            if any(image[MOVIE_AREA[0]:MOVIE_AREA[1]]):
                sys.exit(f'movie code cave at {MOVIE_AREA[0]:#x} is not empty')
            for index, (desc, site, original, cave, build) in enumerate(MOVIE_CAVES, 1):
                original = bytes.fromhex(original)
                if image[site:site + len(original)] != original:
                    sys.exit(f'{desc} at {site:#x}: unexpected code')
                back = site + len(original)
                code = build(w, h, cave, index)
                code += b'\xe9' + struct.pack('<i', back - (cave + len(code) + 5))
                assert cave + len(code) <= MOVIE_AREA[1]
                patches.append((f"{desc} cave", cave, code))
                jump = b'\xe9' + struct.pack('<i', cave - (site + 5))
                patches.append((f"{desc} jump", site, jump + b'\xcc' * (len(original) - len(jump))))
            at, x, y = SCREEN_MATRIX
            if struct.unpack_from('<ff', image, at) != (x, y):
                sys.exit(f'screen matrix constants at {at:#x}: unexpected')
            if not hud_mode:    # else dw8_ultrawide sets it with its own offsets
                patches.append(("screen matrix scale", at, struct.pack('<ff', x * 1920 / w, y * 1080 / h)))
            continue
        m = re.fullmatch(r'(render|display|targets)=(\d+)x(\d+)', arg)
        if not m:
            sys.exit(f'unknown option {arg}')
        kind, w, h = m.group(1), int(m.group(2)), int(m.group(3))
        for pair in SIZE_SITES[kind]:
            for (desc, at, imm, original), value in zip(pair, (w, h)):
                current = struct.unpack_from('<I', image, at + imm)[0]
                if not any(image[at:at + len(op)] == op for op in OPCODES[imm]) or current != original:
                    sys.exit(f'{desc} at {at:#x}: expected an immediate {original}, found {image[at:at + 10].hex(" ")}')
                patches.append((desc, at + imm, struct.pack('<I', value)))
    if PHYS_ARGS:
        if any(a in ('physics120', 'physics120probe') for a in PHYS_ARGS):
            patches += physics120_patches(image, patches, 'physics120probe' in PHYS_ARGS)
        for a in PHYS_ARGS:
            if a.startswith('physics120hz'):
                patches += physics120hz_patches(image, patches, int(a.split('=')[1]) if '=' in a else None)
    with open(path, 'wb') as f:
        f.write(b'BBPATCH2' + struct.pack('<QQ', 0, len(patches)))
        for desc, offset, data in patches:
            if isinstance(data, WRITABLE):
                f.write(struct.pack('<QQ', offset | 1 << 63, data.length))
                print(f'{desc}: {offset:#x} {data.hex()}')
                continue
            f.write(struct.pack('<QQ', offset, len(data)) + data)
            print(f'{desc}: {offset:#x} <- {data.hex()}')
    print(f'{len(patches)} patches -> {path}')


main()
