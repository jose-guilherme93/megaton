#!/usr/bin/env python3
"""A/B comparison of two Megaton performance runs: the same route, one build or one setting apart.

Each perf.jsonl is split into scenes by the "Mark scene" records (a mark starts a segment that runs to the next mark;
the last to the end), and the same-numbered segments of A and B are compared: median fps, frame-time p95, frames over
40 ms per 1000, GPU ms, the renderer's wait for the game, and the host heap peak. Run settings are compared first:
a different graphics preset, fps limit or clock means the numbers are not comparable (exit status 1), unless --force.

usage: python3 tools/perf_compare.py A/ B/ [--scene scene-1] [--warmup S] [--force] [--json OUT]
  A and B are telemetry folders or perf.jsonl files. Alternate A/B/A/B runs of the same save and configuration.
"""
import argparse
import json
import sys
from pathlib import Path


def read_perf(path):
    p = Path(path)
    if p.is_dir():
        p = p / 'perf.jsonl'
    if not p.exists():
        sys.exit('no perf.jsonl at %s' % path)
    run, intervals, marks = {}, [], []
    for line in p.read_text(errors='replace').splitlines():
        try:
            r = json.loads(line)
        except json.JSONDecodeError:
            continue
        if r.get('type') == 'run':
            run = r
        elif r.get('type') == 'interval':
            intervals.append(r)
        elif r.get('type') == 'mark':
            marks.append(r)
    return run, intervals, marks


def segments(marks, intervals, warmup):
    if not marks:
        return [('session', intervals)]
    out = []
    for i, m in enumerate(marks):
        t0 = m['t_s'] + warmup
        t1 = marks[i + 1]['t_s'] if i + 1 < len(marks) else 1e30
        out.append((m.get('label', 'scene-%d' % (i + 1)), [r for r in intervals if t0 <= r['t_s'] < t1]))
    return out


def median(xs):
    xs = sorted(xs)
    if not xs:
        return 0.0
    m = len(xs) // 2
    return xs[m] if len(xs) % 2 else 0.5 * (xs[m - 1] + xs[m])


def metrics(rows):
    if not rows:
        return None
    secs = sum(r['span_s'] for r in rows)
    frames = sum(r['frames'] for r in rows)
    return {
        'seconds': secs,
        'frames': frames,
        'fps_med': median([r['fps'] for r in rows]),
        'fps_avg': frames / secs if secs else 0.0,
        'p95_ms': median([r['frame_ms']['p95'] for r in rows]),
        'max_ms': max(r['frame_ms']['max'] for r in rows),
        'over40_per1k': 1000.0 * sum(r['over_ms']['40'] for r in rows) / frames if frames else 0.0,
        'over60_per1k': 1000.0 * sum(r['over_ms']['60'] for r in rows) / frames if frames else 0.0,
        'gpu_ms': sum(r['gpu_busy_ms'] for r in rows) / len(rows),
        'wait_game_pct': sum(r['renderer_pct']['game'] for r in rows) / len(rows),
        'host_heap_mb': max(r['host_heap_mb'] for r in rows),
    }


KEYS = [('fps_med', 'fps median', True), ('fps_avg', 'fps average', True), ('p95_ms', 'p95 frame ms', False),
        ('max_ms', 'worst frame ms', False), ('over40_per1k', 'frames >40 ms /1000', False),
        ('over60_per1k', 'frames >60 ms /1000', False), ('gpu_ms', 'GPU ms', False),
        ('wait_game_pct', 'renderer waits for game %', False), ('host_heap_mb', 'host heap MB', False)]


def delta(a, b, higher_better):
    if not a:
        return '-'
    d = 100.0 * (b - a) / a
    good = d > 0 if higher_better else d < 0
    return '%+.1f%% %s' % (d, 'better' if abs(d) >= 2 and good else 'worse' if abs(d) >= 2 else '~')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('a')
    ap.add_argument('b')
    ap.add_argument('--scene', default='', help='only segments whose label starts with this')
    ap.add_argument('--warmup', type=float, default=0.0)
    ap.add_argument('--force', action='store_true', help='compare even when the run settings differ')
    ap.add_argument('--json', default='')
    args = ap.parse_args()

    run_a, int_a, marks_a = read_perf(args.a)
    run_b, int_b, marks_b = read_perf(args.b)
    sa, sb = run_a.get('settings', {}), run_b.get('settings', {})
    diffs = sorted(k for k in set(sa) | set(sb) if sa.get(k) != sb.get(k))
    print('# Megaton A/B\n')
    print('- A: %s' % run_a.get('version', '?'))
    print('- B: %s' % run_b.get('version', '?'))
    if diffs:
        print('- settings that differ: %s' % ', '.join('%s: %s -> %s' % (k, sa.get(k, '-'), sb.get(k, '-')) for k in diffs))
        if not args.force:
            print('\nThe runs are not comparable as they are: repeat A/B with the same settings, or pass --force.')
            return 1
    else:
        print('- settings equal')
    seg_a = dict(segments(marks_a, int_a, args.warmup))
    seg_b = dict(segments(marks_b, int_b, args.warmup))
    names = [n for n in seg_a if n in seg_b and n.startswith(args.scene)]
    if not names:
        names = sorted(set(seg_a) & set(seg_b), key=lambda n: list(seg_a).index(n))
        if not names:
            print('\nNo segment in common (marks: A %d, B %d).' % (len(marks_a), len(marks_b)))
            return 1
    out = {'a': run_a, 'b': run_b, 'segments': {}}
    for n in names:
        ma, mb = metrics(seg_a[n]), metrics(seg_b[n])
        print('\n## %s\n' % n)
        print('| metric | A | B | delta |')
        print('|---|---:|---:|---:|')
        if not ma or not mb:
            print('| (no intervals) | - | - | - |')
            continue
        row = {}
        for k, label, hb in KEYS:
            print('| %s | %.1f | %.1f | %s |' % (label, ma[k], mb[k], delta(ma[k], mb[k], hb)))
            row[k] = [ma[k], mb[k]]
        out['segments'][n] = row
    all_a = [r['fps'] for n in names for r in seg_a[n] if r['frames']]
    all_b = [r['fps'] for n in names for r in seg_b[n] if r['frames']]
    if all_a and all_b:
        print('\nAll segments: median fps A %.1f, B %.1f (%s)' % (
            median(all_a), median(all_b), delta(median(all_a), median(all_b), True)))
        out['fps_med_all'] = [median(all_a), median(all_b)]
    if args.json:
        Path(args.json).write_text(json.dumps(out, indent=1, ensure_ascii=False))
        print('\nwritten to %s' % args.json)
    return 0


if __name__ == '__main__':
    sys.exit(main())
