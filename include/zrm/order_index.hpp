#pragma once

// 订单号 → 槽位 的开放寻址哈希表。线性探测 + 回移删除（backward-shift），
// 无墓碑。容量为 2 的幂，用位与取模。

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <type_traits>

#include "zrm/types.hpp"

namespace zrm {

// 容量可配置：
//   Capacity > 0：编译期容量，内联 std::array 存储（默认配置、测试、基准走这条）；
//   Capacity == 0：运行时容量，由构造参数给出，堆上 unique_ptr 存储（配置显式给容量时走这条）。
template <std::uint32_t Capacity = 0>
class OrderIndex {
    static_assert(Capacity == 0 || ((Capacity & (Capacity - 1)) == 0),
                  "Capacity must be a power of 2");
    // Capacity = 1 时 kBits = 0，home() 的 >> (64 - kBits) 移位 64 位是 UB。
    static_assert(Capacity == 0 || Capacity >= 2, "Capacity must be at least 2");

    template <class T>
    using Storage = std::conditional_t<Capacity != 0, std::array<T, Capacity != 0 ? Capacity : 1>,
                                       std::unique_ptr<T[]>>;

public:
    static constexpr std::uint32_t kMask = Capacity == 0 ? 0 : Capacity - 1;
    static constexpr order_id_t kEmptyId  = 0;  // 订单号 0 在入参校验阶段即被拒绝

    struct Entry {
        order_id_t id   = kEmptyId;  // 订单号；kEmptyId(=0) 表示空槽（订单号 0 在 validate 已被拒）
        slot_t     slot = kNoSlot;   // 对应的 orders_ 槽位号
    };
    static_assert(sizeof(Entry) == 16, "4 entries per cache line");

    // 热路径访问器：缓存底层数组、占用计数与哈希位宽的拷贝。Matcher 在 init() 时取一份
    // 常驻成员，热路径直接经它访问，不再每次 find/insert 都从 index 对象再加载指针。
    struct View {
        Entry*         slots = nullptr;  // 表本体
        std::uint32_t* count = nullptr;  // 指向 OrderIndex::count_
        std::uint32_t  mask  = 0;        // capacity - 1
        std::uint32_t  bits  = 0;        // log2(capacity)

        std::uint32_t home(order_id_t id) const noexcept {
            return static_cast<std::uint32_t>((id * 0x9E3779B97F4A7C15ull) >> (64 - bits));
        }

        slot_t find(order_id_t id) const noexcept {
            std::uint32_t i = home(id);
            while (true) {
                if (slots[i].id == id) {
                    return slots[i].slot;
                }
                if (slots[i].id == kEmptyId) {
                    return kNoSlot;
                }
                i = (i + 1) & mask;
            }
        }

        bool insert(order_id_t id, slot_t slot) noexcept {
            if (*count >= mask + 1) {
                return false;
            }
            std::uint32_t i = home(id);
            while (slots[i].id != kEmptyId) {
                i = (i + 1) & mask;
            }
            slots[i].id   = id;
            slots[i].slot = slot;
            ++(*count);
            return true;
        }

        bool erase(order_id_t id) noexcept {
            std::uint32_t hole = home(id);
            while (true) {
                if (slots[hole].id == id) {
                    break;
                }
                if (slots[hole].id == kEmptyId) {
                    return false;
                }
                hole = (hole + 1) & mask;
            }
            std::uint32_t j = hole;
            while (true) {
                j = (j + 1) & mask;
                if (slots[j].id == kEmptyId) {
                    break;
                }
                const std::uint32_t k = home(slots[j].id);
                bool stays = false;
                if (hole <= j) {
                    stays = (k > hole && k <= j);
                } else {
                    stays = (k > hole || k <= j);
                }
                if (!stays) {
                    slots[hole] = slots[j];
                    hole = j;
                }
            }
            slots[hole].id = kEmptyId;
            --(*count);
            return true;
        }
    };

    explicit OrderIndex(std::uint32_t capacity = Capacity) noexcept
        : capacity_(Capacity != 0 ? Capacity : (capacity != 0 ? capacity : 2u)) {
        if constexpr (Capacity == 0) {
            mask_  = capacity_ - 1u;
            bits_  = static_cast<std::uint32_t>(std::countr_zero(capacity_));
            slots_ = std::make_unique<Entry[]>(capacity_);
        }
        reset();
    }

    std::uint32_t capacity() const noexcept {
        return capacity_;
    }

    // 热路径访问器（见 View）。
    View view() noexcept {
        return View{slots_ptr(), &count_, mask(), bits()};
    }

    void reset() noexcept {
        Entry* sp = slots_ptr();
        for (std::uint32_t i = 0; i < capacity_; ++i) {
            sp[i].id = kEmptyId;
        }
        count_ = 0;
    }

    // 插入。返回 false 表示表满（容量按 ≥ 2 × 订单池配置时不会发生）。
    bool insert(order_id_t id, slot_t slot) noexcept {
        if (count_ >= capacity_) {
            return false;
        }
        std::uint32_t i = home(id);
        Entry* sp = slots_ptr();
        while (sp[i].id != kEmptyId) {
            i = (i + 1) & mask();
        }
        sp[i].id   = id;
        sp[i].slot = slot;
        ++count_;
        return true;
    }

    // 查找，返回槽位；未找到返回 kNoSlot。
    slot_t find(order_id_t id) const noexcept {
        std::uint32_t i = home(id);
        const Entry* sp = slots_ptr();
        while (true) {
            if (sp[i].id == id) {
                return sp[i].slot;
            }
            if (sp[i].id == kEmptyId) {
                return kNoSlot;
            }
            i = (i + 1) & mask();
        }
    }

    // 删除（回移，不产生墓碑）。返回是否删到。
    bool erase(order_id_t id) noexcept {
        Entry* sp = slots_ptr();
        std::uint32_t hole = home(id);
        while (true) {
            if (sp[hole].id == id) {
                break;
            }
            if (sp[hole].id == kEmptyId) {
                return false;
            }
            hole = (hole + 1) & mask();
        }
        // 回移：从空位向前拉填补，保持探测链连续。
        std::uint32_t j = hole;
        while (true) {
            j = (j + 1) & mask();
            if (sp[j].id == kEmptyId) {
                break;
            }
            const std::uint32_t k = home(sp[j].id);
            // 元素 j 能否前移到 hole：其理想位置 k 不得落在环区间 (hole, j] 内。
            bool stays = false;
            if (hole <= j) {
                stays = (k > hole && k <= j);
            } else {
                stays = (k > hole || k <= j);
            }
            if (!stays) {
                sp[hole] = sp[j];
                hole = j;
            }
        }
        sp[hole].id = kEmptyId;
        --count_;
        return true;
    }

    std::uint32_t count() const noexcept {
        return count_;
    }

    // 该订单号的理想槽位（未发生冲突时所在的位置）。供测试构造哈希冲突。
    // 仅编译期容量可用（运行时容量没有编译期位宽）。
    static constexpr std::uint32_t slot_of(order_id_t id) noexcept {
        if constexpr (Capacity != 0) {
            return static_cast<std::uint32_t>((id * 0x9E3779B97F4A7C15ull) >> (64 - kBits));
        } else {
            return 0;
        }
    }

private:
    static constexpr std::uint32_t kBits = Capacity == 0
                                               ? 0
                                               : static_cast<std::uint32_t>(std::countr_zero(Capacity));

    // 编译期容量时返回常量（可折叠成立即数）；运行时容量返回成员。
    std::uint32_t mask() const noexcept {
        if constexpr (Capacity != 0) {
            return Capacity - 1u;
        } else {
            return mask_;
        }
    }
    std::uint32_t bits() const noexcept {
        if constexpr (Capacity != 0) {
            return kBits;
        } else {
            return bits_;
        }
    }

    Entry* slots_ptr() noexcept {
        if constexpr (Capacity != 0) {
            return slots_.data();
        } else {
            return slots_.get();
        }
    }
    const Entry* slots_ptr() const noexcept {
        if constexpr (Capacity != 0) {
            return slots_.data();
        } else {
            return slots_.get();
        }
    }

    // Fibonacci 乘法散列，取高位：低熵订单号也能均匀分布。
    std::uint32_t home(order_id_t id) const noexcept {
        return static_cast<std::uint32_t>((id * 0x9E3779B97F4A7C15ull) >> (64 - bits()));
    }

    // 有效容量（构造时确定，之后不变）。编译期容量时为 Capacity。
    std::uint32_t capacity_ = 0;
    // 仅运行时容量使用（编译期容量时 mask()/bits() 走常量分支，不读这两个成员）。
    std::uint32_t mask_ = 0;
    std::uint32_t bits_ = 0;

    // 哈希表本体：capacity_ × 16B（默认 2^19 → 8 MiB），每缓存行 4 个 Entry。
    // 空槽由 id == kEmptyId 标记；删除走回移（backward-shift），表内无墓碑，
    // 探测链始终连续，find 遇到第一个空槽即可判定"不存在"。
    // 容量必须是 2 的幂（掩码寻址）；负载因子 ≤ 0.5 由配置校验保证。
    Storage<Entry> slots_;

    // 已占用槽数（不含空槽；被回移搬过的条目仍只计 1）。insert 在 count_ >= capacity_ 时拒绝。
    std::uint32_t count_ = 0;
};

}  // namespace zrm
