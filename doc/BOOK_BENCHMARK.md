# pitlane order-book replay and mutation/query benchmark

This document defines the standard performance benchmark for pitlane's L3
order book (`OrderBook`) and market-by-order ingress (`MboFeed`). Every change
to the book, replay path, or feed path must be reproducible from either a real
exchange raw MBO tape or a fixed deterministic event profile, and must measure
both operation families and their mix:

- **mutation**: writes to the book (`add`, `cancel`, `modify`, `trade`).
- **query**: strategy reads (`best`, `depth`, one-pass `metrics`, and
  per-price-queue `level`).

The machine-readable baseline is
[doc/benchmarks/book_baseline.json](benchmarks/book_baseline.json), collected
and compared by `scripts/book_bench.py`. A single purely random event stream
does not represent a real market: real `.mbo` tape replay is the primary mode;
when no tape is available, the versioned, fixed-seed `equity_mbo_v1` profile is
used and its FNV checksums are locked in tests and the baseline.

## 1. Event sources

### 1.1 Real `.mbo` tape (primary)

```bash
./build/pitlane_book_bench --mbo-tape /path/to/session.mbo \
    --tick 1 --instrument 1 --json /tmp/real_book.json
```

- Input is the standard tape written by `MboTapeWriter` and read by
  `MboTapeReader`. It may interleave `SameKind::Mbo` incremental rows with an
  initial `SameKind::Snap` group and later periodic snapshot groups. Non-MBO
  rows and later snapshot groups are skipped (counted in
  `initial_snapshot_rows`) instead of being injected into the incremental
  stream a second time.
- By default the instrument is taken from the first MBO row (`--instrument`
  overrides it). Without `--tick`, the tick is the GCD of all price differences
  (`--tick` overrides it). A price span exceeding the book's 4096-tick window
  is rejected instead of silently clipped.
- `--events N` limits replay to the first N incremental rows; omit it to replay
  the whole tape.
- The deterministic identity for a tape is `stream_checksum` (FNV of the event
  sequence); `state_checksum` is only compared for the synthetic profile, where
  the generator validates the resulting book state. Record a tape baseline with
  `python3 scripts/book_bench.py --mbo-tape /path/to/session.mbo --update-baseline --out doc/benchmarks/book_baseline_real_xxx.json`.
  Subsequent runs on the same tape must match `stream_checksum` with zero
  rejected events.

### 1.2 Fixed event profile `equity_mbo_v1` (deterministic fallback)

`include/pitlane/book/replay_profile.hpp` defines `ReplayProfile` and
`replay_generate`. The profile is fixed, integer-only, and seeded by default
with `0x7069746c616e6531` (ASCII `pitlane1`). Event count, proportions, and gap
distributions are all recorded in the baseline JSON; changing them requires a
new profile name and a new baseline.

Default profile (`events=100000`, weights sum to 100):

| Dimension | Fixed characteristic |
| --- | --- |
| Event type | add 42%, cancel 33%, modify 12%, trade 13% |
| Add side/price/qty | Buy/sell roughly balanced; prices are a random walk around the current mid, with geometric proximity to the touch; `qty` is a piecewise integer distribution in 1..500 (many small, few large) |
| Arrival gaps | burst 25% (5–60 µs), normal (80–400 µs), quiet 5% (300–2500 µs); gaps drive event timestamps so clustering and quiet periods are reproducible rather than uniform Poisson |
| Cancel/modify | About 80% target live orders near the touch; cancel removes the order; modify changes quantity at the same price or reprices without crossing the opposite touch |
| Trade | About 80% pick a near-touch order: 60% full fill (removed), 40% partial fill (residual stays); never self-trades or crosses the book |
| Price/book | `base_px=10000`, `tick=1`; the window stays within bounds via `set_window`/`recenter`; `max_live=1800 < 2048` default order slots; generated spread is never negative and `max_spread_ticks` is recorded |
| Validity/determinism | Each event is validated against a shadow `OrderBook` and must `apply`; `invariant()` is checked at the end; identical seed+events yields identical `stream_checksum` and `final_state_checksum`, locked by unit tests and the baseline |

The generator returns a `ReplaySummary` with add/cancel/modify/trade counts,
bid/ask adds, full/partial trades, burst/quiet gap counts, min/max price, max
spread, final live orders and both-side level counts. The benchmark gate checks
event/mutation mix within ±3 percentage points and rejects degenerate profiles
(missing burst/quiet, full/partial trades, one-sided adds, or zero spread).

## 2. Measured operations

### 2.1 Mutations (writes)

Every replay event is routed by `BookAct` into `OrderBook::apply` and timed
individually with `CycleProbe`:

| Mutation class | Event | Default share |
| --- | --- | ---: |
| `mutation_add` | new order | 42% |
| `mutation_cancel` | cancel | 33% |
| `mutation_modify` | modify (same-price qty or reprice) | 12% |
| `mutation_trade` | trade (full or partial) | 13% |

`include/pitlane/book/orderbook.hpp` adds `BookMetrics` and
`OrderBook::metrics(max_levels, out)`: a single pass over the top N levels
returning best bid/ask price and quantity, per-side depth and level counts,
`spread`, `mid_x2`, `crossed`, and `imbalance_ppm` (bid share of top-N depth in
integer ppm, rounded; extreme quantities fall back to decimal long division to
avoid overflow). `price_index` gets a `tick_size_==1` fast path that removes
the per-event modulo/division. Both directly reduce mutation and query latency
and are covered by the benchmark.

### 2.2 Queries (reads)

By default each mutation is followed by `query_per_mutation=2` queries, giving
an overall mutation:query ratio of 1:2 (33.33% : 66.67%); `--query-per-mutation`
changes it and the actual `mix.mutation_ppm/query_ppm` is emitted. Query classes
and default weights:

| Query class | Call | Weight |
| --- | --- | ---: |
| `query_best` | `OrderBook::best(bid, ask)` | 40% |
| `query_depth` | `OrderBook::depth(side, out, cap)` | 30% |
| `query_metrics` | `OrderBook::metrics(levels, BookMetrics&)` | 20% |
| `query_level` | `OrderBook::qty_at(side, px)` | 10% |

Queries draw side/price/depth from a separate deterministic
`ReplayRng(seed ^ 0xa5a5a5a5a5a5a5a5)` so the query sequence is identical across
runs and hosts. Every query result is mixed into `sink_checksum`, preventing
dead-code elimination and detecting semantic changes. Warmup (default first
5000 events) also executes mutation+query but is excluded from latency and
throughput; because the query RNG is independent, the measured segment sees the
same query-distribution start regardless of warmup length.

## 3. Measurement protocol, output, and gates

- **Build**: default `Release` (with LTO/NATIVE). `PITLANE_BUILD_TESTS=ON`
  builds `pitlane_book_bench` and registers `book_bench` in CTest
  (`--events 20000 --warmup 2000 --quiet`, `RUN_SERIAL TRUE`).
- **Warmup and timing**: warmup prefix is untimed; the measured replay records
  per-mutation and per-query cycles through `CycleProbe`/`MagHist`, converts to
  ns via `CycleScale`, and measures wall-clock duration for events/s and ops/s.
- **Percentiles**: `MagHist`/`LatReport` report `p50/p99/p999/max`; insufficient
  samples or a failed probe calibration fail the run.
- **Self-checks**: `invariant=1`, `rejected=0`, `stream_checksum`,
  `state_checksum` (synthetic only), `sink_checksum`, event/mutation/query mix,
  profile shape, and a synthetic `tape_roundtrip` that writes the stream with
  `MboTapeWriter` to a temporary `.mbo` file and reads it back with
  `MboTapeReader`.
- **Pass gates**:

| Build | mutation_all p99 | query_all p99 | Other |
| --- | ---: | ---: | --- |
| Strict Release (default) | ≤ 1000 ns | ≤ 500 ns | all checks/checksums/mix/profile/invariant/roundtrip pass, rejected=0 |
| `PITLANE_RELAX_LATENCY=ON` / `PITLANE_SANITIZE=ON` / Debug | ≤ 20 ms | ≤ 10 ms | same checks, relaxed ceilings only |

`scripts/book_bench.py` runs 5 independent processes by default (`--quick` = 1),
reports medians of throughput and each operation's p50/p99/p999, and requires
`stream_checksum`/`state_checksum`/`sink_checksum` and counts to be identical
across all runs. When comparing to `doc/benchmarks/book_baseline.json` with
matching protocol parameters it enforces exact checksums/counts/profile
shape, throughput ≥ 0.5× baseline, and `mutation_all`/`query_all` p99 ≤ 2.5×
baseline. A protocol mismatch (e.g. `--events 20000` or another tape) prints
`baseline_skipped (protocol differs...)` explicitly instead of silently passing.

## 4. Current baseline and multi-environment comparison (2027-01-01, Release)

### 4.1 Multi-environment baseline comparison

| Environment / host ID | CPU / virtualization / build | mutation_all p50 / p99 / p999 (ns) | query_all p50 / p99 / p999 (ns) | Throughput ops/s (events/s) | Checksums / self-checks | Result / record |
| --- | --- | --- | --- | ---: | --- | --- |
| Env A: shared VM `ubuntu-260401-dev` ([book_baseline.json](benchmarks/book_baseline.json)) | Intel Core Ultra 5 225H, 8 logical CPUs, shared VM; Ubuntu 26.04.1 / 7.0.0-56-generic; GCC 15.2.0 Release | 28 / 65 / 225 | 30 / 69 / 112 | 16.49M (5.50M) | stream `9459817545103707044` / state `17543242415986953524` / sink `1793356679420571484`; invariant/rejected=0/tape roundtrip pass | Passes strict gates; baseline JSON recorded at commit `a7b5ea3` (dirty-tree snapshot) |
| Env B: local `zhangzhixuan2004` ([book_baseline_zhangzhixuan2004.json](benchmarks/book_baseline_zhangzhixuan2004.json)) | Intel Xeon E5-2667 v2, 32 logical / 16 physical cores, 2 sockets / 2 NUMA nodes, Docker container; Ubuntu 20.04.6 / 5.4.0-216-generic; GCC 9.4.0 Release, `RELAX_LATENCY=ON` | 27 / 53 / 77 | 31 / 106 / 116 | 13.86M (4.62M) | all three checksums identical; invariant=true, rejected=0, tape_roundtrip=true | Passes strict gates; default comparison against the shared-VM baseline reports `compared=true, ok=true`; commit `67dc346` |

### 4.2 Environment A: shared VM (`book_baseline.json`)

- Host: Ubuntu 26.04.1 LTS, kernel `7.0.0-56-generic` x86_64, Intel Core
  Ultra 5 225H, 8 logical CPUs (shared VM, unpinned), no cpufreq governor
  interface, THP `never`; GCC 15.2.0 `Release`, `LTO=ON`, `NATIVE=ON`,
  `RELAX=OFF`, `SANITIZE=OFF`.
- Command: `python3 scripts/book_bench.py --update-baseline --events 100000 --warmup 5000 --runs 5`.
- Protocol: `equity_mbo_v1`, seed `8100133413642462513`, 100000 mutation
  events + 200000 queries (1:2), warmup 5000.
- Checksums: `stream_checksum=9459817545103707044`,
  `state_checksum=17543242415986953524`,
  `sink_checksum=1793356679420571484`.
- Profile shape: add 42025 / modify 11972 / cancel 33076 / trade 12927; full
  trades 7702 / partial 5225; burst gaps 25097 / quiet 5043; bid adds 20879 /
  ask adds 21146; `max_spread_ticks=10`; final live 1247, bid/ask levels 20/44.

| Operation | n | p50 ns | p99 ns | p999 ns |
| --- | ---: | ---: | ---: | ---: |
| `mutation_add` | 42025 | 24 | 56 | 225 |
| `mutation_modify` | 11972 | 32 | 78 | 242 |
| `mutation_cancel` | 33076 | 30 | 69 | 225 |
| `mutation_trade` | 12927 | 32 | 78 | 242 |
| `query_best` | 80003 | 22 | 32 | 48 |
| `query_depth` | 60027 | 43 | 78 | 113 |
| `query_metrics` | 39980 | 56 | 87 | 139 |
| `query_level` | 19989 | 22 | 32 | 56 |
| `mutation_all` | 100000 | 28 | 65 | 225 |
| `query_all` | 199999 | 30 | 69 | 112 |

Median throughput across 5 independent processes: ~16.49M ops/s, 5.50M
events/s (100000 mutations + 200000 queries in ~18.2 ms). `max_ns` reflects
shared-host preemption only (isolated samples reach 10–145 µs); gates use p99
and do not rely on isolated spikes.

`pitlane_trading_bench`'s `feed_apply` now reuses the same profile: `time_feed()`
no longer loops over synthetic add/cancel pairs, but streams `equity_mbo_v1`
through `MboFeed::apply` (256 warmup events, 200000 burst events, then 2000
probe samples) and prints `profile=equity_mbo_v1 events=212000 stream_fnv=...`,
so ingress stress testing shares the same fixed event pattern as the book
benchmark.

### 4.3 Environment B: local `zhangzhixuan2004` (`book_baseline_zhangzhixuan2004.json`)

- Host: Ubuntu 20.04.6 LTS, kernel `5.4.0-216-generic` x86_64, non-privileged
  Docker container (`CapEff=0`, shared 16-physical-core / 32-thread dual-NUMA
  host); Intel Xeon E5-2667 v2 @ 3.30 GHz (SSE4.2 + AVX), 32 logical CPUs,
  2 sockets × 8 physical cores, NUMA 0-1; governor `powersave`, THP `madvise`,
  0 explicit hugepages, 64 KiB `RLIMIT_MEMLOCK`.
- Build: `Release`, GCC 9.4.0, `build-perf`, `PITLANE_RELAX_LATENCY=ON`,
  `LTO=ON`, `NATIVE=ON`, `SANITIZE=OFF`; measured latencies also pass the
  strict Release gates (mutation_all p99 53 ns ≤ 1000 ns, query_all p99 106 ns
  ≤ 500 ns).
- Command and protocol: `python3 scripts/book_bench.py --build build-perf --runs 5
  --events 100000 --warmup 5000 --out doc/benchmarks/book_baseline_zhangzhixuan2004.json`;
  `equity_mbo_v1`, seed `8100133413642462513`, 100000 mutations + 200000
  queries, warmup 5000; checksums, counts and profile shape match the shared VM
  exactly.
- Throughput: 5-run median 13.86M ops/s, 4.62M events/s (~21.65 ms per run).
- Comparison with the shared-VM baseline: the script's default comparison logic
  is unchanged; this run reports `baseline_check.compared=true, ok=true` with no
  checksum/counts/profile_shape/throughput/p99 differences. The new record is
  stored separately as `book_baseline_zhangzhixuan2004.json`; the original
  `book_baseline.json` remains the shared-VM baseline.

| Operation | n | p50 ns | p99 ns | p999 ns |
| --- | ---: | ---: | ---: | ---: |
| `mutation_add` | 42025 | 22 | 39 | 53 |
| `mutation_modify` | 11972 | 31 | 63 | 87 |
| `mutation_cancel` | 33076 | 29 | 48 | 72 |
| `mutation_trade` | 12927 | 31 | 53 | 77 |
| `query_best` | 80004 | 18 | 22 | 24 |
| `query_depth` | 60027 | 58 | 87 | 106 |
| `query_metrics` | 39980 | 73 | 106 | 135 |
| `query_level` | 19989 | 18 | 24 | 31 |
| `mutation_all` | 100000 | 27 | 53 | 77 |
| `query_all` | 200000 | 31 | 106 | 116 |

In the same `build-perf` tree, `pitlane_trading_bench` (`feed_apply` on the
fixed `equity_mbo_v1` stream) reports `rate=3.75M/s`,
`feed_apply_lat_ns p50=252 p99=291 max=13170`,
`stream_fnv=17979016655203823984`, consistent with `pitlane_perf`
(`3.69M/s`, `p50=252 p99=272`).

## 5. Reproduce and update the baseline

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target pitlane_book_bench
python3 scripts/book_bench.py --build build --runs 5 \
    --out /tmp/book_run.json --markdown /tmp/book_run.md
python3 scripts/book_bench.py --build build --quick   # smoke
```

Re-record the baseline only after an intentional profile/host/build change:

```bash
python3 scripts/book_bench.py --build build --runs 5 --update-baseline
```

A regression exits non-zero and prints the exact checksum, counts,
throughput, or p99 error. Append a row to the history table below whenever
`doc/benchmarks/book_baseline.json` is updated.

## 6. History

| Date | Change | Notes |
| --- | --- | --- |
| 2026-12-31 | Initial standard: `equity_mbo_v1` fixed profile + real `.mbo` tape replay + mutation/query mixed benchmark + `BookMetrics::metrics`/tick=1 fast path + `pitlane_trading_bench` feed replay | 100k events / 200k queries, 5-run median p99: mutation_all 53 ns, query_all 106 ns, strict gates pass |
| 2027-01-01 | Host re-measurement (Intel Core Ultra 5 225H 8 vCPU, GCC 15.2.0, `equity_mbo_v1` 100k events / 200k queries, 5-run median) | mutation_all p50 28 / p99 65 / p999 225 ns, query_all p50 30 / p99 69 / p999 112 ns, throughput ~16.49M ops/s; `book_baseline.json` updated to this host |
| 2027-01-01 | Second-environment measurement (`zhangzhixuan2004`, Intel Xeon E5-2667 v2 32 logical CPUs in a Docker container, GCC 9.4.0, `equity_mbo_v1` 100k events / 200k queries, 5-run median) | mutation_all p50 27 / p99 53 / p999 77 ns, query_all p50 31 / p99 106 / p999 116 ns, throughput ~13.86M ops/s; checksums match the shared VM and the default baseline comparison passes; local record stored separately as `book_baseline_zhangzhixuan2004.json` |
