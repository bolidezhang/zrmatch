# zrmatch

面向 1000+ 金融产品的低延时撮合服务。

- 语言与平台：C++20，Linux / Windows
- 撮合原则：价格优先、时间优先
- 订单类型：限价单、市价单、带保护价的市价单、撤单
- 目标：匹配算法延时 < 1µs，吞吐 > 5,000,000 笔/秒
- 依赖：[zrqueue](https://github.com/bolidezhang/zrqueue)（数据通路）、[zrlog](https://github.com/bolidezhang/zrlog)（诊断日志）

## 当前状态

已实现**撮合服务**：单线程撮合内核 + 跨进程共享内存 SPSC 环（`match_in` / `match_out`）
+ 三进程角色（sequencer / matcher / distributor）+ 多分片 master/worker（一份集群配置 +
内置 supervisor）+ 池/索引容量可配置。

```text
zrmatch/
├── include/zrm/      内核（头文件）：类型、消息、订单池、索引、价格梯、簿、撮合、分片、环、
│                     共享段、阶段探针（probe.hpp）
├── src/              冷路径（.cpp）：JSON、配置、共享内存、进程管理、绑核、各角色
├── apps/zrmatch/     服务入口（角色与参数分发）
├── tests/            单元、语义、差分、配置、共享段与三进程端到端测试（83 用例）
├── benchmarks/       内核+环基准 / 跨进程 zrm_xbench / 回放 zrm_replay / 归因微基准 zrm_micro
├── config/           示例配置：shard0.json（单分片）、cluster.json（集群 2 分片，带容量与绑核）
├── tools/            isolate_core.ps1（Windows 上为撮合核迁移设备中断 / 时钟 tick）
└── docs/             设计文档（8 篇）
```

## 架构

三个独立进程经共享内存段的两个 SPSC 环通信：

```text
sequencer ──match_in──▶ matcher ──match_out──▶ distributor
  定序                   撮合服务                 分发服务
      OrderRequest 64B            ExecutionReport 64B
      SpscRingBuffer 环           SpscRingBuffer 环
```

- **sequencer（定序）**：给到达的命令定序并写入 `match_in`，同时在 `ts_in` 打点（内核不读时钟）。
- **matcher（撮合服务）**：从 `match_in` 批量取命令，逐条 `Shard::process`，事件经 `RingSink`
  批量写进 `match_out`；唯一创建共享段并 placement-new 构造环的进程。
- **distributor（分发服务）**：从 `match_out` 读出事件并分发（演示里写到文件/终端）。

内核（`include/zrm/`，全为头文件模板）是无指针的纯状态机：

- `Shard<Orders, IndexCap, Probe>`：一个分片的全部撮合状态，含
  - `OrderPool`：定长订单池（`OrderNode` 一条缓存行），LIFO 空闲栈，启动时逐页预触；
  - `OrderIndex`：订单号 → 槽位的开放寻址哈希（线性探测 + 回移删除，负载因子 ≤ 0.5）；
  - 各产品 `SymbolBook`。
- **容量可配置**：`Orders` / `IndexCap` 非 0 为编译期容量（内联 `std::array`，默认配置走
  `DefaultShard = Shard<2^18, 2^19>`）；为 0 为运行时容量（堆上 `unique_ptr`，从配置的
  `order_pool_capacity` / `index_capacity` 取，走 `RuntimeShard = Shard<>`）；
  `with_shard(cfg, fn)` 按配置选类型。`Matcher::init` 缓存 `OrderPool::View` / `OrderIndex::View`
  （裸指针 + 计数指针 + mask/bits），热路径不再经池/索引对象二次加载。
- `SymbolBook`：买卖各一个 `DenseLadder`（tick 网格价格梯：占用位图 + 缓存最优档；`Level` 16B，
  每档一条侵入式 FIFO 链；节点 `prev`/`next` 是 32 位槽位下标而非指针，整簿可按偏移重定位；
  价格 → 档下标用定点倒数乘法 `mulhi64`，无除法）。
- `Matcher`：单产品撮合逻辑，价格优先、时间优先；支持限价单、市价单、保护价市价单与撤单。
- `ReportSink` concept：内核只依赖五个 noexcept 事件方法；生产用 `RingSink`
  （`alloc_bulk` 预留 → 就地写 → `commit` 一次发布），测试/基准用 `BufferSink`。
- **多分片**：一份集群配置（`config/cluster.json`，`shards[]`）描述多个分片，每个分片是一个
  独立 matcher 进程（段名 `zrm_<instance>_shard<id>`）；`zrmatch --config cluster.json master`
  拉起并看护所有分片（崩溃退避重启、优雅停机）。跨分片校验：`shard_id` 唯一、产品号全局唯一、
  各分片 `[min_id, max_id]` 区间互不重叠。

关键约束：热路径零分配、零锁、零系统调用、零异常、不读时钟；价格数量为 64 位定点整数；
时间优先用到达序号（`seq`）而非墙钟；`trade_id` = `symbol(32b) | epoch(32b) | per_symbol_seq(64b)`，
确定性可重放。共享段布局与创建/附着规则见 [docs/03](docs/03-matching-kernel.md)。

命令行子命令与标志：`sequencer`（定序）、`matcher`（撮合服务）、`distributor`（分发服务）。

## 构建与运行

```bash
# Windows（VS 2026）
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# Linux
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

依赖（zrqueue / zrlog / fmt）都是 header-only，已收进仓库的 [third_party/](third_party/)，
**无需外部检出即可构建**。换环境或升级时用
`-DZRM_ZRQUEUE_INCLUDE_DIR=<path> -DZRM_ZRLOG_INCLUDE_DIR=<path>` 覆盖；版本与更新方式见
[third_party/README.md](third_party/README.md)。

VS Code 用户可直接用 `.vscode/` 里的配置：`Ctrl+Shift+B` 构建，`Ctrl+Shift+P` →
`Tasks: Run Task` 选测试 / 基准 / 演示，或 `F5` 选调试配置。

三个角色是独立进程，经共享内存通信：**sequencer（定序）→ matcher（撮合服务）→ distributor（分发服务）**。

```bash
# 一键演示：拉起 matcher 与 distributor 子进程，本进程发命令
./build/Release/zrmatch --config config/shard0.json demo --count 1000000

# 或分三个终端
./build/Release/zrmatch --config config/shard0.json matcher
./build/Release/zrmatch --config config/shard0.json distributor --dump events.csv
./build/Release/zrmatch --config config/shard0.json sequencer --count 1000000

# 清理残留的共享段（POSIX 上需要；Windows 上句柄全关后自动消失）
./build/Release/zrmatch --config config/shard0.json clean

# 多分片：一份集群配置 + 内置 supervisor（nginx 式 main/worker）
./build/Release/zrmatch --config config/cluster.json master          # 拉起所有分片的 matcher
./build/Release/zrmatch --config config/cluster.json clean           # 清所有分片的段
./build/Release/zrmatch --config config/cluster.json --shard 0 sequencer --count 1000000
./build/Release/zrmatch --config config/cluster.json master --run-ms 5000   # 跑 5 秒后自动停机

# 内核微基准（纯撮合，不含环）
./build/Release/zrm_bench 1000000 --products 1000 --ticks 2048 --reps 5

# 环基准（--ring）：经 match_in + match_out 两个环；吞吐 3 线程、RTT 2 线程
./build/Release/zrm_bench 1000000 --products 1000 --ticks 2048 --reps 5 \
    --ring --cpu 10 --cpu2 12 --cpu3 14

# 跨进程基准：先起 matcher，再用 xbench 附着上去（本进程当 sequencer + distributor）
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12 &
./build/Release/zrm_xbench --config config/shard0.json --count 2000000 \
    --mode throughput --cpu 10 --cpu2 14 --reps 5 --warmup-reps 1
./build/Release/zrm_xbench --config config/shard0.json --count 200000 \
    --mode latency --id-base 5000000 --cpu 10 --reps 5 --warmup-reps 1 --stop

# 集群配置：--shard <id> 附着单分片；--all-shards 并发压测全部分片（仅吞吐）
./build/Release/zrm_xbench --config config/cluster.json --shard 1 --mode latency --count 200000
./build/Release/zrm_xbench --config config/cluster.json --all-shards \
    --count 1000000 --reps 3 --warmup-reps 1 --stop

# 回放基准：把预生成的中性命令流回放给内核
./build/Release/zrm_replay --gen mixed.csv --products 8 --count 1000000 --seed 1
./build/Release/zrm_replay --replay mixed.csv --reps 5 --cpu 12

# 归因微基准：工作集对比 / 峰值活单 / 索引容量扫描 / process() 阶段拆解
./build/Release/zrm_micro --samples 300000 --products 1000 --ticks 2048 --reps 3 --cpu 12
```

`--spin yield|pause|nothing`（默认 `pause`）控制所有忙等点的空转策略；`zrm_bench` 与 `zrm_xbench`
共用 `benchmarks/bench_spin.hpp` 里的同一份实现。

绑核（可选）：

```bash
# 列出逻辑核与 P/E 分类，并给出建议的撮合核
./build/Release/zrmatch --cpus
./build/Release/zrm_bench --cpus

# 单角色绑核：--cpu 绑本线程，--realtime 提高线程优先级（Windows 无需管理员）
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12
./build/Release/zrm_bench 1000000 --products 1000 --cpu 12 --realtime

# 三进程演示：三个角色各绑一个核。sequencer 与 matcher 不能同核
# （两个自旋进程挤一个核会互相饿死，程序会拒绝启动）。
./build/Release/zrmatch --config config/shard0.json demo --count 1000000 \
    --matcher-cpu 12 --distributor-cpu 14 --sequencer-cpu 10
```

不传 `--cpu` 时由 OS 调度，这是默认行为。

单分片配置只描述本分片的产品列表；集群配置用 `shards[]` 描述多个分片（每项可带 `cpu` 绑核与
`order_pool_capacity` / `index_capacity` 容量；省略用默认 2^18 / 2^19）：

```json
{
  "shard_id": 0,
  "symbols": [
    { "id": 0, "base_price": 10000, "tick_size": 1, "num_ticks": 2048 }
  ]
}
```

```json
{
  "instance": "cluster",
  "shards": [
    { "shard_id": 1, "cpu": 12, "order_pool_capacity": 32768, "index_capacity": 65536,
      "symbols": [ { "id": 11, "base_price": 10000, "tick_size": 1, "num_ticks": 2048 } ] },
    { "shard_id": 2, "cpu": 14, "symbols": [ { "id": 21, "base_price": 20000, "tick_size": 5, "num_ticks": 512 } ] }
  ]
}
```

容量字段约束：非 0 时必须是 2 的幂、不超过上限（池 2^24 / 索引 2^25）、
`index_capacity >= 2 * order_pool_capacity`；`config_hash` 混入有效容量。

## 实测（Intel Core Ultra 5 125H，MSVC 19.51 `/O2 /GL /DNDEBUG`）

2026-12-13 测得。每个配置 5 轮取中位数；命令流预生成，`rdtsc` 逐条计时。
内核微基准绑 P 核 12。

| 指标 | 结果 | 目标 |
|---|---|---|
| 测试 | 83 个用例、34387431 项检查全部通过 | — |
| 三进程端到端（8 产品，100 万条） | 187 万事件，零丢弃 | — |

> **轮间噪声大**：未隔离核且机器常有其他负载（VirtualBox 等），同配置不同次运行吞吐可差近一倍、
> p50 可跳几十纳秒；**取量级，不要取单点**，跨轮对比以同一时间窗口的交替运行为准。

**内核微基准**（100 万条命令，每产品 2048 档；池/索引为生产尺寸 2^18/2^19；5 轮中位数，绑 P 核 12）：

| 产品数 | 吞吐 | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| 1 | 26.41 M 笔/秒 | 41.4 ns | 161.6 ns | 199.7 ns | 301.8 ns |
| 10 | 17.46 M 笔/秒 | 44.1 ns | 166.9 ns | 204.3 ns | 305.8 ns |
| 100 | 14.98 M 笔/秒 | 72.1 ns | 187.0 ns | 279.1 ns | 410.7 ns |
| 1000 | 8.79 M 笔/秒 | 177.6 ns | 232.4 ns | 420.7 ns | 689.8 ns |

> 吞吐 5 轮的 [min, max] 区间约 ±20%（如 1 产品 18.86–28.48 M），p50 同样有抖动
> （100 产品 49–72 ns 间跳）。**取量级，不要取单点。**

> **重要修正**：早期版本的内核基准用了 2^20/2^21 的超大池/索引（工作集是生产配置的 4 倍），
> 量到的是缓存局部性而非撮合能力——当时记录的 9.0–9.45 M/s、p50 176–186 ns 偏低。
> 改为生产尺寸后 1–100 产品吞吐翻倍、p50 降到 41–72 ns。**跨配置比较内核时，池尺寸必须一致。**
> 近期复测同量级：1/8/100/1000 产品 p50 ≈ 42–48 / 44–52 / 55–72 / 180–207 ns、吞吐 ≈ 24–28 /
> 20–23 / 15–19 / 8–9 M/s。

1000 产品的簿与索引工作集约 160MB，远超 L2/L3，每条命令要付 3 次 DRAM 缺失
（簿头 → 档位 → 订单节点），因此 1000 产品仍是 ~9 M/s 的内存墙，与产品数少时差距大。

> **p99.9 不可作承诺。** 同配置不同轮次间 p99.9 波动可达 50%，
> 主要反映调度抖动与缺页。要拿到可承诺的数字必须绑核 + 隔离核，
> 并用 `perf stat` 确认无缺页、无上下文切换。
> 改进方向见 [docs/03 §7](docs/03-matching-kernel.md)（紧凑顶层表、批次预取、大页），
> 这些是已设计但未实现的，可在需要更大余量时做。
>
> **已做并测过但未收益的实验**（保留在非 main 分支）：布隆前置过滤（负收益，已撤回）、
> 索引预取（无改进）、大页 + 热状态单行（无改进）、稀疏档位（无性能收益）。见 docs/03 §2.3、docs/06 §2.2.1。
>
> **容量可配置**：配置显式给 `order_pool_capacity` / `index_capacity` 时走运行时容量
> （`RuntimeShard`，堆上分配）；默认走编译期容量（`DefaultShard`，内联数组，零额外间接）。
> 同窗口交替 A/B：默认路径与改动前基线无退化；缩容（如 32768/65536）在多分片跨进程里
> 聚合吞吐 15.19 M → 44.09 M cmd/s、单条 p50 ~510 → ~300 ns。

**绑核实测（1000 产品，旧大池口径，各 2 轮，3 次取中位数）**：

| 配置 | 吞吐 | 说明 |
|---|---|---|
| 不绑核 | 6.78 / 7.19 M | 线程在多个 P 核间迁移，摊薄中断与调度抖动 |
| 绑 P 核 12 | 6.79 / 6.85 M | 与不绑核基本持平 |
| 绑 P 核 12 + `--realtime` | 5.95 M | 高优先级反而变慢 |

结论与常见预期相反：**这台机器上绑核没有收益，实时优先级还有负收益**。
原因是单线程微基准本身不与其他线程争核，绑核带来的主要变化是把所有中断
都固定到一个核上；实时优先级则让它抢占了本该处理中断的调度时机。
绑核的价值在于**消除迁移抖动、让尾延时可复现**，而不是提升吞吐——
要拿到可承诺的 p99.9，仍需绑核 + 隔离核（Linux `isolcpus`）+ 中断迁移。

P 核与 E 核的吞吐差异是真实的：同一二进制、同一命令流，P 核（12 / 14）
6.5–6.7 M，E 核（4）4.23 M。选错核会让吞吐掉三分之一。`--cpus` 会按
`EfficiencyClass` 标出 P/E（Windows 语义：数值越大性能越高，P 核是最大的那一档）。

**环基准（`--ring`，1000 产品，绑 P 核 12 / 14，5 轮；旧口径：只经 `match_in`、consumer 用
`BufferSink` 不写 `match_out`）**：

| 指标 | 纯内核 | 经 match_in 环 | 增量 |
|---|---|---|---|
| 吞吐（饱和） | 9.39 M | 8.95 M | 约 0（两端并行） |
| p50 单条 RTT | 171.6 ns | 394.6 ns | +223 ns |
| p99 单条 RTT | 412.7 ns | 713.8 ns | +301 ns |
| p99.9 单条 RTT | 688.4 ns | 1114.5 ns | +426 ns |

单条 RTT 的 +223 ns 就是一次跨核环传递（release 写 + acquire 读 + 缓存行迁移）。
未绑核时 p99.9 曾高达 10µs，绑两个 P 核后降到约 1.1µs——尾延时全靠绑核。
仍超 1µs 是因为没有隔离核。详见 [docs/06 §2.1.2](docs/06-validation-and-risks.md)。

> **默认空转策略已从 `yield` 改为 `pause`**（与 `zrm_xbench` 一致）：同配置下环基准
> p50 394.6 → 331.5 ns（−16%）、max 5.8 ms → 69.7 µs。上表是改之前的 `yield` 口径。
>
> **新口径（2026-12-19 起）**：`--ring` 同时经 `match_in` 与 `match_out`（吞吐 3 线程，
> RTT 2 线程，producer 兼作 distributor 等终态回报被消费），与 `zrm_xbench --mode latency`
> 一致。多一个出口环使 RTT p50 约增 250–300 ns；新口径下 1000 产品吞吐 ≈ 6–7 M cmd/s、
> RTT p50 ≈ 520–550 ns（`stalls=0 dropped=0`，绑核 10/12/14）。新旧口径不可直接比较。

**跨进程基准（`zrm_xbench`，Windows 裸机，sequencer 核10 / matcher 核12 / distributor 核14，
均带 `--realtime`，空转策略默认 `pause`，8 产品）**：

| 指标 | 结果（2 轮预热 + 7 轮计时，中位数 [min, max]） |
|---|---|
| 吞吐（sequencer→matcher→distributor，三核） | 14.16 M cmd/s [13.72, 15.84]，`stalls=0` |
| 端到端 p50 | 420.7 ns [418.7, 425.3] |
| 端到端 p90 | 483.4 ns [482.1, 486.1] |
| 端到端 p99 | 566.9 ns [564.2, 575.6] |
| 端到端 p99.9 | 773.9 ns [771.9, 852.0] |
| 端到端 max | 225.8 µs（7 轮 92–226 µs） |

这是当前最佳记录：p50 七轮跨度 6.6 ns、p99.9 跨度 80 ns，可复现性最好。
`stalls=0` 说明吞吐是撮合能力而非背压。完成判定用"终态回报数 == 命令数"，
并同时用 TSC 与 `steady_clock` 两种口径交叉核对。

> **空转策略影响尾延迟**：`--spin` 默认 `pause`（`_mm_pause`）。实测同条件下
> `yield` 的 p99.9 可达 4.2µs、max 到毫秒级（线程交还调度器、重新上核有延迟），
> `nothing`（纯忙等）居中（p50 455 / p99.9 997），`pause` 最优（p50 421 / p99.9 774）。
> 吞吐三种策略基本持平（11–14 M，受机器负载波动）。

> **p99.9 仍不可承诺**：p50/p99 波动 <2%，但 p99.9 在亚µs–数十µs 之间跳（单轮见过 163µs）。
> 延迟模式是单条往返、出口环不紧张，抖动只能来自 OS 调度打断——未隔离核的直接证据。
> **`--realtime` 对尾延迟无效**：两端都提为 TIME_CRITICAL 后 p50/p99/p99.9 无本质差异，
> 百微秒级尖峰依旧——Windows 线程优先级管不了内核中断与 DPC。要压尾延迟只能隔离核
> （或至少把 matcher 所在物理核的超线程兄弟从其他进程手里清出来）。
> 详见 [docs/06 §2.1.3](docs/06-validation-and-risks.md)。

**多分片（`zrm_xbench --all-shards`，`config/cluster.json` 2 分片，`zrmatch master` 拉起，
分片 matcher 绑核 12 / 14，线程不绑核）**：

| 配置 | 聚合吞吐 | 单条 p50 |
|---|---|---|
| 默认容量（2^18 / 2^19，每分片 24 MiB） | 15.19 M cmd/s [11.56, 17.82] | shard1 510.8 ns / shard2 508.8 ns |
| 缩容后（32768/65536 与 16384/32768） | **44.09 M cmd/s [38.33, 47.75]** | shard1 297.8 ns / shard2 307.8 ns |

缩容把每分片工作集从 24 MiB 降到 1.5–3 MiB，探测不再吃 DRAM 缺失，聚合吞吐约 2.9 倍。
两轮均 `stalls=0 dropped=0`；停机正常（`shard 1/2 exited (code=0)`、`all shards stopped`）。

### Linux 虚拟机（`ubuntu2204`，2026-12-12）

**平台：Linux（VirtualBox 虚拟机）**，数字不可与上面的 Windows 裸机横向比较。

VirtualBox 虚拟机：Ubuntu 22.04.5，4 vCPU（每核 1 线程），g++ 11.4.0，Release `-O3 -flto`。
源码经 `git bundle` 同步、同一 commit 编译，**POSIX 分支（共享段 + 三进程链路）首次运行验证**，
`stalls=0 dropped=0`。matcher 绑核 1、sequencer 绑核 2、distributor 绑核 3，5 轮（2 预热 + 3 计时）。

| 指标 | 绑核 | 绑核 + `--realtime` | 变化 |
|---|---|---|---|
| 吞吐 | 3.16 M cmd/s | 4.17 M cmd/s [3.05, 4.54] | +32% |
| p50 | 1224 ns | 785 ns [780, 1234] | −36% |
| p90 | 1517 ns | 1519 ns | 持平 |
| p99 | 2396 ns | 1823 ns [1785, 2413] | −24% |
| p99.9 | 405527 ns | 80303 ns [51742, 393910] | −80% |

`--realtime` 在 Linux 上是 `SCHED_FIFO`（优先级 99，`chrt` 已确认），需在
`/etc/security/limits.d` 放开 `rtprio`，否则非 root 报 `Operation not permitted`。

> **与 Windows 结论相反**：Windows 裸机上 `--realtime` 对尾延迟无效（线程优先级管不了内核
> 中断/DPC），而 Linux `SCHED_FIFO` 在虚拟机里能把 p99.9 降约 5 倍。但这仍是 4 vCPU
> 虚拟机，p99.9 区间宽达 51–394 µs，**只用于功能验证，不可与 Windows 裸机数字横向比较**。

### Linux 虚拟机复测（`ubuntu2204`，2026-12-15）

同一台 VirtualBox 虚拟机（Ubuntu 22.04.5，4 vCPU，g++ 11.4.0，Release `-O3 -flto`），
同步到 `e63f9b2` 后重编译：**6 个目标 0 error**、15 条 warning（12 条是 `segment.hpp` 里 MSVC 专用
`#pragma warning` 被 GCC 忽略，3 条是 lto-wrapper 串行 LTRANS 提示），**62 用例 / 2189 检查全过**。
matcher 绑核 3，xbench 主线程绑核 1、distributor 绑核 2。

> 2026-12-19 又在 `2578cc7`（main，含多分片与容量可配置）上复验：**7 个目标 0 error**、
> **83 用例 / 34387431 检查全过**。`~/work/zrmatch` 在 `opt-prefetch` 分支，main 检出在
> `~/work/zrmatch-main` worktree。

| 基准 | p50 | p99 | p99.9 | max | 吞吐 |
|---|---|---|---|---|---|
| `zrm_bench` 内核（1000 产品，100 万条，3 轮） | 212.4 ns | 704.5 ns | 1185.3 ns | 3.88 ms | 5.20 M cmd/s [5.20, 9.63] |
| `zrm_bench --ring`（单条 RTT，绑核 1/3） | 338.6 ns | 1169.3 ns | 1851.1 ns | 7.51 ms | 4.84 M cmd/s [4.81, 6.35] |
| `zrm_replay`（8 产品回放，3 轮） | 66.1 ns | 292.5 ns | 452.8 ns | 0.45 ms | 18.89 M cmd/s |
| `zrm_xbench --mode latency`（1 预热 + 3 计时） | 501.6 ns [226.4, 559.7] | 975.1 ns | 1522.0 ns [1264.2, 2316.8] | 462.9 ms | — |

跨进程那轮 `stalls=0 dropped=0`。**这组数字只能当功能验证**：max 出现 3.9 ms / 7.5 ms / 462.9 ms
这种量级是虚拟化层抢占，与代码无关（`stalls=0` 排除了环满背压）。

**`zrm_xbench --mode throughput` 两次都没跑成**：第一次 xbench 启动时 matcher 还没建好
`/zrm_default_shard0`，报 `cannot attach: segment not found`（启动竞争）；第二次在共享段就绪后启动，
600 秒内没有任何输出，且对 SIGTERM 无响应、需 SIGKILL。**根因未定位**，在长驻 matcher 上跑它之前
先确认 matcher 已就绪，并留意它可能不返回。


## 设计文档

全部设计在 [docs/](docs/)，建议从 [docs/README.md](docs/README.md) 读起。

| 文档 | 内容 |
|---|---|
| [01 需求与约束](docs/01-requirements.md) | 目标、口径定义、并行度上限、延时与吞吐预算 |
| [02 方案总览与选型](docs/02-options.md) | 四个方案的架构、优缺点、对比表、推荐路径 |
| [03 撮合内核设计](docs/03-matching-kernel.md) | 消息布局、订单簿、撮合循环、定位撮合对象、热路径微优化 |
| [04 zrqueue 与 zrlog 的使用](docs/04-zrqueue-zrlog.md) | 选型、用法、背压、配置、崩溃兜底 |
| [05 可靠性设计](docs/05-reliability.md) | 命令日志、快照、热备、确定性前提 |
| [06 验证与风险](docs/06-validation-and-risks.md) | 基准方法、验收标准、已知风险 |
| [07 zrqueue / zrlog 适用性评估](docs/07-dependency-assessment.md) | 两个依赖库的逐项评估、限制与使用边界 |

## 关于文档中的数字

- **实测**：来自 zrqueue / zrlog 自带基准，或在本机上跑出的结果，标注了来源。
- **估算**：标注"估"，是按实测数据推算的量级，必须按 [06 验证与风险](docs/06-validation-and-risks.md) 实测确认后才能作为承诺。

## 已知风险（摘要）

- **VM 或超卖环境达不到 1µs**：zrqueue 实测 4 核 Ubuntu VM 上 p99.9 为 2.2–2.4µs。必须裸金属加隔离核。
- **扫簿委托单条超 1µs**：需要保护价、最大扫档数或单笔数量上限来界定。
- **zrlog 会静默丢日志且无计数**，Windows 崩溃兜底缺失：账务走事件环与命令日志。
- **p99.9 不可承诺**：未隔离核下轮间波动可达 50%（亚µs–数十µs 跳）；需绑核 + 隔离核（Linux `isolcpus`）。
- **`zrm_xbench --mode throughput` 在 Ubuntu VM 上曾挂住**（SIGTERM 无响应需 SIGKILL），根因未定位。
- **尚未实现**：多分片配置热重载（`SIGHUP`）、跨分片路由表、命令日志/快照/热备（docs/05）、
  紧凑顶层表/批次预取/大页（docs/03 §7）。

完整清单见 [docs/06-validation-and-risks.md](docs/06-validation-and-risks.md)。
