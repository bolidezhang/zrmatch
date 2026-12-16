#pragma once

// 分片：一组产品的撮合状态（订单池 + 订单号索引 + 各产品订单簿）。
// 纯逻辑，不含线程、环、时钟与日志，由调用方驱动：
//     从 match_in 取命令 -> process() -> 事件由 sink 写入 match_out
// 同一产品的命令必须按到达顺序串行处理；产品之间互不影响。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "zrm/book.hpp"
#include "zrm/config.hpp"
#include "zrm/matcher.hpp"
#include "zrm/messages.hpp"
#include "zrm/order_index.hpp"
#include "zrm/order_pool.hpp"
#include "zrm/price_ladder.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

namespace zrm {

// 单分片容量（最简版取固定值；后续可按配置调整）。
// 池 262144 × 64B = 16 MiB，索引 524288 × 16B = 8 MiB。
inline constexpr std::uint32_t kOrdersPerShard = 1u << 18;
inline constexpr std::uint32_t kIndexPerShard  = 1u << 19;

template <std::uint32_t Orders, std::uint32_t IndexCap>
class Shard {
    static_assert(IndexCap >= 2 * Orders, "index load factor must stay <= 0.5");
    static_assert((IndexCap & (IndexCap - 1)) == 0, "index capacity must be a power of 2");

public:
    using Pool          = OrderPool<Orders>;
    using Index         = OrderIndex<IndexCap>;
    using Ladder        = DenseLadder<Pool>;
    using Book          = SymbolBook<Ladder>;
    using ProductMatcher = Matcher<Ladder, Pool, Index>;

    // 冷路径：按配置建簿。池与索引的构造会写触全部内存（预触页）。
    // 池与索引放在堆上（默认容量下 24 MiB），Shard 对象本身保持很小。
    explicit Shard(const ShardConfig& cfg)
        : pool_(std::make_unique<Pool>()), index_(std::make_unique<Index>()) {
        symbol_t max_id = 0;
        for (const SymbolConfig& s : cfg.symbols) {
            if (s.id > max_id) {
                max_id = s.id;
            }
        }
        sym_map_.assign(cfg.symbols.empty() ? 0 : static_cast<std::size_t>(max_id) + 1, kNoSlot);
        books_.resize(cfg.symbols.size());
        matchers_.resize(cfg.symbols.size());
        for (std::size_t i = 0; i < cfg.symbols.size(); ++i) {
            books_[i].init(cfg.symbols[i]);
            matchers_[i].init(&books_[i], pool_.get(), index_.get());
            sym_map_[cfg.symbols[i].id] = static_cast<slot_t>(i);
        }
    }

    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // 处理一条命令。symbol 不属于本分片时拒单。
    template <ReportSink Sink>
    void process(const OrderRequest& c, Sink& sink) noexcept {
        ++commands_;
        if (c.symbol >= sym_map_.size() || sym_map_[c.symbol] == kNoSlot) {
            sink.reject(c, kReasonUnknownSymbol);
            return;
        }
        matchers_[sym_map_[c.symbol]].on_command(c, sink);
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
        if (sym >= sym_map_.size() || sym_map_[sym] == kNoSlot) {
            return nullptr;
        }
        return &books_[sym_map_[sym]];
    }

private:
    // 分片共享的订单池与订单号索引：由 unique_ptr 持有（默认容量下 16 MiB + 8 MiB），
    // 所有产品的 Matcher 通过裸指针引用；构造时 make_unique，之后不再重分配。
    std::unique_ptr<Pool>    pool_;
    std::unique_ptr<Index>   index_;
    // 每产品一个簿 + 一个 Matcher，两者下标一一对应（books_[i] ↔ matchers_[i]）。
    std::vector<Book>        books_;
    std::vector<ProductMatcher> matchers_;
    // 稠密产品号 → books_ / matchers_ 下标；kNoSlot 表示该产品不属于本分片。
    // 按最大产品号 + 1 开数组，热路径 O(1) 直接查表（不做哈希）。
    std::vector<slot_t>      sym_map_;
    // 本分片累计处理的命令数（process 入口自增；诊断/基准计数，只在撮合线程写）。
    std::uint64_t            commands_ = 0;
};

using DefaultShard = Shard<kOrdersPerShard, kIndexPerShard>;

}  // namespace zrm
