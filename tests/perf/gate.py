#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Checks perf / leak results against tests/perf/budgets.json (coreplan PLAN 6.4).

Usage:
  gate.py [--budgets FILE] [--profile auto|NAME] [--only PREFIX[,PREFIX]] [--strict]
          [--json OUT] RESULT.json [RESULT.json ...]
  gate.py --self-test

RESULT files are written by idle.sh, stream_load.sh, scan_large.sh, tests/soak/analyze.py --json
and tests/mem/*.sh. Each holds {"kind": ..., "host": {...}, "metrics": {"<group>.<name>": value}}.
A value of null means "not measured" and carries a reason in "not_measured".

Exit codes: 0 every measured metric is inside its budget (and, with --strict, every budget was
measured); 1 at least one breach; 2 bad input or nothing to check.
"""
import json, os, platform, sys

HERE = os.path.dirname(os.path.abspath(__file__))


def detect_profile():
    s, m = platform.system(), platform.machine().lower()
    if s == 'Darwin':
        return 'apple-silicon' if m in ('arm64', 'aarch64') else 'headless-x86_64'
    if m in ('aarch64', 'arm64', 'armv7l'):
        return 'arm-nas'
    return 'headless-x86_64'


def load_profile(budgets, name):
    profs = budgets['profiles']
    if name not in profs:
        raise SystemExit(f"gate: unknown profile {name} (have {', '.join(profs)})")
    chain, p = [], name
    while p:
        chain.append(p)
        p = profs[p].get('inherits')
    metrics = {}
    for p in reversed(chain):
        for k, v in profs[p]['metrics'].items():
            if v is None:
                metrics.pop(k, None)     # this host class has no such budget
            else:
                metrics[k] = v
    return metrics


def evaluate(metrics, results, only=None, strict=False):
    """Returns (rows, breaches, measured). rows = [(metric, verdict, value, limit, detail)]."""
    values, reasons, durations = {}, {}, {}
    for r in results:
        dur_h = (r.get('duration_s') or 0) / 3600.0
        for k, v in r.get('metrics', {}).items():
            if v is None:
                reasons.setdefault(k, r.get('not_measured', {}).get(k, 'not measured'))
                continue
            values[k] = v
            durations[k] = dur_h
    rows, breaches, measured = [], 0, 0
    for k in sorted(metrics):
        if only and not any(k.startswith(p) for p in only):
            continue
        b = metrics[k]
        lim_max, lim_min = b.get('max'), b.get('min')
        if lim_max is None and lim_min is None:
            if k in values:
                rows.append((k, 'RECORD', values[k], '-', b.get('note', 'recorded only')))
            continue
        lim = f"<= {lim_max}" if lim_max is not None else f">= {lim_min}"
        if k not in values:
            verdict = 'FAIL' if strict else 'NOT_MEASURED'
            if strict:
                breaches += 1
            rows.append((k, verdict, None, lim, reasons.get(k, 'no result file carries it')))
            continue
        v = values[k]
        measured += 1
        bad = (lim_max is not None and v > lim_max) or (lim_min is not None and v < lim_min)
        need_h = b.get('min_duration_h')
        if need_h and durations.get(k, 0) < need_h:
            rows.append((k, 'INFO', v, lim, f"run {durations.get(k, 0):.2f} h < {need_h} h: reported, not gated"
                         + (" (would breach)" if bad else "")))
            continue
        if bad:
            breaches += 1
        rows.append((k, 'FAIL' if bad else 'PASS', v, lim, b.get('unit', '')))
    for k in sorted(values):
        if k not in metrics and (not only or any(k.startswith(p) for p in only)):
            rows.append((k, 'RECORD', values[k], '-', 'no budget for this profile'))
    return rows, breaches, measured


def fmt(v):
    if v is None:
        return '-'
    if isinstance(v, float):
        return f"{v:.4g}"
    return str(v)


def run(argv):
    budgets_path, profile, only, strict, out_json, files = os.path.join(HERE, 'budgets.json'), 'auto', None, False, None, []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '--budgets':
            budgets_path = argv[i + 1]; i += 2
        elif a == '--profile':
            profile = argv[i + 1]; i += 2
        elif a == '--only':
            only = [p for p in argv[i + 1].split(',') if p]; i += 2
        elif a == '--strict':
            strict = True; i += 1
        elif a == '--json':
            out_json = argv[i + 1]; i += 2
        elif a.startswith('-'):
            print(__doc__); return 2
        else:
            files.append(a); i += 1
    if not files:
        print(__doc__); return 2
    with open(budgets_path) as f:
        budgets = json.load(f)
    if profile == 'auto':
        profile = detect_profile()
    metrics = load_profile(budgets, profile)
    results = []
    for p in files:
        try:
            with open(p) as f:
                results.append(json.load(f))
        except (OSError, ValueError) as e:
            print(f"gate: cannot read {p}: {e}"); return 2
    rows, breaches, measured = evaluate(metrics, results, only, strict)
    print(f"# Perf gate ({profile})\n")
    print("Inputs: " + ", ".join(os.path.basename(p) for p in files) + "\n")
    print("| Metric | Verdict | Value | Budget | Detail |\n|---|---|---|---|---|")
    for k, verdict, v, lim, d in rows:
        print(f"| {k} | {verdict} | {fmt(v)} | {lim} | {d} |")
    ok = breaches == 0 and measured > 0
    print(f"\n{measured} measured, {breaches} breach(es). **{'PASS' if ok else 'FAIL'}**")
    if out_json:
        with open(out_json, 'w') as f:
            json.dump({'profile': profile, 'pass': ok, 'measured': measured, 'breaches': breaches,
                       'rows': [dict(zip(('metric', 'verdict', 'value', 'budget', 'detail'), r)) for r in rows]}, f, indent=1)
    if measured == 0:
        return 2
    return 0 if breaches == 0 else 1


def self_test():
    """Synthetic cases: a clean result passes, an injected leak fails, null is not a pass."""
    sys.path.insert(0, os.path.join(HERE, '..', 'soak'))
    import analyze  # noqa: E402  (tests/soak/analyze.py)
    with open(os.path.join(HERE, 'budgets.json')) as f:
        budgets = json.load(f)
    m = load_profile(budgets, 'headless-x86_64')
    fails = []

    def check(name, cond):
        print(f"{'ok  ' if cond else 'FAIL'} {name}")
        if not cond:
            fails.append(name)

    # 7 days of 10-minute samples, flat with page noise -> leak checks pass
    import random
    rnd = random.Random(7)
    flat = [{'t_sec': i * 600, 'pid': '1', 'rss_kb': 20480 + rnd.choice((0, 4, 8, -4)), 'fds': 12, 'threads': 9}
            for i in range(7 * 24 * 6)]
    leak = [dict(r, rss_kb=r['rss_kb'] + i // 6) for i, r in enumerate(flat)]   # +1 KiB/hour = 24 KiB/day: allowed
    leak2 = [dict(r, rss_kb=r['rss_kb'] + i * 2) for i, r in enumerate(flat)]   # +12 KiB/hour = 0.28 MiB/day
    big = [dict(r, rss_kb=r['rss_kb'] + i * 40, fds=12 + i // 100) for i, r in enumerate(flat)]
    v_flat = analyze.judge(flat, [])
    v_leak = analyze.judge(leak, [])
    v_leak2 = analyze.judge(leak2, [])
    v_big = analyze.judge(big, [])
    rf = evaluate(m, [{'metrics': v_flat['metrics'], 'duration_s': v_flat['duration_s']}], ['leak.'])
    check('flat 7-day series passes the leak gate', rf[1] == 0 and rf[2] >= 5)
    check('slope of a 24 KiB/day creep stays under 0.25 MiB/day', v_leak['metrics']['leak.rss_slope_mib_per_day'] < 0.25)
    r2 = evaluate(m, [{'metrics': v_leak2['metrics'], 'duration_s': v_leak2['duration_s']}], ['leak.'])
    check('a 0.28 MiB/day creep breaches the slope budget', r2[1] >= 1 and any(r[0] == 'leak.rss_slope_mib_per_day' and r[1] == 'FAIL' for r in r2[0]))
    r3 = evaluate(m, [{'metrics': v_big['metrics'], 'duration_s': v_big['duration_s']}], ['leak.'])
    check('a large leak breaches growth, slope and fd budgets', {r[0] for r in r3[0] if r[1] == 'FAIL'} >= {'leak.rss_growth_pct', 'leak.rss_slope_mib_per_day', 'leak.fd_delta'})
    short = [dict(r, t_sec=i * 60) for i, r in enumerate(flat[:120])]   # 2 h of 1-minute samples
    short = [dict(r, rss_kb=r['rss_kb'] + i) for i, r in enumerate(short)]
    v_short = analyze.judge(short, [])
    r4 = evaluate(m, [{'metrics': v_short['metrics'], 'duration_s': v_short['duration_s']}], ['leak.rss_slope'])
    check('slope of a 2 h run is reported, not gated', r4[1] == 0 and r4[0][0][1] == 'INFO')
    r5 = evaluate(m, [{'metrics': {'idle.cpu_pct': 0.1, 'idle.rss_mib': 12.0, 'idle.wakeups_per_s': None},
                       'not_measured': {'idle.wakeups_per_s': 'no tool'}}], ['idle.'])
    check('null metric is NOT_MEASURED, never PASS', any(r[0] == 'idle.wakeups_per_s' and r[1] == 'NOT_MEASURED' for r in r5[0]) and r5[1] == 0)
    r6 = evaluate(m, [{'metrics': {'idle.cpu_pct': 0.1}}], ['idle.'], strict=True)
    check('--strict fails unmeasured budgets', r6[1] == 2)
    r7 = evaluate(m, [{'metrics': {'idle.rss_mib': 41.0}}], ['idle.'])
    check('idle RSS 41 MiB breaches the 40 MiB budget', r7[1] == 1)
    r8 = evaluate(load_profile(budgets, 'arm-nas'), [{'metrics': {'idle.cpu_pct': 0.8, 'idle.wakeups_per_s': 9}}], ['idle.'])
    check('arm-nas profile: 0.8 % idle CPU passes, wakeups not budgeted', r8[1] == 0)
    m_mac = load_profile(budgets, 'apple-silicon')
    check('apple-silicon inherits idle RSS and overrides opus CPU', m_mac['idle.rss_mib']['max'] == 40 and m_mac['stream.opus256_cpu_pct']['max'] == 6)
    print(f"\nself-test: {'PASS' if not fails else 'FAIL'} ({len(fails)} failed)")
    return 0 if not fails else 1


if __name__ == '__main__':
    if '--self-test' in sys.argv:
        sys.exit(self_test())
    sys.exit(run(sys.argv[1:]))
