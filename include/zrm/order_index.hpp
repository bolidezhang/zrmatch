#pragma once

// 订单号 → 槽位 的开放寻址哈希表。线性探测 + 回移删除（backward-shift），
// 无墓碑。容量为 2 的幂，用位与取模。

#include <array>
#include <bit>
#include <cstdint>

#include "zrm/types.hpp"

namespace zrm {

template <std::uint32_t Capacity>
class OrderIndex {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2");
    // Capacity = 1 时 kBits = 0，home() 的 >> (64 - kBits) 移位 64 位是 UB。
    static_assert(Capacity >= 2, "Capacity must be at least 2");

public:
    static constexpr std::uint32_t kMask = Capacity - 1;
    static constexpr order_id_t kEmptyId  = 0;  // 订单号 0 在入参校验阶段即被拒绝

    struct Entry {
        order_id_t id   = kEmptyId;  // 订单号；kEmptyId(=0) 表示空槽（订单号 0 在 validate 已被拒）
        slot_t     slot = kNoSlot;   // 对应的 orders_ 槽位号
    };
    static_assert(sizeof(Entry) == 16, "4 entries per cache line");

    OrderIndex() noexcept {
        reset();
    }

    void reset() noexcept {
        for (Entry& e : slots_) {
            e.id = kEmptyId;
        }
        count_ = 0;
    }

    // 插入。返回 false 表示表满（容量按 ≥ 2 × 订单池配置时不会发生）。
    bool insert(order_id_t id, slot_t slot) noexcept {
        if (count_ >= Capacity) {
            return false;
        }
        std::uint32_t i = home(id);
        while (slots_[i].id != kEmptyId) {
            i = (i + 1) & kMask;
        }
        slots_[i].id   = id;
        slots_[i].slot = slot;
        ++count_;
        return true;
    }

    // 查找，返回槽位；未找到返回 kNoSlot。
    slot_t find(order_id_t id) const noexcept {
        std::uint32_t i = home(id);
        while (true) {
            if (slots_[i].id == id) {
                return slots_[i].slot;
            }
            if (slots_[i].id == kEmptyId) {
                return kNoSlot;
            }
            i = (i + 1) & kMask;
        }
    }

    // 删除（回移，不产生墓碑）。返回是否删到。
    bool erase(order_id_t id) noexcept {
        std::uint32_t hole = home(id);
        while (true) {
            if (slots_[hole].id == id) {
                break;
            }
            if (slots_[hole].id == kEmptyId) {
                return false;
            }
            hole = (hole + 1) & kMask;
        }
        // 回移：从空位向前拉填补，保持探测链连续。
        std::uint32_t j = hole;
        while (true) {
            j = (j + 1) & kMask;
            if (slots_[j].id == kEmptyId) {
                break;
            }
            const std::uint32_t k = home(slots_[j].id);
            // 元素 j 能否前移到 hole：其理想位置 k 不得落在环区间 (hole, j] 内。
            bool stays = false;
            if (hole <= j) {
                stays = (k > hole && k <= j);
            } else {
                stays = (k > hole || k <= j);
            }
            if (!stays) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole].id = kEmptyId;
        --count_;
        return true;
    }

    std::uint32_t count() const noexcept {
        return count_;
    }

    // 该订单号的理想槽位（未发生冲突时所在的位置）。供测试构造哈希冲突。
    static constexpr std::uint32_t slot_of(order_id_t id) noexcept {
        return home(id);
    }

private:
    static constexpr std::uint32_t kBits = static_cast<std::uint32_t>(std::countr_zero(Capacity));

    // Fibonacci 乘法散列，取高位：低熵订单号也能均匀分布。
    static constexpr std::uint32_t home(order_id_t id) noexcept {
        return static_cast<std::uint32_t>((id * 0x9E3779B97F4A7C15ull) >> (64 - kBits));
    }

    // 哈希表本体：Capacity × 16B（默认 2^19 → 8 MiB），每缓存行 4 个 Entry。
    // 空槽由 id == kEmptyId 标记；删除走回移（backward-shift），表内无墓碑，
    // 探测链始终连续，find 遇到第一个空槽即可判定"不存在"。
    // 容量必须是 2 的幂（掩码寻址）；负载因子 ≤ 0.5 由 Shard 的 static_assert 保证。
    std::array<Entry, Capacity> slots_;

    // 已占用槽数（不含空槽；被回移搬过的条目仍只计 1）。insert 在 count_ >= Capacity 时拒绝。
    std::uint32_t count_ = 0;
};

}  // namespace zrm
