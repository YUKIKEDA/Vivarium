/// @file schema.cpp
/// @brief Implementation of schema JSON serialization and identifier casing helpers.
/// @details Converts Vivarium contract descriptors to vivarium.schema.json payloads and provides
///          deterministic ASCII word splitting and Python keyword sanitization.
#include "vivarium/schema.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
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

        /// @brief Requires a JSON value to be an object and returns it.
        /// @param[in] val JSON value to inspect.
        /// @param[in] context Diagnostic context label.
        /// @return Reference to the underlying @ref JsonObject.
        /// @throws std::invalid_argument If @p val is not an object.
        const JsonObject& require_object(const JsonValue& val, std::string_view context)
        {
            if (!val.is_object())
            {
                throw std::invalid_argument("Expected JSON object for '" + std::string(context) + "'.");
            }
            return val.as_object();
        }

        /// @brief Reads a required string property from a JSON object.
        /// @param[in] obj Source JSON object.
        /// @param[in] key Property name.
        /// @param[in] context Diagnostic context label.
        /// @return Copied string value.
        /// @throws std::invalid_argument If the property is missing or not a string.
        std::string require_string(const JsonObject& obj, std::string_view key, std::string_view context)
        {
            const JsonValue* v = obj.find(key);
            if (v == nullptr || !v->is_string())
            {
                throw std::invalid_argument(
                    "Expected string property '" + std::string(key) + "' in '" + std::string(context) + "'."
                );
            }
            return v->as_string();
        }

        /// @brief Reads an optional string property from a JSON object.
        /// @param[in] obj Source JSON object.
        /// @param[in] key Property name.
        /// @return Present string value, or @c std::nullopt when absent or null.
        std::optional<std::string> optional_string(const JsonObject& obj, std::string_view key)
        {
            const JsonValue* v = obj.find(key);
            if (v == nullptr || v->is_null())
            {
                return std::nullopt;
            }
            if (!v->is_string())
            {
                throw std::invalid_argument("Expected string or null for property '" + std::string(key) + "'.");
            }
            return v->as_string();
        }

        /// @brief Reads an optional boolean property from a JSON object.
        /// @param[in] obj Source JSON object.
        /// @param[in] key Property name.
        /// @param[in] default_val Value returned when absent or null.
        /// @return Parsed boolean flag.
        bool optional_bool(const JsonObject& obj, std::string_view key, bool default_val)
        {
            const JsonValue* v = obj.find(key);
            if (v == nullptr || v->is_null())
            {
                return default_val;
            }
            if (!v->is_bool())
            {
                throw std::invalid_argument("Expected boolean for property '" + std::string(key) + "'.");
            }
            return v->as_bool();
        }

        /// @brief Validates that a Python package name is a single safe identifier segment.
        /// @param[in] name Candidate package name from schema JSON.
        /// @throws std::invalid_argument If empty or containing invalid identifier/path characters.
        void validate_package_name(std::string_view name)
        {
            if (name.empty())
            {
                throw std::invalid_argument("Schema 'packageName' must not be empty.");
            }
            const auto is_start = [](char c) noexcept
            {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
            };
            const auto is_cont = [](char c) noexcept
            {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
            };
            if (!is_start(name.front()))
            {
                throw std::invalid_argument(
                    "Schema 'packageName' must be a valid single-segment Python identifier: '" + std::string(name)
                    + "'."
                );
            }
            for (char c : name)
            {
                if (!is_cont(c))
                {
                    throw std::invalid_argument(
                        "Schema 'packageName' must be a valid single-segment Python identifier: '" + std::string(name)
                        + "'."
                    );
                }
            }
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
        if (unsigned_value.has_value())
        {
            obj.set("value", *unsigned_value);
        }
        else
        {
            obj.set("value", value);
        }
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

    /// @brief Parses a type descriptor from its JSON representation.
    /// @param[in] val JSON object representing a type descriptor.
    /// @return Parsed @ref TypeDescriptor.
    /// @throws std::invalid_argument If required fields are missing or invalid.
    TypeDescriptor TypeDescriptor::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "TypeDescriptor");
        TypeDescriptor td;
        td.kind = require_string(obj, "kind", "TypeDescriptor");
        td.target_name = optional_string(obj, "targetName");
        if (const JsonValue* elem = obj.find("elementType"); elem != nullptr && !elem->is_null())
        {
            td.element_type = std::make_shared<TypeDescriptor>(TypeDescriptor::from_json(*elem));
        }
        td.nullable = optional_bool(obj, "nullable", false);
        return td;
    }

    /// @brief Parses a field or parameter descriptor from JSON.
    /// @param[in] val JSON object representing a field schema.
    /// @return Parsed @ref FieldSchema.
    FieldSchema FieldSchema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "FieldSchema");
        FieldSchema f;
        f.csharp_name = optional_string(obj, "cSharpName").value_or(std::string{});
        f.wire_name = require_string(obj, "wireName", "FieldSchema");
        f.python_name = optional_string(obj, "pythonName").value_or(std::string{});
        if (const JsonValue* type_val = obj.find("type"); type_val != nullptr)
        {
            f.type = TypeDescriptor::from_json(*type_val);
        }
        else
        {
            throw std::invalid_argument("Missing 'type' property in 'FieldSchema'.");
        }
        f.has_default = optional_bool(obj, "hasDefault", false);
        f.default_python_literal = optional_string(obj, "defaultPythonLiteral");
        f.summary = optional_string(obj, "summary");
        return f;
    }

    /// @brief Parses an enum member descriptor from JSON.
    /// @param[in] val JSON object representing an enum member.
    /// @return Parsed @ref EnumMemberSchema.
    EnumMemberSchema EnumMemberSchema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "EnumMemberSchema");
        EnumMemberSchema m;
        m.name = require_string(obj, "name", "EnumMemberSchema");
        const JsonValue* num = obj.find("value");
        if (num == nullptr || !num->is_number())
        {
            throw std::invalid_argument("Expected numeric 'value' in 'EnumMemberSchema'.");
        }
        if (num->is_int64())
        {
            m.value = num->as_int64();
        }
        else if (num->is_uint64())
        {
            m.unsigned_value = num->as_uint64();
            m.value = static_cast<std::int64_t>(num->as_uint64());
        }
        else
        {
            m.value = static_cast<std::int64_t>(num->as_double());
        }
        m.summary = optional_string(obj, "summary");
        return m;
    }

    /// @brief Parses an enum schema descriptor from JSON.
    /// @param[in] val JSON object representing an enum schema.
    /// @return Parsed @ref EnumSchema.
    EnumSchema EnumSchema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "EnumSchema");
        EnumSchema e;
        e.name = require_string(obj, "name", "EnumSchema");
        e.summary = optional_string(obj, "summary");
        if (const JsonValue* members = obj.find("members"); members != nullptr && members->is_array())
        {
            e.members.reserve(members->as_array().size());
            for (const JsonValue& item : members->as_array())
            {
                e.members.push_back(EnumMemberSchema::from_json(item));
            }
        }
        return e;
    }

    /// @brief Parses a DTO schema descriptor from JSON.
    /// @param[in] val JSON object representing a DTO schema.
    /// @return Parsed @ref DtoSchema.
    DtoSchema DtoSchema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "DtoSchema");
        DtoSchema d;
        d.name = require_string(obj, "name", "DtoSchema");
        d.summary = optional_string(obj, "summary");
        if (const JsonValue* fields = obj.find("fields"); fields != nullptr && fields->is_array())
        {
            d.fields.reserve(fields->as_array().size());
            for (const JsonValue& item : fields->as_array())
            {
                d.fields.push_back(FieldSchema::from_json(item));
            }
        }
        return d;
    }

    /// @brief Parses a method schema descriptor from JSON.
    /// @param[in] val JSON object representing a method schema.
    /// @return Parsed @ref MethodSchema.
    MethodSchema MethodSchema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "MethodSchema");
        MethodSchema m;
        m.method = require_string(obj, "method", "MethodSchema");
        m.ns = require_string(obj, "namespace", "MethodSchema");
        m.action_name = require_string(obj, "actionName", "MethodSchema");
        m.kind = require_string(obj, "kind", "MethodSchema");
        m.summary = optional_string(obj, "summary");
        if (const JsonValue* params = obj.find("parameters"); params != nullptr && params->is_array())
        {
            m.parameters.reserve(params->as_array().size());
            for (const JsonValue& item : params->as_array())
            {
                m.parameters.push_back(FieldSchema::from_json(item));
            }
        }
        if (const JsonValue* ret = obj.find("returnType"); ret != nullptr && !ret->is_null())
        {
            m.return_type = TypeDescriptor::from_json(*ret);
        }
        m.return_summary = optional_string(obj, "returnSummary");
        return m;
    }

    /// @brief Parses an event schema descriptor from JSON.
    /// @param[in] val JSON object representing an event schema.
    /// @return Parsed @ref EventSchema.
    EventSchema EventSchema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "EventSchema");
        EventSchema ev;
        ev.topic = require_string(obj, "topic", "EventSchema");
        ev.summary = optional_string(obj, "summary");
        const JsonValue* pt = obj.find("payloadType");
        if (pt == nullptr)
        {
            throw std::invalid_argument("Missing 'payloadType' property in 'EventSchema'.");
        }
        ev.payload_type = TypeDescriptor::from_json(*pt);
        return ev;
    }

    /// @brief Parses a root schema object from a parsed `JsonValue`.
    /// @param[in] val JSON object conforming to `vivarium.schema.json`.
    /// @return Parsed @ref Schema with validated `packageName`.
    /// @throws std::invalid_argument If required fields are missing or `packageName` is unsafe.
    Schema Schema::from_json(const JsonValue& val)
    {
        const JsonObject& obj = require_object(val, "Schema");
        Schema s;
        s.schema_version = optional_string(obj, "schemaVersion").value_or("1.0");
        s.package_name = require_string(obj, "packageName", "Schema");
        validate_package_name(s.package_name);
        s.env_prefix = optional_string(obj, "envPrefix").value_or(ascii_to_upper(s.package_name));
        s.app_folder_name = optional_string(obj, "appFolderName").value_or(s.package_name);
        if (const JsonValue* enums = obj.find("enums"); enums != nullptr && enums->is_array())
        {
            s.enums.reserve(enums->as_array().size());
            for (const JsonValue& item : enums->as_array())
            {
                s.enums.push_back(EnumSchema::from_json(item));
            }
        }
        if (const JsonValue* dtos = obj.find("dtos"); dtos != nullptr && dtos->is_array())
        {
            s.dtos.reserve(dtos->as_array().size());
            for (const JsonValue& item : dtos->as_array())
            {
                s.dtos.push_back(DtoSchema::from_json(item));
            }
        }
        if (const JsonValue* methods = obj.find("methods"); methods != nullptr && methods->is_array())
        {
            s.methods.reserve(methods->as_array().size());
            for (const JsonValue& item : methods->as_array())
            {
                s.methods.push_back(MethodSchema::from_json(item));
            }
        }
        if (const JsonValue* events = obj.find("events"); events != nullptr && events->is_array())
        {
            s.events.reserve(events->as_array().size());
            for (const JsonValue& item : events->as_array())
            {
                s.events.push_back(EventSchema::from_json(item));
            }
        }
        return s;
    }

    /// @brief Parses a root schema directly from a serialized UTF-8 `vivarium.schema.json` string.
    /// @param[in] schema_json UTF-8 JSON document text.
    /// @return Parsed @ref Schema with validated `packageName`.
    Schema Schema::from_json_string(std::string_view schema_json)
    {
        return Schema::from_json(parse_json(schema_json));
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
        // Append a trailing underscore rather than renaming words so generated names stay predictable.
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
