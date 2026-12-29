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

        constexpr int max_json_depth = 64;

        void append_utf8_codepoint(std::string& out, std::uint32_t cp)
        {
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

        bool parse_double_portable(std::string_view token, double& out_val)
        {
            if (token.empty())
            {
                return false;
            }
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

        class JsonParser
        {
        public:
            explicit JsonParser(std::string_view input) : input_(input) {}

            JsonValue parse()
            {
                skip_ws();
                JsonValue val = parse_value(0);
                skip_ws();
                if (pos_ != input_.size())
                {
                    throw JsonParseException("Unexpected trailing characters after JSON document.");
                }
                return val;
            }

        private:
            std::string_view input_;
            std::size_t pos_ = 0;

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

            [[nodiscard]] char peek() const
            {
                if (pos_ >= input_.size())
                {
                    throw JsonParseException("Unexpected end of JSON input.");
                }
                return input_[pos_];
            }

            char get()
            {
                const char c = peek();
                ++pos_;
                return c;
            }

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
                        return parse_string();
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

            JsonValue parse_literal(std::string_view expected, JsonValue result)
            {
                if (input_.substr(pos_, expected.size()) != expected)
                {
                    throw JsonParseException("Invalid JSON literal.");
                }
                pos_ += expected.size();
                return result;
            }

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
                    if (ch < 0x20u)
                    {
                        throw JsonParseException("Unescaped control character in JSON string.");
                    }
                    if (ch != '\\')
                    {
                        out.push_back(static_cast<char>(ch));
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
                            out.push_back('"');
                            break;
                        case '\\':
                            out.push_back('\\');
                            break;
                        case '/':
                            out.push_back('/');
                            break;
                        case 'b':
                            out.push_back('\b');
                            break;
                        case 'f':
                            out.push_back('\f');
                            break;
                        case 'n':
                            out.push_back('\n');
                            break;
                        case 'r':
                            out.push_back('\r');
                            break;
                        case 't':
                            out.push_back('\t');
                            break;
                        case 'u':
                        {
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
                                const std::uint32_t cp = 0x10000u
                                    + ((static_cast<std::uint32_t>(first - 0xD800u) << 10)
                                        | static_cast<std::uint32_t>(second - 0xDC00u));
                                append_utf8_codepoint(out, cp);
                            }
                            else if (first >= 0xDC00u && first <= 0xDFFFu)
                            {
                                throw JsonParseException("Lone low surrogate in JSON string.");
                            }
                            else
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

                const std::string_view token = input_.substr(start, pos_ - start);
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

                double dbl = 0.0;
                if (!parse_double_portable(token, dbl))
                {
                    throw JsonParseException("JSON number out of finite double range.");
                }
                return JsonValue(dbl);
            }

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
                    return JsonValue(std::move(arr));
                }
                while (true)
                {
                    arr.push_back(parse_value(depth));
                    skip_ws();
                    const char sep = get();
                    if (sep == ']')
                    {
                        return JsonValue(std::move(arr));
                    }
                    if (sep != ',')
                    {
                        throw JsonParseException("Expected ',' or ']' in JSON array.");
                    }
                }
            }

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
                    return JsonValue(std::move(obj));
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
                    obj.set(std::move(key), std::move(val));
                    skip_ws();
                    const char sep = get();
                    if (sep == '}')
                    {
                        return JsonValue(std::move(obj));
                    }
                    if (sep != ',')
                    {
                        throw JsonParseException("Expected ',' or '}' in JSON object.");
                    }
                }
            }
        };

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
                    out.append(format_float_portable(v));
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

    JsonObject::JsonObject() = default;
    JsonObject::~JsonObject() = default;
    JsonObject::JsonObject(const JsonObject&) = default;
    JsonObject& JsonObject::operator=(const JsonObject&) = default;
    JsonObject::JsonObject(JsonObject&&) noexcept = default;
    JsonObject& JsonObject::operator=(JsonObject&&) noexcept = default;

    JsonObject::JsonObject(std::initializer_list<Entry> init)
    {
        entries_.reserve(init.size());
        for (const Entry& e : init)
        {
            set(e.first, e.second);
        }
    }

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

    void JsonObject::set(std::string key, JsonValue value)
    {
        if (JsonValue* existing = find(key); existing != nullptr)
        {
            *existing = std::move(value);
            return;
        }
        entries_.emplace_back(std::move(key), std::move(value));
    }

    JsonValue& JsonObject::operator[](std::string_view key)
    {
        if (JsonValue* existing = find(key); existing != nullptr)
        {
            return *existing;
        }
        entries_.emplace_back(std::string(key), JsonValue(nullptr));
        return entries_.back().second;
    }

    const JsonValue& JsonObject::at(std::string_view key) const
    {
        if (const JsonValue* existing = find(key); existing != nullptr)
        {
            return *existing;
        }
        throw std::out_of_range("Key not found in JsonObject: " + std::string(key));
    }

    bool JsonObject::operator==(const JsonObject& other) const
    {
        return entries_ == other.entries_;
    }

    JsonValue parse_json(std::string_view input)
    {
        JsonParser parser(input);
        return parser.parse();
    }

    std::string to_json_string(const JsonValue& value)
    {
        std::string out;
        out.reserve(128);
        write_json_value(out, value);
        return out;
    }

    std::string json_escape_string(std::string_view input)
    {
        std::string out;
        out.reserve(input.size() + 2);
        write_escaped_string(out, input);
        return out;
    }

    std::string format_json_double(double value)
    {
        return format_float_portable(value);
    }

    std::string format_json_float(float value)
    {
        return format_float_portable(value);
    }

}  // namespace vivarium
