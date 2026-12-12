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

struct SymbolConfig {
    symbol_t      id         = 0;
    price_t       base_price = 0;     // 价格带下边界（含）
    price_t       tick_size  = 1;     // 最小价格变动（定点整数）
    std::uint32_t num_ticks  = 1024;  // 价格档数量，内部向上取整到 64 的倍数
    std::uint32_t epoch      = 0;     // 会话/配置版本，参与 trade_id；重启换 epoch 避免撞号
};

struct ShardConfig {
    std::uint32_t             shard_id = 0;
    std::vector<SymbolConfig> symbols;  // 本分片负责的产品
};

// 语义校验：id 唯一且在上限内、tick > 0、价格带不溢出。成功返回 true。
bool validate_config(const ShardConfig& cfg, std::string& err);

// 配置指纹（FNV-1a 64）：写入共享段头，对端据此判断双方配置是否一致。
std::uint64_t config_hash(const ShardConfig& cfg) noexcept;

// 从 JSON 文件读入本分片的产品列表。失败返回 false 并在 err 中给出原因。
//
//   {
//     "shard_id": 0,
//     "symbols": [
//       { "id": 1, "base_price": 1000, "tick_size": 1, "num_ticks": 2048, "epoch": 0 }
//     ]
//   }
//
// shard_id 可省略（默认 0）；tick_size 默认 1；num_ticks 默认 1024；epoch 默认 0。
bool load_config(const std::string& path, ShardConfig& out, std::string& err);

}  // namespace zrm
