/// @file contract.hpp
/// @brief Zero-dependency C++20 typed RPC contract builder and DTO reflection traits.
/// @details Provides thin macros (`VIVARIUM_ENUM`, `VIVARIUM_STRUCT`, `VIVARIUM_STRUCT_EMPTY`,
/// `VIVARIUM_UNION`) plus `vivarium::Contract<Handler>` to author RPC contracts directly in C++20,
/// emit validated `SchemaIr` JSON (`"0.1"`), dispatch requests with full type safety, and export
/// the Rust-generated Python guest SDK via `vivarium_python_export_sdk`.

#pragma once

#include <vivarium/vivarium.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <typeindex>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

/// @brief Vivarium C++20 host runtime namespace.
namespace vivarium {

/// @brief Trait specialized by `VIVARIUM_ENUM` to expose enumerator names and wire values.
/// @tparam T Enum type registered at global scope.
template <typename T>
struct EnumTraits {
    /// @brief True once `VIVARIUM_ENUM` has specialized this type.
    static constexpr bool kRegistered = false;
};

/// @brief Trait specialized by `VIVARIUM_STRUCT` or `VIVARIUM_STRUCT_EMPTY`.
/// @tparam T Aggregate struct type registered at global scope.
template <typename T>
struct StructTraits {
    /// @brief True once `VIVARIUM_STRUCT` or `VIVARIUM_STRUCT_EMPTY` has specialized this type.
    static constexpr bool kRegistered = false;
};

/// @brief Trait specialized by `VIVARIUM_UNION` for a `std::variant<...>` type alias.
/// @tparam T `std::variant<...>` specialization representing a tagged union.
template <typename T>
struct UnionTraits {
    /// @brief True once `VIVARIUM_UNION` has specialized this variant.
    static constexpr bool kRegistered = false;
};

/// @brief Internal helpers backing typed contract schema generation and JSON dispatch.
namespace detail {

/// @brief Strips any leading namespace qualification (`ns::Foo` -> `Foo`).
/// @param[in] raw Stringified type or enumerator identifier.
/// @return Unqualified identifier suitable for `SchemaIr`.
inline std::string strip_qualifiers(std::string_view raw) {
    size_t pos = raw.rfind("::");
    std::string_view tail = (pos == std::string_view::npos) ? raw : raw.substr(pos + 2);
    while (!tail.empty() && std::isspace(static_cast<unsigned char>(tail.front()))) tail.remove_prefix(1);
    while (!tail.empty() && std::isspace(static_cast<unsigned char>(tail.back()))) tail.remove_suffix(1);
    return std::string(tail);
}

/// @brief Derives a default uppercase environment variable prefix from a package name.
/// @param[in] pkg Snake-case Python package identifier.
/// @return Uppercased ASCII prefix string.
inline std::string default_env_prefix(std::string_view pkg) {
    std::string out;
    out.reserve(pkg.size());
    for (unsigned char c : pkg) {
        out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

/// @brief Derives a default PascalCase session discovery folder name from a package name.
/// @param[in] pkg Snake-case Python package identifier.
/// @return PascalCase folder identifier.
inline std::string default_app_folder(std::string_view pkg) {
    std::string out;
    bool upper_next = true;
    for (unsigned char c : pkg) {
        if (c == '_' || c == '-' || c == '.') {
            upper_next = true;
            continue;
        }
        out.push_back(static_cast<char>(upper_next ? std::toupper(c) : c));
        upper_next = false;
    }
    return out;
}

/// @brief Splits a wire name (`"ns.name"` or `"name"`) into namespace and local name.
/// @param[in] wire Wire RPC method or event topic name.
/// @return Pair of `(namespace, local_name)`.
inline std::pair<std::string, std::string> split_wire_name(std::string_view wire) {
    if (wire.empty() || wire.starts_with("rpc.") || wire.starts_with("$/")) {
        throw std::invalid_argument("reserved or empty Vivarium wire name: " + std::string(wire));
    }
    size_t dot = wire.find('.');
    if (dot == std::string_view::npos) {
        return {"", std::string(wire)};
    }
    if (wire.find('.', dot + 1) != std::string_view::npos) {
        throw std::invalid_argument("wire name may contain at most one '.': " + std::string(wire));
    }
    return {std::string(wire.substr(0, dot)), std::string(wire.substr(dot + 1))};
}

/// @brief Deduplicated registry collecting `SchemaIr` enum, struct, and union definitions.
struct SchemaRegistry {
    /// @brief Maps registered IR type names to their exact C++ `std::type_index` to detect cross-namespace collisions.
    std::unordered_map<std::string, std::type_index> seen;
    /// @brief Normalized `EnumIr` JSON objects.
    Json::Array enums;
    /// @brief Normalized `StructIr` JSON objects.
    Json::Array structs;
    /// @brief Normalized `UnionIr` JSON objects.
    Json::Array unions;

    /// @brief Claims `name` for C++ type `T`, throwing if another type already registered the same IR name.
    /// @tparam T Concrete C++ enum, struct, or union type.
    /// @param[in] name Unqualified IR type name.
    /// @return `true` if the caller should emit the definition; `false` if `T` was already registered.
    template <typename T>
    bool claim(const std::string& name) {
        static const std::set<std::string> kBuiltins = {
            "bool", "i32", "i64", "u32", "u64", "f32", "f64", "string", "bytes",
            "JsonValue", "BlobRef", "TensorRef", "List", "Map", "Option",
        };
        if (kBuiltins.count(name) > 0) {
            throw std::invalid_argument("type name collides with Vivarium builtin: " + name);
        }
        std::type_index tid(typeid(T));
        auto it = seen.find(name);
        if (it != seen.end()) {
            if (it->second != tid) {
                throw std::invalid_argument("duplicate IR type name across distinct C++ types: " + name);
            }
            return false;
        }
        seen.emplace(name, tid);
        return true;
    }
};

/// @brief Detects whether `T` is a `std::optional<U>` specialization.
/// @tparam T Candidate type.
template <typename T>
struct is_optional : std::false_type {};

/// @brief Partial specialization matching `std::optional<U>`.
/// @tparam U Inner wrapped type.
template <typename U>
struct is_optional<std::optional<U>> : std::true_type {};

/// @brief Detects whether `T` is a `std::vector<U>` specialization.
/// @tparam T Candidate type.
template <typename T>
struct is_vector : std::false_type {};

/// @brief Partial specialization matching `std::vector<U>`.
/// @tparam U Element type.
template <typename U>
struct is_vector<std::vector<U>> : std::true_type {};

/// @brief Detects whether `T` is a `std::map<std::string, V>` specialization.
/// @tparam T Candidate type.
template <typename T>
struct is_string_map : std::false_type {};

/// @brief Partial specialization matching `std::map<std::string, V>`.
/// @tparam V Map value type.
template <typename V>
struct is_string_map<std::map<std::string, V>> : std::true_type {};

/// @brief Detects whether `T` is a `vivarium::Expected<U, E>` specialization.
/// @tparam T Candidate type.
template <typename T>
struct is_expected : std::false_type {};

/// @brief Partial specialization matching `vivarium::Expected<U, E>`.
/// @tparam U Success type.
/// @tparam E Error type.
template <typename U, typename E>
struct is_expected<Expected<U, E>> : std::true_type {};

/// @brief Primary template providing IR type descriptors, registration, and JSON codecs.
/// @tparam T Decayed C++ type mapped to `SchemaIr`.
template <typename T, typename Enable = void>
struct TypeCodec;

/// @brief Builds a `TypeRefIr` JSON object with no nested fields.
/// @param[in] kind Snake-case `TypeRefIr` kind name.
/// @return JSON object `{"kind": kind}`.
inline Json simple_type_ir(const char* kind) {
    Json::Object o;
    o["kind"] = Json(kind);
    return Json(std::move(o));
}

/// @brief Builds a named `TypeRefIr` JSON object (`enum`, `struct`, or `union`).
/// @param[in] kind Named type kind (`"enum"`, `"struct"`, or `"union"`).
/// @param[in] name Unqualified IR type name.
/// @return JSON object `{"kind": kind, "name": name}`.
inline Json named_type_ir(const char* kind, const std::string& name) {
    Json::Object o;
    o["kind"] = Json(kind);
    o["name"] = Json(name);
    return Json(std::move(o));
}

/// @brief `TypeCodec` specialization for `bool`.
template <>
struct TypeCodec<bool> {
    /// @brief Returns the `SchemaIr` descriptor for `bool`.
    /// @return `{"kind":"bool"}`.
    static Json type_ir() { return simple_type_ir("bool"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON.
    /// @param[in] v Boolean value.
    /// @return JSON boolean node.
    static Json encode(bool v) { return Json(v); }
    /// @brief Decodes a JSON boolean.
    /// @param[in] j Source JSON node.
    /// @return Decoded boolean value.
    static bool decode(const Json& j) { return j.as_bool(); }
};

/// @brief `TypeCodec` specialization for `int32_t`.
template <>
struct TypeCodec<int32_t> {
    /// @brief Returns the `SchemaIr` descriptor for `i32`.
    /// @return `{"kind":"i32"}`.
    static Json type_ir() { return simple_type_ir("i32"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON.
    /// @param[in] v 32-bit signed integer.
    /// @return JSON integer node.
    static Json encode(int32_t v) { return Json(v); }
    /// @brief Decodes a JSON integer into `int32_t`.
    /// @param[in] j Source JSON node.
    /// @return Decoded value.
    static int32_t decode(const Json& j) { return static_cast<int32_t>(j.as_i64()); }
};

/// @brief `TypeCodec` specialization for `int64_t`.
template <>
struct TypeCodec<int64_t> {
    /// @brief Returns the `SchemaIr` descriptor for `i64`.
    /// @return `{"kind":"i64"}`.
    static Json type_ir() { return simple_type_ir("i64"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON with full 64-bit precision.
    /// @param[in] v 64-bit signed integer.
    /// @return JSON integer node.
    static Json encode(int64_t v) { return Json(v); }
    /// @brief Decodes a JSON integer into `int64_t`.
    /// @param[in] j Source JSON node.
    /// @return Decoded value.
    static int64_t decode(const Json& j) { return j.as_i64(); }
};

/// @brief `TypeCodec` specialization for `uint32_t`.
template <>
struct TypeCodec<uint32_t> {
    /// @brief Returns the `SchemaIr` descriptor for `u32`.
    /// @return `{"kind":"u32"}`.
    static Json type_ir() { return simple_type_ir("u32"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON.
    /// @param[in] v 32-bit unsigned integer.
    /// @return JSON integer node.
    static Json encode(uint32_t v) { return Json(v); }
    /// @brief Decodes a JSON integer into `uint32_t`.
    /// @param[in] j Source JSON node.
    /// @return Decoded value.
    static uint32_t decode(const Json& j) { return static_cast<uint32_t>(j.as_u64()); }
};

/// @brief `TypeCodec` specialization for `uint64_t`.
template <>
struct TypeCodec<uint64_t> {
    /// @brief Returns the `SchemaIr` descriptor for `u64`.
    /// @return `{"kind":"u64"}`.
    static Json type_ir() { return simple_type_ir("u64"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON with full 64-bit unsigned precision.
    /// @param[in] v 64-bit unsigned integer.
    /// @return JSON integer node.
    static Json encode(uint64_t v) { return Json(v); }
    /// @brief Decodes a JSON integer into `uint64_t`.
    /// @param[in] j Source JSON node.
    /// @return Decoded value.
    static uint64_t decode(const Json& j) { return j.as_u64(); }
};

/// @brief `TypeCodec` specialization for `float`.
template <>
struct TypeCodec<float> {
    /// @brief Returns the `SchemaIr` descriptor for `f32`.
    /// @return `{"kind":"f32"}`.
    static Json type_ir() { return simple_type_ir("f32"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON.
    /// @param[in] v 32-bit float value.
    /// @return JSON floating-point node.
    static Json encode(float v) { return Json(static_cast<double>(v)); }
    /// @brief Decodes a JSON number into `float`.
    /// @param[in] j Source JSON node.
    /// @return Decoded value.
    static float decode(const Json& j) { return static_cast<float>(j.as_double()); }
};

/// @brief `TypeCodec` specialization for `double`.
template <>
struct TypeCodec<double> {
    /// @brief Returns the `SchemaIr` descriptor for `f64`.
    /// @return `{"kind":"f64"}`.
    static Json type_ir() { return simple_type_ir("f64"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON.
    /// @param[in] v 64-bit double value.
    /// @return JSON floating-point node.
    static Json encode(double v) { return Json(v); }
    /// @brief Decodes a JSON number into `double`.
    /// @param[in] j Source JSON node.
    /// @return Decoded value.
    static double decode(const Json& j) { return j.as_double(); }
};

/// @brief `TypeCodec` specialization for `std::string`.
template <>
struct TypeCodec<std::string> {
    /// @brief Returns the `SchemaIr` descriptor for `string`.
    /// @return `{"kind":"string"}`.
    static Json type_ir() { return simple_type_ir("string"); }
    /// @brief No-op registration for primitive types.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes `v` to JSON.
    /// @param[in] v UTF-8 string value.
    /// @return JSON string node.
    static Json encode(const std::string& v) { return Json(v); }
    /// @brief Decodes a JSON string.
    /// @param[in] j Source JSON node.
    /// @return Decoded UTF-8 string.
    static std::string decode(const Json& j) { return j.as_string(); }
};

/// @brief `TypeCodec` specialization for raw bytes (`std::vector<uint8_t>` encoded as Base64).
template <>
struct TypeCodec<std::vector<uint8_t>> {
    /// @brief Returns the `SchemaIr` descriptor for `bytes`.
    /// @return `{"kind":"bytes"}`.
    static Json type_ir() { return simple_type_ir("bytes"); }
    /// @brief No-op registration for built-in bytes type.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Encodes raw bytes as RFC 4648 Base64 JSON string.
    /// @param[in] v Input byte buffer.
    /// @return Base64-encoded JSON string.
    static Json encode(const std::vector<uint8_t>& v) { return Json(base64_encode(v)); }
    /// @brief Decodes a Base64 JSON string into raw bytes.
    /// @param[in] j Source JSON string node.
    /// @return Decoded byte buffer.
    static std::vector<uint8_t> decode(const Json& j) { return base64_decode(j.as_string()); }
};

/// @brief `TypeCodec` specialization for arbitrary `vivarium::Json` values.
template <>
struct TypeCodec<Json> {
    /// @brief Returns the `SchemaIr` descriptor for `json_value`.
    /// @return `{"kind":"json_value"}`.
    static Json type_ir() { return simple_type_ir("json_value"); }
    /// @brief No-op registration for built-in JSON value type.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Passes `v` through verbatim.
    /// @param[in] v JSON value.
    /// @return Copy of `v`.
    static Json encode(const Json& v) { return v; }
    /// @brief Passes `j` through verbatim.
    /// @param[in] j JSON value.
    /// @return Copy of `j`.
    static Json decode(const Json& j) { return j; }
};

/// @brief `TypeCodec` specialization for `vivarium::BlobRef`.
template <>
struct TypeCodec<BlobRef> {
    /// @brief Returns the `SchemaIr` descriptor for `blob_ref`.
    /// @return `{"kind":"blob_ref"}`.
    static Json type_ir() { return simple_type_ir("blob_ref"); }
    /// @brief No-op registration for built-in `BlobRef`.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Serializes a `BlobRef` descriptor.
    /// @param[in] v Source `BlobRef`.
    /// @return Wire JSON representation.
    static Json encode(const BlobRef& v) { return v.to_json(); }
    /// @brief Deserializes a `BlobRef` descriptor.
    /// @param[in] j Wire JSON object.
    /// @return Parsed `BlobRef`.
    static BlobRef decode(const Json& j) { return BlobRef::from_json(j); }
};

/// @brief `TypeCodec` specialization for `vivarium::TensorRef`.
template <>
struct TypeCodec<TensorRef> {
    /// @brief Returns the `SchemaIr` descriptor for `tensor_ref`.
    /// @return `{"kind":"tensor_ref"}`.
    static Json type_ir() { return simple_type_ir("tensor_ref"); }
    /// @brief No-op registration for built-in `TensorRef`.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { (void)reg; }
    /// @brief Serializes a `TensorRef` descriptor.
    /// @param[in] v Source `TensorRef`.
    /// @return Wire JSON representation.
    static Json encode(const TensorRef& v) { return v.to_json(); }
    /// @brief Deserializes a `TensorRef` descriptor.
    /// @param[in] j Wire JSON object.
    /// @return Parsed `TensorRef`.
    static TensorRef decode(const Json& j) { return TensorRef::from_json(j); }
};

/// @brief `TypeCodec` specialization for `std::optional<T>`.
/// @tparam T Inner non-optional type.
template <typename T>
struct TypeCodec<std::optional<T>> {
    static_assert(!is_optional<std::decay_t<T>>::value, "nested std::optional<std::optional<T>> is not supported by SchemaIr");
    /// @brief Returns the `SchemaIr` descriptor for `Option<T>`.
    /// @return `{"kind":"option","inner":...}`.
    static Json type_ir() {
        Json::Object o;
        o["kind"] = Json("option");
        o["inner"] = TypeCodec<std::decay_t<T>>::type_ir();
        return Json(std::move(o));
    }
    /// @brief Registers the wrapped inner type.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { TypeCodec<std::decay_t<T>>::register_type(reg); }
    /// @brief Encodes an optional value (`null` when empty).
    /// @param[in] v Source optional value.
    /// @return Encoded JSON value or `null`.
    static Json encode(const std::optional<T>& v) {
        return v.has_value() ? TypeCodec<std::decay_t<T>>::encode(*v) : Json(nullptr);
    }
    /// @brief Decodes an optional value (`std::nullopt` on `null`).
    /// @param[in] j Source JSON node.
    /// @return Decoded optional value.
    static std::optional<T> decode(const Json& j) {
        return j.is_null() ? std::nullopt : std::optional<T>(TypeCodec<std::decay_t<T>>::decode(j));
    }
};

/// @brief `TypeCodec` specialization for `std::vector<T>` (excluding `uint8_t`, mapped to `bytes`).
/// @tparam T Element type.
template <typename T>
struct TypeCodec<std::vector<T>, std::enable_if_t<!std::is_same_v<std::decay_t<T>, uint8_t>>> {
    /// @brief Returns the `SchemaIr` descriptor for `List<T>`.
    /// @return `{"kind":"list","element":...}`.
    static Json type_ir() {
        Json::Object o;
        o["kind"] = Json("list");
        o["element"] = TypeCodec<std::decay_t<T>>::type_ir();
        return Json(std::move(o));
    }
    /// @brief Registers the element type transitively.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { TypeCodec<std::decay_t<T>>::register_type(reg); }
    /// @brief Encodes a vector into a JSON array.
    /// @param[in] v Source vector.
    /// @return JSON array node.
    static Json encode(const std::vector<T>& v) {
        Json::Array arr;
        arr.reserve(v.size());
        for (const auto& el : v) arr.push_back(TypeCodec<std::decay_t<T>>::encode(el));
        return Json(std::move(arr));
    }
    /// @brief Decodes a JSON array into a vector.
    /// @param[in] j Source JSON array node.
    /// @return Decoded vector.
    static std::vector<T> decode(const Json& j) {
        std::vector<T> out;
        const auto& arr = j.as_array();
        out.reserve(arr.size());
        for (const auto& el : arr) out.push_back(TypeCodec<std::decay_t<T>>::decode(el));
        return out;
    }
};

/// @brief `TypeCodec` specialization for `std::map<std::string, V>`.
/// @tparam V Map value type.
template <typename V>
struct TypeCodec<std::map<std::string, V>> {
    /// @brief Returns the `SchemaIr` descriptor for `Map<string, V>`.
    /// @return `{"kind":"map","value":...}`.
    static Json type_ir() {
        Json::Object o;
        o["kind"] = Json("map");
        o["value"] = TypeCodec<std::decay_t<V>>::type_ir();
        return Json(std::move(o));
    }
    /// @brief Registers the value type transitively.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) { TypeCodec<std::decay_t<V>>::register_type(reg); }
    /// @brief Encodes a string-keyed map into a JSON object.
    /// @param[in] m Source map.
    /// @return JSON object node.
    static Json encode(const std::map<std::string, V>& m) {
        Json::Object obj;
        for (const auto& [k, v] : m) obj[k] = TypeCodec<std::decay_t<V>>::encode(v);
        return Json(std::move(obj));
    }
    /// @brief Decodes a JSON object into a string-keyed map.
    /// @param[in] j Source JSON object node.
    /// @return Decoded map.
    static std::map<std::string, V> decode(const Json& j) {
        std::map<std::string, V> out;
        for (const auto& [k, v] : j.as_object()) out[k] = TypeCodec<std::decay_t<V>>::decode(v);
        return out;
    }
};

/// @brief `TypeCodec` specialization for enums registered with `VIVARIUM_ENUM`.
/// @tparam T Registered enum type.
template <typename T>
struct TypeCodec<T, std::enable_if_t<EnumTraits<T>::kRegistered>> {
    /// @brief Returns the `SchemaIr` descriptor for this enum.
    /// @return `{"kind":"enum","name":...}`.
    static Json type_ir() { return named_type_ir("enum", EnumTraits<T>::name()); }
    /// @brief Registers this enum's members into `reg`.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) {
        std::string ename = EnumTraits<T>::name();
        if (!reg.template claim<T>(ename)) return;
        Json::Object e;
        e["name"] = Json(ename);
        Json::Array members;
        for (const auto& [mname, mval] : EnumTraits<T>::members()) {
            Json::Object m;
            m["name"] = Json(mname);
            m["value"] = Json(static_cast<int32_t>(mval));
            members.push_back(Json(std::move(m)));
        }
        e["members"] = Json(std::move(members));
        reg.enums.push_back(Json(std::move(e)));
    }
    /// @brief Encodes an enum value as its wire 32-bit integer discriminant.
    /// @param[in] v Enum value.
    /// @return JSON integer node.
    static Json encode(T v) { return Json(static_cast<int32_t>(v)); }
    /// @brief Decodes a wire integer discriminant back to `T`.
    /// @param[in] j Source JSON integer node.
    /// @return Decoded enum value.
    static T decode(const Json& j) { return static_cast<T>(static_cast<int32_t>(j.as_i64())); }
};

/// @brief `TypeCodec` specialization for structs registered with `VIVARIUM_STRUCT`.
/// @tparam T Registered struct type.
template <typename T>
struct TypeCodec<T, std::enable_if_t<StructTraits<T>::kRegistered>> {
    /// @brief Returns the `SchemaIr` descriptor for this struct.
    /// @return `{"kind":"struct","name":...}`.
    static Json type_ir() { return named_type_ir("struct", StructTraits<T>::name()); }
    /// @brief Registers this struct and all field types transitively into `reg`.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) {
        std::string sname = StructTraits<T>::name();
        if (!reg.template claim<T>(sname)) return;
        Json::Object s;
        s["name"] = Json(sname);
        s["fields"] = StructTraits<T>::fields_ir(reg);
        reg.structs.push_back(Json(std::move(s)));
    }
    /// @brief Encodes a struct instance into a JSON object.
    /// @param[in] v Struct value.
    /// @return JSON object node.
    static Json encode(const T& v) { return StructTraits<T>::encode(v); }
    /// @brief Decodes a JSON object into a struct instance.
    /// @param[in] j Source JSON object node.
    /// @return Decoded struct value.
    static T decode(const Json& j) { return StructTraits<T>::decode(j); }
};

/// @brief `TypeCodec` specialization for `std::variant` unions registered with `VIVARIUM_UNION`.
/// @tparam T Registered `std::variant<...>` type.
template <typename T>
struct TypeCodec<T, std::enable_if_t<UnionTraits<T>::kRegistered>> {
    /// @brief Returns the `SchemaIr` descriptor for this union.
    /// @return `{"kind":"union","name":...}`.
    static Json type_ir() { return named_type_ir("union", UnionTraits<T>::name()); }
    /// @brief Registers this union and every variant's fields into `reg`.
    /// @param[in,out] reg Active schema registry.
    static void register_type(SchemaRegistry& reg) {
        std::string uname = UnionTraits<T>::name();
        if (!reg.template claim<T>(uname)) return;
        Json::Object u;
        u["name"] = Json(uname);
        u["variants"] = UnionTraits<T>::variants_ir(reg);
        reg.unions.push_back(Json(std::move(u)));
    }
    /// @brief Encodes a union alternative with a `"kind"` discriminator property.
    /// @param[in] v Active variant value.
    /// @return Tagged JSON object node.
    static Json encode(const T& v) { return UnionTraits<T>::encode(v); }
    /// @brief Decodes a tagged JSON object into its matching variant alternative.
    /// @param[in] j Source tagged JSON object node.
    /// @return Decoded variant value.
    static T decode(const Json& j) { return UnionTraits<T>::decode(j); }
};

/// @brief Converts a C++ default value into a normalized `DefaultValueIr` JSON object.
/// @tparam ParamT Declared RPC parameter type.
/// @tparam DefaultT Supplied default value type.
/// @param[in] value Default value instance.
/// @return Normalized `DefaultValueIr` JSON representation.
template <typename ParamT, typename DefaultT>
inline Json default_value_ir(const DefaultT& value) {
    using P = std::decay_t<ParamT>;
    using D = std::decay_t<DefaultT>;
    if constexpr (is_optional<P>::value) {
        if constexpr (std::is_same_v<D, std::nullopt_t> || std::is_same_v<D, std::nullptr_t>) {
            return simple_type_ir("none");
        } else if constexpr (is_optional<D>::value) {
            if (!value.has_value()) return simple_type_ir("none");
            return default_value_ir<typename P::value_type>(*value);
        } else {
            return default_value_ir<typename P::value_type>(value);
        }
    } else if constexpr (std::is_same_v<P, bool>) {
        Json::Object o;
        o["kind"] = Json("bool");
        o["value"] = Json(static_cast<bool>(value));
        return Json(std::move(o));
    } else if constexpr (std::is_same_v<P, int32_t> || std::is_same_v<P, int64_t> || std::is_same_v<P, uint32_t>) {
        Json::Object o;
        o["kind"] = Json("int");
        o["value"] = Json(static_cast<int64_t>(value));
        return Json(std::move(o));
    } else if constexpr (std::is_same_v<P, uint64_t>) {
        uint64_t uv = static_cast<uint64_t>(value);
        Json::Object o;
        if (uv <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            o["kind"] = Json("int");
            o["value"] = Json(static_cast<int64_t>(uv));
        } else {
            o["kind"] = Json("uint");
            o["value"] = Json(uv);
        }
        return Json(std::move(o));
    } else if constexpr (std::is_same_v<P, float> || std::is_same_v<P, double>) {
        double dv = static_cast<double>(value);
        if (!std::isfinite(dv)) {
            throw std::invalid_argument("floating-point default value must be finite");
        }
        Json::Object o;
        o["kind"] = Json("float");
        o["value"] = Json(dv);
        return Json(std::move(o));
    } else if constexpr (std::is_same_v<P, std::string>) {
        Json::Object o;
        o["kind"] = Json("string");
        o["value"] = Json(std::string(value));
        return Json(std::move(o));
    } else if constexpr (is_vector<P>::value && !std::is_same_v<P, std::vector<uint8_t>>) {
        if (!value.empty()) {
            throw std::invalid_argument("SchemaIr only supports empty list defaults");
        }
        return simple_type_ir("empty_list");
    } else if constexpr (EnumTraits<P>::kRegistered) {
        int32_t raw = static_cast<int32_t>(value);
        for (const auto& [mname, mval] : EnumTraits<P>::members()) {
            if (mval == raw) {
                // DefaultValueIr::EnumVariant uses snake_case "int_value" (no camelCase rename in ir.rs).
                Json::Object inner;
                inner["enum"] = Json(EnumTraits<P>::name());
                inner["member"] = Json(mname);
                inner["int_value"] = Json(raw);
                Json::Object o;
                o["kind"] = Json("enum_variant");
                o["value"] = Json(std::move(inner));
                return Json(std::move(o));
            }
        }
        throw std::invalid_argument("unknown enum default discriminant");
    } else {
        throw std::invalid_argument("unsupported default value type for parameter");
    }
}

/// @brief Appends a single struct field descriptor to `fields` and registers its type.
/// @tparam FieldT Decayed member type.
/// @param[in,out] reg Active schema registry.
/// @param[in,out] fields Destination JSON array of `FieldIr` objects.
/// @param[in] name Wire field name.
/// @param[in] forbid_kind Reject `"kind"` inside tagged union variants.
template <typename FieldT>
inline void append_field_ir(SchemaRegistry& reg, Json::Array& fields, const char* name, bool forbid_kind) {
    std::string fname(name);
    if (forbid_kind && fname == "kind") {
        throw std::invalid_argument("union variant field cannot be named 'kind'");
    }
    TypeCodec<std::decay_t<FieldT>>::register_type(reg);
    Json::Object f;
    f["name"] = Json(std::move(fname));
    f["type"] = TypeCodec<std::decay_t<FieldT>>::type_ir();
    fields.push_back(Json(std::move(f)));
}

/// @brief Builds variant `SchemaIr` entries for every alternative in `std::variant<Vs...>`.
/// @tparam VariantT Active union variant type.
/// @param[in,out] reg Active schema registry.
/// @param[in,out] out Destination JSON array of variant objects.
template <typename VariantT>
inline void append_variant_ir(SchemaRegistry& reg, Json::Array& out) {
    static_assert(StructTraits<VariantT>::kRegistered, "every union variant must be registered with VIVARIUM_STRUCT or VIVARIUM_STRUCT_EMPTY");
    Json::Object v;
    v["name"] = Json(StructTraits<VariantT>::name());
    v["fields"] = StructTraits<VariantT>::fields_ir(reg, true);
    out.push_back(Json(std::move(v)));
}

/// @brief Decodes a single tagged union JSON object against a single candidate variant type.
/// @tparam UnionT Destination `std::variant<...>` type.
/// @tparam VariantT Candidate variant struct type.
/// @param[in] kind Discriminator string read from `j.at("kind")`.
/// @param[in] j Source tagged JSON object.
/// @param[out] matched Set to `true` when `kind` matched `VariantT`.
/// @param[out] out Populated with the decoded variant on match.
template <typename UnionT, typename VariantT>
inline void try_decode_variant(std::string_view kind, const Json& j, bool& matched, std::optional<UnionT>& out) {
    if (!matched && kind == StructTraits<VariantT>::name()) {
        out.emplace(StructTraits<VariantT>::decode(j));
        matched = true;
    }
}

/// @brief Unpacks a member function signature into return type, context flag, and wire parameter types.
/// @tparam MemFn Member function pointer type.
template <typename MemFn>
struct MethodTraits;

/// @brief Helper inspecting whether the first parameter is `const RequestContext&`.
/// @tparam Args Parameter pack of a member function.
template <typename... Args>
struct FirstIsContext : std::false_type {};

/// @brief Specialization matching a non-empty parameter list.
/// @tparam First First parameter type.
/// @tparam Rest Remaining parameter types.
template <typename First, typename... Rest>
struct FirstIsContext<First, Rest...>
    : std::bool_constant<std::is_same_v<std::decay_t<First>, RequestContext>> {};

/// @brief Helper stripping a leading `RequestContext` parameter type if present.
/// @tparam HasCtx True when the first parameter is `RequestContext`.
/// @tparam Args Full parameter pack.
template <bool HasCtx, typename... Args>
struct WireParams;

/// @brief Keeps all parameter types when no context parameter is present.
/// @tparam Args Parameter pack.
template <typename... Args>
struct WireParams<false, Args...> {
    /// @brief Tuple of decayed wire parameter types.
    using tuple = std::tuple<std::decay_t<Args>...>;
};

/// @brief Drops the leading `RequestContext` parameter type.
/// @tparam Ctx Context parameter type.
/// @tparam Rest Wire parameter types.
template <typename Ctx, typename... Rest>
struct WireParams<true, Ctx, Rest...> {
    /// @brief Tuple of decayed wire parameter types.
    using tuple = std::tuple<std::decay_t<Rest>...>;
};

/// @brief Specialization for non-const member functions.
/// @tparam R Return type.
/// @tparam H Handler class type.
/// @tparam Args Full parameter pack.
template <typename R, typename H, typename... Args>
struct MethodTraits<R (H::*)(Args...)> {
    /// @brief Method return type.
    using return_type = R;
    /// @brief Handler class type.
    using handler_type = H;
    /// @brief True when the first parameter receives `const RequestContext&`.
    static constexpr bool kHasContext = FirstIsContext<Args...>::value;
    /// @brief Tuple of wire RPC parameter types.
    using wire_params = typename WireParams<kHasContext, Args...>::tuple;
};

/// @brief Decodes a struct field, requiring non-optional fields to be present in `j`.
/// @tparam FieldT Decayed member type.
/// @param[in] j Source JSON object.
/// @param[in] name Wire field name.
/// @param[out] dst Destination field reference.
template <typename FieldT>
inline void decode_struct_field(const Json& j, const char* name, FieldT& dst) {
    if (!j.contains(name)) {
        if constexpr (is_optional<std::decay_t<FieldT>>::value) {
            dst = std::nullopt;
            return;
        } else {
            throw std::invalid_argument(std::string("missing required struct field '") + name + "'");
        }
    }
    dst = TypeCodec<std::decay_t<FieldT>>::decode(j.at(name));
}

/// @brief Descriptor for a required struct field accessed via pointer-to-member.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
template <typename StructT, typename FieldT>
struct ReqFieldDesc {
    /// @brief Pointer to the struct data member.
    FieldT StructT::* member;
    /// @brief Wire JSON property name.
    const char* name;
};

/// @brief Descriptor for a defaulted struct field accessed via pointer-to-member.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @tparam DefaultT Stored default literal type.
template <typename StructT, typename FieldT, typename DefaultT>
struct DefFieldDesc {
    /// @brief Pointer to the struct data member.
    FieldT StructT::* member;
    /// @brief Wire JSON property name.
    const char* name;
    /// @brief Default value lowered into `SchemaIr` and applied when omitted on the wire.
    DefaultT default_value;
};

/// @brief Creates a required field descriptor for `VIVARIUM_STRUCT_FIELDS`.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @param[in] member Pointer to the struct data member.
/// @param[in] name Wire JSON property name.
/// @return Required field descriptor.
template <typename StructT, typename FieldT>
inline ReqFieldDesc<StructT, FieldT> make_req_field(FieldT StructT::* member, const char* name) {
    return ReqFieldDesc<StructT, FieldT>{member, name};
}

/// @brief Creates a defaulted field descriptor for `VIVARIUM_STRUCT_FIELDS`.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @tparam DefaultT Default literal type.
/// @param[in] member Pointer to the struct data member.
/// @param[in] name Wire JSON property name.
/// @param[in] default_value Default value lowered into `SchemaIr` and applied when omitted.
/// @return Defaulted field descriptor.
template <typename StructT, typename FieldT, typename DefaultT>
inline DefFieldDesc<StructT, FieldT, std::decay_t<DefaultT>> make_def_field(
    FieldT StructT::* member,
    const char* name,
    DefaultT&& default_value) {
    return DefFieldDesc<StructT, FieldT, std::decay_t<DefaultT>>{
        member,
        name,
        std::forward<DefaultT>(default_value),
    };
}

/// @brief Converts a single required or defaulted field descriptor to `FieldIr` JSON.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @param[in] desc Field descriptor.
/// @param[in,out] reg Active schema registry.
/// @param[in,out] fields Destination JSON array.
/// @param[in] forbid_kind Reject `"kind"` inside tagged union variants.
template <typename StructT, typename FieldT>
inline void append_desc_ir(
    const ReqFieldDesc<StructT, FieldT>& desc,
    SchemaRegistry& reg,
    Json::Array& fields,
    bool forbid_kind) {
    append_field_ir<FieldT>(reg, fields, desc.name, forbid_kind);
}

/// @brief Converts a defaulted field descriptor to `FieldIr` JSON with `"default"`.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @tparam DefaultT Default literal type.
/// @param[in] desc Field descriptor.
/// @param[in,out] reg Active schema registry.
/// @param[in,out] fields Destination JSON array.
/// @param[in] forbid_kind Reject `"kind"` inside tagged union variants.
template <typename StructT, typename FieldT, typename DefaultT>
inline void append_desc_ir(
    const DefFieldDesc<StructT, FieldT, DefaultT>& desc,
    SchemaRegistry& reg,
    Json::Array& fields,
    bool forbid_kind) {
    std::string fname(desc.name);
    if (forbid_kind && fname == "kind") {
        throw std::invalid_argument("union variant field cannot be named 'kind'");
    }
    TypeCodec<std::decay_t<FieldT>>::register_type(reg);
    Json::Object f;
    f["name"] = Json(std::move(fname));
    f["type"] = TypeCodec<std::decay_t<FieldT>>::type_ir();
    f["default"] = default_value_ir<std::decay_t<FieldT>>(desc.default_value);
    fields.push_back(Json(std::move(f)));
}

/// @brief Appends `FieldIr` entries for every descriptor in a tuple.
/// @tparam Descs Field descriptor tuple element types.
/// @param[in] descs Tuple of field descriptors.
/// @param[in,out] reg Active schema registry.
/// @param[in,out] fields Destination JSON array.
/// @param[in] forbid_kind Reject `"kind"` inside tagged union variants.
template <typename... Descs>
inline void collect_fields_ir(
    const std::tuple<Descs...>& descs,
    SchemaRegistry& reg,
    Json::Array& fields,
    bool forbid_kind) {
    std::apply([&](const auto&... d) { (append_desc_ir(d, reg, fields, forbid_kind), ...); }, descs);
}

/// @brief Encodes every field described in `descs` from `v` into JSON object `o`.
/// @tparam StructT Owning struct type.
/// @tparam Descs Field descriptor tuple element types.
/// @param[in] descs Tuple of field descriptors.
/// @param[in] v Source struct instance.
/// @param[in,out] o Destination JSON object.
template <typename StructT, typename... Descs>
inline void encode_fields(const std::tuple<Descs...>& descs, const StructT& v, Json::Object& o) {
    std::apply([&](const auto&... d) {
        ((o[d.name] = TypeCodec<std::decay_t<decltype(v.*(d.member))>>::encode(v.*(d.member))), ...);
    }, descs);
}

/// @brief Decodes a required field descriptor from `j` into `out`.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @param[in] desc Field descriptor.
/// @param[in] j Source JSON object.
/// @param[out] out Destination struct instance.
template <typename StructT, typename FieldT>
inline void decode_desc(const ReqFieldDesc<StructT, FieldT>& desc, const Json& j, StructT& out) {
    decode_struct_field(j, desc.name, out.*(desc.member));
}

/// @brief Decodes a defaulted field descriptor from `j`, applying `desc.default_value` when omitted.
/// @tparam StructT Owning struct type.
/// @tparam FieldT Member value type.
/// @tparam DefaultT Default literal type.
/// @param[in] desc Field descriptor.
/// @param[in] j Source JSON object.
/// @param[out] out Destination struct instance.
template <typename StructT, typename FieldT, typename DefaultT>
inline void decode_desc(
    const DefFieldDesc<StructT, FieldT, DefaultT>& desc,
    const Json& j,
    StructT& out) {
    if (!j.contains(desc.name)) {
        if constexpr (is_optional<std::decay_t<FieldT>>::value) {
            if constexpr (std::is_same_v<std::decay_t<DefaultT>, std::nullopt_t> ||
                          std::is_same_v<std::decay_t<DefaultT>, std::nullptr_t>) {
                out.*(desc.member) = std::nullopt;
            } else {
                out.*(desc.member) = static_cast<typename std::decay_t<FieldT>::value_type>(desc.default_value);
            }
        } else if constexpr (std::is_same_v<std::decay_t<FieldT>, std::string>) {
            out.*(desc.member) = std::string(desc.default_value);
        } else {
            out.*(desc.member) = static_cast<FieldT>(desc.default_value);
        }
        return;
    }
    out.*(desc.member) = TypeCodec<std::decay_t<FieldT>>::decode(j.at(desc.name));
}

/// @brief Decodes every field described in `descs` from `j` into `out`.
/// @tparam StructT Owning struct type.
/// @tparam Descs Field descriptor tuple element types.
/// @param[in] descs Tuple of field descriptors.
/// @param[in] j Source JSON object.
/// @param[out] out Destination struct instance.
template <typename StructT, typename... Descs>
inline void decode_fields(const std::tuple<Descs...>& descs, const Json& j, StructT& out) {
    std::apply([&](const auto&... d) { (decode_desc(d, j, out), ...); }, descs);
}

/// @brief Specialization for `const` member functions.
/// @tparam R Return type.
/// @tparam H Handler class type.
/// @tparam Args Full parameter pack.
template <typename R, typename H, typename... Args>
struct MethodTraits<R (H::*)(Args...) const> : MethodTraits<R (H::*)(Args...)> {};

/// @brief Specialization for `noexcept` non-const member functions.
/// @tparam R Return type.
/// @tparam H Handler class type.
/// @tparam Args Full parameter pack.
template <typename R, typename H, typename... Args>
struct MethodTraits<R (H::*)(Args...) noexcept> : MethodTraits<R (H::*)(Args...)> {};

/// @brief Specialization for `const noexcept` member functions.
/// @tparam R Return type.
/// @tparam H Handler class type.
/// @tparam Args Full parameter pack.
template <typename R, typename H, typename... Args>
struct MethodTraits<R (H::*)(Args...) const noexcept> : MethodTraits<R (H::*)(Args...)> {};

/// @brief Trait extracting success and error types from `Expected<T, E>` (including `void`).
/// @tparam R Return type of a handler method.
template <typename R>
struct ReturnMeta {
    /// @brief True for `void` and `Expected<void, E>`.
    static constexpr bool kIsVoid = std::is_void_v<R>;
    /// @brief True when `R` carries a domain error struct or union.
    static constexpr bool kHasDomainError = false;
    /// @brief Registers return/error types and returns `returnType` IR JSON (or `null` for void).
    /// @param[in,out] reg Active schema registry.
    /// @return `TypeRefIr` JSON or `null`.
    static Json register_and_get_return_ir(SchemaRegistry& reg) {
        if constexpr (!std::is_void_v<R>) {
            TypeCodec<std::decay_t<R>>::register_type(reg);
            return TypeCodec<std::decay_t<R>>::type_ir();
        } else {
            (void)reg;
            return Json(nullptr);
        }
    }
    /// @brief Registers error type and returns its IR name if present.
    /// @param[in,out] reg Active schema registry.
    /// @return Empty optional when no domain error is declared.
    static std::optional<std::string> register_and_get_error_name(SchemaRegistry& reg) {
        (void)reg;
        return std::nullopt;
    }
    /// @brief Invokes `fn` and encodes the result as `Expected<Json, RpcError>`.
    /// @tparam Fn Zero-arg callable returning `R`.
    /// @param[in] fn Invocation wrapper.
    /// @return Wire result or `RpcError`.
    template <typename Fn>
    static Expected<Json, RpcError> call(Fn&& fn) {
        if constexpr (std::is_void_v<R>) {
            fn();
            return Json(nullptr);
        } else {
            return TypeCodec<std::decay_t<R>>::encode(fn());
        }
    }
};

/// @brief Specialization for `Expected<T, E>` carrying a typed payload and error.
/// @tparam T Success payload type.
/// @tparam E Error type (`RpcError` or registered struct/union).
template <typename T, typename E>
struct ReturnMeta<Expected<T, E>> {
    /// @brief False because `T` is non-void.
    static constexpr bool kIsVoid = false;
    /// @brief Registers `T` and returns its IR descriptor.
    /// @param[in,out] reg Active schema registry.
    /// @return `TypeRefIr` JSON for `T`.
    static Json register_and_get_return_ir(SchemaRegistry& reg) {
        TypeCodec<std::decay_t<T>>::register_type(reg);
        return TypeCodec<std::decay_t<T>>::type_ir();
    }
    /// @brief Registers `E` when it is a registered struct or union and returns its IR name.
    /// @param[in,out] reg Active schema registry.
    /// @return Struct/union IR name, or empty for `RpcError`.
    static std::optional<std::string> register_and_get_error_name(SchemaRegistry& reg) {
        using ErrT = std::decay_t<E>;
        if constexpr (std::is_same_v<ErrT, RpcError>) {
            (void)reg;
            return std::nullopt;
        } else {
            static_assert(StructTraits<ErrT>::kRegistered || UnionTraits<ErrT>::kRegistered,
                "Expected error type must be RpcError or a VIVARIUM_STRUCT/VIVARIUM_UNION type");
            TypeCodec<ErrT>::register_type(reg);
            if constexpr (StructTraits<ErrT>::kRegistered) return StructTraits<ErrT>::name();
            else return UnionTraits<ErrT>::name();
        }
    }
    /// @brief Invokes `fn` and maps success/error values onto the JSON-RPC wire format.
    /// @tparam Fn Zero-arg callable returning `Expected<T, E>`.
    /// @param[in] fn Invocation wrapper.
    /// @return Encoded JSON success payload or `RpcError`.
    template <typename Fn>
    static Expected<Json, RpcError> call(Fn&& fn) {
        auto res = fn();
        if (res.has_value()) return TypeCodec<std::decay_t<T>>::encode(res.value());
        using ErrT = std::decay_t<E>;
        if constexpr (std::is_same_v<ErrT, RpcError>) {
            return Expected<Json, RpcError>::err(res.error());
        } else {
            return Expected<Json, RpcError>::err(
                RpcError::domain("domain error", TypeCodec<ErrT>::encode(res.error())));
        }
    }
};

/// @brief Specialization for `Expected<void, E>` carrying only a typed error.
/// @tparam E Error type (`RpcError` or registered struct/union).
template <typename E>
struct ReturnMeta<Expected<void, E>> {
    /// @brief True because no success payload is returned.
    static constexpr bool kIsVoid = true;
    /// @brief No-op because void methods emit no `returnType`.
    /// @param[in,out] reg Active schema registry.
    /// @return JSON `null`.
    static Json register_and_get_return_ir(SchemaRegistry& reg) {
        (void)reg;
        return Json(nullptr);
    }
    /// @brief Registers `E` when it is a registered struct or union and returns its IR name.
    /// @param[in,out] reg Active schema registry.
    /// @return Struct/union IR name, or empty for `RpcError`.
    static std::optional<std::string> register_and_get_error_name(SchemaRegistry& reg) {
        return ReturnMeta<Expected<int32_t, E>>::register_and_get_error_name(reg);
    }
    /// @brief Invokes `fn` and maps void success or typed error to the JSON-RPC wire format.
    /// @tparam Fn Zero-arg callable returning `Expected<void, E>`.
    /// @param[in] fn Invocation wrapper.
    /// @return JSON `null` on success or `RpcError` on failure.
    template <typename Fn>
    static Expected<Json, RpcError> call(Fn&& fn) {
        auto res = fn();
        if (res.has_value()) return Json(nullptr);
        using ErrT = std::decay_t<E>;
        if constexpr (std::is_same_v<ErrT, RpcError>) {
            return Expected<Json, RpcError>::err(res.error());
        } else {
            return Expected<Json, RpcError>::err(
                RpcError::domain("domain error", TypeCodec<ErrT>::encode(res.error())));
        }
    }
};

}  // namespace detail

/// @brief Wire parameter descriptor without a default value.
struct ArgSpec {
    /// @brief Wire JSON parameter name.
    std::string name;
    /// @brief Optional documentation summary emitted to the Python guest SDK.
    std::string summary;

    /// @brief Attaches a documentation summary to this parameter.
    /// @param[in] text Human-readable parameter description.
    /// @return Reference to `*this` for fluent chaining.
    ArgSpec& doc(std::string text) {
        summary = std::move(text);
        return *this;
    }
    /// @brief Indicates whether this parameter carries a default value.
    /// @retval false Required parameter.
    static constexpr bool kHasDefault = false;
};

/// @brief Wire parameter descriptor carrying a typed default value.
/// @tparam T Stored default value type.
template <typename T>
struct ArgSpecDefault {
    /// @brief Wire JSON parameter name.
    std::string name;
    /// @brief Default value applied when omitted by the caller.
    T default_value;
    /// @brief Optional documentation summary emitted to the Python guest SDK.
    std::string summary;

    /// @brief Attaches a documentation summary to this parameter.
    /// @param[in] text Human-readable parameter description.
    /// @return Reference to `*this` for fluent chaining.
    ArgSpecDefault& doc(std::string text) {
        summary = std::move(text);
        return *this;
    }
    /// @brief Indicates whether this parameter carries a default value.
    /// @retval true Optional parameter with default.
    static constexpr bool kHasDefault = true;
};

/// @brief Declares a required RPC parameter name for `Contract::command` or `Contract::query`.
/// @param[in] name Wire JSON parameter name.
/// @return Required parameter descriptor.
inline ArgSpec arg(std::string name) {
    return ArgSpec{std::move(name), {}};
}

/// @brief Declares an optional RPC parameter with a typed default value.
/// @tparam T Default value type.
/// @param[in] name Wire JSON parameter name.
/// @param[in] default_value Default value lowered into `SchemaIr` and applied when omitted.
/// @return Optional parameter descriptor.
template <typename T>
inline ArgSpecDefault<std::decay_t<T>> arg(std::string name, T&& default_value) {
    return ArgSpecDefault<std::decay_t<T>>{std::move(name), std::forward<T>(default_value), {}};
}

/// @brief Typed C++20 RPC contract builder, schema exporter, and request dispatcher.
/// @tparam Handler Host handler class implementing the registered member functions.
template <typename Handler>
class Contract {
public:
    /// @brief Creates a new RPC contract for the specified Python package name.
    /// @param[in] package_name Snake-case Python package identifier (for example `"my_app"`).
    explicit Contract(std::string package_name)
        : package_name_(std::move(package_name)),
          env_prefix_(detail::default_env_prefix(package_name_)),
          app_folder_(detail::default_app_folder(package_name_)) {}

    /// @brief Overrides the uppercase environment variable prefix.
    /// @param[in] prefix Environment variable prefix matching `[A-Z0-9_]+`.
    /// @return Reference to `*this` for fluent chaining.
    Contract& env_prefix(std::string prefix) {
        env_prefix_ = std::move(prefix);
        return *this;
    }

    /// @brief Overrides the session discovery directory name.
    /// @param[in] folder Folder name without path separators.
    /// @return Reference to `*this` for fluent chaining.
    Contract& app_folder(std::string folder) {
        app_folder_ = std::move(folder);
        return *this;
    }

    /// @brief Registers a state-mutating RPC command bound to a member function pointer.
    /// @tparam MemFn Member function pointer type on `Handler`.
    /// @tparam ArgSpecs Parameter metadata pack returned by `vivarium::arg(...)`.
    /// @param[in] wire_name Wire method name (`"ns.name"` or `"name"`).
    /// @param[in] fn Member function pointer executed under the writer gate.
    /// @param[in] args Parameter descriptors matching the function's non-context parameters.
    /// @return Reference to `*this` for fluent chaining.
    template <typename MemFn, typename... ArgSpecs>
    Contract& command(const std::string& wire_name, MemFn fn, ArgSpecs&&... args) {
        register_method(false, wire_name, "", fn, std::forward<ArgSpecs>(args)...);
        return *this;
    }

    /// @brief Registers a read-only RPC query bound to a member function pointer.
    /// @tparam MemFn Member function pointer type on `Handler`.
    /// @tparam ArgSpecs Parameter metadata pack returned by `vivarium::arg(...)`.
    /// @param[in] wire_name Wire method name (`"ns.name"` or `"name"`).
    /// @param[in] fn Member function pointer executed concurrently on the reader gate.
    /// @param[in] args Parameter descriptors matching the function's non-context parameters.
    /// @return Reference to `*this` for fluent chaining.
    template <typename MemFn, typename... ArgSpecs>
    Contract& query(const std::string& wire_name, MemFn fn, ArgSpecs&&... args) {
        using Traits = detail::MethodTraits<MemFn>;
        static_assert(!detail::ReturnMeta<typename Traits::return_type>::kIsVoid,
            "query methods must return a non-void value");
        register_method(true, wire_name, "", fn, std::forward<ArgSpecs>(args)...);
        return *this;
    }

    /// @brief Declares a typed broadcast event topic on this contract.
    /// @tparam Payload Event payload type mapped via `TypeCodec`.
    /// @param[in] topic Wire event topic name (`"ns.event"` or `"event"`).
    /// @param[in] summary Optional documentation summary emitted into the Python SDK.
    /// @return Reference to `*this` for fluent chaining.
    template <typename Payload>
    Contract& event(const std::string& topic, std::string summary = {}) {
        auto [ns, name] = detail::split_wire_name(topic);
        if (!event_topics_.insert(topic).second) {
            throw std::invalid_argument("duplicate event topic: " + topic);
        }
        detail::TypeCodec<std::decay_t<Payload>>::register_type(registry_);
        Json::Object ev;
        ev["topic"] = Json(topic);
        ev["namespace"] = Json(ns);
        ev["name"] = Json(name);
        if (!summary.empty()) ev["summary"] = Json(std::move(summary));
        ev["payloadType"] = detail::TypeCodec<std::decay_t<Payload>>::type_ir();
        events_.push_back(Json(std::move(ev)));
        return *this;
    }

    /// @brief Builds the deterministic normalized `SchemaIr` JSON (`schemaVersion: "0.1"`).
    /// @return Compact JSON string accepted by `vivarium_host_create` and `vivarium_python_export_sdk`.
    [[nodiscard]] std::string schema_json() const {
        Json::Object root;
        root["schemaVersion"] = Json("0.1");
        root["packageName"] = Json(package_name_);
        root["envPrefix"] = Json(env_prefix_);
        root["appFolder"] = Json(app_folder_);
        root["enums"] = Json(registry_.enums);
        root["structs"] = Json(registry_.structs);
        root["unions"] = Json(registry_.unions);
        root["methods"] = Json(methods_ir_);
        root["events"] = Json(events_);
        return Json(std::move(root)).dump();
    }

    /// @brief Exports the Python guest SDK package generated by the Rust core from this contract.
    /// @param[in] out_dir Destination directory receiving `<package_name>/`.
    void export_python_sdk(const std::filesystem::path& out_dir) const {
        vivarium::export_python_sdk(schema_json(), out_dir);
    }

    /// @brief Reports whether `method` was registered as a read-only query.
    /// @param[in] method Wire RPC method name.
    /// @return `true` for queries; otherwise `false`.
    [[nodiscard]] bool is_query(const std::string& method) const {
        return state_->queries.count(method) > 0;
    }

    /// @brief Dispatches a decoded JSON-RPC request to the matching method on `handler`.
    /// @param[in,out] handler Target handler instance.
    /// @param[in] ctx Per-request execution context.
    /// @param[in] method Wire RPC method name.
    /// @param[in] params JSON object containing incoming RPC arguments.
    /// @return Encoded JSON result or structured `RpcError`.
    Expected<Json, RpcError> dispatch(
        Handler& handler,
        const RequestContext& ctx,
        const std::string& method,
        const Json& params) const {
        return dispatch_with_state(*state_, handler, ctx, method, params);
    }

    /// @brief Serializes and broadcasts a typed event payload over `host`.
    /// @tparam Payload Event payload type mapped via `TypeCodec`.
    /// @param[in] host Active `Host` instance.
    /// @param[in] topic Wire event topic name.
    /// @param[in] payload Typed event payload.
    template <typename Payload>
    void publish_event(const Host& host, const std::string& topic, const Payload& payload) const {
        host.publish_event(topic, detail::TypeCodec<std::decay_t<Payload>>::encode(payload));
    }

    /// @brief Constructs a `Host` bound directly to this contract's runtime state and `handler`.
    /// @param[in,out] handler Handler instance that must outlive the returned `Host`.
    /// @param[in] opts Optional host runtime options.
    /// @param[in] tx Optional transaction lifecycle callbacks.
    /// @return Newly constructed unstarted `Host`.
    [[nodiscard]] std::unique_ptr<Host> make_host(
        Handler& handler,
        HostOptions opts = {},
        TransactionCallbacks tx = {}) const {
        // Capture shared runtime state by value so temporary/moved Contract objects never dangle.
        auto state = state_;
        return std::make_unique<Host>(
            schema_json(),
            [state, &handler](const RequestContext& ctx, const std::string& method, const Json& params) {
                return dispatch_with_state(*state, handler, ctx, method, params);
            },
            [state](const std::string& method) { return state->queries.count(method) > 0; },
            std::move(opts),
            std::move(tx));
    }

private:
    /// @brief Type-erased handler invocation closure stored per wire method name.
    using DispatchFn = std::function<Expected<Json, RpcError>(Handler&, const RequestContext&, const Json&)>;

    /// @brief Shared immutable-at-runtime dispatch table owned via `std::shared_ptr` so `Host` outlives `Contract`.
    struct RuntimeState {
        /// @brief Set of wire method names marked as queries.
        std::set<std::string> queries;
        /// @brief Map from wire method name to type-erased dispatch closure.
        std::unordered_map<std::string, DispatchFn> dispatchers;
    };

    /// @brief Dispatches a request against an explicit `RuntimeState` without touching `this`.
    /// @param[in] st Shared runtime dispatch table.
    /// @param[in,out] handler Target handler instance.
    /// @param[in] ctx Per-request execution context.
    /// @param[in] method Wire RPC method name.
    /// @param[in] params JSON object containing incoming RPC arguments.
    /// @return Encoded JSON result or structured `RpcError`.
    static Expected<Json, RpcError> dispatch_with_state(
        const RuntimeState& st,
        Handler& handler,
        const RequestContext& ctx,
        const std::string& method,
        const Json& params) {
        auto it = st.dispatchers.find(method);
        if (it == st.dispatchers.end()) {
            return Expected<Json, RpcError>::err(
                RpcError::make(kErrMethodNotFound, "unknown method: " + method));
        }
        try {
            return it->second(handler, ctx, params);
        } catch (const std::exception& ex) {
            return Expected<Json, RpcError>::err(RpcError::make(kErrInternal, ex.what()));
        } catch (...) {
            return Expected<Json, RpcError>::err(RpcError::make(kErrInternal, "unhandled exception"));
        }
    }

    /// @brief Decodes one parameter value from `params` or applies its `ArgSpecDefault`.
    /// @tparam ParamT Declared parameter type.
    /// @tparam SpecT `ArgSpec` or `ArgSpecDefault<D>`.
    /// @param[in] params Incoming JSON parameter object.
    /// @param[in] spec Parameter name and optional default.
    /// @return Decoded parameter value.
    template <typename ParamT, typename SpecT>
    static ParamT decode_param(const Json& params, const SpecT& spec) {
        if (params.is_object() && params.contains(spec.name)) {
            const Json& val = params.at(spec.name);
            if constexpr (std::decay_t<SpecT>::kHasDefault &&
                          !detail::is_optional<std::decay_t<ParamT>>::value &&
                          !std::is_same_v<std::decay_t<ParamT>, Json>) {
                if (val.is_null()) {
                    return static_cast<ParamT>(spec.default_value);
                }
            }
            return detail::TypeCodec<ParamT>::decode(val);
        }
        if constexpr (std::decay_t<SpecT>::kHasDefault) {
            return static_cast<ParamT>(spec.default_value);
        } else {
            throw std::invalid_argument("missing parameter '" + spec.name + "'");
        }
    }

    /// @brief Registers one command or query method, its `SchemaIr` metadata, and dispatch closure.
    /// @tparam MemFn Member function pointer type.
    /// @tparam ArgSpecs Tuple of `ArgSpec` / `ArgSpecDefault` descriptors.
    /// @param[in] is_qry True for queries; false for commands.
    /// @param[in] wire_name Wire method identifier.
    /// @param[in] summary Optional method documentation summary.
    /// @param[in] fn Member function pointer.
    /// @param[in] args Parameter descriptor pack.
    template <typename MemFn, typename... ArgSpecs>
    void register_method(
        bool is_qry,
        const std::string& wire_name,
        const std::string& summary,
        MemFn fn,
        ArgSpecs&&... args) {
        using Traits = detail::MethodTraits<MemFn>;
        using WireTuple = typename Traits::wire_params;
        using RetT = typename Traits::return_type;
        static_assert(std::tuple_size_v<WireTuple> == sizeof...(ArgSpecs),
            "number of vivarium::arg(...) descriptors must match non-context method parameters");

        auto [ns, name] = detail::split_wire_name(wire_name);
        if (state_->dispatchers.count(wire_name) > 0) {
            throw std::invalid_argument("duplicate method wire name: " + wire_name);
        }

        // Capture descriptors by value so the dispatch lambda stays valid after registration returns.
        auto specs = std::make_tuple(std::decay_t<ArgSpecs>(std::forward<ArgSpecs>(args))...);

        Json::Array params_ir;
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            (void)params_ir;
            (void)specs;
            (void)std::initializer_list<int>{([&]() {
                using ParamT = std::tuple_element_t<Is, WireTuple>;
                const auto& sp = std::get<Is>(specs);
                detail::TypeCodec<ParamT>::register_type(registry_);
                Json::Object p;
                p["name"] = Json(sp.name);
                p["type"] = detail::TypeCodec<ParamT>::type_ir();
                if constexpr (std::decay_t<decltype(sp)>::kHasDefault) {
                    p["default"] = detail::default_value_ir<ParamT>(sp.default_value);
                }
                if (!sp.summary.empty()) p["summary"] = Json(sp.summary);
                params_ir.push_back(Json(std::move(p)));
            }(), 0)...};
        }(std::make_index_sequence<sizeof...(ArgSpecs)>{});

        Json::Object m;
        m["wireName"] = Json(wire_name);
        m["namespace"] = Json(ns);
        m["name"] = Json(name);
        m["kind"] = Json(is_qry ? "query" : "command");
        if (!summary.empty()) m["summary"] = Json(summary);
        m["params"] = Json(std::move(params_ir));
        Json ret_ir = detail::ReturnMeta<RetT>::register_and_get_return_ir(registry_);
        if (!ret_ir.is_null()) m["returnType"] = std::move(ret_ir);
        if (auto err_name = detail::ReturnMeta<RetT>::register_and_get_error_name(registry_)) {
            m["errorType"] = Json(*err_name);
        }
        methods_ir_.push_back(Json(std::move(m)));
        if (is_qry) state_->queries.insert(wire_name);

        state_->dispatchers[wire_name] = [fn, specs = std::move(specs)](
            Handler& handler,
            const RequestContext& ctx,
            const Json& params) -> Expected<Json, RpcError> {
            (void)specs;
            if (!params.is_null() && !params.is_object()) {
                return Expected<Json, RpcError>::err(
                    RpcError::make(kErrInvalidParams, "RPC params must be a JSON object"));
            }
            // Decode arguments inside an isolated try block so decode failures yield -32602
            // while exceptions thrown by handler business logic propagate to -32603.
            std::optional<WireTuple> decoded_args;
            try {
                [&]<size_t... Is>(std::index_sequence<Is...>) {
                    decoded_args.emplace(
                        decode_param<std::tuple_element_t<Is, WireTuple>>(params, std::get<Is>(specs))...);
                }(std::make_index_sequence<sizeof...(ArgSpecs)>{});
            } catch (const std::exception& ex) {
                return Expected<Json, RpcError>::err(RpcError::make(kErrInvalidParams, ex.what()));
            }
            return [&]<size_t... Is>(std::index_sequence<Is...>) -> Expected<Json, RpcError> {
                return detail::ReturnMeta<RetT>::call([&]() -> RetT {
                    if constexpr (Traits::kHasContext) {
                        return (handler.*fn)(ctx, std::move(std::get<Is>(*decoded_args))...);
                    } else {
                        (void)ctx;
                        return (handler.*fn)(std::move(std::get<Is>(*decoded_args))...);
                    }
                });
            }(std::make_index_sequence<sizeof...(ArgSpecs)>{});
        };
    }

    /// @brief Snake-case Python package identifier.
    std::string package_name_;
    /// @brief Uppercase environment variable prefix.
    std::string env_prefix_;
    /// @brief Session discovery directory name.
    std::string app_folder_;
    /// @brief Deduplicated enum, struct, and union IR registry.
    detail::SchemaRegistry registry_;
    /// @brief Ordered `MethodIr` JSON entries.
    Json::Array methods_ir_;
    /// @brief Ordered `EventIr` JSON entries.
    Json::Array events_;
    /// @brief Registered wire event topic names used for duplicate detection.
    std::unordered_set<std::string> event_topics_;
    /// @brief Shared runtime query set and dispatch table captured by value in `make_host`.
    std::shared_ptr<RuntimeState> state_ = std::make_shared<RuntimeState>();
};

}  // namespace vivarium

/// @cond INTERNAL
#define VIVARIUM_PP_EXPAND(x) x
#define VIVARIUM_PP_CAT_I(a, b) a##b
#define VIVARIUM_PP_CAT(a, b) VIVARIUM_PP_CAT_I(a, b)
#define VIVARIUM_PP_NARG_I(_1,_2,_3,_4,_5,_6,_7,_8,_9,_10,_11,_12,_13,_14,_15,_16,N,...) N
#define VIVARIUM_PP_NARG(...) VIVARIUM_PP_EXPAND(VIVARIUM_PP_NARG_I(__VA_ARGS__,16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1,0))

#define VIVARIUM_FE_1(M, T, x) M(T, x)
#define VIVARIUM_FE_2(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_1(M, T, __VA_ARGS__))
#define VIVARIUM_FE_3(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_2(M, T, __VA_ARGS__))
#define VIVARIUM_FE_4(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_3(M, T, __VA_ARGS__))
#define VIVARIUM_FE_5(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_4(M, T, __VA_ARGS__))
#define VIVARIUM_FE_6(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_5(M, T, __VA_ARGS__))
#define VIVARIUM_FE_7(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_6(M, T, __VA_ARGS__))
#define VIVARIUM_FE_8(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_7(M, T, __VA_ARGS__))
#define VIVARIUM_FE_9(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_8(M, T, __VA_ARGS__))
#define VIVARIUM_FE_10(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_9(M, T, __VA_ARGS__))
#define VIVARIUM_FE_11(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_10(M, T, __VA_ARGS__))
#define VIVARIUM_FE_12(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_11(M, T, __VA_ARGS__))
#define VIVARIUM_FE_13(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_12(M, T, __VA_ARGS__))
#define VIVARIUM_FE_14(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_13(M, T, __VA_ARGS__))
#define VIVARIUM_FE_15(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_14(M, T, __VA_ARGS__))
#define VIVARIUM_FE_16(M, T, x, ...) M(T, x) VIVARIUM_PP_EXPAND(VIVARIUM_FE_15(M, T, __VA_ARGS__))
#define VIVARIUM_FOR_EACH(M, T, ...) VIVARIUM_PP_EXPAND(VIVARIUM_PP_CAT(VIVARIUM_FE_, VIVARIUM_PP_NARG(__VA_ARGS__))(M, T, __VA_ARGS__))

#define VIVARIUM_ENUM_ENTRY(T, m) { #m, static_cast<int32_t>(T::m) },
#define VIVARIUM_FIELD_IR(T, f) ::vivarium::detail::append_field_ir<decltype(std::declval<T>().f)>(reg, fields, #f, forbid_kind);
#define VIVARIUM_FIELD_ENC(T, f) o[#f] = ::vivarium::detail::TypeCodec<std::decay_t<decltype(v.f)>>::encode(v.f);
#define VIVARIUM_FIELD_DEC(T, f) ::vivarium::detail::decode_struct_field(j, #f, out.f);
#define VIVARIUM_UNION_IR(U, V) ::vivarium::detail::append_variant_ir<V>(reg, out);
#define VIVARIUM_UNION_DEC(U, V) ::vivarium::detail::try_decode_variant<U, V>(kind, j, matched, out);

/// @brief Registers an `int32_t`-backed enum for C++20 `vivarium::Contract` definitions (invoke at global scope).
#define VIVARIUM_ENUM(EnumType, ...) \
    namespace vivarium { \
    template <> struct EnumTraits<EnumType> { \
        static constexpr bool kRegistered = true; \
        static std::string name() { return detail::strip_qualifiers(#EnumType); } \
        static std::vector<std::pair<std::string, int32_t>> members() { \
            return { VIVARIUM_FOR_EACH(VIVARIUM_ENUM_ENTRY, EnumType, __VA_ARGS__) }; \
        } \
    }; \
    }

/// @brief Registers an empty aggregate struct for C++20 `vivarium::Contract` definitions (invoke at global scope).
#define VIVARIUM_STRUCT_EMPTY(StructType) \
    namespace vivarium { \
    template <> struct StructTraits<StructType> { \
        static constexpr bool kRegistered = true; \
        static std::string name() { return detail::strip_qualifiers(#StructType); } \
        static Json fields_ir(detail::SchemaRegistry&, bool = false) { return Json(Json::Array{}); } \
        static Json encode(const StructType&) { return Json(Json::Object{}); } \
        static StructType decode(const Json& j) { \
            if (!j.is_object()) { \
                throw std::invalid_argument("expected JSON object for struct " #StructType); \
            } \
            return StructType{}; \
        } \
    }; \
    }

/// @brief Declares a required field inside `VIVARIUM_STRUCT_FIELDS`.
#define VIVARIUM_FIELD(StructType, field) ::vivarium::detail::make_req_field(&StructType::field, #field)
/// @brief Declares a defaulted field inside `VIVARIUM_STRUCT_FIELDS`.
#define VIVARIUM_FIELD_DEFAULT(StructType, field, ...) ::vivarium::detail::make_def_field(&StructType::field, #field, __VA_ARGS__)

/// @brief Registers an aggregate struct with explicit required/defaulted field descriptors (invoke at global scope).
#define VIVARIUM_STRUCT_FIELDS(StructType, ...) \
    namespace vivarium { \
    template <> struct StructTraits<StructType> { \
        static constexpr bool kRegistered = true; \
        static std::string name() { return detail::strip_qualifiers(#StructType); } \
        static auto descriptors() { return std::make_tuple(__VA_ARGS__); } \
        static Json fields_ir(detail::SchemaRegistry& reg, bool forbid_kind = false) { \
            Json::Array fields; \
            detail::collect_fields_ir(descriptors(), reg, fields, forbid_kind); \
            return Json(std::move(fields)); \
        } \
        static Json encode(const StructType& v) { \
            Json::Object o; \
            detail::encode_fields(descriptors(), v, o); \
            return Json(std::move(o)); \
        } \
        static StructType decode(const Json& j) { \
            if (!j.is_object()) { \
                throw std::invalid_argument("expected JSON object for struct " #StructType); \
            } \
            StructType out{}; \
            detail::decode_fields(descriptors(), j, out); \
            return out; \
        } \
    }; \
    }

/// @brief Registers an aggregate struct with 1..16 fields for C++20 `vivarium::Contract` definitions (invoke at global scope).
#define VIVARIUM_STRUCT(StructType, ...) \
    namespace vivarium { \
    template <> struct StructTraits<StructType> { \
        static constexpr bool kRegistered = true; \
        static std::string name() { return detail::strip_qualifiers(#StructType); } \
        static Json fields_ir(detail::SchemaRegistry& reg, bool forbid_kind = false) { \
            Json::Array fields; \
            VIVARIUM_FOR_EACH(VIVARIUM_FIELD_IR, StructType, __VA_ARGS__) \
            return Json(std::move(fields)); \
        } \
        static Json encode(const StructType& v) { \
            Json::Object o; \
            VIVARIUM_FOR_EACH(VIVARIUM_FIELD_ENC, StructType, __VA_ARGS__) \
            return Json(std::move(o)); \
        } \
        static StructType decode(const Json& j) { \
            if (!j.is_object()) { \
                throw std::invalid_argument("expected JSON object for struct " #StructType); \
            } \
            StructType out{}; \
            VIVARIUM_FOR_EACH(VIVARIUM_FIELD_DEC, StructType, __VA_ARGS__) \
            return out; \
        } \
    }; \
    }

/// @brief Registers a `std::variant` alias as a tagged `{"kind":"..."}` union (invoke at global scope).
#define VIVARIUM_UNION(UnionAlias, ...) \
    namespace vivarium { \
    template <> struct UnionTraits<UnionAlias> { \
        static constexpr bool kRegistered = true; \
        static std::string name() { return detail::strip_qualifiers(#UnionAlias); } \
        static Json variants_ir(detail::SchemaRegistry& reg) { \
            Json::Array out; \
            VIVARIUM_FOR_EACH(VIVARIUM_UNION_IR, UnionAlias, __VA_ARGS__) \
            return Json(std::move(out)); \
        } \
        static Json encode(const UnionAlias& v) { \
            return std::visit([](const auto& alt) -> Json { \
                using AltT = std::decay_t<decltype(alt)>; \
                Json encoded = detail::TypeCodec<AltT>::encode(alt); \
                encoded.as_object_mut()["kind"] = Json(StructTraits<AltT>::name()); \
                return encoded; \
            }, v); \
        } \
        static UnionAlias decode(const Json& j) { \
            std::string kind = j.at("kind").as_string(); \
            bool matched = false; \
            std::optional<UnionAlias> out; \
            VIVARIUM_FOR_EACH(VIVARIUM_UNION_DEC, UnionAlias, __VA_ARGS__) \
            if (!out.has_value()) { \
                throw std::runtime_error("unknown union variant kind: " + kind); \
            } \
            return std::move(*out); \
        } \
    }; \
    }
/// @endcond
