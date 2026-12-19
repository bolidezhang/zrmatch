# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## 仓库现状

已实现**撮合服务**：单进程单线程的撮合内核 + 共享内存环 + 三进程角色（sequencer / matcher /
distributor）+ 多分片 master/worker（nginx 式集群配置与内置 supervisor）+ 运行时容量配置。
在 git 管理下，当前分支 `main`。

```text
include/zrm/   内核（头文件，模板）：types / messages / order_pool / order_index /
               price_ladder / book / matcher / shard / sink / ring_sink / rings /
               segment / shm / config / json / cpu / demo_gen / probe / process /
               affinity / service
src/           冷路径（.cpp）：json / config_loader / shm / segment / process / affinity / service
apps/zrmatch/  服务入口 main.cpp（角色与参数分发）
tests/         test_main / test_core / test_matcher / test_diff / test_config / test_segment
               （test_framework.hpp 极简注册式框架；reference_book.hpp 差分测试参考模型）
benchmarks/    bench.cpp（内核 + 环基准）/ xproc_bench.cpp（跨进程 zrm_xbench）/
               replay_bench.cpp（中性命令流回放）/ micro_bench.cpp（归因微基准 zrm_micro）/
               bench_spin.hpp（SpinMode / latency_spin / parse_spin / spin_name）/
               bench_tsc.hpp（序列化计时 / 空测开销扣除）
config/        shard0.json（单分片，8 产品）/ cluster.json（集群，2 分片，带容量字段）
tools/         isolate_core.ps1（Windows 上为撮合核迁移设备中断 / 时钟 tick）+ README
docs/          8 篇设计文档
third_party/   zrqueue.h / zrlog.h / fmt（header-only，已入库）
.vscode/       tasks / launch / c_cpp_properties（Ctrl+Shift+B 构建、F5 调试）
```

**其他分支**（实验保留，未合入 main）：`bloom-prefilter`（布隆前置过滤，实测负收益）、
`paged-ladder`（A1 稀疏档位，无性能收益）、`opt-pages-hotline`（A4 大页 + A2 热状态单行，
无改进）、`opt-prefetch`（maker 索引预取，无改进）。实测结论见 docs/03 §2.3、docs/06 §2.2.1。

## 构建与测试

```bash
# Windows（VS 2026）。cl 不在 PATH 上，CMake 能自己找到 VS。
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
./build/Release/zrm_tests.exe          # 83 个用例，约 3 秒；不支持按用例名过滤（全跑）
ctest --test-dir build -C Release --output-on-failure   # 同上的 ctest 入口

# Linux（曾在 VirtualBox ubuntu2204 上验证；见「本机工具链」）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

依赖是 header-only，**已收进仓库的 `third_party/`**，无需外部检出即可构建。
CMake 变量 `ZRM_ZRQUEUE_INCLUDE_DIR` / `ZRM_ZRLOG_INCLUDE_DIR` / `ZRM_FMT_INCLUDE_DIR`
默认指向 `third_party/`；换环境时用 `-D` 覆盖。它们是 `CACHE` 变量，
改了 `third_party/` 内容后需删除 `build/CMakeCache.txt` 或显式 `-D` 才会生效。
CMake 目标：`zrmatch`（服务）、`zrm_tests`、`zrm_bench`、`zrm_xbench`、`zrm_replay`、`zrm_micro`。

## 运行

### 服务 zrmatch

```bash
./build/Release/zrmatch --config config/shard0.json demo --count 1000000   # 三进程演示
./build/Release/zrmatch --config config/shard0.json clean                  # 清残留共享段
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12       # 单独起撮合
./build/Release/zrmatch --config config/shard0.json sequencer --count 1000000
./build/Release/zrmatch --config config/shard0.json distributor --dump events.csv

# 多分片（nginx main/worker）：一份集群配置 + 内置 supervisor
./build/Release/zrmatch --config config/cluster.json master               # 拉起所有分片的 matcher
./build/Release/zrmatch --config config/cluster.json clean                # 清所有分片的段
./build/Release/zrmatch --config config/cluster.json --shard 0 sequencer --count 1000
./build/Release/zrmatch --config config/cluster.json master --run-ms 5000 # 跑 5 秒后自动优雅停机
```

- **配置**：有 `shards` 即集群，有 `symbols` 即单分片（旧配置兼容）。集群格式
  `{"instance": "...", "shards": [{"shard_id": 0, "cpu": 12, "order_pool_capacity": 32768,
  "index_capacity": 65536, "symbols": [...]}, ...]}`。`instance` 省略默认 `"default"`，
  `cpu` 省略默认 -1（不绑核），容量字段省略默认 2^18 / 2^19。
- **跨分片校验**（`validate_cluster`）：`shard_id` 唯一、分片内合法（`validate_config`）、
  产品号全局唯一、各分片 `[min_id, max_id]` 区间互不重叠。
- **容量配置**：`order_pool_capacity` / `index_capacity`（0 = 默认 2^18 / 2^19）；非 0 时必须是
  2 的幂、不超过上限（池 2^24 / 索引 2^25）、`index_capacity >= 2 * order_pool_capacity`；
  `config_hash` 混入有效容量（省略与显式默认值同指纹）。
- **角色**：`matcher` / `sequencer` / `distributor` / `demo` / `master` / `clean`。集群配置下
  `matcher`/`sequencer`/`distributor` 必须带 `--shard <id>`；`clean` 不带 `--shard` 清全部。
  `master` 只做进程管理（拉起、崩溃退避重启、优雅停机、`--run-ms` 自动停），不碰共享段数据面。
- **绑核与优先级**：`--cpu N` 绑本线程、`--realtime` 提优先级、`--cpus` 列逻辑核与 P/E 分类；
  `demo` 用 `--matcher-cpu` / `--distributor-cpu` / `--sequencer-cpu`（sequencer 不得与 matcher 同核）。
- 其他选项：`--instance <name>`（覆盖集群 `instance`）、`--yield`（空转用 yield 代替 pause）、
  `--log-dir <dir>`（日志目录，默认 `logs/`，不存在则创建；demo/master 透传给子进程）、
  `--stats-interval-ms`、`--batch`、`--seed`、`--ready-wait-ms`、`--keep-running`、`--dump`、
  `--timeout-ms`、`--stop-timeout-ms`、`--run-ms`。

### 基准

```bash
# 内核微基准（纯撮合，单线程）：1/8/100/1000 产品各跑 5 轮
./build/Release/zrm_bench 1000000 --products 1000 --ticks 2048 --reps 5 --cpu 12

# 环基准（--ring）：经 match_in + RingSink 写 match_out + 消费端读回
#   吞吐 3 线程（producer / consumer / distributor）；RTT 2 线程（producer 兼作 distributor）
./build/Release/zrm_bench 1000000 --products 1000 --ticks 2048 --reps 5 \
    --ring --cpu 10 --cpu2 12 --cpu3 14

# 回放基准：生成 / 回放中性命令流 CSV（seq,order_id,price,qty,symbol,user_id,side,type,op）
./build/Release/zrm_replay --gen mixed.csv --products 8 --count 1000000 --seed 1
./build/Release/zrm_replay --replay mixed.csv --reps 3 --cpu 12

# 归因微基准：A 小/大工作集对比、A0 峰值活单、A1 索引容量扫描、B 1 vs N 产品、
# C 事件写与簿定位、D process() 阶段拆解（StageProbe）
./build/Release/zrm_micro --samples 300000 --products 1000 --ticks 2048 --reps 3 --cpu 12

# 跨进程基准 zrm_xbench：先起 matcher，再跑它（本进程同时当 sequencer + distributor）
./build/Release/zrmatch --config config/shard0.json matcher --cpu 12 &
./build/Release/zrm_xbench --config config/shard0.json --count 2000000 \
    --mode throughput --cpu 10 --cpu2 14 --reps 5 --warmup-reps 1
./build/Release/zrm_xbench --config config/shard0.json --count 200000 \
    --mode latency --id-base 5000000 --cpu 10 --reps 5 --warmup-reps 1 --stop

# 集群配置：--shard <id> 附着单分片；--all-shards 并发压测全部分片（仅 throughput，线程不绑核）
./build/Release/zrmatch --config config/cluster.json master --run-ms 60000 &
./build/Release/zrm_xbench --config config/cluster.json --shard 1 --count 1000000 --mode latency
./build/Release/zrm_xbench --config config/cluster.json --all-shards \
    --count 1000000 --reps 3 --warmup-reps 1 --stop
```

- 所有基准支持 `--spin yield|pause|nothing`（默认 `pause`）；`zrm_bench` 与 `zrm_xbench`
  共用 `benchmarks/bench_spin.hpp` 的同一份 `SpinMode` / `latency_spin` / `parse_spin` / `spin_name`。
- `zrm_bench` 选项：`--products N`、`--ticks N`、`--seed S`、`--reps R`、`--cpu N`、`--cpu2 N`、
  `--cpu3 N`、`--realtime`、`--timer serialized|plain`、`--ring`、`--cpus`。
- `zrm_xbench` 选项：`--config <path>`、`--instance`、`--shard`、`--all-shards`、
  `--mode throughput|latency`、`--count`、`--seed`、`--id-base`、`--batch`、`--wait-ms`、
  `--reps`、`--warmup-reps`、`--cpu`、`--cpu2`、`--realtime`、`--spin`、`--stop`。
- 对同一长驻 matcher 重复跑必须换 `--id-base`（否则撞 `kReasonDupOrderId`）；多轮务必配
  `--warmup-reps` 并在干净 matcher 上测——连续压测会让 `match_out` 环满，`stalls` 累积，
  此时吞吐反映背压而非撮合能力。`--all-shards` 下 `--cpu`/`--cpu2` 被忽略。
- **基准陷阱**：`zrm_bench` 曾用 2^20/2^21 的超大池/索引（工作集 4 倍），p50 从 ~47ns 虚高到
  ~176ns、吞吐从 ~21M 掉到 ~9M——量到的是缓存局部性。现用生产一致的 `DefaultShard`（2^18/2^19）。
  **跨配置比较内核时，池/索引尺寸必须一致。**
- 环基准 RTT 与 `zrm_xbench --mode latency` 口径一致（入环 → 撮合 → 写 match_out → 消费端读回）。
  旧版 `--ring` 只经 `match_in`（用 `BufferSink` 不写 `match_out`），数字不可与新口径直接比较
  （多一个出口环使 RTT p50 约增 250–300 ns）。

## 架构

数据流（三个独立进程，经共享内存）：

```text
sequencer ──match_in──▶ matcher ──match_out──▶ distributor
  定序                   撮合服务                 分发服务
        OrderRequest 64B     ExecutionReport 64B
        SpscRingBuffer        SpscRingBuffer
```

- **内核是无指针的纯状态机**：`Shard`（池 + 索引 + 各产品簿）不含线程、环、时钟、日志；链指针用
  32 位槽位下标。`Matcher` 是单产品撮合逻辑，只按引用访问共享的池与索引。
- **容量可配置**：`OrderPool<Capacity>` / `OrderIndex<Capacity>` 的 `Capacity > 0` 为编译期容量
  （内联 `std::array`，零额外间接），`Capacity == 0` 为运行时容量（堆上 `unique_ptr`，构造参数给容量）。
  `Shard<Orders, IndexCap, Probe>`：未给容量走 `DefaultShard = Shard<2^18, 2^19>`（编译期）；
  显式给了 `order_pool_capacity`/`index_capacity` 走 `RuntimeShard = Shard<>`（运行时）。
  `with_shard(cfg, fn)` 按配置选类型；`matcher.hpp` 通过 `OrderPool::View` / `OrderIndex::View`
  缓存裸指针、计数指针、mask/bits，热路径不经池/索引对象二次加载。
- **共享段**（`segment.hpp`）：`SegmentHeader` + `SegmentControl` + `MatchIn` + `MatchOut`，偏移量
  编译期由 `sizeof` 决定。只有创建方（matcher）placement-new 构造环，附着方只 `reinterpret_cast`。
  段头校验 magic / layout / shard_id / config_hash / 几何；magic 最后以 release 写入。
- **环选型**：`zrqueue::SpscRingBuffer` 存储是内联数组、无指针，可重定位到共享内存；
  `SpscHeapQueue` 持有指针，不能进共享内存。
- **事件零拷贝**：`RingSink` 用 `alloc_bulk` 预留连续槽 → 就地写 → `commit(n)` 一次发布。
  环满自旋；停机期间丢弃并计数。
- **内核通过 `ReportSink` concept 输出事件**，不关心写到哪里：`RingSink`（生产）与
  `BufferSink`（测试/基准）。`probe.hpp` 的 `Stage` / `NoProbe` / `ProbeScope` 是编译期阶段探针
  （默认零开销；`zrm_micro` 注入 `StageProbe` 做 D 节拆解）。
- **`Shard` 的产品定位**：`sym_map_` 只覆盖 `[min_id, max_id]` 区间（长度 `symbol_map_span()` 在
  `size_t` 上计算，避免 2^32 回绕），下标 = `symbol - min_id_`，热路径 O(1) 查表。

关键文件对：

- `matcher.hpp` 的 `on_command` / `handle_new` / `handle_cancel` / `validate` —— 全部撮合语义。
- `price_ladder.hpp` 的 `DenseLadder` —— P1 稠密梯（tick 网格 + 占用位图 + 缓存最优档；
  定点倒数 `mulhi64` 换算档下标，`tick == 1` 走免乘法快路径）。
- `shard.hpp` 的 `Shard::process` / `with_shard` —— symbol → 产品派发与分片类型选择。
- `service.cpp` 的 `match_loop` / `sequencer_loop` / `distributor_loop` / `run_master` —— 各角色主循环。
- `config_loader.cpp` 的 `load_config` / `load_cluster_config` / `validate_cluster` / `config_hash`。

## 实现时必须遵守的约束

1. **控制语句一律带花括号**，即使只有一条语句；单语句体展开为多行。函数体不写成单行。
   （用户 2026-12-12 明确要求，属硬约束。例外：`do { } while (0)` 宏、作为参数的简短 lambda 表达式体。）
2. **热路径零分配、零锁、零系统调用、零异常**：全部 `noexcept`；内存启动时预分配并逐页写触。
   撮合循环里的停止判断只做原子读。
3. **Release 必须显式定义 `NDEBUG`**：zrqueue 的 `SpscRingBuffer` 在 `!NDEBUG` 下每次
   `alloc`/`push`/`commit` 都读写 `pending_claim_`（跨核缓存行迁移）。CMake 中覆盖
   `CMAKE_CXX_FLAGS_RELEASE` 会丢掉默认值。
4. **确定性**：价格数量用定点整数（`int64_t`），不用浮点；时间优先用到达序号而非墙钟；撮合不读
   时钟、不用随机数、不依赖哈希遍历序与内存地址。`ts_in` 由生产端打点并透传，不参与撮合决策。
5. **流控不用 `size()` / `empty()`**：zrqueue 这两个接口是两次独立 relaxed 读，结果是陈旧快照。
   分片循环只用 `front()` / `front_bulk()` 的空指针判断。
6. **`front_bulk` / `alloc_bulk` 不跨回绕点**：返回的连续段可能比请求短，必须循环取到够。
7. **共享内存两侧必须同一工具链与编译选项**（ABI 一致），否则段头几何校验会拒绝附着。
8. **Windows 头文件**：在包含 `zrlog.h` 或 `windows.h` 之前先定义 `NOMINMAX`（zrlog 直接包含
   `<Windows.h>`，不定义它），否则 `std::min` / `std::max` 会被宏展开。
9. **配置未知键视为错误**：`check_keys` 拒绝未知键（如 `tick_sze` 笔误会报错而不是被忽略）；
   新增配置字段时要同步更新 `check_keys`、`config_hash` 与测试。

## 依赖库

全部在仓库内 `third_party/`，来源与更新方式见 [third_party/README.md](third_party/README.md)。

| 库 | 仓库内路径 | 版本 | 用法 |
|---|---|---|---|
| zrqueue | `third_party/zrqueue.h` | v1.12.0，MIT | 数据面 `SpscRingBuffer`（内联存储、可进共享内存）；`SpscHeapQueue` 不能进共享内存 |
| zrlog | `third_party/zrlog.h` | v2.5.5，**无 LICENSE 文件** | 需要 `third_party/fmt/include`（fmt v12.1.0，header-only） |
| fmt | `third_party/fmt/include/fmt/` | v12.1.0，MIT | zrlog 的格式化依赖 |

- zrlog 在 Windows 上只注册 `std::signal`，没有 SEH 钩子；`main.cpp` 自装了
  `SetUnhandledExceptionFilter` 调 `emergency_flush()`。
- zrlog 格式串必须是字面量；参数禁止裸 `char*`。
- zrlog 缓冲满时静默丢弃且无计数 —— **只做诊断日志，账务走事件环**。

## 本机工具链

- MSVC 19.51（VS 18 Community）：`C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat`
- CMake 4.4.3：`D:\work\cmake-4.4.3-windows-x86_64\bin\cmake.exe`
- `cl` / `g++` / `clang++` / `ninja` 不在 PATH 上
- Windows 本机无 Linux 编译环境（WSL 未安装，无 Docker，无 MinGW）。Linux 侧（`shm.cpp` /
  `process.cpp` 的 POSIX 分支）已在 VirtualBox 虚拟机 `ubuntu2204`（192.168.10.15，Ubuntu 22.04.5，
  4 vCPU，g++ 11.4.0 / CMake 4.4.0）上编译验证到 `2578cc7`（main）：**7 个目标 0 error，83 用例 /
  34387431 检查全过**；更早的 `e63f9b2` 上三进程链路 `stalls=0 dropped=0`。源码经 `git bundle`
  同步，两侧同一 commit。注意 VM 上有多个 worktree：`~/work/zrmatch` 在 `opt-prefetch` 分支，
  `main` 检出在 `~/work/zrmatch-main`。
- CPU：Intel Core Ultra 5 125H，14 核 18 线程，P+E 混合架构
- `tools/isolate_core.ps1`（管理员 PowerShell）：Windows 上把设备中断 / 时钟 tick 从撮合核迁走
  （迁移设备亲和 + `GlobalTimerResolutionRequests=1`，带回滚备份）。只用于诊断/压低干扰；
  **Windows 没有 `isolcpus` 那样的内核级隔离**，真正的 p99.9 < 100ns 需 Linux 裸金属。
  用法见 `tools/README-isolate_core.md`。

## 实测与基准口径

**数字波动大，取量级，不要取单点。** 本机未隔离核且常有其他负载（VirtualBox 等），同配置
不同次运行吞吐可差近一倍、p50 可跳几十纳秒。任何新增数字必须归类为**实测**（标来源）或
**估算**（标"估"，不得作为承诺）。

- **内核微基准**（`zrm_bench`，100 万条、2048 档、5 轮中位数，绑 P 核 12，`DefaultShard`）：
  1 产品 p50 ≈ 42–48 ns、吞吐 ≈ 24–28 M/s；8 产品 p50 ≈ 44–52 ns、≈ 20–23 M/s；
  100 产品 p50 ≈ 55–72 ns、≈ 15–19 M/s；1000 产品 p50 ≈ 180–207 ns、≈ 8–9 M/s（工作集约 160 MB
  超 L3，是真实内存墙）。
- **环基准**（`zrm_bench --ring`，绑核 10/12/14，新口径含 `match_out`）：1 产品吞吐 ≈ 10–12 M/s、
  RTT p50 ≈ 460–480 ns；1000 产品吞吐 ≈ 6–7 M/s、RTT p50 ≈ 520–550 ns（`stalls=0 dropped=0`）。
- **跨进程**（`zrm_xbench`，sequencer 核10 / matcher 核12 / distributor 核14，1 预热 + 5 轮）：
  1/8/100 产品吞吐 ≈ 10–14 M/s、p50 ≈ 420–450 ns、p99 ≈ 555–690 ns；1000 产品吞吐 ≈ 7.5 M/s、
  p50 ≈ 480 ns、p99 ≈ 977 ns。历史最佳 8 产品 14.16 M/s、p50 420.7 ns、p99.9 773.9 ns。
- **多分片**（`zrm_xbench --all-shards`，`config/cluster.json` 2 分片，缩容后）：聚合吞吐曾测
  44.09 M/s（2 分片各 ~22 M），单条 p50 ≈ 300 ns。
- **归因微基准**（`zrm_micro`，1000 产品）：D 节阶段占比 Match ≈ 51%、Rest ≈ 25%、Validate ≈ 16%、
  Dispatch ≈ 5%、Cancel ≈ 3%，合计 ≈ 170 ns，与 full process p50 吻合。
- **容量可配置 A/B**：默认路径（`DefaultShard`，编译期容量）与改动前基线无退化；运行时容量
  `RuntimeShard` 同进程交替对比 p50 差 ±3 ns 内（噪声）。缩容（如 32768/65536）显著提升跨进程
  吞吐与延迟（工作集变小）。
- **已知问题**：① p99.9 完全不可承诺（未隔离核，亚µs–数十µs 跳）；② 长时间压测会让 `match_out`
  环满（`stalls` 累积），此时吞吐是背压；③ Windows 上 `--realtime` 对尾延迟无效（Linux
  `SCHED_FIFO` 在 VM 上有效，p99.9 降约 5 倍，但 VM 数字只能作功能验证）；④ 选错核（E 核）
  吞吐掉约三分之一（`--cpus` 按 `EfficiencyClass` 分类，P 核是数值最大的档，不是 0）。
- 跨进程 `zrm_xbench --mode throughput` 在 Ubuntu VM 上曾挂住未返回（SIGTERM 无响应需 SIGKILL），
  根因未定位；在长驻 matcher 上跑前先确认 matcher 已就绪。

## 待办与已知偏差

- 隔离核后重测 p99.9；裸金属 Linux + 隔离核尚未测。
- 多分片配置热重载（`SIGHUP` / `ctl reload`）与 gateway 侧跨分片路由表（按区间分发）未实现。
- 尚未实现：命令日志、快照、热备（docs/05）；紧凑顶层表、批次预取、大页（docs/03 §7）。
- 业务规则未定：保护价市价单余量是挂簿还是撤销（当前实现为挂簿）；单笔最大扫档数 / 数量上限。
- **文档偏差**：docs/03 §5「热路径微优化」表中 #2 预取、#3 无除法仍标"未实现"，但代码里
  `price_ladder.hpp` 已实现定点倒数无除法（`mulhi64` + `tick==1` 快路径），预取只在未合入的
  `opt-prefetch` 分支；docs/README 的「当前实现进度」仍写 61 用例、Linux 未验证等旧状态。
- `docs/06` 与 `CLAUDE.md` 的基准数字是不同日期实测，机器噪声大，对比时以同次运行的数据为准。
