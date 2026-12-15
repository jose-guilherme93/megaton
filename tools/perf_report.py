#!/usr/bin/env python3
"""Megaton performance report: reads a telemetry folder (or a perf.jsonl) and says where the game's time goes.

Inputs, all optional except perf.jsonl or fnv_prof.txt:
  perf.jsonl      the structured records megaton_perf.cpp writes (megaton.ini perf_log=1/2)
  fnv_prof.txt    the per-function profile the sampler writes (profile=1, FNV_PROFILE_STACK builds)
  summary.json    the summary written at exit / on Save telemetry
  megaton.log     for the [perf], [stall] and [fs] lines already in it

It prints Markdown: the run's settings, the session totals, one row per scene (the segments between
"Mark scene" presses), slow events by cause, the hottest functions (resolved with f3_decomp when it is next to this
repository) and a verdict (CPU-bound, GPU-bound, memory, I/O).

usage: python3 tools/perf_report.py <telemetry dir | perf.jsonl> [--top N] [--warmup S] [--json OUT] [--title T]
"""
import argparse
import json
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))


def resolve(path):
    """(perf.jsonl, fnv_prof.txt, summary.json, megaton.log) from a folder or the perf.jsonl itself."""
    p = Path(path)
    d = p if p.is_dir() else p.parent
    perf = d / 'perf.jsonl' if p.is_dir() else p
    return (perf if perf.exists() else None, d / 'fnv_prof.txt' if (d / 'fnv_prof.txt').exists() else None,
            d / 'summary.json' if (d / 'summary.json').exists() else None,
            d / 'megaton.log' if (d / 'megaton.log').exists() else None)


def read_perf(path):
    run, intervals, marks, slows, summary = {}, [], [], [], {}
    for line in Path(path).read_text(errors='replace').splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            r = json.loads(line)
        except json.JSONDecodeError:
            continue
        t = r.get('type')
        if t == 'run':
            run = r
        elif t == 'interval':
            intervals.append(r)
        elif t == 'mark':
            marks.append(r)
        elif t == 'slow':
            slows.append(r)
        elif t == 'summary':
            summary = r
    return run, intervals, marks, slows, summary


def read_prof(path):
    """[(interval, t, samples, outside, {addr: [self, incl, name]}, {(caller, callee): n}, {host name: calls})]"""
    out = []
    for line in Path(path).read_text(errors='replace').splitlines():
        p = line.split()
        if not p:
            continue
        if p[0] == 'I':
            out.append([int(p[1]), float(p[2]), int(p[3]), int(p[4]), {}, {}, Counter()])
        elif not out:
            continue
        elif p[0] == 'F':
            out[-1][4][int(p[1], 16)] = [int(p[2]), int(p[3]), ' '.join(p[4:]) or None]
        elif p[0] == 'E':
            out[-1][5][(int(p[1], 16), int(p[2], 16))] = int(p[3])
        elif p[0] == 'C':
            out[-1][6][' '.join(p[3:]) or p[1]] += int(p[2])
    return out


def name_score(n):
    """How good a name is for display: the decomp gives many aliases per address (stand-ins, pools, FUN_ names with
    an address in them). Prefer a real class::method over a placeholder."""
    s = 0.0
    if re.search(r'[0-9a-fA-F]{6,}', n):
        s += 100                                  # a hex address baked into the name: a stand-in
    if 'FUN_' in n or 'StandIn' in n or 'stub' in n.lower():
        s += 10
    return s + len(n) / 100.0


def symbols():
    """{address: name} from the decomp, when it is available next to this repository."""
    try:
        from decomp_path import DECOMP_DIR
        units = json.loads((Path(DECOMP_DIR) / 'build/units.json').read_text())['units']
    except Exception:  # noqa: BLE001 - the report must work without the decomp too
        return {}
    best = {}
    for u in units:
        for k, v in u.get('symbols', {}).items():
            try:
                a = int(v, 0)
            except ValueError:
                continue
            if a not in best or name_score(k) < name_score(best[a]):
                best[a] = k
        for f in u.get('functions', []):
            a, k = int(f['address'], 16), f.get('symbol', '')
            if k and (a not in best or name_score(k) < name_score(best[a])):
                best[a] = k
    return best


def pretty(n):
    """MSVC-mangled decomp names to something readable: ?TestSphereFrustum@ShadowSceneLight@@... ->
    ShadowSceneLight::TestSphereFrustum (the leading ?name@scope@@... is all that is taken)."""
    if not n:
        return n
    if n.startswith('??3@') or n.startswith('??3'):
        return 'operator delete'
    if n.startswith('??2@') or n.startswith('??2'):
        return 'operator new'
    if n.startswith('?') and not n.startswith('??'):
        parts = [p for p in n[1:].split('@@')[0].split('@') if p]
        if len(parts) >= 2:
            return '::'.join(list(reversed(parts[1:])) + [parts[0]])
        if parts:
            return parts[0]
    return n


def fmt_name(names, a):
    return pretty(names.get(a)) or '0x%08x' % a


def pct(v):
    return '%.1f%%' % v


def median(xs):
    xs = sorted(xs)
    if not xs:
        return 0.0
    m = len(xs) // 2
    return xs[m] if len(xs) % 2 else 0.5 * (xs[m - 1] + xs[m])


def scene_rows(marks, intervals, warmup):
    """[(label, [intervals])] : each mark starts a segment that runs to the next mark (the last to the end)."""
    if not marks:
        return [('session', intervals)] if intervals else []
    out = []
    for i, m in enumerate(marks):
        t0 = m['t_s'] + warmup
        t1 = marks[i + 1]['t_s'] if i + 1 < len(marks) else 1e30
        rows = [r for r in intervals if t0 <= r['t_s'] < t1]
        out.append((m.get('label', 'scene-%d' % (i + 1)), rows))
    return out


def scene_table(segments):
    lines = ['| scene | s | frames | fps avg | fps med | fps min | p95 ms | max ms | >40 ms | >60 ms | GPU ms | waits game | main platform | host heap |',
             '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|']
    for name, rows in segments:
        if not rows:
            lines.append('| %s | - | - | - | - | - | - | - | - | - | - | - | - | - |' % name)
            continue
        secs = sum(r['span_s'] for r in rows)
        frames = sum(r['frames'] for r in rows)
        fps = [r['fps'] for r in rows]
        p95 = [r['frame_ms']['p95'] for r in rows]
        gpu = [r['gpu_busy_ms'] for r in rows]
        waits = [r['renderer_pct']['game'] for r in rows]
        mainpl = [r['main_pct']['platform'] for r in rows]
        lines.append('| %s | %.0f | %d | %.1f | %.1f | %.1f | %.1f | %.1f | %d | %d | %.1f | %s | %s | %d MB |' % (
            name, secs, frames, frames / secs if secs else 0, median(fps), min(fps) if fps else 0,
            max(p95) if p95 else 0, max(r['frame_ms']['max'] for r in rows),
            sum(r['over_ms']['40'] for r in rows), sum(r['over_ms']['60'] for r in rows),
            sum(gpu) / len(gpu) if gpu else 0, pct(sum(waits) / len(waits)) if waits else '-',
            pct(sum(mainpl) / len(mainpl)) if mainpl else '-', max(r['host_heap_mb'] for r in rows)))
    return lines


def profile_tables(prof, intervals, sym, top, log):
    if not prof:
        return []
    sel = [p for p in prof if not intervals or p[0] in intervals]
    names = dict(sym)
    for p in sel:                                   # the platform-layer names come in the F records themselves
        for a, (_s, _i, n) in p[4].items():
            if n:
                names[a] = n
    self_t, incl_t, hosts, edges = defaultdict(int), defaultdict(int), Counter(), Counter()
    samples = 0
    for p in sel:
        samples += p[2]
        for a, (s, i, _n) in p[4].items():
            self_t[a] += s
            incl_t[a] += i
        for name, n in p[6].items():
            hosts[name] += n
        for k, n in p[5].items():
            edges[k] += n
    out = []
    if samples:
        out += ['## Hot functions (%d samples)' % samples, '',
                '| self % | function | inclusive % |', '|---:|---|---:|']
        for a, s in sorted(self_t.items(), key=lambda kv: -kv[1])[:top]:
            out.append('| %.1f%% | `%s` | %.1f%% |' % (100.0 * s / samples, fmt_name(names, a), 100.0 * incl_t[a] / samples))
        out.append('')
        if edges:
            out += ['Top call edges (callee self time under its caller):', '', '| caller | callee | self % |',
                    '|---|---|---:|']
            for (c, e), n in sorted(edges.items(), key=lambda kv: -kv[1])[:min(top, 15)]:
                out.append('| `%s` | `%s` | %.1f%% |' % (fmt_name(names, c), fmt_name(names, e), 100.0 * n / samples))
            out.append('')
        if hosts:
            out += ['## Platform calls', '', '| calls | call |', '|---:|---|']
            for name, n in hosts.most_common(min(top, 20)):
                out.append('| %d | `%s` |' % (n, name))
            out.append('')
    return out


def slow_table(slows):
    if not slows:
        return []
    by = defaultdict(list)
    for s in slows:
        by[s.get('cause', '?')].append(s)
    out = ['## Slow events (one-off, over the thresholds)', '', '| cause | n | total ms | worst ms | worst detail |',
           '|---|---:|---:|---:|---|']
    for cause, xs in sorted(by.items(), key=lambda kv: -sum(x.get('ms', 0) for x in kv[1])):
        worst = max(xs, key=lambda x: x.get('ms', 0))
        out.append('| %s | %d | %.0f | %.0f | `%s` |' % (cause, len(xs), sum(x.get('ms', 0) for x in xs),
                                                         worst.get('ms', 0), str(worst.get('detail', ''))[:90]))
    out.append('')
    return out


def verdict(intervals, slows, run_slow):
    avg_game = sum(r['renderer_pct']['game'] for r in intervals) / len(intervals) if intervals else 0
    frame = sum(r['frame_ms']['avg'] for r in intervals) / len(intervals) if intervals else 0
    gpu = sum(r['gpu_busy_ms'] for r in intervals) / len(intervals) if intervals else 0
    heap = max((r['host_heap_mb'] for r in intervals), default=0)
    causes = Counter()
    for s in slows:
        causes[s.get('cause', '?')] += s.get('ms', 0)
    for k, v in (run_slow.get('slow_by_cause') or {}).items():
        causes.setdefault(k, 0)
    bits = []
    if avg_game >= 60:
        bits.append('CPU-bound: the renderer waits %.0f%% for the game main thread' % avg_game)
    elif gpu >= 0.8 * frame > 0:
        bits.append('GPU-bound: %.1f ms of GPU per %.1f ms frame' % (gpu, frame))
    else:
        bits.append('mixed: renderer waits %.0f%% for the game, GPU %.1f ms of %.1f ms' % (avg_game, gpu, frame))
    if heap >= 850:
        bits.append('host heap pressure (%d MB)' % heap)
    if causes:
        k, v = causes.most_common(1)[0]
        bits.append('worst one-off cause: %s (%d events, %.0f ms)' % (k, len([s for s in slows if s.get('cause') == k]), v))
    return '; '.join(bits)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('path')
    ap.add_argument('--top', type=int, default=20)
    ap.add_argument('--warmup', type=float, default=0.0, help='seconds dropped at the start of each scene')
    ap.add_argument('--json', default='', help='also write the aggregates here')
    ap.add_argument('--intervals', default='', help='profile intervals to count, e.g. 6-30 (default all)')
    ap.add_argument('--title', default='Megaton performance report')
    a = ap.parse_args()

    perf, prof, sum_path, _log = resolve(a.path)
    if not perf and not prof:
        sys.exit('no perf.jsonl or fnv_prof.txt in %s' % a.path)
    run, intervals, marks, slows, summary = read_perf(perf) if perf else ({}, [], [], [], {})
    profr = read_prof(prof) if prof else []
    sel = set()
    if a.intervals and profr:
        for part in a.intervals.split(','):
            lo, _, hi = part.partition('-')
            sel.update(range(int(lo), int(hi or lo) + 1))
    sym = symbols() if (profr or intervals) else {}

    print('# %s' % a.title)
    print()
    if run:
        st = run.get('settings', {})
        keys = ['graphics', 'fps_limit', 'aa', 'perf_log', 'frames_ahead', 'threads', 'cpu_mhz', 'gpu_mhz', 'emc_mhz']
        print('version: %s' % run.get('version', '?'))
        print('settings: %s' % ', '.join('%s=%s' % (k, st.get(k, '-')) for k in keys if k in st))
        print()
    if intervals:
        secs = sum(r['span_s'] for r in intervals)
        frames = sum(r['frames'] for r in intervals)
        fps = [r['fps'] for r in intervals if r['frames']]
        print('## Session')
        print()
        print('- %.0f s, %d intervals, %d frames, %.1f fps average (min %.1f, max %.1f)' % (
            secs, len(intervals), frames, frames / secs if secs else 0, min(fps) if fps else 0,
            max(fps) if fps else 0))
        print('- frame p50/p95/p99: %.1f / %.1f / %.1f ms' % (
            median([r['frame_ms']['p50'] for r in intervals]), median([r['frame_ms']['p95'] for r in intervals]),
            median([r['frame_ms']['p99'] for r in intervals])))
        print('- verdict: %s' % verdict(intervals, slows, summary))
        print()
        print('## Scenes (a mark starts a segment; the last runs to the end)')
        print()
        print('\n'.join(scene_table(scene_rows(marks, intervals, a.warmup))))
        print()
    print('\n'.join(slow_table(slows)))
    print('\n'.join(profile_tables(profr, sel, sym, a.top, _log)))
    if summary:
        print('summary.json: %s' % json.dumps(summary, ensure_ascii=False)[:400])
        print()
    if a.json:
        out = {'run': run, 'summary': summary,
               'scenes': [{'label': n, 'intervals': len(rows),
                           'seconds': sum(r['span_s'] for r in rows),
                           'frames': sum(r['frames'] for r in rows),
                           'fps_med': median([r['fps'] for r in rows]),
                           'fps_avg': (sum(r['frames'] for r in rows) / sum(r['span_s'] for r in rows)) if rows else 0}
                          for n, rows in scene_rows(marks, intervals, a.warmup)],
               'slow_by_cause': dict(Counter(s.get('cause', '?') for s in slows))}
        Path(a.json).write_text(json.dumps(out, indent=1, ensure_ascii=False))
        print('aggregates written to %s' % a.json)


if __name__ == '__main__':
    main()
