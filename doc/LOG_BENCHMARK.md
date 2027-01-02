# pitlane Logging Benchmark (LOG_BENCHMARK)

This document describes the performance benchmark for the pitlane logging module (`WireLog`): the pitlane implementation and its design trade-offs, comparisons against external logging libraries, the shared test mechanism, scenario definitions, statistics, and baseline data. The benchmark runs in a standalone project and uses the same workload, host, and driver script to compare pitlane, Quill, Binlog, and BqLog.

## 1. Target module and comparison scope

### 1.1 pitlane `WireLog` design

`WireLog` is the asynchronous logging module used by pitlane's trading system. It aims to do as little work as possible on the low-latency trading path while keeping crash recovery, priority lanes, rotation, and runtime metrics:

- Thread mode (`WireLog::kThread`) uses 16 normal shards + 1 high-priority shard + 1 shared overflow shard, 52 MiB per shard;
- Normal shards use a 24-byte compact descriptor header plus up to 512 bytes of payload (8-byte aligned, never straddling a shard boundary); descriptors and literals persist in the `.rec` version 7 sidecar; high-priority and overflow shards keep `PackedLine` with CRC32C;
- The hot path `log()` reads `rdtsc` once and stores raw TSC cycles without formatting, heap allocation, or locking; the fast path updates an independent cache-line notification position every 32 records; the backend thread spins briefly, polls in 50 µs sleeps, and rescans shard tails every 1 ms;
- The constructor pre-populates the first four pages of each normal shard with `pwrite`; the backend prefaults ahead in 128 KiB chunks for small drains;
- The normal fast path defers CRC32C calculation and write-back to backend drain, while warn/error and overflow shards compute it before enqueue; raw TSC records are converted to nanoseconds by the backend;
- Shard rings are fixed-size and drop records under a bounded policy when full, so memory does not grow with write volume as with an unbounded queue.

### 1.2 Comparison targets and configurations

| Implementation | Form and configuration | What is compared |
| --- | --- | --- |
| pitlane `WireLog` | Thread mode, 16 normal + 1 high-priority + 1 overflow shard, compact descriptors + `.rec` v7, recovery on, stderr mirroring and size rotation off | Hot-path latency, disabled-level cost, sustained throughput, and backend drain |
| Quill | Header-only asynchronous logger, TSC clock, FileSink, backend busy-spin, default `UnboundedBlocking` queue | Primary comparison: call latency, throughput, and memory under the same `order_accept` template |
| Binlog | `Session` + per-thread writer queue, system clock and TSC configurations, binary output | Latency and throughput of a binary logging form |
| BqLog | Fast path + fixed buffer, text and compressed appenders | Latency, throughput, and memory of text/compressed output forms |

The benchmark covers four scenarios (`latency_burst`, `latency_single`, `disabled`, `throughput`), 1/4 threads, latency percentiles (`mean`/`p50`/`p90`/`p99`/`p99.9`/`max`), throughput (`producer_ms`, `total_ms`, `rec/s`, `MB/s`), CPU time, peak RSS, output bytes, and drop counts.

### 1.3 Summary of results

- **Comparison with Quill (primary, same-run five-round medians)**: burst hot-path latency is essentially on par. For `latency_burst` 1T, pitlane mean/p50/p99 is 82.3/73.7/152.6 ns versus Quill 87.5/74.9/184.7 ns; at 4T, pitlane is 83.1/69.0/178.7 ns versus Quill 81.8/67.8/184.2 ns. For sparse single calls pitlane remains higher: `latency_single` 1T mean/p50 is 166.0/89.0 ns versus Quill 162.3/84.6 ns; at 4T it is 174.7/141.1 ns versus 175.9/134.0 ns. Quill is slightly lower on the disabled path (mean 0.632 ns versus pitlane 0.689 ns).
- **Throughput and memory**: pitlane text-output throughput is higher than Quill. At 1T, `throughput` is 8.14M records/s (total 122.9 ms, producer 24.4 ms, RSS 58,832 KB) versus Quill 6.38M records/s (156.9 ms, 58.5 ms, 61,640 KB); at 4T, pitlane is 8.55M records/s (468.0 ms, 53.8 ms, RSS 218,556 KB) versus Quill 6.38M records/s (627.4 ms, 63.2 ms, RSS 281,660 KB). Quill uses an unbounded blocking queue and has higher RSS at 4T; pitlane uses fixed shards with bounded drops and a fixed memory ceiling.
- **Comparison with Binlog / BqLog**: in the earlier three-round full comparison, Binlog had the highest binary-output throughput (TSC configuration about 22.7M records/s at 1T and 34.4M records/s at 4T), while BqLog compressed mode reached about 25.0M/30.7M records/s with about 6 MB RSS. Both had higher hot-path latency than pitlane and Quill (in that run, `latency_burst` p50 was 121–154 ns for Binlog and 100–118 ns for BqLog, versus 67–78 ns for pitlane and 68–72 ns for Quill). pitlane's text throughput is above Quill and BqLog text mode while retaining recovery mapping, CRC32C, a high-priority lane, and shared-memory integration.

## 2. Target and build configuration

- Target: `pitlane::WireLog` in thread mode (`WireLog::kThread`), with 16 normal shards + 1 high-priority shard + 1 shared overflow shard, 52 MiB per shard;
- Record format: normal shards use a 24-byte compact descriptor header plus up to 512 bytes of payload (8-byte aligned, never straddling a shard boundary); descriptors and literals persist in the `.rec` version 7 sidecar; high-priority and overflow shards keep `PackedLine` with CRC32C;
- Hot path: `log()` reads `rdtsc` once and stores raw TSC cycles without formatting, heap allocation, or locking; the fast path updates an independent cache-line notification position every 32 records; the backend thread spins briefly, polls in 50 µs sleeps, and rescans shard tails every 1 ms;
- Page warm-up: the constructor pre-populates the first four pages of each normal shard with `pwrite`; the backend prefaults ahead in 128 KiB chunks for small drains;
- Benchmark environment: `PITLANE_LOG_STDERR=0`, `PITLANE_LOG_MAX_BYTES=0`; recovery stays enabled; stderr mirroring and size rotation are disabled to avoid extra writes outside the output directory;
- Benchmark compiler flags: `-O3 -DNDEBUG -march=native -pthread -Wall -Wextra -Wno-unused-parameter`, C++17; the benchmark build uses GCC 15.2.0;
- The pitlane library is built from repository sources as a static library with the same flags, and benchmark binaries link that static library. After changing repository headers or sources, rebuild both the pitlane library and benchmark executables; otherwise interfaces or record layouts may mismatch.

Host: Intel Core Ultra 5 225H, 8 logical CPUs (virtualized topology reports 8 sockets × 1 physical core), NUMA 0, Ubuntu 26.04.1 LTS, Linux `7.0.0-56-generic`, root VM (`CapEff=000001ffffffffff`), THP `never`, 75 hugepages (0 free), 8 MiB `RLIMIT_MEMLOCK`, no cpufreq governor interface. The shared virtualized host has host-scheduler jitter.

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
- The empty-timer baseline on the test host is about 15–22 ns; raw values include that overhead.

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
- Repetition: the benchmark driver defaults to 3 rounds and the formal baseline runs 5 rounds; each metric for each scenario/thread/config is the median across five rounds, with per-round raw values retained;
- Isolation: every sample runs in a separate process; the output directory is removed before and after each run; each process has a 240 s timeout; throughput runs call `os.sync()` first;
- Collection: the benchmark prints one JSON line to stdout; the driver parses the last JSON line, attaches round and wall-clock metadata, and summarizes per-round values and medians;
- Baseline updates: after changing the logging hot path or backend drain policy, rebuild the pitlane static library and benchmark binaries with the same flags, run the same driver for five rounds, and update this baseline table and the standalone benchmark results; do not change a single scenario or cherry-pick rounds.

## 6. Current baseline (2027-01-02, 5-round medians)

The tables below give the pitlane-side results from the formal five-round run and the same-run Quill comparison; all scenarios have `dropped=0`. Binlog and BqLog data come from the earlier three-round full comparison and are summarized separately in section 6.3; they are not mixed with the five-round run.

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

### 6.3 Comparison with Quill (same-run five-round medians)

| Metric | pitlane `WireLog` | Quill |
| --- | --- | --- |
| `latency_burst` 1T mean / p50 / p99 (ns) | 82.3 / 73.7 / 152.6 | 87.5 / 74.9 / 184.7 |
| `latency_burst` 4T mean / p50 / p99 (ns) | 83.1 / 69.0 / 178.7 | 81.8 / 67.8 / 184.2 |
| `latency_single` 1T mean / p50 / p99 (ns) | 166.0 / 89.0 / 806.8 | 162.3 / 84.6 / 750.3 |
| `latency_single` 4T mean / p50 / p99 (ns) | 174.7 / 141.1 / 549.0 | 175.9 / 134.0 / 570.8 |
| `disabled` mean / p50 / p99 (ns) | 0.689 / 0.652 / 0.677 | 0.632 / 0.611 / 0.646 |
| `throughput` 1T total / producer (ms) | 122.9 / 24.4 | 156.9 / 58.5 |
| `throughput` 1T rec/s / RSS (KB) | 8.14M / 58,832 | 6.38M / 61,640 |
| `throughput` 4T total / producer (ms) | 468.0 / 53.8 | 627.4 / 63.2 |
| `throughput` 4T rec/s / RSS (KB) | 8.55M / 218,556 | 6.38M / 281,660 |

Binlog / BqLog from the earlier three-round comparison:

- Binlog (binary output) had the highest throughput: TSC configuration about 22.7M records/s at 1T and 34.4M records/s at 4T; `latency_burst` p50 was about 121–154 ns, higher than pitlane and Quill;
- BqLog compressed mode reached about 25.0M/30.7M records/s with about 6 MB RSS; text mode was about 6.1M/6.4M records/s; `latency_burst` p50 was about 100–118 ns;
- In text-output form, pitlane's throughput is above Quill and BqLog text mode while retaining recovery mapping, CRC32C, a high-priority lane, rotation, and runtime metrics.

### 6.4 Interpretation notes

- Raw latency values include the serialized `rdtsc` baseline; `net_mean`/`net_p50` are also written to per-round records;
- `latency_single` tail percentiles are sensitive to shared-host scheduling; compare five-round medians and per-round values;
- Throughput uses fixed-size sharded rings with bounded drops; `delivered=offered` means no drops in that round; output bytes reflect pitlane's text format and are not directly comparable with binary or compressed implementations;
- Disk persistence and recovery-file work are outside the latency measurement span (latency times `log()` itself), while throughput includes background formatting, writes, and `.rec` mapping maintenance;
- Queue policies differ: Quill uses an unbounded blocking queue, while pitlane uses fixed shards with bounded drops; throughput and RSS differences should be read with that in mind.
