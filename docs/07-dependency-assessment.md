# 07 zrqueue / zrlog 适用性评估

评估对象：zrqueue v1.12.0、zrlog v2.5.5（fmt v12.1.0）。

**评估方法**：对两个仓库源码的逐项静态审查。**未做实测**（C++20 编译探测被权限分类器拦下；本机无 Linux 编译器）。Linux 侧纯属代码审查。

## 1. 结论

| 库 | 结论 | 一句话 |
|---|---|---|
| **zrqueue** | **适合，且应作为数据面唯一通道** | SPSC 环正好对应"一分片一线程"，是方案二/三的骨架 |
| **zrlog** | **有条件适合：只做诊断日志，不能承担账务/审计** | 前端够快且不阻塞，但会静默丢日志，Windows 崩溃兜底缺失 |

## 2. zrqueue

### 2.1 满足的部分

| 项 | 依据 |
|---|---|
| 模型吻合 | SPSC 恰好是"每分片一个生产者线程 + 一个撮合线程 + 一个消费者线程"。方案二/三用不到 MPSC |
| C++20 兼容（静态） | 只用 C++17 特性，`if constexpr`、结构化绑定、`is_nothrow_invocable_v` 等在 C++20 下均有效。未使用任何 C++20 已移除的设施（`is_pod`、`result_of`、`raw_storage_iterator` 等），无 `u8` 字面量 / `char8_t`，不依赖 `operator==` 重写规则（两个 `operator==` 是分配器比较，C++20 下无害）。原子变量全部走 `.load()`，无隐式转换 |
| 零拷贝批量 | `SpscRingBuffer` 的 `alloc_bulk`/`commit` 与 `front_bulk`/`pop_bulk` 让命令批和事件批各只付一次 release 屏障 |
| 吞吐 | 64B 载荷约 39–43M 笔/秒（README，本机实测，容量 4096），是 5M 目标的 8 倍 |
| 共享内存可用 | `SpscInlineQueue` / `SpscRingBuffer` / `SpscMirrorQueue` 的数据成员全部是索引 + 内联数组，**无指针**，可重定位到任意虚拟地址 |
| 预触页 | `SpscInlineQueue` / `SpscMirrorQueue` 构造时逐页写触；`SpscRingBuffer` 用 `std::array<T, N> data_{}` 值初始化 |
| 部署前提清晰 | README 明说：独占核 + 隔离核；超卖用 `SpinYield`；4 核 Ubuntu VM 上 p99.9 实测 2.2–2.4µs |
| 许可 | MIT |

### 2.2 需要注意的部分

1. **`size()` / `empty()` 不是权威值**。两次独立 relaxed 读，结果是陈旧快照。README 明确禁止用于流控。分片循环里只能用 `front()` / `front_bulk()` 的空指针判断。
2. **`front_bulk` / `alloc_bulk` 不跨回绕点**。返回的连续段可能比请求短，必须循环取到够，否则会静默少处理。
3. **调试断言有跨核成本**。`SpscRingBuffer` 在 `!NDEBUG` 下每次 `alloc`/`push`/`commit` 都要读写 `pending_claim_`，引入一次缓存行迁移（README 记录同类断言曾让 rigtorp 被低估 7 倍）。CMake 中覆盖 `CMAKE_CXX_FLAGS_RELEASE` 会丢掉默认的 `NDEBUG`，必须显式加。
4. **`SpscMirrorQueue` 不适合数据面**。只支持 ≤4B / 8B 载荷，没有批量接口，深积压时吞吐反而低 9–13%。只用在控制面（8B 槽位号、就绪通知）。
5. **没有 CI，没有模糊测试**。测试套件覆盖边界、回绕、`peek` 溢出、非 POD 生命周期、claim/commit 误用（`testDeathCases`）、镜像路径、自旋策略，质量不错，但都是确定性用例。跨平台（Linux）无自动化验证。
6. **`HugePageAllocator` 会抛 `bad_alloc`**。只在启动时用；Windows 需要 `SeLockMemoryPrivilege`。
7. **缓存行常量**。`ZRQUEUE_CACHE_LINE_SIZE` 在 `__cpp_lib_hardware_interference_size` 可用时取 `std::hardware_destructive_interference_size`，否则取 64。实际取值取决于标准库实现，共享内存场景需确认两侧一致（否则同一结构体在两个进程里布局不同）。
8. **ABI**。共享内存场景两侧必须同一工具链与编译选项；`std::atomic<uint64_t>` 必须 lock-free。

### 2.3 吞吐预算（按 README 本机数据推算）

```text
单分片：命令入 64B 环 ~40M/s
      → 撮合内核 ~10M 笔/s（估，待实测）
      → 事件出 64B 环 ~40M/s（每笔 1.4–2 事件，估）
```

环不是瓶颈，瓶颈在撮合内核。1 个分片就有约 2 倍余量，2–4 个分片线性扩展。

## 3. zrlog

### 3.1 满足的部分

| 项 | 依据 |
|---|---|
| 前端开销可接受 | p50 16.7ns、p99.9 32.7ns、~289M 条/秒（README，本机实测）。逐笔打日志也只占 1µs 预算的 3% |
| 不阻塞 | `Discard` 策略下前端永不阻塞 |
| 异常隔离 | 后端格式化抛异常只输出一行 `[FMT_ERROR]`，不会挂掉消费线程（有测试 `exception_test.cpp`） |
| 编译期格式 | `FMT_COMPILE` 把格式解析移到编译期；宏拒绝动态格式串和裸 `char*`（编译期报错） |
| 运行期调级 | `set_level()` 线程安全，立即生效 |
| 测试覆盖良好 | 25 个用例，含环绕完整性、延迟注册、滚动文件、错误分类、性能核检测 |
| C++20 兼容（静态） | 未使用 C++20 已移除设施；无 `u8` / `char8_t` / `operator==` 依赖 |

### 3.2 不适合承担账务/审计的四个原因

1. **前端静默丢日志，且无计数**。线程缓冲满时 `push_log_entry` 直接 `return false`（`zrlog.h:1791`），宏丢弃返回值，**没有任何计数器**。唯一的丢字节计数 `io_drop_bytes()` 只统计后端写盘失败。后果：无法回答"这个时段丢了多少条日志"。
   **对策**：成交、撤单、拒绝全部走事件环，zrlog 只做诊断。
2. **落盘延迟无上限保证**。日志先写进 IOBuffer，`write` 到 OS 后才可能丢；`force_flush_interval_ms` 默认 3 秒，即断电最多丢 3 秒。Windows 上 `adaptive_idle_wait` 默认关闭，空闲时落盘延迟上限是 1ms 轮询间隔。
   **对策**：需要审计的记录走独立的命令日志（[05 T1](05-reliability.md)），zrlog 不参与。
3. **Windows 崩溃兜底缺失**。`install_crash_handler()` 只注册 `std::signal`（`zrlog.h:3081`），头文件里没有 `SetUnhandledExceptionFilter`。Windows 的访问违例是 SEH 异常，`std::signal(SIGSEGV)` 不会被调用。仓库的 `crash_test.cpp` 是 Windows-only 并验证了崩溃恢复 —— MSVC CRT 会把部分硬件异常转成信号，所以空指针写能过，但堆破坏、栈溢出、非法指令等多数 SEH 路径不保证。
   **对策**：自装 `SetUnhandledExceptionFilter`，调用 `NanoLogger::instance().emergency_flush()`（public，`zrlog.h:1661`，只做原子标志 + rdtsc 自旋），再转交原处理器。
4. **线程缓冲惰性创建**。首次打日志时才 `new` 1MB 并加锁注册（`zrlog.h:2585`）。
   **对策**：启动阶段让每个线程先打一条再进入热循环。

### 3.3 其他

- **许可证缺失**：zrlog 仓库根目录**没有 LICENSE 文件**（README 与 CLAUDE.md 也未提及）。fmt 是 MIT。内部项目风险可控，但对外分发或商用前应补上。
- **fmt 是 git 子模块**（v12.1.0）。需 `git submodule update --init`，或把 fmt 拷进 `third_party/`。
- **格式串必须是字面量**：宏里 `"" format ""` 拼接，动态串会编译失败；确需动态串用 `ZRLOG_DYN_*`（走运行期解析，较慢）。
- **参数限制**：禁止裸 `char*`（用 `std::string_view` 或 `zrlog::literal`）；只支持 trivially copyable 类型、`std::string`、`std::string_view`、`zrlog::string_literal_t`。
- **默认缓冲**：每线程 1MB，后端 IO 缓冲 4MB。

## 4. 推荐用法

```text
数据面（每分片一对环，进程内）
  OrderRequest 64B ──SpscRingBuffer<_, 65536>──▶ 撮合线程 ──SpscRingBuffer<ExecutionReport, 65536>──▶ 发布
控制面
  槽位号 / 就绪通知 8B ──SpscMirrorQueue<uint64_t, 256>
诊断
  zrlog：启动/停机/配置/看门狗/错误（INFO+），逐笔诊断走 TRACE 且生产关闭
```

详细用法见 [04](04-zrqueue-zrlog.md)。

## 5. 待实测（需要授权）

1. **`/std:c++20` 下编译两种头文件**并实例化本项目用到的接口：`SpscRingBuffer` 64B 载荷 + `front_bulk`/`pop_bulk`/`alloc_bulk`/`commit`、`SpscMirrorQueue` 8B、`HugePageAllocator`、`ZRLOG_INFO`。
2. **按本项目用法测吞吐**：64B `OrderRequest` + `front_bulk(64)` 批量取 + 事件直接写进 `alloc_bulk` 槽位，本机绑核跑，确认与 README 的 40M 笔/秒一致。
3. **共享内存可重定位验证**（若走方案三）：把 `SpscRingBuffer` 放进 `CreateFileMapping` 段，两进程各映射一次跑通。
4. **Linux**：GCC/Clang `-std=c++20` 编译 + `isolcpus` 下的 p99.9。
