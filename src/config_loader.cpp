// 配置读取与校验。冷路径（启动时执行一次）。

#include "zrm/config.hpp"

#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>

#include "zrm/json.hpp"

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

}  // namespace

bool validate_config(const ShardConfig& cfg, std::string& err) {
    if (cfg.symbols.empty()) {
        err = "symbols must not be empty";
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
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "cannot open config file: " + path;
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    JsonValue root;
    std::string jerr;
    if (!parse_json(text, root, jerr)) {
        err = path + ": " + jerr;
        return false;
    }
    if (!root.is_object()) {
        err = path + ": root must be an object";
        return false;
    }
    if (!check_keys(root, {"shard_id", "symbols"}, path, err)) {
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

    const JsonValue* syms = root.find("symbols");
    if (syms == nullptr || !syms->is_array()) {
        err = path + ": 'symbols' must be an array";
        return false;
    }
    for (const JsonValue& item : syms->items()) {
        const std::string where = path + ": symbols[" + std::to_string(cfg.symbols.size()) + "]";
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
        cfg.symbols.push_back(s);
    }

    if (!validate_config(cfg, err)) {
        err = path + ": " + err;
        return false;
    }
    out = std::move(cfg);
    return true;
}

}  // namespace zrm
