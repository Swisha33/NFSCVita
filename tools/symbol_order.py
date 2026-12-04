"""Writes an lld symbol ordering file from a sampler run (setting sampler=on), hottest functions first.

    python tools/symbol_order.py samples.bin build-release-clangpgo/NFSCVita.elf out.txt [--min N]

Every function with at least N samples (own or as the caller in lr) is listed by mangled name, so the linker puts the
code a race runs next to each other (fewer instruction cache and TLB misses). Build with
tools/build.ps1 ... -SymbolOrder out.txt. The file names functions of one build: write it again after code changes
(names that no longer exist are ignored by the linker, --no-warn-symbol-ordering).
"""
import argparse, bisect, collections, os, struct, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from samples import find_nm


def symbols(elf):
    out = subprocess.run([find_nm(), '--numeric-sort', '--defined-only', elf], capture_output=True,
                         text=True, errors='replace').stdout
    addrs, names = [], []
    for line in out.splitlines():
        parts = line.split(' ', 2)
        if len(parts) < 3 or parts[1] not in 'tTwW':
            continue
        try:
            addrs.append(int(parts[0], 16) & ~1)
        except ValueError:
            continue
        names.append(parts[2])
    return addrs, names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('samples')
    ap.add_argument('elf')
    ap.add_argument('out')
    ap.add_argument('--min', type=int, default=2)
    a = ap.parse_args()
    data = open(a.samples, 'rb').read()
    _, _, interval, _, start_addr, _ = struct.unpack_from('<6I', data, 0)
    words = struct.unpack_from('<%dI' % ((len(data) - 24) // 4), data, 24)
    addrs, names = symbols(a.elf)
    bias = 0
    for i, n in enumerate(names):
        if n.startswith('_ZN2pf7sampler5start'):
            bias = (start_addr & ~1) - addrs[i]
            break
    count = collections.Counter()
    i = -2
    while i + 3 < len(words):
        i += 2
        pc, lr = words[i], words[i + 1]
        if pc >> 24 == 0xfe:
            i += ((pc & 0xffffff) + 1) & ~1
            continue
        if pc == 0xffffffff or pc >= 0xff000000:
            continue
        for x, w in ((pc, 2), (lr, 1)):
            k = bisect.bisect_right(addrs, (x - bias) & ~1) - 1
            if k >= 0:
                count[names[k]] += w
    hot = [n for n, c in count.most_common() if c >= a.min and not n.startswith('$')]
    with open(a.out, 'w', newline='\n') as f:
        f.write('\n'.join(hot) + '\n')
    print('%d functions written to %s (load bias 0x%x)' % (len(hot), a.out, bias))


if __name__ == '__main__':
    main()
