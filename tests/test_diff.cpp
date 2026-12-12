// 差分测试：随机命令流同时喂给内核与朴素参考模型，逐步比对事件与终态簿。
// 覆盖 70/20/10 混合负载、1000 产品、单热点产品与扫簿委托。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "reference_book.hpp"
#include "test_framework.hpp"

#include "zrm/book.hpp"
#include "zrm/config.hpp"
#include "zrm/demo_gen.hpp"
#include "zrm/messages.hpp"
#include "zrm/price_ladder.hpp"
#include "zrm/shard.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

using namespace zrm;

namespace {

using SmallShard = Shard<8192, 16384>;
using SmallBook  = SmallShard::Book;

constexpr std::size_t kMaxEvents = 16384;  // 单条命令最多产生的事件数（扫簿）

struct World {
    ShardConfig                        cfg;
    std::unique_ptr<SmallShard>        shard;
    std::vector<zrmref::ReferenceBook> refs;
    std::vector<ExecutionReport>                 buf;
    BufferSink                         sink;

    explicit World(const ShardConfig& c)
        : cfg(c),
          shard(std::make_unique<SmallShard>(c)),
          buf(kMaxEvents),
          sink(buf.data(), buf.size()) {
        for (const SymbolConfig& s : cfg.symbols) {
            refs.emplace_back(s.base_price, s.tick_size, s.num_ticks);
        }
    }
    World(const World&) = delete;
    World& operator=(const World&) = delete;
};

// 内核簿的规范化描述：各档价格与总量，按价格升序。
std::vector<std::pair<price_t, qty_t>> kernel_snapshot(const SmallBook& book) {
    std::vector<std::pair<price_t, qty_t>> out;
    for (const Side s : {Side::Buy, Side::Sell}) {
        const auto& lad = book.ladder(s);
        const std::uint32_t n = lad.num_ticks();
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::int32_t idx = static_cast<std::int32_t>(i);
            const Level& lv = lad.level(idx);
            if (lv.head != kNoSlot) {
                out.emplace_back(lad.price_at(idx), lv.total);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::pair<price_t, qty_t>> ref_snapshot(const zrmref::ReferenceBook& ref) {
    std::vector<std::pair<price_t, qty_t>> out = ref.snapshot();
    std::sort(out.begin(), out.end());
    return out;
}

ShardConfig make_config(std::uint32_t n_products, std::uint32_t nticks) {
    ShardConfig cfg;
    cfg.shard_id = 0;
    for (std::uint32_t i = 1; i <= n_products; ++i) {
        SymbolConfig s;
        s.id         = i;
        s.base_price = 1000 + static_cast<price_t>(i) * 100;
        s.tick_size  = 1;
        s.num_ticks  = nticks;
        cfg.symbols.push_back(s);
    }
    return cfg;
}

// 把内核事件序列转成可与参考模型比对的形式。
std::vector<zrmref::REvent> to_ref_events(const ExecutionReport* ev, std::size_t n) {
    std::vector<zrmref::REvent> out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        zrmref::REvent r;
        r.kind   = static_cast<ReportKind>(ev[i].kind);
        r.id     = ev[i].order_id;
        r.maker  = ev[i].maker_id;
        r.price  = ev[i].price;
        r.qty    = ev[i].qty;
        r.reason = ev[i].reason;
        out.push_back(r);
    }
    return out;
}

bool same_event(const zrmref::REvent& a, const zrmref::REvent& b) {
    return a.kind == b.kind && a.id == b.id && a.maker == b.maker &&
           a.price == b.price && a.qty == b.qty && a.reason == b.reason;
}

// 用一个种子跑 steps 步，逐步比对。返回 false 表示发现差异。
bool run_seed(std::uint64_t seed, std::uint32_t n_products, std::uint32_t nticks,
              std::size_t steps, std::size_t& fills_out, std::size_t& rests_out) {
    const ShardConfig cfg = make_config(n_products, nticks);
    World w(cfg);
    BufferSink& sink = w.sink;
    demo::GenState g;
    g.rng = seed;

    std::size_t fills = 0;
    std::size_t rests = 0;
    for (std::size_t step = 0; step < steps; ++step) {
        const OrderRequest c = demo::make_command(g, cfg);

        // 参考模型。
        std::vector<zrmref::REvent> want;
        zrmref::ReferenceBook& ref = w.refs[c.symbol - 1];
        if (c.op == static_cast<std::uint8_t>(RequestKind::CancelOrder)) {
            price_t px = 0;
            qty_t qty = 0;
            if (ref.on_cancel(c.order_id, &px, &qty)) {
                want.push_back(zrmref::REvent{ReportKind::Canceled, c.order_id, 0, px, qty, 0});
            } else {
                want.push_back(
                    zrmref::REvent{ReportKind::CancelRejected, c.order_id, 0, 0, 0,
                                   kReasonUnknownOrder});
            }
        } else {
            want = ref.on_new(c);
        }

        // 内核。
        sink.clear();
        w.shard->process(c, sink);
        const std::size_t n = sink.count();
        if (n > w.buf.size()) {
            zrmtest::report_failure(__FILE__, __LINE__,
                                    "event buffer overflow on seed " + std::to_string(seed));
            return false;
        }
        const std::vector<zrmref::REvent> got = to_ref_events(w.buf.data(), n);

        bool ok = (got.size() == want.size());
        if (ok) {
            for (std::size_t i = 0; i < got.size(); ++i) {
                if (!same_event(got[i], want[i])) {
                    ok = false;
                    break;
                }
            }
        }
        if (!ok) {
            const std::string where = "seed " + std::to_string(seed) + " step " +
                                      std::to_string(step) + " order " +
                                      std::to_string(c.order_id) + ": got " +
                                      std::to_string(got.size()) + " events, want " +
                                      std::to_string(want.size());
            zrmtest::report_failure(__FILE__, __LINE__, where);
            if (!got.empty() && !want.empty()) {
                zrmtest::report_failure(__FILE__, __LINE__,
                                        "  first mismatch: kind " +
                                            zrmtest::to_str(got[0].kind) + "/" +
                                            zrmtest::to_str(want[0].kind) + " price " +
                                            zrmtest::to_str(got[0].price) + "/" +
                                            zrmtest::to_str(want[0].price) + " qty " +
                                            zrmtest::to_str(got[0].qty) + "/" +
                                            zrmtest::to_str(want[0].qty));
            }
            return false;
        }

        for (const zrmref::REvent& e : want) {
            if (e.kind == ReportKind::Fill) {
                ++fills;
            } else if (e.kind == ReportKind::Accepted && e.qty > 0) {
                ++rests;
            }
        }
    }

    // 终态：每个产品的簿（各档价格与总量）必须与参考模型一致。
    for (std::uint32_t i = 1; i <= n_products; ++i) {
        const SmallBook* book = w.shard->book(i);
        if (book == nullptr) {
            zrmtest::report_failure(__FILE__, __LINE__, "missing book");
            return false;
        }
        const auto want = ref_snapshot(w.refs[i - 1]);
        const auto got = kernel_snapshot(*book);
        if (got != want) {
            zrmtest::report_failure(__FILE__, __LINE__,
                                    "seed " + std::to_string(seed) + " symbol " +
                                        std::to_string(i) + ": book mismatch, kernel has " +
                                        std::to_string(got.size()) + " levels, reference has " +
                                        std::to_string(want.size()));
            return false;
        }
    }

    fills_out = fills;
    rests_out = rests;
    return true;
}

// 逐步比对之外，再用一笔对手方大单把簿清空，核对清空后的累计成交量。
bool run_seed_with_sweep(std::uint64_t seed, std::uint32_t nticks, std::size_t steps,
                         qty_t& volume_out) {
    const ShardConfig cfg = make_config(4, nticks);
    World w(cfg);
    BufferSink& sink = w.sink;
    demo::GenState g;
    g.rng = seed;

    for (std::size_t step = 0; step < steps; ++step) {
        const OrderRequest c = demo::make_command(g, cfg);
        std::vector<zrmref::REvent> want;
        zrmref::ReferenceBook& ref = w.refs[c.symbol - 1];
        if (c.op == static_cast<std::uint8_t>(RequestKind::CancelOrder)) {
            price_t px = 0;
            qty_t qty = 0;
            if (ref.on_cancel(c.order_id, &px, &qty)) {
                want.push_back(zrmref::REvent{ReportKind::Canceled, c.order_id, 0, px, qty, 0});
            } else {
                want.push_back(zrmref::REvent{ReportKind::CancelRejected, c.order_id, 0, 0, 0,
                                               kReasonUnknownOrder});
            }
        } else {
            want = ref.on_new(c);
        }
        sink.clear();
        w.shard->process(c, sink);
        const std::size_t n = sink.count();
        if (n > w.buf.size()) {
            return false;
        }
        const std::vector<zrmref::REvent> got = to_ref_events(w.buf.data(), n);
        if (got.size() != want.size()) {
            return false;
        }
        for (std::size_t i = 0; i < got.size(); ++i) {
            if (!same_event(got[i], want[i])) {
                return false;
            }
        }
    }

    // 每产品发两笔大额市价单，把买卖两侧全部扫掉，比对成交总量。
    qty_t kernel_vol = 0;
    qty_t ref_vol = 0;
    order_id_t sweep_id = 1'000'000'000;
    for (symbol_t sym = 1; sym <= 4; ++sym) {
        for (std::uint8_t side = 0; side < 2; ++side) {
            // 买方市价单吃卖盘（总量 = ask）；卖方市价单吃买盘（总量 = bid）。
            const qty_t avail = (side == 0) ? w.refs[sym - 1].total_ask()
                                            : w.refs[sym - 1].total_bid();
            if (avail <= 0) {
                continue;
            }
            OrderRequest c{};
            c.seq      = g.seq++;
            c.op       = static_cast<std::uint8_t>(RequestKind::NewOrder);
            c.order_id = sweep_id++;
            c.symbol   = sym;
            c.side     = side;
            c.type     = static_cast<std::uint8_t>(OrderType::Market);
            c.qty      = avail;
            c.user_id  = 1;

            std::vector<zrmref::REvent> want = w.refs[sym - 1].on_new(c);
            sink.clear();
            w.shard->process(c, sink);
            if (sink.count() > w.buf.size()) {
                zrmtest::report_failure(__FILE__, __LINE__, "sweep: event buffer overflow");
                return false;
            }
            const std::vector<zrmref::REvent> got = to_ref_events(w.buf.data(), sink.count());
            if (got.size() != want.size()) {
                zrmtest::report_failure(__FILE__, __LINE__,
                                        "sweep: event count mismatch on symbol " +
                                            std::to_string(sym));
                return false;
            }
            for (std::size_t i = 0; i < got.size(); ++i) {
                if (!same_event(got[i], want[i])) {
                    zrmtest::report_failure(__FILE__, __LINE__,
                                            "sweep: event mismatch on symbol " +
                                                std::to_string(sym));
                    return false;
                }
                if (got[i].kind == ReportKind::Fill) {
                    kernel_vol += got[i].qty;
                    ref_vol += want[i].qty;
                }
            }
        }
        // 两侧都扫完后簿必须为空。
        if (!w.shard->book(sym)->empty() || !w.refs[sym - 1].snapshot().empty()) {
            zrmtest::report_failure(__FILE__, __LINE__,
                                    "sweep: book not empty on symbol " + std::to_string(sym));
            return false;
        }
    }
    if (kernel_vol != ref_vol) {
        zrmtest::report_failure(__FILE__, __LINE__, "sweep: volume mismatch");
        return false;
    }
    volume_out = kernel_vol;
    return true;
}

}  // namespace

TEST(diff_single_product) {
    std::size_t fills = 0;
    std::size_t rests = 0;
    for (std::uint64_t seed = 1; seed <= 40; ++seed) {
        CHECK(run_seed(seed, 1, 256, 3000, fills, rests));
    }
    CHECK(fills > 0);
    CHECK(rests > 0);
}

TEST(diff_many_products) {
    std::size_t fills = 0;
    std::size_t rests = 0;
    for (std::uint64_t seed = 100; seed < 120; ++seed) {
        CHECK(run_seed(seed, 1000, 128, 4000, fills, rests));
    }
    CHECK(fills > 0);
}

TEST(diff_wide_price_band) {
    std::size_t fills = 0;
    std::size_t rests = 0;
    for (std::uint64_t seed = 200; seed < 210; ++seed) {
        CHECK(run_seed(seed, 8, 4096, 4000, fills, rests));
    }
    CHECK(fills > 0);
}

TEST(diff_sweep_and_volume) {
    qty_t volume = 0;
    for (std::uint64_t seed = 300; seed < 320; ++seed) {
        CHECK(run_seed_with_sweep(seed, 256, 3000, volume));
    }
    CHECK(volume > 0);
}

TEST(replay_is_deterministic) {
    // 同一输入跑两次，事件流必须逐条一致。
    const ShardConfig cfg = make_config(16, 128);
    std::vector<ExecutionReport> a;
    std::vector<ExecutionReport> b;
    for (int pass = 0; pass < 2; ++pass) {
        World w(cfg);
        demo::GenState g;
        g.rng = 424242;
        std::vector<ExecutionReport>& out = (pass == 0) ? a : b;
        for (std::size_t step = 0; step < 5000; ++step) {
            const OrderRequest c = demo::make_command(g, cfg);
            w.sink.clear();
            w.shard->process(c, w.sink);
            const std::size_t n = std::min(w.sink.count(), w.buf.size());
            for (std::size_t i = 0; i < n; ++i) {
                out.push_back(w.buf[i]);
            }
        }
    }
    CHECK_EQ(a.size(), b.size());
    CHECK(a.size() > 1000);
    bool same = (a.size() == b.size());
    for (std::size_t i = 0; same && i < a.size(); ++i) {
        same = a[i].trade_id == b[i].trade_id && a[i].order_id == b[i].order_id &&
               a[i].maker_id == b[i].maker_id && a[i].price == b[i].price &&
               a[i].qty == b[i].qty && a[i].kind == b[i].kind && a[i].reason == b[i].reason;
    }
    CHECK(same);
}

TEST(pool_exhaustion_is_deterministic) {
    // 小池被灌满后继续下单：只能得到 BookFull 拒单，不能崩溃或破坏簿。
    using Tiny = Shard<256, 512>;
    const ShardConfig cfg = make_config(1, 64);
    Tiny shard(cfg);
    std::vector<ExecutionReport> buf(64);
    BufferSink sink(buf.data(), buf.size());

    std::uint64_t accepted = 0;
    std::uint64_t book_full = 0;
    demo::GenState g;
    g.rng = 7;
    order_id_t next_id = 1;
    for (std::size_t step = 0; step < 20000; ++step) {
        // 只发被动挂单：价格在价格带下三分之一，买方，不与簿中订单成交。
        OrderRequest c{};
        c.seq      = g.seq++;
        c.op       = static_cast<std::uint8_t>(RequestKind::NewOrder);
        c.order_id = next_id++;
        c.symbol   = 1;
        c.side     = static_cast<std::uint8_t>(Side::Buy);
        c.type     = static_cast<std::uint8_t>(OrderType::Limit);
        c.price    = cfg.symbols[0].base_price +
                     static_cast<price_t>(step % 20) * cfg.symbols[0].tick_size;
        c.qty      = 1;
        c.user_id  = 1;
        sink.clear();
        shard.process(c, sink);
        for (std::size_t i = 0; i < sink.count(); ++i) {
            if (buf[i].kind == static_cast<std::uint8_t>(ReportKind::Accepted)) {
                ++accepted;
            } else if (buf[i].kind == static_cast<std::uint8_t>(ReportKind::Rejected) &&
                       buf[i].reason == kReasonBookFull) {
                ++book_full;
            }
        }
    }
    // 没有对手单，池占用等于接受数。
    CHECK_EQ(accepted, std::uint64_t{256});
    CHECK_EQ(shard.pool().free_count(), 0u);
    CHECK(book_full > 0);

    // 池满时仍可成交：吃单不需要槽位。扫完后簿空，池恢复。
    OrderRequest sweep{};
    sweep.seq      = g.seq++;
    sweep.op       = static_cast<std::uint8_t>(RequestKind::NewOrder);
    sweep.order_id = next_id++;
    sweep.symbol   = 1;
    sweep.side     = static_cast<std::uint8_t>(Side::Sell);
    sweep.type     = static_cast<std::uint8_t>(OrderType::Market);
    sweep.qty      = 256;
    sweep.user_id  = 1;
    sink.clear();
    shard.process(sweep, sink);
    CHECK_EQ(sink.count(), std::size_t{257});  // 256 笔成交 + 1 条 Accepted
    CHECK(shard.book(1)->empty());
    CHECK_EQ(shard.pool().free_count(), 256u);
}
