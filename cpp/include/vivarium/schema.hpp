/// @file schema.hpp
/// @brief Language-neutral intermediate schema model and identifier casing helpers.

#pragma once

#include "vivarium/json.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Recursive type descriptor mapping wire JSON types to Python annotations and codecs.
    struct TypeDescriptor
    {
        /// @brief Canonical type kind identifier (for example primitive, enum, dto, or container).
        std::string kind;
        /// @brief Target enum or DTO type name when @ref kind refers to a named type.
        std::optional<std::string> target_name;
        /// @brief Nested element descriptor for container types such as arrays or maps.
        std::shared_ptr<TypeDescriptor> element_type;
        /// @brief `true` when `null` is a valid wire value for this type.
        bool nullable = false;

        /// @brief Creates a descriptor for a primitive wire type.
        /// @param[in] k Canonical primitive kind string.
        /// @param[in] is_nullable Whether `null` is permitted.
        /// @return Constructed primitive type descriptor.
        static TypeDescriptor make_primitive(std::string k, bool is_nullable = false)
        {
            return TypeDescriptor{std::move(k), std::nullopt, nullptr, is_nullable};
        }

        /// @brief Creates a descriptor referencing a named enum or DTO type.
        /// @param[in] k Canonical named type kind string.
        /// @param[in] target Name of the referenced enum or DTO type.
        /// @param[in] is_nullable Whether `null` is permitted.
        /// @return Constructed named type descriptor.
        static TypeDescriptor make_named(std::string k, std::string target, bool is_nullable = false)
        {
            return TypeDescriptor{std::move(k), std::move(target), nullptr, is_nullable};
        }

        /// @brief Creates a descriptor for a homogeneous container type.
        /// @param[in] k Canonical container kind string.
        /// @param[in] elem Element type descriptor stored inside the container.
        /// @param[in] is_nullable Whether `null` is permitted.
        /// @return Constructed container type descriptor.
        static TypeDescriptor make_container(std::string k, TypeDescriptor elem, bool is_nullable = false)
        {
            return TypeDescriptor{
                std::move(k), std::nullopt, std::make_shared<TypeDescriptor>(std::move(elem)), is_nullable
            };
        }

        /// @brief Serializes this type descriptor to a JSON value.
        /// @return JSON representation matching `vivarium.schema.json`.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses a type descriptor from its JSON representation.
        /// @param[in] val JSON object representing a type descriptor.
        /// @return Parsed @ref TypeDescriptor.
        /// @throws std::invalid_argument If required fields are missing or invalid.
        [[nodiscard]] static TypeDescriptor from_json(const JsonValue& val);
    };

    /// @brief Describes a single method parameter or DTO field in `vivarium.schema.json`.
    struct FieldSchema
    {
        /// @brief PascalCase field name matching C# conventions.
        std::string csharp_name;
        /// @brief camelCase field name transmitted on the JSON-RPC wire.
        std::string wire_name;
        /// @brief Safe snake_case identifier used in generated Python code.
        std::string python_name;
        /// @brief Recursive wire and codec type descriptor for the field.
        TypeDescriptor type;
        /// @brief `true` when the field has a default value.
        bool has_default = false;
        /// @brief Optional Python literal expression representing the default value.
        std::optional<std::string> default_python_literal;
        /// @brief Optional documentation summary emitted into generated code.
        std::optional<std::string> summary;

        /// @brief Serializes this field definition to a JSON value.
        /// @return JSON object representing the field schema.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses a field or parameter descriptor from JSON.
        /// @param[in] val JSON object representing a field schema.
        /// @return Parsed @ref FieldSchema.
        [[nodiscard]] static FieldSchema from_json(const JsonValue& val);
    };

    /// @brief Describes a single named integer member of an enum.
    struct EnumMemberSchema
    {
        /// @brief Enumerator identifier name.
        std::string name;
        /// @brief Underlying 64-bit signed integer value of the enumerator.
        std::int64_t value = 0;
        /// @brief Optional documentation summary for the enumerator.
        std::optional<std::string> summary;
        /// @brief Optional unsigned 64-bit value when the enumerator exceeds `INT64_MAX`.
        std::optional<std::uint64_t> unsigned_value;

        /// @brief Serializes this enum member to a JSON value.
        /// @return JSON object representing the enum member.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses an enum member descriptor from JSON.
        /// @param[in] val JSON object representing an enum member.
        /// @return Parsed @ref EnumMemberSchema.
        [[nodiscard]] static EnumMemberSchema from_json(const JsonValue& val);
    };

    /// @brief Describes an enum exposed in the Vivarium contract.
    struct EnumSchema
    {
        /// @brief Type name of the enum.
        std::string name;
        /// @brief Optional documentation summary for the enum.
        std::optional<std::string> summary;
        /// @brief Ordered list of enumerator definitions.
        std::vector<EnumMemberSchema> members;

        /// @brief Serializes this enum definition to a JSON value.
        /// @return JSON object representing the enum schema.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses an enum schema descriptor from JSON.
        /// @param[in] val JSON object representing an enum schema.
        /// @return Parsed @ref EnumSchema.
        [[nodiscard]] static EnumSchema from_json(const JsonValue& val);
    };

    /// @brief Describes a structured DTO exposed as a nested field, return value, or event payload.
    struct DtoSchema
    {
        /// @brief Type name of the DTO.
        std::string name;
        /// @brief Optional documentation summary for the DTO.
        std::optional<std::string> summary;
        /// @brief Ordered list of fields belonging to the DTO.
        std::vector<FieldSchema> fields;

        /// @brief Serializes this DTO definition to a JSON value.
        /// @return JSON object representing the DTO schema.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses a DTO schema descriptor from JSON.
        /// @param[in] val JSON object representing a DTO schema.
        /// @return Parsed @ref DtoSchema.
        [[nodiscard]] static DtoSchema from_json(const JsonValue& val);
    };

    /// @brief Describes a command or query RPC endpoint.
    struct MethodSchema
    {
        /// @brief Fully qualified wire method name.
        std::string method;
        /// @brief Logical namespace grouping the method in generated SDKs.
        std::string ns;
        /// @brief Action name within @ref ns.
        std::string action_name;
        /// @brief CQRS method kind (`"command"` or `"query"`).
        std::string kind;
        /// @brief Optional documentation summary for the method.
        std::optional<std::string> summary;
        /// @brief Ordered list of input parameter descriptors.
        std::vector<FieldSchema> parameters;
        /// @brief Return type descriptor, or `std::nullopt` for void commands.
        std::optional<TypeDescriptor> return_type;
        /// @brief Optional documentation summary describing the return value.
        std::optional<std::string> return_summary;

        /// @brief Serializes this method definition to a JSON value.
        /// @return JSON object representing the method schema.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses a method schema descriptor from JSON.
        /// @param[in] val JSON object representing a method schema.
        /// @return Parsed @ref MethodSchema.
        [[nodiscard]] static MethodSchema from_json(const JsonValue& val);
    };

    /// @brief Describes a host-to-client push event topic.
    struct EventSchema
    {
        /// @brief Wire topic name emitted by `rpc.event` notifications.
        std::string topic;
        /// @brief Optional documentation summary for the event topic.
        std::optional<std::string> summary;
        /// @brief Type descriptor for the event payload.
        TypeDescriptor payload_type;

        /// @brief Serializes this event definition to a JSON value.
        /// @return JSON object representing the event schema.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses an event schema descriptor from JSON.
        /// @param[in] val JSON object representing an event schema.
        /// @return Parsed @ref EventSchema.
        [[nodiscard]] static EventSchema from_json(const JsonValue& val);
    };

    /// @brief Root language-neutral intermediate schema (`vivarium.schema.json`).
    struct Schema
    {
        /// @brief Schema format version string.
        std::string schema_version = "1.0";
        /// @brief Generated Python package name.
        std::string package_name;
        /// @brief Environment variable prefix used by the host and generated SDK.
        std::string env_prefix;
        /// @brief Application subdirectory name used for session discovery.
        std::string app_folder_name;
        /// @brief Enum definitions included in the contract.
        std::vector<EnumSchema> enums;
        /// @brief DTO definitions included in the contract.
        std::vector<DtoSchema> dtos;
        /// @brief Command and query RPC method definitions.
        std::vector<MethodSchema> methods;
        /// @brief Host push event topic definitions.
        std::vector<EventSchema> events;

        /// @brief Serializes the entire schema to a JSON value.
        /// @return Root JSON object conforming to `vivarium.schema.json`.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Serializes the entire schema to a compact JSON string.
        /// @return UTF-8 JSON representation of the schema.
        [[nodiscard]] std::string to_json_string() const;

        /// @brief Parses a root schema object from a parsed `JsonValue`.
        /// @param[in] val JSON object conforming to `vivarium.schema.json`.
        /// @return Parsed @ref Schema with validated `packageName`.
        /// @throws std::invalid_argument If required fields are missing or `packageName` is unsafe.
        [[nodiscard]] static Schema from_json(const JsonValue& val);

        /// @brief Parses a root schema directly from a serialized UTF-8 `vivarium.schema.json` string.
        /// @param[in] schema_json UTF-8 JSON document text.
        /// @return Parsed @ref Schema with validated `packageName`.
        /// @throws JsonParseException If @p schema_json is malformed JSON.
        /// @throws std::invalid_argument If required fields are missing or `packageName` is unsafe.
        [[nodiscard]] static Schema from_json_string(std::string_view schema_json);
    };

    /// @brief Splits an identifier (camelCase, PascalCase, snake_case, or acronyms) into component words.
    /// @param[in] name Source identifier text.
    /// @return Ordered vector of extracted words.
    [[nodiscard]] std::vector<std::string> split_identifier_words(std::string_view name);

    /// @brief Converts an identifier to PascalCase (for `cSharpName`).
    /// @param[in] name Source identifier text.
    /// @return PascalCase identifier string.
    [[nodiscard]] std::string to_pascal_case(std::string_view name);

    /// @brief Converts an identifier to camelCase (for `wireName`).
    /// @param[in] name Source identifier text.
    /// @return camelCase identifier string.
    [[nodiscard]] std::string to_camel_case(std::string_view name);

    /// @brief Converts an identifier to snake_case without keyword escaping.
    /// @param[in] name Source identifier text.
    /// @return Lowercase snake_case identifier string.
    [[nodiscard]] std::string to_snake_case(std::string_view name);

    /// @brief Checks whether @p name is a Python 3.11+ reserved keyword.
    /// @param[in] name Candidate identifier string.
    /// @return `true` if @p name is a reserved Python keyword, otherwise `false`.
    [[nodiscard]] bool is_python_keyword(std::string_view name) noexcept;

    /// @brief Appends `'_'` if @p name collides with a Python keyword (or `"self"` when @p avoid_self is `true`).
    /// @param[in] name Candidate Python identifier.
    /// @param[in] avoid_self When `true`, also escapes `"self"` to avoid method receiver collisions.
    /// @return Escaped identifier safe for generated Python source.
    [[nodiscard]] std::string sanitize_python_ident(std::string_view name, bool avoid_self = false);

    /// @brief Converts an identifier to a safe snake_case Python identifier.
    /// @param[in] name Source identifier text.
    /// @param[in] avoid_self When `true`, also escapes `"self"` to avoid method receiver collisions.
    /// @return Keyword-safe snake_case Python identifier.
    [[nodiscard]] std::string to_python_ident(std::string_view name, bool avoid_self = false);

    /// @brief Converts ASCII lowercase letters in @p input to uppercase.
    /// @param[in] input Source ASCII text.
    /// @return Copy of @p input with `'a'`-`'z'` converted to `'A'`-`'Z'`.
    [[nodiscard]] std::string ascii_to_upper(std::string_view input);

}  // namespace vivarium
