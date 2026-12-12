#pragma once

// 定长订单池：固定数组 + LIFO 空闲栈。热路径零分配，alloc / free 均 O(1)。
// （最简版；docs/03 §2.1 提到的"环形推进 + 存活位图"是后续的局部性优化。）

#include <array>
#include <cstddef>
#include <cstdint>

#include "zrm/types.hpp"

namespace zrm {

// 64B，一条缓存行。prev / next 用槽位下标而非指针，整个簿可按偏移量重定位。
//
// 字段按宽度分组（8B → 4B → 1B），结构体内零填充：三个 8B 字段占 0..24，
// 五个 4B 字段占 24..44，type 占 44，其余补齐到 64。若把 user_id 放在
// order_id 之后，下一个 8B 字段 price 会强制对齐到 16，中间留 4 字节空洞。
// 偏移量由下面的 static_assert 锁定，改字段顺序会立刻编译失败。
struct alignas(kCacheLine) OrderNode {
    order_id_t    order_id = 0;   // 0
    price_t       price    = 0;   // 8
    qty_t         qty      = 0;   // 16  剩余未成交量
    user_t        user_id  = 0;   // 24  下单席位
    slot_t        prev     = kNoSlot;  // 28
    slot_t        next     = kNoSlot;  // 32
    std::uint32_t level    = 0;   // 36  最高位 = side，其余 31 位 = 档位下标
    symbol_t      symbol   = 0;   // 40
    std::uint8_t  type     = 0;   // 44  OrderType
    std::uint8_t  pad[19]  = {};  // 45..64

    Side side() const noexcept {
        return (level >> 31) != 0 ? Side::Sell : Side::Buy;
    }
    std::uint32_t level_idx() const noexcept {
        return level & 0x7FFFFFFFu;
    }
    void set_level(std::uint32_t idx, Side s) noexcept {
        level = (idx & 0x7FFFFFFFu) | (s == Side::Sell ? 0x80000000u : 0u);
    }
};
static_assert(sizeof(OrderNode) == kCacheLine, "OrderNode must be one cache line");
static_assert(offsetof(OrderNode, order_id) == 0,  "OrderNode: order_id must be at 0");
static_assert(offsetof(OrderNode, price)    == 8,  "OrderNode: price must be at 8");
static_assert(offsetof(OrderNode, qty)      == 16, "OrderNode: qty must be at 16");
static_assert(offsetof(OrderNode, user_id)  == 24, "OrderNode: user_id must be at 24");
static_assert(offsetof(OrderNode, prev)     == 28, "OrderNode: prev must be at 28");
static_assert(offsetof(OrderNode, next)     == 32, "OrderNode: next must be at 32");
static_assert(offsetof(OrderNode, level)    == 36, "OrderNode: level must be at 36");
static_assert(offsetof(OrderNode, symbol)   == 40, "OrderNode: symbol must be at 40");
static_assert(offsetof(OrderNode, type)     == 44, "OrderNode: type must be at 44");

template <std::uint32_t Capacity>
class OrderPool {
    static_assert(Capacity > 0 && Capacity < kNoSlot, "invalid capacity");

public:
    static constexpr std::uint32_t kCapacity = Capacity;

    OrderPool() noexcept {
        reset();
        prewarm();
    }

    void reset() noexcept {
        for (std::uint32_t i = 0; i < Capacity; ++i) {
            free_[i] = Capacity - 1u - i;  // 逆序压栈：首次 alloc 得到槽位 0
        }
        free_count_ = Capacity;
    }

    slot_t alloc() noexcept {
        if (free_count_ == 0) {
            return kNoSlot;
        }
        return free_[--free_count_];
    }

    void free(slot_t s) noexcept {
        free_[free_count_++] = s;
    }

    OrderNode& at(slot_t s) noexcept {
        return orders_[s];
    }
    const OrderNode& at(slot_t s) const noexcept {
        return orders_[s];
    }

    std::uint32_t free_count() const noexcept {
        return free_count_;
    }

private:
    // 冷路径：每页写触一次，避免盘中首次访问某页时缺页（单次 1–5µs）。
    void prewarm() noexcept {
        volatile char* p = reinterpret_cast<volatile char*>(orders_.data());
        const std::size_t bytes = sizeof(OrderNode) * static_cast<std::size_t>(Capacity);
        for (std::size_t off = 0; off < bytes; off += 4096) {
            p[off] = 0;
        }
    }

    std::array<OrderNode, Capacity> orders_;
    std::array<slot_t, Capacity>    free_;
    std::uint32_t free_count_ = Capacity;
};

}  // namespace zrm
