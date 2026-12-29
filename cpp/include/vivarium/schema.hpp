#pragma once

#include "vivarium/json.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vivarium
{

    /// Recursive type descriptor mapping wire JSON types to Python annotations and codecs.
    struct TypeDescriptor
    {
        std::string kind;
        std::optional<std::string> target_name;
        std::shared_ptr<TypeDescriptor> element_type;
        bool nullable = false;

        static TypeDescriptor make_primitive(std::string k, bool is_nullable = false)
        {
            return TypeDescriptor{std::move(k), std::nullopt, nullptr, is_nullable};
        }

        static TypeDescriptor make_named(std::string k, std::string target, bool is_nullable = false)
        {
            return TypeDescriptor{std::move(k), std::move(target), nullptr, is_nullable};
        }

        static TypeDescriptor make_container(std::string k, TypeDescriptor elem, bool is_nullable = false)
        {
            return TypeDescriptor{
                std::move(k), std::nullopt, std::make_shared<TypeDescriptor>(std::move(elem)), is_nullable
            };
        }

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Describes a single parameter or DTO field in vivarium.schema.json.
    struct FieldSchema
    {
        std::string csharp_name;
        std::string wire_name;
        std::string python_name;
        TypeDescriptor type;
        bool has_default = false;
        std::optional<std::string> default_python_literal;
        std::optional<std::string> summary;

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Describes a single named integer member of an enum.
    struct EnumMemberSchema
    {
        std::string name;
        std::int64_t value = 0;

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Describes an enum exposed in the Vivarium contract.
    struct EnumSchema
    {
        std::string name;
        std::optional<std::string> summary;
        std::vector<EnumMemberSchema> members;

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Describes a structured DTO exposed as a nested field, return value, or event payload.
    struct DtoSchema
    {
        std::string name;
        std::optional<std::string> summary;
        std::vector<FieldSchema> fields;

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Describes a command or query RPC endpoint.
    struct MethodSchema
    {
        std::string method;
        std::string ns;
        std::string action_name;
        std::string kind;  // "command" or "query"
        std::optional<std::string> summary;
        std::vector<FieldSchema> parameters;
        std::optional<TypeDescriptor> return_type;

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Describes a host-to-client push event topic.
    struct EventSchema
    {
        std::string topic;
        std::optional<std::string> summary;
        TypeDescriptor payload_type;

        [[nodiscard]] JsonValue to_json() const;
    };

    /// Root language-neutral intermediate schema (vivarium.schema.json).
    struct Schema
    {
        std::string schema_version = "1.0";
        std::string package_name;
        std::string env_prefix;
        std::string app_folder_name;
        std::vector<EnumSchema> enums;
        std::vector<DtoSchema> dtos;
        std::vector<MethodSchema> methods;
        std::vector<EventSchema> events;

        [[nodiscard]] JsonValue to_json() const;
        [[nodiscard]] std::string to_json_string() const;
    };

    /// Splits an identifier (camelCase, PascalCase, snake_case, acronyms) into component words.
    [[nodiscard]] std::vector<std::string> split_identifier_words(std::string_view name);

    /// Converts an identifier to PascalCase (for cSharpName).
    [[nodiscard]] std::string to_pascal_case(std::string_view name);

    /// Converts an identifier to camelCase (for wireName).
    [[nodiscard]] std::string to_camel_case(std::string_view name);

    /// Converts an identifier to snake_case (without keyword escaping).
    [[nodiscard]] std::string to_snake_case(std::string_view name);

    /// Returns true if name is a Python 3.11+ reserved keyword.
    [[nodiscard]] bool is_python_keyword(std::string_view name) noexcept;

    /// Appends '_' if name collides with a Python keyword (or "self" when avoid_self is true).
    [[nodiscard]] std::string sanitize_python_ident(std::string_view name, bool avoid_self = false);

    /// Converts an identifier to a safe snake_case Python identifier.
    [[nodiscard]] std::string to_python_ident(std::string_view name, bool avoid_self = false);

    /// Converts ASCII lowercase letters to uppercase.
    [[nodiscard]] std::string ascii_to_upper(std::string_view input);

}  // namespace vivarium
