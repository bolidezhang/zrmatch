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

// 64×64 → 高 64 位（无符号）。x86-64 上用一条 mul；其他平台退回 32 位拆分。
inline std::uint64_t mulhi64(std::uint64_t a, std::uint64_t b) noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
    std::uint64_t hi = 0;
    _umul128(a, b, &hi);
    return hi;
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(a) * b) >> 64);
#else
    const std::uint64_t a_lo = a & 0xFFFFFFFFu, a_hi = a >> 32;
    const std::uint64_t b_lo = b & 0xFFFFFFFFu, b_hi = b >> 32;
    const std::uint64_t lo_lo = a_lo * b_lo;
    const std::uint64_t mid    = a_hi * b_lo + (lo_lo >> 32);
    const std::uint64_t lo_hi  = a_lo * b_hi + (mid & 0xFFFFFFFFu);
    return a_hi * b_hi + (mid >> 32) + (lo_hi >> 32);
#endif
}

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
        // 价格带上界：最高档的价格相对 base 的差。乘法前用它把 diff 限制在带内。
        band_max_ = static_cast<std::uint64_t>(nticks_ - 1u) * static_cast<std::uint64_t>(tick_);
        // 定点倒数：inv_ = ceil(2^64 / tick_)。tick_ == 1 时走免乘法快路径。
        unit_tick_ = (tick_ == 1);
        inv_ = unit_tick_ ? 0 : (~std::uint64_t{0} / static_cast<std::uint64_t>(tick_)) + 1u;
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
    //
    // 无除法：tick_ 在 init() 时换算成 64 位定点倒数 inv_ = ceil(2^64 / tick_)，
    //     q_est = mulhi64(diff, inv_)        —— 即 floor(diff * inv_ / 2^64)
    //     r     = diff - q_est * tick_        —— 余数；r == 0 即对齐
    // 代替 idiv。由 inv_ 向上取整，q_est 只可能等于真实商 q 或 q + 1：
    // r < 0 说明多算了一格，修正 q = q_est - 1。修正后 0 <= r < tick_，
    // 所以 r != 0 当且仅当价格未对齐 tick。
    //
    // 乘法前先做带内判断：diff > band_max_ 直接拒单，q 因此被限制在 nticks_ 附近，
    // 后续 q * tick_ 不会溢出。最后的 q >= nticks_ 检查保留作内存安全兜底
    // （init 直接调用时参数未经 validate_config 校验）。
    std::int32_t index_of(price_t p) const noexcept {
        if (p < base_) {
            return -1;
        }
        const std::uint64_t diff = static_cast<std::uint64_t>(p - base_);
        if (diff > band_max_) {
            return -1;
        }
        std::uint64_t q = diff;
        if (!unit_tick_) {  // tick == 1 时商就是 diff，免掉乘法
            q = mulhi64(diff, inv_);
        }
        // 无符号回绕是有意为之：q 偏大 1 时 diff - q*tick_ 下溢成一个
        // 转成 int64 后为小负数的值，语义正确且无 UB。
        std::int64_t r = static_cast<std::int64_t>(diff - q * static_cast<std::uint64_t>(tick_));
        if (r < 0) {  // 偏大 1：回退一格，余数同步加回 tick_
            --q;
            r += tick_;
        }
        if (r != 0) {  // 未对齐 tick
            return -1;
        }
        if (q >= nticks_) {
            return -1;
        }
        return static_cast<std::int32_t>(q);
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
    // PoolLike 可以是 Pool&（测试）或 Pool::View（撮合热路径的缓存指针视图）。
    template <class PoolLike>
    void append(std::int32_t i, slot_t s, qty_t q, PoolLike& pool) noexcept {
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
    template <class PoolLike>
    void unlink(std::int32_t i, slot_t s, PoolLike& pool) noexcept {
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
    template <class PoolLike>
    void reduce_head(std::int32_t i, slot_t s, qty_t q, PoolLike& pool) noexcept {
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
    // index_of 的无除法换算（见 index_of 注释）。
    std::uint64_t inv_       = 0;       // ceil(2^64 / tick_)；unit_tick_ 为真时不用
    std::uint64_t band_max_  = 0;       // 最高档相对 base_ 的差 = (nticks_ - 1) * tick_
    bool          unit_tick_ = true;    // tick_ == 1：商即 diff，免掉乘法
    // 档位数组：nticks_ × 16B；init() 冷路径一次性分配并清零，热路径不再分配。
    std::unique_ptr<Level[]>         levels_;
    // 占用位图：bit i = 1 当且仅当档 i 非空（head != kNoSlot）。
    // 档由空变非空 set_bit、由非空变空 clear_bit；最优档变空时扫此位图重算 best_。
    std::unique_ptr<std::uint64_t[]> occ_;
};

}  // namespace zrm
