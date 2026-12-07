"""vsync_uses.py <out dir> [target hex] - every `lea reg, [rip+target]` of the game image and the
first later instruction that reads through reg: how DW8 uses its vsync interval (frames per
vblank, 0x113f83c). Prints a summary by use kind and the sites. For the frame-rate unlock."""
import collections, re, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import disasm, capstone
from capstone import x86

out = sys.argv[1]
target = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x113f83c
image, entry, segs, names, relocs = disasm.load(out)
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
md.detail = True
md.skipdata = True
regname = lambda r: md.reg_name(r) if r else ''
uses = collections.Counter()
sites = []
for a, s, f in segs:
    if not f & 1:
        continue
    code = image[a:a + s]
    pos = 0
    for m in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d](....)', code, re.S):
        at = a + m.start()
        disp = int.from_bytes(m.group(1), 'little', signed=True)
        if at + 7 + disp != target:
            continue
        ins = list(md.disasm(image[at:at + 120], at))
        if not ins or ins[0].mnemonic != 'lea':
            continue
        reg = ins[0].operands[0].reg
        kind, use = 'none', None
        for i in ins[1:20]:
            mem = [o for o in i.operands if o.type == x86.X86_OP_MEM and o.mem.base == reg]
            if mem:
                kind = i.mnemonic + (' write' if i.operands[0].type == x86.X86_OP_MEM and i.operands[0].mem.base == reg and i.mnemonic.startswith('mov') else '')
                use = i
                break
            # reg overwritten before use
            if i.operands and i.operands[0].type == x86.X86_OP_REG and i.operands[0].reg == reg and i.mnemonic not in ('cmp', 'test'):
                kind = 'overwritten'
                break
            if i.mnemonic in ('ret', 'jmp') :
                kind = 'passed/branch'
                break
            if i.mnemonic == 'call':
                kind = 'passed to call'
                break
        uses[kind] += 1
        sites.append((at, kind, use))
print(f'{len(sites)} lea sites of {target:#x}')
for k, n in uses.most_common():
    print(f'  {n:4d} {k}')
if '-v' in sys.argv:
    for at, kind, use in sites:
        print(f'{at:#x} {kind}: {use.mnemonic + " " + use.op_str if use else ""}')
