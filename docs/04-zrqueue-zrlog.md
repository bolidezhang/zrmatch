# 04 zrqueue 与 zrlog 的使用

依赖版本：zrqueue v1.12.0，zrlog v2.5.5（fmt v12.1.0，header-only）。

> 适用性评估与限制详见 [07](07-dependency-assessment.md)。本文只讲怎么用。

## 1. zrqueue

### 1.1 选型

| 位置 | 选型 | 理由 |
|---|---|---|
| 数据面命令/事件（进程内） | `SpscRingBuffer<T, 65536>` | 预构造、预触页；`alloc_bulk`/`commit` 与 `front_bulk`/`pop_bulk` 每批只一次屏障 |
| 共享内存段（方案三） | `SpscRingBuffer` 或 `SpscInlineQueue` | 内联存储、无指针、可重定位 |
| 进程内大容量、要大页 | `SpscHeapQueue<T, HugePageAllocator<T>>` | 运行期容量；2MB/1GB 大页，失败自动降级 |
| 控制面 8B 通知 | `SpscMirrorQueue<uint64_t, 256>` | 浅流往返最低（README 实测 p50 166ns vs 205ns）；只支持 ≤4B/8B 载荷且没有批量接口，热数据面不适用 |

### 1.2 分片线程热循环

```cpp
// 分片线程热循环
while (!stop.load(std::memory_order_relaxed)) {
    size_t n = 0;
    const OrderRequest* batch = in.front_bulk(64, n);
    if (n == 0) { Spin::hint(); continue; }           // zrqueue 的自旋策略
    for (size_t i = 0; i < n; ++i) { kernel.on_command(batch[i], sink); }
    in.pop_bulk(n);                                    // 一次 release
    sink.flush();                                      // commit 本批已用槽位
}
```

`alloc_bulk` / `front_bulk` 的连续段**不跨环回绕点**，返回的段可能比请求短，用完再申请下一段。

### 1.3 事件零拷贝写入

```cpp
class RingSink {
public:
    explicit RingSink(Egress& ring) : ring_(ring) {}

    void fill(const OrderRequest& c, const OrderNode& m, int64_t px, int64_t qty) noexcept {
        if (cur_ == end_) { refill(); }
        if (cur_ == end_) { ++dropped_; return; }       // 出口满：见 1.4
        ExecutionReport& e = *cur_++;
        e = ExecutionReport{ /* … */ };
    }

    void flush() noexcept {
        const size_t used = static_cast<size_t>(cur_ - begin_);
        if (used != 0) { ring_.commit(used); }          // 一次 release
        begin_ = cur_ = end_ = nullptr;
    }

private:
    void refill() noexcept {
        size_t granted = 0;
        begin_ = ring_.alloc_bulk(64, granted);         // 预留一段连续槽
        cur_ = begin_;
        end_ = begin_ + granted;
    }

    Egress& ring_;
    ExecutionReport* begin_ = nullptr;   // 本批预留段的起点
    ExecutionReport* cur_   = nullptr;   // 下一个可写槽
    ExecutionReport* end_   = nullptr;   // 本批预留段的终点
    uint64_t dropped_ = 0;     // 出口满丢弃计数（正常应恒为 0）
};
```

### 1.4 背压

| 环 | 满时行为 | 理由 |
|---|---|---|
| 入口（命令） | `try_push_value` 失败即"忙"，由网关限流或拒单 | 入口可以拒，撮合不能丢单 |
| 出口（事件） | 自旋等待，并计入 stall 统计；停机路径不死等 | 成交事件不能丢 |

**不要用 `size()` / `empty()` 做流控**：两次独立 relaxed 读，结果是陈旧快照，zrqueue README 明确禁止。

### 1.5 自旋策略

自旋策略是每个队列的最后一个模板参数，编译期解析：

```cpp
// 独占核：默认 SpinPause（x86 为 PAUSE 指令，内联后无调用）
zrqueue::SpscRingBuffer<OrderRequest, 65536> q;

// 超卖或 VM：SpinYield，让出时间片（每次迭代有系统调用，微秒级）
zrqueue::SpscRingBuffer<OrderRequest, 65536, zrqueue::SpinYield> q2;

// 自定义退避：任何带 static void hint() noexcept 的结构体
struct MyBackoff {
    static void hint() noexcept { /* 指数退避、futex 等待…… */ }
};
zrqueue::SpscRingBuffer<OrderRequest, 65536, MyBackoff> q3;
```

### 1.6 编译要求

- **Release 必须定义 `NDEBUG`**。`SpscRingBuffer` 在 `!NDEBUG` 下每次 `alloc`/`push`/`commit` 都读写 `pending_claim_`，引入跨核缓存行迁移。CMake 中若覆盖 `CMAKE_CXX_FLAGS_RELEASE` 会丢掉默认值，必须显式加 `/DNDEBUG` 或 `-DNDEBUG`。
- MSVC：`/std:c++20 /O2 /Ob2 /GL /DNDEBUG`，链接 `/LTCG`。
- GCC/Clang：`-std=c++20 -O3 -march=native -flto -DNDEBUG`。

## 2. zrlog

### 2.1 定位

**诊断日志，不承担账务。** 成交、撤单、拒绝全部走事件环；zrlog 只记录启动、配置、停机、看门狗、错误与统计。

原因（详见 [07 §2](07-dependency-assessment.md)）：缓冲满时静默丢弃且无计数；落盘延迟无上限保证；Windows 崩溃兜底缺失。

### 2.2 分级

| 级别 | 用途 | 生产 |
|---|---|---|
| INFO | 启动、配置、停机、每分片启动/停止 | 开 |
| WARN | 看门狗、残留段清理、停机时丢弃事件 | 开 |
| ERROR | 配置错误、子进程异常退出、attach 失败 | 开 |
| TRACE | 逐笔诊断 | 关（宏级别完全绕过，零开销） |

高频异常按"每种原因首次 + 每 2^k 次"采样，不逐条打。

### 2.3 统计

分片内用 relaxed 原子计数，监控线程每秒汇总写一条，**不在撮合线程里格式化**。

### 2.4 预热

zrlog 的线程缓冲在该线程**第一次打日志时**才分配（1MB）并加锁注册。启动阶段让每个线程先打一条日志再进入热循环。

### 2.5 配置

```cpp
zrlog::Config cfg;
cfg.appender            = zrlog::AppenderType::RotatingFile;
cfg.filename            = "matcher.log";
cfg.level               = zrlog::LogLevel::INFO;
cfg.buffer_full_policy  = zrlog::BufferFullPolicy::Discard;   // 前端永不阻塞
cfg.thread_buffer_size  = 1024 * 1024;                        // 每线程 1MB
cfg.io_buffer_size      = 4 * 1024 * 1024;                    // 后端 4MB
cfg.rotating_file_size  = 100 * 1024 * 1024;
cfg.rotating_max_files  = 5;
cfg.background_thread_core_ids = { /* 非撮合核 */ };
ZRLOG_INIT_CONF(cfg);
```

- `notify_consumer_per_log`：关掉后前端不再每条检查空闲标志，落盘延迟上限变为空闲轮询间隔（默认 1ms）。
- `adaptive_idle_wait`：Linux 默认开，Windows 默认关（系统定时器精度约 1.6ms，压低间隔无收益）。
- `force_flush_interval_ms`：默认 3 秒周期性 fsync；设为 0 则只 write 到 OS，不断电不丢。
- `set_level()`：运行期可调，立即生效。

### 2.6 用法约束

- 格式串必须是**字面量**（宏里做 `"" format ""` 拼接，动态串编译失败）；确需动态串用 `ZRLOG_DYN_*`（运行期解析，较慢）。
- 参数**禁止裸 `char*`**（编译期报错）：用 `std::string_view` 或 `zrlog::literal` / `"..."_sl`。
- 参数必须可按值安全拷贝：只支持 trivially copyable 类型、`std::string`、`std::string_view`、`zrlog::string_literal_t`。

### 2.7 崩溃兜底

**Linux**：

```cpp
zrlog::install_crash_handler();   // SIGSEGV/SIGABRT/SIGFPE/SIGILL
```

**Windows**：zrlog 只注册了 `std::signal`，头文件里没有 SEH 钩子，硬件访问违例不保证触发。需要自己装：

```cpp
LONG WINAPI zrmatch_unhandled_filter(PEXCEPTION_POINTERS info) {
    zrlog::NanoLogger::instance().emergency_flush();   // public；只做原子标志 + rdtsc 自旋
    // 统计崩溃次数后转交原处理器
    return g_prev_filter ? g_prev_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}
// 启动时：g_prev_filter = SetUnhandledExceptionFilter(zrmatch_unhandled_filter);
```

`emergency_flush()` 只做 async-signal-safe 的动作（置 `is_crashed_` 标志 + rdtsc 忙等后台线程排空，超时 `crash_drain_wait_ms` 默认 3 秒）。在此之前需在正常上下文调 `install_crash_handler()` 或 `cache_crash_clock()` 以缓存 ns/tick。

## 3. 进程与线程配置

| 项 | Linux | Windows |
|---|---|---|
| 绑核 | `pthread_setaffinity_np` | `SetThreadAffinityMask` |
| 隔离核 | `isolcpus`、`nohz_full`、`rcu_nocbs` | 无原生隔离；用进程优先级 + 亲和性近似 |
| 混合核 | 按拓扑选 P 核 | `GetLogicalProcessorInformationEx` 读 `EfficiencyClass`（zrlog 有同款实现） |
| 大页 | `vm.nr_hugepages` / `MAP_HUGETLB` | `SeLockMemoryPrivilege` + `MEM_LARGE_PAGES` |
| 实时优先级 | `SCHED_FIFO`（需 `CAP_SYS_NICE`） | `THREAD_PRIORITY_TIME_CRITICAL`（普通用户即可） |

绑核与优先级已实现于 `include/zrm/affinity.hpp` / `src/affinity.cpp`，命令行见
`--cpu` / `--cpus` / `--realtime`。两个平台注意事项：

- **`EfficiencyClass` 语义是"数值越大性能越高"**（Windows 定义，0 = 最高能效/最低性能），
  所以 P 核是**最大**那一档，不是 0。非混合架构上全为 0，此时全部视为 P 核。
- **实时优先级在本机实测有负收益**（1000 产品从 6.8 M 掉到 5.95 M）：单线程自旋
  线程抢占中断处理时机。功能保留，默认关闭。实测数据见 [06 §2.1.1](06-validation-and-risks.md)。

**同一物理核的 SMT 兄弟不能各绑一个自旋线程**——两者会互抢执行端口，实际吞吐
低于单线程。`run_demo` 校验 `--sequencer-cpu != --matcher-cpu`，但无法阻止用户把
两个角色绑到 SMT 兄弟上；选核时用 `--cpus` 的 P/E 标记，并把三个角色分散到不同物理核。
