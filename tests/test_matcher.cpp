// 撮合语义测试：价格优先、时间优先、各订单类型、撤单、拒单。

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "test_framework.hpp"

#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/messages.hpp"
#include "zrm/shard.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

using namespace zrm;

namespace {

// 小容量分片：池 64 单、索引 128 项。
using SmallShard = Shard<64, 128>;

constexpr symbol_t kSymA = 1;  // 价格带 100..163，tick 1
constexpr symbol_t kSymB = 2;  // 价格带 1000..1315，tick 5

ShardConfig make_cfg() {
    ShardConfig cfg;
    cfg.shard_id = 0;
    SymbolConfig a;
    a.id         = kSymA;
    a.base_price = 100;
    a.tick_size  = 1;
    a.num_ticks  = 64;
    SymbolConfig b;
    b.id         = kSymB;
    b.base_price = 1000;
    b.tick_size  = 5;
    b.num_ticks  = 64;
    cfg.symbols.push_back(a);
    cfg.symbols.push_back(b);
    return cfg;
}

OrderRequest make_new(order_id_t id, symbol_t sym, Side side, OrderType type, price_t px, qty_t qty) {
    OrderRequest c{};
    c.op       = static_cast<std::uint8_t>(RequestKind::NewOrder);
    c.order_id = id;
    c.symbol   = sym;
    c.side     = static_cast<std::uint8_t>(side);
    c.type     = static_cast<std::uint8_t>(type);
    c.price    = px;
    c.qty      = qty;
    c.user_id  = 7;
    return c;
}

OrderRequest buy(order_id_t id, price_t px, qty_t qty, OrderType type = OrderType::Limit,
             symbol_t sym = kSymA) {
    return make_new(id, sym, Side::Buy, type, px, qty);
}

OrderRequest sell(order_id_t id, price_t px, qty_t qty, OrderType type = OrderType::Limit,
              symbol_t sym = kSymA) {
    return make_new(id, sym, Side::Sell, type, px, qty);
}

OrderRequest cancel(order_id_t id, symbol_t sym = kSymA) {
    OrderRequest c{};
    c.op       = static_cast<std::uint8_t>(RequestKind::CancelOrder);
    c.order_id = id;
    c.symbol   = sym;
    return c;
}

bool is_kind(const ExecutionReport& e, ReportKind k) {
    return e.kind == static_cast<std::uint8_t>(k);
}

// 跑命令并取回事件的小工具。
template <class S>
class Runner {
public:
    explicit Runner(const ShardConfig& cfg)
        : shard_(std::make_unique<S>(cfg)), sink_(buf_.data(), buf_.size()) {}

    std::vector<ExecutionReport> run(const OrderRequest& c) {
        shard_->process(c, sink_);
        const std::size_t n = std::min(sink_.count(), buf_.size());
        std::vector<ExecutionReport> out(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(n));
        sink_.clear();
        return out;
    }

    const S& shard() const noexcept {
        return *shard_;
    }

private:
    std::unique_ptr<S>     shard_;
    std::array<ExecutionReport, 256> buf_{};   // 必须先于 sink_ 声明：sink_ 持有它的地址
    BufferSink             sink_;
};

using Fix = Runner<SmallShard>;

// 事件 [下标] 的简写。越界时记一次失败并返回空事件，避免回归时越界崩溃。
const ExecutionReport& at(const std::vector<ExecutionReport>& ev, std::size_t i) {
    static const ExecutionReport kMissing{};
    if (i >= ev.size()) {
        zrmtest::report_failure(__FILE__, __LINE__, "event index out of range");
        return kMissing;
    }
    return ev[i];
}

}  // namespace

TEST(limit_rests_on_empty_book) {
    Fix f{make_cfg()};
    const auto ev = f.run(buy(1, 100, 10));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Accepted));
    CHECK_EQ(at(ev, 0).order_id, order_id_t{1});
    CHECK_EQ(at(ev, 0).qty, qty_t{10});
    CHECK_EQ(at(ev, 0).state, static_cast<std::uint8_t>(OrderState::New));
    CHECK_EQ(f.shard().book(kSymA)->best_bid(), price_t{100});
    CHECK_EQ(f.shard().book(kSymA)->best_ask(), price_t{0});
}

TEST(price_priority) {
    Fix f{make_cfg()};
    f.run(sell(1, 101, 5));  // 先挂高价
    f.run(sell(2, 100, 5));  // 后挂更优价
    const auto ev = f.run(buy(3, 105, 8, OrderType::Market));
    // 先吃 100（id 2），再吃 101（id 1）。
    CHECK_EQ(ev.size(), std::size_t{3});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).maker_id, order_id_t{2});
    CHECK_EQ(at(ev, 0).price, price_t{100});
    CHECK_EQ(at(ev, 0).qty, qty_t{5});
    CHECK(is_kind(at(ev, 1), ReportKind::Fill));
    CHECK_EQ(at(ev, 1).maker_id, order_id_t{1});
    CHECK_EQ(at(ev, 1).price, price_t{101});
    CHECK_EQ(at(ev, 1).qty, qty_t{3});
    CHECK(is_kind(at(ev, 2), ReportKind::Accepted));
    CHECK_EQ(at(ev, 2).state, static_cast<std::uint8_t>(OrderState::Filled));
}

TEST(time_priority) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 10));
    f.run(sell(2, 100, 10));
    const auto ev = f.run(buy(3, 100, 15));
    // 同价档 FIFO：先到者（id 1）先成交。
    CHECK_EQ(ev.size(), std::size_t{3});
    CHECK_EQ(at(ev, 0).maker_id, order_id_t{1});
    CHECK_EQ(at(ev, 0).qty, qty_t{10});
    CHECK_EQ(at(ev, 1).maker_id, order_id_t{2});
    CHECK_EQ(at(ev, 1).qty, qty_t{5});
    CHECK(is_kind(at(ev, 2), ReportKind::Accepted));
    CHECK_EQ(at(ev, 2).state, static_cast<std::uint8_t>(OrderState::Filled));
}

TEST(trade_price_is_maker_price) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 5));
    const auto ev = f.run(buy(2, 101, 5));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).price, price_t{100});  // 取 maker 挂单价，而不是 taker 的 101
    CHECK_EQ(at(ev, 0).order_id, order_id_t{2});
}

// 成交回报要同时给出对手方的订单号与席位：结算需要对手方身份，
// 而 maker 成交后已从簿中删除，下游无法反查。
TEST(fill_carries_both_users) {
    Fix f{make_cfg()};
    OrderRequest s = sell(1, 100, 5);
    s.user_id = 11;  // maker 席位
    f.run(s);

    OrderRequest b = buy(2, 100, 5);
    b.user_id = 22;  // taker 席位
    const auto ev = f.run(b);

    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).order_id, order_id_t{2});   // taker 的订单号
    CHECK_EQ(at(ev, 0).order_user, user_t{22});    // taker 的席位
    CHECK_EQ(at(ev, 0).maker_id, order_id_t{1});
    CHECK_EQ(at(ev, 0).maker_user, user_t{11});    // maker 的席位

    // 非成交回报带 taker 席位（来自请求），但不带对手方席位。
    const auto acc = f.run(buy(3, 100, 1));
    CHECK(is_kind(at(acc, 0), ReportKind::Accepted));
    CHECK_EQ(at(acc, 0).maker_user, user_t{0});
}

// 每条回报都带撮合时刻（TSC 低 32 位），且可用当前 TSC 还原。
// 回报的 ts_in 是请求入环时间戳的低 32 位：内核只透传截断，不读时钟。
TEST(reports_carry_request_timestamp) {
    Fix f{make_cfg()};
    const std::uint64_t tsc = TscClock::now();

    OrderRequest req = buy(1, 100, 1);
    req.ts_in = tsc;
    const auto ev = f.run(req);

    CHECK_EQ(ev.size(), std::size_t{1});
    // 精确等于请求时间戳的低 32 位——不是撮合线程读的时钟。
    CHECK_EQ(at(ev, 0).ts_in, static_cast<std::uint32_t>(tsc));
    // 消费端可还原回完整计数。
    CHECK_EQ(TscClock::reconstruct(at(ev, 0).ts_in, TscClock::now()), tsc);
}

// 同一批命令的事件共享各自请求的时间戳，不因批次而统一。
TEST(timestamp_follows_request_not_batch) {
    Fix f{make_cfg()};
    const std::uint64_t t1 = TscClock::now();
    const std::uint64_t t2 = t1 + 1'000'000;  // 约 0.33ms 之后

    OrderRequest a = buy(1, 100, 1);
    a.ts_in = t1;
    OrderRequest b = buy(2, 100, 1);
    b.ts_in = t2;

    const auto ea = f.run(a);
    const auto eb = f.run(b);
    CHECK_EQ(at(ea, 0).ts_in, static_cast<std::uint32_t>(t1));
    CHECK_EQ(at(eb, 0).ts_in, static_cast<std::uint32_t>(t2));
    CHECK(at(ea, 0).ts_in != at(eb, 0).ts_in);
}

// 每条回报都带 taker 席位（无论 kind），便于结算按席位归集。
TEST(every_report_carries_order_user) {
    Fix f{make_cfg()};

    OrderRequest b = buy(1, 100, 1);
    b.user_id = 7;
    auto ev = f.run(b);
    CHECK(is_kind(at(ev, 0), ReportKind::Accepted));
    CHECK_EQ(at(ev, 0).order_user, user_t{7});

    OrderRequest bad = buy(0, 100, 1);  // 非法订单号 → 拒单
    bad.user_id = 8;
    ev = f.run(bad);
    CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
    CHECK_EQ(at(ev, 0).order_user, user_t{8});

    OrderRequest cx{};
    cx.op       = static_cast<std::uint8_t>(RequestKind::CancelOrder);
    cx.order_id = 1;
    cx.symbol   = kSymA;
    cx.user_id  = 9;
    ev = f.run(cx);
    CHECK(is_kind(at(ev, 0), ReportKind::Canceled));
    CHECK_EQ(at(ev, 0).order_user, user_t{9});
}

// user_t 改为 32 位后，ExecutionReport 仍是 64B，环吞吐不变。
TEST(user_t_is_32_bit) {
    CHECK_EQ(sizeof(user_t), std::size_t{4});
    CHECK_EQ(sizeof(ExecutionReport), std::size_t{64});
    CHECK_EQ(sizeof(OrderRequest), std::size_t{64});
}

TEST(limit_without_cross_rests) {
    Fix f{make_cfg()};
    f.run(sell(1, 101, 5));
    const auto ev = f.run(buy(2, 100, 5));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Accepted));
    CHECK_EQ(f.shard().book(kSymA)->best_bid(), price_t{100});
    CHECK_EQ(f.shard().book(kSymA)->best_ask(), price_t{101});
}

TEST(partial_fill_leaves_maker_in_book) {
    Fix f{make_cfg()};
    f.run(buy(1, 100, 10));
    auto ev = f.run(sell(2, 100, 4));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK_EQ(at(ev, 0).qty, qty_t{4});
    CHECK_EQ(f.shard().book(kSymA)->best_bid(), price_t{100});

    // 剩余 6 仍在簿中，再来 6 全部成交。
    ev = f.run(sell(3, 100, 6));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK_EQ(at(ev, 0).maker_id, order_id_t{1});
    CHECK_EQ(at(ev, 0).qty, qty_t{6});
    CHECK(f.shard().book(kSymA)->empty());
}

TEST(limit_partially_filled_then_rests) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 4));
    const auto ev = f.run(buy(2, 100, 10));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).qty, qty_t{4});
    CHECK(is_kind(at(ev, 1), ReportKind::Accepted));
    CHECK_EQ(at(ev, 1).qty, qty_t{6});
    CHECK_EQ(at(ev, 1).state, static_cast<std::uint8_t>(OrderState::PartiallyFilled));
    CHECK_EQ(f.shard().book(kSymA)->best_bid(), price_t{100});
}

TEST(market_sweeps_then_cancels_remainder) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 3));
    f.run(sell(2, 101, 3));
    const auto ev = f.run(buy(3, 0, 10, OrderType::Market));
    CHECK_EQ(ev.size(), std::size_t{3});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).price, price_t{100});
    CHECK(is_kind(at(ev, 1), ReportKind::Fill));
    CHECK_EQ(at(ev, 1).price, price_t{101});
    CHECK(is_kind(at(ev, 2), ReportKind::Canceled));
    CHECK_EQ(at(ev, 2).qty, qty_t{4});
    CHECK_EQ(at(ev, 2).reason, std::uint32_t{kReasonMarketRemainder});
    CHECK(f.shard().book(kSymA)->empty());
}

TEST(market_without_liquidity_is_rejected) {
    Fix f{make_cfg()};
    const auto ev = f.run(buy(1, 0, 5, OrderType::Market));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonNoLiquidity});
}

TEST(market_partial_fill_cancels_remainder) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 3));
    const auto ev = f.run(buy(2, 0, 5, OrderType::Market));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).qty, qty_t{3});
    CHECK(is_kind(at(ev, 1), ReportKind::Canceled));
    CHECK_EQ(at(ev, 1).qty, qty_t{2});
}

TEST(protected_market_fills_within_guard_then_rests) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 3));
    f.run(sell(2, 101, 3));
    auto ev = f.run(buy(3, 100, 10, OrderType::MarketProtected));
    // 只吃保护价 100 以内的，余量 7 以保护价挂簿。
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK_EQ(at(ev, 0).price, price_t{100});
    CHECK(is_kind(at(ev, 1), ReportKind::Accepted));
    CHECK_EQ(at(ev, 1).qty, qty_t{7});
    CHECK_EQ(at(ev, 1).state, static_cast<std::uint8_t>(OrderState::PartiallyFilled));
    CHECK_EQ(f.shard().book(kSymA)->best_bid(), price_t{100});
    CHECK_EQ(f.shard().book(kSymA)->best_ask(), price_t{101});

    // 挂簿的余量可被对手方吃掉。
    ev = f.run(sell(4, 100, 7, OrderType::MarketProtected));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK_EQ(at(ev, 0).maker_id, order_id_t{3});
    CHECK_EQ(at(ev, 0).qty, qty_t{7});
}

TEST(protected_market_without_cross_just_rests) {
    Fix f{make_cfg()};
    f.run(sell(1, 101, 5));
    const auto ev = f.run(buy(2, 100, 5, OrderType::MarketProtected));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Accepted));
    CHECK_EQ(at(ev, 0).state, static_cast<std::uint8_t>(OrderState::New));
}

TEST(protected_sell_side_guard) {
    Fix f{make_cfg()};
    f.run(buy(1, 100, 3));
    f.run(buy(2, 101, 3));
    // 卖方保护价 100：只吃 100 及以上的买单（101 的 3 手 + 100 的 2 手）。
    const auto ev = f.run(sell(3, 100, 5, OrderType::MarketProtected));
    CHECK_EQ(ev.size(), std::size_t{3});
    CHECK_EQ(at(ev, 0).maker_id, order_id_t{2});
    CHECK_EQ(at(ev, 0).price, price_t{101});
    CHECK_EQ(at(ev, 0).qty, qty_t{3});
    CHECK_EQ(at(ev, 1).maker_id, order_id_t{1});
    CHECK_EQ(at(ev, 1).price, price_t{100});
    CHECK_EQ(at(ev, 1).qty, qty_t{2});
    CHECK(is_kind(at(ev, 2), ReportKind::Accepted));
    CHECK_EQ(at(ev, 2).state, static_cast<std::uint8_t>(OrderState::Filled));
    // 买单 1 剩余 1 手仍在簿中。
    CHECK_EQ(f.shard().book(kSymA)->best_bid(), price_t{100});
}

TEST(cancel_removes_order) {
    Fix f{make_cfg()};
    f.run(buy(1, 100, 10));
    auto ev = f.run(cancel(1));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Canceled));
    CHECK_EQ(at(ev, 0).price, price_t{100});
    CHECK_EQ(at(ev, 0).qty, qty_t{10});
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonNone});
    CHECK(f.shard().book(kSymA)->empty());

    // 重复撤单：订单已不存在。
    ev = f.run(cancel(1));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::CancelRejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownOrder});
}

TEST(cancel_unknown_order) {
    Fix f{make_cfg()};
    const auto ev = f.run(cancel(42));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::CancelRejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownOrder});
}

TEST(cancel_with_wrong_symbol_is_rejected) {
    Fix f{make_cfg()};
    f.run(buy(1, 1000, 10, OrderType::Limit, kSymB));
    auto ev = f.run(cancel(1, kSymA));  // 订单在 B 下，却从 A 撤
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::CancelRejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownOrder});

    ev = f.run(cancel(1, kSymB));
    CHECK(is_kind(at(ev, 0), ReportKind::Canceled));
    CHECK_EQ(at(ev, 0).qty, qty_t{10});
}

TEST(cancel_after_partial_fill_reports_remaining) {
    Fix f{make_cfg()};
    f.run(buy(1, 100, 10));
    f.run(sell(2, 100, 4));
    const auto ev = f.run(cancel(1));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Canceled));
    CHECK_EQ(at(ev, 0).qty, qty_t{6});
}

TEST(reject_invalid_orders) {
    Fix f{make_cfg()};
    auto expect_reject = [&](const OrderRequest& c, std::uint32_t reason) {
        const auto ev = f.run(c);
        CHECK_EQ(ev.size(), std::size_t{1});
        if (ev.size() == 1) {
            CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
            CHECK_EQ(at(ev, 0).reason, reason);
        }
    };

    OrderRequest c = buy(0, 100, 1);
    expect_reject(c, kReasonBadOrderId);

    f.run(buy(5, 100, 1));
    expect_reject(buy(5, 101, 1), kReasonDupOrderId);

    c = buy(6, 100, 1);
    c.side = 2;
    expect_reject(c, kReasonBadSide);

    c = buy(7, 100, 1);
    c.type = 3;
    expect_reject(c, kReasonBadType);

    expect_reject(buy(8, 100, 0), kReasonBadQty);
    expect_reject(buy(9, 100, -1), kReasonBadQty);
    expect_reject(buy(10, 0, 1), kReasonBadPrice);    // 限价单价格为 0
    expect_reject(buy(11, 99, 1), kReasonBadPrice);   // 低于价格带
    expect_reject(buy(12, 164, 1), kReasonBadPrice);  // 高于价格带

    // 市价单价格为 0 是合法的。
    const auto ev = f.run(buy(13, 0, 1, OrderType::Market));
    CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonNoLiquidity});
}

TEST(reject_unknown_symbol_and_bad_cmd) {
    Fix f{make_cfg()};
    auto ev = f.run(buy(1, 100, 1, OrderType::Limit, 99));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownSymbol});

    OrderRequest c = buy(2, 100, 1);
    c.op = 9;
    ev = f.run(c);
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonBadCmd});
}

// sym_map_ 只覆盖 [min_id, max_id]（下标 = symbol - min_id）。以下边界必须正确：
// 区间内的产品能撮合；区间下方、区间上方、区间内空洞都拒单（不越界访问）。
TEST(symbol_map_covers_min_to_max_span) {
    ShardConfig cfg;
    // 产品号落在高位区间，且中间留空洞：min=1000、max=1002、1001 不存在。
    for (symbol_t id : {symbol_t{1000}, symbol_t{1002}}) {
        SymbolConfig s;
        s.id         = id;
        s.base_price = 100;
        s.tick_size  = 1;
        s.num_ticks  = 64;
        cfg.symbols.push_back(s);
    }
    Fix f{cfg};

    // 区间下界与上界：都能挂簿。
    CHECK(is_kind(at(f.run(buy(1, 100, 5, OrderType::Limit, symbol_t{1000})), 0),
                 ReportKind::Accepted));
    CHECK(is_kind(at(f.run(sell(2, 105, 5, OrderType::Limit, symbol_t{1002})), 0),
                 ReportKind::Accepted));
    CHECK_EQ(f.shard().book(symbol_t{1000})->best_bid(), price_t{100});
    CHECK_EQ(f.shard().book(symbol_t{1002})->best_ask(), price_t{105});

    // 区间内空洞：拒单，而不是误路由到相邻产品。
    const auto hole = f.run(buy(3, 100, 5, OrderType::Limit, symbol_t{1001}));
    CHECK_EQ(hole.size(), std::size_t{1});
    CHECK_EQ(at(hole, 0).reason, std::uint32_t{kReasonUnknownSymbol});
    CHECK(f.shard().book(symbol_t{1001}) == nullptr);

    // 区间下方（含 min_id - 1 与 0）：下溢成极大值，被一次比较拦住。
    for (symbol_t sym : {symbol_t{999}, symbol_t{0}}) {
        const auto ev = f.run(buy(4, 100, 5, OrderType::Limit, sym));
        CHECK_EQ(ev.size(), std::size_t{1});
        CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownSymbol});
    }

    // 区间上方（含 kMaxSymbolId）。
    for (symbol_t sym : {symbol_t{1003}, kMaxSymbolId}) {
        const auto ev = f.run(buy(5, 100, 5, OrderType::Limit, sym));
        CHECK_EQ(ev.size(), std::size_t{1});
        CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownSymbol});
    }

    // 上面被拒的订单都没有污染两本真实的簿。
    CHECK_EQ(f.shard().book(symbol_t{1000})->best_bid(), price_t{100});
    CHECK_EQ(f.shard().book(symbol_t{1002})->best_ask(), price_t{105});
}

// 空分片：任何产品都必须拒单（sym_map_ 为空，不能越界）。
TEST(empty_shard_rejects_every_symbol) {
    ShardConfig cfg;
    cfg.shard_id = 0;
    Fix f{cfg};
    for (symbol_t sym : {symbol_t{0}, symbol_t{1}, kMaxSymbolId}) {
        const auto ev = f.run(buy(1, 100, 5, OrderType::Limit, sym));
        CHECK_EQ(ev.size(), std::size_t{1});
        CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonUnknownSymbol});
    }
}

// min_id = 0 时跨度是 max_id + 1（与"从 0 开"等价）；min_id = 0 且 max_id 是
// 32 位最大值时跨度为 2^32，在 uint32_t 上算会回绕成 0。构造只含两端的配置，
// 若跨度算错，sym_map_ 会是空表、两个端点都会越界或被拒。
TEST(symbol_map_span_at_full_32_bit_range) {
    ShardConfig cfg;
    for (symbol_t id : {symbol_t{0}, kMaxSymbolId}) {
        SymbolConfig s;
        s.id         = id;
        s.base_price = 100;
        s.tick_size  = 1;
        s.num_ticks  = 64;
        cfg.symbols.push_back(s);
    }
    Fix f{cfg};
    CHECK(is_kind(at(f.run(buy(1, 100, 5, OrderType::Limit, symbol_t{0})), 0),
                 ReportKind::Accepted));
    CHECK(is_kind(at(f.run(sell(2, 105, 5, OrderType::Limit, kMaxSymbolId)), 0),
                 ReportKind::Accepted));
    CHECK_EQ(f.shard().book(symbol_t{0})->best_bid(), price_t{100});
    CHECK_EQ(f.shard().book(kMaxSymbolId)->best_ask(), price_t{105});

    const auto mid = f.run(buy(3, 100, 5, OrderType::Limit, symbol_t{12345}));
    CHECK_EQ(mid.size(), std::size_t{1});
    CHECK_EQ(at(mid, 0).reason, std::uint32_t{kReasonUnknownSymbol});
}

TEST(reject_when_pool_is_full) {
    ShardConfig cfg;
    SymbolConfig a;
    a.id         = kSymA;
    a.base_price = 100;
    a.tick_size  = 1;
    a.num_ticks  = 64;
    cfg.symbols.push_back(a);

    Runner<Shard<4, 8>> f{cfg};
    for (order_id_t id = 1; id <= 4; ++id) {
        const auto ev = f.run(buy(id, 100, 1));
        CHECK_EQ(ev.size(), std::size_t{1});
        CHECK(is_kind(at(ev, 0), ReportKind::Accepted));
    }
    auto ev = f.run(buy(5, 100, 1));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Rejected));
    CHECK_EQ(at(ev, 0).reason, std::uint32_t{kReasonBookFull});

    // 吃单不需要槽位：池满时仍可成交。
    ev = f.run(sell(6, 100, 1));
    CHECK_EQ(ev.size(), std::size_t{2});
    CHECK(is_kind(at(ev, 0), ReportKind::Fill));
    CHECK(is_kind(at(ev, 1), ReportKind::Accepted));
}

TEST(trade_id_is_per_symbol_sequence) {
    Fix f{make_cfg()};  // 两个产品的 epoch 都是默认 0
    f.run(sell(1, 100, 1));
    f.run(sell(2, 100, 1));
    f.run(sell(3, 1000, 1, OrderType::Limit, kSymB));

    auto ev = f.run(buy(10, 100, 2));
    CHECK_EQ(at(ev, 0).trade_id, make_trade_id(kSymA, 0, 1));
    CHECK_EQ(at(ev, 1).trade_id, make_trade_id(kSymA, 0, 2));

    // 另一产品的序号从 1 独立开始。
    ev = f.run(buy(11, 1000, 1, OrderType::Limit, kSymB));
    CHECK_EQ(at(ev, 0).trade_id, make_trade_id(kSymB, 0, 1));

    // 非成交事件的 trade_id 全 0。
    ev = f.run(buy(12, 100, 1));
    CHECK_EQ(at(ev, 0).trade_id, trade_id_t{});
}

// 成交号的 epoch 来自产品配置；同一产品换 epoch 后序号从 1 重新开始，
// 但 trade_id 因 epoch 不同而不会与历史撞号。
TEST(trade_id_uses_symbol_epoch) {
    ShardConfig cfg = make_cfg();
    cfg.symbols[0].epoch = 42;  // kSymA
    Fix f{cfg};

    f.run(sell(1, 100, 1));
    const auto ev = f.run(buy(2, 100, 1));
    CHECK_EQ(at(ev, 0).trade_id, make_trade_id(kSymA, 42, 1));
    CHECK_EQ(trade_id_epoch(at(ev, 0).trade_id), std::uint32_t{42});
    CHECK_EQ(trade_id_symbol(at(ev, 0).trade_id), kSymA);
}

TEST(symbols_are_isolated) {
    Fix f{make_cfg()};
    f.run(sell(1, 100, 5, OrderType::Limit, kSymA));
    // B 产品价格带不同：1000 的买单不应与 A 的卖单成交。
    const auto ev = f.run(buy(2, 1000, 5, OrderType::Limit, kSymB));
    CHECK_EQ(ev.size(), std::size_t{1});
    CHECK(is_kind(at(ev, 0), ReportKind::Accepted));
    CHECK_EQ(f.shard().book(kSymA)->best_ask(), price_t{100});
    CHECK_EQ(f.shard().book(kSymB)->best_bid(), price_t{1000});
    CHECK_EQ(f.shard().pool().free_count(), SmallShard::Pool::kCapacity - 2u);
}



// 运行时容量（A1）：Shard<> 从配置里的 order_pool_capacity / index_capacity 取容量。
TEST(runtime_capacity_from_config) {
    ShardConfig cfg = make_cfg();
    cfg.order_pool_capacity = 16;
    cfg.index_capacity = 32;
    Shard<> shard(cfg);
    CHECK_EQ(shard.pool().capacity(), 16u);
    CHECK_EQ(shard.pool().free_count(), 16u);
    // 容量 16 的池：挂 16 单后第 17 单被拒为 BookFull。
    BufferSink sink(nullptr, 0);
    std::vector<ExecutionReport> buf(64);
    BufferSink out(buf.data(), buf.size());
    for (int i = 0; i < 16; ++i) {
        OrderRequest c{};
        c.op = static_cast<std::uint8_t>(RequestKind::NewOrder);
        c.order_id = static_cast<order_id_t>(i + 1);
        c.symbol = kSymA;
        c.side = static_cast<std::uint8_t>(Side::Buy);
        c.type = static_cast<std::uint8_t>(OrderType::Limit);
        c.price = 100 + i;
        c.qty = 1;
        c.user_id = 1;
        shard.process(c, out);
    }
    CHECK_EQ(shard.pool().free_count(), 0u);
    OrderRequest c{};
    c.op = static_cast<std::uint8_t>(RequestKind::NewOrder);
    c.order_id = 999;
    c.symbol = kSymA;
    c.side = static_cast<std::uint8_t>(Side::Buy);
    c.type = static_cast<std::uint8_t>(OrderType::Limit);
    c.price = 120;
    c.qty = 1;
    c.user_id = 1;
    out.clear();
    shard.process(c, out);
    CHECK_EQ(out.count(), std::size_t{1});
    CHECK_EQ(buf[0].kind, static_cast<std::uint8_t>(ReportKind::Rejected));
    CHECK_EQ(buf[0].reason, kReasonBookFull);
}

// 编译期特化分支：with_shard 未给容量走 DefaultShard（编译期内联），给了容量走 RuntimeShard。
TEST(with_shard_selects_compile_or_runtime) {
    ShardConfig cfg = make_cfg();
    const bool compile_path = with_shard(cfg, [&](auto& s) {
        return std::is_same_v<std::decay_t<decltype(s)>, DefaultShard> &&
               s.pool().capacity() == kOrdersPerShard;
    });
    CHECK(compile_path);

    cfg.order_pool_capacity = 16;
    cfg.index_capacity = 32;
    const bool runtime_path = with_shard(cfg, [&](auto& s) {
        return std::is_same_v<std::decay_t<decltype(s)>, RuntimeShard> &&
               s.pool().capacity() == 16u;
    });
    CHECK(runtime_path);
}
