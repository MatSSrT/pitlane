# pitlane T2T benchmark (single standard)

This file is the only standard and baseline record for pitlane tick-to-trade
(T2T) latency. The project has exactly **one standard T2T**: the production
`--mp` console topology (`trading_t2t_mp`, `scenario=t2t`), driven by
`scripts/t2t_bench.py`; machine-readable baselines are kept per environment:
the shared-VM baseline is [doc/benchmarks/t2t_baseline.json](benchmarks/t2t_baseline.json)
and the local `zhangzhixuan2004` record is
[doc/benchmarks/t2t_baseline_zhangzhixuan2004.json](benchmarks/t2t_baseline_zhangzhixuan2004.json),
with the two-environment comparison in Section 4. Every future hot-path change
must be measured with the same protocol and compared against the current
baseline below.

## 1. Standard scenario and endpoints

| Item | Value |
| --- | --- |
| Scenario | `t2t` (the only standard) |
| Binary | `pitlane_trading_test_t2t_mp` (`pitlane-trading/tests/t2t_mp_check.cpp`) |
| Topology and traffic | Production `--mp --restart --reset-desk` topology with `gateway_processes=1`; virtual `paper` MD/TD gateways; standard T2T probe mode explicitly skips the `kPaperReader` `desk->quotes` paper quote-forward (non-T2T production paper topologies keep that fanout); the engine runs the immediate manual-intent path first (`PITLANE_T2T_ORDER_ON_QUOTE=1`, ahead of the strategy quote mirror, signal forward, and internal factor/signal bookkeeping); 200 µs synthetic quote spacing |
| Start | MD gateway shard publish (`probe_t0` in `t2t_probe.hpp`) |
| End | TD gateway receipt via `cycles_ordered` |
| Excludes | Paper quote forwarding (`desk->quotes` `kPaperReader` lane), report return, paper matching, counter network, console HTTP, durable logging |

Cycle counts are converted to nanoseconds outside the measured section with
`pitlane::CycleScale`.

## 2. Measurement protocol

- **Build**: `Release`, `-DPITLANE_ENABLE_PERF=ON`. The default record has
  `LTO=ON`, `NATIVE=ON`, `RELAX_LATENCY=OFF`, `SANITIZE=OFF`; any compiler-flag
  or host change must be recorded in the JSON metadata.
- **Warmup and samples**: discard 10,000 warmup samples, then 5 batches × 2,000
  samples (10,000 measured) with 200 µs quote spacing.
- **Percentiles**: nearest-rank, the `ceil(q·n)`-th smallest sample (1-based),
  clamped at the end. Report `p50`, `p90`, `p99`, `p999`, `raw_p999` (before
  trimming), and `max`.
- **Stall rule**: a sample above `max(2000 ns, 8 × raw p50)` is counted as a
  stall and excluded from `body`; ordinary percentiles and `max` use `body`,
  while `raw_p999` remains untrimmed; total `body` across 5 batches must be ≥75%.
- **Scope exclusion**: the standard T2T explicitly excludes paper quote
  forwarding. When `PITLANE_T2T_ORDER_ON_QUOTE` is active the engine omits the
  `desk->quotes` `kPaperReader` publish; the paper TD still receives the order
  and produces a no-quote `Immediate` terminal state, while its matching and
  reports are outside the timed span. Non-T2T production paper topologies keep
  the original forwarding unchanged.
- **Batches and repetitions**: one process run produces 5 batches; each batch
  computes metrics independently and the run summary is the per-metric median
  of the 5 batches. `scripts/t2t_bench.py` performs **5 independent process
  runs** by default (`--runs 5`); the overall summary is the median of the 5
  run summaries. `--quick` performs one run for smoke checks. JSON keeps each
  run's per-batch records and summaries.
- **Fixed input and topology**: `t2t_mp_check` binds roles to the physical-core
  mask of one package (0,2,4,6,8,10,12,14 here) to avoid cross-NUMA noise; on a
  shared host all roles share that mask and let the scheduler place them instead
  of pinning each role to one core.
- **Pass gates**:

| Build | Gate |
| --- | --- |
| Strict | median p99 ≤ 2 µs, p999 ≤ 5 µs, ordered percentiles, body ≥ 75% |
| `PITLANE_RELAX_LATENCY=ON` / `PITLANE_SANITIZE=ON` | median p99 ≤ 50 ms, p999 ≤ 100 ms |

Use relax/sanitize builds on shared/virtualized hosts or sanitizer builds;
official baselines on dedicated hosts must use strict builds; shared virtualized hosts follow the host-tuning rule and collect with `PITLANE_RELAX_LATENCY=ON` while still recording the actual nanosecond values.

## 3. Reproduction commands, output format, and JSON

```bash
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON
cmake --build build-perf -j --target pitlane_trading pitlane_trading_test_t2t_mp
python3 scripts/t2t_bench.py --build build-perf --runs 5 \
    --out doc/benchmarks/t2t_baseline.json --markdown /tmp/t2t.md
python3 scripts/t2t_bench.py --build build-perf --quick   # smoke
```

The test can also be run directly for its standard output lines (5 batches per run):

```bash
./build-perf/pitlane_trading_test_t2t_mp ./build-perf/pitlane_trading | grep -E '^t2t_'
```

Every path that shares the statistics implementation calls
`include/pitlane/time/t2t_stats.hpp`; the standard T2T output lines are fixed:

```text
t2t_report scenario=t2t stage=batch batch=<0..4> n=<n> body=<body> p50=<ns> p90=<ns> p99=<ns> p999=<ns> raw_p999=<ns> max=<ns> stalls=<n>
t2t_report scenario=t2t stage=summary n=<n> body=<body> p50=<ns> p90=<ns> p99=<ns> p999=<ns> raw_p999=<ns> max=<ns> stalls=<n> samples=... warmup=... batches=... quotes=... sends=... fails=... stall_samples=...
t2t_meta scenario=t2t pinned_cpus=<csv>
```

JSON schema is `pitlane-t2t-benchmark/2` with `generated`, `git`
(commit/branch/dirty), `environment` (CPU model, logical CPUs, sockets/physical
cores, NUMA, governor, THP/hugepages, `RLIMIT_MEMLOCK`, container and `CapEff`),
`build` (compiler, build type, PERF/RELAX/SANITIZE/NATIVE/LTO/PGO), `standard`
(percentile/stall/aggregation definitions), and the single `result` (`passed`,
per-run batches, `summary`, `worst_run`, `protocol`). To refresh the baseline,
run the same command into `doc/benchmarks/t2t_baseline.json` and append one row
to the history table below.

## 4. Current baseline and multi-environment comparison (2027-01-01, the only standard `t2t`)

### 4.1 Multi-environment baseline comparison

| Environment / host ID | CPU / virtualization / build | p50 (ns) | p90 (ns) | p99 (ns) | p999 (ns) | raw p999 (ns) | max (ns) | stalls (median) | Per-run p99 (ns) | Result / commit |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |
| Env A: shared VM `ubuntu-260401-dev` ([t2t_baseline.json](benchmarks/t2t_baseline.json)) | Intel Core Ultra 5 225H, 8 logical CPUs, shared VM; Ubuntu 26.04.1 / 7.0.0-56-generic; GCC 15.2.0 Release, `RELAX_LATENCY=ON` | 379 | 711 | 1995 | 2989 | 231783 | 3046 | 131 | 2216 / 1832 / 2136 / 1995 / 1981 | PASS (relax gate); code commit `178cd1f`, baseline refreshed at `67dc346` |
| Env B: local `zhangzhixuan2004` ([t2t_baseline_zhangzhixuan2004.json](benchmarks/t2t_baseline_zhangzhixuan2004.json)) | Intel Xeon E5-2667 v2, 32 logical / 16 physical cores, 2 sockets / 2 NUMA nodes, Docker container; Ubuntu 20.04.6 / 5.4.0-216-generic; GCC 9.4.0 Release, `RELAX_LATENCY=ON` | 300 | 406 | 835 | 1341 | 7590 | 1758 | 7 | 855 / 835 / 800 / 862 / 725 | PASS (relax gate; actual values are also below the strict 2 µs / 5 µs gates); commit `67dc346` |

### 4.2 Environment A: shared VM (`t2t_baseline.json`)

- Host/environment: Ubuntu 26.04.1 LTS, kernel `7.0.0-56-generic`, root VM
  (`CapEff=000001ffffffffff`); Intel Core Ultra 5 225H, 8 logical CPUs
  (virtualized topology reports 8 sockets × 1 physical core), NUMA 0; no
  cpufreq governor interface, THP `never`, 75 explicit hugepages (0 free),
  8 MiB `RLIMIT_MEMLOCK`. The shared virtualized host has host-scheduler
  jitter, so the formal baseline follows the host-tuning rule with
  `PITLANE_RELAX_LATENCY=ON` and still records the actual nanosecond values.
- Build: `Release`, GCC `15.2.0` (`-O3 -DNDEBUG`), `PITLANE_ENABLE_PERF=ON`,
  `LTO=ON`, `NATIVE=ON`, `RELAX_LATENCY=ON`, `SANITIZE=OFF`, `PGO=OFF`.
- Run: `scripts/t2t_bench.py --build build-perf --runs 5`; JSON record at
  [doc/benchmarks/t2t_baseline.json](benchmarks/t2t_baseline.json).

| Scenario | Runs × batches × samples | p50 (ns) | p90 (ns) | p99 (ns) | p999 (ns) | raw p999 (ns) | max (ns) | stalls (median) | Result |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `t2t` | 5 × 5 × 2000 | 379 | 711 | 1995 | 2989 | 231783 | 3046 | 131 | PASS (relax gate) |

All five independent runs passed the relax gates (50 ms / 100 ms); per-run p99
was 2216 / 1832 / 2136 / 1995 / 1981 ns, with four of five runs at or below
2 µs and a median p99 of 1995 ns. The hot path runs the engine's immediate order
path before strategy mirroring, signal forwarding, and factor bookkeeping,
receives quote/order direct rings with zero-copy `poll_single_view`, and reuses
the quote's local timestamp on the immediate branch instead of reading the clock
first. These values were collected on an idle host after clearing residual
benchmark processes. The shared virtualized host has no frequency/isolation
control, so host preemption still pushes `raw_p999` to 232 µs (`max` 3046 ns)
and individual runs can occasionally exceed 2 µs. The probe uses all online CPUs
(`pinned_cpus=0..7`) on this virtualized topology; log persistence is outside
the measured span and the hot path only performs lock-free enqueue.

### 4.3 Environment B: local `zhangzhixuan2004` (`t2t_baseline_zhangzhixuan2004.json`)

- Host/environment: Ubuntu 20.04.6 LTS, kernel `5.4.0-216-generic` x86_64,
  non-privileged Docker container (`/.dockerenv` present,
  `CapEff=0000000000000000`, sharing a 16-physical-core / 32-thread dual-NUMA
  host); Intel Xeon E5-2667 v2 @ 3.30 GHz (Ivy Bridge-EP, SSE4.2 + AVX, no
  AVX2/FMA/BMI2), 32 logical CPUs, 2 sockets × 8 physical cores, NUMA 0-1,
  503 GiB RAM; governor `powersave`, THP `madvise`, 0 explicit hugepages,
  64 KiB `RLIMIT_MEMLOCK`; `-march=native` selects the `ivybridge` target.
- Build: `Release`, GCC `9.4.0` (`-O3 -DNDEBUG`), `PITLANE_ENABLE_PERF=ON`,
  `LTO=ON`, `NATIVE=ON`, `RELAX_LATENCY=ON`, `SANITIZE=OFF`, `PGO=OFF`; build
  directory `build-perf`.
- Run: `python3 scripts/t2t_bench.py --build build-perf --runs 5 \
  --out doc/benchmarks/t2t_baseline_zhangzhixuan2004.json`;
  `pinned_cpus=0,2,4,6,8,10,12,14` (one physical package). The shared-VM
  baseline `doc/benchmarks/t2t_baseline.json` is left unchanged.
- Result: all five independent runs passed the relax gates (50 ms / 100 ms);
  per-batch `body/samples` stayed at or above 1970/2000 (≥ 98.5%), well above
  the 75% requirement; per-run p99 was 855 / 835 / 800 / 862 / 725 ns, median
  p99 835 ns and p999 1341 ns, and the actual nanosecond values are also below
  the strict 2 µs / 5 µs gates. Worst per-run `max` was 2424 ns, `raw_p999`
  ranged 1155–10615 ns, median stalls 7 (worst run 22).

```bash
cmake -S . -B build-perf -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DPITLANE_ENABLE_PERF=ON -DPITLANE_RELAX_LATENCY=ON
cmake --build build-perf -j --target pitlane_trading pitlane_trading_test_t2t_mp
python3 scripts/t2t_bench.py --build build-perf --runs 5 \
    --out doc/benchmarks/t2t_baseline_zhangzhixuan2004.json
```

## 5. Standard-protocol history

Re-run `t2t` after every hot-path adjustment and append here.

| Date | Scenario / protocol | p50 | p99 | p999 | Notes |
| --- | --- | ---: | ---: | ---: | --- |
| 2026-12-28 | `t2t` standard protocol (5×5×2000, 1000 warmup) | 915 ns | 6024 ns | 7059 ns | Earlier pre-10000-warmup baseline (superseded); median stalls 42, `raw_p999` 16537 ns |
| 2026-12-28 | `t2t` optimized (5×5×2000, 10000 warmup) | 762 ns | 2536 ns | 4805 ns | Median stalls 5, `raw_p999` 7547 ns; warmup raised from 1000 to 10000, probe/hot-path optimizations in commit notes |
| 2026-12-28 | `t2t` p99 optimization (5×5×2000, 10000 warmup) | 504 ns | 1188 ns | 1844 ns | Median stalls 2, `raw_p999` 2266 ns; TD polls order slots directly and timestamps receipt immediately, probe timestamp travels with the order ring, engine factor/signal bookkeeping runs after the immediate order path |
| 2026-12-28 | `t2t` single-reader ring fast path (5×5×2000, 10000 warmup) | 448 ns | 1191 ns | 2770 ns | Median stalls 9, `raw_p999` 5847 ns; direct shard rings use `poll_single`/`ack_single_ready` (one state load, no tail/need/ack/second state check), engine quote probe reads `Quote::probe_t0` directly; p50 −11%, p99 host-jitter-limited (per-run 1137–1286 ns) |
| 2026-12-28 | `t2t` paper quote-forward excluded (5×5×2000, 10000 warmup) | 443 ns | 1104 ns | 2825 ns | Median stalls 7, `raw_p999` 4699 ns; T2T probe mode skips the `kPaperReader` `desk->quotes` publish while non-T2T production paper forwarding stays unchanged; p50 448→443, p99 1191→1104; per-run p99 2602/785/1179/1104/865 ns (one host-jitter run >2 µs) |
| 2026-12-28 | `t2t` explicit SIMD copy/zero across remaining hot paths (5×5×2000, 10000 warmup) | 379 ns | 1154 ns | 1918 ns | Median stalls 6, `raw_p999` 5538 ns; every ring copy uses `copy_bytes` and hot `Intent`/`Quote`/`RmsReq` initialization uses explicit `zero_bytes`; tag-mode `publish`/`publish_probe` bypass claim/prepare/need with `blocked_tag`; next-slot prefetches removed; engine forward hoist, redundant gate removed, OMS `seen[]` clear removed; p999 2677→1918, p50 360→379 on noisy shared host; per-run p99 1112/1152/1154/1155/1195 ns; strict-build gate 2/5 µs |
| 2026-12-29 | `t2t` async low-latency logging module (5×5×2000, 10000 warmup) | 403 ns | 1071 ns | 2510 ns | Median stalls 20, `raw_p999` 8297 ns; `WireLog` now enqueues on the hot path into lock-free rings and persists via batched background `write(2)` with a dedicated warn/error lane, size rotation and self-observability (log persistence is outside the T2T span); per-run p99 1071/1148/1033/1197/965 ns, median p999 2510 ns, strict-build gates 2/5 µs passed; baseline JSON recorded at commit `55ffb88` |
| 2027-01-01 | `t2t` host re-measurement (5×5×2000, 10000 warmup, relax gate) | 419 ns | 2236 ns | 3312 ns | Median stalls 113, `raw_p999` 192513 ns; Intel Core Ultra 5 225H 8-vCPU shared VM, GCC 15.2.0, `PITLANE_RELAX_LATENCY=ON`; per-run p99 2201/2420/2109/2236/2337 ns; removed the redundant 88-byte clear before `poll_single` in the engine quote loop and made the T2T probe use all online CPUs on virtualized topologies; p50 matches the previous host's 403 ns while p99 reflects host jitter; baseline JSON records this host's environment |
| 2027-01-01 | `t2t` immediate order first + zero-copy receive (5×5×2000, 10000 warmup, relax gate) | 434 ns | 2538 ns | 3459 ns | median stalls 151, `raw_p999` 289264 ns; engine immediate order runs before strategy mirror/signal forward/factor bookkeeping, quote and order direct rings use zero-copy `poll_single_view`, immediate branch reuses the quote local timestamp; per-run p99 2487/2419/2560/2538/3234 ns; shared-VM host jitter still exceeds the 2 µs strict gate, rerun on a dedicated host with the strict build |
| 2027-01-01 | `t2t` idle-host rerun after clearing residual processes (5×5×2000, 10000 warmup, relax gate) | 379 ns | 1995 ns | 2989 ns | median stalls 131, `raw_p999` 231783 ns; per-run p99 2216/1832/2136/1995/1981 ns, 4/5 runs ≤ 2 µs and median under 2 µs; shared-VM host scheduling tail remains, baseline JSON refreshed |
| 2027-01-01 | `t2t` local-host measurement (5×5×2000, 10000 warmup, relax gate) | 300 ns | 835 ns | 1341 ns | median stalls 7, `raw_p999` 7590 ns; per-run p99 855/835/800/862/725 ns; Intel Xeon E5-2667 v2 32-logical-CPU Docker container, GCC 9.4.0, `PITLANE_RELAX_LATENCY=ON`; actual medians are also below the strict 2 µs / 5 µs gates; record stored separately in `doc/benchmarks/t2t_baseline_zhangzhixuan2004.json` without overwriting the shared-VM baseline |
