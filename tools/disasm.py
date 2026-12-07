"""Disassemble the converted eboot image with import names (capstone).

Usage: python tools/disasm.py <out dir with boot.bin> [--callers NAME] [--at ADDR [--count N]]
  --callers NAME   every call site of the import NAME (substring of the API name), with context
  --at ADDR        disassemble from guest offset ADDR (hex)
Import names come from src/import_names*.inc (NID -> symbol).
"""
import argparse, re, struct, sys
from pathlib import Path

root = Path(__file__).resolve().parent.parent
def load(out):
    raw = (Path(out) / 'boot.bin').read_bytes()
    magic, size, entry, ns, nr, ni, flags = struct.unpack_from('<8s6Q', raw, 0)
    pos = 56
    segs = [struct.unpack_from('<3Q', raw, pos + i * 24) for i in range(ns)]; pos += ns * 24
    names = [raw[pos + i * 128:pos + i * 128 + 128].split(b'\0', 1)[0].decode() for i in range(ni)]; pos += ni * 128
    relocs = [struct.unpack_from('<QQqq', raw, pos + i * 32) for i in range(nr)]; pos += nr * 32
    return raw[pos:pos + size], entry, segs, names, relocs

def symbols():
    table = {}
    for inc in sorted((root / 'src').glob('import_names*.inc')):
        for nid, sym in re.findall(r'\{"([^"#]+)#[^"]*","([^"]*)"\}', inc.read_text(encoding='utf-8')):
            table.setdefault(nid, sym)
    return table

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out'); ap.add_argument('--callers'); ap.add_argument('--at'); ap.add_argument('--count', type=int, default=60)
    ap.add_argument('--before', type=lambda v: int(v, 0), default=0x60)
    a = ap.parse_args()
    image, entry, segs, names, relocs = load(a.out)
    sym = symbols()
    api = [sym.get(n.split('#')[0], n) for n in names]
    got = {t: api[v] for t, k, v, ad in relocs if k == 1}
    text = [(addr, size) for addr, size, fl in segs if fl & 1]
    stubs = {}
    for addr, size in text:
        seg = image[addr:addr + size]
        for m in re.finditer(rb'\xff\x25(....)', seg, re.S):
            at = addr + m.start(); slot = at + 6 + struct.unpack('<i', m.group(1))[0]
            if slot in got: stubs[at] = got[slot]
    import capstone  # only for disassembly: load() works without it
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    def label(i):
        s = f'{i.address:#010x}: {i.mnemonic:7} {i.op_str}'
        if i.mnemonic in ('call', 'jmp') and i.op_str.startswith('0x'):
            t = int(i.op_str, 16)
            if t in stubs: s += f'    ; {stubs[t]}'
        if 'rip +' in i.op_str or 'rip -' in i.op_str:
            m = re.search(r'rip ([+-]) (0x[0-9a-f]+)', i.op_str)
            t = i.address + i.size + (int(m.group(2), 16) * (1 if m.group(1) == '+' else -1))
            extra = ''
            if t in got: extra = got[t]
            elif t < len(image):
                bs = image[t:t + 48].split(b'\0', 1)[0]
                if len(bs) >= 4 and all(32 <= c < 127 for c in bs): extra = repr(bs.decode())
            s += f'    ; [{t:#x}] {extra}'
        return s
    def dump(start, count):
        for n, i in enumerate(md.disasm(image[start:start + count * 15], start)):
            if n >= count: break
            print(label(i))
    if a.at:
        dump(int(a.at, 16), a.count)
    if a.callers:
        targets = {at for at, n in stubs.items() if a.callers in n}
        for addr, size in text:
            seg = image[addr:addr + size]
            for m in re.finditer(rb'\xe8(....)', seg, re.S):
                at = addr + m.start(); dest = at + 5 + struct.unpack('<i', m.group(1))[0]
                if dest in targets:
                    print(f'\n=== call {stubs[dest]} at {at:#x}')
                    lo = at - a.before
                    insns = list(md.disasm(image[lo:at + 5], lo))
                    # resynchronise: keep the tail that ends exactly at the call
                    for k in range(len(insns)):
                        if insns[-1].address == at: break
                    for i in insns[-24:]: print(label(i))
if __name__ == '__main__':
    main()
