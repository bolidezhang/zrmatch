# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## 仓库现状

已实现**最简撮合内核**（单进程单线程单分片），不是纯文档仓库。没有 git 仓库（`git rev-parse` 失败）。

```text
include/zrm/   内核（头文件，模板）：types / messages / order_pool / order_index /
               price_ladder / book / matcher / shard / sink / ring_sink / rings /
               segment / shm / config / json / cpu / demo_gen / process / service
src/           冷路径（.cpp）：json / config_loader / shm / segment / process / service
apps/zrmatch/  服务入口 main.cpp（角色分发）
tests/         test_main / test_core / test_matcher / test_diff / test_config / test_segment
benchmarks/    bench.cpp（内核微基准）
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
```

`--ring` 另跑一组：producer 写 `match_in`、consumer 批量取并撮合，测饱和吞吐与单条 RTT。
`--cpu` 绑 producer、`--cpu2` 绑 consumer，必须不同物理核。

跨进程基准 `zrm_xbench`：**先起 matcher，再跑它**。它附着到 matcher 的共享段，
本进程同时当 gateway + publisher，测真实三进程链路。

```bash
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12 &
./build/Release/zrm_xbench --config config/shard0.json --count 2000000 \
    --mode throughput --cpu 10 --cpu2 14      # 吞吐
./build/Release/zrm_xbench --config config/shard0.json --count 200000 \
    --mode latency --id-base 5000000 --cpu 10 # 端到端延迟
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
    --matcher-cpu 12 --publisher-cpu 14 --gateway-cpu 10                  # gateway 不得与 matcher 同核
```

## 架构

数据流（三个独立进程，经共享内存）：

```text
gateway ──match_in──▶ matcher ──match_out──▶ publisher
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
- `service.cpp` 的 `match_loop` / `gateway_loop` / `publisher_loop` —— 三个角色的主循环。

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
- Windows 本机无 Linux 编译环境（WSL 未安装，无 Docker，无 MinGW）。Linux 侧（`shm.cpp` / `process.cpp` 的 POSIX 分支）已在 VirtualBox 虚拟机 `ubuntu2204`（192.168.10.15，Ubuntu 22.04.5，4 vCPU，g++ 11.4.0 / CMake 4.4.0）上编译验证：5 个目标 0 error，62 用例 / 2189 检查全过，三进程链路（共享段 + SPSC 环）`stalls=0 dropped=0`。源码经 `git bundle` 同步，两侧同一 commit。
- CPU：Intel Core Ultra 5 125H，14 核 18 线程，P+E 混合架构

## 实测

2026-12-12，Release `/O2 /GL /DNDEBUG`，**未绑核**。100 万条命令、每产品 2048 档、3 轮取中位数：

| 产品数 | 吞吐 | p50 | p99 | p99.9 |
|---|---|---|---|---|
| 1 | 9.45 M/s | 176 ns | 313 ns | 451 ns |
| 10 | 9.00 M/s | 178 ns | 332 ns | 498 ns |
| 100 | 9.00 M/s | 178 ns | 365 ns | 586 ns |
| 1000 | 7.53 M/s | 186 ns | 463 ns | 782 ns |

测试：62 个用例、2189 项检查全部通过（Windows 与 Linux VM 两侧一致）。

1000 产品四轮复测：吞吐 7.02 / 7.33 / 7.45 / 7.53 M/s，p99.9 1201 / 839 / 912 / 782 ns。
**吞吐四轮全部达标（>5M）；p99.9 有一轮 1201ns 超出 1µs。**

绑核实测（1000 产品）：不绑核 6.78/7.19 M；绑 P 核 12 6.79/6.85 M（p99.9 846.7 ns）；
绑 E 核 4 4.23 M（p99.9 1178.6 ns）；绑核 + `--realtime` 5.95 M。
**绑核不提升吞吐；`--realtime` 有负收益（默认关闭）。P/E 核差异真实：选错核掉三分之一。**
`--cpus` 按 `EfficiencyClass` 分类，**数值越大性能越高，P 核是最大那一档，不是 0**。

环基准（`--ring`，1000 产品，绑 P 核 12/14，两轮）：吞吐 5.90–7.01 M（纯内核 5.81–6.88 M，
两端并行故不掉）；单条 RTT p50 409.7–419.7 ns（纯内核 193.6–249.7 ns，差值即一次跨核环传递）、
p99.9 1316–1472 ns。**未绑核时 RTT p99.9 高达 10µs**，绑两个 P 核后降到 ~1.4µs；仍超 1µs 因无隔离核。

跨进程基准（`zrm_xbench`，8 产品，2 预热 + 5 计时，三核 gateway/matcher/publisher）：
吞吐 12.05 M cmd/s [11.10, 12.24]（高于纯内核单线程 9.6–10.0 M，是三核流水线并行，
事件数相同证 workload 一致）；端到端 p50 450.7 ns [442.7, 460.7] / p99 720.5 ns [678.4, 797.3]
/ p99.9 21756.8 ns **[7690.3, 50032.7]**。完成判定用"终态回报数 == 命令数"，
TSC 与 `steady_clock` 两口径交叉核对。`--cpu2` 选核影响明显：14 得 14.06M，15 得 10.88M。

**三个已发现的问题**：① p99.9 完全不可承诺（p50/p99 波动 <4%，p99.9 在 7.7µs–50µs 跳，
单轮见过 163µs；延迟模式出口环不紧张，抖动只能来自 OS 调度打断 = 未隔离核的直接证据）；
② 长时间压测会让 match_out 环满（`stalls` 累积到 250 万），此时吞吐反映背压而非撮合能力；
③ **`--realtime` 对尾延迟无效**（xbench 与 matcher 两端都设 `THREAD_PRIORITY_TIME_CRITICAL`，
p50/p99/p99.9 无差异，百微秒尖峰依旧——Windows 线程优先级管不了内核中断与 DPC）。

`zrm_xbench` 与 `zrmatch` 都有 `--realtime`（主线程 + publisher 线程 / 撮合线程），
默认关闭，不作为改善尾延迟的手段。

> **未绑核，p99.9 不可作承诺。** 同配置不同轮次间 p99.9 波动可达 50%，
> 主要反映调度抖动与缺页。要拿到可承诺的尾延时必须绑核 + 隔离核。
> 需要更大余量时做 `docs/03` §7 的紧凑顶层表、批次预取、大页。

### Linux VM 实测（`ubuntu2204`，2026-12-12）

环境：VirtualBox 虚拟机，Ubuntu 22.04.5，4 vCPU（Intel Ultra 5 125H 透传，每核 1 线程），
g++ 11.4.0，Release `-O3 -flto -DNDEBUG`。matcher 绑核 1、gateway 绑核 2、publisher 绑核 3，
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

## 数字的来源约定

文档里的性能数字分两类，任何新增数字都必须归类：**实测**（标注来源）或**估算**（标注"估"，不得作为承诺）。

## 待办

- 隔离核后重测 p99.9（绑核已实现且实测，但未隔离核；Windows 无原生隔离核）。
- Linux 侧已编译验证（VirtualBox `ubuntu2204`，见上）；尚未在裸金属 Linux + 隔离核上测 p99.9。
- 需要更大余量时：紧凑顶层表、批次预取、大页（`docs/03` §7）。
- 两项业务规则未定：保护价市价单余量是挂簿还是撤销（当前实现为挂簿）；单笔最大扫档数 / 数量上限。
- 尚未实现：命令日志、快照、热备（`docs/05`）、多分片（`docs/02`）。

## 用户约束

- **不参考 `D:\work\zrmatch_engine`**（2026-12-11 明确要求）：不要复制、引用或默认沿用它的代码与架构。
- 用中文回复。
