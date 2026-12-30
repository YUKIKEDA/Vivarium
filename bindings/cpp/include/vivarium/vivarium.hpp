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

inline constexpr int32_t kErrUnauthorized = -32001;
inline constexpr int32_t kErrValidation = -32002;
inline constexpr int32_t kErrCancelled = -32003;
inline constexpr int32_t kErrTransactionAborted = -32004;
inline constexpr int32_t kErrSharedMemory = -32005;
inline constexpr int32_t kErrMethodNotFound = -32601;
inline constexpr int32_t kErrInvalidParams = -32602;
inline constexpr int32_t kErrInternal = -32603;

/// Base64 encoding helper (RFC 4648 standard alphabet with '=' padding).
inline std::string base64_encode(std::span<const uint8_t> data) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i < data.size()) {
        const uint8_t b0 = data[i];
        const bool has1 = (i + 1) < data.size();
        const bool has2 = (i + 2) < data.size();
        const uint8_t b1 = has1 ? data[i + 1] : 0;
        const uint8_t b2 = has2 ? data[i + 2] : 0;
        out.push_back(kTable[(b0 >> 2) & 0x3f]);
        out.push_back(kTable[((b0 & 0x03) << 4) | ((b1 >> 4) & 0x0f)]);
        out.push_back(has1 ? kTable[((b1 & 0x0f) << 2) | ((b2 >> 6) & 0x03)] : '=');
        out.push_back(has2 ? kTable[b2 & 0x3f] : '=');
        i += 3;
    }
    return out;
}

/// Base64 decoding helper (RFC 4648 standard alphabet with strict padding check).
inline std::vector<uint8_t> base64_decode(std::string_view input) {
    auto decode_char = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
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
        if (p2 && !p3) throw std::runtime_error("invalid base64 padding");
        int c2 = p2 ? 0 : decode_char(static_cast<unsigned char>(clean[i + 2]));
        int c3 = p3 ? 0 : decode_char(static_cast<unsigned char>(clean[i + 3]));
        if (c2 < 0 || c3 < 0) throw std::runtime_error("invalid base64 character");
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
    Expected(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    static Expected err(E error) {
        Expected out(std::in_place_index<1>, std::move(error));
        return out;
    }
    [[nodiscard]] bool has_value() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
    T& value() { return std::get<0>(storage_); }
    const T& value() const { return std::get<0>(storage_); }
    E& error() { return std::get<1>(storage_); }
    const E& error() const { return std::get<1>(storage_); }

private:
    template <size_t I, typename U>
    explicit Expected(std::in_place_index_t<I> tag, U&& v)
        : storage_(tag, std::forward<U>(v)) {}
    std::variant<T, E> storage_;
};

/// @brief Partial specialization of `Expected` for void success results.
/// @tparam E Error value type.
template <typename E>
class Expected<void, E> {
public:
    Expected() = default;
    static Expected err(E error) {
        Expected out;
        out.err_ = std::move(error);
        return out;
    }
    [[nodiscard]] bool has_value() const noexcept { return !err_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
    E& error() { return *err_; }
    const E& error() const { return *err_; }

private:
    std::optional<E> err_;
};

/// Minimal self-contained UTF-8 JSON value, parser, and serializer (zero third-party deps).
/// Stores `int64_t`, `uint64_t`, and `double` distinctly to preserve full 64-bit integer precision.
class Json {
public:
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() : data_(std::monostate{}) {}
    Json(std::nullptr_t) : data_(std::monostate{}) {}
    Json(bool b) : data_(b) {}
    Json(int32_t n) : data_(static_cast<int64_t>(n)) {}
    Json(int64_t n) : data_(n) {}
    Json(uint32_t n) : data_(static_cast<uint64_t>(n)) {}
    Json(uint64_t n) : data_(n) {}
    Json(double n) : data_(n) {}
    Json(std::string s) : data_(std::move(s)) {}
    Json(const char* s) : data_(std::string(s ? s : "")) {}
    Json(Array a) : data_(std::move(a)) {}
    Json(Object o) : data_(std::move(o)) {}

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::monostate>(data_); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }
    [[nodiscard]] bool is_i64() const noexcept { return std::holds_alternative<int64_t>(data_); }
    [[nodiscard]] bool is_u64() const noexcept { return std::holds_alternative<uint64_t>(data_); }
    [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(data_); }
    [[nodiscard]] bool is_number() const noexcept { return is_i64() || is_u64() || is_double(); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<Array>(data_); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<Object>(data_); }

    [[nodiscard]] bool as_bool() const { return std::get<bool>(data_); }
    [[nodiscard]] double as_double() const {
        if (const auto* d = std::get_if<double>(&data_)) return *d;
        if (const auto* i = std::get_if<int64_t>(&data_)) return static_cast<double>(*i);
        if (const auto* u = std::get_if<uint64_t>(&data_)) return static_cast<double>(*u);
        throw std::runtime_error("JSON value is not a number");
    }
    [[nodiscard]] int64_t as_i64() const {
        if (const auto* i = std::get_if<int64_t>(&data_)) return *i;
        if (const auto* u = std::get_if<uint64_t>(&data_)) {
            if (*u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                throw std::runtime_error("JSON unsigned integer overflows int64_t");
            }
            return static_cast<int64_t>(*u);
        }
        if (const auto* d = std::get_if<double>(&data_)) {
            if (!std::isfinite(*d) || *d < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
                *d >= 9223372036854775808.0) {
                throw std::runtime_error("JSON floating-point value out of int64_t range");
            }
            return static_cast<int64_t>(std::llround(*d));
        }
        throw std::runtime_error("JSON value is not an integer");
    }
    [[nodiscard]] uint64_t as_u64() const {
        if (const auto* u = std::get_if<uint64_t>(&data_)) return *u;
        if (const auto* i = std::get_if<int64_t>(&data_)) {
            if (*i < 0) throw std::runtime_error("JSON negative integer cannot convert to uint64_t");
            return static_cast<uint64_t>(*i);
        }
        if (const auto* d = std::get_if<double>(&data_)) {
            if (!std::isfinite(*d) || *d < 0.0 || *d >= 18446744073709551616.0) {
                throw std::runtime_error("JSON floating-point value out of uint64_t range");
            }
            return static_cast<uint64_t>(*d);
        }
        throw std::runtime_error("JSON value is not an unsigned integer");
    }
    [[nodiscard]] const std::string& as_string() const { return std::get<std::string>(data_); }
    [[nodiscard]] const Array& as_array() const { return std::get<Array>(data_); }
    [[nodiscard]] const Object& as_object() const { return std::get<Object>(data_); }
    [[nodiscard]] Object& as_object_mut() { return std::get<Object>(data_); }

    [[nodiscard]] bool contains(const std::string& key) const {
        if (!is_object()) return false;
        return as_object().find(key) != as_object().end();
    }
    [[nodiscard]] const Json& at(const std::string& key) const {
        return as_object().at(key);
    }

    [[nodiscard]] static Json object() { return Json(Object{}); }
    [[nodiscard]] static Json array() { return Json(Array{}); }

    [[nodiscard]] std::string dump() const {
        std::string out;
        dump_into(out);
        return out;
    }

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
    std::variant<std::monostate, bool, int64_t, uint64_t, double, std::string, Array, Object> data_;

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
                out += "null";
            } else {
                std::ostringstream oss;
                oss.precision(17);
                oss << *d;
                out += oss.str();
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

    struct Parser {
        std::string_view src;
        size_t pos;

        void skip_ws() {
            while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) {
                ++pos;
            }
        }
        char peek() const { return pos < src.size() ? src[pos] : '\0'; }
        char take() {
            if (pos >= src.size()) throw std::runtime_error("unexpected end of JSON");
            return src[pos++];
        }
        void expect(char c) {
            if (take() != c) throw std::runtime_error(std::string("expected '") + c + "' in JSON");
        }
        void expect_literal(std::string_view lit) {
            if (pos + lit.size() > src.size() || src.substr(pos, lit.size()) != lit) {
                throw std::runtime_error(std::string("invalid JSON literal, expected ") + std::string(lit));
            }
            pos += lit.size();
        }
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
                            if (cp >= 0xd800 && cp <= 0xdbff && pos + 2 <= src.size() && src[pos] == '\\' && src[pos + 1] == 'u') {
                                pos += 2;
                                uint32_t low = parse_hex4();
                                cp = 0x10000 + (((cp - 0xd800) << 10) | (low - 0xdc00));
                            }
                            append_utf8(out, cp);
                            break;
                        }
                        default: throw std::runtime_error("invalid JSON escape");
                    }
                } else {
                    out.push_back(c);
                }
            }
            throw std::runtime_error("unterminated JSON string");
        }
        Json parse_number() {
            size_t start = pos;
            bool negative = false;
            if (peek() == '-') {
                negative = true;
                ++pos;
            }
            size_t int_start = pos;
            while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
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
            std::string ztok(tok);
            char* endp = nullptr;
            double dval = std::strtod(ztok.c_str(), &endp);
            if (endp != ztok.c_str() + ztok.size()) {
                throw std::runtime_error("invalid JSON number token");
            }
            return Json(dval);
        }
        Json parse_array() {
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
        Json parse_object() {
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
    int32_t code = kErrInternal;
    std::string message;
    std::optional<std::string> data_json;

    static RpcError make(int32_t c, std::string msg, std::optional<std::string> data = std::nullopt) {
        return RpcError{c, std::move(msg), std::move(data)};
    }
    static RpcError domain(const std::string& msg, const Json& payload) {
        return RpcError{kErrValidation, msg, payload.dump()};
    }
    static RpcError cancelled() {
        return RpcError{kErrCancelled, "operation cancelled", std::nullopt};
    }
};

/// @brief Wire descriptor for a zero-copy shared-memory byte buffer.
struct BlobRef {
    std::string lease_id;
    std::string map_kind;
    std::string map_path;
    int64_t offset_bytes = 0;
    int64_t byte_length = 0;
    bool read_only = false;
    bool session_owned = false;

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
    BlobRef blob;
    std::string dtype;
    std::vector<int64_t> shape;
    std::vector<int64_t> byte_strides;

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
    std::string script_path;
    std::string python_executable;
    std::string app_base_directory;
    std::string sdk_directory;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    int64_t timeout_ms = 0;
    size_t max_captured_output_bytes = 0;
    std::function<void(bool /*is_stderr*/, const std::string& /*line*/)> on_output;
};

/// @brief Exit metadata returned when a supervised Python script terminates.
struct ScriptExitResult {
    int32_t exit_code = 0;
    bool timed_out = false;
    bool cancelled = false;
};

inline std::string take_c_string(char* p) {
    if (!p) return {};
    std::string out(p);
    vivarium_string_free(p);
    return out;
}

inline void throw_if_err(int32_t status, const char* op) {
    if (status != VIVARIUM_OK) {
        const char* msg = vivarium_last_error_message();
        throw std::runtime_error(std::string(op) + " failed: " + (msg ? msg : "unknown error"));
    }
}

/// @brief Move-only RAII pin keeping a shared-memory byte buffer mapped in memory.
class SharedBlob {
public:
    SharedBlob(vivarium_shm_pin_t* pin, void* ptr, size_t len, bool ro, std::optional<BlobRef> desc = std::nullopt)
        : pin_(pin), ptr_(ptr), len_(len), read_only_(ro), desc_(std::move(desc)) {}
    ~SharedBlob() {
        if (pin_) vivarium_shm_pin_destroy(pin_);
    }
    SharedBlob(const SharedBlob&) = delete;
    SharedBlob& operator=(const SharedBlob&) = delete;
    SharedBlob(SharedBlob&& o) noexcept
        : pin_(std::exchange(o.pin_, nullptr)), ptr_(o.ptr_), len_(o.len_), read_only_(o.read_only_), desc_(std::move(o.desc_)) {}

    [[nodiscard]] std::span<std::byte> span() noexcept { return {static_cast<std::byte*>(ptr_), len_}; }
    [[nodiscard]] std::span<const std::byte> cspan() const noexcept { return {static_cast<const std::byte*>(ptr_), len_}; }
    [[nodiscard]] bool read_only() const noexcept { return read_only_; }
    [[nodiscard]] const std::optional<BlobRef>& descriptor() const noexcept { return desc_; }

private:
    vivarium_shm_pin_t* pin_ = nullptr;
    void* ptr_ = nullptr;
    size_t len_ = 0;
    bool read_only_ = false;
    std::optional<BlobRef> desc_;
};

/// @brief Move-only RAII pin providing a typed `std::span<T>` view over a shared tensor.
/// @tparam T Unmanaged element type matching `TensorRef::dtype`.
template <typename T>
class SharedTensor {
public:
    SharedTensor(vivarium_shm_pin_t* pin, void* ptr, size_t byte_len, TensorRef desc)
        : pin_(pin), ptr_(ptr), byte_len_(byte_len), desc_(std::move(desc)) {}
    ~SharedTensor() {
        if (pin_) vivarium_shm_pin_destroy(pin_);
    }
    SharedTensor(const SharedTensor&) = delete;
    SharedTensor& operator=(const SharedTensor&) = delete;
    SharedTensor(SharedTensor&& o) noexcept
        : pin_(std::exchange(o.pin_, nullptr)), ptr_(o.ptr_), byte_len_(o.byte_len_), desc_(std::move(o.desc_)) {}

    [[nodiscard]] std::span<T> span() noexcept { return {static_cast<T*>(ptr_), byte_len_ / sizeof(T)}; }
    [[nodiscard]] const TensorRef& descriptor() const noexcept { return desc_; }

private:
    vivarium_shm_pin_t* pin_ = nullptr;
    void* ptr_ = nullptr;
    size_t byte_len_ = 0;
    TensorRef desc_;
};

class Host;

/// @brief Per-request execution context passed to generated C++20 host handlers.
struct RequestContext {
    Host* host = nullptr;
    uint64_t req_id = 0;
    uint64_t tx_id = 0;
    uint64_t session_id = 0;
    std::shared_ptr<std::atomic<bool>> cancelled;

    [[nodiscard]] bool is_cancelled() const noexcept { return cancelled && cancelled->load(); }
    void report_progress(double progress, const std::string& message = "") const;
    [[nodiscard]] SharedBlob alloc_blob(size_t byte_len, bool read_only = false) const;
    template <typename T>
    [[nodiscard]] SharedTensor<T> alloc_tensor(const std::string& dtype, const std::vector<int64_t>& shape, bool read_only = false) const;
    [[nodiscard]] SharedBlob pin_lease(const std::string& lease_id) const;
};

/// @brief Configuration options passed to the `Host` constructor.
struct HostOptions {
    std::string window_title;
    bool enable_session_discovery = false;
    std::function<bool(const std::string&)> is_concurrent;
};

/// @brief Optional callbacks invoked for batch and interactive transaction boundaries.
struct TransactionCallbacks {
    std::function<void(uint64_t, const std::string&)> on_begin;
    std::function<void(uint64_t)> on_commit;
    std::function<void(uint64_t)> on_rollback;
};

/// @brief Poll-based C++20 host runtime managing IPC, background workers, and script supervision.
class Host {
public:
    using DispatcherFn = std::function<Expected<Json, RpcError>(const RequestContext&, const std::string&, const Json&)>;
    using IsQueryFn = std::function<bool(const std::string&)>;

    Host(const std::string& schema_json, DispatcherFn dispatcher, IsQueryFn is_query, HostOptions opts = {}, TransactionCallbacks tx = {})
        : dispatcher_(std::move(dispatcher)), is_query_(std::move(is_query)), is_concurrent_(std::move(opts.is_concurrent)), tx_(std::move(tx)) {
        vivarium_host_config_t cfg{};
        cfg.schema_json = schema_json.c_str();
        cfg.window_title = opts.window_title.empty() ? nullptr : opts.window_title.c_str();
        cfg.enable_session_discovery = opts.enable_session_discovery ? 1 : 0;
        cfg.handshake_timeout_ms = 15000;
        throw_if_err(vivarium_host_create(&cfg, &handle_), "vivarium_host_create");
    }

    ~Host() {
        stop();
        if (handle_) {
            vivarium_host_destroy(handle_);
            handle_ = nullptr;
        }
    }

    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    void start() {
        throw_if_err(vivarium_host_start(handle_), "vivarium_host_start");
        cmd_thread_ = std::thread([this]() { command_loop(); });
        pump_ = std::thread([this]() { pump_loop(); });
    }

    void stop() {
        if (stopping_.exchange(true)) return;
        if (handle_) vivarium_host_stop(handle_);
        if (pump_.joinable()) pump_.join();
        {
            std::lock_guard lock(cmd_mu_);
            cmd_stopped_ = true;
        }
        cmd_cv_.notify_all();
        if (cmd_thread_.joinable()) cmd_thread_.join();
        std::unique_lock lock(idle_mu_);
        idle_cv_.wait(lock, [this]() { return active_workers_.load() == 0; });
        // Fulfill any pending script waiters if stopped before process exit.
        std::lock_guard slock(script_mu_);
        for (auto& [pid, waiter] : script_waiters_) {
            waiter->done.set_value(ScriptExitResult{-1, false, true});
        }
        script_waiters_.clear();
    }

    [[nodiscard]] std::string endpoint() const {
        char* p = nullptr;
        throw_if_err(vivarium_host_get_endpoint(handle_, &p), "vivarium_host_get_endpoint");
        return take_c_string(p);
    }

    [[nodiscard]] std::string auth_token() const {
        char* p = nullptr;
        throw_if_err(vivarium_host_get_auth_token(handle_, &p), "vivarium_host_get_auth_token");
        return take_c_string(p);
    }

    void report_progress(uint64_t req_id, double progress, const std::string& message = "") const {
        (void)vivarium_host_report_progress(handle_, req_id, progress, message.empty() ? nullptr : message.c_str());
    }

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

    [[nodiscard]] SharedBlob pin_lease(const std::string& lease_id) const {
        vivarium_shm_pin_t* pin = nullptr;
        void* data = nullptr;
        size_t byte_len = 0;
        int32_t ro = 0;
        throw_if_err(vivarium_shm_pin_lease(handle_, lease_id.c_str(), &pin, &data, &byte_len, &ro), "vivarium_shm_pin_lease");
        return SharedBlob(pin, data, byte_len, ro != 0);
    }

    /// Spawns a supervised Python script and blocks until it exits.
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
            std::lock_guard lock(script_mu_);
            uint64_t proc_id = 0;
            throw_if_err(vivarium_host_spawn_script(handle_, &c_opts, &proc_id), "vivarium_host_spawn_script");
            script_waiters_[proc_id] = std::move(waiter);
        }
        return fut.get();
    }

private:
    struct ScriptWaiter {
        std::function<void(bool, const std::string&)> on_output;
        std::promise<ScriptExitResult> done;
    };

    vivarium_host_t* handle_ = nullptr;
    DispatcherFn dispatcher_;
    IsQueryFn is_query_;
    std::function<bool(const std::string&)> is_concurrent_;
    TransactionCallbacks tx_;
    std::atomic<bool> stopping_{false};
    std::thread pump_;
    std::thread cmd_thread_;
    std::mutex cmd_mu_;
    std::condition_variable cmd_cv_;
    std::deque<std::function<void()>> cmd_queue_;
    bool cmd_stopped_ = false;
    std::atomic<size_t> active_workers_{0};
    std::mutex idle_mu_;
    std::condition_variable idle_cv_;
    std::mutex cancel_mu_;
    std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> cancels_;
    std::mutex script_mu_;
    std::unordered_map<uint64_t, std::shared_ptr<ScriptWaiter>> script_waiters_;

    void enqueue_command(std::function<void()> fn) {
        {
            std::lock_guard lock(cmd_mu_);
            cmd_queue_.push_back(std::move(fn));
        }
        cmd_cv_.notify_one();
    }

    void spawn_detached_worker(std::function<void()> fn) {
        active_workers_.fetch_add(1);
        std::thread([this, task = std::move(fn)]() {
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
    }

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

    void reply_ok(uint64_t req_id, const std::string& json) {
        (void)vivarium_host_reply_ok(handle_, req_id, reinterpret_cast<const uint8_t*>(json.data()), json.size());
    }

    void reply_err(uint64_t req_id, const RpcError& err) {
        const uint8_t* data_ptr = err.data_json ? reinterpret_cast<const uint8_t*>(err.data_json->data()) : nullptr;
        size_t data_len = err.data_json ? err.data_json->size() : 0;
        (void)vivarium_host_reply_err(handle_, req_id, err.code, err.message.c_str(), data_ptr, data_len);
    }

    void pump_loop() {
        while (!stopping_.load()) {
            vivarium_event_t ev{};
            if (vivarium_host_wait_event(handle_, 200, &ev) != VIVARIUM_OK) break;
            if (ev.kind == VIVARIUM_EVENT_NONE) continue;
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
                        }
                        std::lock_guard lock(cancel_mu_);
                        cancels_.erase(req_id);
                    };
                    if (run_async) {
                        spawn_detached_worker(std::move(work));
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
                        }
                    });
                    break;
                }
                case VIVARIUM_EVENT_SCRIPT_OUTPUT: {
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
    return host->alloc_blob(byte_len, read_only, session_id);
}
template <typename T>
inline SharedTensor<T> RequestContext::alloc_tensor(const std::string& dtype, const std::vector<int64_t>& shape, bool read_only) const {
    return host->alloc_tensor<T>(dtype, shape, read_only, session_id);
}
inline SharedBlob RequestContext::pin_lease(const std::string& lease_id) const {
    return host->pin_lease(lease_id);
}

inline void write_generated_file(const std::filesystem::path& path, std::string_view content) {
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

}  // namespace vivarium
