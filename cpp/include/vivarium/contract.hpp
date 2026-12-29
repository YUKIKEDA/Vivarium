/// @file contract.hpp
/// @brief Code-first RPC contract definition, schema collection, and JSON codec customization points.
/// @details Provides TypeCodec specializations for primitives, containers, TensorRef, and JsonValue,
///          field and enum descriptor helpers, the compiled Contract router, fluent ContractBuilder and
///          CQRS TypedContractBuilder APIs, and the registration macros VIVARIUM_ENUM, VIVARIUM_ENUM_VALUE,
///          VIVARIUM_DTO, and VIVARIUM_EMPTY_DTO.

#pragma once

#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/json.hpp"
#include "vivarium/schema.hpp"
#include "vivarium/tensor_ref.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

/// @brief Root namespace for the Vivarium C++ IPC runtime and contract library.
namespace vivarium
{

    /// @brief Registry collecting transitive DTO and enum schemas during Contract construction.
    /// @details Deduplicates discovered schemas by name and tracks active DTO recursion via
    ///          visiting_dtos_ to support self-referential and mutually recursive DTO graphs.
    class SchemaCollector
    {
    public:
        /// @brief Records an enum schema if its name has not already been registered.
        /// @param[in] schema Enum schema metadata to insert.
        void add_enum(const EnumSchema& schema) { enums_by_name_.try_emplace(schema.name, schema); }

        /// @brief Verifies that an enum schema name uniquely identifies @p type_token.
        /// @param[in] name Simple schema name of the enum.
        /// @param[in] type_token Distinct type identity pointer for the C++ enum.
        /// @throws std::invalid_argument If a different C++ enum or DTO already claimed @p name.
        void register_enum_token(const std::string& name, const void* type_token)
        {
            if (dto_tokens_by_name_.contains(name))
            {
                throw std::invalid_argument(
                    "Conflicting Vivarium schema name '" + name + "' between enum and DTO types."
                );
            }
            auto [it, inserted] = enum_tokens_by_name_.try_emplace(name, type_token);
            if (!inserted && it->second != type_token)
            {
                throw std::invalid_argument(
                    "Conflicting Vivarium enum schema name '" + name + "' across distinct C++ types."
                );
            }
        }

        /// @brief Marks a DTO name as visited to guard against infinite schema recursion.
        /// @param[in] name DTO type name being traversed.
        /// @param[in] type_token Optional distinct type identity pointer for collision detection.
        /// @return True on the first visit for name; false if it was already visited.
        /// @throws std::invalid_argument If a different C++ DTO or enum already claimed @p name.
        bool begin_dto(const std::string& name, const void* type_token = nullptr)
        {
            if (type_token != nullptr)
            {
                if (enum_tokens_by_name_.contains(name))
                {
                    throw std::invalid_argument(
                        "Conflicting Vivarium schema name '" + name + "' between DTO and enum types."
                    );
                }
                auto [it, inserted] = dto_tokens_by_name_.try_emplace(name, type_token);
                if (!inserted && it->second != type_token)
                {
                    throw std::invalid_argument(
                        "Conflicting Vivarium DTO schema name '" + name + "' across distinct C++ types."
                    );
                }
            }
            return visiting_dtos_.insert(name).second;
        }

        /// @brief Records a DTO schema if its name has not already been registered.
        /// @param[in] schema DTO schema metadata to insert.
        void add_dto(const DtoSchema& schema) { dtos_by_name_.try_emplace(schema.name, schema); }

        /// @brief Returns all collected enum schemas sorted deterministically by name.
        /// @return Alphabetically sorted vector of EnumSchema entries.
        [[nodiscard]] std::vector<EnumSchema> take_sorted_enums() const
        {
            std::vector<EnumSchema> out;
            out.reserve(enums_by_name_.size());
            for (const auto& [_, e] : enums_by_name_)
            {
                out.push_back(e);
            }
            std::ranges::sort(out, [](const EnumSchema& a, const EnumSchema& b) { return a.name < b.name; });
            return out;
        }

        /// @brief Returns all collected DTO schemas sorted deterministically by name.
        /// @return Alphabetically sorted vector of DtoSchema entries.
        [[nodiscard]] std::vector<DtoSchema> take_sorted_dtos() const
        {
            std::vector<DtoSchema> out;
            out.reserve(dtos_by_name_.size());
            for (const auto& [_, d] : dtos_by_name_)
            {
                out.push_back(d);
            }
            std::ranges::sort(out, [](const DtoSchema& a, const DtoSchema& b) { return a.name < b.name; });
            return out;
        }

    private:
        /// @brief Collected enum schemas keyed by type name.
        std::unordered_map<std::string, EnumSchema> enums_by_name_;
        /// @brief Collected DTO schemas keyed by type name.
        std::unordered_map<std::string, DtoSchema> dtos_by_name_;
        /// @brief Registered enum type identity tokens keyed by schema name.
        std::unordered_map<std::string, const void*> enum_tokens_by_name_;
        /// @brief Registered DTO type identity tokens keyed by schema name.
        std::unordered_map<std::string, const void*> dto_tokens_by_name_;
        /// @brief Set of DTO names already visited during recursive schema traversal.
        std::unordered_set<std::string> visiting_dtos_;
    };

    /// @brief Customization point implemented by primitives, containers, and VIVARIUM_ENUM/VIVARIUM_DTO.
    /// @details Specializations expose is_nullable, describe(), to_json(), from_json(), and optionally
    ///          format_python_literal() and collect_parameters() for DTO request structs.
    /// @tparam T C++ value type being described and marshaled.
    /// @tparam Enable SFINAE enablement parameter defaulted to void.
    template <typename T, typename Enable = void> struct TypeCodec;

    /// @brief Internal implementation helpers for strict JSON numeric decoding and schema ordering.
    namespace detail
    {

        /// @brief True when T is an integral type other than bool (including cv-qualified bool).
        /// @tparam T Candidate type to test.
        template <typename T>
        inline constexpr bool is_supported_int = std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>;

        /// @brief Per-type mutable storage whose address uniquely identifies @p T across translation units.
        /// @tparam T Type whose unique storage address is allocated.
        template <typename T> inline char type_id_storage = '\0';

        /// @brief Returns an RTTI-free process-unique identity pointer for type @p T.
        /// @tparam T Type whose unique token address is requested.
        /// @return Stable opaque pointer identifying @p T.
        template <typename T> [[nodiscard]] const void* type_id_token() noexcept
        {
            return &type_id_storage<T>;
        }

        /// @brief Strips leading/trailing whitespace and any C++ namespace qualifiers (`ns::`) from a type name.
        /// @param[in] raw_type_name Stringified C++ type token (for example `"ns1::sub::Item"`).
        /// @return Simple unqualified identifier (for example `"Item"`).
        [[nodiscard]] constexpr std::string_view strip_namespace_qualifier(std::string_view raw_type_name) noexcept
        {
            while (!raw_type_name.empty() && (raw_type_name.front() == ' ' || raw_type_name.front() == '\t'))
            {
                raw_type_name.remove_prefix(1);
            }
            while (!raw_type_name.empty() && (raw_type_name.back() == ' ' || raw_type_name.back() == '\t'))
            {
                raw_type_name.remove_suffix(1);
            }
            const std::size_t pos = raw_type_name.rfind("::");
            if (pos != std::string_view::npos)
            {
                raw_type_name.remove_prefix(pos + 2);
            }
            return raw_type_name;
        }

        /// @brief Formats a `std::chrono::system_clock::time_point` as a UTC ISO-8601 string without `gmtime`.
        /// @param[in] tp UTC timestamp to format.
        /// @return ISO-8601 string ending in `'Z'` (with microsecond fraction when non-zero).
        [[nodiscard]] inline std::string format_iso8601_utc(const std::chrono::system_clock::time_point& tp)
        {
            const auto us_total = std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch());
            const auto secs_floor = std::chrono::floor<std::chrono::seconds>(us_total);
            const std::int64_t frac_us = (us_total - secs_floor).count();
            const auto sys_secs = std::chrono::sys_seconds(secs_floor);
            const auto day_point = std::chrono::floor<std::chrono::days>(sys_secs);
            const std::chrono::year_month_day ymd(day_point);
            const std::chrono::hh_mm_ss<std::chrono::seconds> hms(sys_secs - day_point);

            char buf[64]{};
            const int year = static_cast<int>(ymd.year());
            const unsigned month = static_cast<unsigned>(ymd.month());
            const unsigned day = static_cast<unsigned>(ymd.day());
            const int hour = static_cast<int>(hms.hours().count());
            const int minute = static_cast<int>(hms.minutes().count());
            const int second = static_cast<int>(hms.seconds().count());
            if (frac_us != 0)
            {
                std::snprintf(
                    buf, sizeof(buf), "%04d-%02u-%02uT%02d:%02d:%02d.%06lldZ", year, month, day, hour, minute, second,
                    static_cast<long long>(frac_us)
                );
            }
            else
            {
                std::snprintf(
                    buf, sizeof(buf), "%04d-%02u-%02uT%02d:%02d:%02dZ", year, month, day, hour, minute, second
                );
            }
            return std::string(buf);
        }

        /// @brief Parses an ISO-8601 UTC or offset timestamp string into `std::chrono::system_clock::time_point`.
        /// @param[in] text Timestamp string (`YYYY-MM-DDTHH:MM:SS[.fraction][Z|+HH:MM|-HH:MM]`).
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Parsed `system_clock::time_point`.
        /// @throws InvalidParamsException When @p text is malformed or represents an invalid calendar date/time.
        [[nodiscard]] inline std::chrono::system_clock::time_point parse_iso8601_utc(
            std::string_view text, std::string_view ctx
        )
        {
            auto parse_digits = [&](std::size_t pos, std::size_t count) -> int
            {
                if (pos + count > text.size())
                {
                    throw InvalidParamsException("Invalid ISO-8601 timestamp for '" + std::string(ctx) + "'.");
                }
                int value = 0;
                for (std::size_t i = 0; i < count; ++i)
                {
                    const char c = text[pos + i];
                    if (c < '0' || c > '9')
                    {
                        throw InvalidParamsException("Invalid ISO-8601 timestamp for '" + std::string(ctx) + "'.");
                    }
                    value = value * 10 + (c - '0');
                }
                return value;
            };

            if (text.size() < 20 || text[4] != '-' || text[7] != '-' || (text[10] != 'T' && text[10] != 't')
                || text[13] != ':' || text[16] != ':')
            {
                throw InvalidParamsException("Invalid ISO-8601 timestamp for '" + std::string(ctx) + "'.");
            }

            const int year = parse_digits(0, 4);
            const unsigned month = static_cast<unsigned>(parse_digits(5, 2));
            const unsigned day = static_cast<unsigned>(parse_digits(8, 2));
            const int hour = parse_digits(11, 2);
            const int minute = parse_digits(14, 2);
            const int second = parse_digits(17, 2);

            const std::chrono::year_month_day ymd{
                std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}
            };
            if (!ymd.ok() || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59)
            {
                throw InvalidParamsException("Out-of-range ISO-8601 timestamp for '" + std::string(ctx) + "'.");
            }

            std::size_t pos = 19;
            std::int64_t frac_us = 0;
            if (pos < text.size() && text[pos] == '.')
            {
                ++pos;
                std::size_t digits = 0;
                std::int64_t scale = 100000;
                while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
                {
                    if (scale > 0)
                    {
                        frac_us += static_cast<std::int64_t>(text[pos] - '0') * scale;
                        scale /= 10;
                    }
                    ++pos;
                    ++digits;
                }
                if (digits == 0)
                {
                    throw InvalidParamsException("Invalid fractional seconds for '" + std::string(ctx) + "'.");
                }
            }

            std::int64_t tz_offset_secs = 0;
            if (pos == text.size())
            {
                throw InvalidParamsException(
                    "ISO-8601 timestamp requires timezone ('Z' or offset) for '" + std::string(ctx) + "'."
                );
            }
            if (text[pos] == 'Z' || text[pos] == 'z')
            {
                ++pos;
            }
            else if (text[pos] == '+' || text[pos] == '-')
            {
                const std::int64_t sign = (text[pos] == '+') ? 1 : -1;
                ++pos;
                if (pos + 5 > text.size() || text[pos + 2] != ':')
                {
                    throw InvalidParamsException("Invalid timezone offset for '" + std::string(ctx) + "'.");
                }
                const int off_h = parse_digits(pos, 2);
                const int off_m = parse_digits(pos + 3, 2);
                if (off_h > 23 || off_m > 59)
                {
                    throw InvalidParamsException("Out-of-range timezone offset for '" + std::string(ctx) + "'.");
                }
                tz_offset_secs =
                    sign * (static_cast<std::int64_t>(off_h) * 3600 + static_cast<std::int64_t>(off_m) * 60);
                pos += 5;
            }
            else
            {
                throw InvalidParamsException("Invalid timezone designator for '" + std::string(ctx) + "'.");
            }
            if (pos != text.size())
            {
                throw InvalidParamsException(
                    "Trailing characters in ISO-8601 timestamp for '" + std::string(ctx) + "'."
                );
            }

            const auto total_us = std::chrono::sys_days(ymd).time_since_epoch() + std::chrono::hours(hour)
                + std::chrono::minutes(minute) + std::chrono::seconds(second - tz_offset_secs)
                + std::chrono::microseconds(frac_us);
            return std::chrono::system_clock::time_point(
                std::chrono::duration_cast<std::chrono::system_clock::duration>(total_us)
            );
        }

        /// @brief Strictly reads a signed 64-bit integer from a JSON value.
        /// @tparam T Target integer type (unused directly; preserved for specialization context).
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded signed 64-bit integer.
        /// @throws InvalidParamsException When val is not an integer or exceeds int64_t range.
        template <typename T> std::int64_t read_int64_strict(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_int64())
            {
                return val.as_int64();
            }
            if (val.is_uint64())
            {
                const std::uint64_t u = val.as_uint64();
                if (u <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                {
                    return static_cast<std::int64_t>(u);
                }
            }
            throw InvalidParamsException("Expected integer for '" + std::string(ctx) + "'.");
        }

        /// @brief Strictly reads an unsigned 64-bit integer from a JSON value.
        /// @tparam T Target unsigned integer type (unused directly; preserved for specialization context).
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded unsigned 64-bit integer.
        /// @throws InvalidParamsException When val is not a non-negative integer.
        template <typename T> std::uint64_t read_uint64_strict(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_uint64())
            {
                return val.as_uint64();
            }
            if (val.is_int64() && val.as_int64() >= 0)
            {
                return static_cast<std::uint64_t>(val.as_int64());
            }
            throw InvalidParamsException("Expected unsigned integer for '" + std::string(ctx) + "'.");
        }

        /// @brief Strictly reads a floating-point number from a JSON number (double, int64, or uint64).
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded double-precision floating-point value.
        /// @throws InvalidParamsException When val is not a JSON number.
        inline double read_double_strict(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_double())
            {
                return val.as_double();
            }
            if (val.is_int64())
            {
                return static_cast<double>(val.as_int64());
            }
            if (val.is_uint64())
            {
                return static_cast<double>(val.as_uint64());
            }
            throw InvalidParamsException("Expected number for '" + std::string(ctx) + "'.");
        }

        /// @brief Stably reorders schema fields so required fields precede fields with defaults.
        /// @param[in] fields Input field schemas in declaration order.
        /// @return New vector containing all required fields followed by optional fields.
        inline std::vector<FieldSchema> order_fields_required_first(std::vector<FieldSchema> fields)
        {
            std::vector<FieldSchema> required;
            std::vector<FieldSchema> optional;
            for (FieldSchema& f : fields)
            {
                if (f.has_default)
                {
                    optional.push_back(std::move(f));
                }
                else
                {
                    required.push_back(std::move(f));
                }
            }
            required.insert(
                required.end(), std::make_move_iterator(optional.begin()), std::make_move_iterator(optional.end())
            );
            return required;
        }

    }  // namespace detail

    /// @brief TypeCodec specialization for boolean values.
    template <> struct TypeCodec<bool>
    {
        /// @brief Booleans do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "bool".
        /// @return Non-nullable primitive TypeDescriptor for "bool".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("bool", false); }

        /// @brief Encodes a bool as a JSON boolean value.
        /// @param[in] value Boolean value to serialize.
        /// @return JSON boolean representation.
        static JsonValue to_json(bool value) { return JsonValue(value); }

        /// @brief Decodes a JSON boolean value strictly without coercion.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded boolean value.
        /// @throws InvalidParamsException When val is not a JSON boolean.
        static bool from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_bool())
            {
                throw InvalidParamsException("Expected boolean for '" + std::string(ctx) + "'.");
            }
            return val.as_bool();
        }

        /// @brief Formats a boolean as a Python literal ("True" or "False").
        /// @param[in] value Boolean value to format.
        /// @return Python boolean literal string.
        static std::string format_python_literal(bool value) { return value ? "True" : "False"; }
    };

    /// @brief TypeCodec specialization for signed and unsigned integer types excluding bool.
    /// @tparam T Integral type satisfying detail::is_supported_int<T>.
    template <typename T> struct TypeCodec<T, std::enable_if_t<detail::is_supported_int<T>>>
    {
        /// @brief Integers do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "int".
        /// @return Non-nullable primitive TypeDescriptor for "int".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("int", false); }

        /// @brief Encodes an integer as a signed or unsigned 64-bit JSON number.
        /// @param[in] value Integer value to serialize.
        /// @return JSON integer representation.
        static JsonValue to_json(T value)
        {
            if constexpr (std::is_signed_v<T>)
            {
                return JsonValue(static_cast<std::int64_t>(value));
            }
            else
            {
                return JsonValue(static_cast<std::uint64_t>(value));
            }
        }

        /// @brief Decodes and range-checks a JSON integer into T.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded integer value of type T.
        /// @throws InvalidParamsException When val is not an integer or is out of range for T.
        static T from_json(const JsonValue& val, std::string_view ctx)
        {
            if constexpr (std::is_signed_v<T>)
            {
                const std::int64_t v = detail::read_int64_strict<T>(val, ctx);
                if (v < static_cast<std::int64_t>(std::numeric_limits<T>::min())
                    || v > static_cast<std::int64_t>(std::numeric_limits<T>::max()))
                {
                    throw InvalidParamsException("Integer out of range for '" + std::string(ctx) + "'.");
                }
                return static_cast<T>(v);
            }
            else
            {
                const std::uint64_t v = detail::read_uint64_strict<T>(val, ctx);
                if (v > static_cast<std::uint64_t>(std::numeric_limits<T>::max()))
                {
                    throw InvalidParamsException("Unsigned integer out of range for '" + std::string(ctx) + "'.");
                }
                return static_cast<T>(v);
            }
        }

        /// @brief Formats an integer value as a decimal Python literal.
        /// @param[in] value Integer value to format.
        /// @return Decimal string representation.
        static std::string format_python_literal(T value) { return std::to_string(value); }
    };

    /// @brief TypeCodec specialization for single-precision float values.
    template <> struct TypeCodec<float>
    {
        /// @brief Floats do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "float".
        /// @return Non-nullable primitive TypeDescriptor for "float".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("float", false); }

        /// @brief Encodes a float as a double-precision JSON number.
        /// @param[in] value Floating-point value to serialize.
        /// @return JSON numeric representation.
        static JsonValue to_json(float value) { return JsonValue(static_cast<double>(value)); }

        /// @brief Decodes a JSON number and narrows it to float.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded single-precision value.
        /// @throws InvalidParamsException When val is not a JSON number.
        static float from_json(const JsonValue& val, std::string_view ctx)
        {
            return static_cast<float>(detail::read_double_strict(val, ctx));
        }

        /// @brief Formats a float value as a JSON/Python-compatible numeric literal.
        /// @param[in] value Floating-point value to format.
        /// @return Formatted floating-point literal string.
        static std::string format_python_literal(float value) { return format_json_float(value); }
    };

    /// @brief TypeCodec specialization for double-precision floating-point values.
    template <> struct TypeCodec<double>
    {
        /// @brief Doubles do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "float".
        /// @return Non-nullable primitive TypeDescriptor for "float".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("float", false); }

        /// @brief Encodes a double as a JSON number.
        /// @param[in] value Double-precision value to serialize.
        /// @return JSON numeric representation.
        static JsonValue to_json(double value) { return JsonValue(value); }

        /// @brief Decodes a JSON number as double.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded double-precision value.
        /// @throws InvalidParamsException When val is not a JSON number.
        static double from_json(const JsonValue& val, std::string_view ctx)
        {
            return detail::read_double_strict(val, ctx);
        }

        /// @brief Formats a double value as a JSON/Python-compatible numeric literal.
        /// @param[in] value Double-precision value to format.
        /// @return Formatted floating-point literal string.
        static std::string format_python_literal(double value) { return format_json_double(value); }
    };

    /// @brief TypeCodec specialization for UTF-8 std::string values.
    template <> struct TypeCodec<std::string>
    {
        /// @brief Strings do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "str".
        /// @return Non-nullable primitive TypeDescriptor for "str".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("str", false); }

        /// @brief Encodes a string as a JSON string value.
        /// @param[in] value String value to serialize.
        /// @return JSON string representation.
        static JsonValue to_json(const std::string& value) { return JsonValue(value); }

        /// @brief Decodes a JSON string value strictly.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded UTF-8 string.
        /// @throws InvalidParamsException When val is not a JSON string.
        static std::string from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_string())
            {
                throw InvalidParamsException("Expected string for '" + std::string(ctx) + "'.");
            }
            return val.as_string();
        }

        /// @brief Formats a std::string as an escaped Python string literal.
        /// @param[in] value String value to escape.
        /// @return Quoted and escaped Python string literal.
        static std::string format_python_literal(const std::string& value) { return json_escape_string(value); }

        /// @brief Formats a std::string_view as an escaped Python string literal.
        /// @param[in] value String view to escape.
        /// @return Quoted and escaped Python string literal.
        static std::string format_python_literal(std::string_view value) { return json_escape_string(value); }
    };

    /// @brief TypeCodec specialization for zero-copy TensorRef descriptors.
    template <> struct TypeCodec<TensorRef>
    {
        /// @brief TensorRef values do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "tensor_ref".
        /// @return Non-nullable primitive TypeDescriptor for "tensor_ref".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("tensor_ref", false); }

        /// @brief Serializes a TensorRef descriptor to JSON.
        /// @param[in] value TensorRef descriptor to encode.
        /// @return JSON object representing the TensorRef.
        static JsonValue to_json(const TensorRef& value) { return value.to_json(); }

        /// @brief Deserializes a TensorRef descriptor from JSON.
        /// @param[in] val JSON value to decode.
        /// @return Validated TensorRef instance.
        /// @throws InvalidParamsException When val does not match the TensorRef wire schema.
        static TensorRef from_json(const JsonValue& val, std::string_view) { return TensorRef::from_json(val); }
    };

    /// @brief TypeCodec specialization for untyped JsonValue payloads.
    template <> struct TypeCodec<JsonValue>
    {
        /// @brief JsonValue may represent JSON null.
        static constexpr bool is_nullable = true;

        /// @brief Returns the schema descriptor for primitive type "any".
        /// @return Primitive TypeDescriptor for "any".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("any", false); }

        /// @brief Returns a copy of the JSON value unchanged.
        /// @param[in] value JSON value to pass through.
        /// @return Identical JsonValue.
        static JsonValue to_json(const JsonValue& value) { return value; }

        /// @brief Returns a copy of the JSON value unchanged.
        /// @param[in] val JSON value to pass through.
        /// @return Identical JsonValue.
        static JsonValue from_json(const JsonValue& val, std::string_view) { return val; }
    };

    /// @brief TypeCodec specialization for nullable std::optional<T> fields.
    /// @tparam T Underlying wrapped value type.
    template <typename T> struct TypeCodec<std::optional<T>>
    {
        /// @brief Optional values accept JSON null and map it to std::nullopt.
        static constexpr bool is_nullable = true;

        /// @brief Describes the underlying type with its nullable flag set to true.
        /// @param[in,out] collector Schema collector receiving any transitive DTO/enum schemas.
        /// @return Nullable TypeDescriptor wrapping T.
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            TypeDescriptor inner = TypeCodec<std::decay_t<T>>::describe(collector);
            inner.nullable = true;
            return inner;
        }

        /// @brief Encodes an optional value as JSON null when empty or delegates to T's codec.
        /// @param[in] value Optional value to serialize.
        /// @return JSON null or encoded inner value.
        static JsonValue to_json(const std::optional<T>& value)
        {
            if (!value.has_value())
            {
                return JsonValue(nullptr);
            }
            return TypeCodec<std::decay_t<T>>::to_json(*value);
        }

        /// @brief Decodes JSON null as std::nullopt or delegates non-null values to T's codec.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded optional value.
        static std::optional<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_null())
            {
                return std::nullopt;
            }
            return TypeCodec<std::decay_t<T>>::from_json(val, ctx);
        }

        /// @brief Formats an optional value as "None" when empty or delegates to T's formatter.
        /// @param[in] value Optional value to format.
        /// @return Python literal string.
        static std::string format_python_literal(const std::optional<T>& value)
        {
            if (!value.has_value())
            {
                return "None";
            }
            return TypeCodec<std::decay_t<T>>::format_python_literal(*value);
        }
    };

    /// @brief TypeCodec specialization for homogeneous std::vector<T> arrays.
    /// @tparam T Element type stored in the vector.
    template <typename T> struct TypeCodec<std::vector<T>>
    {
        /// @brief Vectors do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for an array container of T.
        /// @param[in,out] collector Schema collector receiving element schemas.
        /// @return Container TypeDescriptor with kind "array".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("array", TypeCodec<std::decay_t<T>>::describe(collector), false);
        }

        /// @brief Encodes each vector element into a JSON array.
        /// @param[in] value Vector to serialize.
        /// @return JSON array containing encoded elements.
        static JsonValue to_json(const std::vector<T>& value)
        {
            JsonArray arr;
            arr.reserve(value.size());
            for (const T& item : value)
            {
                arr.push_back(TypeCodec<std::decay_t<T>>::to_json(item));
            }
            return arr;
        }

        /// @brief Decodes a JSON array element-by-element into a std::vector<T>.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded vector of T.
        /// @throws InvalidParamsException When val is not a JSON array or an element fails decoding.
        static std::vector<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_array())
            {
                throw InvalidParamsException("Expected array for '" + std::string(ctx) + "'.");
            }
            std::vector<T> out;
            out.reserve(val.as_array().size());
            for (const JsonValue& item : val.as_array())
            {
                out.push_back(TypeCodec<std::decay_t<T>>::from_json(item, ctx));
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for string-keyed ordered std::map<std::string, V> dictionaries.
    /// @tparam V Mapped value type.
    template <typename V> struct TypeCodec<std::map<std::string, V>>
    {
        /// @brief Maps do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for a dictionary container of V.
        /// @param[in,out] collector Schema collector receiving value schemas.
        /// @return Container TypeDescriptor with kind "dict".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("dict", TypeCodec<std::decay_t<V>>::describe(collector), false);
        }

        /// @brief Encodes each key-value pair into a JSON object.
        /// @param[in] value Map to serialize.
        /// @return JSON object containing encoded entries.
        static JsonValue to_json(const std::map<std::string, V>& value)
        {
            JsonObject obj;
            for (const auto& [k, v] : value)
            {
                obj.set(k, TypeCodec<std::decay_t<V>>::to_json(v));
            }
            return obj;
        }

        /// @brief Decodes a JSON object into a std::map<std::string, V>.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded ordered map.
        /// @throws InvalidParamsException When val is not a JSON object or a value fails decoding.
        static std::map<std::string, V> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected object for '" + std::string(ctx) + "'.");
            }
            std::map<std::string, V> out;
            for (const auto& [k, v] : val.as_object())
            {
                out.emplace(k, TypeCodec<std::decay_t<V>>::from_json(v, ctx));
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for string-keyed hash maps std::unordered_map<std::string, V>.
    /// @tparam V Mapped value type.
    template <typename V> struct TypeCodec<std::unordered_map<std::string, V>>
    {
        /// @brief Unordered maps do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for a dictionary container of V.
        /// @param[in,out] collector Schema collector receiving value schemas.
        /// @return Container TypeDescriptor with kind "dict".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("dict", TypeCodec<std::decay_t<V>>::describe(collector), false);
        }

        /// @brief Encodes each key-value pair into a JSON object.
        /// @param[in] value Unordered map to serialize.
        /// @return JSON object containing encoded entries.
        static JsonValue to_json(const std::unordered_map<std::string, V>& value)
        {
            JsonObject obj;
            for (const auto& [k, v] : value)
            {
                obj.set(k, TypeCodec<std::decay_t<V>>::to_json(v));
            }
            return obj;
        }

        /// @brief Decodes a JSON object into a std::unordered_map<std::string, V>.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded unordered map.
        /// @throws InvalidParamsException When val is not a JSON object or a value fails decoding.
        static std::unordered_map<std::string, V> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected object for '" + std::string(ctx) + "'.");
            }
            std::unordered_map<std::string, V> out;
            for (const auto& [k, v] : val.as_object())
            {
                out.emplace(k, TypeCodec<std::decay_t<V>>::from_json(v, ctx));
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for UTF-8 `std::filesystem::path` values.
    template <> struct TypeCodec<std::filesystem::path>
    {
        /// @brief Paths do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "str".
        /// @return Non-nullable primitive TypeDescriptor for "str".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("str", false); }

        /// @brief Encodes a filesystem path as a UTF-8 JSON string.
        /// @param[in] value Filesystem path to serialize.
        /// @return JSON string representation.
        static JsonValue to_json(const std::filesystem::path& value)
        {
            const std::u8string u8 = value.u8string();
            return JsonValue(std::string(reinterpret_cast<const char*>(u8.data()), u8.size()));
        }

        /// @brief Decodes a UTF-8 JSON string into a `std::filesystem::path`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded filesystem path.
        /// @throws InvalidParamsException When @p val is not a JSON string.
        static std::filesystem::path from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_string())
            {
                throw InvalidParamsException("Expected string for '" + std::string(ctx) + "'.");
            }
            const std::string& s = val.as_string();
            return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
        }

        /// @brief Formats a filesystem path as an escaped Python string literal.
        /// @param[in] value Filesystem path to escape.
        /// @return Quoted and escaped Python string literal.
        static std::string format_python_literal(const std::filesystem::path& value)
        {
            const std::u8string u8 = value.u8string();
            return json_escape_string(std::string_view(reinterpret_cast<const char*>(u8.data()), u8.size()));
        }
    };

    /// @brief TypeCodec specialization for fixed-size `std::array<T, N>` arrays.
    /// @tparam T Element type stored in the array.
    /// @tparam N Compile-time element count.
    template <typename T, std::size_t N> struct TypeCodec<std::array<T, N>>
    {
        /// @brief Fixed-size arrays do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for an array container of T.
        /// @param[in,out] collector Schema collector receiving element schemas.
        /// @return Container TypeDescriptor with kind "array".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("array", TypeCodec<std::decay_t<T>>::describe(collector), false);
        }

        /// @brief Encodes each array element into a JSON array.
        /// @param[in] value Array to serialize.
        /// @return JSON array containing `N` encoded elements.
        static JsonValue to_json(const std::array<T, N>& value)
        {
            JsonArray arr;
            arr.reserve(N);
            for (const T& item : value)
            {
                arr.push_back(TypeCodec<std::decay_t<T>>::to_json(item));
            }
            return arr;
        }

        /// @brief Decodes a JSON array of exact length `N` into `std::array<T, N>`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded fixed-size array.
        /// @throws InvalidParamsException When @p val is not an array or its length does not equal `N`.
        static std::array<T, N> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_array())
            {
                throw InvalidParamsException("Expected array for '" + std::string(ctx) + "'.");
            }
            const JsonArray& arr = val.as_array();
            if (arr.size() != N)
            {
                throw InvalidParamsException(
                    "Expected array of length " + std::to_string(N) + " for '" + std::string(ctx) + "', got "
                    + std::to_string(arr.size()) + "."
                );
            }
            std::array<T, N> out{};
            for (std::size_t i = 0; i < N; ++i)
            {
                out[i] = TypeCodec<std::decay_t<T>>::from_json(arr[i], ctx);
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for `std::deque<T>` sequences.
    /// @tparam T Element type stored in the deque.
    template <typename T> struct TypeCodec<std::deque<T>>
    {
        /// @brief Deques do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for an array container of T.
        /// @param[in,out] collector Schema collector receiving element schemas.
        /// @return Container TypeDescriptor with kind "array".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("array", TypeCodec<std::decay_t<T>>::describe(collector), false);
        }

        /// @brief Encodes each deque element into a JSON array.
        /// @param[in] value Deque to serialize.
        /// @return JSON array containing encoded elements.
        static JsonValue to_json(const std::deque<T>& value)
        {
            JsonArray arr;
            arr.reserve(value.size());
            for (const T& item : value)
            {
                arr.push_back(TypeCodec<std::decay_t<T>>::to_json(item));
            }
            return arr;
        }

        /// @brief Decodes a JSON array element-by-element into a `std::deque<T>`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded deque of T.
        /// @throws InvalidParamsException When @p val is not a JSON array or an element fails decoding.
        static std::deque<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_array())
            {
                throw InvalidParamsException("Expected array for '" + std::string(ctx) + "'.");
            }
            std::deque<T> out;
            for (const JsonValue& item : val.as_array())
            {
                out.push_back(TypeCodec<std::decay_t<T>>::from_json(item, ctx));
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for ordered unique `std::set<T>` collections.
    /// @tparam T Element type stored in the set.
    template <typename T> struct TypeCodec<std::set<T>>
    {
        /// @brief Sets do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for an array container of T.
        /// @param[in,out] collector Schema collector receiving element schemas.
        /// @return Container TypeDescriptor with kind "array".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("array", TypeCodec<std::decay_t<T>>::describe(collector), false);
        }

        /// @brief Encodes each set element into a JSON array.
        /// @param[in] value Set to serialize.
        /// @return JSON array containing encoded elements in sorted order.
        static JsonValue to_json(const std::set<T>& value)
        {
            JsonArray arr;
            arr.reserve(value.size());
            for (const T& item : value)
            {
                arr.push_back(TypeCodec<std::decay_t<T>>::to_json(item));
            }
            return arr;
        }

        /// @brief Decodes a JSON array into a `std::set<T>`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded ordered set.
        /// @throws InvalidParamsException When @p val is not a JSON array or an element fails decoding.
        static std::set<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_array())
            {
                throw InvalidParamsException("Expected array for '" + std::string(ctx) + "'.");
            }
            std::set<T> out;
            for (const JsonValue& item : val.as_array())
            {
                out.insert(TypeCodec<std::decay_t<T>>::from_json(item, ctx));
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for unordered unique `std::unordered_set<T>` collections.
    /// @tparam T Element type stored in the unordered set.
    template <typename T> struct TypeCodec<std::unordered_set<T>>
    {
        /// @brief Unordered sets do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for an array container of T.
        /// @param[in,out] collector Schema collector receiving element schemas.
        /// @return Container TypeDescriptor with kind "array".
        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("array", TypeCodec<std::decay_t<T>>::describe(collector), false);
        }

        /// @brief Encodes each unordered-set element into a JSON array.
        /// @param[in] value Unordered set to serialize.
        /// @return JSON array containing encoded elements.
        static JsonValue to_json(const std::unordered_set<T>& value)
        {
            JsonArray arr;
            arr.reserve(value.size());
            for (const T& item : value)
            {
                arr.push_back(TypeCodec<std::decay_t<T>>::to_json(item));
            }
            return arr;
        }

        /// @brief Decodes a JSON array into a `std::unordered_set<T>`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded unordered set.
        /// @throws InvalidParamsException When @p val is not a JSON array or an element fails decoding.
        static std::unordered_set<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_array())
            {
                throw InvalidParamsException("Expected array for '" + std::string(ctx) + "'.");
            }
            std::unordered_set<T> out;
            out.reserve(val.as_array().size());
            for (const JsonValue& item : val.as_array())
            {
                out.insert(TypeCodec<std::decay_t<T>>::from_json(item, ctx));
            }
            return out;
        }
    };

    /// @brief TypeCodec specialization for `std::chrono::duration<Rep, Period>` encoded as float seconds.
    /// @tparam Rep Underlying tick representation type.
    /// @tparam Period Rational tick period.
    template <typename Rep, typename Period> struct TypeCodec<std::chrono::duration<Rep, Period>>
    {
        /// @brief Durations do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "float" (seconds).
        /// @return Non-nullable primitive TypeDescriptor for "float".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("float", false); }

        /// @brief Encodes a duration as floating-point seconds.
        /// @param[in] value Duration value to serialize.
        /// @return JSON numeric representation in seconds.
        static JsonValue to_json(const std::chrono::duration<Rep, Period>& value)
        {
            return JsonValue(std::chrono::duration<double>(value).count());
        }

        /// @brief Decodes a finite JSON number (seconds) into `std::chrono::duration<Rep, Period>`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded duration value.
        /// @throws InvalidParamsException When @p val is not a finite JSON number.
        static std::chrono::duration<Rep, Period> from_json(const JsonValue& val, std::string_view ctx)
        {
            const double seconds = detail::read_double_strict(val, ctx);
            if (!std::isfinite(seconds))
            {
                throw InvalidParamsException("Duration must be finite for '" + std::string(ctx) + "'.");
            }
            return std::chrono::duration_cast<std::chrono::duration<Rep, Period>>(
                std::chrono::duration<double>(seconds)
            );
        }

        /// @brief Formats a duration as a Python floating-point literal in seconds.
        /// @param[in] value Duration value to format.
        /// @return Formatted floating-point literal string.
        static std::string format_python_literal(const std::chrono::duration<Rep, Period>& value)
        {
            return format_json_double(std::chrono::duration<double>(value).count());
        }
    };

    /// @brief TypeCodec specialization for `std::chrono::system_clock::time_point` encoded as UTC ISO-8601.
    template <> struct TypeCodec<std::chrono::system_clock::time_point>
    {
        /// @brief Timestamps do not accept JSON null.
        static constexpr bool is_nullable [[maybe_unused]] = false;

        /// @brief Returns the schema descriptor for primitive type "str" (ISO-8601 UTC).
        /// @return Non-nullable primitive TypeDescriptor for "str".
        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("str", false); }

        /// @brief Encodes a UTC timestamp as an ISO-8601 string ending in `'Z'`.
        /// @param[in] value Timestamp value to serialize.
        /// @return JSON string representation in ISO-8601 UTC format.
        static JsonValue to_json(const std::chrono::system_clock::time_point& value)
        {
            return JsonValue(detail::format_iso8601_utc(value));
        }

        /// @brief Decodes an ISO-8601 timestamp string into `std::chrono::system_clock::time_point`.
        /// @param[in] val JSON value to decode.
        /// @param[in] ctx Field or parameter name used in error messages.
        /// @return Decoded timestamp value.
        /// @throws InvalidParamsException When @p val is not a valid ISO-8601 string.
        static std::chrono::system_clock::time_point from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_string())
            {
                throw InvalidParamsException("Expected ISO-8601 string for '" + std::string(ctx) + "'.");
            }
            return detail::parse_iso8601_utc(val.as_string(), ctx);
        }

        /// @brief Formats a timestamp as a quoted ISO-8601 UTC Python string literal.
        /// @param[in] value Timestamp value to format.
        /// @return Quoted Python string literal.
        static std::string format_python_literal(const std::chrono::system_clock::time_point& value)
        {
            return json_escape_string(detail::format_iso8601_utc(value));
        }
    };

    /// @brief Metadata descriptor binding a DTO struct member pointer to wire/schema names and defaults.
    /// @tparam OwnerT Struct type owning the described member.
    /// @tparam MemberT Type of the bound data member.
    template <typename OwnerT, typename MemberT> struct FieldDescriptor  // NOLINT(bugprone-exception-escape)
    {
        /// @brief Canonical field name used to derive camelCase wire, PascalCase C#, and snake_case Python names.
        std::string_view name;
        /// @brief Pointer to the corresponding member on OwnerT.
        MemberT OwnerT::* member;
        /// @brief True when this field is optional and carries a default value.
        bool has_default = false;
        /// @brief Typed default value applied when the field is omitted or null (if non-nullable).
        std::optional<MemberT> default_value;
        /// @brief Optional human-readable documentation summary emitted in the schema.
        std::string_view summary;

        /// @brief Converts this descriptor into a language-neutral FieldSchema entry.
        /// @param[in,out] collector Schema collector receiving any referenced DTO or enum types.
        /// @return Populated FieldSchema with casing variants, type descriptor, default literal, and summary.
        [[nodiscard]] FieldSchema to_schema(SchemaCollector& collector) const
        {
            FieldSchema fs;
            fs.csharp_name = to_pascal_case(name);
            fs.wire_name = to_camel_case(name);
            fs.python_name = to_python_ident(name, /*avoid_self=*/true);
            fs.type = TypeCodec<std::decay_t<MemberT>>::describe(collector);
            fs.has_default = has_default;
            if (has_default && default_value.has_value())
            {
                if constexpr (requires(const std::decay_t<MemberT>& v) {
                                  TypeCodec<std::decay_t<MemberT>>::format_python_literal(v);
                              })
                {
                    fs.default_python_literal = TypeCodec<std::decay_t<MemberT>>::format_python_literal(*default_value);
                }
            }
            if (!summary.empty())
            {
                fs.summary = std::string(summary);
            }
            return fs;
        }

        /// @brief Serializes this member from instance into out under its camelCase wire name.
        /// @param[in] instance Source DTO instance to read from.
        /// @param[in,out] out Destination JSON object receiving the encoded property.
        void write_json(const OwnerT& instance, JsonObject& out) const
        {
            out.set(to_camel_case(name), TypeCodec<std::decay_t<MemberT>>::to_json(instance.*member));
        }

        /// @brief Deserializes this member from obj into instance, applying defaults or nullability rules.
        /// @param[in] obj Source JSON object.
        /// @param[in,out] instance Destination DTO instance to populate.
        /// @throws InvalidParamsException When a required field is missing or a non-nullable field is null with no
        /// default.
        void read_json(const JsonObject& obj, OwnerT& instance) const
        {
            const std::string wire = to_camel_case(name);
            const JsonValue* val = obj.find(wire);
            if (val == nullptr)
            {
                if (has_default && default_value.has_value())
                {
                    instance.*member = *default_value;
                    return;
                }
                if constexpr (TypeCodec<std::decay_t<MemberT>>::is_nullable)
                {
                    instance.*member = MemberT{};
                    return;
                }
                throw InvalidParamsException("Missing required parameter or property '" + wire + "'.");
            }
            if (val->is_null() && !TypeCodec<std::decay_t<MemberT>>::is_nullable)
            {
                throw InvalidParamsException("Property '" + wire + "' must not be null.");
            }
            instance.*member = TypeCodec<std::decay_t<MemberT>>::from_json(*val, wire);
        }
    };

    /// @brief Declares a required DTO or command/query field.
    /// @tparam OwnerT Struct type owning the member.
    /// @tparam MemberT Member value type.
    /// @param[in] name Canonical field name.
    /// @param[in] member Pointer to the member on OwnerT.
    /// @param[in] summary Optional documentation summary for schema generation.
    /// @return FieldDescriptor describing a required field.
    template <typename OwnerT, typename MemberT>
    [[nodiscard]] FieldDescriptor<OwnerT, MemberT> field(
        std::string_view name, MemberT OwnerT::* member, std::string_view summary = ""
    )
    {
        return FieldDescriptor<OwnerT, MemberT>{name, member, false, std::nullopt, summary};
    }

    /// @brief Declares an optional DTO or command/query field with a typed default value and no summary.
    /// @details Constrained to exclude `std::nullopt_t`, `std::string_view`, and raw C-string pointers so
    ///          three-argument summary calls like `field("X", &Vec::x, "Summary.")` select the required overload.
    /// @tparam OwnerT Struct type owning the member.
    /// @tparam MemberT Member value type.
    /// @tparam DefaultT Convertible type supplying the default value.
    /// @param[in] name Canonical field name.
    /// @param[in] member Pointer to the member on OwnerT.
    /// @param[in] default_val Default value assigned when omitted on the wire.
    /// @return FieldDescriptor describing an optional field with default_val.
    template <typename OwnerT, typename MemberT, typename DefaultT>
        requires(
            !std::is_same_v<std::remove_cvref_t<DefaultT>, std::nullopt_t>
            && !std::is_same_v<std::remove_cvref_t<DefaultT>, std::string_view>
            && !std::is_same_v<std::decay_t<DefaultT>, const char*> && !std::is_same_v<std::decay_t<DefaultT>, char*>
            && std::is_constructible_v<MemberT, DefaultT>
        )
    [[nodiscard]] FieldDescriptor<OwnerT, MemberT> field(
        std::string_view name, MemberT OwnerT::* member, DefaultT&& default_val
    )
    {
        return FieldDescriptor<OwnerT, MemberT>{
            name, member, true, std::optional<MemberT>(std::in_place, std::forward<DefaultT>(default_val)), ""
        };
    }

    /// @brief Declares an optional DTO or command/query field with a typed default value and summary.
    /// @tparam OwnerT Struct type owning the member.
    /// @tparam MemberT Member value type.
    /// @tparam DefaultT Convertible type supplying the default value.
    /// @param[in] name Canonical field name.
    /// @param[in] member Pointer to the member on OwnerT.
    /// @param[in] default_val Default value assigned when omitted on the wire.
    /// @param[in] summary Documentation summary for schema generation.
    /// @return FieldDescriptor describing an optional field with default_val and summary.
    template <typename OwnerT, typename MemberT, typename DefaultT>
        requires(
            !std::is_same_v<std::remove_cvref_t<DefaultT>, std::nullopt_t> && std::is_constructible_v<MemberT, DefaultT>
        )
    [[nodiscard]] FieldDescriptor<OwnerT, MemberT> field(
        std::string_view name, MemberT OwnerT::* member, DefaultT&& default_val, std::string_view summary
    )
    {
        return FieldDescriptor<OwnerT, MemberT>{
            name, member, true, std::optional<MemberT>(std::in_place, std::forward<DefaultT>(default_val)), summary
        };
    }

    /// @brief Declares an optional `std::optional<U>` field defaulting to None.
    /// @tparam OwnerT Struct type owning the member.
    /// @tparam U Inner value type of the optional member.
    /// @param[in] name Canonical field name.
    /// @param[in] member Pointer to the `std::optional<U>` member on OwnerT.
    /// @param[in] summary Optional documentation summary for schema generation.
    /// @return FieldDescriptor describing an optional field defaulting to `std::nullopt`.
    template <typename OwnerT, typename U>
    [[nodiscard]] FieldDescriptor<OwnerT, std::optional<U>> field(
        std::string_view name, std::optional<U> OwnerT::* member, std::nullopt_t, std::string_view summary = ""
    )
    {
        return FieldDescriptor<OwnerT, std::optional<U>>{
            name, member, true, std::optional<std::optional<U>>(std::optional<U>(std::nullopt)), summary
        };
    }

    /// @brief Describes a named enum entry for VIVARIUM_ENUM.
    /// @tparam EnumT Registered enumeration type.
    template <typename EnumT> struct EnumValueEntry
    {
        /// @brief Enumerator identifier emitted to the schema.
        std::string_view name;
        /// @brief Enumerator constant value.
        EnumT value;
        /// @brief Optional documentation summary emitted for the enum member.
        std::string_view summary;
    };

    /// @brief Constructs an EnumValueEntry pairing a member name, enum value, and optional summary.
    /// @tparam EnumT Enumeration type.
    /// @param[in] name Enumerator identifier string.
    /// @param[in] value Enumerator value.
    /// @param[in] summary Optional documentation summary for schema generation.
    /// @return EnumValueEntry initialized with name, value, and summary.
    template <typename EnumT>
    [[nodiscard]] constexpr EnumValueEntry<EnumT> enum_value(
        std::string_view name, EnumT value, std::string_view summary = ""
    )
    {
        return EnumValueEntry<EnumT>{name, value, summary};
    }

    /// @brief Internal helpers for tuple-based DTO field reflection and RPC method name validation.
    namespace detail
    {

        /// @brief Converts every FieldDescriptor in a tuple into FieldSchema entries and appends them to out.
        /// @tparam TupleT Tuple of FieldDescriptor instances.
        /// @param[in] fields Tuple of field descriptors.
        /// @param[in,out] collector Schema collector receiving referenced types.
        /// @param[out] out Output vector receiving generated FieldSchema entries.
        template <typename TupleT>
        void collect_field_schemas(const TupleT& fields, SchemaCollector& collector, std::vector<FieldSchema>& out)
        {
            std::apply([&](const auto&... f) { (out.push_back(f.to_schema(collector)), ...); }, fields);
        }

        /// @brief Encodes all described fields of a DTO instance into a JSON object.
        /// @tparam OwnerT DTO struct type.
        /// @tparam TupleT Tuple of FieldDescriptor instances for OwnerT.
        /// @param[in] instance DTO value to serialize.
        /// @param[in] fields Tuple of field descriptors.
        /// @return JSON object containing all serialized fields under camelCase keys.
        template <typename OwnerT, typename TupleT>
        JsonValue encode_dto_fields(const OwnerT& instance, const TupleT& fields)
        {
            JsonObject obj;
            std::apply([&](const auto&... f) { (f.write_json(instance, obj), ...); }, fields);
            return obj;
        }

        /// @brief Decodes a JSON object into a value-initialized DTO using its field descriptors.
        /// @tparam OwnerT DTO struct type to construct and populate.
        /// @tparam TupleT Tuple of FieldDescriptor instances for OwnerT.
        /// @param[in] val JSON value expected to be an object.
        /// @param[in] fields Tuple of field descriptors.
        /// @param[in] ctx Type or method name used in error messages.
        /// @return Decoded DTO instance.
        /// @throws InvalidParamsException When val is not a JSON object or any field fails validation.
        template <typename OwnerT, typename TupleT>
        OwnerT decode_dto_fields(const JsonValue& val, const TupleT& fields, std::string_view ctx)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected JSON object for '" + std::string(ctx) + "'.");
            }
            OwnerT instance{};
            const JsonObject& obj = val.as_object();
            std::apply([&](const auto&... f) { (f.read_json(obj, instance), ...); }, fields);
            return instance;
        }

        /// @brief Validates an RPC method name and splits it into namespace and action components.
        /// @details Enforces non-empty "namespace.action" format with exactly one dot and rejects
        ///          reserved "rpc." and "$/" prefixes.
        /// @param[in] method Full RPC method name to validate.
        /// @param[out] out_ns Receives the namespace segment before the dot.
        /// @param[out] out_action Receives the action segment after the dot.
        /// @throws std::invalid_argument When method violates naming rules.
        inline void validate_method_name(std::string_view method, std::string& out_ns, std::string& out_action)
        {
            if (method.empty())
            {
                throw std::invalid_argument("Vivarium RPC method name must not be empty.");
            }
            if (method.starts_with("rpc.") || method.starts_with("$/"))
            {
                throw std::invalid_argument(
                    "Vivarium RPC method '" + std::string(method) + "' uses a reserved prefix."
                );
            }
            const std::size_t dot = method.find('.');
            if (dot == std::string_view::npos || dot == 0 || dot + 1 >= method.size())
            {
                throw std::invalid_argument(
                    "Vivarium RPC method '" + std::string(method) + "' must use 'namespace.action' format."
                );
            }
            out_ns = std::string(method.substr(0, dot));
            out_action = std::string(method.substr(dot + 1));
            if (out_action.find('.') != std::string_view::npos)
            {
                throw std::invalid_argument(
                    "Vivarium RPC method '" + std::string(method) + "' must contain exactly one dot."
                );
            }
        }

    }  // namespace detail

    /// @brief Static contract router holding compiled schema, RPC dispatch table, and event encoders.
    /// @details Constructed exclusively via ContractBuilder::build() or TypedContractBuilder::build().
    class Contract  // NOLINT(bugprone-exception-escape) -- MSVC STL unordered_map move allocates buckets
    {
    public:
        /// @brief Type-erased handler invoking a registered command or query endpoint.
        using DispatchFn =
            std::function<std::optional<JsonValue>(const std::optional<JsonValue>&, const CancellationToken&)>;
        /// @brief Dynamic query-classification predicate used by external language bindings.
        using DynamicIsQueryFn = std::function<bool(std::string_view)>;
        /// @brief Dynamic RPC dispatcher receiving method name, optional params, and cancellation token.
        using DynamicDispatchFn = std::function<
            std::optional<JsonValue>(std::string_view, const std::optional<JsonValue>&, const CancellationToken&)>;
        /// @brief Factory opening a host-side transaction scope for a command label.
        using BeginTxFn = std::function<std::unique_ptr<ITransactionScope>(std::string_view, const CancellationToken&)>;
        /// @brief Type-erased serializer converting a registered event payload pointer to JSON.
        using EventEncodeFn = std::function<JsonValue(const void*)>;

        /// @brief Constructs a dynamic contract backed by external language callbacks (for example via C ABI).
        /// @param[in] package_name Non-empty logical package name.
        /// @param[in] env_prefix Environment variable prefix (defaults to uppercased @p package_name when empty).
        /// @param[in] app_folder_name Session discovery folder name (defaults to @p package_name when empty).
        /// @param[in] schema_json Pre-serialized language-neutral contract schema JSON.
        /// @param[in] is_query_fn Optional callback classifying read-only query methods.
        /// @param[in] dispatch_fn Required callback handling incoming RPC method invocations.
        /// @param[in] begin_tx_fn Optional callback opening host-side transaction scopes.
        /// @return Compiled dynamic Contract instance.
        /// @throws std::invalid_argument When @p package_name is empty or @p dispatch_fn is unset.
        [[nodiscard]] static Contract make_dynamic(
            std::string package_name,
            std::string env_prefix,
            std::string app_folder_name,
            std::string schema_json,
            DynamicIsQueryFn is_query_fn,
            DynamicDispatchFn dispatch_fn,
            BeginTxFn begin_tx_fn = {}
        )
        {
            if (package_name.empty())
            {
                throw std::invalid_argument("Vivarium package_name must not be empty.");
            }
            if (!dispatch_fn)
            {
                throw std::invalid_argument("Dynamic contract dispatch_fn must not be empty.");
            }
            Contract c;
            c.schema_.schema_version = "1.0";
            c.schema_.package_name = std::move(package_name);
            c.schema_.env_prefix = env_prefix.empty() ? ascii_to_upper(c.schema_.package_name) : std::move(env_prefix);
            c.schema_.app_folder_name = app_folder_name.empty() ? c.schema_.package_name : std::move(app_folder_name);
            c.schema_json_ = std::move(schema_json);
            c.dynamic_is_query_ = std::move(is_query_fn);
            c.dynamic_dispatch_ = std::move(dispatch_fn);
            c.begin_tx_ = std::move(begin_tx_fn);
            return c;
        }

        /// @brief Event encoder entry paired with an RTTI-free type identity token for safety checks.
        struct EventEntry
        {
            /// @brief Type-erased JSON serializer for the registered payload type.
            EventEncodeFn encoder;
            /// @brief Process-unique token returned by `detail::type_id_token<TEvent>()`.
            const void* payload_type_token = nullptr;
        };

        /// @brief Returns the compiled language-neutral contract schema.
        /// @return Const reference to the Schema object.
        [[nodiscard]] const Schema& schema() const noexcept { return schema_; }

        /// @brief Returns the pre-serialized JSON representation of schema().
        /// @return Const reference to the cached schema JSON string.
        [[nodiscard]] const std::string& schema_json() const noexcept { return schema_json_; }

        /// @brief Returns the contract package name.
        /// @return Const reference to schema_.package_name.
        [[nodiscard]] const std::string& package_name() const noexcept { return schema_.package_name; }

        /// @brief Returns the environment variable prefix configured for generated clients.
        /// @return Const reference to schema_.env_prefix.
        [[nodiscard]] const std::string& env_prefix() const noexcept { return schema_.env_prefix; }

        /// @brief Returns the application folder name configured for generated clients.
        /// @return Const reference to schema_.app_folder_name.
        [[nodiscard]] const std::string& app_folder_name() const noexcept { return schema_.app_folder_name; }

        /// @brief Returns `true` if @p method is a registered read-only query endpoint.
        /// @param[in] method Dot-qualified RPC method name.
        /// @return `true` when registered as a query; `false` otherwise.
        [[nodiscard]] bool is_query_method(std::string_view method) const
        {
            if (dynamic_is_query_)
            {
                return dynamic_is_query_(method);
            }
            return query_methods_.contains(std::string(method));
        }

        /// @brief Dispatches a JSON-RPC method invocation.
        /// @param[in] method Registered "namespace.action" RPC method name.
        /// @param[in] params Optional JSON params object (defaults to empty object when absent).
        /// @param[in] ct Cooperative cancellation token forwarded to the handler.
        /// @return Serialized JSON result, or std::nullopt for void commands.
        /// @throws MethodNotFoundException When method is not registered in this contract.
        [[nodiscard]] std::optional<JsonValue> dispatch(
            std::string_view method, const std::optional<JsonValue>& params, const CancellationToken& ct
        ) const
        {
            if (dynamic_dispatch_)
            {
                return dynamic_dispatch_(method, params, ct);
            }
            auto it = dispatch_table_.find(std::string(method));
            if (it == dispatch_table_.end())
            {
                throw MethodNotFoundException(std::string(method));
            }
            return it->second(params, ct);
        }

        /// @brief Opens a host-side transaction scope, or NoOpTransactionScope if unconfigured.
        /// @param[in] label Descriptive transaction label (typically the RPC method name).
        /// @param[in] ct Cancellation token observed while opening the transaction.
        /// @return Owning unique_ptr to the active transaction scope.
        [[nodiscard]] std::unique_ptr<ITransactionScope> begin_transaction(
            std::string_view label, const CancellationToken& ct
        ) const
        {
            if (!begin_tx_)
            {
                return std::make_unique<NoOpTransactionScope>();
            }
            return begin_tx_(label, ct);
        }

        /// @brief Serializes a registered event payload to JSON with RTTI-free payload type verification.
        /// @tparam TEvent Registered event payload struct type.
        /// @param[in] topic Registered event topic string.
        /// @param[in] payload Event payload instance to encode.
        /// @return JSON representation of payload.
        /// @throws MethodNotFoundException When topic is not registered in this contract.
        /// @throws std::invalid_argument When @p TEvent does not match the type registered for @p topic.
        template <typename TEvent>
        [[nodiscard]] JsonValue serialize_event(std::string_view topic, const TEvent& payload) const
        {
            auto it = event_encoders_.find(std::string(topic));
            if (it == event_encoders_.end())
            {
                throw MethodNotFoundException(std::string(topic));
            }
            const void* actual_token = detail::type_id_token<std::decay_t<TEvent>>();
            if (it->second.payload_type_token != actual_token)
            {
                throw std::invalid_argument(
                    "Event payload type mismatch when serializing topic '" + std::string(topic) + "'."
                );
            }
            return it->second.encoder(static_cast<const void*>(&payload));
        }

    private:
        friend class ContractBuilder;

        /// @brief Compiled language-neutral schema metadata.
        Schema schema_;
        /// @brief Pre-serialized JSON text of schema_.
        std::string schema_json_;
        /// @brief Map from RPC method name to type-erased dispatch wrapper.
        std::unordered_map<std::string, DispatchFn> dispatch_table_;
        /// @brief Set of registered read-only query method names for reader/writer gating.
        std::unordered_set<std::string> query_methods_;
        /// @brief Map from event topic name to type-checked JSON encoder entry.
        std::unordered_map<std::string, EventEntry> event_encoders_;
        /// @brief Optional dynamic query predicate overriding @c query_methods_ for foreign bindings.
        DynamicIsQueryFn dynamic_is_query_;
        /// @brief Optional dynamic dispatcher overriding @c dispatch_table_ for foreign bindings.
        DynamicDispatchFn dynamic_dispatch_;
        /// @brief Optional factory opening host-side transaction scopes.
        BeginTxFn begin_tx_;
    };

    /// @brief Code-first builder producing a Vivarium Contract and language-neutral schema.
    class ContractBuilder
    {
    public:
        /// @brief Constructs a builder for the given package metadata.
        /// @param[in] package_name Non-empty logical package name.
        /// @param[in] env_prefix Optional environment variable prefix (defaults to uppercased package_name).
        /// @param[in] app_folder_name Optional application folder name (defaults to package_name).
        /// @throws std::invalid_argument When package_name is empty.
        explicit ContractBuilder(
            std::string package_name, std::string env_prefix = {}, std::string app_folder_name = {}
        ) :
            package_name_(std::move(package_name)),
            env_prefix_(env_prefix.empty() ? ascii_to_upper(package_name_) : std::move(env_prefix)),
            app_folder_name_(app_folder_name.empty() ? package_name_ : std::move(app_folder_name))
        {
            if (package_name_.empty())
            {
                throw std::invalid_argument("Vivarium package_name must not be empty.");
            }
        }

        /// @brief Configures the factory invoked to open a transaction scope for commands.
        /// @param[in] factory Callback returning a new ITransactionScope instance.
        /// @return Reference to this builder for chaining.
        ContractBuilder& transaction_factory(Contract::BeginTxFn factory)
        {
            begin_tx_ = std::move(factory);
            return *this;
        }

        /// @brief Registers a mutating command RPC endpoint.
        /// @tparam TCmd Command request DTO type registered via VIVARIUM_DTO or VIVARIUM_EMPTY_DTO.
        /// @tparam Fn Handler callable accepting (const TCmd&, const CancellationToken&).
        /// @param[in] method RPC method name in "namespace.action" format.
        /// @param[in] handler Handler functor executed when the command is dispatched.
        /// @param[in] summary Optional documentation summary emitted in the schema.
        /// @param[in] return_summary Optional documentation summary describing the return value.
        /// @return Reference to this builder for chaining.
        /// @throws std::invalid_argument When method is invalid or already registered.
        template <typename TCmd, typename Fn>
        ContractBuilder& command(
            std::string_view method, Fn&& handler, std::string_view summary = "", std::string_view return_summary = ""
        )
        {
            return register_endpoint<TCmd>("command", method, std::forward<Fn>(handler), summary, return_summary);
        }

        /// @brief Registers a read-only query RPC endpoint.
        /// @tparam TQuery Query request DTO type registered via VIVARIUM_DTO or VIVARIUM_EMPTY_DTO.
        /// @tparam Fn Handler callable accepting (const TQuery&, const CancellationToken&).
        /// @param[in] method RPC method name in "namespace.action" format.
        /// @param[in] handler Handler functor executed when the query is dispatched.
        /// @param[in] summary Optional documentation summary emitted in the schema.
        /// @param[in] return_summary Optional documentation summary describing the return value.
        /// @return Reference to this builder for chaining.
        /// @throws std::invalid_argument When method is invalid or already registered.
        template <typename TQuery, typename Fn>
        ContractBuilder& query(
            std::string_view method, Fn&& handler, std::string_view summary = "", std::string_view return_summary = ""
        )
        {
            return register_endpoint<TQuery>("query", method, std::forward<Fn>(handler), summary, return_summary);
        }

        /// @brief Registers a server-to-client notification event topic and payload schema.
        /// @tparam TEvent Event payload type with a TypeCodec specialization.
        /// @param[in] topic Non-empty unique event topic identifier.
        /// @param[in] summary Optional documentation summary emitted in the schema.
        /// @return Reference to this builder for chaining.
        /// @throws std::invalid_argument When topic is empty or already registered.
        template <typename TEvent> ContractBuilder& event(std::string_view topic, std::string_view summary = "")
        {
            const std::string topic_str(topic);
            if (topic_str.empty())
            {
                throw std::invalid_argument("Event topic must not be empty.");
            }
            if (event_topics_.contains(topic_str))
            {
                throw std::invalid_argument("Duplicate Vivarium event topic '" + topic_str + "'.");
            }
            event_topics_.insert(topic_str);

            EventSchema ev;
            ev.topic = topic_str;
            if (!summary.empty())
            {
                ev.summary = std::string(summary);
            }
            ev.payload_type = TypeCodec<std::decay_t<TEvent>>::describe(collector_);
            events_.push_back(std::move(ev));

            event_encoders_[topic_str] = Contract::EventEntry{
                [](const void* ptr) -> JsonValue
            { return TypeCodec<std::decay_t<TEvent>>::to_json(*static_cast<const TEvent*>(ptr)); },
                detail::type_id_token<std::decay_t<TEvent>>()
            };
            return *this;
        }

        /// @brief Compiles all registered endpoints, events, and transitive schemas into a Contract.
        /// @details Sorts enums, DTOs, methods, and events deterministically and pre-serializes schema JSON.
        /// @return Compiled Contract ready for hosting and code generation.
        [[nodiscard]] Contract build()
        {
            Contract c;
            c.schema_.schema_version = "1.0";
            c.schema_.package_name = package_name_;
            c.schema_.env_prefix = env_prefix_;
            c.schema_.app_folder_name = app_folder_name_;
            c.schema_.enums = collector_.take_sorted_enums();
            c.schema_.dtos = collector_.take_sorted_dtos();

            std::vector<MethodSchema> sorted_methods = methods_;
            std::ranges::sort(
                sorted_methods, [](const MethodSchema& a, const MethodSchema& b)
            {
                if (a.action_name != b.action_name)
                {
                    return a.action_name < b.action_name;
                }
                return a.method < b.method;
            }
            );
            c.schema_.methods = std::move(sorted_methods);

            std::vector<EventSchema> sorted_events = events_;
            std::ranges::sort(sorted_events, [](const EventSchema& a, const EventSchema& b) {
                return a.topic < b.topic;
            });
            c.schema_.events = std::move(sorted_events);

            c.schema_json_ = c.schema_.to_json_string();
            c.dispatch_table_ = dispatch_table_;
            c.query_methods_ = query_methods_;
            c.event_encoders_ = event_encoders_;
            c.begin_tx_ = begin_tx_;
            return c;
        }

    private:
        /// @brief Validates and registers a command or query endpoint along with its dispatch wrapper.
        /// @tparam TReq Request DTO type.
        /// @tparam Fn Handler callable type.
        /// @param[in] kind Endpoint kind ("command" or "query").
        /// @param[in] method RPC method name in "namespace.action" format.
        /// @param[in] handler Handler functor invoked on dispatch.
        /// @param[in] summary Optional documentation summary.
        /// @param[in] return_summary Optional documentation summary describing the return value.
        /// @return Reference to this builder for chaining.
        /// @throws std::invalid_argument When method fails validation or is duplicated.
        template <typename TReq, typename Fn>
        ContractBuilder& register_endpoint(
            std::string_view kind,
            std::string_view method,
            Fn&& handler,
            std::string_view summary,
            std::string_view return_summary
        )
        {
            std::string ns;
            std::string action;
            detail::validate_method_name(method, ns, action);
            const std::string method_str(method);
            if (method_names_.contains(method_str))
            {
                throw std::invalid_argument("Duplicate Vivarium RPC method '" + method_str + "'.");
            }
            method_names_.insert(method_str);
            if (kind == "query")
            {
                query_methods_.insert(method_str);
            }

            using RawReq = std::decay_t<TReq>;
            using ResultT = std::invoke_result_t<Fn&, const RawReq&, const CancellationToken&>;

            MethodSchema ms;
            ms.method = method_str;
            ms.ns = std::move(ns);
            ms.action_name = std::move(action);
            ms.kind = std::string(kind);
            if (!summary.empty())
            {
                ms.summary = std::string(summary);
            }

            // Collect only parameter field schemas; top-level request struct itself is omitted from dtos.
            std::vector<FieldSchema> raw_params;
            TypeCodec<RawReq>::collect_parameters(collector_, raw_params);
            ms.parameters = detail::order_fields_required_first(std::move(raw_params));

            if constexpr (!std::is_void_v<ResultT>)
            {
                ms.return_type = TypeCodec<std::decay_t<ResultT>>::describe(collector_);
                if (!return_summary.empty())
                {
                    ms.return_summary = std::string(return_summary);
                }
            }
            methods_.push_back(std::move(ms));

            auto fn_ptr = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(handler));
            auto method_name = std::make_shared<const std::string>(method_str);
            dispatch_table_[method_str] = [fn_ptr, method_name](
                                              const std::optional<JsonValue>& params_opt, const CancellationToken& ct
                                          ) -> std::optional<JsonValue>
            {
                JsonValue input_obj = params_opt.has_value() ? *params_opt : JsonValue(JsonObject{});
                RawReq req = TypeCodec<RawReq>::from_json(input_obj, *method_name);
                if constexpr (std::is_void_v<ResultT>)
                {
                    (*fn_ptr)(req, ct);
                    return std::nullopt;
                }
                else
                {
                    ResultT res = (*fn_ptr)(req, ct);
                    return TypeCodec<std::decay_t<ResultT>>::to_json(res);
                }
            };
            return *this;
        }

        /// @brief Logical package name emitted in Schema::package_name.
        std::string package_name_;
        /// @brief Environment variable prefix emitted in Schema::env_prefix.
        std::string env_prefix_;
        /// @brief Application folder name emitted in Schema::app_folder_name.
        std::string app_folder_name_;
        /// @brief Collector accumulating transitive enum and DTO schemas.
        SchemaCollector collector_;
        /// @brief Registered command and query schema entries prior to sorting.
        std::vector<MethodSchema> methods_;
        /// @brief Registered event schema entries prior to sorting.
        std::vector<EventSchema> events_;
        /// @brief Set of registered RPC method names used to reject duplicates.
        std::unordered_set<std::string> method_names_;
        /// @brief Set of registered event topics used to reject duplicates.
        std::unordered_set<std::string> event_topics_;
        /// @brief Dispatch wrappers keyed by RPC method name.
        std::unordered_map<std::string, Contract::DispatchFn> dispatch_table_;
        /// @brief Set of registered read-only query method names.
        std::unordered_set<std::string> query_methods_;
        /// @brief Event JSON encoders keyed by topic name.
        std::unordered_map<std::string, Contract::EventEntry> event_encoders_;
        /// @brief Optional host transaction factory passed to the built Contract.
        Contract::BeginTxFn begin_tx_;
    };

    /// @brief CQRS-oriented builder binding commands, queries, and transactions to an application instance.
    /// @details Delegates begin_transaction(), execute_command(), and execute_query() calls to the
    ///          supplied TApp reference.
    /// @tparam TApp Host application type exposing begin_transaction, execute_command, and execute_query.
    template <typename TApp> class TypedContractBuilder
    {
    public:
        /// @brief Constructs a typed builder bound to app and wires its transaction factory.
        /// @param[in,out] app Host application instance handling transactions, commands, and queries.
        /// @param[in] package_name Non-empty logical package name.
        /// @param[in] env_prefix Optional environment variable prefix (defaults to uppercased package_name).
        /// @param[in] app_folder_name Optional application folder name (defaults to package_name).
        /// @throws std::invalid_argument When package_name is empty.
        explicit TypedContractBuilder(
            TApp& app, std::string package_name, std::string env_prefix = {}, std::string app_folder_name = {}
        ) :
            app_(app),
            inner_(std::move(package_name), std::move(env_prefix), std::move(app_folder_name))
        {
            TApp* app_ptr = &app_;
            inner_.transaction_factory([app_ptr](std::string_view label, const CancellationToken& ct)
            { return app_ptr->begin_transaction(label, ct); });
        }

        /// @brief Registers a command endpoint routed to app.execute_command(cmd, ct).
        /// @tparam TCmd Command request DTO type.
        /// @param[in] method RPC method name in "namespace.action" format.
        /// @param[in] summary Optional documentation summary.
        /// @param[in] return_summary Optional documentation summary describing the return value.
        /// @return Reference to this builder for chaining.
        template <typename TCmd>
        TypedContractBuilder& command(
            std::string_view method, std::string_view summary = "", std::string_view return_summary = ""
        )
        {
            TApp* app_ptr = &app_;
            inner_.command<TCmd>(method, [app_ptr](const TCmd& cmd, const CancellationToken& ct) -> decltype(auto) {
                return app_ptr->execute_command(cmd, ct);
            }, summary, return_summary);
            return *this;
        }

        /// @brief Registers a query endpoint routed to app.execute_query(q, ct).
        /// @tparam TQuery Query request DTO type.
        /// @param[in] method RPC method name in "namespace.action" format.
        /// @param[in] summary Optional documentation summary.
        /// @param[in] return_summary Optional documentation summary describing the return value.
        /// @return Reference to this builder for chaining.
        template <typename TQuery>
        TypedContractBuilder& query(
            std::string_view method, std::string_view summary = "", std::string_view return_summary = ""
        )
        {
            TApp* app_ptr = &app_;
            inner_.query<TQuery>(method, [app_ptr](const TQuery& q, const CancellationToken& ct) -> decltype(auto) {
                return app_ptr->execute_query(q, ct);
            }, summary, return_summary);
            return *this;
        }

        /// @brief Registers a server-to-client notification event topic.
        /// @tparam TEvent Event payload type.
        /// @param[in] topic Non-empty unique event topic name.
        /// @param[in] summary Optional documentation summary.
        /// @return Reference to this builder for chaining.
        template <typename TEvent> TypedContractBuilder& event(std::string_view topic, std::string_view summary = "")
        {
            inner_.event<TEvent>(topic, summary);
            return *this;
        }

        /// @brief Builds and returns the compiled Contract from the underlying ContractBuilder.
        /// @return Compiled Contract instance.
        [[nodiscard]] Contract build() { return inner_.build(); }

    private:
        /// @brief Borrowed reference to the host application instance.
        TApp& app_;
        /// @brief Underlying untyped ContractBuilder accumulating endpoints and schemas.
        ContractBuilder inner_;
    };

}  // namespace vivarium

/// @brief Registers an enum type and its named values with Vivarium's schema and JSON codec.
/// @details Specializes vivarium::TypeCodec<EnumType> using the provided VIVARIUM_ENUM_VALUE entries.
///          Must be invoked at global namespace scope.
/// @param[in] EnumType Fully qualified or global enum type name to register.
/// @param[in] SummaryText String literal summarizing the enum for schema generation.
#define VIVARIUM_ENUM(EnumType, SummaryText, ...)                                                             \
    namespace vivarium                                                                                        \
    {                                                                                                         \
        template <> struct TypeCodec<EnumType>                                                                \
        {                                                                                                     \
            static constexpr bool is_nullable [[maybe_unused]] = false;                                       \
            static constexpr std::string_view type_name = detail::strip_namespace_qualifier(#EnumType);       \
            static constexpr std::string_view type_summary = SummaryText;                                     \
            static const std::vector<EnumValueEntry<EnumType>>& entries()                                     \
            {                                                                                                 \
                static const std::vector<EnumValueEntry<EnumType>> enum_entries = {__VA_ARGS__};              \
                return enum_entries;                                                                          \
            }                                                                                                 \
            static TypeDescriptor describe(SchemaCollector& collector)                                        \
            {                                                                                                 \
                const std::string name_str(type_name);                                                        \
                collector.register_enum_token(name_str, detail::type_id_token<EnumType>());                   \
                EnumSchema es;                                                                                \
                es.name = name_str;                                                                           \
                if (!type_summary.empty())                                                                    \
                {                                                                                             \
                    es.summary = std::string(type_summary);                                                   \
                }                                                                                             \
                for (const auto& entry : entries())                                                           \
                {                                                                                             \
                    EnumMemberSchema ms;                                                                      \
                    ms.name = std::string(entry.name);                                                        \
                    ms.value = static_cast<std::int64_t>(entry.value);                                        \
                    if (!entry.summary.empty())                                                               \
                    {                                                                                         \
                        ms.summary = std::string(entry.summary);                                              \
                    }                                                                                         \
                    es.members.push_back(std::move(ms));                                                      \
                }                                                                                             \
                collector.add_enum(std::move(es));                                                            \
                return TypeDescriptor::make_named("enum", name_str, false);                                   \
            }                                                                                                 \
            static JsonValue to_json(EnumType value) { return JsonValue(static_cast<std::int64_t>(value)); }  \
            static EnumType from_json(const JsonValue& val, std::string_view ctx)                             \
            {                                                                                                 \
                return static_cast<EnumType>(detail::read_int64_strict<std::int64_t>(val, ctx));              \
            }                                                                                                 \
            static std::string format_python_literal(EnumType value)                                          \
            {                                                                                                 \
                for (const auto& entry : entries())                                                           \
                {                                                                                             \
                    if (entry.value == value)                                                                 \
                    {                                                                                         \
                        return std::string(type_name) + "." + std::string(entry.name);                        \
                    }                                                                                         \
                }                                                                                             \
                return std::string(type_name) + "(" + std::to_string(static_cast<std::int64_t>(value)) + ")"; \
            }                                                                                                 \
        };                                                                                                    \
    }

/// @brief Forces macro argument rescanning on traditional preprocessors.
/// @param[in] x Token sequence to rescan.
#define VIVARIUM_DETAIL_EXPAND(x) x
/// @brief Invokes the selected helper macro with a parenthesized argument tuple across all preprocessors.
/// @param[in] fn Selected helper macro name.
/// @param[in] args Parenthesized argument tuple forwarded to @p fn.
#define VIVARIUM_DETAIL_INVOKE_TUPLE(fn, args) VIVARIUM_DETAIL_EXPAND(fn args)
/// @brief Internal two-argument implementation of VIVARIUM_ENUM_VALUE.
/// @param[in] EnumType Enum type owning the enumerator.
/// @param[in] Member Unqualified enumerator identifier.
#define VIVARIUM_DETAIL_ENUM_VALUE_2(EnumType, Member) ::vivarium::enum_value(#Member, EnumType::Member)
/// @brief Internal three-argument implementation of VIVARIUM_ENUM_VALUE.
/// @param[in] EnumType Enum type owning the enumerator.
/// @param[in] Member Unqualified enumerator identifier.
/// @param[in] SummaryText String literal documenting the enumerator.
#define VIVARIUM_DETAIL_ENUM_VALUE_3(EnumType, Member, SummaryText) \
    ::vivarium::enum_value(#Member, EnumType::Member, SummaryText)
/// @brief Selects the arity-specific VIVARIUM_ENUM_VALUE helper macro.
/// @param[in] _1 First positional slot.
/// @param[in] _2 Second positional slot.
/// @param[in] _3 Third positional slot.
/// @param[in] NAME Selected macro name returned by positional shifting.
#define VIVARIUM_DETAIL_PICK_ENUM_VALUE(_1, _2, _3, NAME, ...) NAME

/// @brief Constructs a named enum member entry for use inside VIVARIUM_ENUM.
/// @details Expands to a call to vivarium::enum_value with the stringified member name, enumerator value,
///          and optional documentation summary string. Supports 2 or 3 arguments without relying on __VA_OPT__.
#define VIVARIUM_ENUM_VALUE(...)                                                           \
    VIVARIUM_DETAIL_INVOKE_TUPLE(                                                          \
        VIVARIUM_DETAIL_EXPAND(VIVARIUM_DETAIL_PICK_ENUM_VALUE(                            \
            __VA_ARGS__, VIVARIUM_DETAIL_ENUM_VALUE_3, VIVARIUM_DETAIL_ENUM_VALUE_2, dummy \
        )),                                                                                \
        (__VA_ARGS__)                                                                      \
    )

/// @brief Registers a DTO, command, query, or event struct with one or more described fields.
/// @details Specializes vivarium::TypeCodec<DtoType> using the provided vivarium::field(...) descriptors.
///          Must be invoked at global namespace scope.
/// @param[in] DtoType Struct type name to register.
/// @param[in] SummaryText String literal summarizing the DTO for schema generation.
#define VIVARIUM_DTO(DtoType, SummaryText, ...)                                                                   \
    namespace vivarium                                                                                            \
    {                                                                                                             \
        template <> struct TypeCodec<DtoType>                                                                     \
        {                                                                                                         \
            static constexpr bool is_nullable [[maybe_unused]] = false;                                           \
            static constexpr std::string_view type_name = detail::strip_namespace_qualifier(#DtoType);            \
            static constexpr std::string_view type_summary = SummaryText;                                         \
            static const auto& fields()                                                                           \
            {                                                                                                     \
                static const auto dto_fields = std::make_tuple(__VA_ARGS__);                                      \
                return dto_fields;                                                                                \
            }                                                                                                     \
            static void collect_parameters(SchemaCollector& collector, std::vector<FieldSchema>& out)             \
            {                                                                                                     \
                detail::collect_field_schemas(fields(), collector, out);                                          \
            }                                                                                                     \
            static TypeDescriptor describe(SchemaCollector& collector)                                            \
            {                                                                                                     \
                const std::string name_str(type_name);                                                            \
                if (collector.begin_dto(name_str, detail::type_id_token<DtoType>()))                              \
                {                                                                                                 \
                    DtoSchema ds;                                                                                 \
                    ds.name = name_str;                                                                           \
                    if (!type_summary.empty())                                                                    \
                    {                                                                                             \
                        ds.summary = std::string(type_summary);                                                   \
                    }                                                                                             \
                    std::vector<FieldSchema> raw_fields;                                                          \
                    detail::collect_field_schemas(fields(), collector, raw_fields);                               \
                    ds.fields = detail::order_fields_required_first(std::move(raw_fields));                       \
                    collector.add_dto(std::move(ds));                                                             \
                }                                                                                                 \
                return TypeDescriptor::make_named("dto", name_str, false);                                        \
            }                                                                                                     \
            static JsonValue to_json(const DtoType& value) { return detail::encode_dto_fields(value, fields()); } \
            static DtoType from_json(const JsonValue& val, std::string_view ctx)                                  \
            {                                                                                                     \
                return detail::decode_dto_fields<DtoType>(val, fields(), ctx);                                    \
            }                                                                                                     \
        };                                                                                                        \
    }

/// @brief Registers an empty DTO, command, or query struct with zero fields.
/// @details Specializes vivarium::TypeCodec<DtoType> to encode as an empty JSON object and validate
///          that incoming JSON values are objects. Must be invoked at global namespace scope.
/// @param[in] DtoType Empty struct type name to register.
/// @param[in] SummaryText String literal summarizing the DTO for schema generation.
#define VIVARIUM_EMPTY_DTO(DtoType, SummaryText)                                                          \
    namespace vivarium                                                                                    \
    {                                                                                                     \
        template <> struct TypeCodec<DtoType>                                                             \
        {                                                                                                 \
            static constexpr bool is_nullable [[maybe_unused]] = false;                                   \
            static constexpr std::string_view type_name = detail::strip_namespace_qualifier(#DtoType);    \
            static constexpr std::string_view type_summary = SummaryText;                                 \
            static void collect_parameters(SchemaCollector&, std::vector<FieldSchema>&) {}                \
            static TypeDescriptor describe(SchemaCollector& collector)                                    \
            {                                                                                             \
                const std::string name_str(type_name);                                                    \
                if (collector.begin_dto(name_str, detail::type_id_token<DtoType>()))                      \
                {                                                                                         \
                    DtoSchema ds;                                                                         \
                    ds.name = name_str;                                                                   \
                    if (!type_summary.empty())                                                            \
                    {                                                                                     \
                        ds.summary = std::string(type_summary);                                           \
                    }                                                                                     \
                    collector.add_dto(std::move(ds));                                                     \
                }                                                                                         \
                return TypeDescriptor::make_named("dto", name_str, false);                                \
            }                                                                                             \
            static JsonValue to_json(const DtoType&) { return JsonValue(JsonObject{}); }                  \
            static DtoType from_json(const JsonValue& val, std::string_view ctx)                          \
            {                                                                                             \
                if (!val.is_object())                                                                     \
                {                                                                                         \
                    throw InvalidParamsException("Expected JSON object for '" + std::string(ctx) + "'."); \
                }                                                                                         \
                return DtoType{}; /* NOLINT(bugprone-macro-parentheses) */                                \
            }                                                                                             \
        };                                                                                                \
    }
