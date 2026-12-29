/// @file schema.cpp
/// @brief Implementation of schema JSON serialization and identifier casing helpers.
/// @details Converts Vivarium contract descriptors to vivarium.schema.json payloads and provides
///          deterministic ASCII word splitting and Python keyword sanitization.
#include "vivarium/schema.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace vivarium
{

    namespace
    {

        /// @brief Checks whether @p c is an ASCII uppercase letter ('A'..'Z').
        /// @param[in] c Character to classify.
        /// @return True if @p c is in ['A', 'Z'].
        bool is_upper_ascii(char c) noexcept
        {
            return c >= 'A' && c <= 'Z';
        }

        /// @brief Checks whether @p c is an ASCII lowercase letter ('a'..'z').
        /// @param[in] c Character to classify.
        /// @return True if @p c is in ['a', 'z'].
        bool is_lower_ascii(char c) noexcept
        {
            return c >= 'a' && c <= 'z';
        }

        /// @brief Checks whether @p c is an ASCII decimal digit ('0'..'9').
        /// @param[in] c Character to classify.
        /// @return True if @p c is in ['0', '9'].
        bool is_digit_ascii(char c) noexcept
        {
            return c >= '0' && c <= '9';
        }

        /// @brief Converts an ASCII uppercase letter to lowercase, leaving other bytes unchanged.
        /// @param[in] c Character to convert.
        /// @return Lowercase equivalent when @p c is ASCII uppercase; otherwise @p c.
        char to_lower_char(char c) noexcept
        {
            return is_upper_ascii(c) ? static_cast<char>(c - 'A' + 'a') : c;
        }

        /// @brief Converts an ASCII lowercase letter to uppercase, leaving other bytes unchanged.
        /// @param[in] c Character to convert.
        /// @return Uppercase equivalent when @p c is ASCII lowercase; otherwise @p c.
        char to_upper_char(char c) noexcept
        {
            return is_lower_ascii(c) ? static_cast<char>(c - 'a' + 'A') : c;
        }

    }  // namespace

    /// @brief Serializes this type descriptor to its vivarium.schema.json object form.
    /// @return JsonObject containing kind, nullable, and optional targetName/elementType fields.
    JsonValue TypeDescriptor::to_json() const
    {
        JsonObject obj;
        obj.set("kind", kind);
        if (target_name.has_value() && !target_name->empty())
        {
            obj.set("targetName", *target_name);
        }
        if (element_type != nullptr)
        {
            obj.set("elementType", element_type->to_json());
        }
        obj.set("nullable", nullable);
        return obj;
    }

    /// @brief Serializes this field or parameter descriptor to JSON.
    /// @return JsonObject matching the schema field contract.
    JsonValue FieldSchema::to_json() const
    {
        JsonObject obj;
        obj.set("cSharpName", csharp_name);
        obj.set("wireName", wire_name);
        obj.set("pythonName", python_name);
        obj.set("type", type.to_json());
        obj.set("hasDefault", has_default);
        // Only emit defaultPythonLiteral when has_default is true so schema consumers stay consistent.
        if (has_default && default_python_literal.has_value())
        {
            obj.set("defaultPythonLiteral", *default_python_literal);
        }
        if (summary.has_value() && !summary->empty())
        {
            obj.set("summary", *summary);
        }
        return obj;
    }

    /// @brief Serializes this enum member name/value pair and optional summary to JSON.
    /// @return JsonObject with @c name, integer @c value, and optional @c summary.
    JsonValue EnumMemberSchema::to_json() const
    {
        JsonObject obj;
        obj.set("name", name);
        obj.set("value", value);
        if (summary.has_value() && !summary->empty())
        {
            obj.set("summary", *summary);
        }
        return obj;
    }

    /// @brief Serializes this enum contract definition and its members to JSON.
    /// @return JsonObject containing @c name, optional @c summary, and @c members array.
    JsonValue EnumSchema::to_json() const
    {
        JsonObject obj;
        obj.set("name", name);
        if (summary.has_value() && !summary->empty())
        {
            obj.set("summary", *summary);
        }
        JsonArray arr;
        arr.reserve(members.size());
        for (const EnumMemberSchema& m : members)
        {
            arr.push_back(m.to_json());
        }
        obj.set("members", std::move(arr));
        return obj;
    }

    /// @brief Serializes this DTO schema definition and its fields to JSON.
    /// @return JsonObject containing @c name, optional @c summary, and @c fields array.
    JsonValue DtoSchema::to_json() const
    {
        JsonObject obj;
        obj.set("name", name);
        if (summary.has_value() && !summary->empty())
        {
            obj.set("summary", *summary);
        }
        JsonArray arr;
        arr.reserve(fields.size());
        for (const FieldSchema& f : fields)
        {
            arr.push_back(f.to_json());
        }
        obj.set("fields", std::move(arr));
        return obj;
    }

    /// @brief Serializes this RPC method schema definition to JSON.
    /// @return JsonObject containing routing metadata, parameters, and optional returnType.
    JsonValue MethodSchema::to_json() const
    {
        JsonObject obj;
        obj.set("method", method);
        obj.set("namespace", ns);
        obj.set("actionName", action_name);
        obj.set("kind", kind);
        if (summary.has_value() && !summary->empty())
        {
            obj.set("summary", *summary);
        }
        JsonArray params_arr;
        params_arr.reserve(parameters.size());
        for (const FieldSchema& p : parameters)
        {
            params_arr.push_back(p.to_json());
        }
        obj.set("parameters", std::move(params_arr));
        if (return_type.has_value())
        {
            obj.set("returnType", return_type->to_json());
        }
        if (return_summary.has_value() && !return_summary->empty())
        {
            obj.set("returnSummary", *return_summary);
        }
        return obj;
    }

    /// @brief Serializes this push event schema definition to JSON.
    /// @return JsonObject containing @c topic, optional @c summary, and @c payloadType.
    JsonValue EventSchema::to_json() const
    {
        JsonObject obj;
        obj.set("topic", topic);
        if (summary.has_value() && !summary->empty())
        {
            obj.set("summary", *summary);
        }
        obj.set("payloadType", payload_type.to_json());
        return obj;
    }

    /// @brief Serializes the full root contract schema to a JsonValue object.
    /// @return JsonObject representing the complete vivarium.schema.json document.
    JsonValue Schema::to_json() const
    {
        JsonObject obj;
        obj.set("schemaVersion", schema_version);
        obj.set("packageName", package_name);
        obj.set("envPrefix", env_prefix);
        obj.set("appFolderName", app_folder_name);

        JsonArray enum_arr;
        enum_arr.reserve(enums.size());
        for (const EnumSchema& e : enums)
        {
            enum_arr.push_back(e.to_json());
        }
        obj.set("enums", std::move(enum_arr));

        JsonArray dto_arr;
        dto_arr.reserve(dtos.size());
        for (const DtoSchema& d : dtos)
        {
            dto_arr.push_back(d.to_json());
        }
        obj.set("dtos", std::move(dto_arr));

        JsonArray method_arr;
        method_arr.reserve(methods.size());
        for (const MethodSchema& m : methods)
        {
            method_arr.push_back(m.to_json());
        }
        obj.set("methods", std::move(method_arr));

        JsonArray event_arr;
        event_arr.reserve(events.size());
        for (const EventSchema& ev : events)
        {
            event_arr.push_back(ev.to_json());
        }
        obj.set("events", std::move(event_arr));

        return obj;
    }

    /// @brief Serializes the full root contract schema to compact UTF-8 JSON text.
    /// @return Compact JSON string representing this schema.
    std::string Schema::to_json_string() const
    {
        return vivarium::to_json_string(to_json());
    }

    /// @brief Splits a camelCase, PascalCase, snake_case, or acronym identifier into words.
    /// @param[in] name Source identifier text.
    /// @return Ordered list of non-empty word segments.
    std::vector<std::string> split_identifier_words(std::string_view name)
    {
        std::vector<std::string> words;
        std::string current;
        const std::size_t n = name.size();
        for (std::size_t i = 0; i < n; ++i)
        {
            const char c = name[i];
            if (c == '_')
            {
                if (!current.empty())
                {
                    words.push_back(std::move(current));
                    current.clear();
                }
                continue;
            }
            // Start a new word on lower/digit -> UPPER transitions and acronym boundaries (e.g. "HTTPServer").
            if (!current.empty() && is_upper_ascii(c))
            {
                const char prev = name[i - 1];
                const bool prev_lower_or_digit = is_lower_ascii(prev) || is_digit_ascii(prev);
                const bool next_lower = (i + 1 < n) && is_lower_ascii(name[i + 1]);
                if (prev_lower_or_digit || (is_upper_ascii(prev) && next_lower))
                {
                    words.push_back(std::move(current));
                    current.clear();
                }
            }
            current.push_back(c);
        }
        if (!current.empty())
        {
            words.push_back(std::move(current));
        }
        return words;
    }

    /// @brief Converts an identifier to PascalCase.
    /// @param[in] name Source identifier text.
    /// @return PascalCase string, or the original text if no word segments were found.
    std::string to_pascal_case(std::string_view name)
    {
        const auto words = split_identifier_words(name);
        if (words.empty())
        {
            return std::string(name);
        }
        std::string out;
        for (const std::string& w : words)
        {
            if (w.empty())
            {
                continue;
            }
            out.push_back(to_upper_char(w[0]));
            for (std::size_t i = 1; i < w.size(); ++i)
            {
                out.push_back(to_lower_char(w[i]));
            }
        }
        return out;
    }

    /// @brief Converts an identifier to camelCase.
    /// @param[in] name Source identifier text.
    /// @return camelCase string, or the original text if no word segments were found.
    std::string to_camel_case(std::string_view name)
    {
        const auto words = split_identifier_words(name);
        if (words.empty())
        {
            return std::string(name);
        }
        std::string out;
        for (std::size_t wi = 0; wi < words.size(); ++wi)
        {
            const std::string& w = words[wi];
            if (w.empty())
            {
                continue;
            }
            if (wi == 0)
            {
                for (char c : w)
                {
                    out.push_back(to_lower_char(c));
                }
            }
            else
            {
                out.push_back(to_upper_char(w[0]));
                for (std::size_t i = 1; i < w.size(); ++i)
                {
                    out.push_back(to_lower_char(w[i]));
                }
            }
        }
        return out;
    }

    /// @brief Converts an identifier to lowercase snake_case without keyword escaping.
    /// @param[in] name Source identifier text.
    /// @return snake_case string, or the original text if no word segments were found.
    std::string to_snake_case(std::string_view name)
    {
        const auto words = split_identifier_words(name);
        if (words.empty())
        {
            return std::string(name);
        }
        std::string out;
        for (std::size_t wi = 0; wi < words.size(); ++wi)
        {
            if (wi > 0)
            {
                out.push_back('_');
            }
            for (char c : words[wi])
            {
                out.push_back(to_lower_char(c));
            }
        }
        return out;
    }

    /// @brief Checks whether @p name is a reserved Python 3.11+ keyword.
    /// @param[in] name Candidate identifier.
    /// @return True if @p name matches a Python reserved keyword.
    bool is_python_keyword(std::string_view name) noexcept
    {
        // Sorted list of hard Python 3.11+ keywords (excluding soft keywords such as match/case).
        static constexpr std::string_view keywords[] = {
            "False",
            "None",
            "True",
            "and",
            "as",
            "assert",
            "async",
            "await",
            "break",
            "class",
            "continue",
            "def",
            "del",
            "elif",
            "else",
            "except",
            "finally",
            "for",
            "from",
            "global",
            "if",
            "import",
            "in",
            "is",
            "lambda",
            "nonlocal",
            "not",
            "or",
            "pass",
            "raise",
            "return",
            "try",
            "while",
            "with",
            "yield",
        };
        return std::ranges::any_of(keywords, [name](std::string_view kw) { return name == kw; });
    }

    /// @brief Appends a trailing underscore when @p name collides with a Python keyword or "self".
    /// @param[in] name Snake-case or raw Python identifier candidate.
    /// @param[in] avoid_self When true, also escape "self" to "self_".
    /// @return Safe Python identifier string.
    std::string sanitize_python_ident(std::string_view name, bool avoid_self)
    {
        if (name.empty())
        {
            return {};
        }
        if (is_python_keyword(name) || (avoid_self && name == "self"))
        {
            std::string out(name);
            out.push_back('_');
            return out;
        }
        return std::string(name);
    }

    /// @brief Converts an identifier to snake_case and escapes Python keywords.
    /// @param[in] name Source identifier text.
    /// @param[in] avoid_self When true, also escape "self" to "self_".
    /// @return Safe snake_case Python identifier.
    std::string to_python_ident(std::string_view name, bool avoid_self)
    {
        return sanitize_python_ident(to_snake_case(name), avoid_self);
    }

    /// @brief Converts ASCII lowercase letters in @p input to uppercase.
    /// @param[in] input Source ASCII/UTF-8 string.
    /// @return Copy with ASCII 'a'..'z' mapped to 'A'..'Z'.
    std::string ascii_to_upper(std::string_view input)
    {
        std::string out;
        out.reserve(input.size());
        for (char c : input)
        {
            out.push_back(to_upper_char(c));
        }
        return out;
    }

}  // namespace vivarium
