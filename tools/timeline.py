#!/usr/bin/env python3
"""Reads ux0:data/NFSCVITA/timeline.bin (setting timeline=on, src/platform/timeline.cpp).

Writes a Chrome / Perfetto trace (--trace out.json, open in ui.perfetto.dev) and prints, per present-to-present
frame, what the game thread did: each moment counted once, by priority (waiting for the display call, a critical
section, a frame slot, the execution lock; else running inside a MainLoop part; else MainLoop itself). Also the
other threads' busy time per frame and how the display call overlapped the game thread.

usage: timeline.py timeline.bin [--trace out.json] [--skip N] [--slow MS]
"""
import argparse
import bisect
import collections
import json
import struct

KINDS = {1: 'part', 2: 'lock wait', 3: 'display call', 4: 'display barrier', 5: 'critsec wait', 6: 'critsec hold',
         7: 'render', 8: 'display queue', 9: 'gpu', 10: 'flip', 11: 'slot wait', 12: 'present', 13: 'sound tick', 14: 'sleep', 15: 'movie',
         16: 'queue run', 17: 'flush job', 18: 'drain wait', 19: 'HUD runner', 20: 'exec lock hold', 21: 'exec lock wait', 22: 'gpu vertex', 23: 'gpu fragment'}
BLOCKS = {0: 'other', 1: 'sleep', 2: 'wait object', 3: 'critsec', 4: 'file', 5: 'swap', 6: 'preempt'}
PARTS = {0x5612c0: 'sim flush', 0x5bb510: 'FEManager::Update', 0x521fe0: 'EAXSound::Update', 0x6b68d0: 'streaming',
         0x699230: 'display call', 0x726310: 'frame end', 0x696b60: 'input', 0x837210: '837210', 0x7dcd20: '7dcd20',
         0x740600: '740600', 0x7a7e10: '7a7e10', 0x69a030: '69a030', 0x714bd0: '714bd0', 0x6b56b0: '6b56b0'}
SECTIONS = {0x00bc9a50: 'SND lock'}


def load(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'NFSCTL01', 'not a timeline file'
    count, nthreads, size = struct.unpack_from('<3I', data, 8)
    off = 20
    threads = {}
    for i in range(nthreads):
        tid, = struct.unpack_from('<i', data, off)
        name = data[off + 4:off + 36].split(b'\0')[0].decode('latin-1')
        if tid:
            threads[i] = (tid, name or ('thread %d' % i))
        off += 36
    recs = []
    for i in range(count):
        start, length, arg, kind, thread = struct.unpack_from('<3I2H', data, off + i * size)
        recs.append((start, length, arg, kind, thread))
    return threads, recs


def span_name(kind, arg):
    k = KINDS.get(kind, 'kind %d' % kind)
    if kind == 1:
        return PARTS.get(arg, 'part %06x' % arg)
    if kind == 2:
        return 'lock wait (%s)' % BLOCKS.get(arg, arg)
    if kind == 14:
        return 'Sleep %d ms (caller ..%04x)' % (arg & 0xffff, arg >> 16)
    if kind == 4:
        return 'display barrier @%06x' % arg
    if kind == 20:
        return 'exec lock hold @%06x' % arg
    if kind == 21:
        return 'exec lock wait (holder #%d%s)' % (arg & 0xffff, ', raised' if arg & 0x10000 else '')
    if kind in (22, 23):
        return '%s %dx%d' % (k, arg >> 16, arg & 0xffff)
    if kind in (5, 6):
        return '%s %s' % (k, SECTIONS.get(arg, '%08x' % arg))
    return k


def overlap(spans, a0, a1):
    return sum(max(0, min(e, a1) - max(s, a0)) for s, e in spans)


def anatomy(recs, rel, threads):
    """Each display call: its first drain wait (BeginScene's: the queue thread finishing the previous frame), what
    the queue thread did meanwhile, the HUD runner beside it, and where the queue thread was at the call's end."""
    calls = sorted((rel(r[0]), rel(r[0]) + r[1], r[4]) for r in recs if r[3] == 3)
    if not calls:
        return
    disp = collections.Counter(c[2] for c in calls).most_common(1)[0][0]
    by = collections.defaultdict(list)
    for start, length, arg, kind, thread in recs:
        by[(kind, thread)].append((rel(start), rel(start) + length))
    qthreads = collections.Counter(r[4] for r in recs if r[3] == 16)
    if not qthreads:
        print('\n(no queue spans)')
        return
    q = qthreads.most_common(1)[0][0]
    runs = sorted(by[(16, q)])
    jobs = sorted(by[(17, q)])
    ddrains = sorted(by[(18, disp)])
    hud = sorted(x for k, v in by.items() if k[0] == 19 for x in v)
    rows = []
    for i, (ds, de, _) in enumerate(calls):
        dr = [x for x in ddrains if ds <= x[0] < de]
        first = dr[0] if dr and dr[0][0] - ds < 3000 else None
        fw = (first[1] - first[0]) if first else 0
        fjobs = overlap(jobs, *first) if first else 0
        fruns = overlap(runs, *first) if first else 0
        h = [x for x in hud if x[1] > ds and x[0] < de]
        hs = (h[0][0] - ds) if h else None
        hl = (h[0][1] - h[0][0]) if h else 0
        # The queue thread's last busy moment of this call's work: the last run ending before the next call starts.
        nxt = calls[i + 1][0] if i + 1 < len(calls) else de
        tail = [x for x in runs if x[0] < nxt]
        qend = max((min(x[1], nxt) for x in tail), default=de)
        rows.append((de - ds, fw, fjobs, fruns, sum(e - s for s, e in dr), hs, hl, qend - de,
                     overlap(jobs, ds, de), overlap(runs, ds, de) , nxt - de))
    n = len(rows)
    def m(k):
        return sum(r[k] for r in rows) / n / 1000.0
    hudrows = [r for r in rows if r[5] is not None]
    print('\nDisplay calls (%d, display thread %s), ms each:' % (n, threads.get(disp, ('', '?'))[1]))
    print('  call %.2f | its first drain (BeginScene) %.2f, the queue meanwhile in flush jobs %.2f, in runs %.2f | '
          'all drains in the call %.2f' % (m(0), m(1), m(2), m(3), m(4)))
    print('  queue thread inside the call: flush jobs %.2f, runs %.2f (jobs included) | its last run ends %.2f after '
          'the call (next call %.2f after)' % (m(8), m(9), m(7), m(10)))
    if hudrows:
        print('  HUD runner in %d calls: starts %.2f after the call start, runs %.2f' % (
            len(hudrows), sum(r[5] for r in hudrows) / len(hudrows) / 1000.0,
            sum(r[6] for r in hudrows) / len(hudrows) / 1000.0))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('timeline')
    ap.add_argument('--trace', help='write a Chrome trace JSON')
    ap.add_argument('--skip', type=int, default=0, help='ignore the first N frames')
    ap.add_argument('--slow', type=float, default=55.0, help='frames at least this long (ms) are slow')
    a = ap.parse_args()
    threads, recs = load(a.timeline)
    if not recs:
        print('no spans')
        return
    t0 = min(r[0] for r in recs)
    # The game thread: the one with the MainLoop parts.
    part_threads = collections.Counter(r[4] for r in recs if r[3] == 1)
    game = part_threads.most_common(1)[0][0]
    if a.trace:
        ev = []
        for t, (tid, name) in threads.items():
            ev.append({'name': 'thread_name', 'ph': 'M', 'pid': 1, 'tid': t, 'args': {'name': name}})
        for start, length, arg, kind, thread in recs:
            ts = (start - t0) & 0xffffffff
            if kind == 12:
                ev.append({'name': 'present %d' % arg, 'ph': 'i', 's': 't', 'ts': ts, 'pid': 1, 'tid': thread})
            else:
                ev.append({'name': span_name(kind, arg), 'cat': KINDS.get(kind, '?'), 'ph': 'X', 'ts': ts,
                           'dur': length, 'pid': 1, 'tid': thread})
        json.dump({'traceEvents': ev, 'displayTimeUnit': 'ms'}, open(a.trace, 'w'))
        print('trace: %d events -> %s' % (len(ev), a.trace))

    def rel(x):
        return (x - t0) & 0xffffffff

    presents = sorted(rel(r[0]) for r in recs if r[3] == 12)
    frames = list(zip(presents, presents[1:]))[a.skip:]
    if not frames:
        print('no frames')
        return
    # Game thread waits by priority (lower number wins where they overlap); parts are the fallback.
    prio = {14: 0, 4: 1, 5: 2, 11: 3, 2: 4}
    gspans = []
    parts = []
    others = collections.defaultdict(list)    # (thread, kind) -> spans
    for start, length, arg, kind, thread in recs:
        s, e = rel(start), rel(start) + length
        if thread == game and kind in prio:
            gspans.append((s, e, prio[kind], span_name(kind, arg)))
        elif thread == game and kind == 1:
            parts.append((s, e, span_name(kind, arg)))
        if thread != game and kind not in (12,):
            others[(thread, span_name(kind, arg))].append((s, e))

    gspans.sort()
    parts.sort()
    gstarts = [x[0] for x in gspans]
    pstarts = [x[0] for x in parts]
    gmax = max((x[1] - x[0] for x in gspans), default=0)
    pmax = max((x[1] - x[0] for x in parts), default=0)

    def window(spans, starts, longest, fa, fb):
        lo = bisect.bisect_left(starts, fa - longest)
        hi = bisect.bisect_left(starts, fb)
        return [x for x in spans[lo:hi] if x[1] > fa]
    oidx = {}
    for key, spans in others.items():
        spans.sort()
        oidx[key] = (spans, [x[0] for x in spans], max(x[1] - x[0] for x in spans))
    totals = {'all': collections.Counter(), 'slow': collections.Counter(), 'fast': collections.Counter()}
    nframes = {'all': 0, 'slow': 0, 'fast': 0}
    oth = collections.Counter()
    gi = pi = 0
    for fa, fb in frames:
        length = fb - fa
        group = 'slow' if length >= a.slow * 1000 else 'fast' if length <= 42000 else None
        segs = window(gspans, gstarts, gmax, fa, fb)
        prt = window(parts, pstarts, pmax, fa, fb)
        cuts = {fa, fb}
        for s, e, *_ in segs + prt:
            cuts.add(min(max(s, fa), fb))
            cuts.add(min(max(e, fa), fb))
        cuts = sorted(cuts)
        acc = collections.Counter()
        for x0, x1 in zip(cuts, cuts[1:]):
            mid = (x0 + x1) / 2
            best = None
            for s, e, p, name in segs:
                if s <= mid < e and (best is None or p < best[0]):
                    best = (p, 'WAIT ' + name)
            if best is None:
                inner = [(e - s, name) for s, e, name in prt if s <= mid < e]
                label = ('run ' + min(inner)[1]) if inner else 'run MainLoop (between parts)'
            else:
                label = best[1]
            acc[label] += x1 - x0
        for g in ('all', group):
            if g:
                totals[g].update(acc)
                nframes[g] += 1
        for key, (spans, starts, longest) in oidx.items():
            for s, e in window(spans, starts, longest, fa, fb):
                oth[key] += min(e, fb) - max(s, fa)
    n = nframes['all']
    mean = sum(b - a0 for a0, b in frames) / n / 1000.0
    print('%d frames (present to present), mean %.1f ms; fast (<= 42 ms) %d, slow (>= %.0f ms) %d' % (
        n, mean, nframes['fast'], a.slow, nframes['slow']))
    print('\nGame thread (%s), ms per frame, each moment counted once:' % threads.get(game, ('', '?'))[1])
    print('%8s %8s %8s  %s' % ('all', 'fast', 'slow', ''))
    for label, us in totals['all'].most_common():
        def pf(g):
            return totals[g][label] / 1000.0 / nframes[g] if nframes[g] else 0.0
        if us / 1000.0 / n < 0.05:
            continue
        print('%8.2f %8.2f %8.2f  %s' % (pf('all'), pf('fast'), pf('slow'), label))
    anatomy(recs, rel, threads)
    print('\nOther threads, busy ms per frame (spans clipped to the frame; nested spans count twice):')
    for (thread, name), us in sorted(oth.items(), key=lambda x: -x[1]):
        if us / 1000.0 / n < 0.1:
            continue
        print('%8.2f  %-20s %s' % (us / 1000.0 / n, threads.get(thread, ('', '?'))[1], name))


if __name__ == '__main__':
    main()
