# pitlane Logging Benchmark (LOG_BENCHMARK)

This document defines the measurement mechanism, scenarios, statistics, and current baseline for the pitlane logging module (`WireLog`). The logging benchmark uses a **standalone workspace outside the repository**, currently `/root/logbench`. The repository keeps the mechanism documentation and pitlane-side baseline, without copying third-party comparison code or the full comparison report.

## 1. Why the benchmark lives outside the repository

The T2T, order-book, and tickcol benchmarks only drive pitlane-owned targets and data, so their scripts, baseline JSON, and reports live in the repository (`scripts/`, `doc/benchmarks/`, `doc/*_BENCHMARK*.md`). The logging benchmark is different:

- It compares multiple external logging libraries under the same process, message template, host, and driver script;
- The standalone project contains third-party source copies, license files, and adapters (about 66 MiB), which should not be vendored into the core repository or pulled into core builds;
- The full comparison report and raw results contain third-party names, versions, and configurations, which are intentionally kept out of repository documentation.

`/root/logbench` therefore holds the benchmark scripts, adapter sources, third-party comparison implementations, and raw results; this document makes the mechanism, definitions, reproduction steps, and pitlane baseline explicit inside the repository.

Responsibilities in the standalone workspace:

| Path (under `/root/logbench`) | Purpose |
| --- | --- |
| `run_bench.py` | Driver: runs scenarios per configuration and round, cleans output directories, parses JSON lines, writes `results/results.json` and `results/summary.md` |
| `common/bench_common.hpp` | Shared timing, CPU pinning, event construction, `getrusage`/RSS counters, percentile computation |
| `src/bench_pitlane.cpp` | pitlane `WireLog` adapter |
| `src/bench_*.cpp` | Adapters for external comparison implementations (standalone workspace only) |
| `CMakeLists.txt` | Builds benchmark executables with common compiler flags |
| `results/results.json` | Raw per-round results and medians |
| `results/summary.md` | Median summary tables |
| `REPORT_CN.md` | Full comparison report (with third-party names/versions; standalone workspace only) |

## 2. Target and build configuration

- Target: `pitlane::WireLog` in thread mode (`WireLog::kThread`), with 16 normal shards + 1 high-priority shard + 1 shared overflow shard, 52 MiB per shard;
- Record format: normal shards use a 24-byte compact descriptor header plus up to 512 bytes of payload (8-byte aligned, never straddling a shard boundary); descriptors and literals persist in the `.rec` version 7 sidecar; high-priority and overflow shards keep `PackedLine` with CRC32C;
- Hot path: `log()` reads `rdtsc` once and stores raw TSC cycles without formatting, heap allocation, or locking; the fast path updates an independent cache-line notification position every 32 records; the backend thread spins briefly, polls in 50 µs sleeps, and rescans shard tails every 1 ms;
- Page warm-up: the constructor pre-populates the first four pages of each normal shard with `pwrite`; the backend prefaults ahead in 128 KiB chunks for small drains;
- Benchmark environment: `PITLANE_LOG_STDERR=0`, `PITLANE_LOG_MAX_BYTES=0`; recovery stays enabled; stderr mirroring and size rotation are disabled to avoid extra writes outside the output directory;
- Benchmark compiler flags: `-O3 -DNDEBUG -march=native -pthread -Wall -Wextra -Wno-unused-parameter`, C++17; current host uses GCC 15.2.0;
- The pitlane library is built from the repository into `/root/logbench/build/pitlane/libpitlane.a`, and benchmark binaries link that static library. After changing repository headers or sources, rebuild both the pitlane library and benchmark executables; otherwise interfaces or record layouts may mismatch.

Host: identical to the T2T benchmark — Intel Core Ultra 5 225H, 8 logical CPUs (virtualized topology reports 8 sockets × 1 physical core), NUMA 0, Ubuntu 26.04.1 LTS, Linux `7.0.0-56-generic`, root VM (`CapEff=000001ffffffffff`), THP `never`, 75 hugepages (0 free), 8 MiB `RLIMIT_MEMLOCK`, no cpufreq governor interface. The shared virtualized host has host-scheduler jitter.

## 3. Common workload and event template

All implementations log the same event template:

```text
event=order_accept seq={} sym={} px={} qty={} side={} lat={}
```

| Field | Type | Value |
| --- | --- | --- |
| `seq` | `uint64_t` | increasing sequence |
| `sym` | `const char*` | `"600519"` |
| `px` | `int64_t` | `168800 + (seq & 0xff)` |
| `qty` | `int32_t` | `100` |
| `side` | `int32_t` | `seq & 1` |
| `lat` | `int64_t` | `120 + (seq % 1000)` |

The pitlane adapter uses compile-time `lit("...")` literals; other fields are passed with their native types to hit the compact descriptor fast path. All implementations record the same logical content, but their on-disk encodings (text, binary, or compressed) differ, so throughput output bytes and MB/s reflect each implementation's own format and are not a compression comparison.

## 4. Scenarios

### 4.1 `latency_burst`

- Threads: 1 and 4;
- 2000 bursts per thread, 20 calls per burst, 2 ms gap between bursts;
- The main thread logs 1000 warm-up records and calls `flush()`, then creates producer threads; producers wait for a 100 ms start offset and schedule each burst against an absolute deadline;
- Each burst is timed with serialized `rdtsc` around 20 calls, divided by 20 and the TSC frequency to obtain ns per call;
- Samples from all threads are merged; the harness reports `mean`, `p50`, `p90`, `p99`, `p99.9`, and `max`;
- It also reports `net_mean` and `net_p50` (subtracting the timer baseline / 20) plus `dropped`, `published`, `drained`, and `high_water`.

### 4.2 `latency_single`

- Threads: 1 and 4;
- 20,000 samples per thread with a 100 µs gap;
- The main thread logs 1000 warm-up records and flushes; producers wait for a 100 ms start offset;
- Each sample wraps one call with serialized `rdtsc`; the harness reports raw `mean`, `p50`, `p90`, `p99`, `p99.9`, `max` and net `net_mean`/`net_p50` after subtracting the timer baseline;
- The empty-timer baseline on this host is about 15–22 ns; raw values include that overhead.

### 4.3 `disabled`

- One thread; logger level is `2` (info) and the call level is `3` (debug);
- 1000 debug warm-up calls plus `flush()`;
- 2000 groups of 1000 consecutive debug calls, timed with serialized `rdtsc` and divided by 1000;
- Reports per-group `mean`, `p50`, `p90`, `p99`, `p99.9`, `max`, plus `filtered` and `published`; pitlane keeps real cross-thread filtered-count semantics, so the disabled path still performs the level check and counter update.

### 4.4 `throughput`

- Threads: 1 and 4;
- Each thread logs 1,000,000 records continuously; `os.sync()` runs before each run;
- Producers are pinned to CPUs `0..T-1` and the logger backend thread to CPU `4`; an atomic barrier releases producers together;
- `producer_ms` measures from release until all producers join; `total_ms` extends through the final `flush()`;
- The harness records `getrusage(RUSAGE_SELF)` `cpu_ms`/`cpu_user_ms`/`cpu_sys_ms`, peak `VmHWM` RSS, total output-directory bytes excluding the `.rec` sidecar, and `delivered`/`dropped`/`high_dropped`/`published`/`drained`/`write_errors`;
- `records_per_s = delivered / (total_ms / 1000)`, `mb_per_s = output_bytes / 1024 / 1024 / (total_ms / 1000)`;
- Output goes to the OS page cache without `fsync`; the driver deletes the output directory after each run.

## 5. Timing, statistics, and driver behavior

- Timing: `lfence; rdtsc; lfence` for serialized TSC reads; TSC frequency is calibrated once on pinned CPU 0 after a 20 ms warm-up with a 200 ms sample; the empty timer baseline is the median of 2000 empty measurements;
- Percentiles: linear interpolation over sorted samples (`idx = p × (n - 1)`) at `p = 0.5 / 0.9 / 0.99 / 0.999`; `mean` is arithmetic; multi-thread samples are merged before computing statistics;
- Pinning: the benchmark main thread is pinned to CPU 0; after constructing the logger, existing background threads are pinned to CPU 4; each producer is pinned to CPU `t` (`t = 0..T-1`); the main thread stays idle while producers run;
- Repetition: `run_bench.py` defaults to 3 rounds; the formal baseline uses `--rounds 5`; each metric for each scenario/thread/config is the median across five rounds; `results/results.json` retains raw per-round values and medians;
- Isolation: every sample runs in a separate process; the output directory is removed before and after each run; each process has a 240 s timeout; throughput runs call `os.sync()` first;
- Collection: the benchmark prints one JSON line to stdout; the driver parses the last JSON line, attaches round and wall-clock metadata, and writes `results/summary.md` for the full comparison run;
- Baseline updates: after changing the logging hot path or backend drain policy, rebuild `build/pitlane` and `build/bench`, run the same driver for five rounds, and update this baseline table and the standalone results; do not change a single scenario or cherry-pick rounds.

## 6. Current baseline (2027-01-02, 5-round medians)

pitlane-side results from the formal five-round run (external comparison data from the same run lives in `/root/logbench/results/summary.md`; third-party names and versions are in `REPORT_CN.md`). All scenarios have `dropped=0`.

### 6.1 Latency (ns/call)

| Scenario | Threads | mean | p50 | p90 | p99 | p99.9 | max |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `latency_burst` | 1 | 82.3 | 73.7 | 106.8 | 152.6 | 2,687.3 | 7,200.1 |
| `latency_burst` | 4 | 83.1 | 69.0 | 98.6 | 178.7 | 2,072.9 | 8,728.5 |
| `latency_single` | 1 | 166.0 | 89.0 | 322.9 | 806.8 | 1,379.1 | 118,978.8 |
| `latency_single` | 4 | 174.7 | 141.1 | 251.7 | 549.0 | 8,138.7 | 163,612.4 |
| `disabled` | 1 | 0.689 | 0.652 | — | 0.677 | — | 40.196 |

### 6.2 Throughput (1,000,000 records per thread, page cache)

| Threads | offered | delivered | dropped | total ms | producer ms | CPU ms | RSS KB | output bytes | rec/s | MB/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1,000,000 | 1,000,000 | 0 | 122.9 | 24.4 | 152 | 58,832 | 163,897,802 | 8,137,748.6 | 1,272.0 |
| 4 | 4,000,000 | 4,000,000 | 0 | 468.0 | 53.8 | 693 | 218,556 | 662,257,802 | 8,546,624.6 | 1,349.5 |

### 6.3 Interpretation notes

- Raw latency values include the serialized `rdtsc` baseline; `net_mean`/`net_p50` are also written to the per-round entries in `results.json`;
- `latency_single` tail percentiles are sensitive to shared-host scheduling; compare five-round medians and per-round values in `results.json`;
- Throughput uses fixed-size sharded rings with bounded drops; `delivered=offered` means no drops in that round; output bytes reflect pitlane's text format and are not directly comparable with binary or compressed implementations;
- Disk persistence and recovery-file work are outside the latency measurement span (latency times `log()` itself), while throughput includes background formatting, writes, and `.rec` mapping maintenance.

## 7. Reproduction

Rebuild the pitlane library and benchmark binary in the standalone workspace, then run the formal five rounds:

```bash
cd /root/logbench
cmake --build build/pitlane -j8 --target pitlane
cmake --build build/bench -j8 --target bench_pitlane
python3 run_bench.py --rounds 5
```

For a single scenario, run the binary directly, for example:

```bash
./build/bench/bench_pitlane --scenario latency_burst --threads 4 --bursts 2000 --burst-size 20 --gap-us 2000 --out-dir /root/logbench/out/test
./build/bench/bench_pitlane --scenario latency_single --threads 1 --samples 20000 --gap-us 100 --out-dir /root/logbench/out/test
./build/bench/bench_pitlane --scenario disabled --threads 1 --samples 2000 --batch 1000 --out-dir /root/logbench/out/test
./build/bench/bench_pitlane --scenario throughput --threads 4 --messages 1000000 --out-dir /root/logbench/out/test
```

Notes:

- `ROOT` in `run_bench.py` is fixed to `/root/logbench`; if the standalone workspace moves, update `ROOT` and the pitlane paths in `CMakeLists.txt`;
- `run_bench.py` runs every configured target in `CONFIGS`; `--only` filters targets but overwrites `results/results.json` and `summary.md`, so back up or run the full set when preserving full comparison results;
- Results apply only to the current host, compiler, and build flags; re-measure after changing hosts or compilers rather than mixing environments.
