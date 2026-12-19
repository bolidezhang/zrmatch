# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## 仓库现状

已实现**最简撮合内核**（单进程单线程单分片），不是纯文档仓库。已在 git 管理下（`main` 分支）。

```text
include/zrm/   内核（头文件，模板）：types / messages / order_pool / order_index /
               price_ladder / book / matcher / shard / sink / ring_sink / rings /
               segment / shm / config / json / cpu / demo_gen / process / service
src/           冷路径（.cpp）：json / config_loader / shm / segment / process / service
apps/zrmatch/  服务入口 main.cpp（角色分发）
tests/         test_main / test_core / test_matcher / test_diff / test_config / test_segment
benchmarks/    bench.cpp（内核微基准）/ xproc_bench.cpp（跨进程）/ replay_bench.cpp（中性命令流回放基准）
               bench_spin.hpp（两个基准共用的 SpinMode / latency_spin / parse_spin / spin_name）
tools/         isolate_core.ps1（Windows 上为撮合核迁移设备中断 / 时钟 tick）+ README-isolate_core.md
docs/          8 篇设计文档
```

## 构建与测试

```bash
# Windows（VS 2026）。cl 不在 PATH 上，CMake 能自己找到 VS。
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
./build/Release/zrm_tests.exe          # 62 个用例，约 10 秒

# Linux（已在 VirtualBox ubuntu2204 上验证；见「本机工具链」）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

依赖是 header-only，**已收进仓库的 `third_party/`**，无需外部检出即可构建。
CMake 变量 `ZRM_ZRQUEUE_INCLUDE_DIR` / `ZRM_ZRLOG_INCLUDE_DIR` / `ZRM_FMT_INCLUDE_DIR`
默认指向 `third_party/`；换环境时用 `-D` 覆盖。它们是 `CACHE` 变量，
改了 `third_party/` 内容后需删除 `build/CMakeCache.txt` 或显式 `-D` 才会生效。

运行：

```bash
./build/Release/zrmatch --config config/shard0.json demo --count 1000000   # 三进程演示
./build/Release/zrmatch --config config/shard0.json clean                  # 清残留共享段
./build/Release/zrm_bench 1000000 --products 1000 --ticks 2048 --reps 5    # 内核微基准（纯撮合）
./build/Release/zrm_bench 1000000 --products 1000 --ticks 2048 --reps 5 \
    --ring --cpu 12 --cpu2 14                                             # 经 match_in 环的双线程基准

# 多分片（nginx main/worker）：一份集群配置 + 内置 supervisor
./build/Release/zrmatch --config config/cluster.json master               # 拉起所有分片的 matcher
./build/Release/zrmatch --config config/cluster.json clean                # 清所有分片的段
./build/Release/zrmatch --config config/cluster.json --shard 0 sequencer --count 1000  # 向分片 0 发命令
```

集群配置（`config/cluster.json`）：`{"instance": "...", "shards": [{"shard_id": 0, "cpu": 12,
"symbols": [...]}, ...]}`。有 `shards` 即集群，有 `symbols` 即单分片（兼容旧配置）。
跨分片校验：`shard_id` 唯一、产品号全局唯一、各分片 `[min_id, max_id]` 区间互不重叠。
`matcher`/`sequencer`/`distributor` 读集群配置时必须带 `--shard <id>`；`clean` 不带则清全部。
`master` 只做进程管理（拉起、崩溃退避重启、优雅停机），不碰共享段数据面；`--run-ms N` 跑 N 毫秒后自动停。

`--ring` 另跑一组：producer 写 `match_in`、consumer 批量取并撮合、事件经 `RingSink`
写 `match_out`、distributor 排空（吞吐 3 线程；RTT 2 线程由 producer 兼作 distributor
等终态回报被消费），测饱和吞吐与单条 RTT，口径与 `zrm_xbench` 端到端一致。
`--cpu` 绑 producer、`--cpu2` 绑 consumer、`--cpu3` 绑 distributor（吞吐）。
`--cpu` 绑 producer、`--cpu2` 绑 consumer、`--cpu3` 绑 distributor（吞吐），必须不同物理核。

`--spin yield|pause|nothing`（默认 `pause`）控制所有忙等点的空转策略；`zrm_bench` 与 `zrm_xbench`
共用 `benchmarks/bench_spin.hpp` 里的同一份 `SpinMode` / `latency_spin` / `parse_spin` / `spin_name`。
`zrm_bench` 的环基准原先固定用 `std::this_thread::yield()`，改为复用这套策略后同配置
p50 394.6 → 331.5 ns、max 5.8 ms → 69.7 µs。

**回放基准 `zrm_replay`**：生成 / 回放一份中性命令流 CSV，测纯撮合延迟。

```bash
# 生成中性命令流（只需跑一次）
./build/Release/zrm_replay --gen mixed.csv --products 8 --count 1000000 --seed 1
# 回放
./build/Release/zrm_replay --replay mixed.csv --reps 3 --cpu 12
```

中性流 CSV 列：`seq,order_id,price,qty,symbol,user_id,side,type,op`。

**基准陷阱（已修正）**：`zrm_bench` 曾用 2^20/2^21 的超大池/索引（工作集是生产配置的 4 倍），
同负载 p50 从 ~47ns 虚高到 ~176ns、吞吐从 ~21M 掉到 ~9M——量到的是缓存局部性，不是撮合能力。
现改为与生产一致的 `DefaultShard`（2^18/2^19）。**跨配置比较内核时，池/索引尺寸必须一致。**

跨进程基准 `zrm_xbench`：**先起 matcher，再跑它**。它附着到 matcher 的共享段，
本进程同时当 sequencer + distributor，测真实三进程链路。

```bash
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12 &
./build/Release/zrm_xbench --config config/shard0.json --count 2000000 \
    --mode throughput --cpu 10 --cpu2 14      # 吞吐
./build/Release/zrm_xbench --config config/shard0.json --count 200000 \
    --mode latency --id-base 5000000 --cpu 10 # 端到端延迟
```

集群配置下 `zrm_xbench` 需要 `--shard <id>` 指定附着哪个分片；`--all-shards`
对集群配置里的所有分片并发压测（仅吞吐模式，线程不绑核），输出每分片与聚合吞吐：

```bash
./build/Release/zrmatch --config config/cluster.json master --run-ms 60000 &
./build/Release/zrm_xbench --config config/cluster.json --shard 1 --count 1000000 --mode latency
./build/Release/zrm_xbench --config config/cluster.json --all-shards --count 2000000 --reps 3 --warmup-reps 1 --stop
```

对同一长驻 matcher 重复跑时**必须换 `--id-base`**，否则订单号与簿中残留订单冲突，
会测出大量 `kReasonDupOrderId`。加 `--stop` 让 matcher 在结束后停机。
`--reps R` 跑多轮并输出中位数 + `[min, max]`；`--warmup-reps R` 先跑 R 轮不计入统计（消除冷启动）。
**多轮务必配合 `--warmup-reps`，并在干净 matcher 上测**——长时间压测会让 match_out 环满
（`stalls` 累积），此时吞吐反映的是背压而非撮合能力。

绑核（`--cpus` 列出逻辑核与 P/E 分类；`--cpu N` 绑本线程；`--realtime` 提高优先级）：

```bash
./build/Release/zrmatch --cpus                                            # 列核 + 建议撮合核
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12
./build/Release/zrm_bench 1000000 --products 1000 --cpu 12 --realtime
./build/Release/zrmatch --config config/shard0.json demo --count 1000000 \
    --matcher-cpu 12 --distributor-cpu 14 --sequencer-cpu 10                  # sequencer 不得与 matcher 同核
```

## 架构

数据流（三个独立进程，经共享内存）：

```text
sequencer ──match_in──▶ matcher ──match_out──▶ distributor
  定序                   撮合服务                 分发服务
        OrderRequest 64B     ExecutionReport 64B
        SpscRingBuffer        SpscRingBuffer
```

- **内核是无指针的纯状态机**：`Shard`（池 + 索引 + 各产品簿）不含线程、环、时钟、日志；链指针用 32 位槽位下标。`Matcher` 是单产品撮合逻辑，只按引用访问共享的池与索引。
- **共享段**（`segment.hpp`）：`SegmentHeader` + `SegmentControl` + `MatchIn` + `MatchOut`，偏移量编译期由 `sizeof` 决定。只有创建方（matcher）placement-new 构造环，附着方只 `reinterpret_cast`。段头校验 magic / layout / shard_id / config_hash / 几何；magic 最后以 release 写入。
- **环选型**：`zrqueue::SpscRingBuffer` 的存储是内联数组、无指针，可重定位到共享内存。`SpscHeapQueue` 持有指针，不能进共享内存。
- **事件零拷贝**：`RingSink` 用 `alloc_bulk` 预留连续槽 → 就地写 → `commit(n)` 一次发布。环满自旋；停机期间丢弃并计数。
- **内核通过 `ReportSink` concept 输出事件**，不关心写到哪里：`RingSink`（生产）与 `BufferSink`（测试/基准）。

关键文件对：

- `matcher.hpp` 的 `on_command` / `handle_new` / `handle_cancel` / `validate` —— 全部撮合语义。
- `price_ladder.hpp` 的 `DenseLadder` —— P1 稠密梯（位图 + 缓存最优档）。
- `service.cpp` 的 `match_loop` / `sequencer_loop` / `distributor_loop` —— 三个角色的主循环。

## 实现时必须遵守的约束

1. **控制语句一律带花括号**，即使只有一条语句；单语句体展开为多行。函数体不写成单行。（用户 2026-12-12 明确要求，属硬约束。例外：`do { } while (0)` 宏、作为参数的简短 lambda 表达式体。）
2. **热路径零分配、零锁、零系统调用、零异常**：全部 `noexcept`；内存启动时预分配并逐页写触。撮合循环里的停止判断只做原子读。
3. **Release 必须显式定义 `NDEBUG`**：zrqueue 的 `SpscRingBuffer` 在 `!NDEBUG` 下每次 `alloc`/`push`/`commit` 都读写 `pending_claim_`（跨核缓存行迁移）。CMake 中覆盖 `CMAKE_CXX_FLAGS_RELEASE` 会丢掉默认值。
4. **确定性**：价格数量用定点整数（`int64_t`），不用浮点；时间优先用到达序号而非墙钟；撮合不读时钟、不用随机数、不依赖哈希遍历序与内存地址。`ts_in` 由生产端打点并透传，不参与撮合决策。
5. **流控不用 `size()` / `empty()`**：zrqueue 这两个接口是两次独立 relaxed 读，结果是陈旧快照。分片循环只用 `front()` / `front_bulk()` 的空指针判断。
6. **`front_bulk` / `alloc_bulk` 不跨回绕点**：返回的连续段可能比请求短，必须循环取到够。
7. **共享内存两侧必须同一工具链与编译选项**（ABI 一致），否则段头几何校验会拒绝附着。
8. **Windows 头文件**：在包含 `zrlog.h` 或 `windows.h` 之前先定义 `NOMINMAX`（zrlog 直接包含 `<Windows.h>`，不定义它），否则 `std::min` / `std::max` 会被宏展开。

## 依赖库

全部在仓库内 `third_party/`，来源与更新方式见 [third_party/README.md](third_party/README.md)。

| 库 | 仓库内路径 | 版本 | 用法 |
|---|---|---|---|
| zrqueue | `third_party/zrqueue.h` | v1.12.0，MIT | 数据面 `SpscRingBuffer`（内联存储、可进共享内存）；`SpscHeapQueue` 不能进共享内存 |
| zrlog | `third_party/zrlog.h` | v2.5.5，**无 LICENSE 文件** | 需要 `third_party/fmt/include`（fmt v12.1.0，header-only） |
| fmt | `third_party/fmt/include/fmt/` | v12.1.0，MIT | zrlog 的格式化依赖 |

- zrlog 在 Windows 上只注册 `std::signal`，没有 SEH 钩子；`main.cpp` 自装了 `SetUnhandledExceptionFilter` 调 `emergency_flush()`。
- zrlog 格式串必须是字面量；参数禁止裸 `char*`。
- zrlog 缓冲满时静默丢弃且无计数 —— **只做诊断日志，账务走事件环**。

## 本机工具链

- MSVC 19.51（VS 18 Community）：`C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat`
- CMake 4.4.3：`D:\work\cmake-4.4.3-windows-x86_64\bin\cmake.exe`
- `cl` / `g++` / `clang++` / `ninja` 不在 PATH 上
- Windows 本机无 Linux 编译环境（WSL 未安装，无 Docker，无 MinGW）。Linux 侧（`shm.cpp` / `process.cpp` 的 POSIX 分支）已在 VirtualBox 虚拟机 `ubuntu2204`（192.168.10.15，Ubuntu 22.04.5，4 vCPU，g++ 11.4.0 / CMake 4.4.0）上编译验证：6 个目标 0 error，62 用例 / 2189 检查全过，三进程链路（共享段 + SPSC 环）`stalls=0 dropped=0`。源码经 `git bundle` 同步，两侧同一 commit。
- CPU：Intel Core Ultra 5 125H，14 核 18 线程，P+E 混合架构
- `tools/isolate_core.ps1`（管理员 PowerShell）：Windows 上把设备中断 / 时钟 tick 从撮合核迁走
  （迁移设备亲和 + `GlobalTimerResolutionRequests=1`，带回滚备份）。只用于诊断/压低干扰；
  **Windows 没有 `isolcpus` 那样的内核级隔离**，真正的 p99.9 < 100ns 需 Linux 裸金属。
  用法见 `tools/README-isolate_core.md`。

## 实测

**内核微基准**（2026-12-13，Release `/O2 /GL /DNDEBUG`，绑 P 核 12，100 万条命令、每产品 2048 档、
5 轮取中位数）。池/索引为与生产一致的 `DefaultShard`（2^18/2^19）：

| 产品数 | 吞吐 | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| 1 | 26.41 M/s [18.86, 28.48] | 41.4 ns | 161.6 ns | 199.7 ns | 301.8 ns |
| 10 | 17.46 M/s [16.58, 24.63] | 44.1 ns | 166.9 ns | 204.3 ns | 305.8 ns |
| 100 | 14.98 M/s [12.00, 18.58] | 72.1 ns | 187.0 ns | 279.1 ns | 410.7 ns |
| 1000 | 8.79 M/s [7.19, 9.86] | 177.6 ns | 232.4 ns | 420.7 ns | 689.8 ns |

吞吐方括号是 5 轮的 [min, max]，轮间波动不小（尤其 10/100 产品），p50 同样有抖动
（100 产品在 49–72 ns 之间跳）。**取量级，不要取单点。** 上一轮同一配置为
26.24 / 22.85 / 19.12 / 9.73 M/s、p50 41.4 / 46.1 / 49.4 / 171.6 ns，两轮差异属正常机器噪声。

**重要修正**：此前记录的 9.0–9.45 M/s、p50 176–186 ns 是被基准自身的超大池（2^20/2^21，
工作集 4 倍）污染的——量的是缓存局部性而非撮合能力。改用生产尺寸后 1–100 产品吞吐翻倍、
p50 降到 41–72 ns；1000 产品仍 ~9 M/s，因 1000 个簿本身工作集约 160MB 超 L3，是真实内存墙。

测试：62 个用例、2189 项检查全部通过（Windows 与 Linux VM 两侧一致）。

绑核实测（1000 产品，旧大池口径，趋势仍成立）：不绑核 6.78/7.19 M；绑 P 核 12 6.79/6.85 M；
绑 E 核 4 4.23 M；绑核 + `--realtime` 5.95 M。P/E 核差异真实：选错核掉三分之一。
`--cpus` 按 `EfficiencyClass` 分类，**数值越大性能越高，P 核是最大那一档，不是 0**。

环基准（`--ring`，1000 产品，绑 P 核 12/14，5 轮）：吞吐 8.95 M（纯内核 9.39 M，两端并行故不掉）；
单条 RTT p50 394.6 / p90 468.8 / p99 713.8 / p99.9 1114.5 ns（纯内核 p50 171.6 ns，
差值 ~220 ns 即一次跨核环传递）。**未绑核时 RTT p99.9 曾高达 10µs**，绑两个 P 核后降到 ~1.1µs；
仍超 1µs 因无隔离核。

跨进程基准（`zrm_xbench`，8 产品，2 预热 + 7 计时，sequencer 核10 / matcher 核12 / distributor 核14，
均带 `--realtime`，空转默认 `pause`）——当前最佳记录：
吞吐 14.16 M cmd/s [13.72, 15.84]（`stalls=0`，非背压）；端到端 p50 420.7 ns [418.7, 425.3] /
p90 483.4 ns / p99 566.9 ns [564.2, 575.6] / p99.9 773.9 ns [771.9, 852.0] / max 225.8 µs。
p50 七轮跨度 6.6 ns、p99.9 跨度 80 ns，可复现性最好。完成判定用"终态回报数 == 命令数"，
TSC 与 `steady_clock` 交叉核对。延迟模式出口环不紧张，这组更可信。

**空转策略（`--spin`）**：默认 `pause`（`_mm_pause`）。忙等点（`push_one`、延迟/吞吐等待循环、
distributor 线程）统一走它。同条件实测：`yield` p99.9 可达 4.2µs、max 毫秒级（交还调度器再上核有延迟）；
`nothing`（纯忙等）p50 455 / p99.9 997；`pause` 最优 p50 421 / p99.9 774。吞吐三者持平（11–14 M）。

**三个已发现的问题**：① p99.9 完全不可承诺（p50/p99 波动 <2%，p99.9 在亚µs–数十µs 跳，
单轮见过 163µs；延迟模式出口环不紧张，抖动只能来自 OS 调度打断 = 未隔离核的直接证据）；
② 长时间压测会让 match_out 环满（`stalls` 累积到数十万至数百万），此时吞吐反映背压而非撮合能力；
③ **`--realtime` 对尾延迟无效**（xbench 与 matcher 两端都设 `THREAD_PRIORITY_TIME_CRITICAL`，
p50/p99/p99.9 无本质差异，百微秒尖峰依旧——Windows 线程优先级管不了内核中断与 DPC）。
**压尾延迟的正解是隔离核**；退一步至少把 matcher 所在物理核的**超线程兄弟核**从其他进程清出来
（实测：兄弟核被占时 p99.9 可翻数倍）。

`zrm_xbench` 与 `zrmatch` 都有 `--realtime`（主线程 + distributor 线程 / 撮合线程），
默认关闭，不作为改善尾延迟的手段。

> **p99.9 不可作承诺。** 上面跨进程数据虽已绑核 + realtime，但**未隔离核**：
> 同配置不同轮次间 p99.9 仍会跳（0.8–5µs）。要拿到可承诺的尾延时必须绑核 + 隔离核，
> 并把 matcher 的超线程兄弟核从其他进程清出来。需要更大余量时做 `docs/03` §7 的紧凑顶层表、批次预取、大页。

### Linux VM 实测（`ubuntu2204`，2026-12-12）

环境：VirtualBox 虚拟机，Ubuntu 22.04.5，4 vCPU（Intel Ultra 5 125H 透传，每核 1 线程），
g++ 11.4.0，Release `-O3 -flto -DNDEBUG`。matcher 绑核 1、sequencer 绑核 2、distributor 绑核 3，
`zrm_xbench` 5 轮（2 预热 + 3 计时），500 万条吞吐 / 10 万条延迟，8 产品。
**这是 POSIX 分支（共享段 + 三进程链路）的首次运行验证**，`stalls=0 dropped=0`。

`--realtime` 在 Linux 上是 `SCHED_FIFO` 优先级 99（`chrt` 确认），需要
`/etc/security/limits.d` 里 `rtprio` 授权，否则非 root 直接报 `Operation not permitted`
并以普通优先级继续。

| 指标 | 绑核，无 realtime | 绑核 + `--realtime` | 变化 |
|---|---|---|---|
| 吞吐 | 3.16 M cmd/s | 4.17 M cmd/s [3.05, 4.54] | +32% |
| p50 | 1224 ns | 785 ns [780, 1234] | −36% |
| p90 | 1517 ns | 1519 ns | 持平 |
| p99 | 2396 ns | 1823 ns [1785, 2413] | −24% |
| p99.9 | 405527 ns | 80303 ns [51742, 393910] | −80% |

**Linux 上 `--realtime` 对尾延迟显著有效**（p99.9 降 5 倍），与 Windows 裸机的结论相反——
Windows 线程优先级管不了内核中断与 DPC，Linux `SCHED_FIFO` 在虚拟机里能减少被宿主机
普通调度挤出的次数。但这仍是 4 vCPU 虚拟机，p99.9 区间宽达 51–394 µs，
**只能用于功能验证，不可与 Windows 裸机数字横向比较**。

基准方法：命令流预生成；`rdtsc` 逐条计时进直方图；多轮取中位数。**空闲和非饱和场景要单独测**，饱和压测会掩盖热路径里的系统调用。

### Linux VM 复测（`ubuntu2204`，2026-12-15）

环境同上（Ubuntu 22.04.5，4 vCPU，g++ 11.4.0，Release `-O3 -flto`）。同步到 `e63f9b2`
（含 `bench_spin.hpp` 抽取与 `zrm_bench --spin`）后重编译：**6 个目标 0 error**、15 条 warning
（12 条是 `segment.hpp` 里 MSVC 专用 `#pragma warning` 被 GCC 忽略，3 条是 lto-wrapper 串行 LTRANS 提示），
**62 用例 / 2189 检查全过**。matcher 绑核 3，xbench 主线程绑核 1、distributor 绑核 2。

| 基准 | p50 | p99 | p99.9 | max | 吞吐 |
|---|---|---|---|---|---|
| `zrm_bench` 内核（1000 产品，100 万条，3 轮） | 212.4 ns | 704.5 ns | 1185.3 ns | 3.88 ms | 5.20 M cmd/s [5.20, 9.63] |
| `zrm_bench --ring`（单条 RTT，绑核 1/3） | 338.6 ns | 1169.3 ns | 1851.1 ns | 7.51 ms | 4.84 M cmd/s [4.81, 6.35] |
| `zrm_replay`（8 产品回放，3 轮） | 66.1 ns | 292.5 ns | 452.8 ns | 0.45 ms | 18.89 M cmd/s |
| `zrm_xbench --mode latency`（1 预热 + 3 计时） | 501.6 ns [226.4, 559.7] | 975.1 ns | 1522.0 ns [1264.2, 2316.8] | 462.9 ms | — |

跨进程那轮 `stalls=0 dropped=0`。**这组数字只能当功能验证**：max 出现 3.9 ms / 7.5 ms / 462.9 ms
这种量级是虚拟化层抢占，与代码无关（`stalls=0` 排除了环满背压）。

**`zrm_xbench --mode throughput` 在这台 VM 上两次都没跑成**：第一次 xbench 启动时 matcher 还没建好
`/zrm_default_shard0`，报 `cannot attach: segment not found`（启动竞争）；第二次在共享段就绪后启动，
600 秒内没有任何输出（stdout 经 `tail` 缓冲，进程不结束就不打印），且对 SIGTERM 无响应、需 SIGKILL。
**根因未定位**——在长驻 matcher 上跑它之前，先确认 matcher 已就绪，并留意它可能不返回。

## 数字的来源约定

文档里的性能数字分两类，任何新增数字都必须归类：**实测**（标注来源）或**估算**（标注"估"，不得作为承诺）。

## 待办

- 隔离核后重测 p99.9（绑核已实现且实测，但未隔离核；Windows 无原生隔离核）。
- `zrm_xbench --mode throughput` 在 Ubuntu VM 上挂住未返回（2026-12-15，SIGTERM 无响应需 SIGKILL），根因未定位。
- Linux 侧已编译验证（VirtualBox `ubuntu2204`，见上）；尚未在裸金属 Linux + 隔离核上测 p99.9。
- 需要更大余量时：紧凑顶层表、批次预取、大页（`docs/03` §7）。
- 两项业务规则未定：保护价市价单余量是挂簿还是撤销（当前实现为挂簿）；单笔最大扫档数 / 数量上限。
- 尚未实现：命令日志、快照、热备（`docs/05`）、多分片（`docs/02`）。
