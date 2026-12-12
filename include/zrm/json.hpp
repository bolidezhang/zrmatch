#pragma once

// 极简 JSON 解析器：只支持配置所需的类型（对象、数组、字符串、整数、布尔、null）。
// 不支持浮点数（小数或指数）——配置里的价格与数量一律是定点整数。
// 严格模式：重复的键、尾随逗号、多余内容都会报错，避免配置里的笔误被悄悄忽略。

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace zrm {

class JsonValue {
public:
    enum class Type { Null, Bool, Int, String, Array, Object };

    JsonValue() = default;

    Type type() const noexcept {
        return type_;
    }
    bool is_object() const noexcept {
        return type_ == Type::Object;
    }
    bool is_array() const noexcept {
        return type_ == Type::Array;
    }
    bool is_int() const noexcept {
        return type_ == Type::Int;
    }
    bool is_string() const noexcept {
        return type_ == Type::String;
    }

    // 以下访问器要求类型匹配，调用方先判断。
    std::int64_t       as_int() const noexcept {
        return int_;
    }
    const std::string& as_string() const noexcept {
        return str_;
    }
    const std::vector<JsonValue>& items() const noexcept {
        return items_;
    }
    const std::vector<std::pair<std::string, JsonValue>>& members() const noexcept {
        return members_;
    }

    // 对象成员查找；不存在或不是对象时返回 nullptr。
    const JsonValue* find(std::string_view key) const noexcept;

private:
    friend class JsonParser;

    Type        type_ = Type::Null;
    bool        bool_ = false;
    std::int64_t int_ = 0;
    std::string str_;
    std::vector<JsonValue>                        items_;
    std::vector<std::pair<std::string, JsonValue>> members_;
};

// 解析。成功返回 true；失败返回 false 并在 err 中给出原因（含偏移量）。
bool parse_json(std::string_view text, JsonValue& out, std::string& err);

}  // namespace zrm
