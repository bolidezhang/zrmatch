#pragma once

// P1 稠密价格梯（docs/03 §3.2）：tick 网格 + 占用位图 + 缓存的最优档。
// locate / best 均 O(1)；最优档变空时扫位图重算。
// 价格带在 init() 时一次性分配并清零（冷路径），热路径无分配。

#include <algorithm>
#include <bit>
#include <cstdint>
#include <memory>

#include "zrm/order_pool.hpp"
#include "zrm/types.hpp"

namespace zrm {

// 档位：总量 + 侵入式 FIFO 的头尾。16B，四档占一条缓存行。
struct Level {
    qty_t  total = 0;         // 本档所有挂单的剩余量之和（与链上节点 qty 之和一致）
    slot_t head  = kNoSlot;   // 队首（最早挂入，时间优先先成交）；kNoSlot 表示空档
    slot_t tail  = kNoSlot;   // 队尾（append 追加处）；仅 head != kNoSlot 时有效
};
static_assert(sizeof(Level) == 16, "Level must stay 16 bytes");

template <class Pool>
class DenseLadder {
public:
    DenseLadder() noexcept = default;

    // 冷路径：按价格区间分配网格，num_ticks 向上取整到 64 的倍数。
    void init(price_t base, price_t tick, std::uint32_t num_ticks, Side side) noexcept {
        base_   = base;
        tick_   = tick > 0 ? tick : 1;
        side_   = side;
        nticks_ = (std::max<std::uint32_t>(num_ticks, 64) + 63u) / 64u * 64u;
        words_  = nticks_ / 64u;
        levels_ = std::make_unique<Level[]>(nticks_);
        occ_    = std::make_unique<std::uint64_t[]>(words_);
        reset();
    }

    void reset() noexcept {
        std::fill_n(levels_.get(), nticks_, Level{});
        std::fill_n(occ_.get(), words_, std::uint64_t{0});
        best_ = -1;
    }

    // 价格 → 档下标；越界或未对齐 tick 返回 -1。
    // （最简版用除法；docs/03 §5 的定点倒数乘法是后续优化。）
    std::int32_t index_of(price_t p) const noexcept {
        if (p < base_) {
            return -1;
        }
        const price_t diff = p - base_;
        if (diff % tick_ != 0) {
            return -1;
        }
        const price_t idx = diff / tick_;
        if (idx >= static_cast<price_t>(nticks_)) {
            return -1;
        }
        return static_cast<std::int32_t>(idx);
    }

    price_t price_at(std::int32_t i) const noexcept {
        return base_ + static_cast<price_t>(i) * tick_;
    }

    // 网格档数（已向上取整到 64 的倍数）。
    std::uint32_t num_ticks() const noexcept {
        return nticks_;
    }

    bool empty() const noexcept {
        return best_ < 0;
    }
    std::int32_t best_index() const noexcept {
        return best_;
    }
    price_t best_price() const noexcept {
        return price_at(best_);
    }

    Level& level(std::int32_t i) noexcept {
        return levels_[i];
    }
    const Level& level(std::int32_t i) const noexcept {
        return levels_[i];
    }

    // 挂簿：追加到档尾（FIFO）。同时记录订单的档位句柄，供撤单 O(1) 定位。
    void append(std::int32_t i, slot_t s, qty_t q, Pool& pool) noexcept {
        Level& lv = levels_[i];
        OrderNode& o = pool.at(s);
        o.prev = lv.tail;
        o.next = kNoSlot;
        o.set_level(static_cast<std::uint32_t>(i), side_);
        if (lv.tail != kNoSlot) {
            pool.at(lv.tail).next = s;
        } else {
            lv.head = s;
        }
        lv.tail = s;
        lv.total += q;
        if (lv.head == s) {  // 本档由空转非空
            set_bit(i);
            if (best_ < 0 || better(i, best_)) {
                best_ = i;
            }
        }
    }

    // 摘链：撤单或全部成交。档空则清位图并重算最优档。
    void unlink(std::int32_t i, slot_t s, Pool& pool) noexcept {
        Level& lv = levels_[i];
        OrderNode& o = pool.at(s);
        if (o.prev != kNoSlot) {
            pool.at(o.prev).next = o.next;
        } else {
            lv.head = o.next;
        }
        if (o.next != kNoSlot) {
            pool.at(o.next).prev = o.prev;
        } else {
            lv.tail = o.prev;
        }
        o.prev = kNoSlot;
        o.next = kNoSlot;
        lv.total -= o.qty;
        if (lv.head == kNoSlot) {  // 本档变空
            clear_bit(i);
            if (best_ == i) {
                best_ = (side_ == Side::Buy) ? highest_set() : lowest_set();
            }
        }
    }

    // 部分成交：档总量与订单剩余量同步扣减，订单仍留在档首。
    void reduce_head(std::int32_t i, slot_t s, qty_t q, Pool& pool) noexcept {
        levels_[i].total -= q;
        pool.at(s).qty -= q;
    }

private:
    // 买方：下标大者优（价格高）；卖方：下标小者优（价格低）。
    bool better(std::int32_t a, std::int32_t b) const noexcept {
        return side_ == Side::Buy ? a > b : a < b;
    }

    void set_bit(std::int32_t i) noexcept {
        occ_[static_cast<std::uint32_t>(i) >> 6] |= (1ull << (static_cast<std::uint32_t>(i) & 63u));
    }
    void clear_bit(std::int32_t i) noexcept {
        occ_[static_cast<std::uint32_t>(i) >> 6] &= ~(1ull << (static_cast<std::uint32_t>(i) & 63u));
    }

    std::int32_t lowest_set() const noexcept {
        for (std::uint32_t w = 0; w < words_; ++w) {
            if (occ_[w] != 0) {
                return static_cast<std::int32_t>(w * 64u + static_cast<std::uint32_t>(std::countr_zero(occ_[w])));
            }
        }
        return -1;
    }
    std::int32_t highest_set() const noexcept {
        for (std::uint32_t w = words_; w-- > 0;) {
            if (occ_[w] != 0) {
                return static_cast<std::int32_t>(w * 64u + 63u - static_cast<std::uint32_t>(std::countl_zero(occ_[w])));
            }
        }
        return -1;
    }

    // 价格锚：档位下标 i 对应的价格 = base_ + i * tick_，i ∈ [0, nticks_)。
    // 价格低于 base_、未对齐 tick_ 或超出价格带时，index_of() 返回 -1（拒单）。
    price_t       base_   = 0;
    price_t       tick_   = 1;         // 最小变动价位；init 传入 <= 0 时兜底为 1
    Side          side_   = Side::Buy; // 本梯属于买/卖盘：决定 better() 方向与最优档扫描方向
    std::uint32_t nticks_ = 0;         // 档位总数，向上取整到 64 的倍数（使位图字数整）
    std::uint32_t words_  = 0;         // 占用位图字数 = nticks_ / 64；2048 档 → 32 个 uint64
    std::int32_t  best_   = -1;        // 最优档下标（买：最大非空档；卖：最小非空档）；-1 = 空簿
    // 档位数组：nticks_ × 16B；init() 冷路径一次性分配并清零，热路径不再分配。
    std::unique_ptr<Level[]>         levels_;
    // 占用位图：bit i = 1 当且仅当档 i 非空（head != kNoSlot）。
    // 档由空变非空 set_bit、由非空变空 clear_bit；最优档变空时扫此位图重算 best_。
    std::unique_ptr<std::uint64_t[]> occ_;
};

}  // namespace zrm
