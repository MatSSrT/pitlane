# pitlane 日志模块基准（LOG_BENCHMARK）

本文说明 pitlane 日志模块（`WireLog`）的性能基准：pitlane 侧实现与设计取舍、与外部日志库的对比、统一测试机制、场景定义、统计口径与基线数据。日志基准在独立基准工程中运行，用同一负载、主机和驱动脚本对比 pitlane、Quill、Binlog 与 BqLog。

## 1. 被测模块与对比对象

### 1.1 pitlane `WireLog` 设计要点

`WireLog` 是 pitlane 交易系统使用的异步日志模块，目标是在低延迟交易热路径上尽量少做工作，同时保留崩溃恢复、优先级通道、轮转和运行指标：

- 线程模式（`WireLog::kThread`）使用 16 个普通分片 + 1 个高优先级分片 + 1 个共享溢出分片，每分片 52 MiB；
- 普通分片使用 24 字节紧凑描述符头 + 最多 512 字节负载（8 字节对齐、不跨分片边界），描述符与字面量持久化到 `.rec` 版本 7 侧车；高优先级与溢出分片沿用 `PackedLine` 并携带 CRC32C；
- 热路径 `log()` 只读一次 `rdtsc` 写入原始 TSC 周期，不格式化、不分配堆、不取锁；快路径每 32 条记录更新独立缓存行通知位置；后台线程先短暂自旋，再以 50 µs 短休眠轮询，并以 1 ms 周期回扫分片尾指针；
- 构造阶段用 `pwrite` 预热各普通分片前 4 页，后台在低批量排空时按 128 KiB 分块推进预热；
- 普通快速路径把 CRC32C 延迟到后台排空时计算回写，warn/error 与溢出分片入队前计算；原始 TSC 记录由后台换算纳秒；
- 分片环大小固定，满载时按有界策略丢弃并计数，不会像无界队列那样随写入量持续增长内存。

### 1.2 对比对象与配置

| 实现 | 形态与配置 | 对比关注点 |
| --- | --- | --- |
| pitlane `WireLog` | 线程模式，16 普通 + 1 高优先级 + 1 溢出分片，紧凑描述符 + `.rec` v7，恢复开启，stderr 镜像与大小轮转关闭 | 热路径延迟、禁用级别开销、持续吞吐与后台排空 |
| Quill | 头文件异步日志库，TSC 时钟，FileSink，后台 busy-spin，默认 `UnboundedBlocking` 队列 | 主对比对象：同一 `order_accept` 模板下的调用延迟、吞吐与内存 |
| Binlog | `Session` + 每线程 writer 队列，默认系统时钟与 TSC 两种配置，二进制输出 | 二进制日志形态的延迟与吞吐 |
| BqLog | 快速路径 + 固定缓冲，文本与压缩两种 appender | 文本/压缩落盘形态的延迟、吞吐与内存 |

基准同时覆盖四类场景（`latency_burst`、`latency_single`、`disabled`、`throughput`）、1/4 线程、延迟分位（`mean`/`p50`/`p90`/`p99`/`p99.9`/`max`）、吞吐（`producer_ms`、`total_ms`、`rec/s`、`MB/s`）、CPU、峰值 RSS、输出字节数与丢弃计数。

### 1.3 对比结论摘要

- **与 Quill 对比（主对比，同一轮 5 轮中位数）**：突发热路径延迟基本持平。`latency_burst` 1T 下 pitlane 的 mean/p50/p99 为 82.3/73.7/152.6 ns，Quill 为 87.5/74.9/184.7 ns；4T 下 pitlane 为 83.1/69.0/178.7 ns，Quill 为 81.8/67.8/184.2 ns。单次稀疏调用 pitlane 仍高于 Quill，`latency_single` 1T mean/p50 为 166.0/89.0 ns，Quill 为 162.3/84.6 ns；4T 为 174.7/141.1 ns，Quill 为 175.9/134.0 ns。禁用级别路径 Quill 略低（mean 0.632 ns 对 pitlane 0.689 ns）。
- **吞吐与内存**：pitlane 文本落盘吞吐高于 Quill，`throughput` 1T 为 8.14M 条/秒（total 122.9 ms、producer 24.4 ms、RSS 58,832 KB），Quill 为 6.38M 条/秒（156.9 ms、58.5 ms、61,640 KB）；4T 下 pitlane 为 8.55M 条/秒（468.0 ms、53.8 ms、RSS 218,556 KB），Quill 为 6.38M 条/秒（627.4 ms、63.2 ms、RSS 281,660 KB）。Quill 使用无界阻塞队列，4T 下 RSS 更高；pitlane 使用固定分片和有界丢弃，内存上限固定。
- **与 Binlog / BqLog 对比**：早期 3 轮完整对照中，Binlog 的二进制输出吞吐最高（TSC 配置约 22.7M 条/秒 1T、34.4M 条/秒 4T），BqLog 压缩模式约 25.0M/30.7M 条/秒且 RSS 约 6 MB；但两者的热路径延迟高于 pitlane 和 Quill（该轮 `latency_burst` p50：Binlog 121–154 ns、BqLog 100–118 ns，pitlane 67–78 ns、Quill 68–72 ns）。pitlane 的文本吞吐高于 Quill 与 BqLog 文本模式，同时保留恢复映射、CRC32C、高优先级通道和共享内存集成。

## 2. 被测对象与构建配置

- 被测实现：`pitlane::WireLog`，线程模式（`WireLog::kThread`），16 个普通分片 + 1 个高优先级分片 + 1 个共享溢出分片，每分片 52 MiB；
- 记录格式：普通分片使用 24 字节紧凑描述符头 + 最多 512 字节负载（8 字节对齐、不跨分片边界），描述符与字面量持久化到 `.rec` 版本 7 侧车；高优先级与溢出分片沿用 `PackedLine` 并携带 CRC32C；
- 热路径：`log()` 只读一次 `rdtsc` 写入原始 TSC 周期，不格式化、不分配堆、不取锁；快路径每 32 条记录更新独立缓存行通知位置；后台线程先短暂自旋，再以 50 µs 短休眠轮询，并以 1 ms 周期回扫分片尾指针；
- 页面预热：构造阶段用 `pwrite` 预热各普通分片前 4 页，后台在低批量排空时按 128 KiB 分块推进预热；
- 基准环境变量：`PITLANE_LOG_STDERR=0`、`PITLANE_LOG_MAX_BYTES=0`；恢复默认开启；关闭 stderr 镜像和按大小轮转，避免输出目录外的额外写盘干扰；
- 基准编译选项：`-O3 -DNDEBUG -march=native -pthread -Wall -Wextra -Wno-unused-parameter`，C++17；基准构建使用 GCC 15.2.0；
- pitlane 库由仓库源码按相同编译选项单独构建为静态库，基准可执行文件链接该静态库；修改仓库头文件或源码后必须同时重建 pitlane 库和基准可执行文件，否则会出现接口或记录格式不一致。

测试主机：Intel Core Ultra 5 225H，8 逻辑 CPU（虚拟化拓扑报告 8 socket × 1 物理核），NUMA 0，Ubuntu 26.04.1 LTS，Linux `7.0.0-56-generic`，root 虚拟机（`CapEff=000001ffffffffff`），THP `never`，显式大页 75（空闲 0），`RLIMIT_MEMLOCK` 8 MiB，无 cpufreq governor 接口。共享虚拟化主机存在宿主机调度抖动。

## 3. 统一负载与事件模板

所有被测实现使用同一消息模板，模拟一条交易事件：

```text
event=order_accept seq={} sym={} px={} qty={} side={} lat={}
```

字段类型与取值：

| 字段 | 类型 | 取值 |
| --- | --- | --- |
| `seq` | `uint64_t` | 递增序号 |
| `sym` | `const char*` | `"600519"` |
| `px` | `int64_t` | `168800 + (seq & 0xff)` |
| `qty` | `int32_t` | `100` |
| `side` | `int32_t` | `seq & 1` |
| `lat` | `int64_t` | `120 + (seq % 1000)` |

pitlane 侧使用 `lit("...")` 编译期字面量；其他字段按实际类型传入，以便走紧凑描述符快路径。所有实现写同一逻辑内容，但不同日志库的落盘编码（文本、二进制或压缩）不同，因此吞吐表中的输出字节数与 MB/s 只反映各自实际输出，不用于跨实现比较压缩率。

## 4. 场景定义

### 4.1 `latency_burst`

- 线程数：1、4；
- 每线程 2000 次突发，每次连续写 20 条，突发间隔 2 ms；
- 主线程先写 1000 条预热并 `flush()`，再创建生产者线程；生产者线程创建后等待 100 ms 启动时间，按绝对时间调度每次突发；
- 每次突发用串行化 `rdtsc` 包住 20 条调用，除以 20 与 TSC 频率得到单条调用耗时；
- 汇总各线程全部突发样本，报告 `mean`、`p50`、`p90`、`p99`、`p99.9`、`max`；
- 同时输出 `net_mean`、`net_p50`（扣除计时基线/20）与 `dropped`、`published`、`drained`、`high_water`。

### 4.2 `latency_single`

- 线程数：1、4；
- 每线程 20000 个样本，样本间隔 100 µs；
- 主线程先写 1000 条预热并 `flush()`，生产者等待 100 ms 启动时间；
- 每次采样用串行化 `rdtsc` 包住单条调用，报告原始 `mean`、`p50`、`p90`、`p99`、`p99.9`、`max` 与扣除计时基线后的 `net_mean`、`net_p50`；
- 测试主机空计时间隔基线约 15–22 ns，原始值包含该计时开销。

### 4.3 `disabled`

- 线程数：1；日志器级别设为 `2`（info），调用 `3`（debug）级别；
- 先写 1000 条 debug 预热并 `flush()`；
- 2000 组样本，每组连续调用 1000 次 debug，用串行化 `rdtsc` 计时并除以 1000；
- 报告每组均值、`p50`、`p90`、`p99`、`p99.9`、`max` 与 `filtered`/`published` 计数；pitlane 保留真实的跨线程过滤计数语义，因此 disabled 路径仍会执行级别判断与计数更新。

### 4.4 `throughput`

- 线程数：1、4；
- 每线程连续写 1,000,000 条；线程启动前 `os.sync()`；
- 生产者线程绑定 CPU `0..T-1`，日志后台线程绑定 CPU `4`；主线程用原子变量屏障同时放行生产者；
- 记录从放行到全部生产者 `join` 的 `producer_ms`，以及随后 `flush()` 完成后的 `total_ms`；
- 同时采集 `getrusage(RUSAGE_SELF)` 的 `cpu_ms`/`cpu_user_ms`/`cpu_sys_ms`、`VmHWM` 峰值 RSS、输出目录总字节数（排除 `.rec` 恢复文件）、`delivered`/`dropped`/`high_dropped`/`published`/`drained`/`write_errors`；
- `records_per_s = delivered / (total_ms / 1000)`，`mb_per_s = output_bytes / 1024 / 1024 / (total_ms / 1000)`；
- 输出写入 OS page cache，不做 `fsync`；每轮结束由驱动脚本删除输出目录。

## 5. 计时、统计与驱动机制

- 计时：`lfence; rdtsc; lfence` 串行化读取 TSC；进程启动时在绑定的 CPU 0 上校准 TSC 频率（先预热 20 ms，再采样 200 ms）；空计时间隔基线取 2000 次空测量中位数；
- 分位数：对排序后的样本做线性插值（`idx = p × (n - 1)`），`p = 0.5 / 0.9 / 0.99 / 0.999`；`mean` 为算术平均；多线程样本合并后统一计算；
- 绑核：基准进程主线程绑定 CPU 0；构造日志器后把已有后台线程绑定 CPU 4；每个生产者线程绑定 CPU `t`（`t = 0..T-1`）；主线程在生产者运行期间保持空闲；
- 重复与汇总：基准驱动默认执行 3 轮，正式基线执行 5 轮；每个场景、线程数、实现配置的每个数值指标取 5 轮中位数，并保留逐轮原始值；
- 运行隔离：每个样本独立进程执行，输出目录在运行前和运行后清理；单进程超时 240 s；吞吐场景运行前执行 `os.sync()`；
- 结果采集：基准程序向 stdout 输出一行 JSON，驱动脚本取最后一行可解析 JSON，附加轮次与墙钟时间后汇总逐轮结果与中位数；
- 基线更新规则：日志热路径或后台排空策略调整后，按相同选项重建 pitlane 静态库与基准程序，用同一驱动脚本执行 5 轮，更新本文基线表与基准工程结果；不要只改单个场景或手工挑选轮次。

## 6. 当前基线（2027-01-02，5 轮中位数）

以下为 pitlane 侧 5 轮正式结果，以及同轮 Quill 对照结果；所有场景 `dropped=0`。Binlog 与 BqLog 的数据来自早期 3 轮完整对照，单独在 6.3 节说明，不与本轮 5 轮数据混用。

### 6.1 延迟（ns/次）

| 场景 | 线程 | mean | p50 | p90 | p99 | p99.9 | max |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `latency_burst` | 1 | 82.3 | 73.7 | 106.8 | 152.6 | 2,687.3 | 7,200.1 |
| `latency_burst` | 4 | 83.1 | 69.0 | 98.6 | 178.7 | 2,072.9 | 8,728.5 |
| `latency_single` | 1 | 166.0 | 89.0 | 322.9 | 806.8 | 1,379.1 | 118,978.8 |
| `latency_single` | 4 | 174.7 | 141.1 | 251.7 | 549.0 | 8,138.7 | 163,612.4 |
| `disabled` | 1 | 0.689 | 0.652 | — | 0.677 | — | 40.196 |

### 6.2 吞吐（每线程 1,000,000 条，写至 page cache）

| 线程 | offered | delivered | dropped | total ms | producer ms | CPU ms | RSS KB | output bytes | rec/s | MB/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1,000,000 | 1,000,000 | 0 | 122.9 | 24.4 | 152 | 58,832 | 163,897,802 | 8,137,748.6 | 1,272.0 |
| 4 | 4,000,000 | 4,000,000 | 0 | 468.0 | 53.8 | 693 | 218,556 | 662,257,802 | 8,546,624.6 | 1,349.5 |

### 6.3 与 Quill 的对比（同轮 5 轮中位数）

| 指标 | pitlane `WireLog` | Quill |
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

与 Binlog / BqLog 的早期 3 轮对照结果：

- Binlog（二进制输出）吞吐最高，TSC 配置约 22.7M 条/秒（1T）与 34.4M 条/秒（4T）；`latency_burst` p50 约 121–154 ns，高于 pitlane 与 Quill；
- BqLog 压缩模式约 25.0M/30.7M 条/秒，RSS 约 6 MB；文本模式约 6.1M/6.4M 条/秒；`latency_burst` p50 约 100–118 ns；
- pitlane 在文本落盘形态下吞吐高于 Quill 与 BqLog 文本模式，同时保留恢复映射、CRC32C、高优先级通道、轮转与运行指标。

### 6.4 口径说明

- 延迟场景的原始值包含串行化 `rdtsc` 计时基线；`net_mean`/`net_p50` 由基准程序另行输出逐轮记录；
- `latency_single` 的尾部分位受共享虚拟化主机调度影响明显，跨轮比较应看 5 轮中位数与逐轮值；
- 吞吐为固定大小分片环、有界丢弃，`delivered=offered` 表示本轮无丢弃；输出字节数只反映 pitlane 文本格式，不与外部二进制/压缩实现直接比较；
- 日志落盘与恢复文件不参与延迟场景的测量段（延迟只计 `log()` 调用本身），但吞吐场景包含后台格式化、写盘与 `.rec` 映射维护；
- 不同日志库的队列策略不同：Quill 使用无界阻塞队列，pitlane 使用固定分片和有界丢弃；吞吐与 RSS 的差异需要结合这一前提理解。
