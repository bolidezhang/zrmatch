// 核心数据结构与基础类型的单元测试。

#include <cstdint>
#include <string>
#include <vector>

#include "test_framework.hpp"

#include "zrm/cpu.hpp"
#include "zrm/json.hpp"
#include "zrm/messages.hpp"
#include "zrm/order_index.hpp"
#include "zrm/order_pool.hpp"
#include "zrm/price_ladder.hpp"
#include "zrm/types.hpp"

using namespace zrm;

TEST(types_and_messages_layout) {
    CHECK_EQ(sizeof(OrderRequest), std::size_t{64});
    CHECK_EQ(sizeof(ExecutionReport), std::size_t{64});
    CHECK_EQ(sizeof(OrderNode), std::size_t{64});
    CHECK_EQ(sizeof(Level), std::size_t{16});
    CHECK_EQ(alignof(OrderRequest), std::size_t{64});

    CHECK_EQ(make_trade_id(7, 0, 3), (trade_id_t{3, 0, 7}));
    CHECK_EQ(opposite(Side::Buy), Side::Sell);
    CHECK_EQ(opposite(Side::Sell), Side::Buy);
}

// 消息结构体内部零填充：相邻字段的偏移量差恰好等于前一个字段的大小。
// 这比只看 sizeof == 64 更严格——有空洞时偏移量会对不上。
TEST(messages_have_no_internal_padding) {
    // OrderRequest：8B 段 6 个（0..48），4B 段 3 个（48..60），1B 段 4 个（60..64）。
    CHECK_EQ(offsetof(OrderRequest, seq), std::size_t{0});
    CHECK_EQ(offsetof(OrderRequest, order_id), std::size_t{8});
    CHECK_EQ(offsetof(OrderRequest, price), std::size_t{16});
    CHECK_EQ(offsetof(OrderRequest, qty), std::size_t{24});
    CHECK_EQ(offsetof(OrderRequest, ts_in), std::size_t{32});
    CHECK_EQ(offsetof(OrderRequest, reserved), std::size_t{40});
    CHECK_EQ(offsetof(OrderRequest, symbol), std::size_t{48});
    CHECK_EQ(offsetof(OrderRequest, user_id), std::size_t{52});
    CHECK_EQ(offsetof(OrderRequest, client_id), std::size_t{56});
    CHECK_EQ(offsetof(OrderRequest, op), std::size_t{60});
    CHECK_EQ(offsetof(OrderRequest, flags), std::size_t{63});
    CHECK_EQ(offsetof(OrderRequest, flags) + sizeof(OrderRequest::flags),
             sizeof(OrderRequest));

    // ExecutionReport：trade_id 16B + 4 个 8B（16..48）+ 2 个 4B（48..56）
    // + 4 个 1B（56..60）+ 4B reserved（60..64）。
    CHECK_EQ(offsetof(ExecutionReport, trade_id), std::size_t{0});
    CHECK_EQ(offsetof(ExecutionReport, order_id), std::size_t{16});
    CHECK_EQ(offsetof(ExecutionReport, maker_id), std::size_t{24});
    CHECK_EQ(offsetof(ExecutionReport, price), std::size_t{32});
    CHECK_EQ(offsetof(ExecutionReport, qty), std::size_t{40});
    CHECK_EQ(offsetof(ExecutionReport, order_user), std::size_t{48});
    CHECK_EQ(offsetof(ExecutionReport, maker_user), std::size_t{52});
    CHECK_EQ(offsetof(ExecutionReport, reason), std::size_t{56});
    CHECK_EQ(offsetof(ExecutionReport, state), std::size_t{59});
    CHECK_EQ(offsetof(ExecutionReport, ts_in), std::size_t{60});
    CHECK_EQ(offsetof(ExecutionReport, ts_in) + sizeof(ExecutionReport::ts_in),
             sizeof(ExecutionReport));

    // trade_id_t 内部零填充：8 + 4 + 4。
    CHECK_EQ(offsetof(trade_id_t, seq), std::size_t{0});
    CHECK_EQ(offsetof(trade_id_t, epoch), std::size_t{8});
    CHECK_EQ(offsetof(trade_id_t, symbol), std::size_t{12});

    // user_id 是 4 字节，必须与同宽的 4B 字段相邻，不能夹在两个 8B 字段之间。
    CHECK_EQ(offsetof(OrderRequest, user_id) % 4, std::size_t{0});
    CHECK_EQ(offsetof(OrderRequest, symbol), offsetof(OrderRequest, user_id) - 4);
}

// OrderNode 内部零填充：三个 8B（0..24）紧跟五个 4B（24..44）再 type（44）。
// 若 user_id 放在 order_id 之后，price 会被对齐到 16，24..28 之外就出现空洞。
TEST(OrderNode_has_no_internal_padding) {
    CHECK_EQ(offsetof(OrderNode, order_id), std::size_t{0});
    CHECK_EQ(offsetof(OrderNode, price), std::size_t{8});
    CHECK_EQ(offsetof(OrderNode, qty), std::size_t{16});
    CHECK_EQ(offsetof(OrderNode, user_id), std::size_t{24});
    CHECK_EQ(offsetof(OrderNode, prev), std::size_t{28});
    CHECK_EQ(offsetof(OrderNode, next), std::size_t{32});
    CHECK_EQ(offsetof(OrderNode, level), std::size_t{36});
    CHECK_EQ(offsetof(OrderNode, symbol), std::size_t{40});
    CHECK_EQ(offsetof(OrderNode, type), std::size_t{44});
    CHECK_EQ(sizeof(OrderNode), std::size_t{64});
}

// 事件只带 TSC 低 32 位，消费端用当前 TSC 补高位还原。
TEST(tsc_low32_reconstruct) {
    // 同一圈内：高位取自当前计数。
    const std::uint64_t base = 0x0000'1234'5678'0000ull;
    const std::uint32_t low  = 0x9ABC'DEF0u;
    const std::uint64_t now  = base + 0x0000'0001'0000'0000ull;  // 晚于事件
    CHECK_EQ(TscClock::reconstruct(low, now), (now & ~0xFFFFFFFFull) | low);

    // 事件发生在当前计数之前、但跨过了 32 位回绕：应还原到上一圈。
    // 当前计数低 32 位是 0x0000'0100，事件低 32 位是 0xFFFF'FF00（刚回绕前）。
    const std::uint64_t now2 = 0x0000'0005'0000'0100ull;
    const std::uint32_t low2 = 0xFFFF'FF00u;
    const std::uint64_t got  = TscClock::reconstruct(low2, now2);
    CHECK(got < now2);                                  // 一定在过去
    CHECK(now2 - got < TscClock::kReconstructWindow);    // 且在窗口内
    CHECK_EQ(got & 0xFFFFFFFFull, static_cast<std::uint64_t>(low2));

    // 精确等于当前计数：不发生回退。
    CHECK_EQ(TscClock::reconstruct(static_cast<std::uint32_t>(now), now), now);

    // 窗口边界：恰好半圈之内还原为过去，之外不调整。
    const std::uint64_t now3 = 0x0000'0007'0000'0000ull;
    CHECK(TscClock::reconstruct(static_cast<std::uint32_t>(now3 - 1), now3) == now3 - 1);
    CHECK(TscClock::kReconstructWindow == 0x80000000ull);
}

// trade_id：symbol(32) | epoch(32) | per_symbol_seq(64)，用 16B 结构体承载。
TEST(trade_id_layout) {
    CHECK_EQ(sizeof(trade_id_t), std::size_t{16});
    CHECK_EQ(sizeof(trade_id_t::seq), std::size_t{8});
    CHECK_EQ(sizeof(trade_id_t::epoch), std::size_t{4});
    CHECK_EQ(sizeof(trade_id_t::symbol), std::size_t{4});
    CHECK_EQ(kMaxSymbolId, symbol_t{0xFFFFFFFFu});  // 用满 32 位
    CHECK_EQ(kMaxEpoch, std::uint32_t{0xFFFFFFFFu});

    // 三个字段各自独立存放，不共享位段。
    const trade_id_t id = make_trade_id(1234, 7, 5678);
    CHECK_EQ(trade_id_symbol(id), symbol_t{1234});
    CHECK_EQ(trade_id_epoch(id), std::uint32_t{7});
    CHECK_EQ(trade_id_seq(id), seq_t{5678});

    // 最大边界值不互相污染。
    const trade_id_t mx = make_trade_id(kMaxSymbolId, kMaxEpoch,
                                        static_cast<seq_t>(0xFFFFFFFFFFFFFFFFull));
    CHECK_EQ(trade_id_symbol(mx), kMaxSymbolId);
    CHECK_EQ(trade_id_epoch(mx), kMaxEpoch);
    CHECK_EQ(trade_id_seq(mx), static_cast<seq_t>(0xFFFFFFFFFFFFFFFFull));

    // 同一产品同一 epoch 内，序号大者时间晚。
    CHECK(make_trade_id(5, 0, 1) < make_trade_id(5, 0, 2));
    // epoch 递增即时间推进（重启换 epoch 不会与历史撞号）。
    CHECK(make_trade_id(5, 0, 999999) < make_trade_id(5, 1, 1));
    // 字典序先按产品号。
    CHECK(make_trade_id(5, 9, 999) < make_trade_id(6, 0, 1));
    CHECK(make_trade_id(5, 0, 1) == make_trade_id(5, 0, 1));
}

TEST(order_pool_alloc_free) {
    OrderPool<8> pool;
    CHECK_EQ(pool.free_count(), 8u);

    std::vector<slot_t> got;
    for (int i = 0; i < 8; ++i) {
        const slot_t s = pool.alloc();
        CHECK(s != kNoSlot);
        got.push_back(s);
    }
    CHECK_EQ(pool.alloc(), kNoSlot);  // 池满

    // 首次分配应得到槽位 0（逆序压栈）。
    CHECK_EQ(got[0], slot_t{0});

    pool.free(got[3]);
    CHECK_EQ(pool.free_count(), 1u);
    CHECK_EQ(pool.alloc(), got[3]);  // LIFO
}

TEST(order_index_insert_find_erase) {
    OrderIndex<1024> idx;
    CHECK_EQ(idx.find(1), kNoSlot);

    const std::uint64_t n = 400;
    for (std::uint64_t i = 1; i <= n; ++i) {
        CHECK(idx.insert(i * 7919, static_cast<slot_t>(i)));
    }
    CHECK_EQ(idx.count(), static_cast<std::uint32_t>(n));
    for (std::uint64_t i = 1; i <= n; ++i) {
        CHECK_EQ(idx.find(i * 7919), static_cast<slot_t>(i));
    }

    // 交错删除，每 10 个删 1 个，再全部查一遍。
    for (std::uint64_t i = 10; i <= n; i += 10) {
        CHECK(idx.erase(i * 7919));
    }
    for (std::uint64_t i = 1; i <= n; ++i) {
        const slot_t want = (i % 10 == 0) ? kNoSlot : static_cast<slot_t>(i);
        CHECK_EQ(idx.find(i * 7919), want);
    }

    CHECK(!idx.erase(123456789));  // 不存在
    for (std::uint64_t i = 1; i <= n; ++i) {
        if (i % 10 != 0) {
            CHECK(idx.erase(i * 7919));
        }
    }
    CHECK_EQ(idx.count(), 0u);
}

// 强制多步探测链：找出 20 个理想槽位相同的订单号，它们必然落在同一条链上，
// 检验回移删除在长链下不丢元素、不留墓碑。
TEST(order_index_backward_shift_long_chain) {
    // 以 id=1 的理想槽位为目标，收集 20 个落在同一槽位的订单号。
    const std::uint32_t target = OrderIndex<64>::slot_of(1);
    std::vector<order_id_t> keys;
    for (order_id_t id = 1; keys.size() < 20; ++id) {
        if (OrderIndex<64>::slot_of(id) == target) {
            keys.push_back(id);
        }
    }
    CHECK_EQ(keys.size(), std::size_t{20});

    OrderIndex<64> idx;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        CHECK(idx.insert(keys[i], static_cast<slot_t>(i)));
    }
    // 删除链首、链中、链尾。
    const std::size_t gone[3] = {0, 7, 19};
    for (std::size_t k : gone) {
        CHECK(idx.erase(keys[k]));
    }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const bool erased = (i == 0 || i == 7 || i == 19);
        const slot_t want = erased ? kNoSlot : static_cast<slot_t>(i);
        CHECK_EQ(idx.find(keys[i]), want);
    }
    // 删空后再插入，确认没有墓碑残留。
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (i != 0 && i != 7 && i != 19) {
            CHECK(idx.erase(keys[i]));
        }
    }
    CHECK_EQ(idx.count(), 0u);
    CHECK(idx.insert(123456789, 99));
    CHECK_EQ(idx.find(123456789), slot_t{99});
}

TEST(ladder_index_of) {
    OrderPool<16> pool;
    DenseLadder<OrderPool<16>> lad;
    lad.init(1000, 5, 128, Side::Buy);

    CHECK_EQ(lad.index_of(1000), 0);
    CHECK_EQ(lad.index_of(1005), 1);
    CHECK_EQ(lad.index_of(1000 + 5 * 127), 127);
    CHECK_EQ(lad.index_of(999), -1);                 // 低于基准
    CHECK_EQ(lad.index_of(1002), -1);                // 未对齐 tick
    CHECK_EQ(lad.index_of(1000 + 5 * 128), -1);      // 越界
    CHECK_EQ(lad.price_at(3), price_t{1015});
    CHECK_EQ(lad.num_ticks(), 128u);
}

// index_of 用定点倒数乘法代替除法，q 可能偏大 1 再靠余数修正。
// 与"参考实现"（直接用 % 与 /）逐点对拍，覆盖多种 tick 与带内/带外/未对齐的价格。
TEST(ladder_index_of_matches_reference_division) {
    OrderPool<16> pool;
    // tick 取一组有代表性的值：1（免乘法快路径）、2 的幂、质数、接近价格带的大 tick。
    const price_t ticks[] = {1, 2, 3, 5, 7, 10, 100, 1237, 4096, 100003};

    for (price_t tick : ticks) {
        for (std::uint32_t nticks : {std::uint32_t{64}, std::uint32_t{100}, std::uint32_t{128}}) {
            DenseLadder<OrderPool<16>> lad;
            const price_t base = 1000;
            lad.init(base, tick, nticks, Side::Buy);
            const std::uint32_t grid = lad.num_ticks();

            // 参考实现：与改动前的实现逐字相同。
            auto ref = [&](price_t p) -> std::int32_t {
                if (p < base) {
                    return -1;
                }
                const price_t diff = p - base;
                if (diff % tick != 0) {
                    return -1;
                }
                const price_t idx = diff / tick;
                if (idx >= static_cast<price_t>(grid)) {
                    return -1;
                }
                return static_cast<std::int32_t>(idx);
            };

            // 带内每个对齐点：必须等于下标。
            for (std::uint32_t i = 0; i < grid; ++i) {
                CHECK_EQ(lad.index_of(base + static_cast<price_t>(i) * tick),
                         static_cast<std::int32_t>(i));
            }
            // 带内未对齐点：必须拒单。
            if (tick > 1) {
                CHECK_EQ(lad.index_of(base + 1), -1);
                CHECK_EQ(lad.index_of(base + tick - 1), -1);
            }
            // 带外：上沿、下沿、远端。
            CHECK_EQ(lad.index_of(base - 1), -1);
            CHECK_EQ(lad.index_of(base + static_cast<price_t>(grid) * tick), -1);
            CHECK_EQ(lad.index_of(base + static_cast<price_t>(grid + 1) * tick), -1);
            // 整个价格带逐点对拍（含未对齐），两边必须一致。
            for (price_t p = base - 3; p <= base + static_cast<price_t>(grid + 2) * tick; ++p) {
                CHECK_EQ(lad.index_of(p), ref(p));
            }
        }
    }
}

// 定点倒数的精度边界：diff 接近 2^64 时 inv_ 向上取整带来的误差最大。
// 用大 base 构造接近 2^62 的 diff，确认修正分支（r < 0）不会误拒对齐的价格。
TEST(ladder_index_of_near_precision_limit) {
    OrderPool<16> pool;
    const price_t base  = (price_t{1} << 61);
    const price_t tick  = 3;  // ceil(2^64 / 3) 的相对误差最大
    DenseLadder<OrderPool<16>> lad;
    lad.init(base, tick, 64, Side::Buy);

    for (std::uint32_t i = 0; i < lad.num_ticks(); ++i) {
        CHECK_EQ(lad.index_of(base + static_cast<price_t>(i) * tick),
                 static_cast<std::int32_t>(i));
    }
    CHECK_EQ(lad.index_of(base + 1), -1);
    CHECK_EQ(lad.index_of(base + 2), -1);
    CHECK_EQ(lad.index_of(base + static_cast<price_t>(lad.num_ticks()) * tick), -1);
}

TEST(ladder_fifo_and_best) {
    OrderPool<16> pool;
    DenseLadder<OrderPool<16>> lad;
    lad.init(100, 1, 64, Side::Buy);
    CHECK(lad.empty());

    auto put = [&](slot_t s, std::int32_t i, qty_t q) {
        pool.at(s).qty = q;
        lad.append(i, s, q, pool);
    };
    put(0, 10, 5);
    put(1, 10, 7);   // 同档，排在 0 之后
    put(2, 20, 3);
    put(3, 5, 9);

    CHECK_EQ(lad.best_index(), 20);           // 买方：最高价
    CHECK_EQ(lad.best_price(), price_t{120});
    CHECK_EQ(lad.level(10).total, qty_t{12});
    CHECK_EQ(lad.level(10).head, slot_t{0});  // FIFO：先到先成交
    CHECK_EQ(lad.level(10).tail, slot_t{1});
    CHECK_EQ(pool.at(0).next, slot_t{1});
    CHECK_EQ(pool.at(1).prev, slot_t{0});

    // 摘掉档首，档尾仍在。
    lad.unlink(10, 0, pool);
    CHECK_EQ(lad.level(10).head, slot_t{1});
    CHECK_EQ(lad.level(10).tail, slot_t{1});
    CHECK_EQ(lad.level(10).total, qty_t{7});
    CHECK_EQ(pool.at(1).prev, kNoSlot);

    // 摘掉档尾。
    lad.unlink(10, 1, pool);
    CHECK(lad.level(10).head == kNoSlot);
    CHECK_EQ(lad.best_index(), 20);           // 档 10 变空，最优档不变

    // 最优档耗尽 → 重算到次优档。
    lad.unlink(20, 2, pool);
    CHECK_EQ(lad.best_index(), 5);
    lad.unlink(5, 3, pool);
    CHECK(lad.empty());
}

TEST(ladder_ask_side_best) {
    OrderPool<16> pool;
    DenseLadder<OrderPool<16>> lad;
    lad.init(100, 1, 64, Side::Sell);
    auto put = [&](slot_t s, std::int32_t i, qty_t q) {
        pool.at(s).qty = q;
        lad.append(i, s, q, pool);
    };
    put(0, 30, 1);
    put(1, 10, 1);
    put(2, 20, 1);
    CHECK_EQ(lad.best_index(), 10);           // 卖方：最低价
    lad.unlink(10, 1, pool);
    CHECK_EQ(lad.best_index(), 20);
    lad.unlink(20, 2, pool);
    CHECK_EQ(lad.best_index(), 30);
}

TEST(ladder_bitmap_across_words) {
    OrderPool<64> pool;
    DenseLadder<OrderPool<64>> lad;
    lad.init(0, 1, 256, Side::Buy);
    // 在每个 64 位字里各放一档，覆盖跨字扫描。
    const std::int32_t idx[4] = {5, 70, 135, 200};
    for (int k = 0; k < 4; ++k) {
        pool.at(static_cast<slot_t>(k)).qty = 1;
        lad.append(idx[k], static_cast<slot_t>(k), 1, pool);
    }
    CHECK_EQ(lad.best_index(), 200);
    lad.unlink(200, 3, pool);
    CHECK_EQ(lad.best_index(), 135);
    lad.unlink(135, 2, pool);
    CHECK_EQ(lad.best_index(), 70);
    lad.unlink(70, 1, pool);
    CHECK_EQ(lad.best_index(), 5);
    lad.unlink(5, 0, pool);
    CHECK(lad.empty());
}

TEST(json_parse_basics) {
    JsonValue v;
    std::string err;
    CHECK(parse_json(R"({"a":1,"b":"x","c":[1,2,3],"d":true,"e":null})", v, err));
    CHECK(v.is_object());
    CHECK(v.find("a") != nullptr && v.find("a")->is_int());
    CHECK_EQ(v.find("a")->as_int(), std::int64_t{1});
    CHECK(v.find("b") != nullptr && v.find("b")->is_string());
    CHECK_EQ(v.find("b")->as_string(), std::string{"x"});
    CHECK(v.find("c") != nullptr && v.find("c")->is_array());
    CHECK_EQ(v.find("c")->items().size(), std::size_t{3});
    CHECK(v.find("d") != nullptr && v.find("d")->type() == JsonValue::Type::Bool);
    CHECK(v.find("e") != nullptr && v.find("e")->type() == JsonValue::Type::Null);
    CHECK(v.find("missing") == nullptr);
}

TEST(json_parse_negative_int_and_bom) {
    JsonValue v;
    std::string err;
    CHECK(parse_json("\xEF\xBB\xBF" R"({"n":-9007199254740993})", v, err));
    CHECK_EQ(v.find("n")->as_int(), std::int64_t{-9007199254740993});

    CHECK(parse_json("[-0, 0, 9223372036854775807]", v, err));
    CHECK_EQ(v.items().size(), std::size_t{3});
    CHECK_EQ(v.items()[0].as_int(), std::int64_t{0});
    CHECK_EQ(v.items()[2].as_int(), std::int64_t{9223372036854775807LL});
}

TEST(json_parse_rejects_malformed) {
    JsonValue v;
    std::string err;
    CHECK(!parse_json(R"({"a":1,})", v, err));          // 尾随逗号
    CHECK(!parse_json(R"({"a":1 "b":2})", v, err));      // 缺逗号
    CHECK(!parse_json(R"({"a":1,"a":2})", v, err));      // 重复键
    CHECK(!parse_json(R"({"a":1.5})", v, err));          // 浮点数
    CHECK(!parse_json(R"({"a":1e3})", v, err));          // 指数
    CHECK(!parse_json(R"({"a":01})", v, err));           // 前导零
    CHECK(!parse_json(R"({"a":99999999999999999999})", v, err));  // 溢出
    CHECK(!parse_json(R"({"a":1}) trailing", v, err));   // 多余内容
    CHECK(!parse_json(R"({"a":)", v, err));              // 截断
    CHECK(!parse_json(R"({"a":"\x"})", v, err));         // 非法转义
}

// 运行时容量（A1）：OrderPool<> / OrderIndex<> 用构造参数定容量。
TEST(order_pool_runtime_capacity) {
    OrderPool<> pool(16);
    CHECK_EQ(pool.capacity(), 16u);
    CHECK_EQ(pool.free_count(), 16u);
    std::vector<slot_t> got;
    for (int i = 0; i < 16; ++i) {
        const slot_t s = pool.alloc();
        CHECK(s != kNoSlot);
        got.push_back(s);
    }
    CHECK_EQ(got[0], slot_t{0});
    CHECK_EQ(pool.alloc(), kNoSlot);
    pool.free(got[5]);
    CHECK_EQ(pool.alloc(), got[5]);  // LIFO
}

TEST(order_index_runtime_capacity) {
    OrderIndex<> idx(256);
    CHECK_EQ(idx.capacity(), 256u);
    const std::uint64_t n = 100;
    for (std::uint64_t i = 1; i <= n; ++i) {
        CHECK(idx.insert(i * 7919, static_cast<slot_t>(i)));
    }
    for (std::uint64_t i = 1; i <= n; ++i) {
        CHECK_EQ(idx.find(i * 7919), static_cast<slot_t>(i));
    }
    for (std::uint64_t i = 10; i <= n; i += 10) {
        CHECK(idx.erase(i * 7919));
    }
    for (std::uint64_t i = 1; i <= n; ++i) {
        const slot_t want = (i % 10 == 0) ? kNoSlot : static_cast<slot_t>(i);
        CHECK_EQ(idx.find(i * 7919), want);
    }
    CHECK_EQ(idx.count(), static_cast<std::uint32_t>(n - 10));
}

// 热路径缓存指针（View）：OrderPool::View / OrderIndex::View 与容器语义一致。
TEST(pool_view_matches_pool) {
    OrderPool<16> pool;
    auto v = pool.view();
    CHECK_EQ(v.alloc(), slot_t{0});
    CHECK_EQ(pool.free_count(), 15u);
    CHECK_EQ(v.alloc(), slot_t{1});
    v.free(slot_t{0});
    CHECK_EQ(pool.free_count(), 15u);
    CHECK_EQ(pool.alloc(), slot_t{0});  // LIFO：刚归还的槽位先复用
    pool.at(5).qty = 42;
    CHECK_EQ(v.at(5).qty, qty_t{42});
    v.at(5).qty = 7;
    CHECK_EQ(pool.at(5).qty, qty_t{7});
}

TEST(index_view_matches_index) {
    OrderIndex<1024> idx;
    auto v = idx.view();
    CHECK(v.insert(12345, slot_t{7}));
    CHECK_EQ(idx.find(12345), slot_t{7});
    CHECK_EQ(v.find(12345), slot_t{7});
    CHECK_EQ(idx.count(), 1u);
    CHECK(v.erase(12345));
    CHECK_EQ(idx.find(12345), kNoSlot);
    CHECK_EQ(idx.count(), 0u);
    CHECK(v.find(12345) == kNoSlot);
}
