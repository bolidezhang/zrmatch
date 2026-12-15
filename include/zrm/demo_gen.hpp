#pragma once

// 演示与基准用的确定性命令流生成器（splitmix64，无外部状态）。
// sequencer 角色与内核微基准共用，保证两端负载一致。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/messages.hpp"
#include "zrm/types.hpp"

namespace zrm::demo {

struct LiveOrder {
    order_id_t id     = 0;
    symbol_t   symbol = 0;
};

struct GenState {
    std::uint64_t          rng     = 1;
    order_id_t             next_id = 1;
    seq_t                  seq     = 1;
    std::vector<LiveOrder> live;  // 近期发出的订单，供撤单抽取
};

inline constexpr std::size_t kMaxLive = std::size_t{1} << 20;

inline std::uint64_t next_rand(GenState& g) noexcept {
    std::uint64_t z = (g.rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

inline std::uint64_t below(GenState& g, std::uint64_t n) noexcept {
    return next_rand(g) % n;
}

// 约 70% 被动限价单、20% 主动单（市价 / 保护价 / 主动限价）、10% 撤单。
// 撤单指向该订单所属的产品；目标可能已成交或已撤，撮合端会正确拒绝。
inline OrderRequest make_command(GenState& g, const ShardConfig& cfg) {
    OrderRequest c{};
    c.ts_in = TscClock::now();
    if (cfg.symbols.empty()) {
        return c;
    }
    const SymbolConfig& s =
        cfg.symbols[static_cast<std::size_t>(below(g, cfg.symbols.size()))];
    c.seq    = g.seq++;
    c.symbol = s.id;

    const std::uint64_t roll = below(g, 100);
    if (roll < 10 && !g.live.empty()) {
        const std::size_t k = static_cast<std::size_t>(below(g, g.live.size()));
        c.op       = static_cast<std::uint8_t>(RequestKind::CancelOrder);
        c.order_id = g.live[k].id;
        c.symbol   = g.live[k].symbol;
        g.live[k]  = g.live.back();
        g.live.pop_back();
        return c;
    }

    c.op       = static_cast<std::uint8_t>(RequestKind::NewOrder);
    c.order_id = g.next_id++;
    if (g.live.size() < kMaxLive) {
        g.live.push_back(LiveOrder{c.order_id, s.id});
    }
    c.user_id = static_cast<user_t>(1 + below(g, 64));
    c.qty     = 1 + static_cast<qty_t>(below(g, 100));
    c.side    = static_cast<std::uint8_t>(below(g, 2));

    const bool buy = (c.side == static_cast<std::uint8_t>(Side::Buy));
    const std::uint64_t span = std::max<std::uint64_t>(1, s.num_ticks / 8);
    const std::uint64_t mid  = s.num_ticks / 2;
    const std::uint64_t edge = std::min<std::uint64_t>(8, s.num_ticks);
    const price_t top = s.base_price + static_cast<price_t>(s.num_ticks - 1) * s.tick_size;
    // 主动单：买方出带内最高价附近，卖方出最低价附近。
    const price_t aggressive = buy
        ? top - static_cast<price_t>(below(g, edge)) * s.tick_size
        : s.base_price + static_cast<price_t>(below(g, edge)) * s.tick_size;

    if (roll < 70) {
        c.type  = static_cast<std::uint8_t>(OrderType::Limit);
        c.price = s.base_price +
                  static_cast<price_t>(mid - span / 2 + below(g, span)) * s.tick_size;
        return c;
    }
    const std::uint64_t kind = below(g, 3);
    if (kind == 0) {
        c.type  = static_cast<std::uint8_t>(OrderType::Market);
        c.price = 0;
    } else if (kind == 1) {
        c.type  = static_cast<std::uint8_t>(OrderType::MarketProtected);
        c.price = aggressive;
    } else {
        c.type  = static_cast<std::uint8_t>(OrderType::Limit);
        c.price = aggressive;
    }
    return c;
}

}  // namespace zrm::demo
