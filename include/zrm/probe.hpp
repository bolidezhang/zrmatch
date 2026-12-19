#pragma once

// 阶段探针：让基准在不侵入热路径的前提下，把 process() 按阶段计时。
//
// 生产用 NoProbe（空实现，编译期消除，零开销）；基准注入自己的 Probe 类型
// （见 benchmarks/micro_bench.cpp 的 StageProbe）。Matcher / Shard 只在
// `if constexpr (Probe::kEnabled)` 分支里调用探针，默认编译不生成任何代码。

#include <cstddef>
#include <cstdint>

namespace zrm {

// process() 内部的阶段（互不重叠，按执行顺序）。
enum class Stage : std::uint8_t {
    Dispatch = 0,  // Shard::process：symbol → Matcher 派发（sym_map_ 查表）
    Validate = 1,  // 新单校验：重单检查（索引探测）、字段校验、价格→档位换算
    Match    = 2,  // 吃单循环：扫档、成交、摘链
    Rest     = 3,  // 余量挂簿：分配节点、写节点、入梯、入索引、回报接受
    Cancel   = 4,  // 撤单路径：索引查找、摘链、删索引、回收
    Count    = 5,
};

inline constexpr std::size_t kStageCount = static_cast<std::size_t>(Stage::Count);

struct NoProbe {
    static constexpr bool kEnabled = false;
    static void enter(Stage) noexcept {}
    static void leave() noexcept {}
};

// RAII 作用域：构造 enter，析构 leave（提前 return 也能正确离开）。
template <class Probe>
struct ProbeScope {
    explicit ProbeScope(Stage s) noexcept {
        if constexpr (Probe::kEnabled) {
            Probe::enter(s);
        }
    }
    ~ProbeScope() noexcept {
        if constexpr (Probe::kEnabled) {
            Probe::leave();
        }
    }
    ProbeScope(const ProbeScope&) = delete;
    ProbeScope& operator=(const ProbeScope&) = delete;
};

}  // namespace zrm
