#!/usr/bin/env python3
"""Judges a run written by tests/soak/soak.sh, watch.sh or tests/perf/*.sh (AC-08, FR-REL-08, NFR-02,
coreplan PLAN 6.4 leak verdict).

Usage: analyze.py <work-dir> [--warmup-frac F] [--rss-limit-pct P] [--idle-rss-mib M]
                  [--slope-limit-mib-day S] [--slope-min-hours H] [--json OUT]

Reads <work-dir>/samples.csv (t_sec,pid,rss_kb,fds,threads,...) and, when present, events.log.

Verdicts:
  rss_slope    Theil-Sen slope of RSS after warm-up < 0.25 MiB/day (gated only for runs >= 6 h;
               shorter runs report it, page-size noise dominates)
  rss_growth   median RSS of the last 20 % vs the first 20 % after warm-up < 5 %
  fd_converge  max open fds in the last 20 % <= max in the first 20 % + 4
  threads      max threads in the last 20 % <= max in the first 20 % + 2
  restarts     the daemon pid never changed and never vanished
  failures     no failed byte check, stream or call (turnover pairing included)
  rss_budget   max RSS under NFR-02's 150 MiB idle budget (informative under load)
Exit code 0 only if every gated verdict passes; 2 if there are too few samples.
--json writes the numbers in the tests/perf/gate.py result format (kind "soak").
"""
import csv, json, os, sys, statistics, collections

DEFAULTS = {'warm': 0.15, 'limit': 5.0, 'budget': 150, 'slope': 0.25, 'slope_h': 6.0}


def theil_sen(xs, ys, max_points=1500):
    """Median of pairwise slopes; evenly thins long series to keep it O(max_points^2)."""
    n = len(xs)
    if n < 2:
        return 0.0
    if n > max_points:
        idx = [int(i * (n - 1) / (max_points - 1)) for i in range(max_points)]
        xs, ys = [xs[i] for i in idx], [ys[i] for i in idx]
        n = max_points
    slopes = []
    for i in range(n):
        xi, yi = xs[i], ys[i]
        for j in range(i + 1, n):
            dx = xs[j] - xi
            if dx:
                slopes.append((ys[j] - yi) / dx)
    return statistics.median(slopes) if slopes else 0.0


def window(rs, a, b):
    n = len(rs)
    return rs[int(n * a):max(int(n * b), int(n * a) + 1)]


def judge(rows, event_lines, warm=DEFAULTS['warm'], limit=DEFAULTS['limit'], budget=DEFAULTS['budget'],
          slope_limit=DEFAULTS['slope'], slope_h=DEFAULTS['slope_h']):
    """rows: dicts with t_sec, pid, rss_kb, fds, threads (str or int). Returns a result dict or None."""
    good = [r for r in rows if str(r.get('rss_kb', '')) not in ('', 'None')]
    if len(good) < 10:
        return None
    pids = {str(r['pid']) for r in rows}
    events, fails = collections.Counter(), []
    for line in event_lines:
        parts = line.rstrip('\n').split(' ', 2)
        if len(parts) < 2:
            continue
        events[parts[1]] += 1
        if parts[1].endswith('_fail') or parts[1] == 'daemon_gone':
            fails.append(line.strip())
    dur = int(float(good[-1]['t_sec']) - float(good[0]['t_sec']))
    body = good[int(len(good) * warm):]
    first, last = window(body, 0, 0.2), window(body, 0.8, 1.0)
    r0 = statistics.median(int(r['rss_kb']) for r in first)
    r1 = statistics.median(int(r['rss_kb']) for r in last)
    growth = (r1 - r0) * 100.0 / r0
    xs = [float(r['t_sec']) / 86400.0 for r in body]
    ys = [int(r['rss_kb']) / 1024.0 for r in body]
    slope = theil_sen(xs, ys)
    body_h = (float(body[-1]['t_sec']) - float(body[0]['t_sec'])) / 3600.0
    f0, f1 = max(int(r['fds']) for r in first), max(int(r['fds']) for r in last)
    t0, t1 = max(int(r['threads']) for r in first), max(int(r['threads']) for r in last)
    restarts = (len(pids) - 1) + events['daemon_gone']
    nfail = sum(v for k, v in events.items() if k.endswith('_fail'))
    nok = sum(v for k, v in events.items() if k.endswith('_ok'))
    peak = max(int(r['rss_kb']) for r in good) / 1024

    out, ok = [], True

    def verdict(name, passed, detail, gate=True):
        nonlocal ok
        word = 'PASS' if passed else 'FAIL'
        if not gate:
            word = 'INFO' if passed else 'INFO (over)'
        out.append(f"| {name} | {word} | {detail} |")
        if gate and not passed:
            ok = False

    verdict('rss_slope', slope < slope_limit,
            f"{slope:+.3f} MiB/day Theil-Sen over {body_h:.2f} h (limit {slope_limit}; gated from {slope_h} h)",
            gate=body_h >= slope_h)
    verdict('rss_growth', growth < limit, f"{r0/1024:.1f} -> {r1/1024:.1f} MiB median ({growth:+.2f} %, limit {limit} %)")
    verdict('fd_converge', f1 <= f0 + 4, f"max {f0} -> {f1}")
    verdict('threads', t1 <= t0 + 2, f"max {t0} -> {t1}")
    verdict('restarts', restarts == 0, f"{len(pids)} pid(s), daemon_gone={events['daemon_gone']}")
    verdict('failures', nfail == 0, f"{nok} ok, {nfail} failed")
    verdict('rss_budget', peak <= budget, f"peak {peak:.1f} MiB (NFR-02 idle budget {budget} MiB)", gate=False)
    return {
        'kind': 'soak', 'pass': ok, 'duration_s': dur, 'samples': len(good), 'warmup_frac': warm,
        'metrics': {
            'leak.rss_slope_mib_per_day': round(slope, 4),
            'leak.rss_growth_pct': round(growth, 3),
            'leak.fd_delta': f1 - f0,
            'leak.threads_delta': t1 - t0,
            'leak.restarts': restarts,
            'leak.failures': nfail,
        },
        'peak_rss_mib': round(peak, 2), 'table': out, 'events': dict(events), 'fail_lines': fails[:20],
    }


def main(argv):
    def arg(name, default):
        if name in argv:
            return type(default)(argv[argv.index(name) + 1])
        return default

    work = argv[1]
    warm = arg('--warmup-frac', DEFAULTS['warm'])
    limit = arg('--rss-limit-pct', DEFAULTS['limit'])
    budget = arg('--idle-rss-mib', DEFAULTS['budget'])
    slope = arg('--slope-limit-mib-day', DEFAULTS['slope'])
    slope_h = arg('--slope-min-hours', DEFAULTS['slope_h'])
    out_json = arg('--json', '')
    with open(os.path.join(work, 'samples.csv')) as f:
        rows = list(csv.DictReader(f))
    lines = []
    ev_path = os.path.join(work, 'events.log')
    if os.path.exists(ev_path):
        with open(ev_path) as f:
            lines = f.readlines()
    v = judge(rows, lines, warm, limit, budget, slope, slope_h)
    if v is None:
        print("not enough samples")
        return 2
    dur = v['duration_s']
    print(f"# Soak report\n\nDuration {dur} s ({dur/3600:.2f} h), {v['samples']} samples, warm-up {warm:.0%} excluded.\n")
    print("| Check | Result | Detail |\n|---|---|---|")
    print("\n".join(v['table']))
    print("\n## Work done\n")
    for k in sorted(v['events']):
        print(f"- {k}: {v['events'][k]}")
    good = [r for r in rows if r.get('rss_kb')]
    wr = [r['worker_restarts'] for r in good if r.get('worker_restarts')]
    if wr:
        print(f"- scan worker restarts at end: {wr[-1]}")
    db = [int(r['library_db_kb']) for r in good if r.get('library_db_kb')]
    if db:
        print(f"- library.db size: {db[0]} -> {db[-1]} KiB")
    wal = [int(r['wal_kb']) for r in good if r.get('wal_kb')]
    if wal:
        print(f"- library.db-wal size: max {max(wal)} KiB, last {wal[-1]} KiB (checkpoint runs hourly)")
    if v['fail_lines']:
        print("\n## Failures (first 20)\n")
        for l in v['fail_lines']:
            print(f"- `{l[:240]}`")
    print(f"\n**{'PASS' if v['pass'] else 'FAIL'}**")
    if out_json:
        with open(out_json, 'w') as f:
            json.dump({k: v[k] for k in ('kind', 'pass', 'duration_s', 'samples', 'warmup_frac', 'metrics', 'peak_rss_mib')},
                      f, indent=1)
    return 0 if v['pass'] else 1


if __name__ == '__main__':
    if len(sys.argv) < 2 or sys.argv[1].startswith('-'):
        print(__doc__)
        sys.exit(64)
    sys.exit(main(sys.argv))
