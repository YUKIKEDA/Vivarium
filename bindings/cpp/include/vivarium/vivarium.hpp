/// @file vivarium.hpp
/// @brief Zero-dependency C++20 header-only wrapper over the `vivarium_ffi` Poll C99 ABI.

#pragma once

#include <vivarium_ffi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace vivarium {

inline constexpr int32_t kErrUnauthorized = -32001;
inline constexpr int32_t kErrValidation = -32002;
inline constexpr int32_t kErrCancelled = -32003;
inline constexpr int32_t kErrTransactionAborted = -32004;
inline constexpr int32_t kErrSharedMemory = -32005;
inline constexpr int32_t kErrMethodNotFound = -32601;
inline constexpr int32_t kErrInvalidParams = -32602;
inline constexpr int32_t kErrInternal = -32603;

/// Lightweight C++20 Expected<T, E> (compatible without C++23 std::expected).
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
class Json {
public:
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() : data_(std::monostate{}) {}
    Json(std::nullptr_t) : data_(std::monostate{}) {}
    Json(bool b) : data_(b) {}
    Json(double n) : data_(n) {}
    Json(int32_t n) : data_(static_cast<double>(n)) {}
    Json(int64_t n) : data_(static_cast<double>(n)) {}
    Json(uint32_t n) : data_(static_cast<double>(n)) {}
    Json(uint64_t n) : data_(static_cast<double>(n)) {}
    Json(std::string s) : data_(std::move(s)) {}
    Json(const char* s) : data_(std::string(s ? s : "")) {}
    Json(Array a) : data_(std::move(a)) {}
    Json(Object o) : data_(std::move(o)) {}

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::monostate>(data_); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }
    [[nodiscard]] bool is_number() const noexcept { return std::holds_alternative<double>(data_); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<Array>(data_); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<Object>(data_); }

    [[nodiscard]] bool as_bool() const { return std::get<bool>(data_); }
    [[nodiscard]] double as_double() const { return std::get<double>(data_); }
    [[nodiscard]] int64_t as_i64() const { return static_cast<int64_t>(std::llround(std::get<double>(data_))); }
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
        return v;
    }

private:
    std::variant<std::monostate, bool, double, std::string, Array, Object> data_;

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
        } else if (is_number()) {
            double v = as_double();
            if (!std::isfinite(v)) {
                out += "null";
            } else {
                std::ostringstream oss;
                oss.precision(17);
                oss << v;
                out += oss.str();
            }
        } else if (is_string()) {
            append_escaped(out, as_string());
        } else if (is_array()) {
            out.push_back('[');
            const auto& arr = as_array();
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                arr[i].dump_into(out);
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
        Json parse_value() {
            skip_ws();
            char c = peek();
            if (c == '{') return parse_object();
            if (c == '[') return parse_array();
            if (c == '"') return Json(parse_string());
            if (c == 't') {
                pos += 4;
                return Json(true);
            }
            if (c == 'f') {
                pos += 5;
                return Json(false);
            }
            if (c == 'n') {
                pos += 4;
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
            if (peek() == '-') ++pos;
            while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
            if (peek() == '.') {
                ++pos;
                while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
            }
            if (peek() == 'e' || peek() == 'E') {
                ++pos;
                if (peek() == '+' || peek() == '-') ++pos;
                while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
            }
            std::string tok(src.substr(start, pos - start));
            return Json(std::strtod(tok.c_str(), nullptr));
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

struct BlobRef {
    std::string lease_id;
    std::string map_kind;
    std::string map_path;
    int64_t offset_bytes = 0;
    int64_t byte_length = 0;
    bool read_only = false;

    Json to_json() const {
        Json::Object o;
        o["leaseId"] = Json(lease_id);
        o["mapKind"] = Json(map_kind);
        o["mapPath"] = Json(map_path);
        o["offsetBytes"] = Json(offset_bytes);
        o["byteLength"] = Json(byte_length);
        o["readOnly"] = Json(read_only);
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
        };
    }
};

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

struct HostOptions {
    std::string window_title;
    bool enable_session_discovery = false;
    std::function<bool(const std::string&)> is_concurrent;
};

struct TransactionCallbacks {
    std::function<void(uint64_t, const std::string&)> on_begin;
    std::function<void(uint64_t)> on_commit;
    std::function<void(uint64_t)> on_rollback;
};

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
        pump_ = std::thread([this]() { pump_loop(); });
    }

    void stop() {
        if (stopping_.exchange(true)) return;
        if (handle_) vivarium_host_stop(handle_);
        if (pump_.joinable()) pump_.join();
        std::vector<std::thread> workers;
        {
            std::lock_guard lock(worker_mu_);
            workers = std::move(workers_);
        }
        for (auto& t : workers) {
            if (t.joinable()) t.join();
        }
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

    [[nodiscard]] SharedBlob alloc_blob(size_t byte_len, bool read_only, uint64_t owner_session_id) const {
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
        bool read_only,
        uint64_t owner_session_id) const {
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

private:
    vivarium_host_t* handle_ = nullptr;
    DispatcherFn dispatcher_;
    IsQueryFn is_query_;
    std::function<bool(const std::string&)> is_concurrent_;
    TransactionCallbacks tx_;
    std::atomic<bool> stopping_{false};
    std::thread pump_;
    std::mutex cancel_mu_;
    std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> cancels_;
    std::mutex worker_mu_;
    std::vector<std::thread> workers_;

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
                    bool run_async = (ev.is_query != 0) || (is_concurrent_ && is_concurrent_(method));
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
                        std::lock_guard lock(worker_mu_);
                        workers_.emplace_back(std::move(work));
                    } else {
                        work();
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
                    std::string label = ev.text_utf8 ? ev.text_utf8 : "";
                    try {
                        if (tx_.on_begin) tx_.on_begin(ev.tx_id, label);
                        reply_ok(ev.req_id, "null");
                    } catch (const std::exception& ex) {
                        reply_err(ev.req_id, RpcError::make(kErrTransactionAborted, ex.what()));
                    }
                    break;
                }
                case VIVARIUM_EVENT_TX_COMMIT: {
                    try {
                        if (tx_.on_commit) tx_.on_commit(ev.tx_id);
                        reply_ok(ev.req_id, "null");
                    } catch (const std::exception& ex) {
                        reply_err(ev.req_id, RpcError::make(kErrTransactionAborted, ex.what()));
                    }
                    break;
                }
                case VIVARIUM_EVENT_TX_ROLLBACK: {
                    try {
                        if (tx_.on_rollback) tx_.on_rollback(ev.tx_id);
                        reply_ok(ev.req_id, "null");
                    } catch (const std::exception& ex) {
                        reply_err(ev.req_id, RpcError::make(kErrTransactionAborted, ex.what()));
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
