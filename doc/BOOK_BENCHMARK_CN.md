# pitlane 订单簿回放与 mutation/query 基准

本文定义 pitlane L3 订单簿（`OrderBook`）与逐笔行情接入（`MboFeed`）的标准性能基准。目标是让每次订单簿、回放或行情接入改动都能用**固定事件模式**或**真实交易所原始逐笔 tape**复现，并同时度量两类业务操作以及各自比例：

- **mutation**：订单簿写操作（新增委托 `add`、撤单 `cancel`、改单 `modify`、成交 `trade`）。
- **query**：策略读操作（查最优盘口 `best`、查档位深度 `depth`、一次遍历计算盘口指标 `metrics`、查指定价位队列 `level`）。

机器可读基线保存在 [doc/benchmarks/book_baseline.json](benchmarks/book_baseline.json)，由 `scripts/book_bench.py` 采集和比较。单一随机事件流不能代表真实市场，因此真实 tape 回放是首选；没有 tape 时使用固定版本、固定种子、固定统计特征的 `equity_mbo_v1` profile，并锁定其 FNV 校验和。

## 1. 事件来源

### 1.1 真实 `.mbo` tape（首选）

```bash
./build/pitlane_book_bench --mbo-tape /path/to/session.mbo \
    --tick 1 --instrument 1 --json /tmp/real_book.json
```

- 输入是 `MboTapeWriter` 写出的标准 tape（`MboTapeReader` 读取），可按时间顺序混合 `SameKind::Mbo`、首段 `SameKind::Snap` 初始快照和后续周期快照；非 MBO 行、后续快照计入 `initial_snapshot_rows`/跳过统计而不重复写入增量流。
- 默认自动取第一条 MBO 的 `name` 作为 `--instrument`（可用参数覆盖）；tick 未指定时用所有价格差的最大公约数推导（`--tick` 可覆盖）；价格跨度必须落在 `OrderBook` 的 4096 tick 窗口内，否则直接报错而不是静默裁剪。
- `--events N` 可截取 tape 前 N 条增量；不传则回放整条 tape。
- 真实 tape 的校验和是 `stream_checksum`（事件序列 FNV）；`state_checksum` 仅在合成 profile 下与生成器校验，用于确认不同机器/构建下状态一致。
- 首次运行建议先记录该 tape 的基线：`python3 scripts/book_bench.py --mbo-tape /path/to/session.mbo --update-baseline --out doc/benchmarks/book_baseline_real_xxx.json`。之后同一 tape 必须命中相同 `stream_checksum` 且不出现 `rejected`。

### 1.2 固定事件模式 `equity_mbo_v1`（无 tape 时的确定性基准）

`include/pitlane/book/replay_profile.hpp` 定义 `ReplayProfile` 与 `replay_generate`。所有字段固定、无浮点、无堆分配生成器之外的操作；种子默认 `0x7069746c616e6531`（ASCII `pitlane1`），事件数、比例、间隔分布都写入基线 JSON，任何变化必须升级 profile 名称并重录基线。

默认 profile（`events=100000`，权重合计 100）：

| 维度 | 固定特征 |
| --- | --- |
| 事件类型 | add 42%、cancel 33%、modify 12%、trade 13% |
| add 方向 | 买/卖约各半（`rng.below(2)`），价格锚定当前 mid 的随机游走 ± 档位，靠近 touch 的档位概率更高（几何衰减）；`qty` 为 1..500 的分段整数分布，大部分为小单、少量大单 |
| 到达间隔 | burst 25%（5–60 µs）、normal（80–400 µs）、quiet 5%（300–2500 µs）；间隔套在事件时间上形成可重放的聚集/稀疏段，而不是均匀泊松 |
| cancel/modify | 80% 左右选靠近 touch 的 live 委托；cancel 直接移除；modify 12% 中同价增减量或跨档改价，改价不会穿过对手 touch |
| trade | 约 80% 选近 touch 委托，60% 全部成交（从簿中移除）、40% 部分成交（保留剩余量）；不会产生自成交或交叉盘口 |
| 价格/盘口 | `base_px=10000`、`tick=1`、窗口 `±` 由 `set_window`/`recenter` 自动维持；`max_live=1800 < OrderBook` 默认 2048 委托槽；生成的 `BookMetrics.spread` 始终 ≥ 0，`max_spread_ticks` 见基线 |
| 合法性与确定性 | 用 shadow `OrderBook` 实时校验每个事件必须 `apply` 成功，末尾检查 `invariant()`；相同 seed+events 的 `stream_checksum`、`final_state_checksum` 恒定，单测和基线双重锁定 |

生成器统计摘要（`ReplaySummary`）随基准一起输出：add/cancel/modify/trade 计数、买卖 add 计数、全成/部成计数、burst/quiet 间隔计数、最小/最大价格、最大价差、最终 live 委托与双边档位数。基准 gate 会检查比例误差（±3 个百分点）和模式非退化（burst/quiet/全成/部成/买卖双向/正价差都必须出现）。

## 2. 被测对象与两类操作

### 2.1 mutation（写）

每条 replay 事件都会按 `BookAct` 路由到 `OrderBook::apply`，并在 `CycleProbe` 内单独计时：

| mutation 类别 | 对应事件 | 默认占比（事件） |
| --- | --- | ---: |
| `mutation_add` | 新增委托 | 42% |
| `mutation_cancel` | 撤单 | 33% |
| `mutation_modify` | 改单（同价改量/改价） | 12% |
| `mutation_trade` | 成交（全成/部成） | 13% |

此外，`include/pitlane/book/orderbook.hpp` 新增了 `BookMetrics` 与 `OrderBook::metrics(max_levels, out)` 查询原语：一次遍历 top N 档，返回双边最优价/最优量、各侧 N 档深度与档位数、`spread`、`mid_x2`、`crossed` 和 `imbalance_ppm`（买侧深度占比，百万分比，整数四舍五入；极端数量走十进制长除法避免溢出）。`price_index` 增加 `tick_size_==1` 快路径，省去逐事件的取模/除法。这些优化直接降低 mutation 与 query 的延迟，因此基准同时度量它们。

### 2.2 query（读）

默认每次 mutation 之后按固定比例执行 `query_per_mutation=2` 次 query，总操作比例即 mutation:query = 1:2（33.33% : 66.67%）；可用 `--query-per-mutation` 调整比例，输出 `mix.mutation_ppm/query_ppm` 记录实际比例。query 类别及默认权重：

| query 类别 | 调用 | 权重 |
| --- | --- | ---: |
| `query_best` | `OrderBook::best(bid, ask)` | 40% |
| `query_depth` | `OrderBook::depth(side, out, cap)` | 30% |
| `query_metrics` | `OrderBook::metrics(levels, BookMetrics&)` | 20% |
| `query_level` | `OrderBook::qty_at(side, px)` | 10% |

query 使用独立、确定性的 `ReplayRng(seed ^ 0xa5a5a5a5a5a5a5a5)` 生成 side/价位/深度参数，保证不同运行和不同 host 上查询序列一致；每次 query 的返回值都混入 `sink_checksum`，既防止编译器消除，也能发现 query 语义变化。warmup 阶段（默认前 5000 事件）同样执行 mutation+query 但不计入延迟/吞吐；由于 query RNG 独立，warmup 与正式段看到相同的查询分布起点。

## 3. 测量协议、输出与门限

- **构建**：默认 `Release`（默认开启 LTO/NATIVE），`PITLANE_BUILD_TESTS=ON` 会构建 `pitlane_book_bench` 并把 `book_bench` 注册进 CTest（`--events 20000 --warmup 2000 --quiet`，`RUN_SERIAL TRUE`）。
- **预热与计时**：warmup 前缀不计时；正式 replay 用 `CycleProbe`/`MagHist` 记录每次 mutation 与每次 query 的周期数，最后用 `CycleScale` 换算为 ns；同时用 steady_clock 记录整段墙钟，计算 events/s 与 ops/s。
- **分位口径**：`MagHist`/`LatReport` 给出 `p50/p99/p999/max`；延迟样本不足或 probe 校准失败会直接失败。
- **自校验**：`invariant=1`、`rejected=0`、`stream_checksum`、`state_checksum`（合成模式）、`sink_checksum`、事件/mutation/query 比例、profile shape、合成流经 `MboTapeWriter` 写入临时 `.mbo` 再由 `MboTapeReader` 读回的 `tape_roundtrip`。
- **通过门限**：

| 构建 | mutation_all p99 | query_all p99 | 其他 |
| --- | ---: | ---: | --- |
| 严格 Release（默认） | ≤ 1000 ns | ≤ 500 ns | 校验和/比例/模式/invariant/roundtrip 全过，rejected=0 |
| `PITLANE_RELAX_LATENCY=ON` / `PITLANE_SANITIZE=ON` / Debug | ≤ 20 ms | ≤ 10 ms | 同上，仅放宽延迟上限 |

基线脚本 `scripts/book_bench.py` 默认跑 5 次独立进程（`--quick` 1 次），取吞吐与各操作 p50/p99/p999 中位数，并要求 5 次的 `stream_checksum`/`state_checksum`/`sink_checksum` 与 counts 完全一致。与 `doc/benchmarks/book_baseline.json` 比较时：协议参数一致则强制校验和、counts、profile_shape 精确匹配，且吞吐 ≥ 基线 0.5×、`mutation_all`/`query_all` p99 ≤ 基线 2.5×；协议参数不同（例如 `--events 20000` 或换 tape）会显式打印 `baseline_skipped (protocol differs...)`，不会静默当作通过。

## 4. 当前基线与多环境对比（2027-01-01，Release）

### 4.1 多环境基线对比

| 环境 / 主机标识 | CPU / 虚拟化 / 构建 | mutation_all p50 / p99 / p999 (ns) | query_all p50 / p99 / p999 (ns) | 吞吐 ops/s（events/s） | 校验和 / 自检 | 结论 / 记录 |
| --- | --- | --- | --- | ---: | --- | --- |
| 环境 A：共享 VM `ubuntu-260401-dev`（[book_baseline.json](benchmarks/book_baseline.json)） | Intel Core Ultra 5 225H，8 逻辑 CPU，共享虚拟机；Ubuntu 26.04.1 / 7.0.0-56-generic；GCC 15.2.0 Release | 28 / 65 / 225 | 30 / 69 / 112 | 16.49M（5.50M） | stream `9459817545103707044` / state `17543242415986953524` / sink `1793356679420571484`；invariant/rejected=0/tape roundtrip 通过 | 通过严格门限；基线 JSON 录制于提交 `a7b5ea3`（脏工作树记录） |
| 环境 B：本机 `zhangzhixuan2004`（[book_baseline_zhangzhixuan2004.json](benchmarks/book_baseline_zhangzhixuan2004.json)） | Intel Xeon E5-2667 v2，32 逻辑 / 16 物理核，2 socket / 2 NUMA，Docker 容器；Ubuntu 20.04.6 / 5.4.0-216-generic；GCC 9.4.0 Release，`RELAX_LATENCY=ON` | 27 / 53 / 77 | 31 / 106 / 116 | 13.86M（4.62M） | 同上三项校验和完全一致；invariant=true、rejected=0、tape_roundtrip=true | 通过严格门限；与本机对共享 VM 基线的比较 `compared=true, ok=true`；提交 `67dc346` |

### 4.2 环境 A：共享 VM（`book_baseline.json`）

- 主机：Ubuntu 26.04.1 LTS，内核 `7.0.0-56-generic` x86_64，Intel Core Ultra 5 225H，8 逻辑 CPU（共享虚拟机，未隔离核），无 cpufreq governor 接口，THP `never`；GCC 15.2.0 `Release`，`LTO=ON`、`NATIVE=ON`、`RELAX=OFF`、`SANITIZE=OFF`。
- 命令：`python3 scripts/book_bench.py --update-baseline --events 100000 --warmup 5000 --runs 5`。
- 协议：`equity_mbo_v1`，seed `8100133413642462513`，100000 mutation 事件 + 200000 query（1:2），warmup 5000。
- 校验和：`stream_checksum=9459817545103707044`，`state_checksum=17543242415986953524`，`sink_checksum=1793356679420571484`。
- 模式摘要：add 42025 / modify 11972 / cancel 33076 / trade 12927；trade 全成 7702 / 部成 5225；burst 25097 / quiet 5043；add 买 20879 / 卖 21146；`max_spread_ticks=10`；最终 live 1247，bid/ask 档位 20/44。

| 操作 | n | p50 ns | p99 ns | p999 ns |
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

中位吞吐（5 次独立进程）：约 16.49M ops/s，5.50M events/s（整段 100000 mutation + 200000 query 约 18.2 ms）。`max_ns` 只受共享主机抢占影响（个别样本到 10–145 µs），门限使用 p99，不依赖孤立尖峰。

同一 profile 也被 `pitlane_trading_bench` 的 `feed_apply` 复用：`time_feed()` 不再手写 add/cancel 交替循环，而是把 `equity_mbo_v1` 流经 `MboFeed::apply`（首 256 条预热、200000 条 burst + 2000 条探针样本），输出中包含 `profile=equity_mbo_v1 events=212000 stream_fnv=...`，使逐笔接入压测与订单簿基准共享同一固定事件模式。

### 4.3 环境 B：本机 `zhangzhixuan2004`（`book_baseline_zhangzhixuan2004.json`）

- 主机：Ubuntu 20.04.6 LTS，内核 `5.4.0-216-generic` x86_64，Docker 非特权容器（`CapEff=0`，共享宿主机 16 物理核 / 32 线程双 NUMA）；Intel Xeon E5-2667 v2 @ 3.30 GHz（SSE4.2 + AVX），32 逻辑 CPU，2 socket × 8 物理核，NUMA 0-1；governor `powersave`，THP `madvise`，显式大页 0，`RLIMIT_MEMLOCK` 64 KiB。
- 构建：`Release`，GCC 9.4.0，`build-perf`，`PITLANE_RELAX_LATENCY=ON`、`LTO=ON`、`NATIVE=ON`、`SANITIZE=OFF`；实测延迟同样低于严格 Release 门限（mutation_all p99 53 ns ≤ 1000 ns，query_all p99 106 ns ≤ 500 ns）。
- 命令与协议：`python3 scripts/book_bench.py --build build-perf --runs 5 --events 100000 --warmup 5000 --out doc/benchmarks/book_baseline_zhangzhixuan2004.json`；`equity_mbo_v1`，seed `8100133413642462513`，100000 mutation + 200000 query，warmup 5000；校验和、counts 与 mode 摘要与共享 VM 完全一致。
- 吞吐：5 次独立进程中位 13.86M ops/s、4.62M events/s（整段约 21.65 ms）。
- 与共享 VM 基线比较：脚本默认比较逻辑保持不变，本机输出记录 `baseline_check.compared=true, ok=true`，无校验和/counts/profile_shape/吞吐/p99 差异；新记录另存为 `book_baseline_zhangzhixuan2004.json`，原 `book_baseline.json` 保持为共享 VM 基线。

| 操作 | n | p50 ns | p99 ns | p999 ns |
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

同一轮 `build-perf` 下 `pitlane_trading_bench`（`feed_apply` 固定 `equity_mbo_v1` 流）在本机输出 `rate=3.75M/s`、`feed_apply_lat_ns p50=252 p99=291 max=13170`，`stream_fnv=17979016655203823984`，与 `pitlane_perf` 的 `3.69M/s`、`p50=252 p99=272` 一致。

## 5. 复现与更新基线

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target pitlane_book_bench
python3 scripts/book_bench.py --build build --runs 5 \
    --out /tmp/book_run.json --markdown /tmp/book_run.md
python3 scripts/book_bench.py --build build --quick   # 冒烟
```

重新录制基线（仅在确认 profile/host/编译选项变化后）：

```bash
python3 scripts/book_bench.py --build build --runs 5 --update-baseline
```

回归检查失败时脚本返回非零并打印具体 checksum/counts/吞吐/p99 错误；更新 `doc/benchmarks/book_baseline.json` 时需在下方历史记录表追加一行。

## 6. 历史

| 日期 | 变更 | 备注 |
| --- | --- | --- |
| 2026-12-31 | 初始标准：`equity_mbo_v1` 固定模式 + 真实 `.mbo` tape 回放 + mutation/query 混合基准 + `BookMetrics::metrics`/tick=1 快路径 + `pitlane_trading_bench` feed replay | 100k events / 200k queries，5 次独立运行中位 p99：mutation_all 53 ns、query_all 106 ns，通过严格门限 |
| 2027-01-01 | 本机复测（Intel Core Ultra 5 225H 8 vCPU、GCC 15.2.0，`equity_mbo_v1` 100k events / 200k queries，5 次中位数） | mutation_all p50 28 / p99 65 / p999 225 ns，query_all p50 30 / p99 69 / p999 112 ns，吞吐约 16.49M ops/s；`book_baseline.json` 更新为本机环境 |
| 2027-01-01 | 第二环境复测（`zhangzhixuan2004`，Intel Xeon E5-2667 v2 32 逻辑核 Docker 容器、GCC 9.4.0，`equity_mbo_v1` 100k events / 200k queries，5 次中位数） | mutation_all p50 27 / p99 53 / p999 77 ns，query_all p50 31 / p99 106 / p999 116 ns，吞吐约 13.86M ops/s；校验和与共享 VM 一致，默认基线比较通过；本机记录另存 `book_baseline_zhangzhixuan2004.json` |
