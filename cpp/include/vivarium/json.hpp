#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace vivarium
{

    class JsonValue;

    /// Exception thrown on malformed RFC 8259 JSON syntax (mapped to JSON-RPC -32700).
    class JsonParseException final : public std::runtime_error
    {
    public:
        explicit JsonParseException(const std::string& message) : std::runtime_error(message) {}
    };

    /// Ordered JSON array.
    using JsonArray = std::vector<JsonValue>;

    /// Insertion-ordered JSON object preserving key order for deterministic output.
    class JsonObject
    {
    public:
        using Entry = std::pair<std::string, JsonValue>;
        using iterator = std::vector<Entry>::iterator;
        using const_iterator = std::vector<Entry>::const_iterator;

        JsonObject();
        ~JsonObject();
        JsonObject(const JsonObject&);
        JsonObject& operator=(const JsonObject&);
        JsonObject(JsonObject&&) noexcept;
        JsonObject& operator=(JsonObject&&) noexcept;
        JsonObject(std::initializer_list<Entry> init);

        [[nodiscard]] const JsonValue* find(std::string_view key) const noexcept;
        [[nodiscard]] JsonValue* find(std::string_view key) noexcept;

        [[nodiscard]] bool contains(std::string_view key) const noexcept { return find(key) != nullptr; }

        void set(std::string key, JsonValue value);
        [[nodiscard]] JsonValue& operator[](std::string_view key);
        [[nodiscard]] const JsonValue& at(std::string_view key) const;

        [[nodiscard]] bool empty() const noexcept;
        [[nodiscard]] std::size_t size() const noexcept;
        void reserve(std::size_t capacity);
        void clear() noexcept;

        [[nodiscard]] iterator begin() noexcept;
        [[nodiscard]] iterator end() noexcept;
        [[nodiscard]] const_iterator begin() const noexcept;
        [[nodiscard]] const_iterator end() const noexcept;

        [[nodiscard]] bool operator==(const JsonObject& other) const;

    private:
        std::vector<Entry> entries_;
    };

    /// Lightweight zero-dependency JSON value supporting RFC 8259 round-trip serialization.
    class JsonValue
    {
    public:
        using Storage =
            std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double, std::string, JsonArray, JsonObject>;

        JsonValue() : data_(nullptr) {}

        JsonValue(std::nullptr_t) : data_(nullptr) {}

        JsonValue(bool v) : data_(v) {}

        JsonValue(std::int32_t v) : data_(static_cast<std::int64_t>(v)) {}

        JsonValue(std::uint32_t v) : data_(static_cast<std::uint64_t>(v)) {}

        JsonValue(std::int64_t v) : data_(v) {}

        JsonValue(std::uint64_t v) : data_(v) {}

        JsonValue(double v) : data_(v) {}

        JsonValue(const char* v) : data_(std::string(v)) {}

        JsonValue(std::string_view v) : data_(std::string(v)) {}

        JsonValue(std::string v) : data_(std::move(v)) {}

        JsonValue(JsonArray v) : data_(std::move(v)) {}

        JsonValue(JsonObject v) : data_(std::move(v)) {}

        [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(data_); }

        [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }

        [[nodiscard]] bool is_int64() const noexcept { return std::holds_alternative<std::int64_t>(data_); }

        [[nodiscard]] bool is_uint64() const noexcept { return std::holds_alternative<std::uint64_t>(data_); }

        [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(data_); }

        [[nodiscard]] bool is_number() const noexcept { return is_int64() || is_uint64() || is_double(); }

        [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }

        [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<JsonArray>(data_); }

        [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<JsonObject>(data_); }

        [[nodiscard]] bool as_bool() const { return std::get<bool>(data_); }

        [[nodiscard]] std::int64_t as_int64() const { return std::get<std::int64_t>(data_); }

        [[nodiscard]] std::uint64_t as_uint64() const { return std::get<std::uint64_t>(data_); }

        [[nodiscard]] double as_double() const { return std::get<double>(data_); }

        [[nodiscard]] const std::string& as_string() const { return std::get<std::string>(data_); }

        [[nodiscard]] std::string& as_string() { return std::get<std::string>(data_); }

        [[nodiscard]] const JsonArray& as_array() const { return std::get<JsonArray>(data_); }

        [[nodiscard]] JsonArray& as_array() { return std::get<JsonArray>(data_); }

        [[nodiscard]] const JsonObject& as_object() const { return std::get<JsonObject>(data_); }

        [[nodiscard]] JsonObject& as_object() { return std::get<JsonObject>(data_); }

        [[nodiscard]] const Storage& storage() const noexcept { return data_; }

        [[nodiscard]] bool operator==(const JsonValue& other) const = default;

    private:
        Storage data_;
    };

    inline bool JsonObject::empty() const noexcept
    {
        return entries_.empty();
    }

    inline std::size_t JsonObject::size() const noexcept
    {
        return entries_.size();
    }

    inline void JsonObject::reserve(std::size_t capacity)
    {
        entries_.reserve(capacity);
    }

    inline void JsonObject::clear() noexcept
    {
        entries_.clear();
    }

    inline JsonObject::iterator JsonObject::begin() noexcept
    {
        return entries_.begin();
    }

    inline JsonObject::iterator JsonObject::end() noexcept
    {
        return entries_.end();
    }

    inline JsonObject::const_iterator JsonObject::begin() const noexcept
    {
        return entries_.begin();
    }

    inline JsonObject::const_iterator JsonObject::end() const noexcept
    {
        return entries_.end();
    }

    /// Parses a UTF-8 RFC 8259 JSON document (max nesting depth 64).
    /// Throws JsonParseException on syntax errors, lone surrogates, raw control chars, or trailing text.
    [[nodiscard]] JsonValue parse_json(std::string_view input);

    /// Serializes a JsonValue to compact UTF-8 JSON.
    [[nodiscard]] std::string to_json_string(const JsonValue& value);

    /// Formats a JSON string literal including surrounding quotes and RFC 8259 escapes.
    [[nodiscard]] std::string json_escape_string(std::string_view input);

    /// Formats a finite double using locale-independent shortest round-trip representation.
    [[nodiscard]] std::string format_json_double(double value);

    /// Formats a finite float using locale-independent shortest round-trip representation.
    [[nodiscard]] std::string format_json_float(float value);

}  // namespace vivarium
