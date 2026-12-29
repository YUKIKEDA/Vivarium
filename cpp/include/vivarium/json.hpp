/// @file json.hpp
/// @brief Zero-dependency RFC 8259 JSON value model, parser, and serializer.

#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Forward declaration of the recursive JSON value container.
    class JsonValue;

    /// @brief Exception thrown on malformed RFC 8259 JSON syntax (mapped to JSON-RPC `-32700`).
    class JsonParseException final : public std::runtime_error
    {
    public:
        /// @brief Constructs a parse exception describing a syntax or encoding failure.
        /// @param[in] message Human-readable parse error message.
        explicit JsonParseException(const std::string& message) : std::runtime_error(message) {}
    };

    /// @brief Ordered JSON array type.
    using JsonArray = std::vector<JsonValue>;

    /// @brief Insertion-ordered JSON object preserving key order for deterministic output.
    class JsonObject
    {
    public:
        /// @brief Single key-value pair stored in insertion order.
        using Entry = std::pair<std::string, JsonValue>;
        /// @brief Mutable iterator over object entries.
        using iterator = std::vector<Entry>::iterator;
        /// @brief Const iterator over object entries.
        using const_iterator = std::vector<Entry>::const_iterator;

        /// @brief Constructs an empty JSON object.
        JsonObject();

        /// @brief Destroys the JSON object and its contained values.
        ~JsonObject();

        /// @brief Copy-constructs a JSON object from @p other.
        /// @param[in] other Source object whose entries are deep-copied.
        JsonObject(const JsonObject& other);

        /// @brief Copy-assigns entries from @p other into this object.
        /// @param[in] other Source object whose entries are deep-copied.
        /// @return Reference to this object.
        JsonObject& operator=(const JsonObject& other);

        /// @brief Move-constructs a JSON object by taking ownership of @p other.
        /// @param[in] other Source object whose storage is moved from.
        JsonObject(JsonObject&& other) noexcept;

        /// @brief Move-assigns storage from @p other into this object.
        /// @param[in] other Source object whose storage is moved from.
        /// @return Reference to this object.
        JsonObject& operator=(JsonObject&& other) noexcept;

        /// @brief Constructs a JSON object from an initializer list of key-value entries.
        /// @param[in] init Initial key-value pairs inserted in order.
        JsonObject(std::initializer_list<Entry> init);

        /// @brief Looks up a property value by key without throwing.
        /// @param[in] key Property name to locate.
        /// @return Pointer to the stored value, or `nullptr` if absent.
        [[nodiscard]] const JsonValue* find(std::string_view key) const noexcept;

        /// @brief Looks up a mutable property value by key without throwing.
        /// @param[in] key Property name to locate.
        /// @return Pointer to the stored value, or `nullptr` if absent.
        [[nodiscard]] JsonValue* find(std::string_view key) noexcept;

        /// @brief Checks whether the object contains a property named @p key.
        /// @param[in] key Property name to test.
        /// @return `true` if @p key exists, otherwise `false`.
        [[nodiscard]] bool contains(std::string_view key) const noexcept { return find(key) != nullptr; }

        /// @brief Inserts or replaces the value associated with @p key.
        /// @param[in] key Property name to insert or overwrite.
        /// @param[in] value JSON value to store.
        void set(std::string key, JsonValue value);

        /// @brief Accesses the value for @p key, inserting a `null` entry if absent.
        /// @param[in] key Property name to retrieve or create.
        /// @return Mutable reference to the entry's value.
        [[nodiscard]] JsonValue& operator[](std::string_view key);

        /// @brief Returns a read-only reference to the value for @p key.
        /// @param[in] key Property name to retrieve.
        /// @return Immutable reference to the stored value.
        [[nodiscard]] const JsonValue& at(std::string_view key) const;

        /// @brief Checks whether the object has no entries.
        /// @return `true` if empty, otherwise `false`.
        [[nodiscard]] bool empty() const noexcept;

        /// @brief Returns the number of entries in the object.
        /// @return Entry count.
        [[nodiscard]] std::size_t size() const noexcept;

        /// @brief Reserves storage for at least @p capacity entries.
        /// @param[in] capacity Minimum entry capacity to reserve.
        void reserve(std::size_t capacity);

        /// @brief Removes all entries from the object.
        void clear() noexcept;

        /// @brief Returns a mutable iterator to the first entry.
        /// @return Iterator pointing to the beginning of the entries vector.
        [[nodiscard]] iterator begin() noexcept;

        /// @brief Returns a mutable past-the-end iterator.
        /// @return Iterator pointing past the last entry.
        [[nodiscard]] iterator end() noexcept;

        /// @brief Returns a const iterator to the first entry.
        /// @return Const iterator pointing to the beginning of the entries vector.
        [[nodiscard]] const_iterator begin() const noexcept;

        /// @brief Returns a const past-the-end iterator.
        /// @return Const iterator pointing past the last entry.
        [[nodiscard]] const_iterator end() const noexcept;

        /// @brief Compares this object for equality with @p other.
        /// @param[in] other Object to compare against.
        /// @return `true` if both objects contain equal entries in the same order.
        [[nodiscard]] bool operator==(const JsonObject& other) const;

    private:
        /// @brief Key-value entries preserved in insertion order.
        std::vector<Entry> entries_;
    };

    /// @brief Pre-validated raw UTF-8 JSON slice emitted verbatim during serialization.
    struct JsonRaw
    {
        /// @brief Validated compact or pre-formatted UTF-8 JSON text.
        std::string utf8;

        /// @brief Compares two raw JSON slices byte-for-byte.
        /// @param[in] other Raw slice to compare against.
        /// @return `true` when both slices contain identical UTF-8 bytes.
        [[nodiscard]] bool operator==(const JsonRaw& other) const = default;
    };

    /// @brief Lightweight zero-dependency JSON value supporting RFC 8259 round-trip serialization.
    class JsonValue
    {
    public:
        /// @brief Underlying tagged union storing any JSON value representation.
        using Storage = std::variant<
            std::nullptr_t,
            bool,
            std::int64_t,
            std::uint64_t,
            double,
            std::string,
            JsonArray,
            JsonObject,
            JsonRaw>;

        /// @brief Constructs a JSON `null` value.
        JsonValue() : data_(nullptr) {}

        /// @brief Constructs a JSON `null` value explicitly from `nullptr`.
        JsonValue(std::nullptr_t) : data_(nullptr) {}

        /// @brief Constructs a JSON boolean value.
        /// @param[in] v Boolean value to store.
        JsonValue(bool v) : data_(v) {}

        /// @brief Constructs a JSON signed integer value from a 32-bit integer.
        /// @param[in] v Signed 32-bit value widened to `std::int64_t`.
        JsonValue(std::int32_t v) : data_(static_cast<std::int64_t>(v)) {}

        /// @brief Constructs a JSON unsigned integer value from a 32-bit integer.
        /// @param[in] v Unsigned 32-bit value widened to `std::uint64_t`.
        JsonValue(std::uint32_t v) : data_(static_cast<std::uint64_t>(v)) {}

        /// @brief Constructs a JSON signed 64-bit integer value.
        /// @param[in] v Signed 64-bit integer to store.
        JsonValue(std::int64_t v) : data_(v) {}

        /// @brief Constructs a JSON unsigned 64-bit integer value.
        /// @param[in] v Unsigned 64-bit integer to store.
        JsonValue(std::uint64_t v) : data_(v) {}

        /// @brief Constructs a JSON floating-point number value.
        /// @param[in] v Double-precision floating-point value to store.
        JsonValue(double v) : data_(v) {}

        /// @brief Constructs a JSON string value from a null-terminated C string.
        /// @param[in] v UTF-8 C string copied into the value.
        JsonValue(const char* v) : data_(std::string(v)) {}

        /// @brief Constructs a JSON string value from a string view.
        /// @param[in] v UTF-8 string view copied into the value.
        JsonValue(std::string_view v) : data_(std::string(v)) {}

        /// @brief Constructs a JSON string value by moving or copying @p v.
        /// @param[in] v UTF-8 string to store.
        JsonValue(std::string v) : data_(std::move(v)) {}

        /// @brief Constructs a JSON array value.
        /// @param[in] v Array of JSON values to store.
        JsonValue(JsonArray v) : data_(std::move(v)) {}

        /// @brief Constructs a JSON object value.
        /// @param[in] v Object of key-value JSON entries to store.
        JsonValue(JsonObject v) : data_(std::move(v)) {}

        /// @brief Constructs a JSON double value preserving an exact raw numeric lexeme.
        /// @param[in] v Double approximation stored for numeric queries.
        /// @param[in] raw_number Exact RFC 8259 numeric token emitted verbatim by `to_json_string`.
        /// @return Constructed JSON value with lossless numeric serialization.
        [[nodiscard]] static JsonValue from_double_with_raw_lexeme(double v, std::string raw_number)
        {
            JsonValue out(v);
            out.raw_number_ = std::move(raw_number);
            return out;
        }

        /// @brief Validates and wraps a raw UTF-8 JSON payload for zero-DOM passthrough serialization.
        /// @param[in] raw_utf8 UTF-8 JSON document or value slice to validate and embed verbatim.
        /// @return JSON value holding a validated @ref JsonRaw slice.
        /// @throws JsonParseException If @p raw_utf8 is not valid RFC 8259 JSON.
        [[nodiscard]] static JsonValue from_raw_json(std::string_view raw_utf8);

        /// @brief Checks whether this value holds `null`.
        /// @return `true` if the value is `null`, otherwise `false`.
        [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(data_); }

        /// @brief Checks whether this value holds a boolean.
        /// @return `true` if the value is a boolean, otherwise `false`.
        [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }

        /// @brief Checks whether this value holds a signed 64-bit integer.
        /// @return `true` if the value is `std::int64_t`, otherwise `false`.
        [[nodiscard]] bool is_int64() const noexcept { return std::holds_alternative<std::int64_t>(data_); }

        /// @brief Checks whether this value holds an unsigned 64-bit integer.
        /// @return `true` if the value is `std::uint64_t`, otherwise `false`.
        [[nodiscard]] bool is_uint64() const noexcept { return std::holds_alternative<std::uint64_t>(data_); }

        /// @brief Checks whether this value holds a floating-point number.
        /// @return `true` if the value is `double`, otherwise `false`.
        [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(data_); }

        /// @brief Checks whether this value holds any numeric type.
        /// @return `true` if signed integer, unsigned integer, or double.
        [[nodiscard]] bool is_number() const noexcept { return is_int64() || is_uint64() || is_double(); }

        /// @brief Checks whether this value holds a string.
        /// @return `true` if the value is `std::string`, otherwise `false`.
        [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }

        /// @brief Checks whether this value holds an array.
        /// @return `true` if the value is `JsonArray`, otherwise `false`.
        [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<JsonArray>(data_); }

        /// @brief Checks whether this value holds an object.
        /// @return `true` if the value is `JsonObject`, otherwise `false`.
        [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<JsonObject>(data_); }

        /// @brief Checks whether this value holds a pre-validated raw JSON slice.
        /// @return `true` if the value is `JsonRaw`, otherwise `false`.
        [[nodiscard]] bool is_raw_json() const noexcept { return std::holds_alternative<JsonRaw>(data_); }

        /// @brief Returns the stored boolean value.
        /// @return Boolean contents.
        [[nodiscard]] bool as_bool() const { return std::get<bool>(data_); }

        /// @brief Returns the stored signed 64-bit integer value.
        /// @return Signed 64-bit integer contents.
        [[nodiscard]] std::int64_t as_int64() const { return std::get<std::int64_t>(data_); }

        /// @brief Returns the stored unsigned 64-bit integer value.
        /// @return Unsigned 64-bit integer contents.
        [[nodiscard]] std::uint64_t as_uint64() const { return std::get<std::uint64_t>(data_); }

        /// @brief Returns the stored double-precision floating-point value.
        /// @return Floating-point contents.
        [[nodiscard]] double as_double() const { return std::get<double>(data_); }

        /// @brief Returns a read-only reference to the stored string.
        /// @return Immutable reference to the string contents.
        [[nodiscard]] const std::string& as_string() const { return std::get<std::string>(data_); }

        /// @brief Returns a mutable reference to the stored string.
        /// @return Mutable reference to the string contents.
        [[nodiscard]] std::string& as_string() { return std::get<std::string>(data_); }

        /// @brief Returns a read-only reference to the stored array.
        /// @return Immutable reference to the array contents.
        [[nodiscard]] const JsonArray& as_array() const { return std::get<JsonArray>(data_); }

        /// @brief Returns a mutable reference to the stored array.
        /// @return Mutable reference to the array contents.
        [[nodiscard]] JsonArray& as_array() { return std::get<JsonArray>(data_); }

        /// @brief Returns a read-only reference to the stored object.
        /// @return Immutable reference to the object contents.
        [[nodiscard]] const JsonObject& as_object() const { return std::get<JsonObject>(data_); }

        /// @brief Returns a mutable reference to the stored object.
        /// @return Mutable reference to the object contents.
        [[nodiscard]] JsonObject& as_object() { return std::get<JsonObject>(data_); }

        /// @brief Returns the stored raw JSON UTF-8 slice.
        /// @return Immutable reference to the raw UTF-8 JSON text.
        [[nodiscard]] const std::string& as_raw_json() const { return std::get<JsonRaw>(data_).utf8; }

        /// @brief Returns the preserved exact numeric lexeme when parsed from high-precision text.
        /// @return Raw numeric lexeme string, or empty if standard formatting should be used.
        [[nodiscard]] const std::string& raw_number() const noexcept { return raw_number_; }

        /// @brief Returns the underlying variant storage.
        /// @return Immutable reference to the internal `Storage` variant.
        [[nodiscard]] const Storage& storage() const noexcept { return data_; }

        /// @brief Compares two JSON values for semantic structural and type equality.
        /// @param[in] other Value to compare against.
        /// @return `true` if both values hold the same variant alternative with equal contents.
        [[nodiscard]] bool operator==(const JsonValue& other) const noexcept { return data_ == other.data_; }

    private:
        /// @brief Tagged union holding the active JSON value.
        Storage data_;
        /// @brief Optional exact numeric token retained to avoid double rounding on re-serialization.
        std::string raw_number_;
    };

    /// @cond INTERNAL
    /// @brief Checks whether the object contains no entries.
    /// @return `true` if empty, otherwise `false`.
    inline bool JsonObject::empty() const noexcept
    {
        return entries_.empty();
    }

    /// @brief Returns the number of entries stored in the object.
    /// @return Entry count.
    inline std::size_t JsonObject::size() const noexcept
    {
        return entries_.size();
    }

    /// @brief Reserves storage for at least @p capacity entries.
    /// @param[in] capacity Minimum number of entries to reserve.
    inline void JsonObject::reserve(std::size_t capacity)
    {
        entries_.reserve(capacity);
    }

    /// @brief Removes all entries from the object.
    inline void JsonObject::clear() noexcept
    {
        entries_.clear();
    }

    /// @brief Returns a mutable iterator to the first entry.
    /// @return Iterator pointing to the beginning of `entries_`.
    inline JsonObject::iterator JsonObject::begin() noexcept
    {
        return entries_.begin();
    }

    /// @brief Returns a mutable past-the-end iterator.
    /// @return Iterator pointing past the last entry of `entries_`.
    inline JsonObject::iterator JsonObject::end() noexcept
    {
        return entries_.end();
    }

    /// @brief Returns a const iterator to the first entry.
    /// @return Const iterator pointing to the beginning of `entries_`.
    inline JsonObject::const_iterator JsonObject::begin() const noexcept
    {
        return entries_.begin();
    }

    /// @brief Returns a const past-the-end iterator.
    /// @return Const iterator pointing past the last entry of `entries_`.
    inline JsonObject::const_iterator JsonObject::end() const noexcept
    {
        return entries_.end();
    }

    /// @endcond

    /// @brief Parses a UTF-8 RFC 8259 JSON document with a maximum nesting depth of 64.
    /// @param[in] input UTF-8 JSON text to parse.
    /// @return Parsed `JsonValue` tree.
    /// @throws JsonParseException On syntax errors, lone surrogates, raw control characters, or trailing text.
    [[nodiscard]] JsonValue parse_json(std::string_view input);

    /// @brief Validates UTF-8 RFC 8259 JSON syntax without constructing a DOM tree.
    /// @param[in] input UTF-8 JSON text to validate.
    /// @throws JsonParseException On syntax errors, lone surrogates, raw control characters, or trailing text.
    void validate_json(std::string_view input);

    /// @brief Serializes a `JsonValue` tree to compact UTF-8 JSON.
    /// @param[in] value JSON value to serialize.
    /// @return Compact UTF-8 JSON string representation.
    [[nodiscard]] std::string to_json_string(const JsonValue& value);

    /// @brief Formats a JSON string literal including surrounding quotes and RFC 8259 escapes.
    /// @param[in] input Raw UTF-8 string text.
    /// @return Quoted and escaped JSON string literal.
    [[nodiscard]] std::string json_escape_string(std::string_view input);

    /// @brief Formats a finite double using a locale-independent shortest round-trip representation.
    /// @param[in] value Finite double-precision number to format.
    /// @return Decimal string representation suitable for JSON output.
    [[nodiscard]] std::string format_json_double(double value);

    /// @brief Formats a finite float using a locale-independent shortest round-trip representation.
    /// @param[in] value Finite single-precision number to format.
    /// @return Decimal string representation suitable for JSON output.
    [[nodiscard]] std::string format_json_float(float value);

}  // namespace vivarium
