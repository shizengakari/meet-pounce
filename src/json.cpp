#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mp {
namespace {

constexpr int kMaxJsonDepth = 64;

// Unicode コードポイントを UTF-8 で追記
void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// 再帰下降 JSON パーサ
class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    std::optional<JsonValue> parse() {
        auto val = parse_value(0);
        skip_ws();
        return (val && pos_ == s_.size()) ? val : std::nullopt;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool consume(std::string_view lit) noexcept {
        if (!s_.substr(pos_).starts_with(lit)) return false;
        pos_ += lit.size();
        return true;
    }

    bool parse_hex4(uint32_t& out) noexcept {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = val;
        return true;
    }

    std::optional<std::string> parse_string() {
        if (!consume("\"")) return std::nullopt;
        std::string out;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) return std::nullopt;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= s_.size()) return std::nullopt;
            switch (s_[pos_++]) {
            case '"':  out += '"';  break;
            case '\\': out += '\\'; break;
            case '/':  out += '/';  break;
            case 'b':  out += '\b'; break;
            case 'f':  out += '\f'; break;
            case 'n':  out += '\n'; break;
            case 'r':  out += '\r'; break;
            case 't':  out += '\t'; break;
            case 'u': {
                uint32_t cp = 0, low = 0;
                if (!parse_hex4(cp)) return std::nullopt;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (!consume("\\u") || !parse_hex4(low) || low < 0xDC00 || low > 0xDFFF) return std::nullopt;
                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                }
                append_utf8(out, cp);
                break;
            }
            default:
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::optional<JsonValue> parse_number() {
        const size_t p = pos_ + (s_[pos_] == '-' ? 1 : 0);
        if (p >= s_.size() || s_[p] < '0' || s_[p] > '9') return std::nullopt;
        if (s_[p] == '0' && p + 1 < s_.size()) {
            const char next = s_[p + 1];
            if ((next >= '0' && next <= '9') || next == 'x' || next == 'X') return std::nullopt;
        }

        const std::string num(s_.substr(pos_, 64));
        char* end = nullptr;
        const double val = std::strtod(num.c_str(), &end);
        const auto len = static_cast<size_t>(end - num.c_str());
        if (len == 0 || num[len - 1] == '.' || !std::isfinite(val)) return std::nullopt;
        pos_ += len;
        return JsonValue(val);
    }

    std::optional<JsonValue> parse_array(int depth) {
        ++pos_;
        JsonValue::Array arr;
        skip_ws();
        if (consume("]")) return JsonValue(std::move(arr));

        while (true) {
            auto elem = parse_value(depth + 1);
            if (!elem) return std::nullopt;
            arr.push_back(std::move(*elem));
            skip_ws();
            if (consume("]")) return JsonValue(std::move(arr));
            if (!consume(",")) return std::nullopt;
        }
    }

    std::optional<JsonValue> parse_object(int depth) {
        ++pos_;
        JsonValue::Object obj;
        skip_ws();
        if (consume("}")) return JsonValue(std::move(obj));

        while (true) {
            skip_ws();
            auto key = parse_string();
            skip_ws();
            if (!key || !consume(":")) return std::nullopt;
            auto val = parse_value(depth + 1);
            if (!val) return std::nullopt;
            obj.emplace_back(std::move(*key), std::move(*val));
            skip_ws();
            if (consume("}")) return JsonValue(std::move(obj));
            if (!consume(",")) return std::nullopt;
        }
    }

    std::optional<JsonValue> parse_value(int depth) {
        if (depth > kMaxJsonDepth) return std::nullopt;
        skip_ws();
        if (pos_ >= s_.size()) return std::nullopt;

        switch (s_[pos_]) {
        case '{': return parse_object(depth);
        case '[': return parse_array(depth);
        case '"': {
            auto str = parse_string();
            return str ? std::optional<JsonValue>(std::move(*str)) : std::nullopt;
        }
        case 't': return consume("true") ? std::optional<JsonValue>(true) : std::nullopt;
        case 'f': return consume("false") ? std::optional<JsonValue>(false) : std::nullopt;
        case 'n': return consume("null") ? std::optional<JsonValue>(nullptr) : std::nullopt;
        default:  return parse_number();
        }
    }

    std::string_view s_;
    size_t pos_ = 0;
};

// JSON 文字列をエスケープ出力
void write_escaped_string(std::string& out, std::string_view s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
            break;
        }
    }
    out += '"';
}

// JsonValue を再帰的に文字列化
void write_value(std::string& out, const JsonValue& value, int indent, int level) {
    auto nl = [&](int lv) {
        if (indent > 0) {
            out += '\n';
            out.append(static_cast<size_t>(lv * indent), ' ');
        }
    };

    if (std::holds_alternative<std::nullptr_t>(value.data)) {
        out += "null";
    } else if (const auto* b = std::get_if<bool>(&value.data)) {
        out += *b ? "true" : "false";
    } else if (const auto* n = std::get_if<double>(&value.data)) {
        char buf[32];
        if (std::isfinite(*n) && std::floor(*n) == *n && *n >= -9e15 && *n <= 9e15) {
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(*n));
        } else {
            std::snprintf(buf, sizeof(buf), "%.15g", *n);
        }
        out += buf;
    } else if (const auto* s = std::get_if<std::string>(&value.data)) {
        write_escaped_string(out, *s);
    } else if (const auto* arr = std::get_if<JsonValue::Array>(&value.data)) {
        if (arr->empty()) { out += "[]"; return; }
        out += '[';
        for (size_t i = 0; i < arr->size(); ++i) {
            if (i > 0) out += ',';
            nl(level + 1);
            write_value(out, (*arr)[i], indent, level + 1);
        }
        nl(level);
        out += ']';
    } else if (const auto* obj = std::get_if<JsonValue::Object>(&value.data)) {
        if (obj->empty()) { out += "{}"; return; }
        out += '{';
        for (size_t i = 0; i < obj->size(); ++i) {
            if (i > 0) out += ',';
            nl(level + 1);
            write_escaped_string(out, (*obj)[i].first);
            out += (indent > 0) ? ": " : ":";
            write_value(out, (*obj)[i].second, indent, level + 1);
        }
        nl(level);
        out += '}';
    }
}

} // namespace

std::optional<JsonValue> parse_json(std::string_view text) {
    return Parser(text).parse();
}

std::string dump_json(const JsonValue& value, int indent) {
    std::string out;
    out.reserve(256);
    write_value(out, value, indent, 0);
    return out;
}

} // namespace mp
