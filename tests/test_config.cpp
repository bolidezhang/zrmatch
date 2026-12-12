// 配置读取与校验测试。

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>

#include "test_framework.hpp"

#include "zrm/config.hpp"

using namespace zrm;

namespace {

// 写一个临时配置文件，返回其路径。
std::string write_temp(const std::string& name, const std::string& body) {
    const std::string path = "zrm_test_" + name + ".json";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << body;
    out.close();
    return path;
}

bool load_fails(const std::string& body, std::string& err) {
    const std::string path = write_temp("bad", body);
    ShardConfig cfg;
    const bool ok = load_config(path, cfg, err);
    std::remove(path.c_str());
    return !ok;
}

}  // namespace

TEST(config_load_basic) {
    const std::string path = write_temp("basic", R"({
        "shard_id": 3,
        "symbols": [
            { "id": 1, "base_price": 1000, "tick_size": 1, "num_ticks": 2048 },
            { "id": 7, "base_price": 2000, "tick_size": 5 }
        ]
    })");
    ShardConfig cfg;
    std::string err;
    CHECK(load_config(path, cfg, err));
    std::remove(path.c_str());

    CHECK_EQ(cfg.shard_id, std::uint32_t{3});
    CHECK_EQ(cfg.symbols.size(), std::size_t{2});
    CHECK_EQ(cfg.symbols[0].id, symbol_t{1});
    CHECK_EQ(cfg.symbols[0].base_price, price_t{1000});
    CHECK_EQ(cfg.symbols[0].tick_size, price_t{1});
    CHECK_EQ(cfg.symbols[0].num_ticks, std::uint32_t{2048});
    CHECK_EQ(cfg.symbols[1].id, symbol_t{7});
    CHECK_EQ(cfg.symbols[1].tick_size, price_t{5});
    CHECK_EQ(cfg.symbols[1].num_ticks, std::uint32_t{1024});  // 默认值
}

TEST(config_load_defaults) {
    const std::string path = write_temp("defaults", R"({"symbols":[{"id":0,"base_price":0}]})");
    ShardConfig cfg;
    std::string err;
    CHECK(load_config(path, cfg, err));
    std::remove(path.c_str());
    CHECK_EQ(cfg.shard_id, std::uint32_t{0});
    CHECK_EQ(cfg.symbols.size(), std::size_t{1});
    CHECK_EQ(cfg.symbols[0].tick_size, price_t{1});
    CHECK_EQ(cfg.symbols[0].num_ticks, std::uint32_t{1024});
}

TEST(config_load_1000_symbols) {
    std::string body = R"({"shard_id":0,"symbols":[)";
    for (std::uint32_t i = 0; i < 1000; ++i) {
        if (i != 0) {
            body += ",";
        }
        body += "{\"id\":" + std::to_string(i) + ",\"base_price\":10000,\"tick_size\":1,\"num_ticks\":512}";
    }
    body += "]}";
    const std::string path = write_temp("k1000", body);
    ShardConfig cfg;
    std::string err;
    CHECK(load_config(path, cfg, err));
    std::remove(path.c_str());
    CHECK_EQ(cfg.symbols.size(), std::size_t{1000});
    CHECK_EQ(cfg.symbols[999].id, symbol_t{999});
}

TEST(config_rejects_malformed) {
    std::string err;
    CHECK(load_fails(R"({"symbols":[]})", err));                       // 空列表
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1},{"id":1,"base_price":2}]})", err));  // 重复 id
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"tick_size":0}]})", err));           // tick <= 0
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"num_ticks":0}]})", err));            // num_ticks = 0
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":-1}]})", err));                         // 基准价为负
    CHECK(load_fails(R"({"symbols":[{"id":1}]})", err));                                         // 缺 base_price
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"typo":1}]})", err));                 // 未知键
    CHECK(load_fails(R"({"symbls":[]})", err));                                                  // 未知顶层键
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1.5}]})", err));                        // 浮点数
    // id 用满 32 位，4294967296（2^32）才超上限。
    CHECK(load_fails(R"({"symbols":[{"id":4294967296,"base_price":1}]})", err));
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"epoch":4294967296}]})", err));       // epoch 超上限
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"epoch":-1}]})", err));               // epoch 为负
    CHECK(load_fails(R"({"shard_id":-1,"symbols":[{"id":1,"base_price":1}]})", err));            // shard_id 为负
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"num_ticks":99999999}]})", err));     // 档数超上限
}

TEST(config_price_band_overflow) {
    std::string err;
    // (2^20 - 1) × (2^62) 溢出 int64。
    CHECK(load_fails(R"({"symbols":[{"id":1,"base_price":1,"tick_size":4611686018427387904,"num_ticks":1048576}]})", err));
}

TEST(config_missing_file) {
    ShardConfig cfg;
    std::string err;
    CHECK(!load_config("definitely_not_here_12345.json", cfg, err));
    CHECK(!err.empty());
}

TEST(config_hash_differs) {
    ShardConfig a;
    ShardConfig b;
    SymbolConfig s;
    s.id = 1;
    s.base_price = 100;
    s.tick_size = 1;
    s.num_ticks = 64;
    a.symbols.push_back(s);
    b.symbols.push_back(s);
    CHECK_EQ(config_hash(a), config_hash(b));

    b.symbols[0].tick_size = 2;
    CHECK(config_hash(a) != config_hash(b));

    b.symbols[0].tick_size = 1;
    b.shard_id = 1;
    CHECK(config_hash(a) != config_hash(b));

    // 顺序不同也要不同（路由与簿的顺序相关）。
    ShardConfig c;
    SymbolConfig s2 = s;
    s2.id = 2;
    c.symbols.push_back(s);
    c.symbols.push_back(s2);
    ShardConfig d;
    d.symbols.push_back(s2);
    d.symbols.push_back(s);
    CHECK(config_hash(c) != config_hash(d));
}
