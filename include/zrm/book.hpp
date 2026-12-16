#pragma once

// 单产品订单簿：买方梯 + 卖方梯。
// 价格优先由梯的最优档保证，时间优先由每档侵入式 FIFO 保证。
// 不拥有订单池：池与订单号索引由分片共享。

#include <cstdint>

#include "zrm/config.hpp"
#include "zrm/price_ladder.hpp"
#include "zrm/types.hpp"

namespace zrm {

template <class Ladder>
class SymbolBook {
public:
    void init(const SymbolConfig& cfg) noexcept {
        cfg_ = cfg;
        bids_.init(cfg.base_price, cfg.tick_size, cfg.num_ticks, Side::Buy);
        asks_.init(cfg.base_price, cfg.tick_size, cfg.num_ticks, Side::Sell);
        trade_seq_ = 1;
    }

    void reset() noexcept {
        bids_.reset();
        asks_.reset();
        trade_seq_ = 1;
    }

    symbol_t symbol() const noexcept {
        return cfg_.id;
    }

    Ladder& ladder(Side s) noexcept {
        return s == Side::Buy ? bids_ : asks_;
    }
    const Ladder& ladder(Side s) const noexcept {
        return s == Side::Buy ? bids_ : asks_;
    }

    bool empty() const noexcept {
        return bids_.empty() && asks_.empty();
    }
    price_t best_bid() const noexcept {
        return bids_.empty() ? 0 : bids_.best_price();
    }
    price_t best_ask() const noexcept {
        return asks_.empty() ? 0 : asks_.best_price();
    }

    // 会话/配置版本，参与 trade_id。
    std::uint32_t epoch() const noexcept {
        return cfg_.epoch;
    }

    // 每产品成交序号：从 1 起单调递增，参与 trade_id。
    seq_t next_trade_seq() noexcept {
        return trade_seq_++;
    }

private:
    // 构造时拷入的本产品配置（id / base_price / tick_size / num_ticks / epoch），只读使用；
    // epoch 参与 trade_id。
    SymbolConfig cfg_{};
    // 本产品成交序号：从 1 起单调递增，只用于拼 trade_id；reset() 归 1。
    seq_t        trade_seq_ = 1;
    // 买盘 / 卖盘两个稠密价格梯：各自拥有档位数组、占用位图与最优档缓存。
    Ladder       bids_;
    Ladder       asks_;
};

}  // namespace zrm
