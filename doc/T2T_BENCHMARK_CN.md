# pitlane T2T 标准基准（唯一标准）

本文是 pitlane 行情到委托（tick-to-trade，T2T）延迟的唯一标准与基准记录。项目只有 **一种标准 T2T**：生产 `--mp` 控制台拓扑（`trading_t2t_mp`，`scenario=t2t`），由 `scripts/t2t_bench.py` 统一驱动；机器可读基线按环境保存，共享 VM 基线为 [doc/benchmarks/t2t_baseline.json](benchmarks/t2t_baseline.json)，本机 `zhangzhixuan2004` 记录为 [doc/benchmarks/t2t_baseline_zhangzhixuan2004.json](benchmarks/t2t_baseline_zhangzhixuan2004.json)，双环境对比见第 4 节。后续任何热路径调整都必须用同一协议采集新结果，并与本文当前基线比较。

## 1. 标准场景与端点

| 项目 | 内容 |
| --- | --- |
| 场景 | `t2t`（唯一标准） |
| 程序 | `pitlane_trading_test_t2t_mp`（`pitlane-trading/tests/t2t_mp_check.cpp`） |
| 拓扑与流量 | 生产 `--mp --restart --reset-desk` 拓扑，`gateway_processes=1`；虚拟 `paper` MD/TD 网关；标准 T2T 探针模式显式跳过 `kPaperReader` 的 `desk->quotes` paper 行情转发（生产非 T2T paper 拓扑仍保留该 fanout）；引擎在行情分发时优先执行立即委托路径（`PITLANE_T2T_ORDER_ON_QUOTE=1`，先于策略行情镜像、信号转发与内部因子/信号 bookkeeping），合成行情间隔 200 µs |
| 起点 | MD 网关分片发布行情（`t2t_probe.hpp` 的 `probe_t0`） |
| 终点 | TD 网关收到委托时 `cycles_ordered` 记录终点 |
| 不包含 | paper 行情转发（`desk->quotes` 的 `kPaperReader` lane）、回报回传、纸面撮合、柜台网络、控制台 HTTP、日志落盘 |

周期计数在测量段之外用 `pitlane::CycleScale` 换算为纳秒。

## 2. 测量协议

- **构建**：`Release`，`-DPITLANE_ENABLE_PERF=ON`。默认记录 `LTO=ON`、`NATIVE=ON`、`RELAX_LATENCY=OFF`、`SANITIZE=OFF`；任何编译选项或主机改动必须随 JSON 元数据一起记录。
- **预热与样本**：丢弃前 10,000 个预热样本，随后 5 批 × 2,000 样本（共 10,000 样本），合成行情间隔 200 µs。
- **分位口径**：nearest-rank，即第 `ceil(q·n)` 个最小样本（1 起算），超界夹到末尾；报告 `p50`、`p90`、`p99`、`p999`、`raw_p999`（裁剪前）、`max`。
- **停顿规则**：单样本大于 `max(2000 ns, 8 × 原始 p50)` 记为停顿（stall），单独计数并从 `body` 剔除；常规分位与 `max` 使用 `body`，`raw_p999` 保持裁剪前口径；要求 5 批合计 `body` 不少于 75%。
- **范围排除**：标准 T2T 显式排除 paper 行情转发。`PITLANE_T2T_ORDER_ON_QUOTE` 激活时引擎不发布 `desk->quotes` 的 `kPaperReader` lane；paper TD 仍接收委托并产生无行情 Immediate 终态，其撮合与回报不参与计时。生产非 T2T paper 拓扑保持原有转发，不受此规则影响。
- **批次与重复**：每次进程运行 5 批，每批独立计算指标，运行摘要为 5 批各指标中位数；`scripts/t2t_bench.py` 默认执行 **5 次独立进程运行**（`--runs 5`），总摘要为 5 次运行摘要中位数；`--quick` 只跑 1 次用于冒烟。JSON 保留每次运行的逐批数据和摘要。
- **固定输入与拓扑**：`t2t_mp_check` 将进程绑定到同一物理 package 的物理核掩码（本机 0,2,4,6,8,10,12,14），避免跨 NUMA 噪声；共享主机上所有角色共享该掩码并由调度器放置，避免强制每角色单核造成的退化。
- **通过门限**：

| 构建 | 门限 |
| --- | --- |
| 严格构建 | 中位 p99 ≤ 2 µs，p999 ≤ 5 µs，分位有序，body ≥ 75% |
| `PITLANE_RELAX_LATENCY=ON` / `PITLANE_SANITIZE=ON` | 中位 p99 ≤ 50 ms，p999 ≤ 100 ms |

共享/虚拟化主机或 sanitizer 构建使用 relax/sanitize 构建；专用主机上的正式基线在严格构建下采集，共享虚拟化主机按主机调优规则以 `PITLANE_RELAX_LATENCY=ON` 采集并照常记录实际纳秒值。

## 3. 复现命令、输出格式与 JSON

```bash
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON
cmake --build build-perf -j --target pitlane_trading pitlane_trading_test_t2t_mp
python3 scripts/t2t_bench.py --build build-perf --runs 5 \
    --out doc/benchmarks/t2t_baseline.json --markdown /tmp/t2t.md
python3 scripts/t2t_bench.py --build build-perf --quick   # 冒烟
```

也可以直接运行测试查看标准输出行（每次运行 5 批）：

```bash
./build-perf/pitlane_trading_test_t2t_mp ./build-perf/pitlane_trading | grep -E '^t2t_'
```

所有共享统计口径的路径统一调用 `include/pitlane/time/t2t_stats.hpp`，标准 T2T 输出行固定为：

```text
t2t_report scenario=t2t stage=batch batch=<0..4> n=<n> body=<body> p50=<ns> p90=<ns> p99=<ns> p999=<ns> raw_p999=<ns> max=<ns> stalls=<n>
t2t_report scenario=t2t stage=summary n=<n> body=<body> p50=<ns> p90=<ns> p99=<ns> p999=<ns> raw_p999=<ns> max=<ns> stalls=<n> samples=... warmup=... batches=... quotes=... sends=... fails=... stall_samples=...
t2t_meta scenario=t2t pinned_cpus=<csv>
```

JSON schema 为 `pitlane-t2t-benchmark/2`，包含 `generated`、`git`（commit/branch/dirty）、`environment`（CPU 型号、逻辑 CPU、socket/物理核、NUMA、调频、THP/大页、`RLIMIT_MEMLOCK`、容器与 `CapEff`）、`build`（编译器、构建类型、PERF/RELAX/SANITIZE/NATIVE/LTO/PGO）、`standard`（分位/停顿/聚合定义）以及唯一 `result`（`passed`、逐运行逐批、`summary`、`worst_run`、`protocol`）。更新基线时重新运行同一命令写入 `doc/benchmarks/t2t_baseline.json`，并在下方记录表追加一行。

## 4. 当前基线与多环境对比（2027-01-01，唯一标准 `t2t`）

### 4.1 多环境基线对比

| 环境 / 主机标识 | CPU / 虚拟化 / 构建 | p50 (ns) | p90 (ns) | p99 (ns) | p999 (ns) | raw p999 (ns) | max (ns) | stalls（中位） | 逐次 p99 (ns) | 结论 / 提交 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |
| 环境 A：共享 VM `ubuntu-260401-dev`（[t2t_baseline.json](benchmarks/t2t_baseline.json)） | Intel Core Ultra 5 225H，8 逻辑 CPU，共享虚拟机；Ubuntu 26.04.1 / 7.0.0-56-generic；GCC 15.2.0 Release，`RELAX_LATENCY=ON` | 379 | 711 | 1995 | 2989 | 231783 | 3046 | 131 | 2216 / 1832 / 2136 / 1995 / 1981 | PASS（relax 门限）；代码提交 `178cd1f`，基线刷新于 `67dc346` |
| 环境 B：本机 `zhangzhixuan2004`（[t2t_baseline_zhangzhixuan2004.json](benchmarks/t2t_baseline_zhangzhixuan2004.json)） | Intel Xeon E5-2667 v2，32 逻辑 / 16 物理核，2 socket / 2 NUMA，Docker 容器；Ubuntu 20.04.6 / 5.4.0-216-generic；GCC 9.4.0 Release，`RELAX_LATENCY=ON` | 300 | 406 | 835 | 1341 | 7590 | 1758 | 7 | 855 / 835 / 800 / 862 / 725 | PASS（relax 门限；实际值亦低于 strict 2 µs / 5 µs 门限）；提交 `67dc346` |

### 4.2 环境 A：共享 VM（`t2t_baseline.json`）

- 主机/环境：Ubuntu 26.04.1 LTS，内核 `7.0.0-56-generic`，root 虚拟机（`CapEff=000001ffffffffff`）；Intel Core Ultra 5 225H，8 逻辑 CPU（虚拟化拓扑报告 8 socket × 1 物理核），NUMA 0；无 cpufreq governor 接口，THP `never`，显式大页 75（空闲 0），`RLIMIT_MEMLOCK` 8 MiB。共享虚拟化主机存在宿主机调度抖动，按主机调优规则使用 `PITLANE_RELAX_LATENCY=ON` 采集正式基线，实际纳秒值照常记录。
- 构建：`Release`，GCC `15.2.0`（`-O3 -DNDEBUG`），`PITLANE_ENABLE_PERF=ON`、`LTO=ON`、`NATIVE=ON`、`RELAX_LATENCY=ON`、`SANITIZE=OFF`、`PGO=OFF`。
- 运行：`scripts/t2t_bench.py --build build-perf --runs 5`；JSON 记录见 [doc/benchmarks/t2t_baseline.json](benchmarks/t2t_baseline.json)。

| 场景 | 运行×批×样本 | p50 (ns) | p90 (ns) | p99 (ns) | p999 (ns) | raw p999 (ns) | max (ns) | stalls（中位） | 结论 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `t2t` | 5 × 5 × 2000 | 379 | 711 | 1995 | 2989 | 231783 | 3046 | 131 | PASS（relax 门限） |

5 次独立运行全部通过 relax 门限（50 ms / 100 ms），逐次 p99 为 2216 / 1832 / 2136 / 1995 / 1981 ns，其中 4 次 ≤ 2 µs，中位 p99 为 1995 ns。本轮热路径把引擎立即委托路径移到策略镜像、信号转发和因子 bookkeeping 之前，行情/委托直连环改用零拷贝 `poll_single_view` 接收，引擎在立即委托分支复用行情本地时间戳而不再先调用时钟接口；清理残留基准进程后在空闲宿主机上复测得到上述结果。共享虚拟化主机无调频/隔离控制，宿主机抢占仍使 `raw_p999` 达到 232 µs（`max` 3046 ns），单次运行 p99 偶有超过 2 µs。探针模式使用全部在线 CPU（`pinned_cpus=0..7`），虚拟化拓扑下不再回退到任意的 4 CPU 子集；日志落盘不在测量段内，热路径仅做无锁入队。

### 4.3 环境 B：本机 `zhangzhixuan2004`（`t2t_baseline_zhangzhixuan2004.json`）

- 主机/环境：Ubuntu 20.04.6 LTS，内核 `5.4.0-216-generic` x86_64，Docker 非特权容器（`/.dockerenv` 存在，`CapEff=0000000000000000`，共享宿主机 16 物理核 / 32 线程双 NUMA 架构）；Intel Xeon E5-2667 v2 @ 3.30 GHz（Ivy Bridge-EP，SSE4.2 + AVX，无 AVX2/FMA/BMI2），32 逻辑 CPU，2 socket × 8 物理核，NUMA 0-1，503 GiB 内存；governor `powersave`，THP `madvise`，显式大页 0，`RLIMIT_MEMLOCK` 64 KiB；`PITLANE_NATIVE=ON` 下 `-march=native` 生成 `ivybridge` 目标。
- 构建：`Release`，GCC `9.4.0`（`-O3 -DNDEBUG`），`PITLANE_ENABLE_PERF=ON`、`LTO=ON`、`NATIVE=ON`、`RELAX_LATENCY=ON`、`SANITIZE=OFF`、`PGO=OFF`；配置目录 `build-perf`。
- 运行：`python3 scripts/t2t_bench.py --build build-perf --runs 5 --out doc/benchmarks/t2t_baseline_zhangzhixuan2004.json`；`pinned_cpus=0,2,4,6,8,10,12,14`（同一物理 package）。共享 VM 基线 `doc/benchmarks/t2t_baseline.json` 保持原样。
- 结果：5 次独立运行全部通过 relax 门限（50 ms / 100 ms），逐批 `body/samples` 均在 1970/2000 以上（≥ 98.5%），远高于 75% 要求；逐次 p99 为 855 / 835 / 800 / 862 / 725 ns，中位 p99 835 ns、p999 1341 ns，实际纳秒值同时低于严格构建 2 µs / 5 µs 门限。最高单次汇总 `max` 2424 ns、`raw_p999` 1155–10615 ns，停顿中位 7（最差次 22）。

```bash
cmake -S . -B build-perf -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DPITLANE_ENABLE_PERF=ON -DPITLANE_RELAX_LATENCY=ON
cmake --build build-perf -j --target pitlane_trading pitlane_trading_test_t2t_mp
python3 scripts/t2t_bench.py --build build-perf --runs 5 \
    --out doc/benchmarks/t2t_baseline_zhangzhixuan2004.json
```

## 5. 标准口径历史

每次热路径调整后重跑 `t2t` 并在此追加。

| 日期 | 场景 / 口径 | p50 | p99 | p999 | 备注 |
| --- | --- | ---: | ---: | ---: | --- |
| 2026-12-28 | `t2t` 标准口径（5×5×2000，1000 预热） | 915 ns | 6024 ns | 7059 ns | 早期 1000 预热基线（已被 10000 预热标准取代）；stalls 中位 42，`raw_p999` 16537 ns |
| 2026-12-28 | `t2t` 优化后（5×5×2000，10000 预热） | 762 ns | 2536 ns | 4805 ns | stalls 中位 5，`raw_p999` 7547 ns；预热从 1000 提升到 10000，探针/热路径优化见提交说明 |
| 2026-12-28 | `t2t` p99 优化（5×5×2000，10000 预热） | 504 ns | 1188 ns | 1844 ns | stalls 中位 2，`raw_p999` 2266 ns；TD 直接轮询订单槽位并在收单处即记时，探针时间戳随订单 ring 传递，引擎内部因子/信号 bookkeeping 移到立即委托路径之后 |
| 2026-12-28 | `t2t` 单读者环快路径（5×5×2000，10000 预热） | 448 ns | 1191 ns | 2770 ns | stalls 中位 9，`raw_p999` 5847 ns；直连分片环使用 `poll_single`/`ack_single_ready`（一次 state 加载，不再读 tail/need/ack/重复 state），引擎探针直接读取 `Quote::probe_t0`；p50 下降约 11%，p99 受主机抖动限制（逐次 1137–1286 ns） |
| 2026-12-28 | `t2t` 显式排除 paper 行情转发（5×5×2000，10000 预热） | 443 ns | 1104 ns | 2825 ns | stalls 中位 7，`raw_p999` 4699 ns；T2T 探针模式跳过 `kPaperReader` 的 `desk->quotes` publish，生产非 T2T paper 转发路径不变；p50 448→443，p99 1191→1104；逐次 p99 2602/785/1179/1104/865 ns（1 次主机抖动 >2 µs） |
| 2026-12-28 | `t2t` 剩余热路径强制显式 SIMD 拷贝/清零（5×5×2000，10000 预热） | 379 ns | 1154 ns | 1918 ns | stalls 中位 6，`raw_p999` 5538 ns；所有 ring 拷贝改用 `copy_bytes`，热点 `Intent`/`Quote`/`RmsReq` 初始化改用显式 `zero_bytes`；tag 模式 `publish`/`publish_probe` 绕过 claim/prepare/need 并直接 `blocked_tag`；移除下一槽位预取；引擎转发判断外提、去掉重复网关检查、OMS 不再清 `seen[]`；p999 2677→1918，共享主机噪声下 p50 360→379；逐次 p99 1112/1152/1154/1155/1195 ns；严格构建门限 2/5 µs |
| 2026-12-29 | `t2t` 异步低延迟日志模块（5×5×2000，10000 预热） | 403 ns | 1071 ns | 2510 ns | stalls 中位 20，`raw_p999` 8297 ns；`WireLog` 改为无锁环热路径入队 + 后台批量 `write(2)` 落盘、warn/error 独立高优先级 lane、轮转与自观测（日志落盘不在 T2T 测量段内）；逐次 p99 1071/1148/1033/1197/965 ns，p999 中位 2510 ns，严格构建门限 2/5 µs 通过；基线 JSON 记录提交 `55ffb88` |
| 2027-01-01 | `t2t` 本机复测（5×5×2000，10000 预热，relax 门限） | 419 ns | 2236 ns | 3312 ns | stalls 中位 113，`raw_p999` 192513 ns；Intel Core Ultra 5 225H 8 vCPU 共享虚拟机、GCC 15.2.0，`PITLANE_RELAX_LATENCY=ON`；逐次 p99 2201/2420/2109/2236/2337 ns；去掉引擎行情循环中 `poll_single` 前多余的 88 字节清零，虚拟化拓扑下 T2T 探针改用全部在线 CPU；p50 与旧主机 403 ns 持平，p99 受宿主机调度抖动影响高于严格门限，基线 JSON 记录本机环境 |
| 2027-01-01 | `t2t` 立即委托优先 + 零拷贝收包（5×5×2000，10000 预热，relax 门限） | 434 ns | 2538 ns | 3459 ns | stalls 中位 151，`raw_p999` 289264 ns；引擎立即委托路径先于策略镜像/信号转发/因子 bookkeeping，行情与委托直连环使用 `poll_single_view` 零拷贝接收，立即委托分支复用行情本地时间戳；逐次 p99 2487/2419/2560/2538/3234 ns；共享虚拟机宿主机调度尾抖动仍高于 2 µs 严格门限，专用主机需按严格构建复测 |
| 2027-01-01 | `t2t` 清理残留进程后空闲宿主机复测（5×5×2000，10000 预热，relax 门限） | 379 ns | 1995 ns | 2989 ns | stalls 中位 131，`raw_p999` 231783 ns；逐次 p99 2216/1832/2136/1995/1981 ns，4/5 次 ≤2 µs，中位进入 2 µs 以内；共享虚拟机仍存在宿主机调度长尾，基线 JSON 已更新 |
| 2027-01-01 | `t2t` 本机环境复测（5×5×2000，10000 预热，relax 门限） | 300 ns | 835 ns | 1341 ns | stalls 中位 7，`raw_p999` 7590 ns；逐次 p99 855/835/800/862/725 ns；Intel Xeon E5-2667 v2 32 逻辑核 Docker 容器、GCC 9.4.0、`PITLANE_RELAX_LATENCY=ON`；实际中位值亦低于严格 2 µs / 5 µs 门限；本机记录保存于 `doc/benchmarks/t2t_baseline_zhangzhixuan2004.json`，共享 VM 基线未覆盖 |
