"""Compares DynamoRIO drcov logs of the PC game with the recompiler's analysis.

Usage: python tools/drcov_compare.py --analysis work/analysis_cur.json [--out report.txt] drcov.*.log ...

Every basic block NFSC.exe executed on the PC is looked up in the analysis' code ranges (the bytes the recompiler
translated). Blocks outside them are code the port never translated: if the Vita reaches one it logs
"dynamic_call: no method registered". The report groups them by the nearest function start below (a guess at the
owner) and lists the executed blocks that start a new function (call targets the analysis missed).
"""
import argparse
import bisect
import json
import re
import struct
import sys


def read_drcov(path):
    """Returns (start, size) of every block in module NFSC.exe."""
    data = open(path, 'rb').read()
    header_end = data.index(b'BB Table: ')
    text = data[:header_end].decode('utf-8', 'replace')
    exe_ids = set()
    for line in text.splitlines():
        m = re.match(r'\s*(\d+),\s*(\d+),\s*(0x[0-9a-f]+),\s*(0x[0-9a-f]+),.*\\NFSC\.exe\s*$', line, re.I)
        if m:
            exe_ids.add(int(m.group(1)))
            base = int(m.group(3), 16)
    line_end = data.index(b'\n', header_end)
    count = int(re.search(rb'BB Table: (\d+) bbs', data[header_end:line_end + 1]).group(1))
    blocks = []
    pos = line_end + 1
    for i in range(count):
        start, size, mod = struct.unpack_from('<IHH', data, pos + 8 * i)
        if mod in exe_ids:
            blocks.append((base + start, size))
    return blocks


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--analysis', required=True)
    parser.add_argument('--out')
    parser.add_argument('logs', nargs='+')
    args = parser.parse_args()

    analysis = json.load(open(args.analysis))
    ranges = sorted(tuple(r) for r in analysis['code_ranges'])
    range_starts = [r[0] for r in ranges]
    entries = sorted(f['entry'] for f in analysis['functions'])
    rejected = {r['address']: r for r in analysis.get('rejected', [])}

    def covered(addr):
        i = bisect.bisect_right(range_starts, addr) - 1
        return i >= 0 and ranges[i][0] <= addr < ranges[i][1]

    blocks = {}
    for path in args.logs:
        for start, size in read_drcov(path):
            blocks[start] = max(size, blocks.get(start, 0))

    text_lo, text_hi = 0x401000, 0x9c1000
    missing = sorted(a for a, s in blocks.items() if text_lo <= a < text_hi and not covered(a))
    outside_text = sorted(a for a in blocks if not text_lo <= a < text_hi)
    executed_entries = sum(1 for e in entries if e in blocks)

    by_owner = {}
    for a in missing:
        i = bisect.bisect_right(entries, a) - 1
        owner = entries[i] if i >= 0 else 0
        by_owner.setdefault(owner, []).append(a)

    out = open(args.out, 'w') if args.out else sys.stdout
    print('logs: %d, NFSC.exe blocks executed: %d' % (len(args.logs), len(blocks)), file=out)
    print('analysis functions: %d, of them executed on PC: %d' % (len(entries), executed_entries), file=out)
    print('executed blocks outside the translated code: %d (%d groups)' % (len(missing), len(by_owner)), file=out)
    print('executed blocks outside .text (bank code, slots): %d' % len(outside_text), file=out)
    for owner, addrs in sorted(by_owner.items()):
        note = ''
        for a in addrs:
            if a in rejected:
                note += ' rejected %08x:%s' % (a, rejected[a]['reason'])
        print('near %08x: %s%s' % (owner, ' '.join('%08x/%d' % (a, blocks[a]) for a in addrs[:12]), note), file=out)
    for a in outside_text[:50]:
        print('outside .text: %08x/%d' % (a, blocks[a]), file=out)


if __name__ == '__main__':
    main()
