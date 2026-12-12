#pragma once

// 基础类型与枚举。价格、数量一律 64 位定点整数，不使用浮点，
// 保证撮合结果确定、可重放。

#include <cstddef>
#include <cstdint>

namespace zrm {

using price_t    = std::int64_t;   // 定点价格
using qty_t      = std::int64_t;   // 定点数量
using order_id_t = std::uint64_t;  // 订单号；0 保留为非法
using user_t     = std::uint32_t;  // 席位号（32 位，与多数交易所席位号一致）
using symbol_t   = std::uint32_t;  // 稠密产品下标（网关把交易所代码映射到此）
using seq_t      = std::uint64_t;  // 到达序号 / 每产品成交序号
using slot_t     = std::uint32_t;  // 订单池槽位下标

inline constexpr slot_t kNoSlot = 0xFFFFFFFFu;

inline constexpr std::size_t kCacheLine = 64;

enum class Side : std::uint8_t { 
    Buy = 0, 
    Sell = 1 
};

constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

enum class OrderType : std::uint8_t {
    Limit           = 0,  // 限价单：按限价撮合，余量挂簿
    Market          = 1,  // 市价单：吃对手盘直到成交或对手盘空，余量撤销
    MarketProtected = 2,  // 带保护价的市价单：只在保护价内撮合，余量以保护价挂簿
};

enum class RequestKind : std::uint8_t { 
    NewOrder = 0, 
    CancelOrder = 1 
};

enum class ReportKind : std::uint8_t {
    Accepted       = 0,  // 订单被接受（可能已部分成交）
    Rejected       = 1,  // 订单被拒绝
    Fill           = 2,  // 一笔成交（taker vs maker）
    Canceled       = 3,  // 撤单成功 / 余量撤销
    CancelRejected = 4,  // 撤单失败
};

enum class OrderState : std::uint8_t {
    New             = 0,
    PartiallyFilled = 1,
    Filled          = 2,
    Canceled        = 3,
    Rejected        = 4,
};

// 拒绝 / 撤销原因码。0 表示无；其余为确定性原因，写入回报事件。
// 用 uint8_t：原因码是有限枚举，1 字节足够，省下的 3 字节给 128 位 trade_id。
using reason_t = std::uint8_t;

enum : reason_t {
    kReasonNone = 0,
    kReasonBadOrderId,
    kReasonDupOrderId,
    kReasonBadSide,
    kReasonBadType,
    kReasonBadQty,
    kReasonBadPrice,
    kReasonBookFull,
    kReasonNoLiquidity,
    kReasonMarketRemainder,  // 市价单有成交后的余量撤销
    kReasonUnknownOrder,
    kReasonUnknownSymbol,
    kReasonBadCmd,
};

// 产品号上限：用满 32 位（trade_id 里 symbol 占完整 32 位）。
inline constexpr symbol_t kMaxSymbolId = 0xFFFFFFFFu;
// epoch 上限：用满 32 位。
inline constexpr std::uint32_t kMaxEpoch = 0xFFFFFFFFu;

// trade_id：128 位确定性组合键，逻辑布局
//     symbol_id(32b) | epoch(32b) | per_symbol_seq(64b)
//
// 用 16 字节结构体承载，不用 __int128（保证 MSVC / GCC 都可移植）。
//
// 三个字段的作用：
//   - symbol_id     产品号，用满 32 位；
//   - epoch         会话/配置版本（32 位），停盘改配置或重启时递增，
//                   保证与历史成交不撞号；
//   - per_symbol_seq 该产品每 epoch 从 1 自增（64 位，几乎不会耗尽）。
//
// 为什么不做全局原子自增：多分片并行下全局计数会破坏确定性重放，且有竞争热点。
//
// 字典序（symbol → epoch → seq）即时间序。
//
// 字段顺序按宽度排（8B → 4B → 4B），结构体内零填充。ExecutionReport 直接
// 内联这个结构体，正好复用它的 16B 且不引入空洞，因此回报仍是 64B。
struct trade_id_t {
    seq_t         seq    = 0;  // per_symbol_seq：每产品每 epoch 自增
    std::uint32_t epoch  = 0;  // 会话/配置版本
    symbol_t      symbol = 0;  // 产品号

    friend constexpr bool operator==(const trade_id_t&, const trade_id_t&) = default;
    // 字典序即时间序：先 symbol，再 epoch，最后 seq。
    friend constexpr bool operator<(const trade_id_t& a, const trade_id_t& b) noexcept {
        if (a.symbol != b.symbol) {
            return a.symbol < b.symbol;
        }
        if (a.epoch != b.epoch) {
            return a.epoch < b.epoch;
        }
        return a.seq < b.seq;
    }
};
static_assert(sizeof(trade_id_t) == 16, "trade_id_t must be 16 bytes");

constexpr trade_id_t make_trade_id(symbol_t sym, std::uint32_t epoch, seq_t seq) noexcept {
    return trade_id_t{seq, epoch, sym};
}
constexpr symbol_t trade_id_symbol(const trade_id_t& id) noexcept {
    return id.symbol;
}
constexpr std::uint32_t trade_id_epoch(const trade_id_t& id) noexcept {
    return id.epoch;
}
constexpr seq_t trade_id_seq(const trade_id_t& id) noexcept {
    return id.seq;
}

}  // namespace zrm
