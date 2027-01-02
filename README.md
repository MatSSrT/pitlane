# pitlane

C++17 trading kernel (header-first with a small compiled core) plus `pitlane-trading`, a multi-venue live/paper console: market data and order books, continuous and call-auction matching, risk, clearing, backtesting, factor and pair-spread strategies, and a web ops UI. Deterministic hot paths. The gateway contract is venue- and instrument-neutral; the built-in `ctp` adapter covers CTP futures and the built-in `xtp` adapter covers XTP Pro A-share cash equities, other venues and instrument classes register through the same factory without changing the role or console layers, and the `paper` and `tape` adapters run the same console without a broker session.

### pitlane trading console

`pitlane-trading/` is a self-contained project and the only runnable program in the tree. Every venue lives in its own `adapters/<name>/` directory with a `config.hpp`, is selected with `adapter = <name>` in the system conf, and loads its private keys from `conf/adapters/<name>.conf`, not from the core conf. The built-in gateways are `ctp` (CTP futures on `MdEngine`/`TdClient`, toggled by `PITLANE_TRADING_CTP`) and `xtp` (XTP Pro A-share cash equities, toggled by `PITLANE_TRADING_XTP`), each built only when its vendored API tree is present; `paper` and `tape` are host-side adapters that need no broker session. The library itself never links a broker API and ships no broker adapter headers. See `pitlane-trading/README.md`.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j --target pitlane_trading
cd pitlane-trading
cp -n conf/live.conf.example conf/live.conf
cp -n conf/adapters/ctp.conf.example conf/adapters/ctp.conf   # set password
# stock venue (adapter = xtp):
cp -n conf/adapters/xtp.conf.example conf/adapters/xtp.conf   # set password, auth key, shareholder cards
# during normal trading hours (or the SimNow 7×24 window):
../build/pitlane_trading --full conf/live.conf
```

The project also configures on its own: it reuses a sibling pitlane tree, follows `-DPITLANE_SOURCE_DIR=<dir>`, or fetches the upstream repository.

```bash
cmake -S pitlane-trading -B build-trading && cmake --build build-trading -j
```

### Web console

One console page covers several independent trading centers: on-demand quotes and ten-level order books, cross-market spreads, strategies/research/backtests, data quality, minute bars, daily scoring and multi-source fusion, trading/algorithms/portfolio/credit/risk, clearing tasks, ETF expansion, fee split and final reports with reconciliation, strategy following, operations, and accounts; multi-system data is merged, trading and configuration route and synchronize by account/counter/product, and operations can hot-add/update gateway pairs and role processes at runtime. The shell is `pitlane-trading/client/index.html`; full features, configuration, and key screenshots are in `pitlane-trading/README.md`, `doc/API.md`, and `doc/site/en/`.

| Trade | Systems overview |
| --- | --- |
| ![Trade tab](doc/images/console-trade-20261226-en.jpg) | ![Systems overview](doc/images/console-systems-en.jpg) |
| ![Operations tab](doc/images/console-ops-en.jpg) | ![Research tab](doc/images/console-research-20261227-en.jpg) |

The call guide is `doc/API.md` and the request reference is `doc/web-api.md`. The sidebar site lives in `doc/site/en/`: open it locally, from the installed `share/doc/pitlane/site/en/`, or on GitHub Pages (opening the HTML under `github.com/.../blob/...` shows source only). After a library change, update the guides and run `python3 doc/gen_site.py`; the docs CI job reruns the generator and fails on any `doc/site` diff, including the screenshots referenced from `doc/images`.

```cmake
find_package(pitlane REQUIRED)
target_link_libraries(your_target PRIVATE pitlane::pitlane)
```

pitlane is a C++17 helper for trading processes that share a machine or a set of machines. It owns a fixed-size shared workspace for orders, positions, session calendars, and paper matching. Prices are integers; timestamps are microseconds. It opens no exchange or broker sockets; the optional UDP link carries pitlane-to-pitlane messages only.

The name is the pit lane next to a track: traffic comes in, gets checked and queued, then goes out to your counter or strategy.

## Architecture

![pitlane core architecture: processes meet at one shared-memory desk](doc/images/architecture-en.svg)

Market data, the signal process, strategy seats, risk, matching, and clearing usually run as separate processes. They share one `PITLANE1` mapping instead of calling each other: the market-data gateway publishes `quotes` and the depth lanes, the signal process derives factor bars and publishes `signals`, a strategy reads quotes and signals and publishes `intents`, risk and the paper venue read `intents` and publish `reports`, and clearing reads `reports` plus the in-place `Cash`/`Hold` rows. Quote lite, ladder, MBO, signal, and strategy-report lanes are broadcast mirrors: one write reaches every seat, and a slow or dead seat never blocks the writer. Each intent lane has one writer and one cursor per reader; a full ring fails the write instead of growing or overwriting an unacked slot. The hot path takes no lock, allocates nothing, and performs no file I/O. The optional cross-host layer carries the same frames through `TermLog`, `UdpLink`, and `ReplicaLog`.

## What it does

Market data, strategy, order, and control processes meet through one memory-mapped desk of fixed-size messages and queries: capacities are fixed at compile time, a full ring fails the write (no growth, no overwrite of an unacked slot), and cash and positions update in place in fixed row arrays. Include `pitlane/pitlane.hpp` and link `libpitlane.a` (or `libpitlane.so`); everything is in namespace `pitlane`, and processes integrate through the shared desk, the C ABI (`libpitlane_c.so`, including the strategy bridge), or Python ctypes.

Release **1.0.0** (`pitlane::kVersion`), soname `libpitlane.so.1`, desk layout `kDeskVersion` 22, and the symbol/quote yard (`Yard`, magic `PITYARD2`, `kYardVersion` 2) is 2. The core covers the full counter semantics: seven offset codes, the securities-credit axis, price and hedge types, five-level market orders, the exercise lane, clearing merges, and three timeout counters. The console covers market data, research, backtests, trading, algorithms, portfolio, margin/credit, risk, clearing, data governance, strategy following, operations, and accounts; see `pitlane-trading/README.md` for details.

`study/` provides factor-grid research, integer-cost backtesting, block quote tapes, market-by-order tapes, queue policy, multi-venue L3 books, and A/H spreads; `clear/` provides clearing, final reports, valuation, fund NAV, the day-end pipeline, and reconciliation; `order/`, `book/`, and `ops/` provide order life, checks, OMS/EMS/SOR/PMS/RMS, execution pacing, matching, and the operations control plane; `net/` provides frames, TermLog, UDP, and replication. Research and backtests run on background workers, strategies are driven by fixed rings, and the hot path takes no lock, allocates nothing, and does no file I/O.

Startup configuration uses an optional INI file (keys are the member initializers on `PitConf` in `desk/config.hpp`; `pitlane-trading/conf/paper.conf` is a working config). `conf_load` overlays defaults, `conf_normalize` clamps unsafe values, and `conf_map_opt` / `conf_arena_opt` / `desk_apply_conf` / `conf_venue_cfg` apply it once at bring-up; `[desk]`, `[capacity]`, and `[yard]` capacities take effect only before startup, physical arrays keep their compile-time maxima, and the hot path never reads the file again. A new counter or venue with different hours can define a named `profile` in `run/sessions.conf` (timezone, weekend mask, shared-calendar switch, intraday spans) and bind it with `session=<id>` in `instruments.conf`; the console and the trading gateways share the same ladder without changing the core or role layer.

Code is grouped by area: `desk`, `book`, `order`, `time`, `study`, `net`, `util`, and `host`; sources and tests sit under the same names in `src/` and `tests/`, and the latency program is `tests/time/perf.cpp`. See `doc/API.md` for the per-file reference.

## Shared region

A mapping file starts with the magic `PITLANE1`; the layout version is 22 (`kDeskVersion`). Layout 22 uses position-tagged acknowledgement on unmasked rings, skipping the per-round ack/need write so an `Intent` publish touches one hot cache line; layout 21 put the ring body before the publish word so the 56-byte `Intent` and its state share one hot cache line, and removed the unused `seq` field; layout 20 stores the configured strategy-seat count (`seat_count`) in the desk header, so a desk can expose 1..64 seat lanes while the physical ring array stays fixed; layout 19 made the signal lane a broadcast so one signal process can feed every strategy seat; layout 18 put each broadcast ring's depth mask on its own cache line; layouts 14–17 added the signal bar, four horizon rows per instrument, factor/sample/open-bar history, and the corporate-action multiplier; layout 13 added the depth ladder beside the one-touch quote; layout 12 added the market-by-order lane; layout 11 added per-seat intent lanes, broadcast strategy mirrors, and quote/report reader bits; layout 10 split strategy intents from approved orders (`orders`) and added the strategy report mirror; layout 9 added the one-line `QuoteLite` quote ring; layout 8 added `Intent::biz` and `Intent::px_mode`; layout 7 added the `execs` exercise lane and 64-byte reports, and layout 6 added full ledger rows for cross-process queries, control replies, and counter order snapshots. Processes sharing a region must all restart together. `desk_view` opens a file only when magic and layout match, initializes a blank file once when creation is allowed, and never treats an older version as current.

| Contents | Capacity | Writer | Reader |
| --- | ---: | --- | --- |
| Strategy intents | 32768 | strategy process, Python desk, manual entry | engine (risk/OMS) |
| Strategy seat intents (per seat) | 4096 × 8 (max 64) | strategy seat process | engine (risk/OMS) |
| Approved orders | 32768 | engine (risk/OMS) | trading gateway, remote relay |
| Reports | 32768 | paper lane, live engine, CTP adapter | engine, console, remote hub |
| Strategy reports | 32768 | engine | strategy process |
| Strategy quotes (lite) | 8192 | engine, mirroring md quotes | strategy process |
| Depth ladders | 1024 | market-data engine, feed hub | strategy seats |
| Market-by-order | 65536 | market-data engine | strategy seats |
| Quotes | 8192 | market-data engine, feed hub | quote book, strategy engine, remote hub |
| Algo orders | 32768 | strategy engine, console | algo executor (live engine) |
| Control | 16384 | console / ops | session loop |
| Control replies | 4096 | session loop | console / requester |
| Exercise notes | 1024 | strategy engine, console | live engine (to counter) |
| Counter orders | 16384 | live OMS sheet | console, risk |
| Pulses | 4096 | engines, strategy | console, session loop |
| Prints | 4096 | market-data engine, feed hub | paper lane, strategy engine |
| Queries | 1024 | strategy engine, console | live engine, strategy engine |
| Ledger assets | 2048 | live engine (ledger owner) | strategy engine, console |
| Ledger positions | 2048 | live engine (ledger owner) | strategy engine, console |
| Package requests | 2048 | strategy engine, console | live engine |
| Package responses | 16384 | live engine | strategy engine, console |
| Logs | 2048 | any thread (hot path) | log worker, console |
| Subscriptions | 2048 | strategy engine, console | market-data engine |
| Signals | 4096 | signal process, or engine on a host without one | strategy seats |
| Signal shelf (fixed) | 512 instruments × 32 | signal process, engine | strategy seats |
| Market orders | 4096 | market-data engine | strategy engine |
| Rebuild quotes | 2048 | market-data engine | strategy engine |
| Cash rows (fixed) | 512 | OMS, RMS, clearing under `RowGate` | precheck/risk, clearing, console |
| Hold rows (fixed) | 4096 | OMS, clearing under `RowGate` | precheck/risk, paper lane, console |

Cash and hold entries are fixed row arrays, not rings. `conf_normalize` may shrink a ring at startup, never above its compile-time cap. Each ring has one writer; each reader keeps its own position. The `quote_lites`, `ladders`, `mbo`, `signals`, and `strat_reports` lanes are broadcast rings; the rest use `FanRing`, so a full intent ring fails the write while a broadcast reader that falls behind skips to the newest slot. On a `FanRing`, a publish can name the readers that must acknowledge it; with none named, the first reader to acknowledge takes the message. A named slot is reused only after all named readers acknowledge it. The session loop uses reader bit 7, so messages for it must set that bit or name no reader. Control kind 1 stops the loop, and a timer with a repeat interval of 0 fires once. Packets larger than a slot must use the caller's own ring; an oversized send fails.

Component capacities follow the same compile-time-maximum plus startup-soft-cap rule. `[desk]` and `[capacity]` select the usable part before the first event; `conf_normalize` clamps out-of-range values and rounds power-of-two fields down, and `Caps` constructors apply the same clamps for callers that construct a component directly. The hot path never allocates or resizes.

| Component | Default | Physical maximum | Startup keys |
| --- | ---: | ---: | --- |
| Strategy seats | 8 | 64 | `[desk] strategy_seats` |
| PaperVenue | 256 names / 1024 tickets / 10 depth / 2048 tags | same | `paper_names`, `paper_tickets`, `paper_depth`, `paper_tags` |
| MatchingKernel | 2048 orders / 256 levels / 1024 slots / 8192 tags / 32 depth | same | `match_orders`, `match_levels`, `match_slots`, `match_tags`, `match_depth` |
| VenueBooks / VenueHub | 4 venues / 1024 ticks / 1024 orders / 256 levels / 32 depth | same | `venue_hub_venues`, `venue_hub_ticks`, `venue_hub_orders`, `venue_hub_levels`, `venue_hub_depth` |
| PaperRouter | 8 legs | 16 | `paper_legs` |
| KernelLane | 32 instrument slots | 64 | `kernel_lane_slots` |
| SignalProducer | 8 slots | 64 | `signal_producer_slots` |
| MboFeed | 8 slots | 64 | `mbo_slots` |

## Cross-host deployment

A host that does not run every role joins the desk through `pitlane_consensus`, one daemon per machine. Each daemon owns a fixed-capacity Raft log (`include/pitlane/cluster/raft.hpp`), a CRC-checked UDP mesh, and a durable term/vote/entry store. The log carries intents, reports, control notes, and subscription requests; a record stays in its local ring until its entry commits, and a retried `Submit` is answered from a dedup table, so a leader change cannot place the same intent twice. Quotes bypass the log and travel as their own datagram type. Commit needs a majority of the configured nodes, up to five; without one, a follower stops advancing its commit index and the local ring stops moving.

`pitlane-trading/conf/cluster.conf.example` names the node, its peers (up to five), the roles this host runs, and the desk edges to bridge. `pitlane_trading --role engine|td|md --cluster FILE` then picks its reader masks from those flags: a remote peer is reached through reader bit 4 instead of the in-process gateway or strategy bit. The historical single-pair md/engine/td `--mp` layout has been removed; `--mp` now requires the `gateway_processes = 1` single-host direct multi-gateway topology, while role separation and cross-host deployment use the cluster mode. Failure handling follows the same rule as the notes: only the leader engine writes intents, the gateway dedupes by tag, and a restarted engine adopts the gateway's reconciled book before it trades.

Several counters and several accounts behind one counter route by `acct` on both single-host and cross-host deployments:

- One gateway host may run a single `--role td` and name all of its trading gateways in `gateways = <id>[,<id>...]`. Each id owns its own client or paper venue, and each intent enters the counter that matches its account. A `conf=<adapter.conf>` field on a `gateways.conf` td row gives a counter its own adapter conf.
- One counter may carry several funding accounts: the venues or clients inside one td process share one intent-ring cursor and fill independently per account. The console selects the account on the ticket.
- Several feed hosts each run `--role md`; quotes and the market board merge by instrument on the engine host. Trading gateways, feed gateways, and the engine may all be separate processes on separate machines.
- `paper` and `tape` are host-side adapters that need no broker session, so the same cross-host topology can be exercised offline.
- Single-host multi-gateway needs no cluster: with `gateway_processes = 1`, the host process creates and owns the core desk and shared block and starts one independent gateway process per `md`/`td` row in `gateways.conf`. Each gateway only reads and writes its own single-writer shard lane in the shared block, and **the engine hot path reads and writes those shard rings directly** (MD quotes, TD reports and ledger, and approved orders/cancels straight into the matching TD order ring by `acct`); the host keeps only the control plane (merged market board, seat board, subscription routing, ledger refresh, recovery status). Console Start/Stop/Restart acts on each gateway process independently, and `paper`/`tape` virtual adapters support the same direct topology.
- One console front end can monitor, operate, and maintain complete trading systems on different machines. Each system keeps its own desk/shared memory, engine console, gateways, accounts, risk, and strategies with no cross-machine quote/order replication; a console backend with an optional `systems.conf` proxies `/api/remote/<id>/api/...` to each target console (auto login, token cache, one 401 retry, 1000 ms connect / 10 s total timeout, local permission mirroring). Clearing is coordinated across systems through `/api/federation/clearing` (snapshot/run/settle/pipeline/tasks/report/history/period/trades) with per-system status/failure reporting and merged totals, while each system keeps its own clearing book. The front end has no global dropdown: header system pills show status and focus a panel, the Systems tab is a unified operations wall (per-system cards with row-level gateway start/stop/restart, control buttons, alarm confirm, and tab jumps), and every other tab embeds one unified cross-system view whose actions route by account/counter/product; wall actions carry `data-sys` and act only on the target system. A template lives at `pitlane-trading/conf/systems.conf.example`.

`run/cluster-{engine,gw,md}.conf` is a three-node layout that can be exercised on one machine by giving each node its own `PITLANE_WORK_DIR`:

```sh
# engine host
PITLANE_WORK_DIR=run/node-engine ./build/pitlane_trading --role engine --web 8080 \
    --cluster run/cluster-engine.conf conf/live.conf
PITLANE_WORK_DIR=run/node-engine ./build/pitlane_consensus --cluster run/cluster-engine.conf conf/live.conf
# gateway host (this one process may own several counters and accounts)
PITLANE_WORK_DIR=run/node-gw ./build/pitlane_trading --role td --cluster run/cluster-gw.conf conf/live.conf
PITLANE_WORK_DIR=run/node-gw ./build/pitlane_consensus --cluster run/cluster-gw.conf conf/live.conf
# feed host
PITLANE_WORK_DIR=run/node-md ./build/pitlane_trading --role md --cluster run/cluster-md.conf conf/live.conf
PITLANE_WORK_DIR=run/node-md ./build/pitlane_consensus --cluster run/cluster-md.conf conf/live.conf
```

To add another feed or gateway host, set `nodes` to 4/5, add the matching `peerN`, and write `gateways = ...` in that host's cluster conf. The console on the engine host overlays the state each host reports, shows remote gateways as `running` or `stopped`, and sends start/stop over the same command channel to the process that owns the gateway. Process configuration follows the same ownership: the console sends reads and saves to the owning host, whose daemon touches the path that process published and queues the restart on its own command board, so a same-named local path is never modified.

Each host's `pitlane_consensus` also supervises the roles on that host: it reads `<work_dir>/cluster_roles.conf` (`role = engine|md|td|strat|signal|collector|collector-host|app-host [gw=<id>] [seat=N] [name=..] [auto=0|1] [args="..."] [params="k=v;..."]`), launches each role with `--cluster <cluster.conf> --ops-conf <ops.conf> <live.conf>`, and stops them when the daemon exits (daemon flags `--ops-conf` and `--trading-bin` choose the host config directory and trading binary). Editing the manifest or `gateways.conf` at runtime adds/removes/restarts/stops the owning role or gateway process; the daemon publishes local role/gateway rows into the shared board and forwards them over the mesh. The console reads and writes a target host's config files and manifest through the daemon's `@host` config RPC (`kHostSys/Gateways/Accounts/Instruments/Apps/Roles`), so runtime gateway-pair and role-process onboarding work across hosts and in single-host multiprocess mode through one unified console. `GET /api/cluster` returns the node id and node count, which drive the target/MD/TD node selectors in the ops forms.

`engine_hosts` names how many hosts run an engine. With one engine its daemon forwards intents through any leader. With several, each engine publishes only while its own node leads, and the local daemon leaves the intent ring untouched on a follower, so two books cannot both send orders. `account` only names the console's default; every account in `accounts.conf` is bookable, and a distributed engine keeps a separate cash and position gate per account.

The transport is plain UDP by default. An optional Aeron client is compiled in with `-DPITLANE_AERON=ON -DPITLANE_AERON_ROOT=/path/to/aeron`; build the Aeron C client first and keep its media driver (`aeronmd`) running, then set `transport = aeron` in the cluster conf. Frames are identical on both transports, so hosts may only mix them if every conf agrees.

The console stays on the engine host. Quotes, the market board, and the subscription seat board cross from the feed host to the engine host, so the strategy, the market panel, and manual order entry work across machines. The instrument catalog remains local to the feed host in this release. The account trade gate follows the remote gateway state too: stopping one account's counter rejects that account's new orders at the engine while other accounts keep trading.

## Orders, positions, and market data

An order id is a 64-bit bit field: site, kind, the last digit of the trading day, a ten-second slot, and a serial. The caller defines the kind. The instrument directory holds 1024 names numbered from 1, with related, underlying, derivative, and tracking links; a night session may open later than it closes.

Before storage, offset and direction are normalized. Stocks, bonds, funds, STAR names, indexes, and repos open. A venue that separates today's and yesterday's lots keeps close-today and close-yesterday distinct and turns a plain close into close-yesterday; a plain-close venue merges both into a plain close. Whether an instrument uses split close is resolved without a hardcoded product list: an explicit `close_style=split|plain` in the instrument's `InstrSpec` wins, then the symbol's exchange suffix, then the counter catalog's exchange field, and otherwise it defaults to plain. Buy, margin buy, buy-to-cover, and creation are long; sell, short sell, sell-to-repay, and redemption are short. A limit price of 0 is rejected.

A futures quantity splits three ways: close today then yesterday then open the rest, close only, or close yesterday only. Each slice respects the maximum lot, and a slice below the minimum lot is not sent. Target-position moves send one order at a time, close yesterday first where the book keeps them apart, and check the commodity open limit; index futures use the net position and close yesterday only. Close-today, close-yesterday, and plain close freeze different quantities; a stock sell reduces the sellable quantity; fills write today, yesterday, and total back by offset and direction.

Every intent carries its offset in `Intent::off` (the seven codes `Open 0`, `Close 1`, `ForceClose 2`, `CloseToday 3`, `CloseYday 4`, `ForceOff 5`, `LocalForceClose 6`, matching CTP's numbering), so a manual ticket, a basket slice, or an algorithm child can close instead of always opening; force reasons travel in `Intent::force_reason` and come back in `Report::cause`, while the record stays 56 bytes and a report is 64. A basket or T0 child that reduces the signed net is marked as a close and is capped to the position it can reduce, and the remainder opens on a later beat. The CTP adapter maps the seven values to `CombOffsetFlag` and the style to the counter's conditions: `Day` and `Passive` rest as a GFD limit, `Immediate` is an IOC limit, `All` is IOC with all-or-none (FOK), and `BestFive` is an IOC five-level order. `Intent::hedge` carries speculation, arbitrage, hedge, or covered and maps to `CombHedgeFlag`; the C ABI `pl_cmd` and the Python `insert` expose the same byte, and an unset value stays speculation.

Extended Side semantics do not share one enum: direction stays `Side`, while lock, unlock, split, merge, and dividends are expressed in the order or clearing layers, and exercise is a separate lane — `ExecNote` enters the `execs` ring through `publish_exec`, and `TdClient::exercise` calls `ReqExecOrderInsert`. Corporate actions cover cash and stock dividends, splits, and merges (`kClrMerge`), idempotent by `(name, event_id)`. Contract facts can be refreshed in-session through `reload_facts` / `reload_hours` on the cold path without new slots; unknown names fail outright and the hot path only reads. Counter timeouts count acknowledgement, lifetime, and cancel separately and reach `StatusSnapshot` and the console status JSON.

Before the counter, the library can cap quantity, notional, and working orders, and expires working orders on missing acknowledgement, lifetime, or a slow cancel. Position and cash queries queue per engine (32 engines, 64 accounts), coalesce per account, and fail when the queue is full.

A subscription receives every instrument unless restricted in advance. Missing limits are filled from the caller's fallback, raw prices are divided by the caller's denominator, and `S` session-switch records are dropped. Market-data time is moved onto its trading day: 08:00–18:00 stays, after 18:00 Monday moves back 3 days and others 1, early morning Monday moves back 2 and others 1, then weekends and holidays are skipped. Paper order and cancel delays are zero before 09:30, then follow nine bands split at 10:00, 10:30, 11:00, 11:30, 13:30, 14:00, 14:30, and 15:00, or interpolate caller samples; a negative order delay means the order never reached the book.

## Paper matching

Paper matching handles 256 instruments and 1024 working orders. A new order waits out its delay, then the book decides fill, rest, or expiry; cancels wait the same way. A day order that reaches its own limit fills the whole remainder, even beyond the displayed quantity. A passive-only order expires as soon as it would trade through; an immediate order takes only what is visible; all-or-nothing expires entirely when the visible quantity is short. Fills use the passive price, empty levels disappear at once, and a self-trade between the same account's buy and sell stops the order. A call auction picks the price with the largest matched quantity; ties choose the higher price or the one closer to a reference. Resting orders are reduced by prints, prints on the same aggressive side do not fill them, and later level changes do not subtract the same print twice.

Paper mode stays on `PaperVenue`; `--backtest` is driven by `MatchingKernel` through `KernelLane`, accepting either a v1 seven-column tape or a v2 tape with `last_qty` and `phase`. On a call-to-continuous phase change, `KernelLane` calls `uncross` and publishes the auction fills. Level-2 data enters as a `DepthSnapshot` (up to five levels per side) through `DepthFeed`, and `Center` can forward it to `KernelLane` or `PaperVenue::set_levels`; without L2 data the one-level quote path is unchanged.

## Historical data formats and Parquet

Historical market data has three layers:

- **Internal hot formats**: `.plt` block tapes for low-latency, column-projected replay; `.mbo` event tapes for the complete `SameEvent` book/order/trade stream used by queue-aware matching and exact depth replay.
- **Interchange format**: `.parquet` is the recommended standard historical format. Files are written through Apache Arrow Parquet with footer metadata (`pitlane.format`, `pitlane.schema_version`, `pitlane.time_unit=us`, `pitlane.price_scale=10000`, `pitlane.instrument`, `pitlane.symbol`) and are directly readable by pyarrow, DuckDB, Polars or DataFusion.
- **Compatibility format**: `.csv` v1/v2 remains supported for import, export and diagnostics; it is no longer the only durable format, and existing CSV workflows still work.

The quote schema is `exch_us, local_us, name, bid_px, ask_px, last_px, bid_qty, ask_qty, last_qty, phase` (int64 microseconds and x10000 integer prices); the event schema is `exch_us, local_us, seq, id, px, qty, aux, aux2, aux3, aux4, name, kind, last, side, act`. The reader accepts common aliases (`ts_event`/`ts_init`/`ts`), normalizes nanosecond timestamps to microseconds, and scales floating-point prices by 10000 so external files can be imported.

The Parquet backend is an optional Apache Arrow C++ component: CMake option `PITLANE_PARQUET` defaults to ON with auto-detection; when Arrow is unavailable a stub keeps the API linkable and `parquet_available()` returns false. It is isolated in a separate `pitlane_parquet` static library and translation unit, so Arrow headers, exceptions and RTTI never enter the hot `-fno-exceptions/-fno-rtti` core library. `pitlane-trading` adds bidirectional `.parquet/.csv/.plt/.mbo` conversion, auto-detected research/backtest loading, Parquet recording and `.plmd` export; commands and APIs are in [pitlane-trading/README.md](pitlane-trading/README.md) and [doc/API.md](doc/API.md).

## Operations console

`ops/` together with `order/flowgate.hpp` and `order/precheck.hpp` forms the control plane above the desk: a sealed status board, an operator ring answering by sequence number, and a single writer for pause/halt/risk-block/stop/reload; rolling flow windows per account and market, blacklists, class caps, cancel ratio, and self-trade checks run in a fixed order; alarms are graded across `reject`/`risk`/`stale`/`jump`/`link`/`gateway`/`order`/`clearing`, and a stale or jumping quote cancels every order of that product on every gateway with an audit record. Clearing, final reports, valuation, reconciliation, ETF expansion, fee split, fund NAV, A/H spreads, and the day-end pipeline live in `clear/` and `study/ah.hpp`; data quality, minute bars, daily scoring, fusion, and strategy following are described in `pitlane-trading/README.md` and `doc/API.md`.

One hub serves multiple browser sessions. Accounts live in `run/users.conf` (PBKDF2-HMAC-SHA256), a session picks **test** or **live** at login and stays there, tokens travel as `Authorization: Bearer` or an HttpOnly cookie, and first startup seeds `admin` / `pitlane` and requires a password change. Every `/api/*` route except `health` and `login` checks a permission bit; the trading path never consults these bits, and the gate is HTTP-only.

| Role | Permissions |
| --- | --- |
| `viewer` | market, risk view, ops view |
| `trader` | viewer + manual orders, baskets, algorithms |
| `risk` | viewer + control actions, audit trail, clearing and alarms |
| `ops` | viewer + gateway start/stop, audit trail |
| `admin` | everything, including account management |

`run/gateways.conf` declares gateways and modes, `run/accounts.conf` binds funding to a mode and gateway, and `run/instruments.conf` describes instruments, tick, multiplier, fees, short flags, and `gw` binding; `run/ops.conf` holds port, limits, risk thresholds, strategy/manual capacities, and risk rules, while reference data under `run/` (`products.conf`, `traders.conf`, `rates.conf`, `indicators.conf`, `roles.conf`, `blacklist.conf`, `app-versions.conf`, `risk-acct.conf`) is maintained from the console. Manual tickets and strategies share OMS/EMS/PMS/RMS; execution capacities are startup-only soft caps (`basket_legs`, `basket_slots`, `algo_slots`, `algo_curve`, `cond_slots`, `chase_slots`, `netting_rows`), and `reload` keeps them unchanged. `strategies.conf` defines `id/acct/instrument/kind/window/sign/threshold_ppm/qty/cooldown_ms` and mode per row; see `doc/API.md` and `pitlane-trading/README.md` for the remaining fields and config semantics.

The HTTP server is a single `poll` thread, one request per connection, an 8 KB request ceiling; the multi-system shell has a login screen, system pills, and 15 tabs (Systems plus 14 business tabs), with the Systems tab as the unified operations wall and every other tab embedding one unified view. Core endpoints: `/api/health`, `/api/login`, `/api/status`, `/api/system`, `/api/instruments`, `/api/accounts`, `/api/gateways`, `/api/gateway`, `/api/site`, `/api/order`, `/api/basket`, `/api/algo`, `/api/control`, `/api/strategy`, `/api/research`, `/api/releases`, `/api/backtest`, `/api/ledger`, `/api/clearing` (with `pipeline`/`history`/`period`), `/api/ah`, `/api/host/health`, `/api/alarms`, `/api/events`, `/api/series`, `/api/ticks`, `/api/history`, `/api/tape/*`, `/api/users`, `/api/user`; full fields are in `doc/web-api.md`. Result codes: 0 accepted, 1 malformed, 2 blocked, 3 rejected, 4 ring full, 5 unknown.

Run the paper replay and keep the console open after the tape ends:

```bash
cd pitlane-trading
../build/pitlane_trading --backtest --tape run/tape.csv --web 8080 conf/paper.conf
TOKEN=$(curl -s -X POST -d '{"user":"admin","password":"pitlane","mode":"test"}' http://127.0.0.1:8080/api/login |
        sed -n 's/.*"token":"\([0-9a-f]*\)".*/\1/p')
curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:8080/api/status
curl -s -H "Authorization: Bearer $TOKEN" -X POST -d '{"name":1,"side":1,"qty":2,"acct":"sim-test"}' http://127.0.0.1:8080/api/order
```

The console binds loopback by default; to reach it from another host pass `--web-bind 0.0.0.0` or set `bind` in `run/ops.conf`, and treat the network as trusted: sessions use plain HTTP unless a reverse proxy adds TLS.

## Build and install

CMake 3.16 or newer and a C++17 compiler are required. Historical Parquet support is optional: when Apache Arrow C++ headers and `libarrow`/`libparquet` are found it is enabled automatically (disable with `-DPITLANE_PARQUET=OFF`); otherwise a stub is built and the rest of the library/tests are unaffected. From the repository root:

```bash
cmake -S . -B build
cmake --build build
cd build && ctest --output-on-failure
```

On a shared or virtualized host, add `-DPITLANE_RELAX_LATENCY=ON` to the configure step before running `ctest`; the default strict build enforces the tick-to-trade ceiling and expects the quiet-host setup in [doc/HOST_TUNING.md](doc/HOST_TUNING.md). For address and undefined-behavior checks, configure a second tree with `-DPITLANE_SANITIZE=ON`. Install with `cmake --install build --prefix /opt/pitlane`.

### T2T benchmark

The project has exactly one standard T2T: the production `--mp` console topology (`trading_t2t_mp`, MD shard publish → TD gateway receipt), driven by [scripts/t2t_bench.py](scripts/t2t_bench.py). The standard T2T probe mode explicitly excludes paper quote forwarding: it skips the `kPaperReader` `desk->quotes` publish, while non-T2T production paper topologies keep that fanout. Report delivery and paper matching remain outside the measured span. Definition, protocol, environment, gates, and history live in [doc/T2T_BENCHMARK.md](doc/T2T_BENCHMARK.md); the machine-readable baseline is [doc/benchmarks/t2t_baseline.json](doc/benchmarks/t2t_baseline.json).

Test environment: Ubuntu 26.04.1 LTS, kernel `7.0.0-56-generic`, root VM (`CapEff=000001ffffffffff`); Intel Core Ultra 5 225H, 8 logical CPUs (virtualized topology reports 8 sockets × 1 physical core), NUMA 0, no cpufreq governor interface, THP `never`, 75 hugepages (0 free), 8 MiB `RLIMIT_MEMLOCK`; GCC 15.2.0 `Release` (`-O3 -DNDEBUG`), `PITLANE_ENABLE_PERF=ON`, `LTO=ON`, `NATIVE=ON`, `RELAX_LATENCY=ON`, `SANITIZE/PGO=OFF`. The shared virtualized host has host-scheduler jitter, so the baseline follows the host-tuning rule with the relax gates while still recording the actual nanosecond values; full environment metadata is in [doc/benchmarks/t2t_baseline.json](doc/benchmarks/t2t_baseline.json).

| Standard T2T | 2027-01-02 median (5 runs × 5 batches × 2000 samples) |
| --- | --- |
| `t2t` | p50 340 ns · p90 684 ns · p99 1766 ns · p999 2651 ns · raw p999 186980 ns · max 2751 ns · stalls 118 |

All five independent runs passed the relax gates; per-run p99 was 1698 / 1766 / 1769 / 1934 / 1759 ns, all five runs at or below 2 µs, with a median p99 of 1766 ns. The T2T path is unchanged from the slot-layout round (large quote slots keep the publish word, hot body prefix and probe timestamp on one line; small intent slots keep body and publish word together; producers write-prefetch the next slot's second line; OMS does duplicate check/insert/lookup/remove in one hash probe; tag generation avoids localtime and modulo division; the cash budget skips division when the multiplier is one). This round re-measured on the same shared host after the logging module non-core design adjustments; p50 335→340 ns, p99 1880→1766 ns, and p999 2617→2651 ns, with all runs below 2 µs. Host preemption still pushes `raw_p999` to 187 µs (`max` 2751 ns). On a dedicated host rerun the strict build (`cmake -S . -B build-strict -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON`, then `scripts/t2t_bench.py --build build-strict --runs 5`). On virtualized topologies the T2T probe uses all online CPUs (`pinned_cpus=0..7`). Log persistence is outside the measured span and the hot path only enqueues into the lock-free sharded ring.

```bash
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON
cmake --build build-perf -j --target pitlane_trading pitlane_trading_test_t2t_mp
python3 scripts/t2t_bench.py --build build-perf --runs 5 --out doc/benchmarks/t2t_baseline.json
```

Strict-build gates: p99 ≤ 2 µs, p999 ≤ 5 µs; shared/virtualized hosts or sanitizer builds use `-DPITLANE_RELAX_LATENCY=ON` (50 ms/100 ms) or `-DPITLANE_SANITIZE=ON`; host tuning is in [doc/HOST_TUNING.md](doc/HOST_TUNING.md).

### Order-book replay and mutation/query benchmark

`pitlane_book_bench` benchmarks the L3 order book with real `.mbo` tape replay (`--mbo-tape`) or the fixed, versioned `equity_mbo_v1` profile (`ReplayProfile`/`replay_generate`): fixed seed, 42/33/12/13 add/cancel/modify/trade mix, burst/normal/quiet arrival gaps, geometric touch depth, full/partial trades, and deterministic FNV stream/state/sink fingerprints. It measures mutations (`add`/`cancel`/`modify`/`trade`) and queries (`best`/`depth`/`metrics`/`level`, default 2 queries per mutation, 1:2 mix), including the new one-pass `OrderBook::metrics` (`BookMetrics`: best, per-side depth/levels, spread, mid, imbalance ppm), and gates invariant, zero rejects, event/query mix, tape roundtrip, and p99 (1000 ns mutation / 500 ns query strict; 20 ms / 10 ms under relax/sanitize). `pitlane_trading_bench` `feed_apply` now replays the same profile through `MboFeed::apply` instead of an add/cancel loop. Definition, protocol, baseline, and history are in [doc/BOOK_BENCHMARK.md](doc/BOOK_BENCHMARK.md); the machine-readable baseline is [doc/benchmarks/book_baseline.json](doc/benchmarks/book_baseline.json).

| Operation (100k events, 200k queries, 5-run median) | p50 ns | p99 ns |
| --- | ---: | ---: |
| `mutation_all` (add/modify/cancel/trade) | 39 | 113 |
| `query_all` (best/depth/metrics/level) | 48 | 173 |

```bash
cmake --build build -j --target pitlane_book_bench
python3 scripts/book_bench.py --build build --runs 5
```

### Logging benchmark

The logging benchmark uses a standalone workspace outside the repository (currently `/root/logbench`) to compare against external logging libraries under the same workload, host, and driver script. The standalone project contains third-party source copies, adapters, and the full comparison report so that third-party code is not vendored into the core repository; the repository keeps the mechanism, scenario definitions, statistics, reproduction commands, and pitlane-side baseline in [doc/LOG_BENCHMARK.md](doc/LOG_BENCHMARK.md). It covers `latency_burst`, `latency_single`, `disabled`, and `throughput` (1/4 threads, one six-field `order_accept` template, `-O3 -DNDEBUG -march=native`, five-round medians); latency measures only the `log()` call, while throughput records producer time, backend drain, CPU, peak RSS, output bytes, and drops.

| Log benchmark (2027-01-02, 5-round medians) | pitlane `WireLog` |
| --- | --- |
| `latency_burst` 1T / 4T (mean / p50 / p99, ns) | 82.3 / 73.7 / 152.6; 83.1 / 69.0 / 178.7 |
| `latency_single` 1T / 4T (mean / p50 / p99, ns) | 166.0 / 89.0 / 806.8; 174.7 / 141.1 / 549.0 |
| `disabled` (mean / p50 / p99, ns) | 0.689 / 0.652 / 0.677 |
| `throughput` 1T / 4T (total ms / producer ms / rec/s / RSS KB) | 122.9 / 24.4 / 8.14M / 58,832; 468.0 / 53.8 / 8.55M / 218,556 |

```bash
cd /root/logbench
cmake --build build/pitlane -j8 --target pitlane
cmake --build build/bench -j8 --target bench_pitlane
python3 run_bench.py --rounds 5
```

### Columnar market-data layer (tickcol)

`tickcol/` provides the optional columnar market-data layer outlined in [doc/TICKCOL.md](doc/TICKCOL.md): a self-describing zstd-block columnar file store (`TickStoreWriter/Reader`) with per market/instrument/frequency partition paths, append versions, column projection, time-range block skipping and fail-closed payload hash/corruption checks; 64-byte-aligned `TickFrame`/`TickFrameView` and a lock-free published-prefix `TickEngine`; in-library operators (`tickcol_bars`, `tickcol_sma`, `tickcol_ema`, `tickcol_quote_stats`); standardized feature tensors (`TickFeatureBuilder`/`TickTensor`, `.npy` export, reusable build scratch); memory-mapped raw quote transcode with strict exchange timestamps, zero-copy column writes (`I64x8`/`I32x6`) and custom venue layouts via `TickRawDecoderTable`; and `TickReplicaSet` async/semi-sync row-log replication over the existing `ReplicaLog`. `PITLANE_ENABLE_TICKCOL` (default ON) creates the `pitlane_tickcol` interface target that carries the zstd `dl` dependency; core `pitlane` no longer links `dl`, and `-DPITLANE_ENABLE_TICKCOL=OFF` builds core/trading without the module. `tickcol/catalog.hpp` adds immutable dataset snapshot manifests (content/prefix/schema digests, parent lineage, atomic save/load, integrity verification, add/remove/change diff and snapshot-isolated reads at the pinned version/time range). `pitlane-trading/tickcol_research.hpp` provides the `TickResearchPipeline` bridge (`DepthSnap`/`RawFrame` to canonical quotes, engine/store append, bars/stats/features) covered by `trading_tickcol_research`. `pitlane-trading` links the built-in tickcol adapter into the trading console by default: the Data page operates catalog snapshots, CSV import, bars/quote stats and feature export, while `include/pitlane/tickcol/adapter.hpp` defines the pluggable adapter contract so an external tickcol-like shared library selected by `tickcol.conf` reuses the same console API and pages. `pitlane_tickcol_bench` validates it on quotes projected from the fixed `equity_mbo_v1` profile (or `--raw-file`) with a 1:2 mixed write/query load, zstd store roundtrip/projection/range and raw pump; `scripts/tickcol_bench.py` records/gates [doc/benchmarks/tickcol_baseline.json](doc/benchmarks/tickcol_baseline.json). CPU kernels and contiguous tensor/`.npy` outputs are included; CUDA/GDRCopy runtime support is a separate optional target for GPU hosts.

```bash
cmake --build build -j --target pitlane_test_tickcol pitlane_trading_test_tickcol_research pitlane_tickcol_bench
./build/pitlane_test_tickcol && ./build/pitlane_trading_test_tickcol_research
python3 scripts/tickcol_bench.py --build build --runs 5
cmake -S . -B build-no-tickcol -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_TICKCOL=OFF \
    -DPITLANE_BUILD_TESTS=OFF -DPITLANE_BUILD_TRADING=OFF -DPITLANE_BUILD_SHARED=OFF -DPITLANE_BUILD_CAPI=OFF
cmake --build build-no-tickcol -j --target pitlane
```

The default build uses `-O3`, LTO, `-march=native`, the no-runtime flags in `CMakeLists.txt` (`-fno-exceptions`, `-fno-rtti`, `-fno-semantic-interposition`, `-fno-plt`, `-fno-stack-protector`, `-fno-threadsafe-statics`, `-ffp-contract=fast`, `-fno-math-errno`), a 256-bit auto-vectorization cap (`-mprefer-vector-width=256`, `-mno-avx512f`), and now-bound RELRO linking (`-z now -z relro`). Use `-DPITLANE_NATIVE=OFF` and `-DPITLANE_LTO=OFF` for another CPU or a toolchain without IPO. Profile-guided builds cover the core library, `pitlane_trading`, the CTP adapter, tests, and the bench; reuse one build tree so GCC finds the `.gcda` files:

```sh
cmake -S . -B build-pgo -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON -DPITLANE_PGO=GENERATE
cmake --build build-pgo -j
./build-pgo/pitlane_trading_bench
(cd pitlane-trading && ../build-pgo/pitlane_trading --full conf/paper.conf)
cmake -S . -B build-pgo -DPITLANE_PGO=USE
cmake --build build-pgo -j
```

Train on the paths you care about; `USE` treats untrained code as cold instead of failing. On this container a profile from `trading_bench` plus a paper full run did not give a reproducible gain over the flags above, so PGO stays opt-in; measure on the target host before adopting it. Hot-path packed clears, copies, and price compares use SSE2/SSE4.2 and 256-bit AVX/AVX2 intrinsics with scalar fallbacks, and AVX-512 stays out. Desk mappings and `ByteArena` default to explicit huge pages (hugetlbfs / `MAP_HUGETLB`, no THP) with a fallback to ordinary pages; `thp_disable`, `hugepage_count_ensure`, `mem_lock_all`, and NUMA membind complete the setup. Warnings stay on and are errors.

One build produces `libpitlane.a` and `libpitlane.so` with position-independent objects, so the static library can be linked into another shared library; `-DPITLANE_BUILD_SHARED=OFF` skips the shared one. Install places headers under `include/pitlane`. Link other programs with `-lpitlane` and make the shared object reachable at run time.

`pitlane_trading` is the runnable program: `--full` runs the paper center (add `--web PORT` for the console), `--serve` keeps a live console resident for manual and algo orders, `--backtest` replays a tape, `--research` sweeps the factor grid, `--record` writes a CSV quote tape, `--record-block` writes a block tape per instrument for the Data tab, and `--mbo-feed FILE|UNIX_SOCKET|udp://GROUP:PORT` feeds depth into `--full`/`--serve` (pair it with `--mbo-feed-alt` for A/B lines, `--mbo-snapshot` for gap resync, and `--mbo-slots` for more instruments); see `pitlane-trading/README.md`. `pitlane_trading_bench` (built when `-DPITLANE_ENABLE_PERF=ON`) times the paper-center and MBO access paths and links no broker library.

## License

MIT. See `LICENSE`.
