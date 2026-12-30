/// @file vivarium.hpp
/// @brief Zero-dependency C++20 header-only wrapper over the `vivarium_ffi` Poll C99 ABI.

#pragma once

#include <vivarium_ffi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

/// @brief Vivarium C++20 host runtime namespace wrapping `vivarium_ffi`.
namespace vivarium {

/// @brief JSON-RPC error code for missing or invalid authentication credentials.
inline constexpr int32_t kErrUnauthorized = -32001;
/// @brief JSON-RPC error code for contract or domain validation failures.
inline constexpr int32_t kErrValidation = -32002;
/// @brief JSON-RPC error code for requests aborted by `$/cancelRequest`.
inline constexpr int32_t kErrCancelled = -32003;
/// @brief JSON-RPC error code for failed transaction begin, commit, or rollback callbacks.
inline constexpr int32_t kErrTransactionAborted = -32004;
/// @brief JSON-RPC error code for invalid or out-of-bounds shared-memory descriptors.
inline constexpr int32_t kErrSharedMemory = -32005;
/// @brief JSON-RPC 2.0 error code when no handler matches the requested method name.
inline constexpr int32_t kErrMethodNotFound = -32601;
/// @brief JSON-RPC 2.0 error code when request parameters fail schema decoding.
inline constexpr int32_t kErrInvalidParams = -32602;
/// @brief JSON-RPC 2.0 error code for unhandled host-side exceptions or failures.
inline constexpr int32_t kErrInternal = -32603;

/// @brief Encodes raw bytes using the RFC 4648 standard Base64 alphabet with `=` padding.
/// @param[in] data Input byte span to encode.
/// @return Base64-encoded ASCII string whose length is a multiple of 4.
inline std::string base64_encode(std::span<const uint8_t> data) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i < data.size()) {
        // Pack up to three 8-bit bytes into four 6-bit symbols, zero-filling absent bytes.
        const uint8_t b0 = data[i];
        const bool has1 = (i + 1) < data.size();
        const bool has2 = (i + 2) < data.size();
        const uint8_t b1 = has1 ? data[i + 1] : 0;
        const uint8_t b2 = has2 ? data[i + 2] : 0;
        out.push_back(kTable[(b0 >> 2) & 0x3f]);
        out.push_back(kTable[((b0 & 0x03) << 4) | ((b1 >> 4) & 0x0f)]);
        // Emit '=' for missing trailing octets so output length stays a multiple of 4.
        out.push_back(has1 ? kTable[((b1 & 0x0f) << 2) | ((b2 >> 6) & 0x03)] : '=');
        out.push_back(has2 ? kTable[b2 & 0x3f] : '=');
        i += 3;
    }
    return out;
}

/// @brief Decodes an RFC 4648 standard Base64 string with strict padding validation.
/// @param[in] input Base64-encoded text (ASCII whitespace is ignored before decoding).
/// @return Decoded raw byte vector.
inline std::vector<uint8_t> base64_decode(std::string_view input) {
    auto decode_char = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    // Strip ASCII whitespace first so line-wrapped payloads decode cleanly.
    std::string clean;
    clean.reserve(input.size());
    for (unsigned char c : input) {
        if (!std::isspace(c)) clean.push_back(static_cast<char>(c));
    }
    if (clean.empty()) return {};
    if ((clean.size() % 4) != 0) throw std::runtime_error("invalid base64 length");
    std::vector<uint8_t> out;
    out.reserve((clean.size() / 4) * 3);
    for (size_t i = 0; i < clean.size(); i += 4) {
        int c0 = decode_char(static_cast<unsigned char>(clean[i]));
        int c1 = decode_char(static_cast<unsigned char>(clean[i + 1]));
        if (c0 < 0 || c1 < 0) throw std::runtime_error("invalid base64 character");
        bool p2 = clean[i + 2] == '=';
        bool p3 = clean[i + 3] == '=';
        // Padding is only valid as trailing '=' or '=='; '=<char>' is malformed.
        if (p2 && !p3) throw std::runtime_error("invalid base64 padding");
        int c2 = p2 ? 0 : decode_char(static_cast<unsigned char>(clean[i + 2]));
        int c3 = p3 ? 0 : decode_char(static_cast<unsigned char>(clean[i + 3]));
        if (c2 < 0 || c3 < 0) throw std::runtime_error("invalid base64 character");
        // Reconstruct 1, 2, or 3 output bytes depending on which padding slots are present.
        out.push_back(static_cast<uint8_t>((c0 << 2) | (c1 >> 4)));
        if (!p2) out.push_back(static_cast<uint8_t>(((c1 & 0x0f) << 4) | (c2 >> 2)));
        if (!p3) out.push_back(static_cast<uint8_t>(((c2 & 0x03) << 6) | c3));
    }
    return out;
}

/// @brief Lightweight C++20 result type compatible without C++23 `std::expected`.
/// @tparam T Success value type.
/// @tparam E Error value type.
template <typename T, typename E>
class Expected {
public:
    /// @brief Constructs a successful `Expected` holding `value`.
    /// @param[in] value Success payload moved into storage.
    Expected(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    /// @brief Constructs a failed `Expected` holding `error`.
    /// @param[in] error Error payload moved into storage.
    /// @return `Expected` in the error state.
    static Expected err(E error) {
        Expected out(std::in_place_index<1>, std::move(error));
        return out;
    }
    /// @brief Reports whether this instance holds a success value.
    /// @retval true Holds a `T` value.
    /// @retval false Holds an `E` error.
    [[nodiscard]] bool has_value() const noexcept { return storage_.index() == 0; }
    /// @brief Contextual boolean conversion equivalent to `has_value()`.
    /// @retval true Holds a `T` value.
    /// @retval false Holds an `E` error.
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
    /// @brief Returns a mutable reference to the stored success value.
    /// @return Mutable reference to `T` (throws `std::bad_variant_access` on error state).
    T& value() { return std::get<0>(storage_); }
    /// @brief Returns a const reference to the stored success value.
    /// @return Const reference to `T` (throws `std::bad_variant_access` on error state).
    const T& value() const { return std::get<0>(storage_); }
    /// @brief Returns a mutable reference to the stored error value.
    /// @return Mutable reference to `E` (throws `std::bad_variant_access` on value state).
    E& error() { return std::get<1>(storage_); }
    /// @brief Returns a const reference to the stored error value.
    /// @return Const reference to `E` (throws `std::bad_variant_access` on value state).
    const E& error() const { return std::get<1>(storage_); }

private:
    /// @brief Internal tagged constructor selecting either value (0) or error (1) slot.
    /// @tparam I Active `std::variant` alternative index.
    /// @tparam U Deduced forwarded payload type.
    /// @param[in] tag Compile-time alternative selector.
    /// @param[in] v Payload forwarded into the selected alternative.
    template <size_t I, typename U>
    explicit Expected(std::in_place_index_t<I> tag, U&& v)
        : storage_(tag, std::forward<U>(v)) {}
    /// @brief Discriminated storage holding either `T` (index 0) or `E` (index 1).
    std::variant<T, E> storage_;
};

/// @brief Partial specialization of `Expected` for void success results.
/// @tparam E Error value type.
template <typename E>
class Expected<void, E> {
public:
    /// @brief Constructs a successful empty `Expected<void, E>`.
    Expected() = default;
    /// @brief Constructs a failed `Expected<void, E>` holding `error`.
    /// @param[in] error Error payload moved into storage.
    /// @return `Expected` in the error state.
    static Expected err(E error) {
        Expected out;
        out.err_ = std::move(error);
        return out;
    }
    /// @brief Reports whether no error is stored.
    /// @retval true Represents success.
    /// @retval false Holds an `E` error.
    [[nodiscard]] bool has_value() const noexcept { return !err_.has_value(); }
    /// @brief Contextual boolean conversion equivalent to `has_value()`.
    /// @retval true Represents success.
    /// @retval false Holds an `E` error.
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
    /// @brief Returns a mutable reference to the stored error value.
    /// @return Mutable reference to `E` (undefined if `has_value()` is true).
    E& error() { return *err_; }
    /// @brief Returns a const reference to the stored error value.
    /// @return Const reference to `E` (undefined if `has_value()` is true).
    const E& error() const { return *err_; }

private:
    /// @brief Engaged when representing failure; empty on success.
    std::optional<E> err_;
};

/// @brief Minimal self-contained UTF-8 JSON value, parser, and serializer (zero third-party deps).
/// @details Stores `int64_t`, `uint64_t`, and `double` distinctly to preserve full 64-bit integer precision.
class Json {
public:
    /// @brief Ordered list of JSON values.
    using Array = std::vector<Json>;
    /// @brief String-keyed JSON object map with deterministic sorted serialization order.
    using Object = std::map<std::string, Json>;

    /// @brief Constructs a JSON `null` value.
    Json() : data_(std::monostate{}) {}
    /// @brief Constructs a JSON `null` value from `std::nullptr_t`.
    Json(std::nullptr_t) : data_(std::monostate{}) {}
    /// @brief Constructs a JSON boolean value.
    /// @param[in] b Boolean value.
    Json(bool b) : data_(b) {}
    /// @brief Constructs a JSON signed integer value widened to `int64_t`.
    /// @param[in] n 32-bit signed integer.
    Json(int32_t n) : data_(static_cast<int64_t>(n)) {}
    /// @brief Constructs a JSON signed 64-bit integer value without precision loss.
    /// @param[in] n 64-bit signed integer.
    Json(int64_t n) : data_(n) {}
    /// @brief Constructs a JSON unsigned integer value widened to `uint64_t`.
    /// @param[in] n 32-bit unsigned integer.
    Json(uint32_t n) : data_(static_cast<uint64_t>(n)) {}
    /// @brief Constructs a JSON unsigned 64-bit integer value without precision loss.
    /// @param[in] n 64-bit unsigned integer.
    Json(uint64_t n) : data_(n) {}
    /// @brief Constructs a JSON floating-point number value.
    /// @param[in] n IEEE-754 double-precision value.
    Json(double n) : data_(n) {}
    /// @brief Constructs a JSON string value.
    /// @param[in] s UTF-8 string moved into storage.
    Json(std::string s) : data_(std::move(s)) {}
    /// @brief Constructs a JSON string value from a C string (`nullptr` becomes empty string).
    /// @param[in] s Optional NUL-terminated UTF-8 string pointer.
    Json(const char* s) : data_(std::string(s ? s : "")) {}
    /// @brief Constructs a JSON array value.
    /// @param[in] a Array elements moved into storage.
    Json(Array a) : data_(std::move(a)) {}
    /// @brief Constructs a JSON object value.
    /// @param[in] o Object entries moved into storage.
    Json(Object o) : data_(std::move(o)) {}

    /// @brief Reports whether this value is `null`.
    /// @return `true` if the active alternative is `std::monostate`.
    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::monostate>(data_); }
    /// @brief Reports whether this value is a boolean.
    /// @return `true` if the active alternative is `bool`.
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }
    /// @brief Reports whether this value is stored as an exact `int64_t`.
    /// @return `true` if the active alternative is `int64_t`.
    [[nodiscard]] bool is_i64() const noexcept { return std::holds_alternative<int64_t>(data_); }
    /// @brief Reports whether this value is stored as an exact `uint64_t`.
    /// @return `true` if the active alternative is `uint64_t`.
    [[nodiscard]] bool is_u64() const noexcept { return std::holds_alternative<uint64_t>(data_); }
    /// @brief Reports whether this value is stored as an IEEE-754 `double`.
    /// @return `true` if the active alternative is `double`.
    [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(data_); }
    /// @brief Reports whether this value holds any numeric alternative (`int64_t`, `uint64_t`, or `double`).
    /// @return `true` if numeric.
    [[nodiscard]] bool is_number() const noexcept { return is_i64() || is_u64() || is_double(); }
    /// @brief Reports whether this value is a UTF-8 string.
    /// @return `true` if the active alternative is `std::string`.
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }
    /// @brief Reports whether this value is a JSON array.
    /// @return `true` if the active alternative is `Array`.
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<Array>(data_); }
    /// @brief Reports whether this value is a JSON object.
    /// @return `true` if the active alternative is `Object`.
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<Object>(data_); }

    /// @brief Extracts the stored boolean value.
    /// @return Boolean value (throws `std::bad_variant_access` if not a boolean).
    [[nodiscard]] bool as_bool() const { return std::get<bool>(data_); }
    /// @brief Converts any numeric JSON alternative to `double`.
    /// @return Numeric value as `double` (may lose precision above 2^53 for 64-bit integers).
    [[nodiscard]] double as_double() const {
        if (const auto* d = std::get_if<double>(&data_)) return *d;
        if (const auto* i = std::get_if<int64_t>(&data_)) return static_cast<double>(*i);
        if (const auto* u = std::get_if<uint64_t>(&data_)) return static_cast<double>(*u);
        throw std::runtime_error("JSON value is not a number");
    }
    /// @brief Converts a numeric JSON value to `int64_t` with exact-integer and range checks.
    /// @return Exact `int64_t` value (throws for fractional or out-of-range doubles).
    [[nodiscard]] int64_t as_i64() const {
        if (const auto* i = std::get_if<int64_t>(&data_)) return *i;
        if (const auto* u = std::get_if<uint64_t>(&data_)) {
            if (*u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                throw std::runtime_error("JSON unsigned integer overflows int64_t");
            }
            return static_cast<int64_t>(*u);
        }
        if (const auto* d = std::get_if<double>(&data_)) {
            // 9223372036854775808.0 is exactly 2^63; reject non-finite, fractional, or out-of-range doubles.
            if (!std::isfinite(*d) || std::trunc(*d) != *d ||
                *d < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
                *d >= 9223372036854775808.0) {
                throw std::runtime_error("JSON floating-point value is not an exact in-range int64_t");
            }
            return static_cast<int64_t>(*d);
        }
        throw std::runtime_error("JSON value is not an integer");
    }
    /// @brief Converts a numeric JSON value to `uint64_t` with exact-integer and sign checks.
    /// @return Exact `uint64_t` value (throws for fractional, negative, or out-of-range doubles).
    [[nodiscard]] uint64_t as_u64() const {
        if (const auto* u = std::get_if<uint64_t>(&data_)) return *u;
        if (const auto* i = std::get_if<int64_t>(&data_)) {
            if (*i < 0) throw std::runtime_error("JSON negative integer cannot convert to uint64_t");
            return static_cast<uint64_t>(*i);
        }
        if (const auto* d = std::get_if<double>(&data_)) {
            // 18446744073709551616.0 is exactly 2^64; reject non-finite, fractional, or out-of-range doubles.
            if (!std::isfinite(*d) || std::trunc(*d) != *d || *d < 0.0 ||
                *d >= 18446744073709551616.0) {
                throw std::runtime_error("JSON floating-point value is not an exact in-range uint64_t");
            }
            return static_cast<uint64_t>(*d);
        }
        throw std::runtime_error("JSON value is not an unsigned integer");
    }
    /// @brief Returns a const reference to the stored UTF-8 string.
    /// @return String value (throws `std::bad_variant_access` if not a string).
    [[nodiscard]] const std::string& as_string() const { return std::get<std::string>(data_); }
    /// @brief Returns a const reference to the stored array.
    /// @return Array value (throws `std::bad_variant_access` if not an array).
    [[nodiscard]] const Array& as_array() const { return std::get<Array>(data_); }
    /// @brief Returns a const reference to the stored object map.
    /// @return Const object map (throws `std::bad_variant_access` if not an object).
    [[nodiscard]] const Object& as_object() const { return std::get<Object>(data_); }
    /// @brief Returns a mutable reference to the stored object map.
    /// @return Mutable object map (throws `std::bad_variant_access` if not an object).
    [[nodiscard]] Object& as_object_mut() { return std::get<Object>(data_); }

    /// @brief Checks whether this value is an object containing `key`.
    /// @param[in] key Property name to look up.
    /// @retval true Value is an object and contains `key`.
    /// @retval false Value is not an object or `key` is absent.
    [[nodiscard]] bool contains(const std::string& key) const {
        if (!is_object()) return false;
        return as_object().find(key) != as_object().end();
    }
    /// @brief Looks up a required object property by key.
    /// @param[in] key Property name to retrieve.
    /// @return Const reference to the mapped `Json` value (throws if absent or non-object).
    [[nodiscard]] const Json& at(const std::string& key) const {
        return as_object().at(key);
    }

    /// @brief Creates an empty JSON object.
    /// @return Empty `Json` object.
    [[nodiscard]] static Json object() { return Json(Object{}); }
    /// @brief Creates an empty JSON array.
    /// @return Empty `Json` array.
    [[nodiscard]] static Json array() { return Json(Array{}); }

    /// @brief Serializes this value into compact UTF-8 JSON text.
    /// @return Compact JSON string.
    [[nodiscard]] std::string dump() const {
        std::string out;
        dump_into(out);
        return out;
    }

    /// @brief Parses a strict UTF-8 JSON document with no trailing garbage allowed.
    /// @param[in] input JSON source text.
    /// @return Parsed `Json` value preserving exact `int64_t` and `uint64_t` integers.
    [[nodiscard]] static Json parse(std::string_view input) {
        Parser p{input, 0};
        p.skip_ws();
        Json v = p.parse_value();
        p.skip_ws();
        if (p.pos != input.size()) {
            throw std::runtime_error("trailing characters in JSON");
        }
        return v;
    }

private:
    /// @brief Variant storing exact JSON runtime representation including distinct 64-bit integer types.
    std::variant<std::monostate, bool, int64_t, uint64_t, double, std::string, Array, Object> data_;

    /// @brief Appends `s` wrapped in double quotes with JSON control-character escaping.
    /// @param[in,out] out Destination output buffer.
    /// @param[in] s Raw UTF-8 string to escape.
    static void append_escaped(std::string& out, const std::string& s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        static constexpr char kHex[] = "0123456789abcdef";
                        out += "\\u00";
                        out.push_back(kHex[(c >> 4) & 0xf]);
                        out.push_back(kHex[c & 0xf]);
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }

    /// @brief Recursively serializes this value into `out`.
    /// @param[in,out] out Destination output buffer.
    void dump_into(std::string& out) const {
        if (is_null()) {
            out += "null";
        } else if (is_bool()) {
            out += as_bool() ? "true" : "false";
        } else if (const auto* i = std::get_if<int64_t>(&data_)) {
            out += std::to_string(*i);
        } else if (const auto* u = std::get_if<uint64_t>(&data_)) {
            out += std::to_string(*u);
        } else if (const auto* d = std::get_if<double>(&data_)) {
            if (!std::isfinite(*d)) {
                // RFC 8259 forbids NaN/Infinity tokens, so map non-finite doubles to null.
                out += "null";
            } else {
                // Format floats without depending on global LC_NUMERIC (e.g. de_DE comma decimals).
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
                char buf[64];
                auto [end_p, ec] = std::to_chars(buf, buf + sizeof(buf), *d);
                if (ec == std::errc{}) {
                    out.append(buf, static_cast<size_t>(end_p - buf));
                } else {
                    std::ostringstream oss;
                    oss.imbue(std::locale::classic());
                    oss.precision(17);
                    oss << *d;
                    out += oss.str();
                }
#else
                // Apple Clang libc++ lacks double std::to_chars on older Xcode toolchains.
                std::ostringstream oss;
                oss.imbue(std::locale::classic());
                oss.precision(17);
                oss << *d;
                out += oss.str();
#endif
            }
        } else if (is_string()) {
            append_escaped(out, as_string());
        } else if (is_array()) {
            out.push_back('[');
            const auto& arr = as_array();
            for (size_t idx = 0; idx < arr.size(); ++idx) {
                if (idx > 0) out.push_back(',');
                arr[idx].dump_into(out);
            }
            out.push_back(']');
        } else {
            out.push_back('{');
            bool first = true;
            for (const auto& [k, v] : as_object()) {
                if (!first) out.push_back(',');
                first = false;
                append_escaped(out, k);
                out.push_back(':');
                v.dump_into(out);
            }
            out.push_back('}');
        }
    }

    /// @brief Recursive-descent parser cursor over a UTF-8 JSON `std::string_view`.
    struct Parser {
        /// @brief Maximum nested array/object depth permitted before throwing.
        static constexpr size_t kMaxDepth = 256;
        /// @brief Complete JSON input slice being parsed.
        std::string_view src;
        /// @brief Current byte offset within `src`.
        size_t pos;
        /// @brief Current recursion depth across nested arrays and objects.
        size_t depth = 0;

        /// @brief RAII guard incrementing parser nesting depth and rejecting excessive recursion.
        struct DepthGuard {
            /// @brief Active recursion depth counter owned by the enclosing `Parser`.
            size_t& d;
            /// @brief Enters one nesting level and throws if `kMaxDepth` is exceeded.
            /// @param[in,out] cur Reference to `Parser::depth`.
            explicit DepthGuard(size_t& cur) : d(cur) {
                if (++d > kMaxDepth) {
                    throw std::runtime_error("JSON maximum nesting depth exceeded");
                }
            }
            /// @brief Leaves the nesting level upon scope exit.
            ~DepthGuard() { --d; }
        };

        /// @brief Advances `pos` past RFC 8259 whitespace (` `, `\t`, `\n`, `\r`).
        void skip_ws() {
            while (pos < src.size()) {
                char ch = src[pos];
                if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                    ++pos;
                } else {
                    break;
                }
            }
        }
        /// @brief Returns the byte at `pos` without consuming it, or `'\0'` at end-of-input.
        /// @return Current lookahead byte or NUL sentinel.
        char peek() const { return pos < src.size() ? src[pos] : '\0'; }
        /// @brief Consumes and returns the next byte, throwing on unexpected end-of-input.
        /// @return Consumed byte.
        char take() {
            if (pos >= src.size()) throw std::runtime_error("unexpected end of JSON");
            return src[pos++];
        }
        /// @brief Consumes the next byte and verifies it equals `c`.
        /// @param[in] c Expected delimiter or syntax character.
        void expect(char c) {
            if (take() != c) throw std::runtime_error(std::string("expected '") + c + "' in JSON");
        }
        /// @brief Consumes and verifies an exact literal token such as `true`, `false`, or `null`.
        /// @param[in] lit Expected literal text.
        void expect_literal(std::string_view lit) {
            if (pos + lit.size() > src.size() || src.substr(pos, lit.size()) != lit) {
                throw std::runtime_error(std::string("invalid JSON literal, expected ") + std::string(lit));
            }
            pos += lit.size();
        }
        /// @brief Parses any JSON value starting at the current non-whitespace position.
        /// @return Parsed `Json` node.
        Json parse_value() {
            skip_ws();
            char c = peek();
            if (c == '{') return parse_object();
            if (c == '[') return parse_array();
            if (c == '"') return Json(parse_string());
            if (c == 't') {
                expect_literal("true");
                return Json(true);
            }
            if (c == 'f') {
                expect_literal("false");
                return Json(false);
            }
            if (c == 'n') {
                expect_literal("null");
                return Json(nullptr);
            }
            return parse_number();
        }
        /// @brief Encodes a Unicode scalar value as 1..4 UTF-8 bytes appended to `out`.
        /// @param[in,out] out Destination UTF-8 string.
        /// @param[in] cp Unicode code point.
        static void append_utf8(std::string& out, uint32_t cp) {
            if (cp <= 0x7f) {
                out.push_back(static_cast<char>(cp));
            } else if (cp <= 0x7ff) {
                out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
            } else if (cp <= 0xffff) {
                out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
            } else {
                out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
            }
        }
        /// @brief Parses exactly four hexadecimal digits following a `\u` escape.
        /// @return 16-bit code unit value in `[0x0000, 0xFFFF]`.
        uint32_t parse_hex4() {
            uint32_t val = 0;
            for (int i = 0; i < 4; ++i) {
                char ch = take();
                val <<= 4;
                if (ch >= '0' && ch <= '9') val |= static_cast<uint32_t>(ch - '0');
                else if (ch >= 'a' && ch <= 'f') val |= static_cast<uint32_t>(10 + ch - 'a');
                else if (ch >= 'A' && ch <= 'F') val |= static_cast<uint32_t>(10 + ch - 'A');
                else throw std::runtime_error("invalid \\u hex escape");
            }
            return val;
        }
        /// @brief Parses a quoted JSON string including escape sequences and UTF-16 surrogate pairs.
        /// @return Decoded UTF-8 string without surrounding quotes.
        std::string parse_string() {
            expect('"');
            std::string out;
            while (pos < src.size()) {
                char c = take();
                if (c == '"') return out;
                if (c == '\\') {
                    char e = take();
                    switch (e) {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u': {
                            uint32_t cp = parse_hex4();
                            if (cp >= 0xdc00 && cp <= 0xdfff) {
                                throw std::runtime_error("unexpected lone UTF-16 low surrogate in JSON string");
                            }
                            // Combine UTF-16 high surrogate (0xD800..0xDBFF) only with a valid low
                            // surrogate (0xDC00..0xDFFF) before subtracting 0xDC00 to avoid underflow.
                            if (cp >= 0xd800 && cp <= 0xdbff) {
                                if (pos + 2 > src.size() || src[pos] != '\\' || src[pos + 1] != 'u') {
                                    throw std::runtime_error("missing UTF-16 low surrogate in JSON string");
                                }
                                pos += 2;
                                uint32_t low = parse_hex4();
                                if (low < 0xdc00 || low > 0xdfff) {
                                    throw std::runtime_error("invalid UTF-16 low surrogate in JSON string");
                                }
                                cp = 0x10000 + (((cp - 0xd800) << 10) | (low - 0xdc00));
                            }
                            append_utf8(out, cp);
                            break;
                        }
                        default: throw std::runtime_error("invalid JSON escape");
                    }
                } else {
                    if (static_cast<unsigned char>(c) < 0x20) {
                        throw std::runtime_error("unescaped control character in JSON string");
                    }
                    out.push_back(c);
                }
            }
            throw std::runtime_error("unterminated JSON string");
        }
        /// @brief Parses a JSON number, storing exact `int64_t` or `uint64_t` before falling back to `double`.
        /// @return Parsed numeric `Json` value.
        Json parse_number() {
            size_t start = pos;
            bool negative = false;
            if (peek() == '-') {
                negative = true;
                ++pos;
            }
            size_t int_start = pos;
            if (peek() == '0') {
                ++pos;
                if (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) {
                    throw std::runtime_error("leading zeros are not allowed in JSON numbers");
                }
            } else {
                while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
            }
            if (pos == int_start) {
                throw std::runtime_error("invalid JSON number");
            }
            bool is_float = false;
            if (peek() == '.') {
                is_float = true;
                ++pos;
                size_t frac_start = pos;
                while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
                if (pos == frac_start) {
                    throw std::runtime_error("invalid JSON fractional number");
                }
            }
            if (peek() == 'e' || peek() == 'E') {
                is_float = true;
                ++pos;
                if (peek() == '+' || peek() == '-') ++pos;
                size_t exp_start = pos;
                while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
                if (pos == exp_start) {
                    throw std::runtime_error("invalid JSON exponent");
                }
            }
            std::string_view tok = src.substr(start, pos - start);
            // Parse non-fractional tokens with std::from_chars first so values outside double's
            // exact 2^53 integer range keep full 64-bit precision (signed, then unsigned).
            if (!is_float) {
                int64_t ival = 0;
                auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), ival);
                if (ec == std::errc{} && ptr == tok.data() + tok.size()) {
                    return Json(ival);
                }
                if (!negative) {
                    uint64_t uval = 0;
                    auto [uptr, uec] = std::from_chars(tok.data(), tok.data() + tok.size(), uval);
                    if (uec == std::errc{} && uptr == tok.data() + tok.size()) {
                        return Json(uval);
                    }
                }
            }
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
            double dval = 0.0;
            auto [dptr, dec] = std::from_chars(tok.data(), tok.data() + tok.size(), dval);
            if (dptr != tok.data() + tok.size() ||
                (dec != std::errc{} && !(dec == std::errc::result_out_of_range && dval == 0.0)) ||
                !std::isfinite(dval)) {
                throw std::runtime_error("invalid JSON floating-point token");
            }
            return Json(dval);
#else
            // Fallback using classic C locale for Apple Clang toolchains without double from_chars.
            std::istringstream iss{std::string(tok)};
            iss.imbue(std::locale::classic());
            double dval = 0.0;
            if (!(iss >> dval) || iss.peek() != std::char_traits<char>::eof() || !std::isfinite(dval)) {
                throw std::runtime_error("invalid JSON floating-point token");
            }
            return Json(dval);
#endif
        }
        /// @brief Parses a bracketed comma-separated JSON array.
        /// @return `Json` array value.
        Json parse_array() {
            DepthGuard guard(depth);
            expect('[');
            Array arr;
            skip_ws();
            if (peek() == ']') {
                ++pos;
                return Json(std::move(arr));
            }
            while (true) {
                arr.push_back(parse_value());
                skip_ws();
                if (peek() == ']') {
                    ++pos;
                    return Json(std::move(arr));
                }
                expect(',');
            }
        }
        /// @brief Parses a braced comma-separated JSON object.
        /// @return `Json` object value.
        Json parse_object() {
            DepthGuard guard(depth);
            expect('{');
            Object obj;
            skip_ws();
            if (peek() == '}') {
                ++pos;
                return Json(std::move(obj));
            }
            while (true) {
                skip_ws();
                std::string key = parse_string();
                skip_ws();
                expect(':');
                obj[std::move(key)] = parse_value();
                skip_ws();
                if (peek() == '}') {
                    ++pos;
                    return Json(std::move(obj));
                }
                expect(',');
            }
        }
    };
};

/// @brief Structured JSON-RPC 2.0 error returned from host handlers.
struct RpcError {
    /// @brief JSON-RPC 2.0 or Vivarium error code.
    int32_t code = kErrInternal;
    /// @brief Human-readable error message sent to the caller.
    std::string message;
    /// @brief Optional pre-serialized JSON error payload.
    std::optional<std::string> data_json;

    /// @brief Constructs an `RpcError` from explicit fields.
    /// @param[in] c JSON-RPC error code.
    /// @param[in] msg Human-readable message.
    /// @param[in] data Optional pre-serialized JSON payload.
    /// @return Constructed `RpcError`.
    static RpcError make(int32_t c, std::string msg, std::optional<std::string> data = std::nullopt) {
        return RpcError{c, std::move(msg), std::move(data)};
    }
    /// @brief Constructs a validation/domain error (`kErrValidation`) with structured JSON payload.
    /// @param[in] msg Human-readable validation message.
    /// @param[in] payload Structured error payload serialized via `Json::dump()`.
    /// @return Constructed `RpcError`.
    static RpcError domain(const std::string& msg, const Json& payload) {
        return RpcError{kErrValidation, msg, payload.dump()};
    }
    /// @brief Constructs a standard cancellation error (`kErrCancelled`).
    /// @return Constructed cancellation `RpcError`.
    static RpcError cancelled() {
        return RpcError{kErrCancelled, "operation cancelled", std::nullopt};
    }
};

/// @brief Wire descriptor for a zero-copy shared-memory byte buffer.
struct BlobRef {
    /// @brief Unique host-assigned lease identifier.
    std::string lease_id;
    /// @brief OS backing mapping kind (file mapping or named section).
    std::string map_kind;
    /// @brief OS object name or filesystem path for mapping the region.
    std::string map_path;
    /// @brief Byte offset of the buffer within the backing mapping.
    int64_t offset_bytes = 0;
    /// @brief Logical byte length of the buffer.
    int64_t byte_length = 0;
    /// @brief Indicates whether clients must map the region read-only.
    bool read_only = false;
    /// @brief Indicates whether the lease is reclaimed when its owning session disconnects.
    bool session_owned = false;

    /// @brief Serializes this descriptor to its camelCase JSON wire object.
    /// @return JSON object representation.
    Json to_json() const {
        Json::Object o;
        o["leaseId"] = Json(lease_id);
        o["mapKind"] = Json(map_kind);
        o["mapPath"] = Json(map_path);
        o["offsetBytes"] = Json(offset_bytes);
        o["byteLength"] = Json(byte_length);
        o["readOnly"] = Json(read_only);
        o["sessionOwned"] = Json(session_owned);
        return Json(std::move(o));
    }
    /// @brief Deserializes a `BlobRef` from its camelCase JSON wire object.
    /// @param[in] j Source JSON object.
    /// @return Parsed `BlobRef`.
    static BlobRef from_json(const Json& j) {
        return BlobRef{
            j.at("leaseId").as_string(),
            j.at("mapKind").as_string(),
            j.at("mapPath").as_string(),
            j.at("offsetBytes").as_i64(),
            j.at("byteLength").as_i64(),
            j.at("readOnly").as_bool(),
            j.contains("sessionOwned") ? j.at("sessionOwned").as_bool() : false,
        };
    }
};

/// @brief Wire descriptor for a DLPack-aligned N-dimensional shared-memory tensor.
struct TensorRef {
    /// @brief Backing shared-memory byte buffer descriptor.
    BlobRef blob;
    /// @brief Element type tag (for example `"f32"`).
    std::string dtype;
    /// @brief Element count along each tensor dimension.
    std::vector<int64_t> shape;
    /// @brief Byte stride between consecutive elements along each dimension.
    std::vector<int64_t> byte_strides;

    /// @brief Serializes this descriptor to its camelCase JSON wire object.
    /// @return JSON object representation.
    Json to_json() const {
        Json::Object o;
        o["blob"] = blob.to_json();
        o["dtype"] = Json(dtype);
        Json::Array sh;
        for (int64_t d : shape) sh.emplace_back(d);
        o["shape"] = Json(std::move(sh));
        Json::Array st;
        for (int64_t s : byte_strides) st.emplace_back(s);
        o["byteStrides"] = Json(std::move(st));
        return Json(std::move(o));
    }
    /// @brief Deserializes a `TensorRef` from its camelCase JSON wire object.
    /// @param[in] j Source JSON object.
    /// @return Parsed `TensorRef`.
    static TensorRef from_json(const Json& j) {
        TensorRef r;
        r.blob = BlobRef::from_json(j.at("blob"));
        r.dtype = j.at("dtype").as_string();
        for (const auto& d : j.at("shape").as_array()) r.shape.push_back(d.as_i64());
        for (const auto& s : j.at("byteStrides").as_array()) r.byte_strides.push_back(s.as_i64());
        return r;
    }
};

/// @brief Launch options passed to `Host::run_script`.
struct ScriptOptions {
    /// @brief Filesystem path to the Python script to execute.
    std::string script_path;
    /// @brief Optional override path to the Python interpreter executable.
    std::string python_executable;
    /// @brief Optional application base directory used for Python discovery.
    std::string app_base_directory;
    /// @brief Optional directory added to `PYTHONPATH` for the generated SDK.
    std::string sdk_directory;
    /// @brief Command-line arguments passed to the script.
    std::vector<std::string> args;
    /// @brief Additional environment variable key/value pairs injected into the child process.
    std::vector<std::pair<std::string, std::string>> env;
    /// @brief Execution timeout in milliseconds (`0` disables timeout).
    int64_t timeout_ms = 0;
    /// @brief Optional maximum bytes captured from stdout/stderr (`0` uses runtime default).
    size_t max_captured_output_bytes = 0;
    /// @brief Optional callback invoked on `pump_loop` for each captured stdout/stderr line.
    std::function<void(bool /*is_stderr*/, const std::string& /*line*/)> on_output;
};

/// @brief Exit metadata returned when a supervised Python script terminates.
struct ScriptExitResult {
    /// @brief Child process exit code (or `-1` if host stopped before exit).
    int32_t exit_code = 0;
    /// @brief True if the script was terminated after exceeding `timeout_ms`.
    bool timed_out = false;
    /// @brief True if the script was cancelled or aborted by `Host::stop`.
    bool cancelled = false;
};

/// @brief Copies a native-allocated NUL-terminated string into `std::string` and frees it.
/// @param[in] p Pointer allocated by `vivarium_ffi` (may be `nullptr`).
/// @return Copied string, or empty string if `p` is `nullptr`.
inline std::string take_c_string(char* p) {
    if (!p) return {};
    std::string out(p);
    vivarium_string_free(p);
    return out;
}

/// @brief Throws `std::runtime_error` with the last native error message if `status != VIVARIUM_OK`.
/// @param[in] status Status code returned by a `vivarium_ffi` function.
/// @param[in] op Operation name included in the exception message.
inline void throw_if_err(int32_t status, const char* op) {
    if (status != VIVARIUM_OK) {
        const char* msg = vivarium_last_error_message();
        throw std::runtime_error(std::string(op) + " failed: " + (msg ? msg : "unknown error"));
    }
}

/// @brief Move-only RAII pin keeping a shared-memory byte buffer mapped in memory.
class SharedBlob {
public:
    /// @brief Takes ownership of a native shared-memory pin and view parameters.
    /// @param[in] pin Native pin handle destroyed on destruction.
    /// @param[in] ptr Base address of the mapped byte region.
    /// @param[in] len Logical byte length of the mapping.
    /// @param[in] ro Whether clients treat this mapping as read-only.
    /// @param[in] desc Optional wire descriptor returned by allocation calls.
    SharedBlob(vivarium_shm_pin_t* pin, void* ptr, size_t len, bool ro, std::optional<BlobRef> desc = std::nullopt)
        : pin_(pin), ptr_(ptr), len_(len), read_only_(ro), desc_(std::move(desc)) {}
    /// @brief Releases the underlying `vivarium_shm_pin_t` if still owned.
    ~SharedBlob() {
        if (pin_) vivarium_shm_pin_destroy(pin_);
    }
    /// @brief Deleted copy constructor (unique ownership of the native pin).
    SharedBlob(const SharedBlob&) = delete;
    /// @brief Deleted copy assignment (unique ownership of the native pin).
    SharedBlob& operator=(const SharedBlob&) = delete;
    /// @brief Transfers ownership of the native pin from `o`, leaving `o` empty.
    /// @param[in,out] o Source `SharedBlob` moved from.
    SharedBlob(SharedBlob&& o) noexcept
        : pin_(std::exchange(o.pin_, nullptr)),
          ptr_(std::exchange(o.ptr_, nullptr)),
          len_(std::exchange(o.len_, 0)),
          read_only_(o.read_only_),
          desc_(std::move(o.desc_)) {}
    /// @brief Replaces this blob's owned native pin with `o`, releasing any prior pin.
    /// @param[in,out] o Source `SharedBlob` moved from.
    /// @return Reference to `*this`.
    SharedBlob& operator=(SharedBlob&& o) noexcept {
        if (this != &o) {
            if (pin_) vivarium_shm_pin_destroy(pin_);
            pin_ = std::exchange(o.pin_, nullptr);
            ptr_ = std::exchange(o.ptr_, nullptr);
            len_ = std::exchange(o.len_, 0);
            read_only_ = o.read_only_;
            desc_ = std::move(o.desc_);
        }
        return *this;
    }

    /// @brief Returns a mutable byte view over the pinned shared-memory region.
    /// @return Mutable `std::span<std::byte>` covering `len_` bytes.
    [[nodiscard]] std::span<std::byte> span() noexcept { return {static_cast<std::byte*>(ptr_), len_}; }
    /// @brief Returns a read-only byte view over the pinned shared-memory region.
    /// @return Const `std::span<const std::byte>` covering `len_` bytes.
    [[nodiscard]] std::span<const std::byte> cspan() const noexcept { return {static_cast<const std::byte*>(ptr_), len_}; }
    /// @brief Reports whether clients treat this mapping as read-only.
    /// @return `true` if read-only for clients.
    [[nodiscard]] bool read_only() const noexcept { return read_only_; }
    /// @brief Returns the wire descriptor if this blob was freshly allocated by the host.
    /// @return Optional const reference to `BlobRef`.
    [[nodiscard]] const std::optional<BlobRef>& descriptor() const noexcept { return desc_; }

private:
    /// @brief Owned native pin handle, or `nullptr` after move.
    vivarium_shm_pin_t* pin_ = nullptr;
    /// @brief Base pointer to the mapped shared-memory bytes.
    void* ptr_ = nullptr;
    /// @brief Logical byte length of the mapped region.
    size_t len_ = 0;
    /// @brief Read-only flag surfaced to remote clients.
    bool read_only_ = false;
    /// @brief Optional wire descriptor populated by allocation APIs.
    std::optional<BlobRef> desc_;
};

/// @brief Move-only RAII pin providing a typed `std::span<T>` view over a shared tensor.
/// @tparam T Unmanaged element type matching `TensorRef::dtype`.
template <typename T>
class SharedTensor {
public:
    /// @brief Takes ownership of a native shared-memory pin for a typed tensor.
    /// @param[in] pin Native pin handle destroyed on destruction.
    /// @param[in] ptr Base address of the DLPack-aligned tensor buffer.
    /// @param[in] byte_len Total byte size of the tensor buffer.
    /// @param[in] desc Wire descriptor describing dtype, shape, and byte strides.
    SharedTensor(vivarium_shm_pin_t* pin, void* ptr, size_t byte_len, TensorRef desc)
        : pin_(pin), ptr_(ptr), byte_len_(byte_len), desc_(std::move(desc)) {}
    /// @brief Releases the underlying `vivarium_shm_pin_t` if still owned.
    ~SharedTensor() {
        if (pin_) vivarium_shm_pin_destroy(pin_);
    }
    /// @brief Deleted copy constructor (unique ownership of the native pin).
    SharedTensor(const SharedTensor&) = delete;
    /// @brief Deleted copy assignment (unique ownership of the native pin).
    SharedTensor& operator=(const SharedTensor&) = delete;
    /// @brief Transfers ownership of the native pin from `o`, leaving `o` empty.
    /// @param[in,out] o Source `SharedTensor` moved from.
    SharedTensor(SharedTensor&& o) noexcept
        : pin_(std::exchange(o.pin_, nullptr)),
          ptr_(std::exchange(o.ptr_, nullptr)),
          byte_len_(std::exchange(o.byte_len_, 0)),
          desc_(std::move(o.desc_)) {}
    /// @brief Replaces this tensor's owned native pin with `o`, releasing any prior pin.
    /// @param[in,out] o Source `SharedTensor` moved from.
    /// @return Reference to `*this`.
    SharedTensor& operator=(SharedTensor&& o) noexcept {
        if (this != &o) {
            if (pin_) vivarium_shm_pin_destroy(pin_);
            pin_ = std::exchange(o.pin_, nullptr);
            ptr_ = std::exchange(o.ptr_, nullptr);
            byte_len_ = std::exchange(o.byte_len_, 0);
            desc_ = std::move(o.desc_);
        }
        return *this;
    }

    /// @brief Returns a typed mutable view over the pinned tensor elements.
    /// @return `std::span<T>` of `byte_len_ / sizeof(T)` elements.
    [[nodiscard]] std::span<T> span() noexcept { return {static_cast<T*>(ptr_), byte_len_ / sizeof(T)}; }
    /// @brief Returns the wire descriptor for this tensor.
    /// @return Const reference to `TensorRef`.
    [[nodiscard]] const TensorRef& descriptor() const noexcept { return desc_; }

private:
    /// @brief Owned native pin handle, or `nullptr` after move.
    vivarium_shm_pin_t* pin_ = nullptr;
    /// @brief Base pointer to the DLPack-aligned tensor buffer.
    void* ptr_ = nullptr;
    /// @brief Total byte size of the tensor buffer.
    size_t byte_len_ = 0;
    /// @brief Wire descriptor describing the backing blob, dtype, shape, and strides.
    TensorRef desc_;
};

class Host;

/// @brief Per-request execution context passed to generated C++20 host handlers.
struct RequestContext {
    /// @brief Non-owning pointer to the `Host` dispatching this request.
    Host* host = nullptr;
    /// @brief Unique request identifier used for progress and RPC replies.
    uint64_t req_id = 0;
    /// @brief Active transaction identifier, or `0` outside a transaction.
    uint64_t tx_id = 0;
    /// @brief Calling client session identifier for session-owned SHM allocations.
    uint64_t session_id = 0;
    /// @brief Shared atomic flag flipped to `true` when `$/cancelRequest` arrives.
    std::shared_ptr<std::atomic<bool>> cancelled;

    /// @brief Reports whether cancellation has been requested for this invocation.
    /// @retval true Cancellation flag is present and set.
    /// @retval false Not cancelled.
    [[nodiscard]] bool is_cancelled() const noexcept { return cancelled && cancelled->load(); }
    /// @brief Emits a `$/progress` notification for this request.
    /// @param[in] progress Normalized completion ratio in `[0.0, 1.0]`.
    /// @param[in] message Optional human-readable status message.
    void report_progress(double progress, const std::string& message = "") const;
    /// @brief Allocates a session-owned shared-memory byte blob.
    /// @param[in] byte_len Size of the blob in bytes.
    /// @param[in] read_only If `true`, remote clients map the blob read-only.
    /// @return RAII `SharedBlob` keeping the allocation pinned.
    [[nodiscard]] SharedBlob alloc_blob(size_t byte_len, bool read_only = false) const;
    /// @brief Allocates a session-owned DLPack-aligned shared-memory tensor.
    /// @tparam T Unmanaged element type matching `dtype`.
    /// @param[in] dtype Element type tag (for example `"f32"`).
    /// @param[in] shape Tensor dimensions in elements.
    /// @param[in] read_only If `true`, remote clients map the tensor read-only.
    /// @return RAII `SharedTensor<T>` keeping the allocation pinned.
    template <typename T>
    [[nodiscard]] SharedTensor<T> alloc_tensor(const std::string& dtype, const std::vector<int64_t>& shape, bool read_only = false) const;
    /// @brief Pins an existing shared-memory lease by identifier.
    /// @param[in] lease_id Lease identifier from a wire `BlobRef` or `TensorRef`.
    /// @return RAII `SharedBlob` keeping the referenced lease mapped.
    [[nodiscard]] SharedBlob pin_lease(const std::string& lease_id) const;
};

/// @brief Configuration options passed to the `Host` constructor.
struct HostOptions {
    /// @brief Optional window title published for local session discovery.
    std::string window_title;
    /// @brief Enables filesystem session discovery when `true`.
    bool enable_session_discovery = false;
    /// @brief Optional predicate overriding whether a command method runs on a detached worker.
    std::function<bool(const std::string&)> is_concurrent;
};

/// @brief Optional callbacks invoked for batch and interactive transaction boundaries.
struct TransactionCallbacks {
    /// @brief Invoked on the serial command thread when a transaction begins.
    std::function<void(uint64_t, const std::string&)> on_begin;
    /// @brief Invoked on the serial command thread when a transaction commits.
    std::function<void(uint64_t)> on_commit;
    /// @brief Invoked on the serial command thread when a transaction rolls back.
    std::function<void(uint64_t)> on_rollback;
};

/// @brief Poll-based C++20 host runtime managing IPC, background workers, and script supervision.
class Host {
public:
    /// @brief Request dispatch callback routing decoded method names and JSON params to handlers.
    using DispatcherFn = std::function<Expected<Json, RpcError>(const RequestContext&, const std::string&, const Json&)>;
    /// @brief Predicate reporting whether a method name is a read-only query.
    using IsQueryFn = std::function<bool(const std::string&)>;

    /// @brief Creates the native `vivarium_host_t` handle configured from normalized schema IR.
    /// @param[in] schema_json UTF-8 normalized schema IR JSON string.
    /// @param[in] dispatcher Request handler dispatcher callback.
    /// @param[in] is_query Predicate identifying query methods (dispatched concurrently).
    /// @param[in] opts Optional host configuration options.
    /// @param[in] tx Optional transaction lifecycle callbacks.
    Host(const std::string& schema_json, DispatcherFn dispatcher, IsQueryFn is_query, HostOptions opts = {}, TransactionCallbacks tx = {})
        : dispatcher_(std::move(dispatcher)), is_query_(std::move(is_query)), is_concurrent_(std::move(opts.is_concurrent)), tx_(std::move(tx)) {
        vivarium_host_config_t cfg{};
        cfg.schema_json = schema_json.c_str();
        cfg.window_title = opts.window_title.empty() ? nullptr : opts.window_title.c_str();
        cfg.enable_session_discovery = opts.enable_session_discovery ? 1 : 0;
        cfg.handshake_timeout_ms = 15000;
        throw_if_err(vivarium_host_create(&cfg, &handle_), "vivarium_host_create");
    }

    /// @brief Stops background threads and destroys the native `vivarium_host_t` handle.
    ~Host() {
        stop();
        if (handle_) {
            vivarium_host_destroy(handle_);
            handle_ = nullptr;
        }
    }

    /// @brief Deleted copy constructor (owns native handle and worker threads).
    Host(const Host&) = delete;
    /// @brief Deleted copy assignment (owns native handle and worker threads).
    Host& operator=(const Host&) = delete;

    /// @brief Starts the IPC listener, serial `command_loop` thread, and event `pump_loop` thread.
    void start() {
        throw_if_err(vivarium_host_start(handle_), "vivarium_host_start");
        cmd_thread_ = std::thread([this]() { command_loop(); });
        pump_ = std::thread([this]() { pump_loop(); });
    }

    /// @brief Stops IPC, joins poll and command threads, drains detached workers, and unblocks script waiters.
    void stop() {
        if (stopping_.exchange(true)) return;
        // Signal native wait loop first so pump_loop exits instead of blocking on timeout.
        if (handle_) vivarium_host_stop(handle_);
        if (pump_.joinable()) pump_.join();
        // Wake command_loop to drain queued commands and exit before waiting on detached workers.
        {
            std::lock_guard lock(cmd_mu_);
            cmd_stopped_ = true;
        }
        cmd_cv_.notify_all();
        if (cmd_thread_.joinable()) cmd_thread_.join();
        // Detached worker threads hold raw `this`; wait until every active worker exits.
        std::unique_lock lock(idle_mu_);
        idle_cv_.wait(lock, [this]() { return active_workers_.load() == 0; });
        // Fulfill any pending script waiters if stopped before process exit.
        std::lock_guard slock(script_mu_);
        for (auto& [pid, waiter] : script_waiters_) {
            waiter->done.set_value(ScriptExitResult{-1, false, true});
        }
        script_waiters_.clear();
    }

    /// @brief Returns the active IPC endpoint path.
    /// @return Endpoint string owned by the caller.
    [[nodiscard]] std::string endpoint() const {
        char* p = nullptr;
        throw_if_err(vivarium_host_get_endpoint(handle_, &p), "vivarium_host_get_endpoint");
        return take_c_string(p);
    }

    /// @brief Returns the active 256-bit authentication token.
    /// @return Authentication token string owned by the caller.
    [[nodiscard]] std::string auth_token() const {
        char* p = nullptr;
        throw_if_err(vivarium_host_get_auth_token(handle_, &p), "vivarium_host_get_auth_token");
        return take_c_string(p);
    }

    /// @brief Sends a `$/progress` notification for an active request.
    /// @param[in] req_id Target request identifier.
    /// @param[in] progress Completion fraction in `[0.0, 1.0]`.
    /// @param[in] message Optional human-readable progress text.
    void report_progress(uint64_t req_id, double progress, const std::string& message = "") const {
        (void)vivarium_host_report_progress(handle_, req_id, progress, message.empty() ? nullptr : message.c_str());
    }

    /// @brief Broadcasts a JSON event payload on `topic` to authenticated clients.
    /// @param[in] topic Event topic name.
    /// @param[in] payload JSON payload serialized with `Json::dump()`.
    void publish_event(const std::string& topic, const Json& payload) const {
        std::string dumped = payload.dump();
        throw_if_err(
            vivarium_host_publish_event(
                handle_,
                topic.c_str(),
                reinterpret_cast<const uint8_t*>(dumped.data()),
                dumped.size()),
            "vivarium_host_publish_event");
    }

    /// @brief Allocates a pinned shared-memory byte blob.
    /// @param[in] byte_len Size of the blob in bytes.
    /// @param[in] read_only If `true`, remote clients map the blob read-only.
    /// @param[in] owner_session_id Owning session ID, or `0` for host-owned lifetime.
    /// @return RAII `SharedBlob` containing the parsed `BlobRef` descriptor.
    [[nodiscard]] SharedBlob alloc_blob(size_t byte_len, bool read_only = false, uint64_t owner_session_id = 0) const {
        char* desc_ptr = nullptr;
        vivarium_shm_pin_t* pin = nullptr;
        void* data = nullptr;
        throw_if_err(
            vivarium_shm_alloc_blob(handle_, byte_len, read_only ? 1 : 0, owner_session_id, &desc_ptr, &pin, &data),
            "vivarium_shm_alloc_blob");
        std::string desc_json = take_c_string(desc_ptr);
        return SharedBlob(pin, data, byte_len, read_only, BlobRef::from_json(Json::parse(desc_json)));
    }

    /// @brief Allocates a pinned DLPack-aligned shared-memory tensor.
    /// @tparam T Unmanaged element type matching `dtype`.
    /// @param[in] dtype Element type tag (for example `"f32"`).
    /// @param[in] shape Tensor dimensions in elements.
    /// @param[in] read_only If `true`, remote clients map the tensor read-only.
    /// @param[in] owner_session_id Owning session ID, or `0` for host-owned lifetime.
    /// @return RAII `SharedTensor<T>` containing the parsed `TensorRef` descriptor.
    template <typename T>
    [[nodiscard]] SharedTensor<T> alloc_tensor(
        const std::string& dtype,
        const std::vector<int64_t>& shape,
        bool read_only = false,
        uint64_t owner_session_id = 0) const {
        char* desc_ptr = nullptr;
        vivarium_shm_pin_t* pin = nullptr;
        void* data = nullptr;
        size_t byte_len = 0;
        throw_if_err(
            vivarium_shm_alloc_tensor(
                handle_,
                dtype.c_str(),
                shape.empty() ? nullptr : shape.data(),
                shape.size(),
                read_only ? 1 : 0,
                owner_session_id,
                &desc_ptr,
                &pin,
                &data,
                &byte_len),
            "vivarium_shm_alloc_tensor");
        std::string desc_json = take_c_string(desc_ptr);
        return SharedTensor<T>(pin, data, byte_len, TensorRef::from_json(Json::parse(desc_json)));
    }

    /// @brief Pins an existing shared-memory lease by identifier.
    /// @param[in] lease_id Lease identifier to pin.
    /// @return RAII `SharedBlob` covering the lease bytes.
    [[nodiscard]] SharedBlob pin_lease(const std::string& lease_id) const {
        vivarium_shm_pin_t* pin = nullptr;
        void* data = nullptr;
        size_t byte_len = 0;
        int32_t ro = 0;
        throw_if_err(vivarium_shm_pin_lease(handle_, lease_id.c_str(), &pin, &data, &byte_len, &ro), "vivarium_shm_pin_lease");
        return SharedBlob(pin, data, byte_len, ro != 0);
    }

    /// @brief Spawns a supervised Python script and blocks until it exits.
    /// @param[in] opts Script path, interpreter, arguments, env vars, timeout, and output callback.
    /// @return Exit metadata reported by `VIVARIUM_EVENT_SCRIPT_EXIT` or `Host::stop`.
    ScriptExitResult run_script(const ScriptOptions& opts) {
        std::vector<const char*> arg_ptrs;
        arg_ptrs.reserve(opts.args.size());
        for (const auto& a : opts.args) arg_ptrs.push_back(a.c_str());
        std::vector<const char*> env_k;
        std::vector<const char*> env_v;
        env_k.reserve(opts.env.size());
        env_v.reserve(opts.env.size());
        for (const auto& [k, v] : opts.env) {
            env_k.push_back(k.c_str());
            env_v.push_back(v.c_str());
        }
        vivarium_script_options_t c_opts{};
        c_opts.script_path = opts.script_path.c_str();
        c_opts.python_executable = opts.python_executable.empty() ? nullptr : opts.python_executable.c_str();
        c_opts.app_base_directory = opts.app_base_directory.empty() ? nullptr : opts.app_base_directory.c_str();
        c_opts.sdk_directory = opts.sdk_directory.empty() ? nullptr : opts.sdk_directory.c_str();
        c_opts.args = arg_ptrs.empty() ? nullptr : arg_ptrs.data();
        c_opts.arg_count = arg_ptrs.size();
        c_opts.env_keys = env_k.empty() ? nullptr : env_k.data();
        c_opts.env_values = env_v.empty() ? nullptr : env_v.data();
        c_opts.env_count = env_k.size();
        c_opts.timeout_ms = opts.timeout_ms;
        c_opts.max_captured_output_bytes = opts.max_captured_output_bytes;

        auto waiter = std::make_shared<ScriptWaiter>();
        waiter->on_output = opts.on_output;
        auto fut = waiter->done.get_future();
        {
            // Hold script_mu_ across spawn + map insertion so pump_loop cannot observe
            // SCRIPT_OUTPUT or SCRIPT_EXIT before script_waiters_[proc_id] is registered.
            std::lock_guard lock(script_mu_);
            uint64_t proc_id = 0;
            throw_if_err(vivarium_host_spawn_script(handle_, &c_opts, &proc_id), "vivarium_host_spawn_script");
            script_waiters_[proc_id] = std::move(waiter);
        }
        return fut.get();
    }

private:
    /// @brief Synchronization record connecting a spawned script's events to its blocking caller.
    struct ScriptWaiter {
        /// @brief Optional line callback invoked on `pump_loop` with `(is_stderr, line)`.
        std::function<void(bool, const std::string&)> on_output;
        /// @brief One-shot promise fulfilled by `VIVARIUM_EVENT_SCRIPT_EXIT` or `Host::stop`.
        std::promise<ScriptExitResult> done;
    };

    /// @brief Owned native host instance handle, destroyed in `~Host()`.
    vivarium_host_t* handle_ = nullptr;
    /// @brief User-provided request dispatcher invoked for incoming RPCs.
    DispatcherFn dispatcher_;
    /// @brief Predicate selecting read-only queries for detached concurrent execution.
    IsQueryFn is_query_;
    /// @brief Optional predicate promoting command methods to detached concurrent execution.
    std::function<bool(const std::string&)> is_concurrent_;
    /// @brief Optional begin/commit/rollback transaction callbacks.
    TransactionCallbacks tx_;
    /// @brief Ensures `stop()` executes teardown once and signals `pump_loop` to exit.
    std::atomic<bool> stopping_{false};
    /// @brief Background thread polling `vivarium_host_wait_event`.
    std::thread pump_;
    /// @brief Single serial worker thread executing mutations and transaction callbacks in order.
    std::thread cmd_thread_;
    /// @brief Guards `cmd_queue_` and `cmd_stopped_`.
    std::mutex cmd_mu_;
    /// @brief Wakes `cmd_thread_` when work is enqueued or shutdown begins.
    std::condition_variable cmd_cv_;
    /// @brief FIFO queue of serialized command and transaction tasks.
    std::deque<std::function<void()>> cmd_queue_;
    /// @brief Set under `cmd_mu_` by `stop()` to let `command_loop` exit after draining.
    bool cmd_stopped_ = false;
    /// @brief Count of currently executing detached worker threads referencing `this`.
    std::atomic<size_t> active_workers_{0};
    /// @brief Mutex paired with `idle_cv_` for shutdown draining of detached workers.
    std::mutex idle_mu_;
    /// @brief Notified when the last detached worker decrements `active_workers_` to zero.
    std::condition_variable idle_cv_;
    /// @brief Guards the `cancels_` map across `pump_loop` and worker cleanup paths.
    std::mutex cancel_mu_;
    /// @brief Maps active `req_id` values to shared atomic cancellation flags.
    std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> cancels_;
    /// @brief Guards `script_waiters_` across `run_script`, `pump_loop`, and `stop`.
    std::mutex script_mu_;
    /// @brief Maps running child `proc_id` values to their `ScriptWaiter` state.
    std::unordered_map<uint64_t, std::shared_ptr<ScriptWaiter>> script_waiters_;

    /// @brief Appends a task onto the serial `command_loop` queue.
    /// @param[in] fn Callable executed on `cmd_thread_`.
    void enqueue_command(std::function<void()> fn) {
        {
            std::lock_guard lock(cmd_mu_);
            cmd_queue_.push_back(std::move(fn));
        }
        cmd_cv_.notify_one();
    }

    /// @brief Launches a detached thread tracked by `active_workers_` so `stop()` joins logically.
    /// @param[in] fn Callable executed concurrently off `cmd_thread_`.
    void spawn_detached_worker(std::function<void()> fn) {
        // Increment before thread spawn so stop() cannot observe zero prematurely; roll back if
        // std::thread construction throws std::system_error.
        active_workers_.fetch_add(1);
        try {
            std::thread([this, task = std::move(fn)]() {
                // RAII guard ensures active_workers_ drops and idle_cv_ wakes even if task throws.
                struct Guard {
                    Host* self;
                    ~Guard() {
                        if (self->active_workers_.fetch_sub(1) == 1) {
                            std::lock_guard lock(self->idle_mu_);
                            self->idle_cv_.notify_all();
                        }
                    }
                } guard{this};
                task();
            }).detach();
        } catch (...) {
            if (active_workers_.fetch_sub(1) == 1) {
                std::lock_guard lock(idle_mu_);
                idle_cv_.notify_all();
            }
            throw;
        }
    }

    /// @brief Serially drains queued commands and transaction callbacks until `cmd_stopped_` and empty.
    void command_loop() {
        while (true) {
            std::function<void()> job;
            {
                std::unique_lock lock(cmd_mu_);
                cmd_cv_.wait(lock, [this]() { return cmd_stopped_ || !cmd_queue_.empty(); });
                if (cmd_queue_.empty()) return;
                job = std::move(cmd_queue_.front());
                cmd_queue_.pop_front();
            }
            job();
        }
    }

    /// @brief Sends a pre-serialized JSON success reply for `req_id`.
    /// @param[in] req_id Target request identifier.
    /// @param[in] json Compact UTF-8 JSON payload.
    void reply_ok(uint64_t req_id, const std::string& json) {
        (void)vivarium_host_reply_ok(handle_, req_id, reinterpret_cast<const uint8_t*>(json.data()), json.size());
    }

    /// @brief Sends a structured JSON-RPC error reply for `req_id`.
    /// @param[in] req_id Target request identifier.
    /// @param[in] err Error code, message, and optional JSON data payload.
    void reply_err(uint64_t req_id, const RpcError& err) {
        const uint8_t* data_ptr = err.data_json ? reinterpret_cast<const uint8_t*>(err.data_json->data()) : nullptr;
        size_t data_len = err.data_json ? err.data_json->size() : 0;
        (void)vivarium_host_reply_err(handle_, req_id, err.code, err.message.c_str(), data_ptr, data_len);
    }

    /// @brief Polls `vivarium_host_wait_event` and routes requests, cancels, transactions, and script events.
    void pump_loop() {
        while (!stopping_.load()) {
            vivarium_event_t ev{};
            if (vivarium_host_wait_event(handle_, 200, &ev) != VIVARIUM_OK) break;
            if (ev.kind == VIVARIUM_EVENT_NONE) continue;
            // Ensure native-owned event strings and buffers are freed at the end of every iteration.
            auto free_ev = std::unique_ptr<vivarium_event_t, decltype(&vivarium_event_free)>(&ev, vivarium_event_free);

            switch (ev.kind) {
                case VIVARIUM_EVENT_REQUEST: {
                    uint64_t req_id = ev.req_id;
                    uint64_t tx_id = ev.tx_id;
                    uint64_t sid = ev.session_id;
                    std::string method = ev.text_utf8 ? ev.text_utf8 : "";
                    std::string payload = (ev.payload_ptr && ev.payload_len > 0)
                        ? std::string(reinterpret_cast<const char*>(ev.payload_ptr), ev.payload_len)
                        : std::string("{}");
                    // Share one atomic cancellation flag between cancels_[req_id] and RequestContext
                    // so VIVARIUM_EVENT_CANCEL stays safe even if the worker finishes concurrently.
                    auto flag = std::make_shared<std::atomic<bool>>(false);
                    {
                        std::lock_guard lock(cancel_mu_);
                        cancels_[req_id] = flag;
                    }
                    bool run_async = is_query_ ? is_query_(method) : (ev.is_query != 0);
                    if (is_concurrent_ && is_concurrent_(method)) run_async = true;
                    auto work = [this, req_id, tx_id, sid, method = std::move(method), payload = std::move(payload), flag]() {
                        RequestContext ctx{this, req_id, tx_id, sid, flag};
                        try {
                            auto res = dispatcher_(ctx, method, Json::parse(payload));
                            if (res) {
                                reply_ok(req_id, res.value().dump());
                            } else {
                                reply_err(req_id, res.error());
                            }
                        } catch (const std::exception& ex) {
                            reply_err(req_id, RpcError::make(kErrInternal, ex.what()));
                        } catch (...) {
                            reply_err(req_id, RpcError::make(kErrInternal, "unhandled exception"));
                        }
                        std::lock_guard lock(cancel_mu_);
                        cancels_.erase(req_id);
                    };
                    if (run_async) {
                        try {
                            spawn_detached_worker(std::move(work));
                        } catch (const std::exception& ex) {
                            reply_err(req_id, RpcError::make(kErrInternal, ex.what()));
                            std::lock_guard lock(cancel_mu_);
                            cancels_.erase(req_id);
                        } catch (...) {
                            reply_err(req_id, RpcError::make(kErrInternal, "failed to spawn worker thread"));
                            std::lock_guard lock(cancel_mu_);
                            cancels_.erase(req_id);
                        }
                    } else {
                        enqueue_command(std::move(work));
                    }
                    break;
                }
                case VIVARIUM_EVENT_CANCEL: {
                    std::lock_guard lock(cancel_mu_);
                    auto it = cancels_.find(ev.req_id);
                    if (it != cancels_.end()) it->second->store(true);
                    break;
                }
                case VIVARIUM_EVENT_TX_BEGIN: {
                    uint64_t req_id = ev.req_id;
                    uint64_t tx_id = ev.tx_id;
                    std::string label = ev.text_utf8 ? ev.text_utf8 : "";
                    enqueue_command([this, req_id, tx_id, label = std::move(label)]() {
                        try {
                            if (tx_.on_begin) tx_.on_begin(tx_id, label);
                            reply_ok(req_id, "null");
                        } catch (const std::exception& ex) {
                            reply_err(req_id, RpcError::make(kErrTransactionAborted, ex.what()));
                        } catch (...) {
                            reply_err(req_id, RpcError::make(kErrTransactionAborted, "unhandled exception"));
                        }
                    });
                    break;
                }
                case VIVARIUM_EVENT_TX_COMMIT: {
                    uint64_t req_id = ev.req_id;
                    uint64_t tx_id = ev.tx_id;
                    enqueue_command([this, req_id, tx_id]() {
                        try {
                            if (tx_.on_commit) tx_.on_commit(tx_id);
                            reply_ok(req_id, "null");
                        } catch (const std::exception& ex) {
                            reply_err(req_id, RpcError::make(kErrTransactionAborted, ex.what()));
                        } catch (...) {
                            reply_err(req_id, RpcError::make(kErrTransactionAborted, "unhandled exception"));
                        }
                    });
                    break;
                }
                case VIVARIUM_EVENT_TX_ROLLBACK: {
                    uint64_t req_id = ev.req_id;
                    uint64_t tx_id = ev.tx_id;
                    enqueue_command([this, req_id, tx_id]() {
                        try {
                            if (tx_.on_rollback) tx_.on_rollback(tx_id);
                            reply_ok(req_id, "null");
                        } catch (const std::exception& ex) {
                            reply_err(req_id, RpcError::make(kErrTransactionAborted, ex.what()));
                        } catch (...) {
                            reply_err(req_id, RpcError::make(kErrTransactionAborted, "unhandled exception"));
                        }
                    });
                    break;
                }
                case VIVARIUM_EVENT_SCRIPT_OUTPUT: {
                    // Copy the shared_ptr out before invoking on_output without holding script_mu_.
                    std::shared_ptr<ScriptWaiter> waiter;
                    {
                        std::lock_guard lock(script_mu_);
                        auto it = script_waiters_.find(ev.proc_id);
                        if (it != script_waiters_.end()) waiter = it->second;
                    }
                    if (waiter && waiter->on_output) {
                        std::string line = ev.text_utf8 ? ev.text_utf8 : "";
                        waiter->on_output(ev.is_stderr != 0, line);
                    }
                    break;
                }
                case VIVARIUM_EVENT_SCRIPT_EXIT: {
                    // Remove the waiter under script_mu_ so stop() and SCRIPT_EXIT cannot both call set_value.
                    std::shared_ptr<ScriptWaiter> waiter;
                    {
                        std::lock_guard lock(script_mu_);
                        auto it = script_waiters_.find(ev.proc_id);
                        if (it != script_waiters_.end()) {
                            waiter = std::move(it->second);
                            script_waiters_.erase(it);
                        }
                    }
                    if (waiter) {
                        waiter->done.set_value(ScriptExitResult{
                            ev.exit_code,
                            ev.timed_out != 0,
                            ev.cancelled != 0,
                        });
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
};

inline void RequestContext::report_progress(double progress, const std::string& message) const {
    if (host) host->report_progress(req_id, progress, message);
}
inline SharedBlob RequestContext::alloc_blob(size_t byte_len, bool read_only) const {
    if (!host) throw std::runtime_error("RequestContext has no active Host");
    return host->alloc_blob(byte_len, read_only, session_id);
}
template <typename T>
inline SharedTensor<T> RequestContext::alloc_tensor(const std::string& dtype, const std::vector<int64_t>& shape, bool read_only) const {
    if (!host) throw std::runtime_error("RequestContext has no active Host");
    return host->alloc_tensor<T>(dtype, shape, read_only, session_id);
}
inline SharedBlob RequestContext::pin_lease(const std::string& lease_id) const {
    if (!host) throw std::runtime_error("RequestContext has no active Host");
    return host->pin_lease(lease_id);
}

/// @brief Writes `content` to `path` in binary mode, creating parent directories if needed.
/// @param[in] path Destination file path.
/// @param[in] content Raw bytes written verbatim to the file.
inline void write_generated_file(const std::filesystem::path& path, std::string_view content) {
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// @brief Exports a Python guest SDK package generated from normalized `SchemaIr` JSON.
/// @param[in] schema_json UTF-8 `SchemaIr` JSON string (`schemaVersion: "0.1"`).
/// @param[in] out_dir Destination directory where `<package_name>/` is written.
inline void export_python_sdk(std::string_view schema_json, const std::filesystem::path& out_dir) {
    std::string schema_copy(schema_json);
    auto out_u8 = out_dir.u8string();
    std::string out_utf8(reinterpret_cast<const char*>(out_u8.data()), out_u8.size());
    throw_if_err(
        vivarium_python_export_sdk(schema_copy.c_str(), out_utf8.c_str()),
        "vivarium_python_export_sdk");
}

}  // namespace vivarium

#include <vivarium/code_first.hpp>
