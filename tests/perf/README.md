# Performance and leak harness (C-11)

Budgets live in `budgets.json` (coreplan PLAN §6.4) and `gate.py` checks result files against
them. GitHub Actions stay paused, so card agents run these by hand on WSL and the Mac host runs
them from its runbook. Archive the `gate.md` output and the result JSON in the card's evidence folder.

| Script | Measures | Result kind | Host |
|---|---|---|---|
| `idle.sh` | idle CPU, wakeups/s, RSS (daemon + scan worker, serving on, no clients, after the scan of 10k tracks); leak checks over the run | `idle` | Linux, macOS (wakeups via `macos_power.sh`) |
| `stream_load.sh` | per-stream CPU and RSS for `original` and `opus-256`, then 4 concurrent streams (2 transcodes) for underruns | `stream_load` | Linux, macOS |
| `scan_large.sh` | 100k synthetic tracks: daemon and worker peak RSS, RSS 10 min after, throughput | `scan_large` | Linux, macOS |
| `macos_power.sh` | powermetrics energy impact (idle, streaming), idle wakeups, sleep assertions | `macos_power` | macOS (sudo) |
| `../soak/analyze.py --json` | soak leak verdict: Theil–Sen RSS slope, growth, FDs, threads, restarts, failures | `soak` | any |
| `../mem/asan_e2e.sh` | ASan/UBSan/LSan over the full e2e | `mem_asan` | Linux (root) |
| `../mem/valgrind.sh` | memcheck "definitely lost" over a reduced e2e | `mem_valgrind` | Linux |
| `../mem/heaptrack.sh` | leaked bytes per allocation site after a 2 h load | `mem_heaptrack` | Linux |
| `../mem/macos_leaks.sh` | `leaks` on the native daemon after load | `mem_macos_leaks` | macOS |
| `windows_host.ps1` | idle CPU/RSS/wakeups, then one original and one opus-256 stream paced to real time, plus leak deltas, on Windows as an app host | `windows_host` | Windows (PowerShell 5.1, no admin/ETW) |

Helpers: `common.sh` (start/stop/pair, address choice, leak shim), `sample.py` (process sampler:
`/proc` on Linux, `ps`/`lsof` on macOS), `gen_library.py` (synthetic tagged FLAC tree and one real
test FLAC, pure Python, no ffmpeg).

## Short gate run (every Core card, PLAN §6.2)

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
tests/perf/idle.sh build --duration-sec 900 --work /tmp/p-idle
tests/perf/stream_load.sh build --full-sec 900 --work /tmp/p-stream
tests/perf/gate.py /tmp/p-idle/idle.json /tmp/p-stream/stream.json
```

`scan_large.sh` and the memory tools run when the card touches the scanner or memory handling, and
before a release. The daemon serves on `FIDENNE_PERF_LAN_IP` if set; as root on a 10.77.0.6
loopback alias; otherwise on the host's first private IPv4 address.

## Windows app-host gate (W-06)

`windows_host.ps1` runs the `app-host` profile on Windows (PowerShell 5.1, no
administrator rights or ETW): it starts `fidenne-cored` with serving on, waits
for the first scan, samples idle CPU/RSS/wakeups, then streams one `original`
and one `opus-256` track paced to real time, and checks the result with
`gate.py --profile app-host`. It records only machine class, CPU count/name,
OS version and Core version, never the computer name.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tests\perf\windows_host.ps1 -SelfTest
powershell -NoProfile -ExecutionPolicy Bypass -File tests\perf\windows_host.ps1 -Build build -Work C:\temp\fidenne-winperf-short -Out C:\temp\fidenne-winperf-short\result.json -IdleMinutes 3 -StreamMinutes 3
powershell -NoProfile -ExecutionPolicy Bypass -File tests\perf\windows_host.ps1 -Build build -Work C:\temp\fidenne-winperf-long -Out C:\temp\fidenne-winperf-long\result.json -IdleMinutes 60 -StreamMinutes 60
```

Every run creates a fresh `w06-<guid>` child in `-Work`. Use a new `-Out`
path each time. Existing results, config and state are never overwritten.
The Windows gate selects the eight W-06 metrics with `--strict`. Missing
measurements, including a skipped phase, cannot pass. A failed fetch, tier
substitution or invalid Opus decode invalidates the run. Host CPU is sampled
every 30 seconds, with the sample count recorded alongside the mean.

Exit codes: `0` pass, `1` breach or missing metric, `2` error or core ended, `3` not
valid (a sample gap over 30 s, e.g. the PC slept), `4` no address to listen
on. `budgets.json` and `gate.py` are unchanged.

## Reading the gate

- `PASS` / `FAIL`: measured against the budget for the host profile (`--profile`, detected from the
  OS and CPU: `headless-x86_64`, `apple-silicon`, `arm-nas`; `app-host` by hand).
- `NOT_MEASURED`: no result carried it (a missing tool, or a value the harness cannot measure yet).
  It is never a pass; `--strict` turns it into a failure.
- `INFO`: the RSS slope of a run shorter than 6 h. It is printed but not gated, because page-size
  steps dominate a short run; the 72 h / 7 d soaks gate it.
- `RECORD`: a number without a limit yet (scan throughput: the floor comes from the baselines).
- Exit code 0 = every measured budget holds, 1 = at least one breach, 2 = bad input.

## Self-tests

- `gate.py --self-test`: synthetic series; a flat 7-day series passes, a 0.28 MiB/day creep and a
  large leak fail, a short run's slope is informative only, null is never a pass.
- `idle.sh build --inject-leak-kib-s 64`: preloads a small shim (built with `cc`) that leaks
  64 KiB/s inside `fidenne-cored`; the gate must fail on `leak.rss_growth_pct`. The same run without
  the flag must pass the `leak.` checks.

## Measurement notes

- CPU is daemon + scan worker, including reaped workers, in % of one core.
- Linux wakeups/s = voluntary + involuntary context switches of every live daemon and worker
  thread per second. It is a proxy for powermetrics wakeups (it also counts a thread blocking on
  I/O), so it reads high rather than low.
- Per-stream CPU is normalised to real time: (CPU seconds in the phase − idle CPU) per second of
  audio delivered. Clients fetch back to back, not paced, so the phase is short and busy.
- `asan_e2e.sh` instruments the daemon, CLI, client and unit tests but runs a plain scan worker:
  the worker's own sandbox (1 GiB address-space cap, no file writes) cannot host ASan. The worker's
  parsers are covered by the fuzz targets.
- `stream.full_first_byte_p99_ms` stays null until the reference client prints a first-byte time.
- Baselines: `baselines/*.json` (the gate output of the reference hosts).
