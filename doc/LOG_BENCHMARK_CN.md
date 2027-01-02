# pitlane 日志模块基准（LOG_BENCHMARK）

本文说明 pitlane 日志模块（`WireLog`）性能基准的测试机制、场景定义、统计口径与当前基线。日志基准采用**仓库外独立基准工程**，当前工作区为 `/root/logbench`；仓库内保留测试机制文档与 pitlane 侧基线，不复制第三方对照代码与完整对照报告。

## 1. 为什么基准工程在仓库外

T2T、订单簿与 tickcol 基准只驱动 pitlane 自有目标和数据，因此脚本、基线 JSON 与报告都放在仓库内（`scripts/`、`doc/benchmarks/`、`doc/*_BENCHMARK*.md`）。日志基准不同：

- 需要在同一进程、同一消息模板、同一主机与同一驱动脚本下与多个外部日志库对照；
- 对照工程包含外部第三方源码副本、许可证文件与适配器（约 66 MiB），不适合并入核心仓库，也不应让核心构建引入这些第三方代码；
- 完整对照报告与原始结果包含第三方名称、版本和配置，按项目文档约定不写入仓库文档。

因此 `/root/logbench` 保存基准脚本、适配器源码、第三方对照实现与原始结果；仓库内用本文把测试机制、口径、复现方式与 pitlane 基线说清楚。

独立工程中的文件职责：

| 路径（`/root/logbench` 下） | 作用 |
| --- | --- |
| `run_bench.py` | 统一驱动：按配置执行场景、重复轮次、清理输出目录、解析 JSON 行、写入 `results/results.json` 与 `results/summary.md` |
| `common/bench_common.hpp` | 公共计时、绑核、事件构造、`getrusage`/RSS 统计、分位计算 |
| `src/bench_pitlane.cpp` | pitlane `WireLog` 适配器 |
| `src/bench_*.cpp` | 外部对照实现的适配器（仅独立工程维护） |
| `CMakeLists.txt` | 构建各基准可执行文件，统一编译选项 |
| `results/results.json` | 原始逐轮结果与中位数 |
| `results/summary.md` | 中位数汇总表 |
| `REPORT_CN.md` | 完整对照报告（含第三方名称与版本，仅独立工程维护） |

## 2. 被测对象与构建配置

- 被测实现：`pitlane::WireLog`，线程模式（`WireLog::kThread`），16 个普通分片 + 1 个高优先级分片 + 1 个共享溢出分片，每分片 52 MiB；
- 记录格式：普通分片使用 24 字节紧凑描述符头 + 最多 512 字节负载（8 字节对齐、不跨分片边界），描述符与字面量持久化到 `.rec` 版本 7 侧车；高优先级与溢出分片沿用 `PackedLine` 并携带 CRC32C；
- 热路径：`log()` 只读一次 `rdtsc` 写入原始 TSC 周期，不格式化、不分配堆、不取锁；快路径每 32 条记录更新独立缓存行通知位置；后台线程先短暂自旋，再以 50 µs 短休眠轮询，并以 1 ms 周期回扫分片尾指针；
- 页面预热：构造阶段用 `pwrite` 预热各普通分片前 4 页，后台在低批量排空时按 128 KiB 分块推进预热；
- 基准环境变量：`PITLANE_LOG_STDERR=0`、`PITLANE_LOG_MAX_BYTES=0`；恢复默认开启；关闭 stderr 镜像和按大小轮转，避免输出目录外的额外写盘干扰；
- 基准编译选项：`-O3 -DNDEBUG -march=native -pthread -Wall -Wextra -Wno-unused-parameter`，C++17；当前主机为 GCC 15.2.0；
- pitlane 库由仓库源码单独构建到 `/root/logbench/build/pitlane/libpitlane.a`，基准可执行文件链接该静态库；修改仓库头文件或源码后必须同时重建 pitlane 库和基准可执行文件，否则会出现接口或记录格式不一致。

测试主机与 T2T 基准相同：Intel Core Ultra 5 225H，8 逻辑 CPU（虚拟化拓扑报告 8 socket × 1 物理核），NUMA 0，Ubuntu 26.04.1 LTS，Linux `7.0.0-56-generic`，root 虚拟机（`CapEff=000001ffffffffff`），THP `never`，显式大页 75（空闲 0），`RLIMIT_MEMLOCK` 8 MiB，无 cpufreq governor 接口。共享虚拟化主机存在宿主机调度抖动。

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
- 本机空计时间隔基线约 15–22 ns，原始值包含该计时开销。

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
- 重复与汇总：`run_bench.py` 默认执行 3 轮，正式基线使用 `--rounds 5`；每个场景、线程数、实现配置的每个数值指标取 5 轮中位数；`results/results.json` 同时保留逐轮原始值和中位数；
- 运行隔离：每个样本独立进程执行，输出目录在运行前和运行后清理；单进程超时 240 s；吞吐场景运行前执行 `os.sync()`；
- 结果采集：基准程序向 stdout 输出一行 JSON，驱动脚本取最后一行可解析 JSON，附加轮次与墙钟时间后汇总；完整对照运行会同时写入 `results/summary.md`；
- 基线更新规则：日志热路径或后台排空策略调整后，重建 `build/pitlane` 与 `build/bench`，用同一驱动脚本执行 5 轮，更新本文基线表与外部工程结果；不要只改单个场景或手工挑选轮次。

## 6. 当前基线（2027-01-02，5 轮中位数）

以下为 pitlane 侧 5 轮正式结果（同一轮外部对照数据见独立工程 `/root/logbench/results/summary.md`，第三方名称与版本见 `REPORT_CN.md`）；所有场景 `dropped=0`。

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

### 6.3 口径说明

- 延迟场景的原始值包含串行化 `rdtsc` 计时基线；`net_mean`/`net_p50` 由基准程序另行输出在 `results.json` 的逐轮记录中；
- `latency_single` 的尾部分位受共享虚拟化主机调度影响明显，跨轮比较应看 5 轮中位数与 `results.json` 逐轮值；
- 吞吐为固定大小分片环、有界丢弃，`delivered=offered` 表示本轮无丢弃；输出字节数只反映 pitlane 文本格式，不与外部二进制/压缩实现直接比较；
- 日志落盘与恢复文件不参与延迟场景的测量段（延迟只计 `log()` 调用本身），但吞吐场景包含后台格式化、写盘与 `.rec` 映射维护。

## 7. 复现方式

在独立基准工程中重建 pitlane 库与基准程序并执行正式 5 轮：

```bash
cd /root/logbench
cmake --build build/pitlane -j8 --target pitlane
cmake --build build/bench -j8 --target bench_pitlane
python3 run_bench.py --rounds 5
```

只调试单个场景时可直接运行基准程序，例如：

```bash
./build/bench/bench_pitlane --scenario latency_burst --threads 4 --bursts 2000 --burst-size 20 --gap-us 2000 --out-dir /root/logbench/out/test
./build/bench/bench_pitlane --scenario latency_single --threads 1 --samples 20000 --gap-us 100 --out-dir /root/logbench/out/test
./build/bench/bench_pitlane --scenario disabled --threads 1 --samples 2000 --batch 1000 --out-dir /root/logbench/out/test
./build/bench/bench_pitlane --scenario throughput --threads 4 --messages 1000000 --out-dir /root/logbench/out/test
```

注意：

- `run_bench.py` 中 `ROOT` 固定为 `/root/logbench`；如果独立工程移动位置，需要同步修改脚本中的 `ROOT` 和 `CMakeLists.txt` 中的 pitlane 路径；
- `run_bench.py` 按 `CONFIGS` 列表执行全部已配置对象；`--only` 可筛选对象，但会覆盖 `results/results.json` 与 `summary.md`，保留完整对照结果时应先备份或直接跑全量；
- 基准结果只对应当前主机、当前编译器与当前构建选项；更换主机或编译器后应重新采集，不要混用不同环境的数字。
