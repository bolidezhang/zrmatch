#pragma once

// 分片：一组产品的撮合状态（订单池 + 订单号索引 + 各产品订单簿）。
// 纯逻辑，不含线程、环、时钟与日志，由调用方驱动：
//     从 match_in 取命令 -> process() -> 事件由 sink 写入 match_out
// 同一产品的命令必须按到达顺序串行处理；产品之间互不影响。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "zrm/book.hpp"
#include "zrm/config.hpp"
#include "zrm/matcher.hpp"
#include "zrm/messages.hpp"
#include "zrm/order_index.hpp"
#include "zrm/order_pool.hpp"
#include "zrm/price_ladder.hpp"
#include "zrm/probe.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

namespace zrm {

// sym_map_ 的跨度 = max_id - min_id + 1。必须在 size_t 上算：
// min_id = 0 且 max_id = 2^32-1 时跨度是 2^32，在 uint32_t 上算会回绕成 0。
inline constexpr std::size_t symbol_map_span(symbol_t min_id, symbol_t max_id) noexcept {
    return static_cast<std::size_t>(max_id) - static_cast<std::size_t>(min_id) + 1;
}

// Probe：阶段探针（默认 NoProbe，编译期消除、零开销）。见 include/zrm/probe.hpp。
//
// 容量（A1）：
//   Orders / IndexCap 非 0：编译期容量，池与索引内联存储（默认配置、测试、基准走这条，零额外间接）；
//   Orders / IndexCap 为 0：运行时容量，从 ShardConfig 的 order_pool_capacity /
//     index_capacity 取（0 再回退 kOrdersPerShard / kIndexPerShard），池与索引堆上分配。
template <std::uint32_t Orders = 0, std::uint32_t IndexCap = 0, class Probe = NoProbe>
class Shard {
    static_assert(Orders == 0 || IndexCap >= 2 * Orders, "index load factor must stay <= 0.5");
    static_assert(Orders == 0 || (IndexCap & (IndexCap - 1)) == 0,
                  "index capacity must be a power of 2");

public:
    using Pool          = OrderPool<Orders>;
    using Index         = OrderIndex<IndexCap>;
    using Ladder        = DenseLadder<Pool>;
    using Book          = SymbolBook<Ladder>;
    using ProductMatcher = Matcher<Ladder, Pool, Index, Probe>;

    // 冷路径：按配置建簿。池与索引的构造会写触全部内存（预触页）。
    // 池与索引放在堆上（默认容量下 24 MiB），Shard 对象本身保持很小。
    explicit Shard(const ShardConfig& cfg)
        : pool_(std::make_unique<Pool>(Orders != 0 ? Orders : effective_order_capacity(cfg))),
          index_(std::make_unique<Index>(IndexCap != 0 ? IndexCap : effective_index_capacity(cfg))) {
        // sym_map_ 只覆盖 [min_id, max_id] 这一段，跨度 = max_id - min_id + 1。
        // 产品号稠密（0..N-1）时与"从 0 开到 max_id"等价；产品号落在高位区间时
        // （如 1000000..1000099）不必为前面的空洞分配内存。
        if (cfg.symbols.empty()) {
            min_id_ = 0;  // 表长 0：任何 symbol 都会被拒
        } else {
            symbol_t max_id = cfg.symbols.front().id;
            min_id_ = max_id;
            for (const SymbolConfig& s : cfg.symbols) {
                if (s.id < min_id_) {
                    min_id_ = s.id;
                }
                if (s.id > max_id) {
                    max_id = s.id;
                }
            }
            // 跨度在 size_t 上算（见 symbol_map_span）：min_id = 0 且 max_id = 2^32-1
            // 时跨度是 2^32，在 uint32_t 上算会回绕成 0。
            sym_map_.assign(symbol_map_span(min_id_, max_id), kNoSlot);
        }
        books_.resize(cfg.symbols.size());
        matchers_.resize(cfg.symbols.size());
        for (std::size_t i = 0; i < cfg.symbols.size(); ++i) {
            books_[i].init(cfg.symbols[i]);
            matchers_[i].init(&books_[i], pool_.get(), index_.get());
            sym_map_[cfg.symbols[i].id - min_id_] = static_cast<slot_t>(i);
        }
    }

    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // 处理一条命令。symbol 不属于本分片时拒单。
    template <ReportSink Sink>
    void process(const OrderRequest& c, Sink& sink) noexcept {
        ++commands_;
        slot_t i = kNoSlot;
        {
            // Dispatch 只包"symbol → 簿"的查表与派发，不包 on_command 内部
            // （那由 Validate / Match / Rest / Cancel 各自计时）。
            ProbeScope<Probe> ps(Stage::Dispatch);
            i = slot_of(c.symbol);
            if (i == kNoSlot) {
                sink.reject(c, kReasonUnknownSymbol);
                return;
            }
        }
        matchers_[i].on_command(c, sink);
    }

    // 清空全部状态（池、索引、各簿、成交序号）。基准的重复轮次用。
    void reset() noexcept {
        pool_->reset();
        index_->reset();
        for (Book& b : books_) {
            b.reset();
        }
        commands_ = 0;
    }

    std::uint64_t commands() const noexcept {
        return commands_;
    }
    std::uint32_t symbol_count() const noexcept {
        return static_cast<std::uint32_t>(books_.size());
    }
    const Pool& pool() const noexcept {
        return *pool_;
    }

    // 测试用：取某产品的簿；不属于本分片时返回 nullptr。
    const Book* book(symbol_t sym) const noexcept {
        const slot_t i = slot_of(sym);
        return i == kNoSlot ? nullptr : &books_[i];
    }

private:
    // symbol → books_ / matchers_ 下标；不属于本分片（含落在 [min_id_, max_id_] 之外的）
    // 返回 kNoSlot。减法在 size_t 上做，symbol < min_id_ 时下溢成一个极大值，
    // 与下界比较一次即可同时排除"低于区间"和"高于区间"两种情况；表内空洞由 kNoSlot 识别。
    slot_t slot_of(symbol_t sym) const noexcept {
        const std::size_t off = static_cast<std::size_t>(sym) - static_cast<std::size_t>(min_id_);
        if (off >= sym_map_.size()) {
            return kNoSlot;
        }
        return sym_map_[off];
    }

    // 分片共享的订单池与订单号索引：由 unique_ptr 持有（默认容量下 16 MiB + 8 MiB），
    // 所有产品的 Matcher 通过裸指针引用；构造时 make_unique，之后不再重分配。
    std::unique_ptr<Pool>    pool_;
    std::unique_ptr<Index>   index_;
    // 每产品一个簿 + 一个 Matcher，两者下标一一对应（books_[i] ↔ matchers_[i]）。
    std::vector<Book>        books_;
    std::vector<ProductMatcher> matchers_;
    // 产品号 → books_ / matchers_ 下标；kNoSlot 表示该产品不属于本分片。
    // 只覆盖 [min_id_, max_id_] 这一段，下标 = symbol - min_id_，热路径 O(1) 直接查表
    // （不做哈希）。长度 = max_id - min_id + 1，而不是 max_id + 1。
    std::vector<slot_t>      sym_map_;
    // sym_map_ 覆盖区间的下界（cfg.symbols 中最小的产品号）。空分片时为 0、sym_map_ 为空。
    symbol_t                 min_id_ = 0;
    // 本分片累计处理的命令数（process 入口自增；诊断/基准计数，只在撮合线程写）。
    std::uint64_t            commands_ = 0;
};

// 编译期默认容量分片（池 2^18、索引 2^19；配置未显式给容量时走这条，零额外间接）。
using DefaultShard = Shard<kOrdersPerShard, kIndexPerShard>;
// 运行时容量分片（配置显式给了 order_pool_capacity / index_capacity 时走这条）。
using RuntimeShard = Shard<>;

// 按配置选择分片类型：未显式给容量 → DefaultShard（编译期）；否则 → RuntimeShard（运行时）。
// 调用方用回调接收分片引用，避免把类型选择泄漏到调用点。
template <class Fn>
auto with_shard(const ShardConfig& cfg, Fn&& fn) -> decltype(fn(std::declval<RuntimeShard&>())) {
    if (cfg.order_pool_capacity == 0 && cfg.index_capacity == 0) {
        DefaultShard shard(cfg);
        return fn(shard);
    }
    RuntimeShard shard(cfg);
    return fn(shard);
}

}  // namespace zrm
