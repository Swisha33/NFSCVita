"""Reads census.txt from a memory census run (census build, setting census=1; src/nfsc/census.cpp).

    python tools/census.py census.txt build-release-clang-census/NFSCVita.elf [--top N] [--min-frames F]
                           [--skip LOW-HIGH ...] [--pairs]

Each line of census.txt is one (kind, part, site bucket) with its count, the race frames it was seen in, two sample
guest addresses and up to four (part, site) of the other side. Sites are host code addresses in 128-byte buckets; the
"anchor" line gives the run's address of census::access, from which the load offset follows.

Prints, per part of the rest of the frame (flush1: the sim steps' event flush, flush2: the second event flush, game:
the rest of the game thread, thread: other guest threads), the rest-side functions that share memory with the display
call (summed count, most race frames, sample addresses, the display-side functions), and with --pairs every
(display function, rest function) pair. --skip leaves out entries whose sample addresses all lie in a range (for
example the game thread's stack and thread block, logged by the run as "census: game thread block ...").

Kinds: R-then-Dw (the display call writes what the rest of the frame used before it), Rw-then-Dr (it reads what the
rest wrote before it), D-then-Rw (the rest writes what the last display call used), Dw-then-Rr (the rest reads what
the last display call wrote).
"""
import argparse, bisect, collections, os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from samples import symbols, short  # noqa: E402

PARTS = ('tail', 'flush1', 'flush2', 'game', 'thread')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('census')
    ap.add_argument('elf')
    ap.add_argument('--top', type=int, default=40)
    ap.add_argument('--min-frames', type=int, default=50)
    ap.add_argument('--skip', action='append', default=[], help='LOW-HIGH hex guest address range')
    ap.add_argument('--pairs', action='store_true')
    a = ap.parse_args()
    skips = [tuple(int(x, 16) for x in r.split('-')) for r in a.skip]

    addrs, names = symbols(a.elf)
    anchor_sym = next((x for x, n in zip(addrs, names) if n.startswith('census::access(')), None)
    if anchor_sym is None:
        sys.exit('census::access not in the ELF: not a census build?')
    lines = open(a.census, encoding='utf-8', errors='replace').read().splitlines()
    print(lines[0])
    offset = int(next(l for l in lines if l.startswith('anchor ')).split()[1], 16) - anchor_sym

    def name(site):
        if site == 0:
            return '?'
        i = bisect.bisect_right(addrs, (site - offset) & ~1) - 1
        n = short(names[i]) if i >= 0 else '%08x' % site
        return n.replace('guest ', 'sub_').replace('nfsc::', '').replace('(win32::WinApplication*, x86::CPU&)', '')[:32]

    def skipped(address):
        return any(lo <= address < hi for lo, hi in skips)

    rest = {p: collections.defaultdict(lambda: [0, 0, set(), set()]) for p in PARTS}
    pairs = collections.defaultdict(lambda: [0, 0, set()])
    for l in lines:
        if not l or l[0] in '#ac':
            continue
        f = l.split()
        kind, part, site, count, frames = f[:5]
        count, frames = int(count), int(frames)
        ads = [int(x, 16) for x in f[5:7]]
        if frames < a.min_frames or all(skipped(x) for x in ads):
            continue
        shown = {'%08x' % x for x in ads if not skipped(x)}
        s = name(int(site, 16))
        for opart, other in (list(zip(f[7::2], f[8::2])) or [('?', '0')]):
            o = name(int(other, 16))
            disp, rfunc, rpart = (s, o, opart) if part == 'display' else (o, s, part)
            if rpart in rest:
                r = rest[rpart][rfunc]
                r[0] += count
                r[1] = max(r[1], frames)
                r[2].update(shown)
                r[3].add(disp)
            p = pairs[(rpart, disp, rfunc)]
            p[0] += count
            p[1] = max(p[1], frames)
            p[2].update(shown)

    for part in PARTS:
        table = rest[part]
        print('\n== %s: %d rest-side functions share memory with the display call' % (part, len(table)))
        for func, (count, frames, ads, disp) in sorted(table.items(), key=lambda kv: -kv[1][0])[:a.top]:
            print('%-32s %10d %5d  %-36s | %s' % (func, count, frames, ' '.join(sorted(ads)[:4]),
                                                 ', '.join(sorted(disp)[:4])))
    if a.pairs:
        print('\n== pairs (part, display function, rest function), most race frames first')
        for (part, disp, rfunc), (count, frames, ads) in sorted(pairs.items(), key=lambda kv: (-kv[1][1], -kv[1][0])):
            print('%-7s %-32s %-32s %5d %10d  %s' % (part, disp, rfunc, frames, count, ' '.join(sorted(ads)[:4])))


if __name__ == '__main__':
    main()
