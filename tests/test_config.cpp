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

// ---- 集群配置（多分片）----

TEST(cluster_load_basic) {
    const std::string path = write_temp("cluster", R"({
        "instance": "prod",
        "shards": [
            { "shard_id": 0, "cpu": 12, "symbols": [
                { "id": 0, "base_price": 10000, "tick_size": 1, "num_ticks": 2048 },
                { "id": 1, "base_price": 10000, "tick_size": 1, "num_ticks": 2048 } ] },
            { "shard_id": 1, "cpu": 14, "symbols": [
                { "id": 2, "base_price": 20000, "tick_size": 5, "num_ticks": 512 } ] }
        ]
    })");
    ClusterConfig c;
    std::string err;
    CHECK(load_cluster_config(path, c, err));
    CHECK_EQ(c.instance, std::string{"prod"});
    CHECK_EQ(c.shards.size(), std::size_t{2});
    CHECK_EQ(c.shards[0].cfg.shard_id, 0u);
    CHECK_EQ(c.shards[0].cpu, 12);
    CHECK_EQ(c.shards[0].cfg.symbols.size(), std::size_t{2});
    CHECK_EQ(c.shards[1].cfg.shard_id, 1u);
    CHECK_EQ(c.shards[1].cpu, 14);
    CHECK_EQ(c.shards[1].cfg.symbols.size(), std::size_t{1});

    // 按 shard_id 取单个分片配置。
    ShardConfig s1;
    CHECK(shard_config_of(c, 1, s1, err));
    CHECK_EQ(s1.shard_id, 1u);
    CHECK_EQ(s1.symbols[0].id, 2u);
    CHECK_EQ(s1.symbols[0].base_price, price_t{20000});
    CHECK(!shard_config_of(c, 9, s1, err));

    // 默认值：instance 可省略、cpu 可省略。
    const std::string p2 = write_temp("cluster_def", R"({
        "shards": [ { "shard_id": 0, "symbols": [
            { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] } ]
    })");
    ClusterConfig c2;
    CHECK(load_cluster_config(p2, c2, err));
    CHECK_EQ(c2.instance, std::string{"default"});
    CHECK_EQ(c2.shards[0].cpu, -1);
    std::remove(path.c_str());
    std::remove(p2.c_str());
}

TEST(cluster_rejects_overlapping_ranges) {
    std::string err;
    // 分片 0: [0, 5]，分片 1: [5, 9] —— 产品号 5 重复且区间重叠。
    const std::string path = write_temp("cluster_overlap", R"({
        "shards": [
            { "shard_id": 0, "symbols": [
                { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 },
                { "id": 5, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] },
            { "shard_id": 1, "symbols": [
                { "id": 5, "base_price": 100, "tick_size": 1, "num_ticks": 64 },
                { "id": 9, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] }
        ]
    })");
    ClusterConfig c;
    CHECK(!load_cluster_config(path, c, err));
    CHECK(err.find("more than one shard") != std::string::npos ||
          err.find("overlaps") != std::string::npos);

    // 区间重叠但产品号不重复：分片 0 有 1、3；分片 1 有 2、4 —— 区间 [1,3] 与 [2,4] 重叠。
    const std::string path2 = write_temp("cluster_overlap2", R"({
        "shards": [
            { "shard_id": 0, "symbols": [
                { "id": 1, "base_price": 100, "tick_size": 1, "num_ticks": 64 },
                { "id": 3, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] },
            { "shard_id": 1, "symbols": [
                { "id": 2, "base_price": 100, "tick_size": 1, "num_ticks": 64 },
                { "id": 4, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] }
        ]
    })");
    ClusterConfig c2;
    CHECK(!load_cluster_config(path2, c2, err));
    CHECK(err.find("overlaps") != std::string::npos);
    std::remove(path.c_str());
    std::remove(path2.c_str());
}

TEST(cluster_rejects_duplicate_shard_and_bad_shapes) {
    std::string err;
    const std::string dup = write_temp("cluster_dup", R"({
        "shards": [
            { "shard_id": 0, "symbols": [
                { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] },
            { "shard_id": 0, "symbols": [
                { "id": 1, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] }
        ]
    })");
    ClusterConfig c;
    CHECK(!load_cluster_config(dup, c, err));
    CHECK(err.find("duplicate shard_id") != std::string::npos);

    // 空 shards。
    const std::string empty = write_temp("cluster_empty", R"({"shards":[]})");
    CHECK(!load_cluster_config(empty, c, err));

    // 同时有 shards 与 symbols：config_is_cluster 拒绝。
    const std::string both = write_temp("cluster_both", R"({
        "shards": [ { "shard_id": 0, "symbols": [
            { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] } ],
        "symbols": []
    })");
    bool is_cluster = false;
    CHECK(!config_is_cluster(both, is_cluster, err));
    std::remove(dup.c_str());
    std::remove(empty.c_str());
    std::remove(both.c_str());
}

TEST(config_is_cluster_detects_kind) {
    std::string err;
    bool is_cluster = false;
    const std::string single = write_temp("single_kind", R"({
        "shard_id": 0,
        "symbols": [ { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ]
    })");
    CHECK(config_is_cluster(single, is_cluster, err));
    CHECK(!is_cluster);
    const std::string multi = write_temp("multi_kind", R"({
        "shards": [ { "shard_id": 0, "symbols": [
            { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] } ]
    })");
    CHECK(config_is_cluster(multi, is_cluster, err));
    CHECK(is_cluster);
    std::remove(single.c_str());
    std::remove(multi.c_str());
}

// ---- 容量可配置（A1）----

TEST(config_capacity_fields_parsed) {
    const std::string path = write_temp("cap_ok", R"({
        "shard_id": 0,
        "order_pool_capacity": 32768,
        "index_capacity": 65536,
        "symbols": [ { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ]
    })");
    ShardConfig cfg;
    std::string err;
    CHECK(load_config(path, cfg, err));
    std::remove(path.c_str());
    CHECK_EQ(cfg.order_pool_capacity, std::uint32_t{32768});
    CHECK_EQ(cfg.index_capacity, std::uint32_t{65536});
    CHECK_EQ(effective_order_capacity(cfg), std::uint32_t{32768});
    CHECK_EQ(effective_index_capacity(cfg), std::uint32_t{65536});
}

TEST(config_capacity_defaults_when_omitted) {
    const std::string path = write_temp("cap_default", R"({
        "shard_id": 0,
        "symbols": [ { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ]
    })");
    ShardConfig cfg;
    std::string err;
    CHECK(load_config(path, cfg, err));
    std::remove(path.c_str());
    CHECK_EQ(cfg.order_pool_capacity, std::uint32_t{0});
    CHECK_EQ(cfg.index_capacity, std::uint32_t{0});
    CHECK_EQ(effective_order_capacity(cfg), kOrdersPerShard);
    CHECK_EQ(effective_index_capacity(cfg), kIndexPerShard);
}

TEST(config_capacity_rejects_invalid) {
    auto rejects = [](const char* caps) {
        const std::string body = std::string(R"({"shard_id":0,)") + caps +
                                 R"(,"symbols":[{"id":0,"base_price":100,"tick_size":1,"num_ticks":64}]})";
        const std::string path = write_temp("cap_bad", body);
        ShardConfig cfg;
        std::string err;
        const bool ok = load_config(path, cfg, err);
        std::remove(path.c_str());
        return !ok;
    };
    CHECK(rejects(R"("order_pool_capacity":30000,"index_capacity":65536)"));  // 非 2 的幂
    CHECK(rejects(R"("order_pool_capacity":32768,"index_capacity":32768)"));  // index < 2*orders
    CHECK(!rejects(R"("order_pool_capacity":32768)"));                        // 只设 orders：默认 index 2^19 够用
    CHECK(rejects(R"("index_capacity":65536)"));                              // 只设 index：默认 orders 2^18 不满足
    CHECK(!rejects(R"("order_pool_capacity":0,"index_capacity":0)"));         // 0 合法（默认）
}

TEST(config_hash_includes_capacity) {
    ShardConfig a;
    SymbolConfig s;
    s.id = 1;
    s.base_price = 100;
    s.tick_size = 1;
    s.num_ticks = 64;
    a.symbols.push_back(s);

    ShardConfig b = a;
    b.order_pool_capacity = 32768;
    b.index_capacity = 65536;
    CHECK(config_hash(a) != config_hash(b));

    // 显式写默认值 == 省略（有效值相同）。
    ShardConfig c = a;
    c.order_pool_capacity = kOrdersPerShard;
    c.index_capacity = kIndexPerShard;
    CHECK_EQ(config_hash(a), config_hash(c));

    // 显式容量 32768 与显式默认值不同。
    ShardConfig d = b;
    d.order_pool_capacity = kOrdersPerShard;
    d.index_capacity = kIndexPerShard;
    CHECK(config_hash(b) != config_hash(d));
}

TEST(cluster_capacity_fields_parsed) {
    const std::string path = write_temp("cluster_cap", R"({
        "instance": "cap",
        "shards": [
            { "shard_id": 0, "cpu": 12, "order_pool_capacity": 16384, "index_capacity": 32768,
              "symbols": [ { "id": 0, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] },
            { "shard_id": 1, "symbols": [ { "id": 1, "base_price": 100, "tick_size": 1, "num_ticks": 64 } ] }
        ]
    })");
    ClusterConfig c;
    std::string err;
    CHECK(load_cluster_config(path, c, err));
    std::remove(path.c_str());
    CHECK_EQ(c.shards.size(), std::size_t{2});
    CHECK_EQ(c.shards[0].cfg.order_pool_capacity, std::uint32_t{16384});
    CHECK_EQ(c.shards[0].cfg.index_capacity, std::uint32_t{32768});
    CHECK_EQ(effective_order_capacity(c.shards[0].cfg), std::uint32_t{16384});
    CHECK_EQ(c.shards[1].cfg.order_pool_capacity, std::uint32_t{0});
    CHECK_EQ(effective_order_capacity(c.shards[1].cfg), kOrdersPerShard);
}
