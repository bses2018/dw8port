"""Summarizes a UC_SAMPLE_PROFILE file: per sampled thread, the functions it was in (self) and
the functions on its stack (inclusive), as a share of its samples.

usage: python -I sample_report.py <samples.txt> <uncharted.exe> [--skip 0.4] [--top 25]
--skip drops that fraction of the file's first samples (loading screens). --from/--to keep the
samples between two Unix times (the sampler's "# t=" marks, about once a second; no --skip then).
Frames in uncharted.exe are symbolized with llvm-symbolizer; other modules are shown by name.
"""
import argparse
import collections
import struct
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument('samples')
parser.add_argument('exe')
parser.add_argument('--skip', type=float, default=0.4)
parser.add_argument('--top', type=int, default=25)
parser.add_argument('--from', dest='start', type=int)
parser.add_argument('--to', dest='end', type=int)
parser.add_argument('--symbolizer', default='C:/msys64/clang64/bin/llvm-symbolizer.exe')
args = parser.parse_args()

with open(args.exe, 'rb') as f:
    header = f.read(4096)
pe = struct.unpack_from('<I', header, 0x3c)[0]
image_base = struct.unpack_from('<Q', header, pe + 24 + 24)[0]  # OptionalHeader.ImageBase (PE32+)
exe_name = args.exe.replace('\\', '/').rsplit('/', 1)[-1].lower()

lines = open(args.samples, encoding='utf-8', errors='replace').read().splitlines()
if args.start is not None or args.end is not None:
    kept, now = [], 0
    for line in lines:
        if line.startswith('# t='):
            now = int(line[4:])
        elif (args.start is None or now >= args.start) and (args.end is None or now < args.end):
            kept.append(line)
    lines = kept
else:
    lines = lines[int(len(lines) * args.skip):]
samples = [line.split() for line in lines if line.strip() and not line.startswith('#')]

addresses = set()
for sample in samples:
    for frame in sample[1:]:
        module, _, offset = frame.rpartition('+')
        if module.lower() == exe_name:
            addresses.add(image_base + int(offset, 16))

names = {}
if addresses:
    ordered = sorted(addresses)
    result = subprocess.run([args.symbolizer, '--obj', args.exe, '--demangle', '--functions=short',
                             '--no-inlines'], input='\n'.join(hex(a) for a in ordered) + '\n',
                            capture_output=True, text=True)
    blocks = result.stdout.strip().split('\n\n')
    for address, block in zip(ordered, blocks):
        name = block.split('\n', 1)[0].strip()
        names[address] = name if name and name != '??' else hex(address)


def label(frame):
    module, _, offset = frame.rpartition('+')
    if module.lower() == exe_name:
        return names.get(image_base + int(offset, 16), frame)
    return module


by_thread = collections.defaultdict(list)
for sample in samples:
    by_thread[sample[0]].append([label(f) for f in sample[1:]])

for thread, stacks in sorted(by_thread.items()):
    total = len(stacks)
    self_count = collections.Counter(stack[0] for stack in stacks if stack)
    inclusive = collections.Counter()
    for stack in stacks:
        inclusive.update(set(stack))
    print(f'=== thread {thread}: {total} samples')
    print('  self:')
    for name, n in self_count.most_common(args.top):
        print(f'    {100 * n / total:5.1f}%  {name[:120]}')
    print('  inclusive:')
    for name, n in inclusive.most_common(args.top):
        print(f'    {100 * n / total:5.1f}%  {name[:120]}')
