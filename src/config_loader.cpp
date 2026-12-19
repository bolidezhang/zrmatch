// 配置读取与校验。冷路径（启动时执行一次）。

#include "zrm/config.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "zrm/json.hpp"
#include "zrm/shm.hpp"

namespace zrm {
namespace {

bool read_int(const JsonValue& obj, const char* key, std::int64_t& out, std::string& err) {
    const JsonValue* v = obj.find(key);
    if (v == nullptr || !v->is_int()) {
        err = std::string("'") + key + "' must be an integer";
        return false;
    }
    out = v->as_int();
    return true;
}

// 未知键视为错误：配置里的笔误（如 tick_sze）不应被悄悄忽略。
bool check_keys(const JsonValue& obj, std::initializer_list<const char*> allowed,
                const std::string& where, std::string& err) {
    for (const auto& m : obj.members()) {
        bool ok = false;
        for (const char* a : allowed) {
            if (m.first == a) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            err = where + ": unknown key '" + m.first + "'";
            return false;
        }
    }
    return true;
}

bool in_range(std::int64_t v, std::int64_t lo, std::int64_t hi) {
    return v >= lo && v <= hi;
}

// 容量字段校验：0（默认）或 2 的幂、在上限内；有效值须满足 index >= 2 * orders。
bool validate_capacities(const ShardConfig& cfg, std::string& err) {
    const std::uint32_t oc = cfg.order_pool_capacity;
    const std::uint32_t ic = cfg.index_capacity;
    if (oc != 0) {
        if ((oc & (oc - 1)) != 0) {
            err = "order_pool_capacity must be a power of 2";
            return false;
        }
        if (oc > kMaxOrderPoolCapacity) {
            err = "order_pool_capacity exceeds kMaxOrderPoolCapacity";
            return false;
        }
    }
    if (ic != 0) {
        if (ic < 2 || (ic & (ic - 1)) != 0) {
            err = "index_capacity must be a power of 2 >= 2";
            return false;
        }
        if (ic > kMaxIndexCapacity) {
            err = "index_capacity exceeds kMaxIndexCapacity";
            return false;
        }
    }
    // 交叉约束：有效值须满足 index >= 2 * orders（负载因子 <= 0.5）。
    // 只设了其中一个时，另一个取默认值后可能不满足，这里统一拒绝。
    if (effective_index_capacity(cfg) < 2u * effective_order_capacity(cfg)) {
        err = "index_capacity must be >= 2 * order_pool_capacity";
        return false;
    }
    return true;
}

// 解析可选的 order_pool_capacity / index_capacity 字段。
bool parse_capacities(const JsonValue& obj, ShardConfig& cfg, const std::string& where,
                      std::string& err) {
    if (obj.find("order_pool_capacity") != nullptr) {
        std::int64_t v = 0;
        if (!read_int(obj, "order_pool_capacity", v, err)) {
            err = where + ": " + err;
            return false;
        }
        if (!in_range(v, 0, kMaxOrderPoolCapacity)) {
            err = where + ": 'order_pool_capacity' out of range";
            return false;
        }
        cfg.order_pool_capacity = static_cast<std::uint32_t>(v);
    }
    if (obj.find("index_capacity") != nullptr) {
        std::int64_t v = 0;
        if (!read_int(obj, "index_capacity", v, err)) {
            err = where + ": " + err;
            return false;
        }
        if (!in_range(v, 0, kMaxIndexCapacity)) {
            err = where + ": 'index_capacity' out of range";
            return false;
        }
        cfg.index_capacity = static_cast<std::uint32_t>(v);
    }
    return true;
}

// 解析一个 symbols 数组（单分片与集群的分片条目共用）。失败返回 false。
bool parse_symbols(const JsonValue& syms, const std::string& path, std::vector<SymbolConfig>& out,
                   std::string& err) {
    if (!syms.is_array()) {
        err = path + ": 'symbols' must be an array";
        return false;
    }
    for (const JsonValue& item : syms.items()) {
        const std::string where = path + ": symbols[" + std::to_string(out.size()) + "]";
        if (!item.is_object()) {
            err = where + " must be an object";
            return false;
        }
        if (!check_keys(item, {"id", "base_price", "tick_size", "num_ticks", "epoch"}, where,
                        err)) {
            return false;
        }
        std::int64_t id = 0;
        std::int64_t base = 0;
        if (!read_int(item, "id", id, err) || !read_int(item, "base_price", base, err)) {
            err = where + ": " + err;
            return false;
        }
        std::int64_t tick = 1;
        if (item.find("tick_size") != nullptr && !read_int(item, "tick_size", tick, err)) {
            err = where + ": " + err;
            return false;
        }
        std::int64_t nticks = 1024;
        if (item.find("num_ticks") != nullptr && !read_int(item, "num_ticks", nticks, err)) {
            err = where + ": " + err;
            return false;
        }
        std::int64_t epoch = 0;
        if (item.find("epoch") != nullptr && !read_int(item, "epoch", epoch, err)) {
            err = where + ": " + err;
            return false;
        }
        if (!in_range(epoch, 0, kMaxEpoch)) {
            err = where + ": 'epoch' out of range";
            return false;
        }
        if (!in_range(id, 0, kMaxSymbolId)) {
            err = where + ": 'id' out of range";
            return false;
        }
        if (!in_range(tick, 1, std::numeric_limits<price_t>::max())) {
            err = where + ": 'tick_size' out of range";
            return false;
        }
        if (!in_range(nticks, 1, kMaxTicks)) {
            err = where + ": 'num_ticks' out of range";
            return false;
        }
        if (!in_range(base, 0, std::numeric_limits<price_t>::max())) {
            err = where + ": 'base_price' out of range";
            return false;
        }
        SymbolConfig s;
        s.id         = static_cast<symbol_t>(id);
        s.base_price = static_cast<price_t>(base);
        s.tick_size  = static_cast<price_t>(tick);
        s.num_ticks  = static_cast<std::uint32_t>(nticks);
        s.epoch      = static_cast<std::uint32_t>(epoch);
        out.push_back(s);
    }
    return true;
}

bool read_file(const std::string& path, std::string& text, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "cannot open config file: " + path;
        return false;
    }
    text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

bool parse_root(const std::string& path, JsonValue& root, std::string& err) {
    std::string text;
    if (!read_file(path, text, err)) {
        return false;
    }
    std::string jerr;
    if (!parse_json(text, root, jerr)) {
        err = path + ": " + jerr;
        return false;
    }
    if (!root.is_object()) {
        err = path + ": root must be an object";
        return false;
    }
    return true;
}

}  // namespace

bool validate_config(const ShardConfig& cfg, std::string& err) {
    if (cfg.symbols.empty()) {
        err = "symbols must not be empty";
        return false;
    }
    if (!validate_capacities(cfg, err)) {
        return false;
    }
    std::unordered_set<symbol_t> seen;
    std::uint64_t total_ticks = 0;
    for (const SymbolConfig& s : cfg.symbols) {
        const std::string where = "symbol " + std::to_string(s.id);
        if (s.id > kMaxSymbolId) {
            err = where + ": id exceeds kMaxSymbolId";
            return false;
        }
        if (!seen.insert(s.id).second) {
            err = where + ": duplicate id";
            return false;
        }
        if (s.tick_size <= 0) {
            err = where + ": tick_size must be > 0";
            return false;
        }
        if (s.num_ticks == 0 || s.num_ticks > kMaxTicks) {
            err = where + ": num_ticks must be in [1, kMaxTicks]";
            return false;
        }
        if (s.base_price < 0) {
            err = where + ": base_price must be >= 0";
            return false;
        }
        // 先判乘法溢出（已签名溢出是 UB），再算价格带跨度。
        const price_t max_price = std::numeric_limits<price_t>::max();
        if (s.tick_size > max_price / static_cast<price_t>(s.num_ticks)) {
            err = where + ": price band overflows int64";
            return false;
        }
        const price_t span = static_cast<price_t>(s.num_ticks - 1) * s.tick_size;
        if (span > max_price - s.base_price) {
            err = where + ": price band overflows int64";
            return false;
        }
        total_ticks += s.num_ticks;
        if (total_ticks > kMaxTotalTicks) {
            err = "total price ticks exceed kMaxTotalTicks";
            return false;
        }
    }
    return true;
}

std::uint64_t config_hash(const ShardConfig& cfg) noexcept {
    std::uint64_t h = 14695981039346656037ull;  // FNV-1a 64
    auto mix = [&h](std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            h ^= (v >> (8 * i)) & 0xFFu;
            h *= 1099511628211ull;
        }
    };
    mix(cfg.shard_id, 4);
    // 容量取有效值（0 回退默认），这样"省略容量"与"显式写默认值"得到同一指纹。
    mix(effective_order_capacity(cfg), 4);
    mix(effective_index_capacity(cfg), 4);
    mix(cfg.symbols.size(), 4);
    for (const SymbolConfig& s : cfg.symbols) {
        mix(s.id, 4);
        mix(static_cast<std::uint64_t>(s.base_price), 8);
        mix(static_cast<std::uint64_t>(s.tick_size), 8);
        mix(s.num_ticks, 4);
        mix(s.epoch, 4);
    }
    return h;
}

bool load_config(const std::string& path, ShardConfig& out, std::string& err) {
    JsonValue root;
    if (!parse_root(path, root, err)) {
        return false;
    }
    if (!check_keys(root, {"shard_id", "order_pool_capacity", "index_capacity", "symbols"}, path,
                    err)) {
        return false;
    }

    ShardConfig cfg;
    if (const JsonValue* sid = root.find("shard_id")) {
        if (!sid->is_int() || !in_range(sid->as_int(), 0, 0xFFFFFFFFll)) {
            err = path + ": 'shard_id' must be a uint32";
            return false;
        }
        cfg.shard_id = static_cast<std::uint32_t>(sid->as_int());
    }
    if (!parse_capacities(root, cfg, path, err)) {
        return false;
    }

    const JsonValue* syms = root.find("symbols");
    if (syms == nullptr) {
        err = path + ": 'symbols' must be an array";
        return false;
    }
    if (!parse_symbols(*syms, path, cfg.symbols, err)) {
        return false;
    }

    if (!validate_config(cfg, err)) {
        err = path + ": " + err;
        return false;
    }
    out = std::move(cfg);
    return true;
}

bool validate_cluster(const ClusterConfig& cluster, std::string& err) {
    if (cluster.shards.empty()) {
        err = "shards must not be empty";
        return false;
    }
    std::unordered_set<std::uint32_t> shard_ids;
    // 产品号全局唯一 + 分片区间 [min_id, max_id] 互不重叠。
    struct Range {
        symbol_t lo;
        symbol_t hi;
        std::uint32_t shard_id;
    };
    std::vector<Range> ranges;
    ranges.reserve(cluster.shards.size());
    std::unordered_set<symbol_t> seen_symbols;

    for (const ShardEntry& e : cluster.shards) {
        const std::string where = "shard " + std::to_string(e.cfg.shard_id);
        if (!shard_ids.insert(e.cfg.shard_id).second) {
            err = where + ": duplicate shard_id";
            return false;
        }
        if (!validate_config(e.cfg, err)) {
            err = where + ": " + err;
            return false;
        }
        symbol_t lo = e.cfg.symbols.front().id;
        symbol_t hi = lo;
        for (const SymbolConfig& s : e.cfg.symbols) {
            if (!seen_symbols.insert(s.id).second) {
                err = where + ": symbol id " + std::to_string(s.id) +
                      " appears in more than one shard";
                return false;
            }
            if (s.id < lo) {
                lo = s.id;
            }
            if (s.id > hi) {
                hi = s.id;
            }
        }
        ranges.push_back(Range{lo, hi, e.cfg.shard_id});
    }

    // 区间两两不重叠：按 lo 排序后检查相邻。
    std::sort(ranges.begin(), ranges.end(),
              [](const Range& a, const Range& b) { return a.lo < b.lo; });
    for (std::size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].lo <= ranges[i - 1].hi) {
            err = "shard " + std::to_string(ranges[i - 1].shard_id) + " range [" +
                  std::to_string(ranges[i - 1].lo) + ", " + std::to_string(ranges[i - 1].hi) +
                  "] overlaps shard " + std::to_string(ranges[i].shard_id) + " range [" +
                  std::to_string(ranges[i].lo) + ", " + std::to_string(ranges[i].hi) + "]";
            return false;
        }
    }
    return true;
}

bool load_cluster_config(const std::string& path, ClusterConfig& out, std::string& err) {
    JsonValue root;
    if (!parse_root(path, root, err)) {
        return false;
    }
    if (!check_keys(root, {"instance", "shards"}, path, err)) {
        return false;
    }

    ClusterConfig cluster;
    if (const JsonValue* inst = root.find("instance")) {
        if (!inst->is_string()) {
            err = path + ": 'instance' must be a string";
            return false;
        }
        cluster.instance = inst->as_string();
        if (!shm::valid_instance(cluster.instance)) {
            err = path + ": invalid 'instance' name (allowed: [A-Za-z0-9_-], 1-48 chars)";
            return false;
        }
    }

    const JsonValue* shards = root.find("shards");
    if (shards == nullptr || !shards->is_array()) {
        err = path + ": 'shards' must be an array";
        return false;
    }
    for (const JsonValue& item : shards->items()) {
        const std::string where =
            path + ": shards[" + std::to_string(cluster.shards.size()) + "]";
        if (!item.is_object()) {
            err = where + " must be an object";
            return false;
        }
        if (!check_keys(item, {"shard_id", "cpu", "order_pool_capacity", "index_capacity",
                               "symbols"}, where, err)) {
            return false;
        }
        ShardEntry e;
        std::int64_t sid = 0;
        if (!read_int(item, "shard_id", sid, err)) {
            err = where + ": " + err;
            return false;
        }
        if (!in_range(sid, 0, 0xFFFFFFFFll)) {
            err = where + ": 'shard_id' must be a uint32";
            return false;
        }
        e.cfg.shard_id = static_cast<std::uint32_t>(sid);
        if (!parse_capacities(item, e.cfg, where, err)) {
            return false;
        }

        if (item.find("cpu") != nullptr) {
            std::int64_t cpu = -1;
            if (!read_int(item, "cpu", cpu, err)) {
                err = where + ": " + err;
                return false;
            }
            if (!in_range(cpu, -1, 1024)) {
                err = where + ": 'cpu' out of range";
                return false;
            }
            e.cpu = static_cast<int>(cpu);
        }

        const JsonValue* syms = item.find("symbols");
        if (syms == nullptr) {
            err = where + ": 'symbols' must be an array";
            return false;
        }
        if (!parse_symbols(*syms, where, e.cfg.symbols, err)) {
            return false;
        }
        cluster.shards.push_back(std::move(e));
    }

    if (!validate_cluster(cluster, err)) {
        err = path + ": " + err;
        return false;
    }
    out = std::move(cluster);
    return true;
}

bool config_is_cluster(const std::string& path, bool& is_cluster, std::string& err) {
    JsonValue root;
    if (!parse_root(path, root, err)) {
        return false;
    }
    const bool has_shards = root.find("shards") != nullptr;
    const bool has_symbols = root.find("symbols") != nullptr;
    if (has_shards && has_symbols) {
        err = path + ": cannot have both 'shards' and 'symbols' at the root";
        return false;
    }
    is_cluster = has_shards;
    return true;
}

bool shard_config_of(const ClusterConfig& cluster, std::uint32_t shard_id, ShardConfig& out,
                     std::string& err) {
    for (const ShardEntry& e : cluster.shards) {
        if (e.cfg.shard_id == shard_id) {
            out = e.cfg;
            return true;
        }
    }
    err = "shard " + std::to_string(shard_id) + " not found in cluster config";
    return false;
}

}  // namespace zrm
