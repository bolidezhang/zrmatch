#pragma once

// 本分片的配置：产品列表及其价格带。

#include <cstdint>
#include <string>
#include <vector>

#include "zrm/types.hpp"

namespace zrm {

// kMaxSymbolId / kMaxEpoch 定义在 types.hpp（trade_id 的位宽依据）。
inline constexpr std::uint32_t kMaxTicks = 1u << 20;       // 单产品价格档数上限
inline constexpr std::uint64_t kMaxTotalTicks = 1ull << 24;  // 全分片价格档总数上限（约 512MB 档位内存）

// 单分片默认容量（配置里 order_pool_capacity / index_capacity 为 0 时采用）。
// 池 262144 × 64B = 16 MiB，索引 524288 × 16B = 8 MiB。
inline constexpr std::uint32_t kOrdersPerShard = 1u << 18;
inline constexpr std::uint32_t kIndexPerShard  = 1u << 19;

// 容量上限保护：防止配置写错导致一次性分配几十 GB。
// 池 2^24 × 64B = 1 GiB，索引 2^25 × 16B = 512 MiB。
inline constexpr std::uint32_t kMaxOrderPoolCapacity = 1u << 24;
inline constexpr std::uint32_t kMaxIndexCapacity     = 1u << 25;

struct SymbolConfig {
    symbol_t      id         = 0;
    price_t       base_price = 0;     // 价格带下边界（含）
    price_t       tick_size  = 1;     // 最小价格变动（定点整数）
    std::uint32_t num_ticks  = 1024;  // 价格档数量，内部向上取整到 64 的倍数
    std::uint32_t epoch      = 0;     // 会话/配置版本，参与 trade_id；重启换 epoch 避免撞号
};

struct ShardConfig {
    std::uint32_t             shard_id = 0;
    // 订单池 / 订单号索引容量；0 表示用默认值 kOrdersPerShard / kIndexPerShard。
    // 非 0 时必须是 2 的幂，且 index_capacity >= 2 * order_pool_capacity。
    std::uint32_t             order_pool_capacity = 0;
    std::uint32_t             index_capacity      = 0;
    std::vector<SymbolConfig> symbols;  // 本分片负责的产品
};

// 解析后的有效容量（0 回退默认值）。
inline constexpr std::uint32_t effective_order_capacity(const ShardConfig& cfg) noexcept {
    return cfg.order_pool_capacity != 0 ? cfg.order_pool_capacity : kOrdersPerShard;
}
inline constexpr std::uint32_t effective_index_capacity(const ShardConfig& cfg) noexcept {
    return cfg.index_capacity != 0 ? cfg.index_capacity : kIndexPerShard;
}

// 集群配置的一个分片条目：该分片的产品列表 + 它的 matcher 进程绑定的核。
struct ShardEntry {
    ShardConfig cfg;
    int         cpu = -1;  // 该分片 matcher 的绑定核；-1 由 OS 调度
};

// 集群配置：一份文件描述多个分片（每个分片是一个独立的 matcher 进程，
// 共享段名为 zrm_<instance>_shard<shard_id>）。
struct ClusterConfig {
    std::string             instance = "default";  // 共享段名的实例后缀
    std::vector<ShardEntry> shards;
};

// 语义校验：id 唯一且在上限内、tick > 0、价格带不溢出。成功返回 true。
bool validate_config(const ShardConfig& cfg, std::string& err);

// 集群级校验：shard_id 唯一、各分片内部合法（validate_config）、
// 产品号全局唯一、各分片的 [min_id, max_id] 区间互不重叠。成功返回 true。
bool validate_cluster(const ClusterConfig& cluster, std::string& err);

// 配置指纹（FNV-1a 64）：写入共享段头，对端据此判断双方配置是否一致。
std::uint64_t config_hash(const ShardConfig& cfg) noexcept;

// 从 JSON 文件读入本分片的产品列表。失败返回 false 并在 err 中给出原因。
//
//   {
//     "shard_id": 0,
//     "order_pool_capacity": 32768,
//     "index_capacity": 65536,
//     "symbols": [
//       { "id": 1, "base_price": 1000, "tick_size": 1, "num_ticks": 2048, "epoch": 0 }
//     ]
//   }
//
// shard_id 可省略（默认 0）；order_pool_capacity / index_capacity 可省略（默认 0 =
// 用 kOrdersPerShard / kIndexPerShard）；tick_size 默认 1；num_ticks 默认 1024；epoch 默认 0。
bool load_config(const std::string& path, ShardConfig& out, std::string& err);

// 读集群配置。文件格式：
//
//   {
//     "instance": "prod",
//     "shards": [
//       { "shard_id": 0, "cpu": 12, "order_pool_capacity": 32768, "index_capacity": 65536,
//         "symbols": [ ... ] },
//       { "shard_id": 1, "cpu": 14, "symbols": [ ... ] }
//     ]
//   }
//
// instance 可省略（默认 "default"）；cpu 可省略（默认 -1，不绑核）。
// 各分片的 symbols 格式与单分片配置相同；容量字段同样可省略。
bool load_cluster_config(const std::string& path, ClusterConfig& out, std::string& err);

// 判断配置文件是单分片（有 "symbols"）还是集群（有 "shards"）。读文件失败返回 false。
bool config_is_cluster(const std::string& path, bool& is_cluster, std::string& err);

// 从集群配置里取某个分片的 ShardConfig。找不到返回 false。
bool shard_config_of(const ClusterConfig& cluster, std::uint32_t shard_id, ShardConfig& out,
                     std::string& err);

}  // namespace zrm
