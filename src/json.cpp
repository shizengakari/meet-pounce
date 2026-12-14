#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mp {
namespace {

constexpr int kMaxJsonDepth = 64;

/// Unicode コードポイントを UTF-8 として追記する
void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

/// 再帰下降 JSON パーサ
class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    std::optional<JsonValue> parse() {
        auto val = parse_value(0);
        if (!val) return std::nullopt;
        skip_ws();
        return pos_ == s_.size() ? val : std::nullopt;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool consume(std::string_view lit) {
        if (s_.substr(pos_, lit.size()) != lit) return false;
        pos_ += lit.size();
        return true;
    }

    bool parse_hex4(uint32_t& out) {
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
        if (pos_ >= s_.size() || s_[pos_] != '"') return std::nullopt;
        ++pos_;

        std::string out;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) return std::nullopt;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= s_.size()) return std::nullopt;
            switch (s_[pos_++]) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!parse_hex4(cp)) return std::nullopt;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (!consume("\\u")) return std::nullopt;
                    uint32_t low = 0;
                    if (!parse_hex4(low) || low < 0xDC00 || low > 0xDFFF) return std::nullopt;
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
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return std::nullopt;

        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            return std::nullopt;
        }

        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return std::nullopt;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }

        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return std::nullopt;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }

        const std::string num_str(s_.substr(start, pos_ - start));
        char* end = nullptr;
        const double val = std::strtod(num_str.c_str(), &end);
        if (!end || *end != '\0') return std::nullopt;
        return JsonValue(val);
    }

    std::optional<JsonValue> parse_array(int depth) {
        ++pos_;
        JsonValue::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return JsonValue(std::move(arr));
        }

        while (true) {
            auto elem = parse_value(depth + 1);
            if (!elem) return std::nullopt;
            arr.push_back(std::move(*elem));
            skip_ws();
            if (pos_ >= s_.size()) return std::nullopt;
            if (s_[pos_] == ']') {
                ++pos_;
                return JsonValue(std::move(arr));
            }
            if (s_[pos_] != ',') return std::nullopt;
            ++pos_;
        }
    }

    std::optional<JsonValue> parse_object(int depth) {
        ++pos_;
        JsonValue::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return JsonValue(std::move(obj));
        }

        while (true) {
            skip_ws();
            auto key = parse_string();
            if (!key) return std::nullopt;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return std::nullopt;
            ++pos_;

            auto val = parse_value(depth + 1);
            if (!val) return std::nullopt;
            obj.emplace_back(std::move(*key), std::move(*val));

            skip_ws();
            if (pos_ >= s_.size()) return std::nullopt;
            if (s_[pos_] == '}') {
                ++pos_;
                return JsonValue(std::move(obj));
            }
            if (s_[pos_] != ',') return std::nullopt;
            ++pos_;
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

/// JSON 文字列をエスケープして書き出す
void write_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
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
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

/// JsonValue を再帰的に文字列化する
void write_value(std::string& out, const JsonValue& value, int indent, int level) {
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
        if (arr->empty()) {
            out += "[]";
            return;
        }
        out.push_back('[');
        for (size_t i = 0; i < arr->size(); ++i) {
            if (i > 0) out.push_back(',');
            if (indent > 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>((level + 1) * indent), ' ');
            }
            write_value(out, (*arr)[i], indent, level + 1);
        }
        if (indent > 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(level * indent), ' ');
        }
        out.push_back(']');
    } else if (const auto* obj = std::get_if<JsonValue::Object>(&value.data)) {
        if (obj->empty()) {
            out += "{}";
            return;
        }
        out.push_back('{');
        for (size_t i = 0; i < obj->size(); ++i) {
            if (i > 0) out.push_back(',');
            if (indent > 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>((level + 1) * indent), ' ');
            }
            write_escaped_string(out, (*obj)[i].first);
            out += (indent > 0) ? ": " : ":";
            write_value(out, (*obj)[i].second, indent, level + 1);
        }
        if (indent > 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(level * indent), ' ');
        }
        out.push_back('}');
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
