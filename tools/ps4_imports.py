"""List the imported PS4 functions of a decrypted SELF (eboot.bin / .elf / .prx).

Usage: python ps4_imports.py <aerolib.inl> <file> [<file> ...] > imports.tsv
Output columns: file, module, library, nid, name
"""
import re
import struct
import sys

DT_SCE_NEEDED_MODULE = 0x6100000F
DT_SCE_IMPORT_LIB = 0x61000015
DT_SCE_STRTAB = 0x61000035
DT_SCE_STRSZ = 0x61000037
DT_SCE_SYMTAB = 0x61000039
DT_SCE_SYMTABSZ = 0x6100003F
PT_DYNAMIC = 2
PT_SCE_DYNLIBDATA = 0x61000000

B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"


def decode_id(s):
    n = 0
    for c in s:
        n = n * 64 + B64.index(c)
    return n


def load_names(path):
    names = {}
    for m in re.finditer(r'STUB\(\s*"([^"]+)"\s*,\s*([^)\s]+)\s*\)', open(path, encoding="utf-8").read()):
        names[m.group(1)] = m.group(2)
    return names


def read_self(path):
    d = open(path, "rb").read()
    if d[:4] != b"\x4f\x15\x3d\x1d":
        raise ValueError(f"{path}: not a SELF")
    nseg = struct.unpack_from("<H", d, 0x18)[0]
    elf = 0x20 + nseg * 0x20
    segs = {}
    for i in range(nseg):
        flags, off, _, size = struct.unpack_from("<QQQQ", d, 0x20 + i * 0x20)
        if flags & 0x800:  # blocked segment: holds the data of program header (flags >> 20)
            segs[(flags >> 20) & 0xFFF] = off
    phoff = struct.unpack_from("<Q", d, elf + 0x20)[0]
    phnum = struct.unpack_from("<H", d, elf + 0x38)[0]
    phdrs = [struct.unpack_from("<IIQQQQQQ", d, elf + phoff + i * 56) for i in range(phnum)]
    return d, segs, phdrs


def imports(path):
    d, segs, phdrs = read_self(path)
    dl_idx = next(i for i, p in enumerate(phdrs) if p[0] == PT_SCE_DYNLIBDATA)
    dl_off = segs[dl_idx]
    dl_file = phdrs[dl_idx][2]
    dyn = next(p for p in phdrs if p[0] == PT_DYNAMIC)
    dyn_off = dl_off + (dyn[2] - dl_file)

    tags = []
    for i in range(dyn[5] // 16):
        tag, val = struct.unpack_from("<qQ", d, dyn_off + i * 16)
        if tag == 0:
            break
        tags.append((tag & 0xFFFFFFFF, val))
    get = lambda t: next(v for k, v in tags if k == t)
    strtab = dl_off + get(DT_SCE_STRTAB)
    symtab = dl_off + get(DT_SCE_SYMTAB)
    symsz = get(DT_SCE_SYMTABSZ)

    def cstr(off):
        end = d.index(b"\0", strtab + off)
        return d[strtab + off:end].decode()

    mods = {v >> 48: cstr(v & 0xFFFFFFFF) for k, v in tags if k == DT_SCE_NEEDED_MODULE}
    libs = {v >> 48: cstr(v & 0xFFFFFFFF) for k, v in tags if k == DT_SCE_IMPORT_LIB}

    out = []
    for i in range(symsz // 24):
        st_name, st_info, _, st_shndx, st_value, _ = struct.unpack_from("<IBBHQQ", d, symtab + i * 24)
        if st_shndx != 0 or st_name == 0:
            continue
        parts = cstr(st_name).split("#")
        if len(parts) != 3:
            continue
        nid, lib, mod = parts
        kind = "func" if (st_info & 0xF) == 2 else "data" if (st_info & 0xF) == 1 else "other"
        out.append((mods.get(decode_id(mod), mod), libs.get(decode_id(lib), lib), nid, kind))
    return out


def main():
    names = load_names(sys.argv[1])
    print("file\tmodule\tlibrary\tnid\tkind\tname")
    for path in sys.argv[2:]:
        short = path.replace("\\", "/").split("/")[-1]
        for mod, lib, nid, kind in sorted(set(imports(path))):
            print(f"{short}\t{mod}\t{lib}\t{nid}\t{kind}\t{names.get(nid, '?')}")


if __name__ == "__main__":
    main()
