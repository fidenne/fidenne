#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Process sampler for the perf harness (Linux /proc, macOS ps/lsof). No third-party modules.

  sample.py run --pid P --out samples.csv [--interval S] [--duration S] [--stop-file F]
      Samples the daemon P and its direct children (the scan worker) until the duration ends,
      the stop file appears or P exits. The first five columns match tests/soak/samples.csv,
      so tests/soak/analyze.py judges these files too.

  sample.py summary samples.csv [--from T] [--to T]
      Prints JSON for the window [from, to] (seconds since the start): cpu_pct (daemon plus
      children, reaped children included, % of one core), wakeups_per_s (Linux: voluntary +
      involuntary context switches of every live thread; null on macOS), rss medians and peaks.

Columns: t_sec,pid,rss_kb,fds,threads,cpu_ms,ctxsw,child_pids,child_rss_kb,child_cpu_ms,child_ctxsw
"""
import json, os, platform, statistics, subprocess, sys, time

LINUX = platform.system() == 'Linux'
CLK = os.sysconf('SC_CLK_TCK') if LINUX else 100
COLS = 't_sec,pid,rss_kb,fds,threads,cpu_ms,ctxsw,child_pids,child_rss_kb,child_cpu_ms,child_ctxsw'


def _read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


def linux_proc(pid, with_reaped=False):
    st = _read(f'/proc/{pid}/stat')
    status = _read(f'/proc/{pid}/status')
    if not st or not status:
        return None
    f = st[st.rindex(')') + 2:].split()
    # fields after "(comm)": state=0 ppid=1 ... utime=11 stime=12 cutime=13 cstime=14
    ticks = int(f[11]) + int(f[12]) + ((int(f[13]) + int(f[14])) if with_reaped else 0)
    kv = dict(line.split(':', 1) for line in status.splitlines() if ':' in line)
    rss = int(kv.get('VmRSS', '0 kB').split()[0])
    thr = int(kv.get('Threads', '0').strip())
    try:
        fds = len(os.listdir(f'/proc/{pid}/fd'))
    except OSError:
        fds = 0
    cs = 0
    try:
        for t in os.listdir(f'/proc/{pid}/task'):
            s = _read(f'/proc/{pid}/task/{t}/status') or ''
            for line in s.splitlines():
                if line.startswith(('voluntary_ctxt_switches', 'nonvoluntary_ctxt_switches')):
                    cs += int(line.split(':')[1])
    except OSError:
        pass
    return {'rss_kb': rss, 'fds': fds, 'threads': thr, 'cpu_ms': ticks * 1000 // CLK, 'ctxsw': cs}


def linux_children(pid):
    out = []
    for d in os.listdir('/proc'):
        if not d.isdigit():
            continue
        st = _read(f'/proc/{d}/stat')
        if st and int(st[st.rindex(')') + 2:].split()[1]) == pid:
            out.append(int(d))
    return out


def _cpu_to_ms(s):
    # ps time: [[dd-]hh:]mm:ss.ss
    days = 0
    if '-' in s:
        d, s = s.split('-', 1)
        days = int(d)
    parts = [float(p) for p in s.split(':')]
    sec = 0.0
    for p in parts:
        sec = sec * 60 + p
    return int((sec + days * 86400) * 1000)


def mac_proc(pid, with_reaped=False):
    r = subprocess.run(['ps', '-o', 'rss=,time=', '-p', str(pid)], capture_output=True, text=True)
    if r.returncode or not r.stdout.strip():
        return None
    rss, cpu = r.stdout.split()[:2]
    thr = subprocess.run(['ps', '-M', '-p', str(pid)], capture_output=True, text=True).stdout.count('\n') - 1
    lf = subprocess.run(['lsof', '-n', '-P', '-p', str(pid), '-F', 'f'], capture_output=True, text=True).stdout
    fds = sum(1 for line in lf.splitlines() if line[:1] == 'f' and line[1:].isdigit())
    return {'rss_kb': int(rss), 'fds': fds, 'threads': max(thr, 0), 'cpu_ms': _cpu_to_ms(cpu), 'ctxsw': ''}


def mac_children(pid):
    r = subprocess.run(['pgrep', '-P', str(pid)], capture_output=True, text=True)
    return [int(x) for x in r.stdout.split()]


proc = linux_proc if LINUX else mac_proc
children = linux_children if LINUX else mac_children


def run(args):
    pid = int(opt(args, '--pid'))
    out = opt(args, '--out')
    interval = float(opt(args, '--interval', '5'))
    duration = float(opt(args, '--duration', '0'))
    stop = opt(args, '--stop-file', '')
    t0 = time.monotonic()
    with open(out, 'w') as f:
        f.write(COLS + '\n')
        while True:
            now = time.monotonic() - t0
            p = proc(pid, with_reaped=True)
            if p is None:
                f.write(f"{int(now)},{pid},,,,,,,,,\n")
                break
            kids = [k for k in children(pid)]
            crss = ccpu = ccs = 0
            for k in kids:
                c = proc(k)
                if c:
                    crss += c['rss_kb']; ccpu += c['cpu_ms']; ccs += c['ctxsw'] if c['ctxsw'] != '' else 0
            cs = p['ctxsw']
            f.write(f"{now:.1f},{pid},{p['rss_kb']},{p['fds']},{p['threads']},{p['cpu_ms']},{cs},"
                    f"{' '.join(map(str, kids))},{crss},{ccpu},{ccs if LINUX else ''}\n")
            f.flush()
            if (duration and now >= duration) or (stop and os.path.exists(stop)):
                break
            time.sleep(max(0.05, interval - ((time.monotonic() - t0) - now)))
    return 0


def load(path):
    import csv
    with open(path) as f:
        return [r for r in csv.DictReader(f) if r['rss_kb']]


def summary(args):
    rows = load(args[0])
    a, b = float(opt(args, '--from', '0')), float(opt(args, '--to', '1e18'))
    w = [r for r in rows if a <= float(r['t_sec']) <= b]
    if len(w) < 2:
        print(json.dumps({'error': 'window has fewer than 2 samples', 'samples': len(w)}))
        return 2
    dt = float(w[-1]['t_sec']) - float(w[0]['t_sec'])

    def total_cpu(r):   # daemon (with reaped children) + live children
        return int(r['cpu_ms']) + int(r['child_cpu_ms'] or 0)

    # A reaped child moves from the live columns into the daemon's cutime/cstime, so the end-to-end
    # difference stays exact; only a child caught between exit and reap at an edge can skew it.
    cpu = max(0, total_cpu(w[-1]) - total_cpu(w[0]))
    wake = None
    if w[0]['ctxsw'] != '':
        cs = 0
        for x, y in zip(w, w[1:]):
            d = (int(y['ctxsw']) + int(y['child_ctxsw'] or 0)) - (int(x['ctxsw']) + int(x['child_ctxsw'] or 0))
            cs += max(0, d)
        wake = cs / dt
    core = [int(r['rss_kb']) + int(r['child_rss_kb'] or 0) for r in w]
    d_rss = [int(r['rss_kb']) for r in w]
    c_rss = [int(r['child_rss_kb'] or 0) for r in w]
    res = {
        'window_s': round(dt, 1), 'samples': len(w),
        'cpu_ms': cpu, 'cpu_pct': round(cpu / dt / 10.0, 4),
        'wakeups_per_s': None if wake is None else round(wake, 3),
        'core_rss_median_mib': round(statistics.median(core) / 1024, 2),
        'core_rss_peak_mib': round(max(core) / 1024, 2),
        'daemon_rss_median_mib': round(statistics.median(d_rss) / 1024, 2),
        'daemon_rss_peak_mib': round(max(d_rss) / 1024, 2),
        'worker_rss_peak_mib': round(max(c_rss) / 1024, 2),
        'core_rss_last_mib': round(core[-1] / 1024, 2),
        'fds_max': max(int(r['fds']) for r in w), 'threads_max': max(int(r['threads']) for r in w),
    }
    print(json.dumps(res))
    return 0


def opt(args, name, default=None):
    if name in args:
        return args[args.index(name) + 1]
    if default is None:
        raise SystemExit(f"sample.py: {name} is required")
    return default


if __name__ == '__main__':
    if len(sys.argv) < 2 or sys.argv[1] not in ('run', 'summary'):
        print(__doc__)
        sys.exit(64)
    sys.exit(run(sys.argv[2:]) if sys.argv[1] == 'run' else summary(sys.argv[2:]))
