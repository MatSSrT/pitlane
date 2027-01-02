# pitlane tickcol: columnar market-data layer

This document describes the `tickcol` columnar market-data layer: design,
storage format, operators, raw quote ingestion, trading research integration and
performance baseline. It targets **single-node, tick-year embedded workloads
with an integer fixed-point hot path, read-mostly append and explicit failure
semantics**.

The module is optional via `PITLANE_ENABLE_TICKCOL` (default ON) and the
`pitlane_tickcol` interface target: core `pitlane` does not depend on
zstd/dlopen or float tensors, and turning the switch off omits its build and
tests. `pitlane-trading` links the built-in tickcol adapter into the trading
console by default (`PITLANE_TRADING_TICKCOL=ON` with `pitlane_tickcol`
present); the console operates either the built-in backend or an external
tickcol-like project through one adapter contract, while keeping the
`tickcol_research.hpp` research bridge. With the built-in module disabled, an
external adapter still uses the same console pages and API.

## 1. Proposal coverage

| Capability | Existing infrastructure | tickcol implementation | Scope and boundaries |
| --- | --- | --- | --- |
| Per market/instrument/frequency files, columnar binary, append, block compression | `study/block_tape.hpp` (`/PLTAPE01`, 8 int64 columns, uncompressed, commit records); `study/parquet.hpp` (optional Parquet/Snappy interop) | `tickcol/store.hpp`: self-describing schema (up to 32 int64 columns), fixed 1024-row blocks, per-column zstd blocks, commit versions, validated append reopen, column projection, time-range block skipping, fail-closed truncation/corruption; `tickcol_store_path(root, market, instrument, freq)` fixes `root/market/instrument/freq.tkc` partition layout; block-prefix scan in one pread, cached whole-payload read when projected columns cover at least half the payload, reusable decode buffers and one-pwrite block flush | zstd is loaded dynamically from `libzstd.so.1`; a zstd file opened without the runtime fails explicitly instead of silently writing uncompressed data; payload FNV is checked on read so corrupted bytes fail closed, and append rejects timestamp regression |
| Loaded into memory as native uncompressed columns, aligned for SIMD | `OrderBook`/`BlockTape` fixed layouts; `util/simd.hpp` i64 helpers | `tickcol/columnar.hpp`: 64-byte aligned `TickBuffer`/`TickFrame`/zero-copy `TickFrameView`; `tickcol/ops.hpp`: `tickcol_slice_bounds`, `tickcol_bars`, `tickcol_sma`, `tickcol_ema`, `tickcol_quote_stats` operate on contiguous columns with inlined loops and reusable output buffers so `-O3 -march=native` can vectorize them | Kernels are integer-domain (price/qty/timestamp/integer EMA); float appears only at the AI tensor border |
| Operators pushed into the library, mixed read/write | `BookMetrics::metrics` one-pass query (`book/orderbook.hpp`); T2T/book benchmarks | `tickcol/engine.hpp`: preallocated aligned columns, single writer publishes rows with release, readers acquire a stable prefix and take zero-copy slices; `tickcol/ops.hpp` slice aggregation/OHLCV, SMA/EMA, spread/mid/imbalance; `tickcol_bench` mixed workload defaults to 1 write : 2 queries | Appends are tick appends; `append_decoded` lets raw decoders write directly into column slots; no SQL/query DSL |
| Staged GPU/GDRCopy and standardized feature tensors | No GPU dependency | `tickcol/tensor.hpp`: `TickFeatureBuilder`/`TickTensor` feature operators (raw, spread, mid, imbalance, return ppm, SMA, EMA) emit a 64-byte-aligned row-major float32 tensor and `write_npy` writes NumPy v1.0 `.npy` directly loadable by NumPy/PyTorch/JAX; `TickTensor::allocate` reuses its buffer and `tickcol_build_features` accepts a caller-provided 64-byte-aligned `scratch/scratch_rows` column so repeated queries avoid temporary allocation | Current implementation covers CPU kernels and a contiguous tensor layout usable as pinned/GDRCopy input; CUDA/GDRCopy runtime support requires a GPU environment and is provided by a separate optional target |
| In-library multi-market raw protocol transcode, strict original timestamp replay, zero-copy into compute | `MboTape` raw `.mbo` replay; `pitlane-trading/adapters/ctp` and `xtp` decode vendor SDK frames into neutral `RawFrame`/`DepthSnap` at the boundary | `tickcol/raw_ingest.hpp`: `TickRawQuoteWriter/Reader` with neutral wire layouts `I64x8` and `I32x6`; the raw file is mmap'd and each frame is transcoded directly into engine column slots via `append_decoded` (no intermediate row array); original `exchange_us` must be non-decreasing or the pump fails without publishing the offending row and keeps the published prefix; `TickRawDecoder`/`TickRawDecoderTable` register custom venue layouts, `TickRawQuoteWriter::open_custom/append_raw` write custom frames and `TickRawQuoteReader::open(path,&table)` decodes them; tests cover both built-in layouts and a custom 16-byte layout decoding to expected canonical rows/checksums | CTP/XTP SDK field mapping remains in `pitlane-trading/adapters` because it depends on vendor SDKs; other venues register their own `TickRawDecoder` at that boundary |
| Full replicas, incremental transaction log, microsecond async/semi-sync replication, replicas serve reads | `net/replicate.hpp` `ReplicaLog` (fixed-capacity log, quorum commit, apply); `cluster/raft.hpp`, `cluster/wal.hpp`, `desk/wal.hpp` | `tickcol/replica.hpp`: `TickReplicaSet` drives one row/transaction (`TickReplicaRow`) through `ReplicaLog`; `Async` commits with quorum=1, `SemiSync` waits for follower match quorum=2; followers apply the same rows and serve identical `tickcol_bars` queries (unit-tested leader/follower checksums and query output) | Covers engine-level transaction semantics and in-process replica verification; cross-host transport, semi-sync ack timing and durable WAL reuse the existing net/cluster layers and need a dedicated network baseline |
| Standardized validation: real/fixed event pattern, no pure random, mixed load, noise control, reproducible | Fixed `equity_mbo_v1` profiles and gates in `pitlane_t2t_bench`/`pitlane_book_bench`; `scripts/book_bench.py`; `host/affinity.hpp` and host tuning docs | `pitlane_tickcol_bench`: defaults to quotes projected from the fixed `equity_mbo_v1` MBO replay (same price/arrival/trade pattern, not pure random), supports `--raw-file` replay; measures mixed read/write, zstd store write/read/projection/range, zero-copy raw transcode; `--pin-cpu` process pinning; reports p50/p99/p999/max, throughput, compression and deterministic checksums; `scripts/tickcol_bench.py` records/compares `doc/benchmarks/tickcol_baseline.json` | The repository baseline covers its own fixed protocol; protocol and measurements are in 5.1/5.2 |

### 1.1 Optional module boundary and pitlane-trading integration

- Root `CMakeLists.txt` defines `PITLANE_ENABLE_TICKCOL` (default ON) and the
  `pitlane_tickcol` INTERFACE target (inherits `Threads` and `${CMAKE_DL_LIBS}`);
  core `pitlane` no longer links `dl`. With the switch off, `pitlane_test_tickcol`,
  `pitlane_tickcol_bench` and `pitlane_test_tickcol_shared` are not registered while the
  core library and trading console still build; CI has a dedicated `tickcol_off`
  job verifying `-DPITLANE_ENABLE_TICKCOL=OFF`.
- `pitlane-trading/CMakeLists.txt` defines `PITLANE_TRADING_TICKCOL` (default ON):
  when `TARGET pitlane_tickcol` exists it links `pitlane_tickcol` into
  `pitlane_trading_core`, defines `PITLANE_TRADING_HAS_TICKCOL=1`, ships the
  built-in tickcol adapter in the `pitlane_trading` executable and also registers
  `trading_tickcol_research`. With `-DPITLANE_ENABLE_TICKCOL=OFF` or
  `-DPITLANE_TRADING_TICKCOL=OFF` the built-in implementation is omitted, but
  external adapters still work through the console.
- `pitlane-trading/tickcol_research.hpp` provides `tickcol_quote_from_depth_snap`,
  `tickcol_quote_from_raw_frame` and `TickResearchPipeline`: converts
  `DepthSnap`/`RawFrame` into canonical quote rows, validates monotonic
  timestamps/capacity/book sanity, appends once to `TickEngine` and optionally
  mirrors to the `.tkc` store, then serves bars/quote stats/feature tensors and
  `.npy` output. `pitlane-trading/tests/tickcol_research_check.cpp` covers engine/store checksum
  equality, range/projection, append version immutability, tensors, raw frames,
  invalid books, timestamp regression and capacity.

### 1.2 Console integration and pluggable adapters

- The public adapter contract lives in `include/pitlane/tickcol/adapter.hpp`
  (namespace `pitlane::tickcol`) and defines `Adapter`, `AdapterInfo`,
  `Partition`, `BarRequest`/`Bar`, `QuoteStatsRequest`/`QuoteStat`,
  `FeatureRequest`/`FeatureResult`, `ImportRequest`/`ImportResult` and capability
  bits `kCapCatalog`/`kCapBars`/`kCapQuoteStats`/`kCapFeatures`/`kCapImport`/
  `kCapPinnedRead`. An external project implements `Adapter` and exports the
  three C symbols `pl_tickcol_adapter_abi`, `pl_tickcol_adapter_create` and
  `pl_tickcol_adapter_destroy`; building a shared library with a compatible C++17
  ABI is enough for the console to load it. See
  `pitlane-trading/tests/mock_tickcol_adapter.cpp` for a complete example.
- Console-side code lives in `pitlane-trading/ops/tickcol_ops.hpp` (adapter
  loading and live replacement, config persistence, backend-neutral catalog
  snapshots and `.npy` export) and
  `pitlane-trading/ops/tickcol_builtin_adapter.hpp` (the built-in adapter over
  `tickcol_catalog_build`, `TickStoreReader/Writer`, `tickcol_bars`,
  `tickcol_quote_stats` and `tickcol_build_features`).
- `tickcol.conf` lives next to `ops.conf` and accepts `adapter` (`builtin` or a
  shared-library path), `root` (data root or external adapter DSN), `options`
  (passed through to the adapter) and `catalog` (snapshot file path). Defaults are
  `<ops.conf dir>/tickcol` for `root` and `<work_dir>/tickcol_snapshot.tsv` for
  `catalog` (or `<ops.conf dir>/tickcol_snapshot.tsv` when `work_dir` is empty).
  `POST /api/tickcol/config` atomically writes the config and reloads the adapter;
  a failed load or validation keeps the previous adapter active.
- The console Data page adds a "Columnar tick data & adapters" panel: adapter
  status/capabilities, config editing, catalog scan, snapshot build/verify/diff,
  quote CSV import, bar/quote-stat queries, feature preview and `.npy` export.
  External adapters declare supported methods through capability bits; when
  `kCapImport` or `kCapFeatures` is absent the console disables those buttons and
  returns an explicit error.
- The backend-neutral snapshot file records adapter id, root, creation time and
  per-partition market/instrument/frequency/version/blocks/columns/rows/bytes/
  time range/digest/schema/locator with a whole-file FNV checksum; loading,
  verification and diffing fail closed, and verification rejects a snapshot whose
  recorded backend id differs from the active adapter. Diff reports exact-state
  added, removed and changed partitions.
- The unified console (`multisys`) keeps its data-source system selector:
  `/api/tickcol/*` GET and POST requests route to the currently selected data
  source system, switching systems refreshes adapter status and catalog, and each
  system uses its own `tickcol.conf`, data root, snapshot and external adapter
  path, all resolved on that system's host and never merged across systems.
  Remote systems reached through `/api/remote/<id>/api/tickcol/*` mirror the
  local route permissions (GET requires market permission, POST requires gateway
  permission). Standalone and embedded modes call the local system API directly,
  with identical pages and interactions; bilingual labels, permission-based
  button disabling and capability-based disabling follow the same frontend
  logic.
- Read-only console endpoints require `kPermMarket`; config changes, import,
  snapshot build and feature export require `kPermGateway`. All operations run on
  the console cold path and never enter the trading hot path.

## 2. Storage format and in-memory layout

### 2.1 Partitioned columnar file (`tickcol/store.hpp`)

- Path convention: `<root>/<market>/<instrument>/<freq>.tkc` via `tickcol_store_path`
  (rejects path separators/whitespace).
- 2048-byte header: magic `PLTKC001`, version, 1024 block rows, ncols/schema
  (24-byte name + type, up to 32 int64 columns), codec `None=0/Zstd=1`, level.
- Block: 64-byte header (`PLTKCBLK`, seq, rows, first/last ts, payload bytes,
  ncols, codec) + 32 x 16-byte column metas (compressed/raw lengths, FNV of
  compressed payload) + concatenated payload. Each column is an independent
  zstd block, so reading one column only preads that column's bytes.
- Commit: 64-byte `PLTKCCMT` record (version, cumulative blocks/rows, end
  offset, first/last ts, record hash). Blocks become visible only after commit;
  open scans and validates everything and fails on uncommitted tail,
  truncation or hash mismatch.
- Append: `TickStoreOptions{append=true}` reopens existing data after validating
  schema/codec, resumes at the end of the last commit and writes new blocks and
  versions; old versions stay immutable (tested: v1 checksum unchanged after v2
  append).
- Read: `TickStoreReader::read_all/read_range` supports inclusive time range and
  column projection, skips blocks by first/last timestamp, binary-searches the
  decoded timestamp column, decodes only projected columns, and exposes
  `blocks_read()/columns_read()`. Open scans a block header+column metadata
  prefix in one pread; range decode reads the whole compressed payload in one
  pread when projected columns (including timestamp) cover at least half the
  payload, otherwise preads per column, reusing `payload_buf_`/`col_buf_` across
  blocks and calls. Every column decode verifies the compressed payload FNV, so
  tampered payload bytes fail closed at read time; append after reopen rejects
  timestamps earlier than the last committed row.

### 2.2 Memory and operators (`tickcol/columnar.hpp`, `tickcol/ops.hpp`, `tickcol/engine.hpp`)

- `TickFrame` allocates each `TickBuffer` with `posix_memalign(64)`; `init` reuses
  column buffers when the schema is unchanged, and `TickTensor::allocate` reuses
  tensor storage across calls. `tickcol_build_features(..., scratch, scratch_rows)`
  reuses a caller-provided 64-byte-aligned float scratch column (tested against
  the internal-buffer result across repeated builds).
- `TickEngine` preallocates capacity; `published_` is released after writes and
  acquired by readers, who take zero-copy `TickFrameView` slices.
  `append_decoded` lets raw decoders fill slot columns before publishing.
- Operators: `tickcol_bars` (OHLCV + notional, explicit overflow checks),
  `tickcol_sma`/`tickcol_ema` (integer fixed-point, fail-closed overflow, output reuse),
  `tickcol_quote_stats` (one pass producing spread, mid_x2, imbalance ppm with the
  same overflow-safe rounding as the order-book metrics).

### 2.3 Dataset snapshots and catalog (`tickcol/catalog.hpp`)

- `tickcol_catalog_build` scans `<root>/<market>/<instrument>/<freq>.tkc` and records
  each partition's schema digest, committed version, committed prefix bytes and FNV
  digest, `commit_bytes`, first/last timestamps and rows. Partitions are sorted by key
  and hashed into a deterministic content digest; the result is an immutable
  `TickDatasetManifest` (`dataset_id` is the 16-hex content fingerprint and an optional
  `parent_id` carries release lineage).
- `tickcol_catalog_save/load` persist a text manifest with a whole-file FNV checksum and
  atomic replacement (temp file + fsync + rename); truncation, checksum mismatch,
  malformed rows or a `parts` count mismatch fail closed.
- `tickcol_catalog_verify` checks partition presence, prefix length/digest, schema and
  the pinned version row count. Later appends only extend the file tail, so older
  snapshots remain verifiable against their committed prefix. `tickcol_catalog_diff(prev,
  cur)` reports added/removed/changed partitions, row delta and the change mask
  (`Rows/Range/Digest/Schema`).
- `tickcol_catalog_select` filters partitions overlapping an optional market/instrument/
  frequency and inclusive time range; `tickcol_catalog_read` reads through
  `TickStoreReader::read_range(version, ...)` at the snapshot's pinned version, so a
  grown file still answers with the snapshot rows and projection (snapshot isolation).
  `TickStoreReader::committed_bytes()` exposes the end offset of the last committed
  version at open time for recording the prefix boundary.

## 3. Feature tensors and the AI/GPU boundary

`TickFeatureBuilder` combines `Raw / Spread / Mid / Imbalance / ReturnPpm / Sma /
Ema`; `tickcol_build_features` converts columnar integer ticks into a `TickTensor`
(float32, row-major, 64-byte aligned, named features). Warmup rows are quiet
NaN, not misleading zeros; invalid columns and non-positive periods fail at
build time, and integer indicator arithmetic fails closed on overflow. Feature
builds accept an optional `scratch/scratch_rows` temporary column; the benchmark
and trading pipeline both preallocate it. `write_npy` emits standard NumPy
v1.0 `.npy` for direct NumPy/PyTorch/JAX loading.

Staged GPU/GDRCopy plan (not implemented here):
1. register the contiguous `TickTensor` as pinned memory and expose device
   pointers through GDRCopy;
2. run batched factors/features on columns with the same operator semantics and
   compare checksums against CPU;
3. evolve to in-kernel compute/streaming while keeping CPU/GPU parity as the
   gate.

## 4. Replication and raw ingest semantics

- `TickReplicaSet` (`tickcol/replica.hpp`) uses each row write as one incremental
  transaction in `ReplicaLog<TickReplicaRow, 2048>`. `Async` uses quorum=1;
  `SemiSync` uses quorum=2 and only commits after the follower match reaches the
  quorum. Followers serve the same engine views/operators. Deployment binds
  transport to existing `net`/`cluster` channels and durable WAL to
  `cluster/wal.hpp`/`desk/wal.hpp`.
- `TickRawQuoteReader::pump` (`tickcol/raw_ingest.hpp`) transcodes mmap'd raw frames in
  place: `I64x8` preserves `local_us`, `I32x6` mirrors it from `exchange_us`.
  Any exchange timestamp regression fails the pump without publishing the
  offending row; the published prefix remains, with no reordering or dropping.
- Custom venue layouts register through `TickRawDecoderTable`:

```cpp
bool decode_my_wire(const uint8_t* frame, uint32_t len, int64_t* const* out) noexcept;
TickRawDecoderTable table;
table.add(TickRawDecoder{3, 16, &decode_my_wire});  // layout id / frame bytes
TickRawQuoteWriter w;
w.open_custom(path, 3, 16, frames);
w.append_raw(frame, 16);
TickRawQuoteReader r;
r.open(path, &table);   // unknown layout without a decoder fails explicitly
r.pump(engine);         // decode writes engine column slots directly
```

- `pitlane-trading/tickcol_research.hpp` wraps these paths in `TickResearchPipeline`:
  `init(capacity)`, `open_store(path, append)`,
  `ingest_depth(DepthSnap)`/`ingest_raw(RawFrame, day_base_us)`,
  `commit_store()`, `build_bars/build_quote_stats/build_features()`. Invalid
  books count as `rejected_`; timestamp regression or capacity exhaustion counts
  as `errors_` and fails closed. Store writes happen before the engine append so
  both stay in the same row order.

## 5. Standardized performance validation and baseline

### 5.1 Protocol

- Data: fixed `equity_mbo_v1` default (same seeded add/cancel/modify/trade mix,
  burst/normal/quiet gaps and touch-geometric prices as the order-book
  benchmark), projected through a shadow `OrderBook` into canonical quote
  columns; `--raw-file PATH` replays a real raw quote file. **No pure-random
  source.**
- Mixed load: default `query_per_write=2` (mutation:query = 1:2, measured
  `mutation_ppm=333333/query_ppm=666666`); writes append ticks directly into
  engine column slots; queries rotate exactly 25% each across `query_bars`,
  `query_sma`, `query_quote_stats`, `query_features` over a 512-row sliding
  window.
- Additional phases: zstd columnar write+commit, full read, 6-column
  projection read, second-half range read, and 10000-frame raw zero-copy
  transcode; all verify checksums, row counts, projection/range content and
  compression.
- Noise control: `--pin-cpu N` pins the process (explicit failure if denied);
  other host controls (governor, isolated cores/IRQs) follow `HOST_TUNING`.
- Metrics: p50/p99/p999/max latency via `CycleProbe`/`MagHist`/`CycleScale`,
  mixed ops/s, store ns and compression ratio, raw pump ns, deterministic
  checksums. Baseline: `python3 scripts/tickcol_bench.py --runs 5` takes medians of
  5 independent processes and compares to `doc/benchmarks/tickcol_baseline.json`:
  matching protocol enforces exact `stream_checksum/frame_checksum/
  sink_checksum`, mixed counts and store checksums, throughput >= 0.5x
  baseline, `write`/`query_all` p99 <= 2.5x baseline; differing protocol prints
  `baseline_skipped` explicitly.

### 5.2 Current baseline (2027-01-02, Release, single reference host)

- Host: Ubuntu 26.04.1 LTS, kernel `7.0.0-56-generic` x86_64, Intel Core
  Ultra 5 225H, 8 logical CPUs (shared VM), no cpufreq governor interface;
  GCC 15.2.0 Release, LTO/NATIVE on, RELAX/SANITIZE off.
- Command: `python3 scripts/tickcol_bench.py --update-baseline --events 50000 --query-per-write 2 --window 512 --runs 5`
- Data: 50000 `equity_mbo_v1` events -> 49978 quote rows; mixed 24989 writes /
  49978 queries (333333/666666 ppm, four query classes ~25% each);
  stream=`12888065886235325396`, frame=`165564043809377602`,
  sink=`5585214721423907731`.
- Median throughput: ~**839.2K ops/s** (~89.3 ms for 24989 writes + 49978
  queries including measurement overhead; shared-host load varies, see baseline JSON).
- zstd store: raw 3,198,592 -> compressed 320,467 bytes (~10.02x,
  ratio_ppm=100190; the zstd library version on this host differs from the old
  host so compressed bytes differ slightly, while checksums and data match);
  write+commit ~10.96 ms, full read ~12.40 ms, 6-column projection ~7.37 ms,
  second-half range (24989 rows) ~5.40 ms with block skip.
- Raw ingest: 10000 `I64x8` frames transcoded directly into engine slots in
  ~174 us (~57M frames/s decode-path).
- Latency (median of 5 independent processes, ns):

| Operation | n | p50 | p99 | p999 |
| --- | ---: | ---: | ---: | ---: |
| `write` | 24989 | 19 | 1800 | 4984 |
| `query_bars` | 12495 | 900 | 2768 | 13286 |
| `query_sma` | 12495 | 416 | 1108 | 5536 |
| `query_quote_stats` | 12494 | 1038 | 2769 | 14398 |
| `query_features` | 12492 | 3048 | 8861 | 35473 |
| `query_all` | 49976 | 1038 | 7753 | 16614 |

The baseline was recorded on the final module code tree (the JSON `git`
fields capture the recording snapshot before it was folded into one module
commit). Strict Release gates: `write p99 <= 50 us`, `query_all p99 <= 5 ms` (ample
margin); relaxed/sanitize/Debug: 500 us / 50 ms. Latencies include shared-host
preemption, so the baseline uses p50/p99 and multi-process medians rather than
isolated spikes.

## 6. Build, tests and baseline reproduction

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target pitlane_test_tickcol pitlane_trading_test_tickcol_research \
    pitlane_trading_test_tickcol_adapter pitlane_tickcol_bench
./build/pitlane_test_tickcol
./build/pitlane_trading_test_tickcol_research
./build/pitlane_trading_test_tickcol_adapter
# Console adapter API/page check (standalone build: run from pitlane-trading)
# python3 pitlane-trading/tests/tickcol_console_check.py <pitlane_trading> pitlane-trading <mock_adapter.so>
./build/pitlane_tickcol_bench --events 50000 --json /tmp/tickcol.json
python3 scripts/tickcol_bench.py --build build --runs 5
python3 scripts/tickcol_bench.py --build build --pin-cpu 2 --runs 5   # on an isolated host if permitted

# Core trading library only, without the optional tickcol module
cmake -S . -B build-no-tickcol -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_TICKCOL=OFF \
    -DPITLANE_BUILD_TESTS=OFF -DPITLANE_BUILD_TRADING=OFF -DPITLANE_BUILD_SHARED=OFF \
    -DPITLANE_BUILD_CAPI=OFF
cmake --build build-no-tickcol -j --target pitlane
```

Test coverage (`tests/tickcol/check.cpp`, `pitlane-trading/tests/tickcol_research_check.cpp`):
- schema/column frames/views/slices, concurrent `TickEngine` read/write consistency,
  capacity bound and atomic publish;
- OHLCV/SMA/EMA/quote-stat operators, overflow fail-closed, invalid book rejection;
- feature tensors, `.npy` v1.0 header/size, scratch reuse equality, invalid
  feature column/period rejection;
- zstd/None store roundtrip, projection/inclusive range and read counters, v1
  immutable append, header validation, truncation failure, tampered payload
  FNV failure, append timestamp regression rejection;
- `I64x8`/`I32x6`/custom 16-byte layout decode checksums/fields, mmap custom
  open, unknown layout failure, timestamp regression prefix preservation;
- `TickReplicaSet` Async/SemiSync checksum and query parity;
- `TickResearchPipeline` conversion/store/engine parity, bars/stats/features,
  `.npy`, append v2, raw frames, rejection counters, timestamp regression and
  capacity bound.
- dataset catalog: deterministic manifest build, save/load checksum, old-snapshot
  verification and pinned-version reads after append, add/remove/change diff masks,
  dimension/time-range selection, and fail-closed manifest truncation/tamper and
  committed-prefix tamper rejection;
- console adapter: built-in tickcol CSV import, catalog snapshot/verify/diff,
  bars/quote stats/features export, external mock shared-library adapter loading
  and live replacement, capability limits, config persistence and fallback,
  cross-adapter snapshot rejection, and console HTTP API/page/unified-routing
  checks (`pitlane-trading/tests/tickcol_adapter_check.cpp`,
  `tickcol_console_check.py`).

Current scope notes:
1. GPU/GDRCopy runtime and CUDA kernels: CPU kernels, contiguous tensors/`.npy`
   and the integration boundary are implemented; the GPU runtime requires a GPU
   host and is provided by a separate optional target.
2. Vendor SDK protocol mapping: CTP/XTP field mapping remains in
   `pitlane-trading/adapters`; the library provides neutral raw layout
   transcode, custom decoder registration and zero-copy ingestion.
3. Cross-host replication and durable WAL: `TickReplicaSet` covers engine
   transaction and replica read semantics; cross-host replication reuses
   existing `ReplicaLog`/Raft/WAL and needs a dedicated network baseline.
4. SQL/query DSL: the module exposes an embedded C++ operator API without a
   parser layer.

History:

| Date | Change | Notes |
| --- | --- | --- |
| 2026-12-31 | Initial tickcol module: self-describing zstd columnar store with projection/range/append versions, 64B-aligned lock-free in-memory column engine, OHLCV/SMA/EMA/quote stat operators, float32 feature tensor + `.npy`, two raw layouts with zero-copy transcode, `TickReplicaSet` async/semi-sync semantics, fixed-pattern mixed `pitlane_tickcol_bench` and `tickcol_baseline.json` | 50k profile events / 49978 rows, zstd ~10.09x |
| 2026-12-31 | Module hardening: `PITLANE_ENABLE_TICKCOL`/`pitlane_tickcol` optional target isolating dl/zstd from core; store single-prefix scan/whole-payload read/buffer reuse plus payload hash and append regression tests; feature scratch reuse and validation; `TickRawDecoderTable` custom layouts with `open_custom/append_raw`; `pitlane-trading/tickcol_research.hpp` pipeline and `trading_tickcol_research` test; CI `tickcol_off` job | Folded with the initial commit into one optional module commit |
| 2027-01-01 | Host re-measurement (Intel Core Ultra 5 225H 8 vCPU, GCC 15.2.0, `equity_mbo_v1` 50k events / 49978 rows, 5-run median) | 217.6K ops/s (~2.8× over the old host's 77.8K); write p99 1799 ns, query_all p99 35411 ns; zstd 10.02×; `tickcol_baseline.json` updated to this host |
| 2027-01-02 | Operator hot-path optimization (Intel Core Ultra 5 225H 8 vCPU, GCC 15.2.0, `equity_mbo_v1` 50k events / 49978 rows, 5-run median) | 716.3K ops/s (~3.3×); bars p50 1937→969 ns, sma 761→415 ns, quote_stats 1796→1246 ns, features 17709→3876 ns, query_all p99 35411→7756 ns; branchless shift EMA, direct column writes, monotonic bar bucketing, builtin overflow checks, direct row-major tensor writes, CRC32C sink digest; `tickcol_baseline.json` updated |
| 2027-01-02 | Final hot-path round: EMA short-delta 64-bit truncation folded into the shift bias, exact fast divider for SMA, cached schemas and reuse fast path, full-range slice fast path, exact corrected imbalance estimate, tensor name reuse compare (Intel Core Ultra 5 225H 8 vCPU, GCC 15.2.0, `equity_mbo_v1` 50k events / 49978 rows, 5-run median) | 853.9K ops/s (+19% over the previous round); features p50 3876→3048 ns, quote_stats 1246→1039 ns, bars 969→900 ns, query_all 1246→1038 ns, checksums unchanged; `tickcol_baseline.json` updated |
| 2027-01-02 | Console integration and pluggable adapters: public contract `include/pitlane/tickcol/adapter.hpp`, built-in adapter linked into `pitlane_trading_core`, `tickcol.conf` and live reload, `/api/tickcol/*` console API, Data page panel, unified console data-source routing, external shared-library mock adapter and adapter/console tests | Cold path; hot path and existing tickcol baseline unchanged |
| 2027-01-02 | Re-measurement after logging module non-core design adjustment (Intel Core Ultra 5 225H 8 vCPU, GCC 15.2.0, `equity_mbo_v1` 50k events / 49978 rows, 5-run median) | logging hot-path redesign changes only logging internals; tickcol checksums and mixed counts unchanged; ~839.2K ops/s, write p50/p99/p999 19/1800/4984 ns, query_all p50/p99/p999 1038/7753/16614 ns, zstd ~10.02x; `tickcol_baseline.json` updated |
