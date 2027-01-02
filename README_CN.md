# pitlane

pitlane 是一个 C++17 交易内核（以头文件为主，另有少量编译单元），并提供 `pitlane-trading` 多柜台实盘/模拟控制台，涵盖行情与订单簿、连续竞价与集合竞价撮合、风控、清算、回测、因子与配对价差策略以及网页运维界面。热路径行为确定。网关契约与柜台和品种无关：内置 `ctp` 适配器覆盖 CTP 期货，内置 `xtp` 适配器覆盖 XTP Pro A 股现货，其他柜台与品种通过同一工厂注册即可接入，无需改动角色层或控制台；`paper` 与 `tape` 适配器可在无柜台环境下运行同一控制台。

### pitlane 交易台

`pitlane-trading/` 是自包含项目，也是本仓库唯一可运行的程序。每个柜台放在独立的 `adapters/<name>/` 目录中，各自带有 `config.hpp`，通过系统配置里的 `adapter = <name>` 选择；其私有配置项从 `conf/adapters/<name>.conf` 加载，不写入核心配置。内置柜台为 `ctp`（CTP 期货，基于 `MdEngine`/`TdClient`，由 `PITLANE_TRADING_CTP` 控制）与 `xtp`（XTP Pro A 股现货，由 `PITLANE_TRADING_XTP` 控制），各自只有存在对应厂商 API 时才会编译；`paper` 与 `tape` 是宿主侧适配器，无需柜台会话。库本身不链接券商柜台 API，也不包含对应的适配头文件。详见 `pitlane-trading/README.md`。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j --target pitlane_trading
cd pitlane-trading
cp -n conf/live.conf.example conf/live.conf
cp -n conf/adapters/ctp.conf.example conf/adapters/ctp.conf   # 填密码
# 股票柜台（adapter = xtp）：
cp -n conf/adapters/xtp.conf.example conf/adapters/xtp.conf   # 填密码、认证 Key、股东账户
# 正常盘中时段（或 SimNow 7×24 窗口）：
../build/pitlane_trading --full conf/live.conf
```

该项目也可以单独构建：默认优先复用同级的 pitlane 源码树；用 `-DPITLANE_SOURCE_DIR=<dir>` 指定其他位置；两者都不可用时，由 CMake 拉取上游仓库。

```bash
cmake -S pitlane-trading -B build-trading && cmake --build build-trading -j
```

### 网页控制台

一个控制台页面同时覆盖多套独立交易台：按需订阅与十档行情、跨市比价、策略/研究/回测、数据质量、分钟线、日频打分与多源融合、交易/算法/组合/两融/风控、清算任务、ETF 展开、费用拆分与终表对账、策略跟随、运维与账号；多系统数据合并展示，交易与配置按账户/柜台/产品路由并同步，运维页可在运行中热添加/更新网关对与角色进程。页面外壳是 `pitlane-trading/client/index.html`，完整功能、配置与关键截图见 `pitlane-trading/README_CN.md`、`doc/API_CN.md` 与 `doc/site/zh/`。

| 交易 | 系统总览 |
| --- | --- |
| ![交易页](doc/images/console-trade-20261226-zh.jpg) | ![系统总览页](doc/images/console-systems-zh.jpg) |
| ![运维页](doc/images/console-ops-zh.jpg) | ![研究页](doc/images/console-research-20261227-zh.jpg) |

调用约定见 `doc/API_CN.md`，请求参考见 `doc/web-api_CN.md`。带侧栏的静态文档在 `doc/site/zh/`：可打开本地文件、安装后的 `share/doc/pitlane/site/zh/`，或仓库的 GitHub Pages（在 `github.com/.../blob/...` 里点开 HTML 只会看到源码）。改库后请更新文档并执行 `python3 doc/gen_site.py`；docs CI 会重新生成并对 `doc/site` 做 diff，站点或截图（`doc/images`）不同步就会失败。

```cmake
find_package(pitlane REQUIRED)
target_link_libraries(your_target PRIVATE pitlane::pitlane)
```

pitlane 是面向**同一台机器或同一组机器**上多个交易进程的 C++17 辅助库：它提供一块定容共享工作区，管理委托、持仓、交易日与纸面撮合。价格使用整数，时间使用微秒。它不连接交易所，也不接入券商柜台 API；可选的 UDP 链路只承载 pitlane 进程之间的消息。

名字取自赛道边的维修通道：委托和行情从这里进来，检查、排队、撮合后再交回柜台或策略。

## 架构

![pitlane 核心架构：进程围绕一块共享内存 desk 运行](doc/images/architecture-zh.svg)

行情、信号进程、策略席位、风控与撮合、清算通常分属不同进程。它们不互相调用，而是共享同一份 `PITLANE1` 映射：行情网关写 `quotes` 与深度通道，信号进程计算因子 bar 并写 `signals`，策略读取行情与信号并写 `intents`，风控与纸面撮合读取委托并写 `reports`，清算读取回报以及原地更新的 `Cash`/`Hold` 行。行情精简镜像、十档、逐单、信号与策略回报通道都是广播镜像：一次写入送达所有席位，慢席位或死席位不会阻塞写者。每条委托环只有一个写入者，每个读者各有自己的读取位置；环满时这次写入失败，不扩容，也不覆盖未确认的槽位。热路径不加锁、不分配堆内存，也不做文件 I/O。可选的跨机层用 `TermLog`、`UdpLink`、`ReplicaLog` 承载同样的帧。

## 它做什么

行情、策略、委托与控制进程通过同一份内存映射 desk 交换定长消息与查询：容量在编译期固定，环满时本次写入失败（不扩容、不覆盖未确认槽位），资金与持仓在定长行数组内原地修改。包含 `pitlane/pitlane.hpp` 并链接 `libpitlane.a`（或 `libpitlane.so`），所有类型位于命名空间 `pitlane`；进程通过共享 desk、C ABI（`libpitlane_c.so`，含策略桥）或 Python ctypes 接入。

发行版本为 **1.0.0**（`pitlane::kVersion`），soname 为 `libpitlane.so.1`，desk 布局为 `kDeskVersion` 22，标的与行情池 `Yard`（魔数 `PITYARD2`，`kYardVersion`）为 2。核心覆盖完整柜台语义：开平七码、信用业务轴、价格与套保类型、五档市价、行权通道、清算合并与三类超时计数；控制台覆盖行情、研究、回测、交易、算法、组合、两融、风控、清算、数据治理、策略跟随、运维与账号，详见 `pitlane-trading/README_CN.md`。

`study/` 提供因子网格研究、整数费用回测、块式行情 tape、逐单 tape、排队策略、多柜台 L3 簿与 A/H 折溢价；`clear/` 提供清算、终表、评估、基金净值、流水线与对账；`order/`、`book/` 与 `ops/` 提供委托生命周期、检查、OMS/EMS/SOR/PMS/RMS、执行节奏、撮合与运维控制面；`net/` 提供帧、TermLog、UDP 与复制。研究/回测只在后台 worker 运行，策略由固定环驱动，热路径不加锁、不分配堆内存、不做文件 I/O。

启动配置使用可选 INI 文件（键见 `desk/config.hpp` 中 `PitConf` 的成员初值，`pitlane-trading/conf/paper.conf` 是可用配置）。`conf_load` 在默认值之上叠加配置，`conf_normalize` 把不安全取值压回合法范围，`conf_map_opt`/`conf_arena_opt`/`desk_apply_conf`/`conf_venue_cfg` 在建图时应用一次；`[desk]`、`[capacity]` 与 `[yard]` 的容量只在启动前生效，物理数组保持编译期上限，热路径不再读取文件。新柜台或不同交易时段的品种可在 `run/sessions.conf` 用命名 `profile` 定义时区、周末、共享日历开关与日内阶段梯子，再以 `instruments.conf` 的 `session=<id>` 绑定，控制台与交易网关共用同一份阶段表，无需改动核心或角色层。

代码按区域分层：`desk`、`book`、`order`、`time`、`study`、`net`、`util` 与 `host`；编译单元与测试分别在 `src/`、`tests/` 下按同名目录组织，延迟程序是 `tests/time/perf.cpp`。逐文件说明见 `doc/API_CN.md`。

## 共享区

映射文件以魔数 `PITLANE1` 开头，布局版本为 22（`kDeskVersion`）。布局 22 在未使用读者掩码的环上采用位置标记确认，跳过每轮 ack/need 缓存行写入，使 `Intent` 发布只写一条热缓存行；布局 21 把 `FanRing` 槽位的消息体放到发布字之前，使 56 字节的 `Intent` 与发布字共用一条热缓存行，并移除未使用的 `seq` 字段；布局 20 在 desk 头部保存启动时配置的策略席位数量（`seat_count`），物理席位环数组仍按编译期上限固定，可用 1..64 条席位通道；布局 19 把信号环改为广播，使一个信号进程可服务所有策略席位；布局 18 让每条广播环的深度掩码独占缓存行；布局 14–17 增加了信号 bar、每合约四档时间窗、因子/采样/开放 bar 历史以及公司行为乘数；布局 13 在一档行情旁增加十档深度通道；布局 12 增加逐单（MBO）通道；布局 11 增加了按席位隔离的意图通道、广播式策略回报镜像与行情/回报读取位；布局 10 把策略意图与已批准委托（`orders`）拆开，并增加策略回报镜像；布局 9 增加了单行 `QuoteLite` 行情环；布局 8 增加了 `Intent::biz` 与 `Intent::px_mode`；布局 7 增加了 `execs` 行权环与 64 字节回报；布局 6 增加了跨进程查询的完整账本行、控制回执与柜台订单快照三条环。共享同一区域的进程必须一起重启。`desk_view` 只在魔数与布局都匹配时打开文件；空白文件在允许创建时初始化一次；版本不同的旧文件不会被当作当前布局。

| 内容 | 容量 | 写者 | 读者 |
| --- | ---: | --- | --- |
| 策略意图（intents） | 32768 | 策略进程、Python desk、手工单入口 | 引擎（风控/OMS） |
| 策略席位意图（每席位） | 4096 × 8（最多 64） | 策略席位进程 | 引擎（风控/OMS） |
| 已批准委托（orders） | 32768 | 引擎（风控/OMS） | 交易网关、跨机中继 |
| 回报 | 32768 | 纸面交易线程、实盘引擎、CTP 适配 | 引擎、控制台、跨机 hub |
| 策略回报 | 32768 | 引擎 | 策略进程 |
| 策略行情（lite） | 8192 | 引擎（镜像行情） | 策略进程 |
| 十档深度（ladders） | 1024 | 行情引擎、feed hub | 策略席位 |
| 逐单行情（mbo） | 65536 | 行情引擎 | 策略席位 |
| 行情 | 8192 | 行情引擎、feed hub | 订单簿、策略引擎、跨机 hub |
| 算法单 | 32768 | 策略引擎、控制台 | 算法执行器（实盘引擎） |
| 控制 | 16384 | 控制台/运维 | 会话循环 |
| 控制回执 | 4096 | 会话循环 | 控制台/发起方 |
| 行权请求 | 1024 | 策略引擎、控制台 | 实盘引擎（发往柜台） |
| 柜台订单 | 16384 | 实盘 OMS 持仓表 | 控制台、风控 |
| 推送 | 4096 | 各引擎、策略 | 控制台、会话循环 |
| 逐笔 | 4096 | 行情引擎、feed hub | 纸面交易线程、策略引擎 |
| 查询 | 1024 | 策略引擎、控制台 | 实盘引擎、策略引擎 |
| 账本资产 | 2048 | 实盘引擎（账本持有者） | 策略引擎、控制台 |
| 账本持仓 | 2048 | 实盘引擎（账本持有者） | 策略引擎、控制台 |
| 篮子请求 | 2048 | 策略引擎、控制台 | 实盘引擎 |
| 篮子应答 | 16384 | 实盘引擎 | 策略引擎、控制台 |
| 日志 | 2048 | 任意线程（热路径） | 日志 worker、控制台 |
| 订阅 | 2048 | 策略引擎、控制台 | 行情引擎 |
| 信号 | 4096 | 信号进程，或未运行信号进程时的引擎 | 策略席位 |
| 信号架（定长） | 512 合约 × 32 | 信号进程、引擎 | 策略席位 |
| 市场委托 | 4096 | 行情引擎 | 策略引擎 |
| 重建行情 | 2048 | 行情引擎 | 策略引擎 |
| 资金行（定长） | 512 | OMS、RMS、清算，`RowGate` 保护 | 前置检查/风控、清算、控制台 |
| 持仓行（定长） | 4096 | OMS、清算，`RowGate` 保护 | 前置检查/风控、纸面撮合、控制台 |

资金与持仓是定长行数组，而不是环。`conf_normalize` 可以在启动时把环的可用深度调小，但不会超过编译期上限。每条环只有一个写入者，每个读者自己记录读取位置。`quote_lites`、`ladders`、`mbo`、`signals` 与 `strat_reports` 是广播环，其余使用 `FanRing`：委托环满时写入失败，而广播读者落后时直接跳到最新槽位。对 `FanRing` 发布时可以指定必须确认的读者；不指定时，第一个确认的读者取走消息；指定后，所有被指定的读者都确认完毕，槽位才能复用。会话循环使用读者位 7，发给它的消息必须带这一位或不指定读者。控制消息种类为 1 时停止会话循环；重复间隔为 0 的定时器只触发一次。大于槽位的负载必须走调用方自己的环，超长发送会失败。

组件容量采用同样的“编译期物理上限 + 启动期软容量”规则：`[desk]` 与 `[capacity]` 在组件处理第一笔事件前选定可用部分；`conf_normalize` 把越界值压回合法范围，2 的幂字段向下取整，直接构造组件的调用方则由 `Caps` 构造函数执行同样的钳制。热路径不分配、不扩容。

| 组件 | 默认 | 物理上限 | 启动配置键 |
| --- | ---: | ---: | --- |
| 策略席位 | 8 | 64 | `[desk] strategy_seats` |
| PaperVenue | 256 合约 / 1024 委托 / 10 深度 / 2048 tag | 同左 | `paper_names`, `paper_tickets`, `paper_depth`, `paper_tags` |
| MatchingKernel | 2048 委托 / 256 档位 / 1024 槽 / 8192 tag / 32 深度 | 同左 | `match_orders`, `match_levels`, `match_slots`, `match_tags`, `match_depth` |
| VenueBooks / VenueHub | 4 柜台 / 1024 tick / 1024 委托 / 256 档位 / 32 深度 | 同左 | `venue_hub_venues`, `venue_hub_ticks`, `venue_hub_orders`, `venue_hub_levels`, `venue_hub_depth` |
| PaperRouter | 8 路 | 16 | `paper_legs` |
| KernelLane | 32 合约槽 | 64 | `kernel_lane_slots` |
| SignalProducer | 8 槽 | 64 | `signal_producer_slots` |
| MboFeed | 8 槽 | 64 | `mbo_slots` |

## 跨机部署

不是每个角色都在同一台机器上时，各机通过 `pitlane_consensus` 接入同一份委托路径，每台机器一个守护进程。守护进程持有一份定长 Raft 日志（`include/pitlane/cluster/raft.hpp`）、一个带 CRC 的 UDP 网格，以及持久化的任期/投票/日志存储。日志承载委托、行权/放弃指令、回报、控制与订阅请求；一条记录在提交前一直留在本地环里，重发的 `Submit` 由去重表按请求号回答，因此换主不会把同一笔委托写进日志两次。行情绕开日志，使用自己的报文类型传输。提交需要配置节点中的多数；节点最多 5 台，没有多数时 follower 停止推进 commit，本地环也随之停住。

`pitlane-trading/conf/cluster.conf.example` 声明节点号、对端地址（最多 5 个）、本机运行的角色，以及要桥接的 desk 边。`pitlane_trading --role engine|td|md --cluster FILE` 据此选择读者掩码：远端角色改用读者位 4，而不是进程内的网关位或策略位。历史单机 `md/engine/td` 协同 `--mp` 布局已移除；`--mp` 现在要求 `gateway_processes = 1` 的单机直连多网关拓扑，跨机/角色分离统一使用 cluster 模式。故障处理与交易系统笔记一致：只有 leader 交易核心写委托，交易网关按 tag 去重，重启的交易核心先采纳网关对账后的账本再开始交易。

多柜台与单柜台多账户都按 `acct` 路由，单机与跨机语义相同：

- 一台交易网关机可以只跑一个 `--role td`，用 `gateways = <id>[,<id>...]` 声明本机拥有的全部交易网关；每个网关是一个独立客户端或纸面 venue，委托按 `acct` 进入对应柜台。`gateways.conf` 的 td 行可用 `conf=<adapter.conf>` 为每个柜台指定独立的适配配置。
- 一个柜台可以承载多个资金账户：同一 `--role td` 进程内的多个 venue/客户端共享一条委托环读取位置，各自按账户成交与回报；控制台下单时选择账户即可。
- 多台行情机各自运行 `--role md`，行情与行情板按标的合并到交易核心机；交易网关、行情网关与交易核心可以是完全独立的进程和机器。
- `paper`/`tape` 是不需要券商会话的本机适配器，用于离线演练同样的跨机拓扑。
- 单机多网关不要求 cluster：系统 conf 设置 `gateway_processes = 1` 后，宿主进程创建并独占核心 desk 与共享块，按 `gateways.conf` 中每条 `md`/`td` 行各启动一个独立网关进程（例如 `xtp-md`、`xtp-td`、`ctp-md`、`ctp-td`）。每个网关只读写自己在共享块中的单写者分片通道，**引擎热路径直接读写这些分片环**（直接消费 MD 行情与 TD 回报/账本，按账户把已批准委托/撤单直接写入对应 TD 订单环），宿主进程只保留合并市场板、席位板、订阅路由、账本刷新与恢复状态等控制面；控制台的 Start/Stop/Restart 针对每个网关进程独立生效，不启动任何 `pitlane_consensus`。`instruments.conf` 的 `gw=<gateway>` 把标的绑定到交易网关，同一适配器的 `md` 行自动承接对应行情；`paper`/`tape` 虚拟适配器也可使用同一套直连分片拓扑。
- 多系统统一控制台：一个控制台前端可以同时监控、操作和运维多台机器上的多套完整交易系统。各系统保留自己的 desk/共享内存、engine 控制台、网关、账户、风控与策略，不做跨机行情/委托复制；控制台后端只在 `systems.conf` 中配置远端系统 URL/凭据/token，把 `/api/remote/<id>/api/...` 代理到目标控制台后端（自动登录、token 缓存、401 重登、1000 ms 连接/10 s 总超时、本地权限映射）。清算通过 `/api/federation/clearing`（快照/跑批/结算/流水线/任务/报表/历史/区间/成交）跨系统协调：每套系统保留自己的清算账本，协调端汇总合并结果并返回逐系统状态与失败计数。前端不使用全局下拉选择器：头部系统胶囊展示各系统状态并可聚焦，“系统”页是统一运维墙（每系统卡片含网关逐行启停/重启、控制按钮、告警确认与页签跳转），其余每个页签只嵌入一份统一视图：交易/算法/组合/两融/清算按账户/柜台/产品路由，参考配置统一同步，系统墙动作携带目标系统只作用于对应子系统。模板见 `pitlane-trading/conf/systems.conf.example`。
- 策略也以若干独立进程接入同一块共享内存：C++ 用 `--role strat --seat N [--name NAME] [--acct N] [--qty N]`，Python 用 `pitlane.Desk.open(desk_path, seat=N)`（示例 `python/examples/desk_strategy.py`）；`strategy_seats` 决定引擎排空的席位通道数量，`strategy_spawn` 决定宿主自动 fork 多少个内置 C++ 策略实例，其余席位可留给外部 C++/Python 策略进程。

`run/cluster-{engine,gw,md}.conf` 是一个三节点布局；给每个节点设置不同的 `PITLANE_WORK_DIR` 即可在一台机器上演练：

```sh
# 交易核心机
PITLANE_WORK_DIR=run/node-engine ./build/pitlane_trading --role engine --web 8080 \
    --cluster run/cluster-engine.conf conf/live.conf
PITLANE_WORK_DIR=run/node-engine ./build/pitlane_consensus --cluster run/cluster-engine.conf conf/live.conf
# 交易网关机（这台机器可同时拥有多个柜台和各柜台的多账户）
PITLANE_WORK_DIR=run/node-gw ./build/pitlane_trading --role td --cluster run/cluster-gw.conf conf/live.conf
PITLANE_WORK_DIR=run/node-gw ./build/pitlane_consensus --cluster run/cluster-gw.conf conf/live.conf
# 行情机
PITLANE_WORK_DIR=run/node-md ./build/pitlane_trading --role md --cluster run/cluster-md.conf conf/live.conf
PITLANE_WORK_DIR=run/node-md ./build/pitlane_consensus --cluster run/cluster-md.conf conf/live.conf
```

要再加一台行情机或交易网关机，把 `nodes` 改为 4/5，增加对应的 `peerN`，并在新机器的集群配置里写上 `gateways = ...`。交易核心机的控制台会读取各机上报的网关状态，把远端网关显示为 `running`/`stopped`；启停按钮通过同一条报文通道下发到真正拥有该网关的进程。进程配置也按归属处理：控制台把读取和保存请求送到该进程所在主机，由本机守护进程读写它上报的实际路径，并在该主机命令板上排队重启，不会把修改写到控制台所在机器的同名路径。

每台机器的 `pitlane_consensus` 同时监管本机角色：读取 `<work_dir>/cluster_roles.conf`（`role = engine|md|td|strat|signal|collector|collector-host|app-host [gw=<id>] [seat=N] [name=..] [auto=0|1] [args="..."] [params="k=v;..."]`），以 `--cluster <cluster.conf> --ops-conf <ops.conf> <live.conf>` 启动各角色并在守护进程退出时一并停止（守护进程参数 `--ops-conf`、`--trading-bin` 指定本机配置目录与交易二进制）。运行时修改清单或 `gateways.conf` 会增删/重启/停止对应角色或网关进程；守护进程把本机角色/网关行写入共享板并经网格转发。控制台通过守护进程的 `@host` 配置 RPC（`kHostSys/Gateways/Accounts/Instruments/Apps/Roles`）读写目标主机的配置与角色清单，因此跨机运行中热接入网关对与角色进程、以及单机多进程模式下的同样操作都可在统一控制台完成；`GET /api/cluster` 返回节点号与节点数，运维表单据此显示目标/MD/TD 节点选择。

`engine_hosts` 声明有多少台机器运行交易核心。只有一份交易核心时，它的守护进程可以把委托经任意 leader 转发；有多份时，每份只在自身节点为 leader 时发布，follower 上的守护进程不读取本地委托环，因此两本账不可能同时下单。`account` 只指定控制台默认账户；`accounts.conf` 里的每个资金账户都可按账户下单，分布式交易核心会为每个账户建立独立的现金与持仓校验。

传输默认走普通 UDP。需要时可加 `-DPITLANE_AERON=ON -DPITLANE_AERON_ROOT=/path/to/aeron` 编入可选 Aeron 客户端；先构建 Aeron C 客户端并保持媒体驱动 `aeronmd` 运行，再在集群配置里写 `transport = aeron`。两种传输承载相同的帧，只有所有机器配置一致时才可混用。

控制台仍在交易核心机。行情、行情板与订阅席位板都会从行情机跨到交易核心机，因此策略、行情面板与手工下单可以跨机使用。合约目录在本版本中仍保留在行情机本地。账户交易限制也跟随远端网关状态：某个账户的柜台停掉后，该账户的新单会在交易核心侧直接拒绝，其他账户不受影响。

## 委托、持仓与行情

订单号是 64 位位域：站点、种类、交易日个位、十秒时段、序号，种类由调用方定义。合约目录最多包含 1024 个合约名，编号从 1 开始，可记录关联、标的、衍生品与跟踪关系；夜盘允许开市晚于收市。

报单前先归一化开平与方向。股票、债券、基金、科创板、指数和回购按开仓处理；今昨分账的柜台保留平今与平昨并把普通平仓改为平昨，普通平仓柜台把平今与平昨合并为普通平仓。是否为今昨分账不硬编码品种列表，而是依次按：`InstrSpec` 中显式配置的 `close_style=split|plain`、合约代码的交易所后缀、柜台目录的交易所字段解析，均无则默认为普通平仓。买入、融资买入、买券还券、申购为多头；卖出、融券卖出、卖券还款、赎回为空头。限价 0 会被拒绝。

期货数量有三种拆分方式：先平今再平昨、剩余开仓；只平仓；只平昨。每段不超过最大手数，小于最小手数则不发。向目标持仓调整时一次只发一笔；今昨分账时先平昨；商品期货检查开仓上限，股指按净仓且只平昨。平今、平昨与普通平仓冻结不同持仓；股票卖出扣减可卖量；成交按当时的开平与方向写回今仓、昨仓与总仓。

每笔意图在 `Intent::off` 里带上开平（七个码 `Open 0`、`Close 1`、`ForceClose 2`、`CloseToday 3`、`CloseYday 4`、`ForceOff 5`、`LocalForceClose 6`，编号与 CTP 一致），因此手工单、篮子分段和算法子单可以平仓，而不只是开仓；该字段复用槽位原有的填充字节，记录仍为 56 字节。强平原因放在 `Intent::force_reason`，回报在 `Report::cause` 中原样带回，`Report` 为 64 字节。篮子与 T0 子单若减少净仓即标记为平仓，并截断到可平数量，超出部分留到后续节拍按开仓发出。CTP 适配器把开平映射到 `CombOffsetFlag`，把委托方式映射到柜台条件：`Day` 与 `Passive` 为 GFD 限价，`Immediate` 为 IOC 限价（FAK），`All` 为 IOC 全成或全弃（FOK），`BestFive` 为最优五档即时成交剩余撤销。`Intent::hedge` 携带投机、套利、套保或备兑标记，映射到 `CombHedgeFlag`；C ABI 的 `pl_cmd` 与 Python 的 `insert` 暴露同一字节，未设置时保持投机。

Side 的扩展语义不共用同一枚举：方向仍由 `Side` 表示，锁定、解锁、拆分、合并、分红在订单或清算层表达，行权是独立通道——`ExecNote` 经 `publish_exec` 进入 `execs` 环，由 `TdClient::exercise` 调用 `ReqExecOrderInsert`。清算中的公司行为支持现金分红、送股、拆股与合并（`kClrMerge`），并按 `(name, event_id)` 幂等。合约事实可在盘中由 `reload_facts` / `reload_hours` 在冷路径刷新，不新建槽位，未知合约直接失败；热路径只读。风控超时时按应答、存续、撤单三类计数，进入 `StatusSnapshot` 与控制台状态 JSON。

报柜台前可以限制单笔数量、名义金额与在途笔数，并按未确认、存活期、撤单等待三条时限清理在途单。持仓与资金查询按引擎排队（32 个引擎、64 个账号），同一账号的请求会合并，队列满则失败。

订阅默认接收全部合约，也可以只接收事先允许的合约。涨跌停缺失时用调用方备用价补齐，原始价除以调用方给定的分母，`S` 会话切换记录丢弃。行情时间归入所属交易日：8 点至 18 点不回退，18 点后周一减 3 天、其余减 1 天，凌晨周一减 2 天、其余减 1 天，再跳过周末与休市日。纸面报单与撤单时延在 9:30 前为 0，之后按 10:00、10:30、11:00、11:30、13:30、14:00、14:30、15:00 分成九段，也可以用采样点插值；报单时延为负表示该委托未进入盘口。

## 纸面撮合

纸面撮合同时处理 256 个合约、1024 笔在途委托。新单先经过报单时延，再按当时盘口决定成交、挂出或过期；撤单同样要经过撤单时延。当日单触及自身限价时剩余全部成交，可多于可见量；仅被动挂单的委托一旦会穿越对手价即过期；立即成交单只成交可见量；全成或全弃单在可见量不足时整笔过期。成交价取被动方价格，某档数量归零即删除，同账户买卖自成交时该委托停止撮合。集合竞价取成交量最大的价格，并列时取较高价或更接近参考价者。挂单后逐笔成交减少其前方数量，同向主动成交不与该单成交，后续档位变化不重复扣减。

纸面模式固定使用 `PaperVenue`；`--backtest` 由 `MatchingKernel` 经 `KernelLane` 驱动，入参可以是 v1 七列 tape，也可以是带 `last_qty`、`phase` 的 v2 tape。`phase` 从集合竞价切回连续竞价时，`KernelLane` 调用 `uncross` 并回写竞价成交。Level-2 数据通过 `DepthSnapshot`（每侧最多五档）进入 `DepthFeed`，`Center` 可把它接到 `KernelLane` 或 `PaperVenue::set_levels`；没有 L2 数据时仍走一档行情。

## 历史行情格式与 Parquet

历史行情以三种层次共存：

- **内部热格式**：`.plt` 块式 tape 用于低延迟、按列裁剪回放；`.mbo` 事件 tape 保存逐单快照/增删改撤/成交的完整 `SameEvent` 流，给排队撮合和精确深度回放使用。
- **交换格式**：`.parquet` 是推荐的历史数据标准格式，使用 Apache Arrow Parquet 列式存储，带 `pitlane.format`、`pitlane.schema_version`、`pitlane.time_unit=us`、`pitlane.price_scale=10000`、`pitlane.instrument`、`pitlane.symbol` 等 footer 元数据，pyarrow/DuckDB/Polars/DataFusion 可直接读取。
- **兼容格式**：`.csv` 保留 v1 七列和 v2 九列导入/导出与诊断能力，不再作为唯一落盘格式；现有 CSV 工具链不受影响。

quote Parquet 列：`exch_us, local_us, name, bid_px, ask_px, last_px, bid_qty, ask_qty, last_qty, phase`（前两列 int64 微秒，价格为 x10000 整数）；event Parquet 列：`exch_us, local_us, seq, id, px, qty, aux, aux2, aux3, aux4, name, kind, last, side, act`。读取端兼容 `ts_event/ts_init/ts` 等常见别名、纳秒时间戳自动换算为微秒以及浮点价格按 10000 缩放，方便导入外部行情文件。

Parquet 后端由可选 Apache Arrow C++ 提供，CMake 选项 `PITLANE_PARQUET` 默认开启并自动探测箭头库；找不到时构建内置 stub 并令 `parquet_available()` 返回 false，不影响无 Arrow 环境。后端位于独立静态库 `pitlane_parquet` 与独立翻译单元，不进入热路径的 `-fno-exceptions/-fno-rtti` 核心库。`pitlane-trading` 提供 `.parquet/.csv/.plt/.mbo` 双向转换、自动识别的研究/回测加载、Parquet 录制与 `.plmd` 导出，具体命令和 API 见 [pitlane-trading/README_CN.md](pitlane-trading/README_CN.md) 与 [doc/API_CN.md](doc/API_CN.md)。

## 运维控制台

`ops/` 与 `order/flowgate.hpp`、`order/precheck.hpp` 构成 desk 之上的控制面：封存状态板、按序号应答的操作员环，以及暂停/熔断/风控阻断/停止/重载标志的唯一写入者；按账户与市场维护滚动流量窗口，开平黑名单、分类上限、撤单率与自成交按固定顺序检查；告警按 `reject`/`risk`/`stale`/`jump`/`link`/`gateway`/`order`/`clearing` 分级，行情过期或跳变达到阈值时撤掉该合约全部委托并审计。清算、终表、估值、对账、ETF 展开、费用拆分、基金净值、A/H 与日终流水线在 `clear/`、`study/ah.hpp` 中实现，研究/回测/数据质量/分钟线/日频打分/多源融合/策略跟随见 `pitlane-trading/README_CN.md` 与 `doc/API_CN.md`。

一个 hub 服务多个浏览器会话。账号存于 `run/users.conf`（PBKDF2-HMAC-SHA256），登录选择 **test** 或 **live** 并保持不变，token 通过 `Authorization: Bearer` 或 HttpOnly Cookie 传递，首次启动创建 `admin` / `pitlane` 并强制改密。除 `health` 与 `login` 外每个 `/api/*` 先检查权限位；交易路径不查这些位，权限门只在 HTTP。

| 角色 | 权限 |
| --- | --- |
| `viewer` | 行情、风控查看、运维查看 |
| `trader` | viewer + 手工单、篮子、算法 |
| `risk` | viewer + 控制动作、审计、清算与告警 |
| `ops` | viewer + 网关启停、审计 |
| `admin` | 全部，含账号管理 |

`run/gateways.conf` 声明网关与模式，`run/accounts.conf` 把资金绑定到模式与网关，`run/instruments.conf` 描述标的、tick、乘数、费率、做空与 `gw` 绑定；`run/ops.conf` 保存端口、限额、风控阈值、策略/手工容量与风控规则，`run/` 下的 `products.conf`、`traders.conf`、`rates.conf`、`indicators.conf`、`roles.conf`、`blacklist.conf`、`app-versions.conf`、`risk-acct.conf` 等参考数据由运维页统一维护。手工单与策略共用 OMS/EMS/PMS/RMS，执行容量为启动期软容量（`basket_legs`、`basket_slots`、`algo_slots`、`algo_curve`、`cond_slots`、`chase_slots`、`netting_rows`），`reload` 保持容量不变。`strategies.conf` 每行定义 `id/acct/instrument/kind/window/sign/threshold_ppm/qty/cooldown_ms` 及模式；其余字段与配置语义见 `doc/API_CN.md` 与 `pitlane-trading/README_CN.md`。

HTTP 服务使用单 `poll` 线程，每连接一请求，上限 8 KB；多系统外壳含登录页、系统胶囊与 15 个页签（系统页加 14 个业务页签），系统页为统一运维墙，其余页签嵌入统一视图。核心接口：`/api/health`、`/api/login`、`/api/status`、`/api/system`、`/api/instruments`、`/api/accounts`、`/api/gateways`、`/api/gateway`、`/api/site`、`/api/order`、`/api/basket`、`/api/algo`、`/api/control`、`/api/strategy`、`/api/research`、`/api/releases`、`/api/backtest`、`/api/ledger`、`/api/clearing`（含 `pipeline`/`history`/`period`）、`/api/ah`、`/api/host/health`、`/api/alarms`、`/api/events`、`/api/series`、`/api/ticks`、`/api/history`、`/api/tape/*`、`/api/users`、`/api/user`；完整字段见 `doc/web-api_CN.md`。返回码：0 接受、1 格式错误、2 被阻断、3 被拒、4 环满、5 未知命令。

纸面回放，并在 tape 结束后保持页面打开：

```bash
cd pitlane-trading
../build/pitlane_trading --backtest --tape run/tape.csv --web 8080 conf/paper.conf
TOKEN=$(curl -s -X POST -d '{"user":"admin","password":"pitlane","mode":"test"}' http://127.0.0.1:8080/api/login |
        sed -n 's/.*"token":"\([0-9a-f]*\)".*/\1/p')
curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:8080/api/status
curl -s -H "Authorization: Bearer $TOKEN" -X POST -d '{"name":1,"side":1,"qty":2,"acct":"sim-test"}' http://127.0.0.1:8080/api/order
```

控制台默认只绑回环；需要从其他主机访问时加 `--web-bind 0.0.0.0` 或在 `run/ops.conf` 设置 `bind`，并把网络视为可信：除非反向代理补 TLS，会话走明文 HTTP。

## CTP 期权与行权

CTP 合约目录（`OnRspQryInstrument`）把 `Options`/`SpotOption` 映射为期权，并记录标的、行权价、到期日与看涨/看跌类型。控制台品种页的期权类别可搜索目录中的未订阅期权，选中即通过 `/api/instruments/subscribe` 分配动态席位并订阅行情；`/api/instruments` 同时返回 `instruments.conf` 条目和动态席位（含期权元数据），统一控制台前端而不只是单机页面在订阅后会刷新目录，保留已有合约的界面 ID 不变。期权使用与期货相同的直通下单、盘口、持仓与风控链路。

行权/放弃走独立通道：`ControlPlane` 增加 `OpsKind::Exercise`（`mode=1` 行权、`mode=2` 放弃），HTTP `POST /api/exercise`（`{"name","qty","action":"exercise|abandon","acct","hedge"}`，`GET /api/exercise` 返回最近 64 条进展），校验交易权限、账户归属、账户模式、合约为期权（目录或配置任一认定）、数量与持仓上限后生成 `ExecNote`；`FullFlow::submit_exec` 交给引擎，直连拓扑按账户路由到唯一 TD 分片的 `execs` 环，桥接拓扑写入 `desk->execs`：本机守护进程以 `EntryKind::Exec` 提交复制日志，网关宿主的守护进程应用到本地 `desk->execs`，TD 角色消费后调用 `CtpTdClient::exercise`；TD 写入的进展行经 `ExecLog` 网格报文合并到各宿主共享 `ExecLogBoard`，引擎宿主的控制台读取到与单机一致的行权记录。CTP 适配器填写 `ExchangeID`、`PosiDirection=Long`、非空的 `ReservePositionFlag`；上期所/能源中心根据最近持仓查询快照选择 `CloseToday` 或 `CloseYesterday`（普通平仓在上期所被解释为平昨仓，当日买入的期权当日行权必须平今），其余交易所使用 `Close`。适配器登记 `ExecOrderRef`，处理 `OnRspExecOrderInsert`、`OnErrRtnExecOrderInsert` 与 `OnRtnExecOrder`：`NoExec`/`Unknown` 保持进行中，`OK` 为完成，持仓/资金/权限/数量等错误为拒绝；进展写入共享 `ExecLogBoard`（按 tag 更新，UTF-8 安全截断），控制台品种页展示“行权/放弃行权”面板与记录表。行权日志在引擎进程启动时清空，避免新进程的序号与历史行碰撞。CTP 回报顺序上成交可能晚于终态报单回报到达，适配器保留最近 `OrderRef` 映射使迟到成交仍能解析到原委托，无法解析时记录 `[td] trade unresolved` 警告。

### 期权全链路实测（2026-12-23）

- **历史采集 → 导出**：独立采集器在 SimNow 夜盘对 `au2701C/P760..800` 共 12 个期权订阅采集，停止后生成 4.3 MB `.plmd`（9600 条事件、850 笔成交）；控制台数据页调用 `/api/md-export` 拆出 12 个引用 CSV 与 9 个 `.prints.csv`，状态显示 `rows 9,600 · prints 850`。数据页质量检查 `au2701P800.csv` 得到 1188 行、全部保留（跳变/价差阈值测试时放宽到 5,000,000 ppm，证明期权宽盘口不会误报为数据损坏）；Tape 查看器成功加载 1188 行并展示元数据。
- **研究 → 回测**：控制台研究页以该 CSV 运行（`name=1`）完成，`same_fills=1`，最优因子 EMA/64/持有 1/方向 -1，样本 830、RankIC -0.6808、样本外 356 行 RankIC 0.4071；点“应用到 research.conf”写入 `run/live_both/research.conf`。回测页因子模式（动量/窗口 16/阈值 10 ppm）完成 62 笔成交、基准收益 -1.2081%；被动做市模式完成 49 笔委托、19 次重报、29 次撤单、最大排队 5，两个任务状态均为 `done`，页面无 JS 错误。
- **股票/期货/期权同场互不影响**：同一 `live_both` 实例同时运行 XTP 与 CTP 网关对（CTP 期货与期权共用一个 `ctp-md`/`ctp-td`），在统一控制台“品种交易”页依次真实下单：`600000`（`xtp-live`）买 100 @10.68、`au2702`（`ctp-live`）买 1 @780.92、`au2701C600`（`ctp-live`）买 1 @291.12，三笔均为 `phase=5` 全部成交并成交 1/1 或 100/100；持仓分别落到正确账号与合约（`600000` 今日 200、`au2702` 今日 2、`au2701C600` 今日 2，均含策略/既有底仓），未出现串账号或影响另一类资产。
- **恢复与回报对齐**：TD 恢复查询只为仍处于工作态的旧委托重建活槽位，并把新会话的 `OrderRef` 起步提升到所有已恢复活槽位之上；终态委托不再占用 `live_slot_`，避免跨会话/跨重启的 ref 碰撞把新的成交终态回报写成旧 tag（否则策略成交后 `working` 无法归零，只收到成交价明细而拿不到终态）。
- **注意事项**：SimNow 期权盘口价差可达 50% 以上（如 `au2701C600` 最新 189.64、卖一 291.12），按默认 `price_band_ppm=100000` 会被 RMS 正常拦截；本次测试临时放宽到 `2000000` 下单后已恢复 `100000`，实盘应结合期权流动性与价格带策略由操作员自行配置。统一控制台的动态目录刷新、搜索已订阅合约映射与 `/api/exercise` 记录行映射已在本次前端实测中修复并验证。

### 形式化/穷举验证

项目当前采用**有界模型检验 / 有限状态穷举 + 独立参考模型比对**：测试运行真实 C++ 实现，并在有界输入域或操作序列上与参考规则逐项比较，不是交互式定理证明，也不是覆盖全部线程交错的并发内存模型证明。验证分为两组，均纳入 CTest/CI：

**1. 期权行权链路：`pitlane-trading/tests/option_exercise_check.cpp`（CTest `trading_option_exercise`）**

- 控制面：3 种运行态（运行/暂停/熔断）× 3 账户写法 × 2 合约号 × 5 数量 × 4 模式 × 3 投保 × 有无行权回调 × 回调 0/1，共 4320 组；证明“仅运行态且字段合法、数量不超上限时最多产生一条 `ExecNote`”，被拒绝命令在调用回调前不产生任何 note，note 的 tag/name/acct/qty/kind/hedge 与命令一致。
- 分片路由：0..3 个 TD 分片、账户分配、活跃位与请求账户（含 0 默认账户）共 1036 组；证明“成功入队当且仅当存在归属该账户且活跃的唯一分片”，接口拒绝时任何分片尾部不前移，成功时仅目标分片恰好收到一条原样 note；另验证 leader 闸门关闭、越界槽位、256 深度容量上限、满队列不推进尾部、消费 ack 后不重复投递且容量恢复。
- 行权日志模型：2000 步随机与确定性更新（重复 tag 更新、超过 64 条后覆盖最旧行）；每步与参考有序表比较，证明长度有界、无重复 tag、更新不改变顺序、快照按时间顺序、tag=0 被拒绝且不挤占有效行、`recent` 遵守调用方上限。
- 期权判定谓词：目录类别 5 种 × 目录是否存在 × 配置类别 2 种共 20 组，证明只有目录或配置任一声明为期权时才允许行权。

**2. 核心交易状态机：`pitlane-trading/tests/formal_verify_check.cpp`（CTest `trading_formal_verify`）**

- 前置风控 RMS：250,000 组确定性有限域组合（halted、业务类型、方向、开平、价格/数量、最小变动、手数上下限、订单量与名义金额、日额度、价格带、持仓上限、禁空、可卖数量、在途/窗口委托数、现金），与独立参考规则逐项比较，覆盖所有规则分支及判定优先级。
- L3 订单簿：8,000 步有界模型检查，随机 Add/Modify/Cancel/Trade 与独立 `std::map` 参考模型逐步比对；每步检查 `invariant()`、活跃订单数、各价位数量/委托数、买卖总量、单笔 leaves 与字段，并覆盖非法事件、越界价格、未知/重复订单与订单池满拒绝。
- FanRing 背压环：6,000 步 publish/poll/ack/blocked 模型检查（reader 掩码 1/2/3），对照参考槽位状态验证满环阻塞、确认后回收、非目标读者跳过、重复确认与值保持；另验证 `ring_take` 跳过且不重复投递，以及 tag 模式 `ack_single` 和满环阻塞。
- BroadcastRing 广播环：8,000 步发布/双读者读取模型检查，验证读者游标单调、序号边界、正文精确及落后跳读；另验证晚接入跳过历史、永久停滞读者能追到最新正文而不撕裂。
- 订单生命周期表：9 种阶段 × 10 种事件共 90 个转移全枚举，验证终态（Filled/Cancelled/Denied/Expired）无成功出边且成功目标不为 None。
- OMS 订单状态机：12,000 步 submit/ack/fill/cancel/confirm_cancel/expire/reject/amend 模型检查，对照独立参考订单模型逐字段比较（phase/filled/leaves/avg/version/review/venue 与去重 fill id 环）；覆盖非法转移、重复成交、超量成交封存、撤单后成交、版本号冲突与 amend 快照，并每步核对 `filled + leaves == qty` 及 active/size 不变量。
- FactorEngine 因子引擎：Return/Momentum/Volatility/ZScore/Ema/Rsi/Ofi/Imbalance 8 类因子 × 400 步确定性样本/盘口流，与独立参考公式逐项比较 ready/value/stamp，覆盖整数截断、饱和与窗口预热。
- 清算账本 `ClearingBook`：9,604 步有界穷举（7 种动作的 4 步序列：开仓/平仓/卖空/结算/入金/出金及最低佣金）与 700 步随机多品种/多币种全功能操作序列，对照独立参考模型逐项比较成交回报、FIFO 平今/平昨费用、卖空、多空持仓、费用/印花税、出入金/费用利息/份额申赎、公司行为（幂等、拆并股校验、空头送股拒绝、现金分红税）、结算与日终记录、终表全部字段与会计恒等式、NAV/回撤、成交/现金/日终环容量、对账（含仅 PMS 行）与 `ClearingBoard` 双缓冲；非法数量/价格/超额出金/扩股合并等拒绝不改变状态。
- 清算任务板与多系统合并：`ClearTaskBoard` 800 步随机转移校验提交、启动、步骤推进、完成、取消与淘汰，以及槽位、流水线和容量边界；多系统清算页合并校验 155 个正常页与 37 个坏页的账户/合计守恒、`_sys`/`_sysName`/`_native_id` 标记保留原字段、失败页不改变已有结果，以及不同节点复用相同原生账户 id 时仍可区分。
- 两组测试仍需与 `trading_ctp`、`trading_option_exercise`、`trading_federation_clearing`、`ops`、`verify`、`trading_session_frontend` 一起回归。

**假设与边界**：验证覆盖控制面校验、引擎路由、共享日志、期权类别判定、RMS 规则、订单簿数据结构不变量、两类共享环、清算账本/任务板/多系统合并的有界操作序列；清算模型的并发内存序、真实跨主机网络/文件系统与柜台适配器具体字段编码由原子操作、跨地址集成测试、双 7x24 实盘 API/浏览器控制台审计和 CTP/XTP SimNow 联调覆盖（2026-12-28：XTP 12 笔 + CTP 2 笔真实成交的统一清算、跨非回环地址远端、浏览器 live 模式统一清算与远端出入金入账；以及 2026-12-23 `au2701C600` 行权/放弃流程）。柜台/交易所最终裁决、网络断连重连、多线程/多进程内存序与并发交错不在当前模型内，由原子操作、压力测试、sanitizer 和真实联调覆盖。运行命令：`./build/pitlane_trading_test_option_exercise`、`./build/pitlane_trading_test_formal_verify`。

## 构建和安装

需要 CMake 3.16 或更高版本，以及支持 C++17 的编译器。历史行情 Parquet 适配为可选项：检测到 Apache Arrow C++ 头文件与 `libarrow`/`libparquet` 时自动启用，也可用 `-DPITLANE_PARQUET=OFF` 关闭；未安装时构建 stub，其余功能与测试不受影响。在仓库根目录执行：

```bash
cmake -S . -B build
cmake --build build
cd build && ctest --output-on-failure
```

共享或虚拟化主机请在配置时加 `-DPITLANE_RELAX_LATENCY=ON` 再跑 `ctest`；默认的严格构建会执行行情到委托的上限，需要 [doc/HOST_TUNING_CN.md](doc/HOST_TUNING_CN.md) 中的静默主机配置。需要地址错误与未定义行为检测时，用 `-DPITLANE_SANITIZE=ON` 另建一个构建目录。安装用 `cmake --install build --prefix /opt/pitlane`。

### T2T 基准

项目只有一种标准 T2T：生产 `--mp` 控制台拓扑（`trading_t2t_mp`，MD 分片发布 → TD 网关收到委托），由 [scripts/t2t_bench.py](scripts/t2t_bench.py) 统一驱动；标准 T2T 探针模式显式排除 paper 行情转发（跳过 `kPaperReader` 的 `desk->quotes` 发布，生产非 T2T paper 拓扑仍保留该转发），回报回传和纸面撮合均不在测量范围内；定义、协议、环境、门限与历史基线集中在 [doc/T2T_BENCHMARK_CN.md](doc/T2T_BENCHMARK_CN.md)，机器可读基线在 [doc/benchmarks/t2t_baseline.json](doc/benchmarks/t2t_baseline.json)。

测试环境：Ubuntu 26.04.1 LTS、内核 `7.0.0-56-generic`、root 虚拟机（`CapEff=000001ffffffffff`）；Intel Core Ultra 5 225H，8 逻辑 CPU（虚拟化拓扑报告 8 socket × 1 物理核）、NUMA 0，无 cpufreq governor 接口，THP `never`，显式大页 75（空闲 0），`RLIMIT_MEMLOCK` 8 MiB；GCC 15.2.0 `Release`（`-O3 -DNDEBUG`），`PITLANE_ENABLE_PERF=ON`、`LTO=ON`、`NATIVE=ON`，`RELAX_LATENCY=ON`、`SANITIZE/PGO=OFF`。共享虚拟化主机存在宿主机调度抖动，按主机调优规则使用 relax 门限采集并照常记录实际纳秒值；完整环境元数据见 [doc/benchmarks/t2t_baseline.json](doc/benchmarks/t2t_baseline.json)。

| 标准 T2T | 2027-01-02 中位数（5 次运行 × 5 批 × 2000 样本） |
| --- | --- |
| `t2t` | p50 340 ns · p90 684 ns · p99 1766 ns · p999 2651 ns · raw p999 186980 ns · max 2751 ns · stalls 118 |

5 次独立运行全部通过 relax 门限，逐次 p99 为 1698 / 1766 / 1769 / 1934 / 1759 ns，5 次均 ≤ 2 µs，中位 p99 为 1766 ns。T2T 路径沿用槽位布局优化轮次：大行情槽位把发布字、热字段前缀与探针时间戳放在同一行，小委托槽位保持消息体与发布字同处一行；生产者在发布后对下一槽位第二行做写意图预取；OMS 以单次哈希探测完成查重、插入、查找与删除；tag 生成避开本地时间与取模除法，资金预算在倍数为 1 时跳过除法。本轮在日志模块完成非核心设计取舍调整后于同一共享主机复测，p50 335→340 ns、p99 1880→1766 ns、p999 2617→2651 ns，5 次运行均低于 2 µs；宿主机抢占仍使 `raw_p999` 达到 187 µs（`max` 2751 ns）；专用主机上请用严格构建复测（`cmake -S . -B build-strict -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON` 后运行 `scripts/t2t_bench.py --build build-strict --runs 5`）。T2T 探针在虚拟化拓扑下使用全部在线 CPU（`pinned_cpus=0..7`），日志落盘不参与测量（热路径仅做无锁分片入队）。

```bash
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON
cmake --build build-perf -j --target pitlane_trading pitlane_trading_test_t2t_mp
python3 scripts/t2t_bench.py --build build-perf --runs 5 --out doc/benchmarks/t2t_baseline.json
```

严格构建门限：p99 ≤ 2 µs、p999 ≤ 5 µs；共享/虚拟化主机或 sanitizer 构建使用 `-DPITLANE_RELAX_LATENCY=ON`（50 ms/100 ms）或 `-DPITLANE_SANITIZE=ON`。主机调优见 [doc/HOST_TUNING_CN.md](doc/HOST_TUNING_CN.md)。

### 订单簿回放与 mutation/query 基准

`pitlane_book_bench` 用真实 `.mbo` tape 回放（`--mbo-tape`）或固定版本化 `equity_mbo_v1` profile（`ReplayProfile`/`replay_generate`）测 L3 订单簿：固定种子、42/33/12/13 的 add/cancel/modify/trade 比例、burst/normal/quiet 到达间隔、近 touch 几何档位、全成/部成成交，以及 FNV stream/state/sink 校验和。基准同时度量写操作 mutation（`add`/`cancel`/`modify`/`trade`）和读操作 query（`best`/`depth`/`metrics`/`level`；默认每次 mutation 后 2 次 query，即 1:2），使用新增的一次遍历 `OrderBook::metrics`（`BookMetrics`：最优盘口、双边深度/档位数、价差、mid、买卖失衡 ppm），并对 invariant、零拒绝、事件/query 比例、tape roundtrip 与 p99 设门限（严格构建 mutation 1000 ns / query 500 ns；relax/sanitize 20 ms / 10 ms）。`pitlane_trading_bench` 的 `feed_apply` 也已改为同一 profile 流经 `MboFeed::apply`，替代原先的手工 add/cancel 循环。定义、协议、基线与历史见 [doc/BOOK_BENCHMARK_CN.md](doc/BOOK_BENCHMARK_CN.md)，机器可读基线在 [doc/benchmarks/book_baseline.json](doc/benchmarks/book_baseline.json)。

| 操作（10 万事件 + 20 万 query，5 次运行中位数） | p50 ns | p99 ns |
| --- | ---: | ---: |
| `mutation_all`（add/modify/cancel/trade） | 39 | 113 |
| `query_all`（best/depth/metrics/level） | 48 | 173 |

```bash
cmake --build build -j --target pitlane_book_bench
python3 scripts/book_bench.py --build build --runs 5
```

### 日志模块基准

日志基准在独立基准工程中运行，用统一消息模板、主机、编译选项与驱动脚本对比 pitlane `WireLog`、Quill、Binlog 与 BqLog，主对比为 Quill。基准覆盖 `latency_burst`、`latency_single`、`disabled` 与 `throughput` 四类场景（1/4 线程、统一 `order_accept` 六字段模板、`-O3 -DNDEBUG -march=native`、5 轮中位数），延迟只计 `log()` 调用，吞吐统计生产者时间、后台排空、CPU、峰值 RSS、输出字节与丢弃计数；测试机制、完整基线与对比结论见 [doc/LOG_BENCHMARK_CN.md](doc/LOG_BENCHMARK_CN.md)。Binlog 与 BqLog 在早期 3 轮完整对照中吞吐更高，但热路径延迟高于 pitlane 与 Quill。

| 日志基准（2027-01-02，5 轮中位数） | pitlane `WireLog` | Quill |
| --- | --- | --- |
| `latency_burst` 1T / 4T（mean / p50 / p99，ns） | 82.3 / 73.7 / 152.6；83.1 / 69.0 / 178.7 | 87.5 / 74.9 / 184.7；81.8 / 67.8 / 184.2 |
| `latency_single` 1T / 4T（mean / p50 / p99，ns） | 166.0 / 89.0 / 806.8；174.7 / 141.1 / 549.0 | 162.3 / 84.6 / 750.3；175.9 / 134.0 / 570.8 |
| `disabled`（mean / p50 / p99，ns） | 0.689 / 0.652 / 0.677 | 0.632 / 0.611 / 0.646 |
| `throughput` 1T / 4T（total ms / producer ms / rec/s / RSS KB） | 122.9 / 24.4 / 8.14M / 58,832；468.0 / 53.8 / 8.55M / 218,556 | 156.9 / 58.5 / 6.38M / 61,640；627.4 / 63.2 / 6.38M / 281,660 |

### 行情列式数据层（tickcol）

`tickcol/` 提供可选的行情列式数据层（详见 [doc/TICKCOL_CN.md](doc/TICKCOL_CN.md)）：自描述 zstd 块压缩列存（`TickStoreWriter/Reader`，按市场/标的/频率分区、追加版本、列投影与时间范围跳块、payload 哈希/损坏/截断 fail-closed、块前缀单次读与整块 payload 缓冲复用）、64 字节对齐的 `TickFrame`/`TickFrameView` 与无锁发布前缀 `TickEngine`、库内算子（`tickcol_bars`、`tickcol_sma`、`tickcol_ema`、`tickcol_quote_stats`）、标准化特征张量（`TickFeatureBuilder`/`TickTensor`，可写 `.npy`，支持复用 scratch）、mmap 原始行情严格原始时间戳零拷贝转码（`I64x8`/`I32x6`，并可通过 `TickRawDecoderTable` 注册自定义交易所布局）以及基于既有 `ReplicaLog` 的 `TickReplicaSet` 异步/半同步复制语义。`PITLANE_ENABLE_TICKCOL`（默认 ON）创建携带 zstd `dl` 依赖的 `pitlane_tickcol` 接口目标；核心 `pitlane` 不再链接 `dl`，`-DPITLANE_ENABLE_TICKCOL=OFF` 可在不构建该模块时编译核心/交易项目。`tickcol/catalog.hpp` 提供不可变数据集快照清单（内容/前缀/schema 摘要、父快照来源、原子保存加载、完整性校验、增删改差异与按钉住版本/时间范围的快照隔离读取）。`pitlane-trading/tickcol_research.hpp` 提供 `TickResearchPipeline`（`DepthSnap`/`RawFrame` 转 canonical quote、写引擎/列存、bars/盘口统计/特征张量），由 `trading_tickcol_research` 覆盖。`pitlane-trading` 默认把内置 tickcol 适配器链接进交易控制台，数据页可操作目录快照、CSV 导入、K 线/盘口统计/特征导出；`include/pitlane/tickcol/adapter.hpp` 定义可插拔适配器契约，外部同类型项目编译共享库并在 `tickcol.conf` 中指定 `adapter` 即可复用同一套控制台 API 与页面。`pitlane_tickcol_bench` 使用固定 `equity_mbo_v1` 投影行情（或 `--raw-file`）验证 1 写:2 查混合负载、zstd 列存读/投影/范围与原始转码；`scripts/tickcol_bench.py` 记录并发布前校验 [doc/benchmarks/tickcol_baseline.json](doc/benchmarks/tickcol_baseline.json)。当前包含 CPU 内核与连续张量/`.npy` 输出；CUDA/GDRCopy 运行时作为独立可选目标面向 GPU 主机。

```bash
cmake --build build -j --target pitlane_test_tickcol pitlane_trading_test_tickcol_research pitlane_tickcol_bench
./build/pitlane_test_tickcol && ./build/pitlane_trading_test_tickcol_research
python3 scripts/tickcol_bench.py --build build --runs 5
cmake -S . -B build-no-tickcol -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_TICKCOL=OFF \
    -DPITLANE_BUILD_TESTS=OFF -DPITLANE_BUILD_TRADING=OFF -DPITLANE_BUILD_SHARED=OFF -DPITLANE_BUILD_CAPI=OFF
cmake --build build-no-tickcol -j --target pitlane
```

默认构建使用 `-O3`、LTO、`-march=native`，以及 `CMakeLists.txt` 中的无运行时开销选项（`-fno-exceptions`、`-fno-rtti`、`-fno-semantic-interposition`、`-fno-plt`、`-fno-stack-protector`、`-fno-threadsafe-statics`、`-ffp-contract=fast`、`-fno-math-errno`），自动向量化上限为 256 位（`-mprefer-vector-width=256`、`-mno-avx512f`），链接使用 `-z now -z relro`。换 CPU 或工具链不支持 IPO 时用 `-DPITLANE_NATIVE=OFF` 与 `-DPITLANE_LTO=OFF`。配置指导优化（PGO）覆盖核心库、`pitlane_trading`、CTP 适配器、测试与 bench；两次构建必须复用同一个构建目录，GCC 才能找到 `.gcda`：

```sh
cmake -S . -B build-pgo -DCMAKE_BUILD_TYPE=Release -DPITLANE_ENABLE_PERF=ON -DPITLANE_PGO=GENERATE
cmake --build build-pgo -j
./build-pgo/pitlane_trading_bench
(cd pitlane-trading && ../build-pgo/pitlane_trading --full conf/paper.conf)
cmake -S . -B build-pgo -DPITLANE_PGO=USE
cmake --build build-pgo -j
```

训练要覆盖你关心的路径；`USE` 会把未训练到的代码当作冷路径，不会因此构建失败。本容器上用 `trading_bench` 加一次纸面盘全流程训练后，PGO 相对上述选项没有可复现的收益，因此保持可选；换目标主机前先重新测量。热路径的打包清零、拷贝与价格比较使用 SSE2/SSE4.2 与 256 位 AVX/AVX2 内建函数，并提供标量回退，不使用 AVX-512。共享区与 `ByteArena` 默认走显式大页（hugetlbfs / `MAP_HUGETLB`，不用 THP），不可用时回退普通页；`thp_disable`、`hugepage_count_ensure`、`mem_lock_all` 与 NUMA membind 共同完成进程环境配置。警告保持开启并视为错误。

一次构建得到 `libpitlane.a` 与 `libpitlane.so`，目标文件位置无关，静态库也可再链入其他动态库；只需静态库时加 `-DPITLANE_BUILD_SHARED=OFF`。安装会放入 `include/pitlane` 下的头文件。其他程序用 `-lpitlane` 链接，并确保运行时能找到 `libpitlane.so`。

`pitlane_trading` 提供这几种运行方式：`--full` 启动纸面中心（加 `--web PORT` 同时开网页），`--serve` 让实盘控制台常驻、接受手工与算法单，`--backtest` 回放 tape，`--research` 扫描因子网格，`--record` 录制 CSV 行情 tape，`--record-block` 按合约录制块式 tape 供数据页回看，`--mbo-feed FILE|UNIX_SOCKET|udp://GROUP:PORT` 把逐笔深度接入 `--full`/`--serve`（可配 `--mbo-feed-alt` 做 A/B 双路、`--mbo-snapshot` 做缺口重同步、`--mbo-slots` 扩槽）；各模式见 `pitlane-trading/README.md`。`pitlane_trading_bench`（需以 `-DPITLANE_ENABLE_PERF=ON` 构建）量纸面中心与逐笔接入路径，不链接券商库。

## 许可证

MIT。见仓库根目录 `LICENSE`。
