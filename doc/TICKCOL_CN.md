# pitlane 行情列式数据层（tickcol）

本文说明 `tickcol` 行情列式数据层的设计、存储格式、算子、原始行情接入、交易研究集成与性能基线。模块定位为**单节点 tick 年级、嵌入式、整数定点优先、读多写少的列式行情层**，强调可预测尾延迟与显式错误。

该模块通过 `PITLANE_ENABLE_TICKCOL` 作为可选目标 `pitlane_tickcol` 提供（默认 ON）：实时交易核心 `pitlane` 不依赖 zstd/dlopen 或浮点张量，关闭开关即可移除该模块的构建与测试。`pitlane-trading` 默认把内置 tickcol 适配器链接进交易控制台（`PITLANE_TRADING_TICKCOL=ON` 且存在 `pitlane_tickcol`），控制台通过统一适配器契约操作内置 tickcol 或外部同类型项目；同时保留 `tickcol_research.hpp` 研究桥接。关闭内置模块后，外部适配器仍可通过同一套控制台页面与 API 使用。

## 1. 方案对照与新增模块

| 能力要求 | 既有基础设施 | tickcol 实现 | 适用边界 |
| --- | --- | --- | --- |
| 按市场/标的/频率分文件、列式二进制、追加写、块级压缩 | `study/block_tape.hpp`（`/PLTAPE01`，8 列 int64，不压缩，整块提交）；`study/parquet.hpp`（可选 Parquet/Snappy 互操作） | `tickcol/store.hpp`：自描述 schema（≤32 个 int64 列）、固定 1024 行块、每块每列独立 zstd 压缩、commit 版本、追加打开校验、列裁剪、时间范围块跳过、截断/损坏 fail-closed；`tickcol_store_path(root, market, instrument, freq)` 固化 `root/market/instrument/freq.tkc` 分区路径；扫描时一次读取块头+列元数据，读取时投影列数过半则一次读整块 payload，复用 `payload_buf_`/`col_buf_`，写块合并为一次 pwrite | zstd 通过 `libzstd.so.1` 动态加载，无编译期依赖；打开 zstd 文件时库缺失直接失败，不静默退化为不压缩；payload 哈希在读取时校验，损坏字节 fail-closed；追加时时间戳回退直接拒绝 |
| 内存展开为原生未压缩列、64 字节对齐支持 SIMD | `OrderBook`/`BlockTape` 为定长结构；`util/simd.hpp` 已有 i64 向量辅助 | `tickcol/columnar.hpp`：64 字节对齐的 `TickBuffer`/`TickFrame`/零拷贝 `TickFrameView`，按列连续；`tickcol/ops.hpp`：`tickcol_slice_bounds`、`tickcol_bars`、`tickcol_sma`、`tickcol_ema`、`tickcol_quote_stats` 全部按列循环，使用 `PITLANE_INLINE`/顺序访问/复用输出缓冲，编译器可在 `-O3 -march=native` 下自动向量化 | 当前内核是整数域（价格/数量/时间戳/整数 EMA）；浮点只出现在 AI tensor 边界 |
| 算子内置、读写混合 | 订单簿侧已有 `BookMetrics::metrics` 一次遍历查询（`book/orderbook.hpp`）；T2T/book 基准 | `tickcol/engine.hpp`：`TickEngine` 预分配列数组 + release/acquire 发布前缀，单写者无锁写入、读者零拷贝切片查询；`tickcol/ops.hpp` 提供切片聚合/OHLCV、SMA/EMA、盘口 spread/mid/imbalance；`tickcol_bench` 以默认 1 写:2 查的固定比例混合压测 | 写入采用追加 tick；`append_decoded` 让协议解码直接写列槽；无 SQL/查询 DSL |
| GPU 分阶段演进、GDRCopy、特征张量 | 无 GPU 依赖 | `tickcol/tensor.hpp`：`TickFeatureBuilder`/`TickTensor` 标准化特征工程算子（原始值、spread、mid、imbalance、收益 ppm、SMA、EMA），输出 64 字节对齐、行主序 float32 张量，`write_npy` 直接写 NumPy v1.0 `.npy`（PyTorch/JAX/NumPy 可直接加载）；`TickTensor::allocate` 复用输出张量，`tickcol_build_features` 支持调用方传入 64 字节对齐临时列 `scratch/scratch_rows` 复用，避免每次查询分配临时缓冲 | 当前实现覆盖 CPU 内核与连续张量布局，可直接作为 pinned/GDRCopy 搬运的输入；CUDA/GDRCopy 运行时需要 GPU 环境，在独立的可选目标中接入 |
| 多市场原始行情协议转码、严格原始时间戳回放、零拷贝 | `MboTape` 支持真实 `.mbo` tape 回放；`pitlane-trading/adapters/ctp`、`xtp` 在交易侧把 SDK 行情解码为中性 `RawFrame`/`DepthSnap` | `tickcol/raw_ingest.hpp`：`TickRawQuoteWriter/Reader` + 两种中性原始布局 `I64x8`、`I32x6`，`mmap` 原始文件后按帧直接写入 `TickEngine` 列槽（`append_decoded`，无中间行数组）；严格校验原始 `exchange_us` 非递减，回退直接失败且不发布坏行、保留已发布前缀；`TickRawDecoder`/`TickRawDecoderTable` 允许为交易所自定义布局注册解码器，`TickRawQuoteWriter::open_custom/append_raw` 写自定义帧、`TickRawQuoteReader::open(path,&table)` 读取；测试覆盖两种内置布局与自定义 16 字节布局转码后的 canonical quote 行与校验和 | CTP/XTP 的 SDK 字段映射位于 `pitlane-trading/adapters`（依赖厂商 SDK），可在该边界注册自己的 `TickRawDecoder`；其他交易所按相同方式扩展 |
| 多副本、增量事务日志、异步/半同步复制、副本可读计算 | `net/replicate.hpp` 提供 `ReplicaLog`（固定容量日志、quorum 提交、apply）；`cluster/raft.hpp`、`cluster/wal.hpp`、`desk/wal.hpp` 提供共识/持久 WAL | `tickcol/replica.hpp`：`TickReplicaSet` 以一行/一事务 `TickReplicaRow` 为单位驱动 `ReplicaLog`，`Async`（quorum=1 立即提交）与 `SemiSync`（等待 follower match 达到 quorum=2 才提交），follower 应用相同行并可独立执行 `tickcol_bars` 等查询；单测验证 leader/follower 校验和与查询结果一致 | 当前覆盖引擎层事务语义与进程内副本验证；跨机传输、半同步 ack 时钟与持久 WAL 复用既有 `net`/`cluster` 层，需在真实网络环境单独建立微秒级基线 |
| 标准化性能验证：真实流/固定模式、读写混合、噪声控制、可复现 | `pitlane_t2t_bench`、`pitlane_book_bench` 已有固定 `equity_mbo_v1` 模式与基线 gate；`scripts/book_bench.py`；`host/affinity.hpp`、`HOST_TUNING` 文档 | `pitlane_tickcol_bench`：默认从固定 `equity_mbo_v1` MBO 回放投影出 quote 列（固定价格/到达/成交模式），支持 `--raw-file` 真实原始行情回放；测混合读写、列存 zstd 写/读/投影/范围、零拷贝原始转码；`--pin-cpu` 支持绑核；输出 p50/p99/p999/max、吞吐、压缩比与校验和；`scripts/tickcol_bench.py` 记录/比较 `doc/benchmarks/tickcol_baseline.json` | 本仓库基线覆盖自身固定协议，协议与实测结果见 5.1/5.2 |

### 1.1 可选模块边界与 pitlane-trading 集成

- 根 `CMakeLists.txt` 新增 `PITLANE_ENABLE_TICKCOL`（默认 `ON`）并创建 INTERFACE 目标 `pitlane_tickcol`（携带 `Threads` 与 `${CMAKE_DL_LIBS}`）；核心 `pitlane` 目标不再链接 `dl`。关闭后 `pitlane_test_tickcol`、`pitlane_tickcol_bench`、`pitlane_test_tickcol_shared` 不注册，核心库与交易控制台仍可独立构建；CI 的 `tickcol_off` job 专门验证 `-DPITLANE_ENABLE_TICKCOL=OFF`。
- `pitlane-trading/CMakeLists.txt` 新增 `PITLANE_TRADING_TICKCOL`（默认 `ON`）：当 `TARGET pitlane_tickcol` 存在时把 `pitlane_tickcol` 链接进 `pitlane_trading_core` 并定义 `PITLANE_TRADING_HAS_TICKCOL=1`，主程序 `pitlane_trading` 直接携带内置 tickcol 适配器，同时构建 `trading_tickcol_research` 研究测试；设置 `-DPITLANE_ENABLE_TICKCOL=OFF` 或 `-DPITLANE_TRADING_TICKCOL=OFF` 时主程序不包含内置实现，但仍可通过外部适配器使用控制台。
- `pitlane-trading/tickcol_research.hpp` 提供 `tickcol_quote_from_depth_snap`、`tickcol_quote_from_raw_frame` 与 `TickResearchPipeline`：把 `DepthSnap`/`RawFrame` 转为 canonical quote 行，校验时间戳非递减/容量/无效盘口，单次写入 `TickEngine` 并在启用时镜像追加到 `.tkc` 列存，提供 bars/quote stats/特征张量与 `.npy` 输出。集成测试 `pitlane-trading/tests/tickcol_research_check.cpp` 覆盖 store 与引擎校验和一致、范围/投影、只追加版本、特征张量、原始帧、非法盘口、时间戳回退与容量上限。

### 1.2 控制台接入与可插拔适配器

- 公共适配器契约位于 `include/pitlane/tickcol/adapter.hpp`（命名空间 `pitlane::tickcol`），定义 `Adapter` 接口、`AdapterInfo`、`Partition`、`BarRequest`/`Bar`、`QuoteStatsRequest`/`QuoteStat`、`FeatureRequest`/`FeatureResult`、`ImportRequest`/`ImportResult` 以及能力位 `kCapCatalog`/`kCapBars`/`kCapQuoteStats`/`kCapFeatures`/`kCapImport`/`kCapPinnedRead`。外部项目实现 `Adapter` 并导出 `pl_tickcol_adapter_abi`、`pl_tickcol_adapter_create`、`pl_tickcol_adapter_destroy` 三个 C 符号，使用兼容的 C++17 ABI 编译为共享库即可被控制台加载；示例见 `pitlane-trading/tests/mock_tickcol_adapter.cpp`。
- 控制台侧实现位于 `pitlane-trading/ops/tickcol_ops.hpp`（适配器加载与热替换、配置持久化、后端无关的目录快照与 `.npy` 导出）和 `pitlane-trading/ops/tickcol_builtin_adapter.hpp`（内置适配器：包装 `tickcol_catalog_build`、`TickStoreReader/Writer`、`tickcol_bars`、`tickcol_quote_stats`、`tickcol_build_features`）。
- `tickcol.conf` 与 `ops.conf` 同目录，支持 `adapter`（`builtin` 或共享库路径）、`root`（数据根目录或外部适配器 DSN）、`options`（透传给适配器）、`catalog`（快照文件路径）。缺省 `root` 为 `<ops.conf 目录>/tickcol`，缺省 `catalog` 为 `<work_dir>/tickcol_snapshot.tsv`（无 `work_dir` 时为 `<ops.conf 目录>/tickcol_snapshot.tsv`）。`POST /api/tickcol/config` 原子写入配置并重新加载适配器；新适配器加载或配置校验失败时保留旧适配器。
- 控制台“数据”页新增“行情列存与适配器”面板，支持查看适配器状态/能力、修改配置、扫描目录、生成/校验/对比快照、导入行情 CSV、查询 K 线/盘口统计、预览与导出特征 `.npy`。外部适配器按能力位声明支持的方法；未声明 `kCapImport` 或 `kCapFeatures` 时控制台禁用对应按钮并返回明确错误。
- 通用快照文件记录适配器 id、根路径、创建时间以及每个分区的市场/标的/频率/版本/块数/列数/行数/字节数/时间范围/摘要/结构/位置，并用整文件 FNV 校验；加载、校验和对比 fail-closed，快照记录的后端 id 与当前适配器不一致时拒绝校验。快照比较按精确状态报告新增、删除和字段变化。
- 统一控制台（`multisys`）沿用数据源系统选择器：`/api/tickcol/*` 的 GET/POST 均路由到当前数据源系统，切换系统时刷新适配器状态与目录；每个系统使用自己的 `tickcol.conf`、数据根目录、快照和外部适配器路径，均在该系统本机解析且不跨系统合并。远端系统经 `/api/remote/<id>/api/tickcol/*` 代理时，本地权限映射与本地路由一致（GET 需行情权限，POST 需网关权限）。独立控制台和嵌入模式直接使用本系统 API，页面与交互保持一致；中英文界面、权限按钮禁用与能力位禁用均按同一套前端逻辑处理。
- 控制台接口默认只读需要 `kPermMarket`，修改配置/导入/生成快照/导出特征需要 `kPermGateway`；所有操作均在控制台冷路径执行，不进入交易热路径。

## 2. 存储格式与内存布局

### 2.1 分区文件（`tickcol/store.hpp`）

- 路径约定：`<root>/<market>/<instrument>/<freq>.tkc`（`tickcol_store_path` 拒绝路径分隔符/空白）。
- 文件头 2048 字节：魔数 `PLTKC001`、版本、固定块行数 1024、列数与官方 schema（列名 24 字节 + 类型，最多 32 列 int64）、压缩方式 `None=0/Zstd=1`、压缩级别。
- 块：64 字节头（魔数 `PLTKCBLK`、块序号、行数、首尾时间戳、payload 字节数、列数、压缩方式）+ 32×16 字节列元数据（压缩/原始长度、压缩 payload 的 FNV 校验）+ 连续压缩 payload。每列独立 zstd 块，读取某列只需 pread 该列压缩字节。
- 提交：64 字节 `PLTKCCMT` 记录（版本号、累计块数/行数、结束偏移、首尾时间戳、记录校验）。块写入后必须由 commit 发布；打开时扫描并校验块/提交，尾部存在未提交块或任意截断、哈希错误都失败。
- 追加：`TickStoreOptions{append=true}` 重新打开已有文件，校验 schema/压缩方式一致，定位到最后一个 commit 末尾继续写新块和新版本；旧版本只读不变（单测验证 v1 在 v2 追加后校验和不变）。
- 读取：`TickStoreReader::read_all/read_range` 支持时间范围 `[since, until]` 与列投影；按块头首尾时间戳跳过无关块，块内对解码后的 timestamp 列二分，只解码被投影列；扫描打开时一次 pread 读取 64B 块头 + 512B 列元数据；单块解码时若投影列（含 timestamp）压缩字节合计过半则一次 pread 整块 payload，否则按列 pread；成员 `payload_buf_`/`col_buf_` 跨块/跨调用复用，避免每列堆分配。`blocks_read()/columns_read()` 暴露读放大指标。每次列解码都对压缩 payload 做 FNV 校验，篡改 payload 字节在读取阶段 fail-closed；追加打开后若新行时间戳早于已提交末行则拒绝。

### 2.2 内存与算子（`tickcol/columnar.hpp`、`tickcol/ops.hpp`、`tickcol/engine.hpp`）

- `TickFrame` 每列 `TickBuffer` 由 `posix_memalign(64)` 分配；`TickFrame::init` 对相同 schema 复用已有列缓冲，`TickTensor::allocate` 复用输出张量，避免每次算子调用重新分配；`tickcol_build_features(..., scratch, scratch_rows)` 允许复用调用方的 64 字节对齐 float 临时列（`scratch_rows >= rows`），测试验证与内部临时缓冲结果一致且重复调用稳定。
- `TickEngine`：预分配容量，`published_` 原子行数用 release 发布，读者用 acquire 读取稳定前缀并取 `TickFrameView` 切片；`append_decoded` 让原始协议解码器直接写入列槽，写完后才发布。
- 算子：`tickcol_bars`（OHLCV + 成交额，溢出检查、非法行情跳过/失败策略明确）、`tickcol_sma`/`tickcol_ema`（整数定点、溢出 fail-closed、输出缓冲复用）、`tickcol_quote_stats`（一次遍历输出 spread/mid_x2/imbalance ppm，与订单簿 imbalance 同样的无溢出计算）。

### 2.3 数据集快照与目录（`tickcol/catalog.hpp`）

- `tickcol_catalog_build` 扫描 `<root>/<market>/<instrument>/<freq>.tkc`，为每个分区记录 schema 摘要、已提交版本、已提交前缀字节数、前缀 FNV 摘要、`commit_bytes`、首尾时间戳与行数，按分区键排序后计算确定性内容摘要，输出不可变快照清单 `TickDatasetManifest`（`dataset_id` 为 16 位十六进制内容摘要，可带 `parent_id` 记录父快照来源）。
- `tickcol_catalog_save/load` 使用带整文件 FNV 校验的文本清单并原子替换（临时文件 + fsync + rename）；截断、校验不符、行格式非法或 `parts` 数量不一致均 fail-closed。
- `tickcol_catalog_verify` 校验分区存在性、前缀长度/摘要、schema 与钉住版本的行数；后续追加只增长文件尾部，旧快照的前缀摘要仍有效。`tickcol_catalog_diff(prev, cur)` 输出增删改分区、行数增量与修改掩码（`Rows/Range/Digest/Schema`）。
- `tickcol_catalog_select` 按市场/标的/频率与闭区间时间范围筛选与快照分区重叠的条目；`tickcol_catalog_read` 用快照记录的版本号调用 `TickStoreReader::read_range(version, ...)`，即使文件已追加也返回快照时刻的钉住版本与投影列，实现快照隔离查询。`TickStoreReader::committed_bytes()` 暴露打开时最后提交版本的结束偏移，供清单记录前缀边界。

## 3. 特征张量与 AI/GPU 边界

`TickFeatureBuilder` 组合特征 `Raw / Spread / Mid / Imbalance / ReturnPpm / Sma / Ema`，`tickcol_build_features` 将列式整数行情转换为 `TickTensor`（float32、行主序、64 字节对齐、带特征名）。预热期不足的返回值使用 quiet NaN，避免把 0 当有效特征；非法列号/非正周期等在构建阶段显式失败，SMA/收益等整数运算溢出 fail-closed。构建支持可选 `scratch/scratch_rows` 复用临时列，基准与交易管线都使用预分配 scratch。`write_npy` 输出标准 `.npy` v1.0，可直接被 NumPy/PyTorch/JAX 读取。

GPU/GDRCopy 接入路径（面向 GPU 主机）：
1. host 张量由当前 `TickTensor` 连续布局直接注册 pinned 内存，后续 `cudaHostRegister` + GDRCopy 将设备指针直连；
2. 批量因子/特征函数按列式输入 + `[rows, features]` 输出，保持当前算子语义与校验和可对比；
3. 演进到 kernel 内原位计算/行情全链路流式时，仍以同数据同特征、CPU/GPU 结果一致作为门限。

## 4. 复制与原始接入

- `TickReplicaSet`（`tickcol/replica.hpp`）把每行写作为一条增量事务，使用 `ReplicaLog<TickReplicaRow, 2048>`；`Async` quorum=1、`SemiSync` quorum=2；follower 可提供相同的 `TickEngine::view()`/算子查询。真实部署中把 `ReplicaLog` 的复制传输接到既有 `cluster`/`net` 通道，WAL 使用既有 `cluster/wal.hpp`/`desk/wal.hpp`。
- `TickRawQuoteReader::pump`（`tickcol/raw_ingest.hpp`）对 mmap 的原始帧逐帧转码，`I64x8` 保留 `local_us`，`I32x6` 以 `local_us=exchange_us` 表示紧凑协议；任何 `exchange_us` 回退立即停止且不发布违规行、保留已发布前缀，不重排、不丢帧。
- 自定义交易所布局使用 `TickRawDecoderTable` 注册：

```cpp
bool decode_my_wire(const uint8_t* frame, uint32_t len, int64_t* const* out) noexcept;
TickRawDecoderTable table;
table.add(TickRawDecoder{3, 16, &decode_my_wire});  // layout id / frame bytes
TickRawQuoteWriter w;
w.open_custom(path, 3, 16, frames);
w.append_raw(frame, 16);
TickRawQuoteReader r;
r.open(path, &table);   // 未注册布局且非内置时显式失败
r.pump(engine);         // 解码直接写 TickEngine 列槽
```

- `pitlane-trading/tickcol_research.hpp` 的 `TickResearchPipeline` 封装了上述转换与写入：`init(capacity)`、`open_store(path, append)`、`ingest_depth(DepthSnap)`/`ingest_raw(RawFrame, day_base_us)`、`commit_store()`、`build_bars/build_quote_stats/build_features()`；无效盘口计入 `rejected_`，时间戳回退或容量耗尽计入 `errors_` 并 fail-closed；写 store 时先于引擎写入以保证行顺序一致。

## 5. 标准化性能验证与基线

### 5.1 协议

- 数据源：默认固定 `equity_mbo_v1`（与订单簿基准同源：固定种子、add/cancel/modify/trade 比例、burst/normal/quiet 间隔、近 touch 几何分布），经 shadow `OrderBook` 投影为 canonical quote 列；支持 `--raw-file PATH` 真实原始行情文件。**没有纯随机数据源。**
- 混合负载：默认 `query_per_write=2`（mutation:query = 1:2，实测 `mutation_ppm=333333/query_ppm=666666`）；写操作是向 `TickEngine` 追加 tick（直接列槽写），读操作按固定轮转各 25%：`query_bars`、`query_sma`、`query_quote_stats`、`query_features`，查询窗口默认最近 512 行。
- 其他阶段：列存 zstd 写+commit、全量读、6 列投影读、后半段时间范围读；10000 帧原始布局零拷贝转码。全部校验 checksum、行数、投影/范围内容和压缩比。
- 噪声控制：可用 `--pin-cpu N` 绑定进程到指定 CPU（失败即失败，不忽略）；其余主机噪声控制见 `doc/HOST_TUNING_CN.md`（关闭节能 governor、隔离核/中断等由运行环境执行）。
- 指标：平均/分位延迟（p50/p99/p999/max，`CycleProbe`/`MagHist`/`CycleScale`）、混合 ops/s、存储读写 ns 与压缩比、原始转码 ns；每项输出确定校验和。
- 基线：`python3 scripts/tickcol_bench.py --runs 5` 运行 5 个独立进程取中位数，与 `doc/benchmarks/tickcol_baseline.json` 比较：协议一致时强制 `stream_checksum/frame_checksum/sink_checksum`、混合计数与 store 校验精确匹配；吞吐不低于基线 0.5×，`write`/`query_all` p99 不超过基线 2.5×。协议不同会明确打印 `baseline_skipped`。

### 5.2 当前基线（2027-01-02，Release，单机参考）

- 主机：Ubuntu 26.04.1 LTS，内核 `7.0.0-56-generic` x86_64，Intel Core Ultra 5 225H，8 逻辑 CPU（共享虚拟机），无 cpufreq governor 接口；GCC 15.2.0 Release，LTO/NATIVE 启用，RELAX/SANITIZE 关闭。
- 命令：`python3 scripts/tickcol_bench.py --update-baseline --events 50000 --query-per-write 2 --window 512 --runs 5`
- 数据：`equity_mbo_v1` 50000 事件 → 49978 行 quote；混合写 24989、查询 49978（mutation_ppm=333333、query_ppm=666666，四个查询类各约 25%）；stream=`12888065886235325396`，frame=`165564043809377602`，sink=`5585214721423907731`。
- 中位吞吐：约 **839.2K ops/s**（约 89.3 ms 完成 24989 writes + 49978 queries，含测量读表与函数调用开销；共享主机负载会有波动，见基线 JSON）。
- 列存（zstd）：raw 3,198,592 → compressed 320,467 字节（约 10.02×，ratio_ppm=100190；本机 zstd 库版本与旧主机不同，压缩字节数略有差异，校验和与数据内容一致）；整段写+commit 约 10.96 ms，全量读约 12.40 ms，6 列投影读约 7.37 ms（只读 6/8 列），后半段范围读约 5.40 ms（24989 行，跳块生效）。
- 原始转码：10000 帧 `I64x8` 直接写入引擎列槽约 174 µs（约 57M 帧/s 解码级）。
- 延迟（5 次独立运行中位，ns）：

| 操作 | n | p50 | p99 | p999 |
| --- | ---: | ---: | ---: | ---: |
| `write` | 24989 | 19 | 1800 | 4984 |
| `query_bars` | 12495 | 900 | 2768 | 13286 |
| `query_sma` | 12495 | 416 | 1108 | 5536 |
| `query_quote_stats` | 12494 | 1038 | 2769 | 14398 |
| `query_features` | 12492 | 3048 | 8861 | 35473 |
| `query_all` | 49976 | 1038 | 7753 | 16614 |

基线在模块最终代码树上录制（基线 JSON 中的 `git` 记录录制时状态，随后随模块提交合并为单一提交）。严格 Release 门限：`write p99 ≤ 50 µs`、`query_all p99 ≤ 5 ms`（当前有充分余量）；`RELAX_LATENCY`/sanitize/Debug 为 500 µs / 50 ms。延迟受共享主机抢占影响，基线使用 p50/p99 与多进程中位数，不依赖孤立尖峰。

## 6. 构建、测试与基线复现

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target pitlane_test_tickcol pitlane_trading_test_tickcol_research \
    pitlane_trading_test_tickcol_adapter pitlane_tickcol_bench
./build/pitlane_test_tickcol
./build/pitlane_trading_test_tickcol_research
./build/pitlane_trading_test_tickcol_adapter
# 控制台适配器 API/页面测试（独立构建时在 pitlane-trading/build-trading 下运行）
# python3 pitlane-trading/tests/tickcol_console_check.py <pitlane_trading> pitlane-trading <mock_adapter.so>
./build/pitlane_tickcol_bench --events 50000 --json /tmp/tickcol.json
python3 scripts/tickcol_bench.py --build build --runs 5
python3 scripts/tickcol_bench.py --build build --pin-cpu 2 --runs 5   # 在隔离主机/容器允许时

# 关闭可选 tickcol 模块，仅构建核心交易库
cmake -S . -B build-no-tickcol -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_TICKCOL=OFF \
    -DPITLANE_BUILD_TESTS=OFF -DPITLANE_BUILD_TRADING=OFF -DPITLANE_BUILD_SHARED=OFF \
    -DPITLANE_BUILD_CAPI=OFF
cmake --build build-no-tickcol -j --target pitlane
```

测试覆盖（`tests/tickcol/check.cpp`、`pitlane-trading/tests/tickcol_research_check.cpp`）：
- schema/列帧/视图/切片、`TickEngine` 并发读写一致性、容量上限与原子发布；
- 算子 OHLCV/SMA/EMA/盘口统计、溢出 fail-closed、非法行情拒绝；
- 特征张量、`.npy` v1.0 头与尺寸、scratch 复用一致性、非法特征列/周期拒绝；
- zstd/None 列存往返、列投影/范围闭区间与读放大计数、v1 不可变追加、表结构校验、截断失败、payload 字节篡改 fail-closed、追加时间戳回退拒绝；
- `I64x8`/`I32x6`/自定义 16B 布局解码校验和与字段、mmap 自定义读取、未知布局失败、时间戳回退保留前缀；
- `TickReplicaSet` Async/SemiSync 校验和与查询一致；
- `TickResearchPipeline` 转换/store/引擎一致、bars/stats/features、`.npy`、append v2、原始帧、拒绝计数、时间戳回退与容量边界；
- 数据集目录：清单构建/确定性内容摘要、保存加载校验、追加后旧快照校验与钉住版本读取、增删改差异掩码、时间范围/维度筛选、清单截断/篡改与数据前缀篡改 fail-closed；
- 控制台适配器：内置 tickcol 的 CSV 导入/目录快照/校验/差异/K 线/盘口统计/特征导出，外部 mock 共享库适配器加载与热替换、能力位限制、配置持久化与失败回退、快照跨适配器拒绝、控制台 HTTP API 与页面/统一路由检查（`pitlane-trading/tests/tickcol_adapter_check.cpp`、`tickcol_console_check.py`）。

当前范围说明：
1. GPU/GDRCopy 运行时与 CUDA kernel：当前提供 CPU 内核、连续张量/`.npy` 输出；CUDA/GDRCopy 运行时需要 GPU 环境，在独立可选目标中实现。
2. 交易所厂商 SDK 协议：CTP/XTP 字段映射位于 `pitlane-trading/adapters`；库内提供中性原始布局转码、自定义解码器注册与零拷贝接入路径。
3. 跨机复制与持久 WAL 基线：`TickReplicaSet` 覆盖引擎事务与副本可读语义；跨机层复用既有 `ReplicaLog`/Raft/WAL，需在真实网络环境单独建立微秒级基线。
4. SQL/查询 DSL：模块采用嵌入式 C++ 算子接口，不引入解析器开销。

历史：

| 日期 | 变更 | 备注 |
| --- | --- | --- |
| 2026-12-31 | 初始 tickcol 模块：自描述列存 zstd 块压缩/投影/范围/追加版本、64B 对齐内存列引擎与无锁发布、OHLCV/SMA/EMA/quote stats 算子、float32 特征张量与 `.npy`、两种原始布局零拷贝转码、`TickReplicaSet` 异步/半同步语义、`pitlane_tickcol_bench` 固定模式混合基准与 `tickcol_baseline.json` | 50k profile 事件 / 49978 行，zstd ~10.09× |
| 2026-12-31 | 数据集快照目录：`tickcol/catalog.hpp` 不可变清单/校验/差异/快照隔离查询，`TickStoreReader::committed_bytes()` 记录已提交前缀边界 | 旧快照在追加后仍可校验并按钉住版本读取 |
| 2026-12-31 | 模块化与完善：`PITLANE_ENABLE_TICKCOL`/`pitlane_tickcol` 可选目标隔离 dl/zstd 依赖、核心无 dl；store 单次块前缀读/整块 payload/缓冲复用与 payload 哈希/追加时间戳拒绝测试；特征 scratch 复用与校验；`TickRawDecoderTable` 自定义布局与 `open_custom/append_raw`；`pitlane-trading/tickcol_research.hpp` 研究管线与 `trading_tickcol_research` 测试；CI 增加 `tickcol_off` job | 与初始提交合并为单一可选模块 |
| 2027-01-01 | 本机复测（Intel Core Ultra 5 225H 8 vCPU、GCC 15.2.0，`equity_mbo_v1` 50k events / 49978 行，5 次中位数） | 217.6K ops/s（较旧主机 77.8K 提升约 2.8×）；write p99 1799 ns、query_all p99 35411 ns；zstd 10.02×；`tickcol_baseline.json` 更新为本机环境 |
| 2027-01-02 | 算子热路径优化（Intel Core Ultra 5 225H 8 vCPU、GCC 15.2.0，`equity_mbo_v1` 50k events / 49978 行，5 次中位数） | 716.3K ops/s（约 3.3×）；bars p50 1937→969 ns、sma 761→415 ns、quote_stats 1796→1246 ns、features 17709→3876 ns、query_all p99 35411→7756 ns；EMA 移位与无分支更新、直接列写、单调分桶、内建溢出检查、张量行主序直写、CRC32C 汇校验；`tickcol_baseline.json` 更新 |
| 2027-01-02 | 最终热路径轮次：EMA 短步长 64 位截断折叠、SMA 快速精确除法、schema 缓存与复用快路径、全范围切片快路径、不平衡度精确估计修正、张量名称复用比较（Intel Core Ultra 5 225H 8 vCPU、GCC 15.2.0，`equity_mbo_v1` 50k events / 49978 行，5 次中位数） | 853.9K ops/s（较上轮 +19%）；features p50 3876→3048 ns、quote_stats 1246→1039 ns、bars 969→900 ns、query_all 1246→1038 ns，校验和不变；`tickcol_baseline.json` 更新 |
| 2027-01-02 | 控制台正式接入与可插拔适配器：`include/pitlane/tickcol/adapter.hpp` 公共契约、内置 tickcol 适配器链接进 `pitlane_trading_core`、`tickcol.conf` 配置与热加载、`/api/tickcol/*` 控制台 API、数据页面板、统一控制台数据源路由、外部共享库 mock 适配器与适配器/控制台测试 | 冷路径；热路径与既有 tickcol 基线不变 |
| 2027-01-02 | 日志模块非核心设计取舍调整后复测（Intel Core Ultra 5 225H 8 vCPU、GCC 15.2.0，`equity_mbo_v1` 50k events / 49978 行，5 次中位数） | 本轮仅调整日志模块内部热路径设计；tickcol 校验和与混合计数不变；约 839.2K ops/s，write p50/p99/p999 19/1800/4984 ns，query_all p50/p99/p999 1038/7753/16614 ns，zstd 约 10.02×；`tickcol_baseline.json` 更新 |
