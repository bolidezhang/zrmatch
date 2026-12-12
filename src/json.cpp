// 递归下降 JSON 解析器。冷路径（启动时读配置），不追求性能。

#include "zrm/json.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace zrm {

const JsonValue* JsonValue::find(std::string_view key) const noexcept {
    if (type_ != Type::Object) {
        return nullptr;
    }
    for (const auto& m : members_) {
        if (m.first == key) {
            return &m.second;
        }
    }
    return nullptr;
}

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : text_(text) {}

    bool parse(JsonValue& out, std::string& err) {
        // 容忍 UTF-8 BOM（Windows 编辑器可能写入）。
        if (text_.size() >= 3 && text_.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            pos_ = 3;
        }
        skip_ws();
        if (!parse_value(out, 0)) {
            err = err_;
            return false;
        }
        skip_ws();
        if (pos_ != text_.size()) {
            err = fail("unexpected trailing content");
            return false;
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 32;

    std::string fail(const char* what) const {
        return std::string("json: ") + what + " at offset " + std::to_string(pos_);
    }

    char peek() const {
        return pos_ < text_.size() ? text_[pos_] : '\0';
    }
    static bool is_digit(char c) {
        return c >= '0' && c <= '9';
    }

    void skip_ws() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                break;
            }
            ++pos_;
        }
    }

    bool match(std::string_view lit) {
        if (text_.compare(pos_, lit.size(), lit) == 0) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    bool parse_value(JsonValue& out, int depth) {
        if (depth > kMaxDepth) {
            err_ = fail("nesting too deep");
            return false;
        }
        if (pos_ >= text_.size()) {
            err_ = fail("unexpected end of input");
            return false;
        }
        const char c = text_[pos_];
        if (c == '{') {
            return parse_object(out, depth);
        }
        if (c == '[') {
            return parse_array(out, depth);
        }
        if (c == '"') {
            out.type_ = JsonValue::Type::String;
            return parse_string(out.str_);
        }
        if (c == '-' || is_digit(c)) {
            return parse_int(out);
        }
        if (match("true")) {
            out.type_ = JsonValue::Type::Bool;
            out.bool_ = true;
            return true;
        }
        if (match("false")) {
            out.type_ = JsonValue::Type::Bool;
            out.bool_ = false;
            return true;
        }
        if (match("null")) {
            out.type_ = JsonValue::Type::Null;
            return true;
        }
        err_ = fail("unexpected character");
        return false;
    }

    bool parse_object(JsonValue& out, int depth) {
        out.type_ = JsonValue::Type::Object;
        ++pos_;  // '{'
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            if (peek() != '"') {
                err_ = fail("expected object key");
                return false;
            }
            std::string key;
            if (!parse_string(key)) {
                return false;
            }
            if (out.find(key) != nullptr) {
                err_ = fail("duplicate key");
                return false;
            }
            skip_ws();
            if (peek() != ':') {
                err_ = fail("expected ':'");
                return false;
            }
            ++pos_;
            skip_ws();
            JsonValue v;
            if (!parse_value(v, depth + 1)) {
                return false;
            }
            out.members_.emplace_back(std::move(key), std::move(v));
            skip_ws();
            const char c = peek();
            if (c == ',') {
                ++pos_;
                continue;
            }
            if (c == '}') {
                ++pos_;
                return true;
            }
            err_ = fail("expected ',' or '}'");
            return false;
        }
    }

    bool parse_array(JsonValue& out, int depth) {
        out.type_ = JsonValue::Type::Array;
        ++pos_;  // '['
        skip_ws();
        if (peek() == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            JsonValue v;
            if (!parse_value(v, depth + 1)) {
                return false;
            }
            out.items_.push_back(std::move(v));
            skip_ws();
            const char c = peek();
            if (c == ',') {
                ++pos_;
                continue;
            }
            if (c == ']') {
                ++pos_;
                return true;
            }
            err_ = fail("expected ',' or ']'");
            return false;
        }
    }

    // 调用前 text_[pos_] 是开头的引号。
    bool parse_string(std::string& out) {
        ++pos_;
        out.clear();
        while (true) {
            if (pos_ >= text_.size()) {
                err_ = fail("unterminated string");
                return false;
            }
            const unsigned char c = static_cast<unsigned char>(text_[pos_]);
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c == '\\') {
                ++pos_;
                if (pos_ >= text_.size()) {
                    err_ = fail("unterminated escape");
                    return false;
                }
                const char e = text_[pos_++];
                switch (e) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        std::uint32_t cp = 0;
                        if (!parse_hex4(cp)) {
                            return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDFFF) {
                            err_ = fail("surrogate escapes are not supported");
                            return false;
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        err_ = fail("invalid escape");
                        return false;
                }
                continue;
            }
            if (c < 0x20) {
                err_ = fail("control character in string");
                return false;
            }
            out.push_back(static_cast<char>(c));
            ++pos_;
        }
    }

    bool parse_hex4(std::uint32_t& out) {
        if (pos_ + 4 > text_.size()) {
            err_ = fail("truncated \\u escape");
            return false;
        }
        std::uint32_t v = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const char c = text_[pos_ + i];
            std::uint32_t d = 0;
            if (c >= '0' && c <= '9') {
                d = static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                d = static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                err_ = fail("invalid \\u escape");
                return false;
            }
            v = (v << 4) | d;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_int(JsonValue& out) {
        bool neg = false;
        if (text_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        if (pos_ >= text_.size() || !is_digit(text_[pos_])) {
            err_ = fail("invalid number");
            return false;
        }
        // 绝对值上限：负数可到 2^63，正数到 2^63 - 1。
        const std::uint64_t limit = neg ? (1ull << 63) : (1ull << 63) - 1;
        std::uint64_t mag = 0;
        if (text_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < text_.size() && is_digit(text_[pos_])) {
                const std::uint64_t d = static_cast<std::uint64_t>(text_[pos_] - '0');
                if (mag > (limit - d) / 10) {
                    err_ = fail("integer out of range");
                    return false;
                }
                mag = mag * 10 + d;
                ++pos_;
            }
        }
        if (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == '.' || c == 'e' || c == 'E') {
                err_ = fail("non-integer numbers are not supported (use fixed-point integers)");
                return false;
            }
            if (is_digit(c)) {
                err_ = fail("leading zeros are not allowed");
                return false;
            }
        }
        out.type_ = JsonValue::Type::Int;
        out.int_ = neg ? static_cast<std::int64_t>(0 - mag) : static_cast<std::int64_t>(mag);
        return true;
    }

    std::string_view text_;
    std::size_t      pos_ = 0;
    std::string      err_;
};

bool parse_json(std::string_view text, JsonValue& out, std::string& err) {
    JsonParser p(text);
    return p.parse(out, err);
}

}  // namespace zrm
