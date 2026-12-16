"""Per-car cost from two profiled runs: python tools/samples_diff.py BASE.txt FULL.txt [--cars N] [--top 40]

BASE.txt and FULL.txt are the saved output of tools/samples_stack.py (run with --top 400 or more) for two
otherwise identical runs that differ only in the number of cars, for example a boot race with boot_opponents=0
and one with boot_opponents=7. For every function the inclusive ms per frame of both runs are compared; the
difference divided by --cars is that function's cost per added car. Functions only in one table count as 0 in
the other (they were below its --top cut or not called).
"""
import argparse, re, sys

ROW = re.compile(r'^\s*([\d.]+)%\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([+-][\d.]+)\s+(.+?)\s*$')
HEAD = re.compile(r'all\s+mean frame ([\d.]+) ms')


def load(path):
    rows, frame = {}, None
    for line in open(path, encoding='utf-8', errors='replace'):
        m = HEAD.search(line)
        if m and frame is None:
            frame = float(m.group(1))
        m = ROW.match(line)
        if m:
            rows.setdefault(m.group(6), float(m.group(2)))
        elif line.startswith('biggest growth'):
            break
    return rows, frame


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base')
    ap.add_argument('full')
    ap.add_argument('--cars', type=float, default=7.0, help='cars the full run has more than the base run')
    ap.add_argument('--top', type=int, default=40)
    a = ap.parse_args()
    base, fb = load(a.base)
    full, ff = load(a.full)
    if not base or not full:
        sys.exit('no profile rows found: save the output of tools/samples_stack.py')
    if fb and ff:
        print('mean frame %.1f ms -> %.1f ms: %+.2f ms per car' % (fb, ff, (ff - fb) / a.cars))
    print('%8s %8s %8s %9s  %s' % ('base', 'full', 'diff', 'per car', 'function (inclusive ms per frame)'))
    d = sorted(((full.get(n, 0.0) - base.get(n, 0.0), n) for n in set(base) | set(full)), reverse=True)
    for diff, n in d[:a.top]:
        print('%8.2f %8.2f %+8.2f %+9.3f  %s' % (base.get(n, 0.0), full.get(n, 0.0), diff, diff / a.cars, n))


if __name__ == '__main__':
    main()
