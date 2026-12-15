// 共享内存段与跨进程端到端测试。

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "test_framework.hpp"

#include "zrm/config.hpp"
#include "zrm/messages.hpp"
#include "zrm/process.hpp"
#include "zrm/segment.hpp"
#include "zrm/service.hpp"
#include "zrm/shm.hpp"
#include "zrm/types.hpp"

using namespace zrm;

namespace {

ShardConfig make_cfg() {
    ShardConfig cfg;
    cfg.shard_id = 0;
    for (symbol_t id = 1; id <= 3; ++id) {
        SymbolConfig s;
        s.id         = id;
        s.base_price = 1000 * static_cast<price_t>(id);
        s.tick_size  = 1;
        s.num_ticks  = 256;
        cfg.symbols.push_back(s);
    }
    return cfg;
}

std::string config_text(const ShardConfig& cfg) {
    std::string t = "{\"shard_id\":" + std::to_string(cfg.shard_id) + ",\"symbols\":[";
    for (std::size_t i = 0; i < cfg.symbols.size(); ++i) {
        const SymbolConfig& s = cfg.symbols[i];
        if (i != 0) {
            t += ",";
        }
        t += "{\"id\":" + std::to_string(s.id) +
             ",\"base_price\":" + std::to_string(s.base_price) +
             ",\"tick_size\":" + std::to_string(s.tick_size) +
             ",\"num_ticks\":" + std::to_string(s.num_ticks) + "}";
    }
    t += "]}";
    return t;
}

std::string write_config(const std::string& name, const ShardConfig& cfg) {
    const std::string path = "zrm_test_" + name + ".json";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << config_text(cfg);
    out.close();
    return path;
}

}  // namespace

TEST(shm_names_and_validation) {
    CHECK(shm::valid_instance("default"));
    CHECK(shm::valid_instance("a-b_C9"));
    CHECK(!shm::valid_instance(""));
    CHECK(!shm::valid_instance("has/slash"));
    CHECK(!shm::valid_instance("has space"));
    CHECK(!shm::valid_instance(std::string(49, 'a')));
    const std::string n = shm::segment_name("prod", 2);
    CHECK(n.find("zrm_prod_shard2") != std::string::npos);
}

TEST(segment_create_attach_and_ring_relocatable) {
    const std::string instance = "zrm_unit";
    const ShardConfig cfg = make_cfg();
    const std::string seg = shm::segment_name(instance, cfg.shard_id);
    shm::destroy(seg);

    Segment a;
    std::string err;
    CHECK(a.create(instance, cfg, err));
    Segment b;
    CHECK(b.attach(instance, cfg, err));

    // 两次映射落在不同虚拟地址；环靠偏移量定位，不含指针。
    CHECK(a.match_in().capacity() == kMatchInCap);
    CHECK(&a.match_in() != &b.match_in());
    CHECK(&a.match_out() != &b.match_out());
    CHECK_EQ(a.header().magic.load(), kSegmentMagic);
    CHECK_EQ(b.header().config_hash, config_hash(cfg));
    CHECK_EQ(b.header().segment_bytes, Segment::kSegmentBytes);

    // match_in：a 生产，b 消费（跨映射）。
    OrderRequest c{};
    c.op       = static_cast<std::uint8_t>(RequestKind::NewOrder);
    c.order_id = 1;
    c.symbol   = 2;
    c.price    = 2000;
    c.qty      = 5;
    CHECK(a.match_in().try_push_value(c));
    const OrderRequest* got = b.match_in().front();
    CHECK(got != nullptr);
    if (got != nullptr) {
        CHECK_EQ(got->order_id, order_id_t{1});
        CHECK_EQ(got->symbol, symbol_t{2});
        CHECK_EQ(got->qty, qty_t{5});
    }
    b.match_in().pop();

    // match_out：b 生产，a 消费。
    ExecutionReport e{};
    e.order_id = 7;
    e.kind     = static_cast<std::uint8_t>(ReportKind::Fill);
    CHECK(b.match_out().try_push_value(e));
    ExecutionReport* ev = a.match_out().front();
    CHECK(ev != nullptr);
    if (ev != nullptr) {
        CHECK_EQ(ev->order_id, order_id_t{7});
    }
    a.match_out().pop();

    b.close();
    a.close();
    shm::destroy(seg);
}

TEST(segment_rejects_second_create) {
    const std::string instance = "zrm_unit2";
    const ShardConfig cfg = make_cfg();
    shm::destroy(shm::segment_name(instance, cfg.shard_id));

    Segment a;
    std::string err;
    CHECK(a.create(instance, cfg, err));
    Segment b;
    CHECK(!b.create(instance, cfg, err));
    CHECK(!err.empty());
    a.close();
    shm::destroy(shm::segment_name(instance, cfg.shard_id));
}

TEST(segment_rejects_config_mismatch) {
    const std::string instance = "zrm_unit3";
    const ShardConfig cfg = make_cfg();
    shm::destroy(shm::segment_name(instance, cfg.shard_id));

    Segment a;
    std::string err;
    CHECK(a.create(instance, cfg, err));

    ShardConfig other = cfg;
    other.symbols[0].tick_size += 1;
    Segment b;
    CHECK(!b.attach(instance, other, err));
    CHECK(!err.empty());

    ShardConfig wrong_shard = cfg;
    wrong_shard.shard_id = 9;
    Segment c;
    CHECK(!c.attach(instance, wrong_shard, err));  // 段名不同：找不到

    a.close();
    shm::destroy(shm::segment_name(instance, cfg.shard_id));
}

TEST(segment_rejects_missing) {
    const ShardConfig cfg = make_cfg();
    Segment s;
    std::string err;
    CHECK(!s.attach("zrm_not_there", cfg, err));
    CHECK(!err.empty());
}

// 三个独立进程：matcher（撮合）、sequencer（写 match_in）、distributor（读 match_out）。
TEST(e2e_three_processes) {
    const std::string instance = "zrm_e2e";
    const ShardConfig cfg = make_cfg();
    const std::string cfg_path = write_config("e2e", cfg);
    const std::string dump_path = "zrm_test_e2e_events.csv";
    const std::string seg = shm::segment_name(instance, cfg.shard_id);
    shm::destroy(seg);
    std::remove(dump_path.c_str());

    proc::Child m;
    proc::Child p;
    proc::Child g;
    std::string err;
    const bool s1 = proc::spawn_self({"--child", "matcher", cfg_path, instance}, m, err);
    CHECK(s1);

    // 本进程持有一个句柄，保证 Windows 上子进程全部退出后段仍然存在
    // （命名内核对象在最后一个句柄关闭时消失），以便最后读取控制块。
    shm::Mapping hold;
    bool held = false;
    for (int i = 0; i < 500 && !held; ++i) {
        held = shm::open(seg, Segment::kSegmentBytes, hold, err);
        if (!held) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    CHECK(held);

    const bool s2 = s1 && proc::spawn_self({"--child", "distributor", cfg_path, instance, dump_path},
                                           p, err);
    CHECK(s2);
    const bool s3 = s2 && proc::spawn_self({"--child", "sequencer", cfg_path, instance}, g, err);
    CHECK(s3);

    int grc = -1;
    int prc = -1;
    int mrc = -1;
    if (s3) {
        grc = proc::wait(g, 60000);
        prc = proc::wait(p, 60000);
        mrc = proc::wait(m, 60000);
    }
    if (!s3 || grc != 0 || prc != 0 || mrc != 0) {
        proc::kill(g);
        proc::kill(p);
        proc::kill(m);
    }
    CHECK_EQ(grc, 0);
    CHECK_EQ(prc, 0);
    CHECK_EQ(mrc, 0);

    Segment s;
    CHECK(s.attach(instance, cfg, err));
    const SegmentControl& ctl = s.control();
    CHECK_EQ(ctl.state.load(), std::uint32_t{kStateStopped});
    CHECK_EQ(ctl.commands.load(), std::uint64_t{20000});
    CHECK(ctl.events.load() > 0);
    CHECK(ctl.fills.load() > 0);
    CHECK_EQ(ctl.dropped.load(), std::uint64_t{0});
    const std::uint64_t events = ctl.events.load();

    // 发布端写出的事件行数 = 事件数 + 1 行表头。
    std::uint64_t lines = 0;
    {
        std::ifstream in(dump_path);
        std::string line;
        while (std::getline(in, line)) {
            ++lines;
        }
    }
    CHECK_EQ(lines, events + 1);

    s.close();
    shm::close(hold);
    shm::destroy(seg);
    std::remove(cfg_path.c_str());
    std::remove(dump_path.c_str());
}
