/// @file json.cpp
/// @brief Implementation of the RFC 8259 JSON parser, serializer, and JsonObject container.
/// @details Provides zero-dependency UTF-8 JSON parsing with surrogate-pair decoding, strict control
///          character rejection, bounded nesting depth, and locale-independent float formatting.
#include "vivarium/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>

namespace vivarium
{

    namespace
    {

        /// @brief Maximum permitted object/array nesting depth during recursive JSON parsing.
        constexpr int max_json_depth = 64;

        /// @brief Encodes a Unicode scalar value as UTF-8 bytes and appends them to @p out.
        /// @param[in,out] out Destination UTF-8 buffer receiving 1 to 4 bytes.
        /// @param[in] cp Unicode code point in the range [0x0, 0x10FFFF].
        /// @throws JsonParseException If @p cp exceeds the Unicode maximum (0x10FFFF).
        void append_utf8_codepoint(std::string& out, std::uint32_t cp)
        {
            // Encode using standard UTF-8 bit prefixes for 1-, 2-, 3-, and 4-byte sequences.
            if (cp <= 0x7Fu)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FFu)
            {
                out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0xFFFFu)
            {
                out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0x10FFFFu)
            {
                out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else
            {
                throw JsonParseException("Unicode code point out of range.");
            }
        }

        /// @brief Parses a finite decimal/exponent token into a double without locale dependence.
        /// @param[in] token Numeric JSON token slice.
        /// @param[out] out_val Parsed finite double value when this function returns true.
        /// @return True if the entire token parsed cleanly as a finite double.
        bool parse_double_portable(std::string_view token, double& out_val)
        {
            if (token.empty())
            {
                return false;
            }
            // Prefer std::from_chars when floating-point overloads are available; otherwise use classic locale.
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
            auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), out_val);
            if (ec == std::errc() && ptr == token.data() + token.size())
            {
                return std::isfinite(out_val);
            }
            return false;
#else
            std::string copy(token);
            std::istringstream iss(copy);
            iss.imbue(std::locale::classic());
            iss >> out_val;
            if (iss.fail() || !iss.eof())
            {
                return false;
            }
            return std::isfinite(out_val);
#endif
        }

        /// @brief Formats a finite floating-point value using shortest locale-independent notation.
        /// @tparam FloatT Floating-point type (@c float or @c double).
        /// @param[in] value Finite value to format.
        /// @return Decimal string representation using '.' as the radix character.
        /// @throws std::invalid_argument If @p value is NaN or infinite.
        /// @throws std::runtime_error If fallback snprintf formatting fails or overflows the buffer.
        template <typename FloatT> std::string format_float_portable(FloatT value)
        {
            if (!std::isfinite(value))
            {
                throw std::invalid_argument("Non-finite floating-point value cannot be serialized to JSON.");
            }
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
            char buf[64];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
            if (ec == std::errc())
            {
                return std::string(buf, static_cast<std::size_t>(ptr - buf));
            }
#endif
            // Fallback for standard libraries lacking floating-point to_chars; normalize decimal comma.
            char fallback[64];
            const int n = std::snprintf(
                fallback, sizeof(fallback), sizeof(FloatT) == sizeof(float) ? "%.9g" : "%.17g",
                static_cast<double>(value)
            );
            if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(fallback))
            {
                throw std::runtime_error("Failed to format floating-point value.");
            }
            std::string s(fallback, static_cast<std::size_t>(n));
            for (char& ch : s)
            {
                if (ch == ',')
                {
                    ch = '.';
                }
            }
            return s;
        }

        /// @brief Recursive-descent parser and zero-DOM syntax validator for RFC 8259 UTF-8 JSON documents.
        /// @tparam BuildDom When `true`, constructs and returns a `JsonValue` DOM; when `false`, validates syntax only.
        template <bool BuildDom = true> class JsonParser
        {
        public:
            /// @brief Constructs a parser scanning the supplied JSON input slice.
            /// @param[in] input UTF-8 JSON text whose storage must outlive this parser.
            explicit JsonParser(std::string_view input) : input_(input) {}

            /// @brief Parses or validates a complete JSON document and rejects trailing non-whitespace tokens.
            /// @return Parsed root JsonValue when `BuildDom` is `true`, otherwise `nullptr`.
            /// @throws JsonParseException On syntax errors, excessive depth, or trailing characters.
            JsonValue parse()
            {
                skip_ws();
                JsonValue val = parse_value(0);
                skip_ws();
                // Reject garbage trailing bytes after a valid root value per RFC 8259.
                if (pos_ != input_.size())
                {
                    throw JsonParseException("Unexpected trailing characters after JSON document.");
                }
                return val;
            }

        private:
            /// @brief Input UTF-8 JSON buffer being parsed.
            std::string_view input_;
            /// @brief Current byte cursor within @c input_.
            std::size_t pos_ = 0;

            /// @brief Advances @c pos_ past ASCII JSON whitespace characters.
            void skip_ws() noexcept
            {
                while (pos_ < input_.size())
                {
                    const char c = input_[pos_];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                    {
                        ++pos_;
                    }
                    else
                    {
                        break;
                    }
                }
            }

            /// @brief Returns the current byte without advancing @c pos_.
            /// @return Current character at @c input_[pos_].
            /// @throws JsonParseException If the cursor is already at EOF.
            [[nodiscard]] char peek() const
            {
                if (pos_ >= input_.size())
                {
                    throw JsonParseException("Unexpected end of JSON input.");
                }
                return input_[pos_];
            }

            /// @brief Consumes and returns the current byte.
            /// @return Consumed character previously at @c input_[pos_].
            /// @throws JsonParseException If the cursor is already at EOF.
            char get()
            {
                const char c = peek();
                ++pos_;
                return c;
            }

            /// @brief Dispatches parsing of a JSON value at the given container nesting depth.
            /// @param[in] depth Current nesting depth (must not exceed @c max_json_depth).
            /// @return Parsed JsonValue (or `nullptr` in validation-only mode).
            /// @throws JsonParseException On depth overflow or unexpected leading character.
            JsonValue parse_value(int depth)
            {
                if (depth > max_json_depth)
                {
                    throw JsonParseException("JSON nesting depth exceeded maximum limit.");
                }
                skip_ws();
                const char c = peek();
                switch (c)
                {
                    case '{':
                        return parse_object(depth + 1);
                    case '[':
                        return parse_array(depth + 1);
                    case '"':
                        if constexpr (BuildDom)
                        {
                            return parse_string();
                        }
                        else
                        {
                            (void)parse_string();
                            return JsonValue(nullptr);
                        }
                    case 't':
                        return parse_literal("true", JsonValue(true));
                    case 'f':
                        return parse_literal("false", JsonValue(false));
                    case 'n':
                        return parse_literal("null", JsonValue(nullptr));
                    default:
                        if (c == '-' || (c >= '0' && c <= '9'))
                        {
                            return parse_number();
                        }
                        throw JsonParseException("Unexpected character while parsing JSON value.");
                }
            }

            /// @brief Matches an exact keyword literal ("true", "false", or "null").
            /// @param[in] expected Literal text expected at @c pos_.
            /// @param[in] result JsonValue to return on successful match.
            /// @return @p result if `BuildDom` is `true`, otherwise `nullptr`.
            /// @throws JsonParseException If the input does not match @p expected.
            JsonValue parse_literal(std::string_view expected, const JsonValue& result)
            {
                if (input_.substr(pos_, expected.size()) != expected)
                {
                    throw JsonParseException("Invalid JSON literal.");
                }
                pos_ += expected.size();
                if constexpr (BuildDom)
                {
                    return result;
                }
                else
                {
                    return JsonValue(nullptr);
                }
            }

            /// @brief Parses exactly four hexadecimal digits from a @c \\uXXXX escape.
            /// @return Decoded 16-bit UTF-16 code unit.
            /// @throws JsonParseException If fewer than 4 characters remain or any digit is non-hex.
            std::uint16_t parse_hex4()
            {
                if (pos_ + 4 > input_.size())
                {
                    throw JsonParseException("Incomplete \\uXXXX escape sequence.");
                }
                std::uint16_t value = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char c = input_[pos_++];
                    value = static_cast<std::uint16_t>(value << 4u);
                    if (c >= '0' && c <= '9')
                    {
                        value |= static_cast<std::uint16_t>(c - '0');
                    }
                    else if (c >= 'a' && c <= 'f')
                    {
                        value |= static_cast<std::uint16_t>(10 + (c - 'a'));
                    }
                    else if (c >= 'A' && c <= 'F')
                    {
                        value |= static_cast<std::uint16_t>(10 + (c - 'A'));
                    }
                    else
                    {
                        throw JsonParseException("Invalid hex digit in \\uXXXX escape sequence.");
                    }
                }
                return value;
            }

            /// @brief Parses a double-quoted JSON string and decodes RFC 8259 escape sequences.
            /// @return Unescaped UTF-8 string value (empty when `BuildDom` is `false`).
            /// @throws JsonParseException On unescaped control chars, invalid escapes, or lone surrogates.
            std::string parse_string()
            {
                if (get() != '"')
                {
                    throw JsonParseException("Expected '\"'.");
                }
                std::string out;
                while (pos_ < input_.size())
                {
                    const unsigned char ch = static_cast<unsigned char>(input_[pos_++]);
                    if (ch == '"')
                    {
                        return out;
                    }
                    // RFC 8259 forbids raw U+0000..U+001F control characters inside strings.
                    if (ch < 0x20u)
                    {
                        throw JsonParseException("Unescaped control character in JSON string.");
                    }
                    if (ch != '\\')
                    {
                        if constexpr (BuildDom)
                        {
                            out.push_back(static_cast<char>(ch));
                        }
                        continue;
                    }

                    if (pos_ >= input_.size())
                    {
                        throw JsonParseException("Incomplete escape sequence in JSON string.");
                    }
                    const char esc = input_[pos_++];
                    switch (esc)
                    {
                        case '"':
                            if constexpr (BuildDom)
                                out.push_back('"');
                            break;
                        case '\\':
                            if constexpr (BuildDom)
                                out.push_back('\\');
                            break;
                        case '/':
                            if constexpr (BuildDom)
                                out.push_back('/');
                            break;
                        case 'b':
                            if constexpr (BuildDom)
                                out.push_back('\b');
                            break;
                        case 'f':
                            if constexpr (BuildDom)
                                out.push_back('\f');
                            break;
                        case 'n':
                            if constexpr (BuildDom)
                                out.push_back('\n');
                            break;
                        case 'r':
                            if constexpr (BuildDom)
                                out.push_back('\r');
                            break;
                        case 't':
                            if constexpr (BuildDom)
                                out.push_back('\t');
                            break;
                        case 'u':
                        {
                            // Combine valid UTF-16 high+low surrogate pairs into a supplementary Unicode scalar.
                            const std::uint16_t first = parse_hex4();
                            if (first >= 0xD800u && first <= 0xDBFFu)
                            {
                                if (pos_ + 2 > input_.size() || input_[pos_] != '\\' || input_[pos_ + 1] != 'u')
                                {
                                    throw JsonParseException("Lone high surrogate in JSON string.");
                                }
                                pos_ += 2;
                                const std::uint16_t second = parse_hex4();
                                if (second < 0xDC00u || second > 0xDFFFu)
                                {
                                    throw JsonParseException("Invalid low surrogate in JSON string.");
                                }
                                if constexpr (BuildDom)
                                {
                                    const std::uint32_t cp = 0x10000u
                                        + ((static_cast<std::uint32_t>(first - 0xD800u) << 10)
                                            | static_cast<std::uint32_t>(second - 0xDC00u));
                                    append_utf8_codepoint(out, cp);
                                }
                            }
                            else if (first >= 0xDC00u && first <= 0xDFFFu)
                            {
                                throw JsonParseException("Lone low surrogate in JSON string.");
                            }
                            else if constexpr (BuildDom)
                            {
                                append_utf8_codepoint(out, first);
                            }
                            break;
                        }
                        default:
                            throw JsonParseException("Invalid escape sequence in JSON string.");
                    }
                }
                throw JsonParseException("Unterminated JSON string.");
            }

            /// @brief Parses a JSON number as int64, uint64, or finite double (preserving raw decimal lexemes).
            /// @return JsonValue holding the narrowest exact numeric representation (or `nullptr` when validating).
            /// @throws JsonParseException On leading zeros, missing digits, or non-finite overflow.
            JsonValue parse_number()
            {
                const std::size_t start = pos_;
                bool is_negative = false;
                if (input_[pos_] == '-')
                {
                    is_negative = true;
                    ++pos_;
                    if (pos_ >= input_.size())
                    {
                        throw JsonParseException("Invalid JSON number.");
                    }
                }

                // Enforce RFC 8259 rule prohibiting leading zeros on multi-digit integers.
                if (input_[pos_] == '0')
                {
                    ++pos_;
                    if (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
                    {
                        throw JsonParseException("Leading zeros are not permitted in JSON numbers.");
                    }
                }
                else if (input_[pos_] >= '1' && input_[pos_] <= '9')
                {
                    while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
                    {
                        ++pos_;
                    }
                }
                else
                {
                    throw JsonParseException("Invalid JSON number.");
                }

                bool is_float = false;
                if (pos_ < input_.size() && input_[pos_] == '.')
                {
                    is_float = true;
                    ++pos_;
                    if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9')
                    {
                        throw JsonParseException("Expected digit after decimal point.");
                    }
                    while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
                    {
                        ++pos_;
                    }
                }

                if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E'))
                {
                    is_float = true;
                    ++pos_;
                    if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-'))
                    {
                        ++pos_;
                    }
                    if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9')
                    {
                        throw JsonParseException("Expected digit in JSON number exponent.");
                    }
                    while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
                    {
                        ++pos_;
                    }
                }

                // Prefer signed int64, then unsigned uint64 for non-negative integers, before falling back to double.
                const std::string_view token = input_.substr(start, pos_ - start);
                if constexpr (BuildDom)
                {
                    if (!is_float)
                    {
                        if (is_negative)
                        {
                            std::int64_t val = 0;
                            auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), val);
                            if (ec == std::errc() && ptr == token.data() + token.size())
                            {
                                return JsonValue(val);
                            }
                        }
                        else
                        {
                            std::int64_t signed_val = 0;
                            auto [sptr, sec] = std::from_chars(token.data(), token.data() + token.size(), signed_val);
                            if (sec == std::errc() && sptr == token.data() + token.size())
                            {
                                return JsonValue(signed_val);
                            }
                            std::uint64_t unsigned_val = 0;
                            auto [uptr, uec] = std::from_chars(token.data(), token.data() + token.size(), unsigned_val);
                            if (uec == std::errc() && uptr == token.data() + token.size())
                            {
                                return JsonValue(unsigned_val);
                            }
                        }
                    }
                }

                double dbl = 0.0;
                if (!parse_double_portable(token, dbl))
                {
                    throw JsonParseException("JSON number out of finite double range.");
                }
                if constexpr (BuildDom)
                {
                    if (token.size() > 15u || is_float)
                    {
                        return JsonValue::from_double_with_raw_lexeme(dbl, std::string(token));
                    }
                    return JsonValue(dbl);
                }
                else
                {
                    (void)is_negative;
                    (void)is_float;
                    return JsonValue(nullptr);
                }
            }

            /// @brief Parses a bracketed JSON array at the given nesting depth.
            /// @param[in] depth Nesting depth including this array.
            /// @return JsonValue wrapping the parsed JsonArray (or `nullptr` when validating).
            /// @throws JsonParseException On missing brackets, invalid separators, or element errors.
            JsonValue parse_array(int depth)
            {
                if (get() != '[')
                {
                    throw JsonParseException("Expected '['.");
                }
                JsonArray arr;
                skip_ws();
                if (peek() == ']')
                {
                    ++pos_;
                    return BuildDom ? JsonValue(std::move(arr)) : JsonValue(nullptr);
                }
                while (true)
                {
                    JsonValue elem = parse_value(depth);
                    if constexpr (BuildDom)
                    {
                        arr.push_back(std::move(elem));
                    }
                    skip_ws();
                    const char sep = get();
                    if (sep == ']')
                    {
                        return BuildDom ? JsonValue(std::move(arr)) : JsonValue(nullptr);
                    }
                    if (sep != ',')
                    {
                        throw JsonParseException("Expected ',' or ']' in JSON array.");
                    }
                }
            }

            /// @brief Parses a braced JSON object while preserving member insertion order.
            /// @param[in] depth Nesting depth including this object.
            /// @return JsonValue wrapping the parsed JsonObject (or `nullptr` when validating).
            /// @throws JsonParseException On missing braces, non-string keys, or invalid separators.
            JsonValue parse_object(int depth)
            {
                if (get() != '{')
                {
                    throw JsonParseException("Expected '{'.");
                }
                JsonObject obj;
                skip_ws();
                if (peek() == '}')
                {
                    ++pos_;
                    return BuildDom ? JsonValue(std::move(obj)) : JsonValue(nullptr);
                }
                while (true)
                {
                    skip_ws();
                    if (peek() != '"')
                    {
                        throw JsonParseException("Expected string key in JSON object.");
                    }
                    std::string key = parse_string();
                    skip_ws();
                    if (get() != ':')
                    {
                        throw JsonParseException("Expected ':' after JSON object key.");
                    }
                    JsonValue val = parse_value(depth);
                    if constexpr (BuildDom)
                    {
                        obj.set(std::move(key), std::move(val));
                    }
                    skip_ws();
                    const char sep = get();
                    if (sep == '}')
                    {
                        return BuildDom ? JsonValue(std::move(obj)) : JsonValue(nullptr);
                    }
                    if (sep != ',')
                    {
                        throw JsonParseException("Expected ',' or '}' in JSON object.");
                    }
                }
            }
        };

        /// @brief Appends @p input wrapped in quotes with RFC 8259 character escaping.
        /// @param[in,out] out Output buffer receiving the quoted JSON string literal.
        /// @param[in] input Raw UTF-8 string bytes to escape.
        void write_escaped_string(std::string& out, std::string_view input)
        {
            out.push_back('"');
            for (char raw_c : input)
            {
                const auto c = static_cast<unsigned char>(raw_c);
                switch (c)
                {
                    case '"':
                        out.append("\\\"");
                        break;
                    case '\\':
                        out.append("\\\\");
                        break;
                    case '\b':
                        out.append("\\b");
                        break;
                    case '\f':
                        out.append("\\f");
                        break;
                    case '\n':
                        out.append("\\n");
                        break;
                    case '\r':
                        out.append("\\r");
                        break;
                    case '\t':
                        out.append("\\t");
                        break;
                    default:
                        // Escape remaining ASCII control bytes (0x00..0x1F) as lowercase \u00XX.
                        if (c < 0x20u)
                        {
                            static constexpr char hex_digits[] = "0123456789abcdef";
                            out.append("\\u00");
                            out.push_back(hex_digits[(c >> 4u) & 0x0Fu]);
                            out.push_back(hex_digits[c & 0x0Fu]);
                        }
                        else
                        {
                            out.push_back(static_cast<char>(c));
                        }
                        break;
                }
            }
            out.push_back('"');
        }

        /// @brief Recursively serializes @p val as compact UTF-8 JSON into @p out.
        /// @param[in,out] out Output buffer receiving serialized JSON text.
        /// @param[in] val JSON value node to serialize.
        void write_json_value(std::string& out, const JsonValue& val)
        {
            std::visit(
                [&](const auto& v)
            {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::nullptr_t>)
                {
                    out.append("null");
                }
                else if constexpr (std::is_same_v<T, bool>)
                {
                    out.append(v ? "true" : "false");
                }
                else if constexpr (std::is_same_v<T, std::int64_t>)
                {
                    char buf[32];
                    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
                    if (ec != std::errc())
                    {
                        throw std::runtime_error("Failed to format int64.");
                    }
                    out.append(buf, static_cast<std::size_t>(ptr - buf));
                }
                else if constexpr (std::is_same_v<T, std::uint64_t>)
                {
                    char buf[32];
                    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
                    if (ec != std::errc())
                    {
                        throw std::runtime_error("Failed to format uint64.");
                    }
                    out.append(buf, static_cast<std::size_t>(ptr - buf));
                }
                else if constexpr (std::is_same_v<T, double>)
                {
                    if (!val.raw_number().empty())
                    {
                        out.append(val.raw_number());
                    }
                    else
                    {
                        out.append(format_float_portable(v));
                    }
                }
                else if constexpr (std::is_same_v<T, JsonRaw>)
                {
                    out.append(v.utf8);
                }
                else if constexpr (std::is_same_v<T, std::string>)
                {
                    write_escaped_string(out, v);
                }
                else if constexpr (std::is_same_v<T, JsonArray>)
                {
                    out.push_back('[');
                    for (std::size_t i = 0; i < v.size(); ++i)
                    {
                        if (i > 0)
                        {
                            out.push_back(',');
                        }
                        write_json_value(out, v[i]);
                    }
                    out.push_back(']');
                }
                else if constexpr (std::is_same_v<T, JsonObject>)
                {
                    out.push_back('{');
                    std::size_t i = 0;
                    for (const auto& [k, elem] : v)
                    {
                        if (i++ > 0)
                        {
                            out.push_back(',');
                        }
                        write_escaped_string(out, k);
                        out.push_back(':');
                        write_json_value(out, elem);
                    }
                    out.push_back('}');
                }
            }, val.storage()
            );
        }

    }  // namespace

    /// @brief Constructs an empty JSON object.
    JsonObject::JsonObject() = default;
    /// @brief Destroys the JSON object and its entries.
    JsonObject::~JsonObject() = default;
    /// @brief Copy-constructs a JSON object preserving entry order.
    /// @param[in] other Source object to copy from.
    JsonObject::JsonObject(const JsonObject& other) = default;
    /// @brief Copy-assigns a JSON object preserving entry order.
    /// @param[in] other Source object to copy from.
    /// @return Reference to this object.
    JsonObject& JsonObject::operator=(const JsonObject& other) = default;
    /// @brief Move-constructs a JSON object.
    /// @param[in] other Source object to move from.
    JsonObject::JsonObject(JsonObject&& other) noexcept = default;
    /// @brief Move-assigns a JSON object.
    /// @param[in] other Source object to move from.
    /// @return Reference to this object.
    JsonObject& JsonObject::operator=(JsonObject&& other) noexcept = default;

    /// @brief Constructs a JSON object from an initializer list, deduplicating duplicate keys in order.
    /// @param[in] init Key-value entries to insert sequentially.
    JsonObject::JsonObject(std::initializer_list<Entry> init)
    {
        entries_.reserve(init.size());
        for (const Entry& e : init)
        {
            set(e.first, e.second);
        }
    }

    /// @brief Looks up a member value by key without mutating the object.
    /// @param[in] key Member key to search for.
    /// @return Pointer to the stored value, or nullptr if not present.
    const JsonValue* JsonObject::find(std::string_view key) const noexcept
    {
        for (const Entry& e : entries_)
        {
            if (e.first == key)
            {
                return &e.second;
            }
        }
        return nullptr;
    }

    /// @brief Looks up a mutable member value by key.
    /// @param[in] key Member key to search for.
    /// @return Pointer to the stored value, or nullptr if not present.
    JsonValue* JsonObject::find(std::string_view key) noexcept
    {
        for (Entry& e : entries_)
        {
            if (e.first == key)
            {
                return &e.second;
            }
        }
        return nullptr;
    }

    /// @brief Updates an existing member in place or appends a new member at the end.
    /// @param[in] key Member key name.
    /// @param[in] value New JSON value to store.
    void JsonObject::set(std::string key, JsonValue value)
    {
        if (JsonValue* existing = find(key); existing != nullptr)
        {
            *existing = std::move(value);
            return;
        }
        entries_.emplace_back(std::move(key), std::move(value));
    }

    /// @brief Returns the value for @p key, inserting a null entry if absent.
    /// @param[in] key Member key name.
    /// @return Mutable reference to the existing or newly inserted value.
    JsonValue& JsonObject::operator[](std::string_view key)
    {
        if (JsonValue* existing = find(key); existing != nullptr)
        {
            return *existing;
        }
        entries_.emplace_back(std::string(key), JsonValue(nullptr));
        return entries_.back().second;
    }

    /// @brief Returns the value for @p key or throws if the key does not exist.
    /// @param[in] key Member key name.
    /// @return Const reference to the stored value.
    /// @throws std::out_of_range If @p key is not present in this object.
    const JsonValue& JsonObject::at(std::string_view key) const
    {
        if (const JsonValue* existing = find(key); existing != nullptr)
        {
            return *existing;
        }
        throw std::out_of_range("Key not found in JsonObject: " + std::string(key));
    }

    /// @brief Compares two JSON objects for exact entry and order equality.
    /// @param[in] other Object to compare against.
    /// @return True if both objects contain identical key-value pairs in the same order.
    bool JsonObject::operator==(const JsonObject& other) const
    {
        return entries_ == other.entries_;
    }

    /// @brief Validates and wraps a pre-serialized UTF-8 JSON value without constructing a DOM tree.
    /// @param[in] raw_utf8 UTF-8 JSON text to validate and store verbatim.
    /// @return JSON value holding a validated @ref JsonRaw slice with leading/trailing whitespace trimmed.
    /// @throws JsonParseException If @p raw_utf8 is not valid RFC 8259 JSON.
    JsonValue JsonValue::from_raw_json(std::string_view raw_utf8)
    {
        validate_json(raw_utf8);
        auto is_json_ws = [](char ch) noexcept
        {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        };
        while (!raw_utf8.empty() && is_json_ws(raw_utf8.front()))
        {
            raw_utf8.remove_prefix(1);
        }
        while (!raw_utf8.empty() && is_json_ws(raw_utf8.back()))
        {
            raw_utf8.remove_suffix(1);
        }
        JsonValue out;
        out.data_ = JsonRaw{std::string(raw_utf8)};
        return out;
    }

    /// @brief Validates UTF-8 RFC 8259 JSON syntax (maximum nesting depth 64) without building a DOM tree.
    /// @param[in] input UTF-8 JSON document text.
    /// @throws JsonParseException On syntax errors, lone surrogates, raw control chars, or trailing text.
    void validate_json(std::string_view input)
    {
        JsonParser<false> validator(input);
        (void)validator.parse();
    }

    /// @brief Parses a UTF-8 RFC 8259 JSON document (maximum nesting depth 64).
    /// @param[in] input UTF-8 JSON document text.
    /// @return Parsed root JsonValue.
    /// @throws JsonParseException On syntax errors, lone surrogates, raw control chars, or trailing text.
    JsonValue parse_json(std::string_view input)
    {
        JsonParser<true> parser(input);
        return parser.parse();
    }

    /// @brief Serializes a JsonValue tree to compact UTF-8 JSON.
    /// @param[in] value Root JSON value to serialize.
    /// @return Compact UTF-8 JSON string representation.
    std::string to_json_string(const JsonValue& value)
    {
        std::string out;
        out.reserve(128);
        write_json_value(out, value);
        return out;
    }

    /// @brief Formats a JSON string literal including surrounding quotes and RFC 8259 escapes.
    /// @param[in] input Raw UTF-8 string bytes.
    /// @return Escaped, double-quoted JSON string literal.
    std::string json_escape_string(std::string_view input)
    {
        std::string out;
        out.reserve(input.size() + 2);
        write_escaped_string(out, input);
        return out;
    }

    /// @brief Formats a finite double using locale-independent shortest round-trip notation.
    /// @param[in] value Finite double value to format.
    /// @return JSON numeric token string.
    std::string format_json_double(double value)
    {
        return format_float_portable(value);
    }

    /// @brief Formats a finite float using locale-independent shortest round-trip notation.
    /// @param[in] value Finite float value to format.
    /// @return JSON numeric token string.
    std::string format_json_float(float value)
    {
        return format_float_portable(value);
    }

}  // namespace vivarium
