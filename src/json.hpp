#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mp {

/// 依存ライブラリなしで扱う軽量 JSON 値型
struct JsonValue {
    using Array = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;

    std::variant<std::nullptr_t, bool, double, std::string, Array, Object> data = nullptr;

    JsonValue() = default;
    JsonValue(std::nullptr_t) : data(nullptr) {}
    JsonValue(bool v) : data(v) {}
    JsonValue(int v) : data(static_cast<double>(v)) {}
    JsonValue(uint32_t v) : data(static_cast<double>(v)) {}
    JsonValue(int64_t v) : data(static_cast<double>(v)) {}
    JsonValue(double v) : data(v) {}
    JsonValue(const char* v) : data(std::string(v)) {}
    JsonValue(std::string v) : data(std::move(v)) {}
    JsonValue(Array v) : data(std::move(v)) {}
    JsonValue(Object v) : data(std::move(v)) {}

    bool is_object() const noexcept { return std::holds_alternative<Object>(data); }
    bool is_array() const noexcept { return std::holds_alternative<Array>(data); }
    bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    bool is_bool() const noexcept { return std::holds_alternative<bool>(data); }
    bool is_number() const noexcept { return std::holds_alternative<double>(data); }

    const JsonValue* find(std::string_view key) const noexcept {
        const auto* obj = std::get_if<Object>(&data);
        if (!obj) return nullptr;
        for (const auto& [k, v] : *obj) {
            if (k == key) return &v;
        }
        return nullptr;
    }

    const std::string* as_string() const noexcept { return std::get_if<std::string>(&data); }
    const Array* as_array() const noexcept { return std::get_if<Array>(&data); }

    std::string get_string(std::string_view key, std::string_view fallback = {}) const {
        if (const auto* v = find(key)) {
            if (const auto* s = v->as_string()) return *s;
        }
        return std::string(fallback);
    }

    bool get_bool(std::string_view key, bool fallback) const noexcept {
        if (const auto* v = find(key)) {
            if (const auto* b = std::get_if<bool>(&v->data)) return *b;
        }
        return fallback;
    }

    uint32_t get_u32(std::string_view key, uint32_t fallback) const noexcept {
        if (const auto* v = find(key)) {
            if (const auto* n = std::get_if<double>(&v->data)) {
                if (*n >= 0.0) return static_cast<uint32_t>(*n);
            }
        }
        return fallback;
    }
};

/// JSON 文字列をパースする
std::optional<JsonValue> parse_json(std::string_view text);

/// JsonValue を整形済み JSON 文字列にシリアライズする
std::string dump_json(const JsonValue& value, int indent = 2);

} // namespace mp
