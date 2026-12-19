#pragma once

// 定长订单池：固定数组 + LIFO 空闲栈。热路径零分配，alloc / free 均 O(1)。
// （最简版；docs/03 §2.1 提到的"环形推进 + 存活位图"是后续的局部性优化。）

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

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
    slot_t        prev     = kNoSlot;  // 28  档内 FIFO 前驱槽位；仅挂簿时有效，unlink 复位为 kNoSlot
    slot_t        next     = kNoSlot;  // 32  档内 FIFO 后继槽位；队尾为 kNoSlot
    std::uint32_t level    = 0;   // 36  bit31 = side，低 31 位 = 档位下标（撤单凭它 O(1) 定位档位）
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

// 容量可配置：
//   Capacity > 0：编译期容量，内联 std::array 存储（零额外间接；默认配置、测试、基准走这条）；
//   Capacity == 0：运行时容量，由构造参数给出，堆上 unique_ptr 存储（配置显式给容量时走这条）。
template <std::uint32_t Capacity = 0>
class OrderPool {
    static_assert(Capacity == 0 || (Capacity > 0 && Capacity < kNoSlot), "invalid capacity");

    template <class T>
    using Storage = std::conditional_t<Capacity != 0, std::array<T, Capacity != 0 ? Capacity : 1>,
                                       std::unique_ptr<T[]>>;

public:
    // 编译期容量；0 表示运行时容量（见 capacity()）。
    static constexpr std::uint32_t kCapacity = Capacity;

    // 热路径访问器：缓存底层数组与空闲栈的裸指针。Matcher 在 init() 时取一份常驻成员，
    // 热路径直接经它访问，不再每次 at() 都从 pool 对象再加载一次 orders_ 指针。
    struct View {
        OrderNode*     orders     = nullptr;  // 节点数组
        slot_t*        free_stack = nullptr;  // 空闲槽位栈
        std::uint32_t* free_count = nullptr;  // 栈深度（指向 OrderPool::free_count_）

        OrderNode& at(slot_t s) noexcept {
            return orders[s];
        }
        const OrderNode& at(slot_t s) const noexcept {
            return orders[s];
        }
        slot_t alloc() noexcept {
            if (*free_count == 0) {
                return kNoSlot;
            }
            return free_stack[--(*free_count)];
        }
        void free(slot_t s) noexcept {
            free_stack[(*free_count)++] = s;
        }
    };

    explicit OrderPool(std::uint32_t capacity = Capacity) noexcept
        : capacity_(Capacity != 0 ? Capacity : (capacity != 0 ? capacity : 1u)) {
        if constexpr (Capacity == 0) {
            orders_ = std::make_unique<OrderNode[]>(capacity_);
            free_   = std::make_unique<slot_t[]>(capacity_);
        }
        reset();
        prewarm();
    }

    std::uint32_t capacity() const noexcept {
        return capacity_;
    }

    // 热路径访问器（见 View）。
    View view() noexcept {
        return View{nodes_ptr(), free_stack_ptr(), &free_count_};
    }

    void reset() noexcept {
        slot_t* fs = free_stack_ptr();
        for (std::uint32_t i = 0; i < capacity_; ++i) {
            fs[i] = capacity_ - 1u - i;  // 逆序压栈：首次 alloc 得到槽位 0
        }
        free_count_ = capacity_;
    }

    slot_t alloc() noexcept {
        if (free_count_ == 0) {
            return kNoSlot;
        }
        return free_stack_ptr()[--free_count_];
    }

    void free(slot_t s) noexcept {
        free_stack_ptr()[free_count_++] = s;
    }

    OrderNode& at(slot_t s) noexcept {
        return nodes_ptr()[s];
    }
    const OrderNode& at(slot_t s) const noexcept {
        return nodes_ptr()[s];
    }

    std::uint32_t free_count() const noexcept {
        return free_count_;
    }

private:
    OrderNode* nodes_ptr() noexcept {
        if constexpr (Capacity != 0) {
            return orders_.data();
        } else {
            return orders_.get();
        }
    }
    const OrderNode* nodes_ptr() const noexcept {
        if constexpr (Capacity != 0) {
            return orders_.data();
        } else {
            return orders_.get();
        }
    }
    slot_t* free_stack_ptr() noexcept {
        if constexpr (Capacity != 0) {
            return free_.data();
        } else {
            return free_.get();
        }
    }

    // 冷路径：每页写触一次，避免盘中首次访问某页时缺页（单次 1–5µs）。
    void prewarm() noexcept {
        volatile char* p = reinterpret_cast<volatile char*>(nodes_ptr());
        const std::size_t bytes = sizeof(OrderNode) * static_cast<std::size_t>(capacity_);
        for (std::size_t off = 0; off < bytes; off += 4096) {
            p[off] = 0;
        }
    }

    // 订单节点存储：槽位号就是数组下标（at(s) 即 nodes_ptr()[s]）。容量 × 64B（默认 2^18 → 16 MiB）。
    // 编译期容量时内联在对象里；运行时容量时堆上分配。构造时 prewarm() 逐页写触。
    Storage<OrderNode> orders_;

    // 空闲槽位栈（LIFO）：有效元素是 free_[0..free_count_-1]，栈顶为 free_[free_count_-1]。
    // 构造 reset() 逆序填充（free_[i] = capacity_-1-i），首次 alloc 从槽位 0 起递增分配；
    // 归还的槽位压回栈顶，下次 alloc 立即复用（刚访问过的节点缓存行还热）。
    Storage<slot_t>    free_;

    // 空闲槽位数 = 栈深度。0 表示池满：alloc() 返回 kNoSlot（撮合层转 kReasonBookFull）。
    // 不变量：0 <= free_count_ <= capacity_；只能 free() 由 alloc() 给出且已不在簿上的槽位。
    std::uint32_t free_count_ = 0;

    // 有效容量（构造时确定，之后不变）。编译期容量时为 Capacity。
    std::uint32_t capacity_ = 0;
};

}  // namespace zrm
