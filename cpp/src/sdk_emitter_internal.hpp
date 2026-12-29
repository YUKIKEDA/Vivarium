/// @file sdk_emitter_internal.hpp
/// @brief Shared internal helpers and rendering declarations for the native C++20 Python SDK emitter.

#pragma once

#include "vivarium/schema.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

/// @brief Internal rendering utilities and shared types for the native C++20 Python SDK emitter.
namespace vivarium::sdk_emitter_internal
{

    /// @brief Concatenates string-convertible values into a single pre-reserved string.
    /// @tparam Parts Types convertible to `std::string_view`.
    /// @param[in] parts Values to append in order.
    /// @return Concatenated string containing all input segments.
    template <typename... Parts> std::string str_cat(const Parts&... parts)
    {
        std::string out;
        out.reserve((std::string_view(parts).size() + ... + 0));
        (out.append(std::string_view(parts)), ...);
        return out;
    }

    /// @brief Single entry inside a Google-style docstring section (e.g. `Args:` or `Attributes:`).
    struct DocEntry
    {
        /// @brief Optional hanging label such as `"name:"`, or empty for unlabelled prose.
        std::optional<std::string> head;
        /// @brief Description text wrapped within the docstring column budget.
        std::string text;
    };

    /// @brief Named Google-style docstring section paired with its entries.
    struct DocSection
    {
        /// @brief Section heading without trailing colon (e.g. `"Args"`, `"Returns"`, `"Raises"`).
        std::string title;
        /// @brief Ordered entries rendered under the section heading.
        std::vector<DocEntry> entries;
    };

    /// @brief Single parameter entry used to format Python method signatures.
    struct SigPart
    {
        /// @brief Parameter token (e.g. `self`, `*`, or a sanitized identifier).
        std::string name;
        /// @brief Optional Python type annotation string.
        std::optional<std::string> ann;
        /// @brief Optional default expression literal.
        std::optional<std::string> dlit;
    };

    /// @brief Generated contents and exported symbol names for `types.py` and `types.pyi`.
    struct RenderedTypes
    {
        /// @brief Generated contents of `types.py`.
        std::string py;
        /// @brief Generated contents of `types.pyi`.
        std::string pyi;
        /// @brief Enum and DTO class names exported from the generated types module.
        std::vector<std::string> exported;
    };

    /// @brief Computes an isort-compatible sort key for a Python import or export identifier.
    /// @param[in] s Python identifier to classify.
    /// @return Tuple of `(category, lowercase_name, original_name)`.
    [[nodiscard]] std::tuple<int, std::string, std::string> isort_key(const std::string& s);

    /// @brief Joins a list of strings with the given separator.
    /// @param[in] items Strings to concatenate.
    /// @param[in] sep Separator inserted between adjacent items.
    /// @return Joined string, or an empty string when @p items is empty.
    [[nodiscard]] std::string join_strings(const std::vector<std::string>& items, std::string_view sep);

    /// @brief Joins lines with LF (`\n`) line endings.
    /// @param[in] lines Lines to join.
    /// @return Single LF-delimited string.
    [[nodiscard]] std::string join_lines_lf(const std::vector<std::string>& lines);

    /// @brief Appends a `from .types import (...)` block wrapped for ruff compliance.
    /// @param[in,out] target Destination line vector.
    /// @param[in] sorted_types Sorted symbol names to import.
    void append_types_import(std::vector<std::string>& target, const std::vector<std::string>& sorted_types);

    /// @brief Appends an `__all__ = [...]` declaration wrapped for ruff compliance.
    /// @param[in,out] target Destination line vector.
    /// @param[in] names Exported symbol names.
    void append_all_list(std::vector<std::string>& target, const std::vector<std::string>& names);

    /// @brief Replaces all non-overlapping occurrences of @p from with @p to inside @p s.
    /// @param[in] s Input string copied and transformed.
    /// @param[in] from Substring to search for.
    /// @param[in] to Replacement text.
    /// @return Transformed string.
    [[nodiscard]] std::string replace_all(std::string s, std::string_view from, std::string_view to);

    /// @brief Trims leading and trailing ASCII whitespace from @p s.
    /// @param[in] s Input string view.
    /// @return Trimmed copy.
    [[nodiscard]] std::string trim_ascii(std::string_view s);

    /// @brief Trims leading and trailing ASCII whitespace from an optional string.
    /// @param[in] opt Optional string input.
    /// @return Trimmed string copy, or empty when unset.
    [[nodiscard]] std::string trimmed_or_empty(const std::optional<std::string>& opt);

    /// @brief Appends a DTO `from_wire` classmethod signature wrapped to 100 columns.
    /// @param[in,out] lines Output line list to append to.
    /// @param[in] dto_name Target DTO class name used as the return annotation.
    /// @param[in] trailing_ellipsis True to emit `: ...` for `.pyi` stub declarations.
    void append_from_wire_header(std::vector<std::string>& lines, const std::string& dto_name, bool trailing_ellipsis);

    /// @brief Formats a Google-style docstring with an optional summary and structured sections.
    /// @param[in] summary Optional summary paragraph text.
    /// @param[in] sections Ordered Google-style sections.
    /// @param[in] indent Leading indentation applied to triple quotes and content lines.
    /// @return Formatted docstring lines.
    [[nodiscard]] std::vector<std::string> format_google_docstring(
        const std::optional<std::string>& summary, const std::vector<DocSection>& sections, const std::string& indent
    );

    /// @brief Formats a single-paragraph docstring.
    /// @param[in] summary Optional summary paragraph text.
    /// @param[in] indent Leading indentation.
    /// @return Formatted docstring lines.
    [[nodiscard]] std::vector<std::string> format_docstring(
        const std::optional<std::string>& summary, const std::string& indent
    );

    /// @brief Returns `true` when @p desc or any nested element type uses `any`.
    /// @param[in] desc Optional type descriptor pointer.
    /// @return True if `Any` must be imported.
    [[nodiscard]] bool descriptor_uses_any(const TypeDescriptor* desc);

    /// @brief Renders a Python type annotation for @p desc.
    /// @param[in] desc Optional type descriptor pointer.
    /// @return Annotation text.
    [[nodiscard]] std::string py_type_annotation(const TypeDescriptor* desc);

    /// @brief Renders a single-expression serializer converting @p expr to JSON wire format.
    /// @param[in] expr Python source expression.
    /// @param[in] desc Type descriptor guiding conversion.
    /// @return Python expression string.
    [[nodiscard]] std::string to_wire_expr(const std::string& expr, const TypeDescriptor& desc);

    /// @brief Renders a single-expression deserializer converting @p expr from JSON wire format.
    /// @param[in] expr Python source expression.
    /// @param[in] desc Type descriptor guiding conversion.
    /// @return Python expression string.
    [[nodiscard]] std::string from_wire_expr(const std::string& expr, const TypeDescriptor& desc);

    /// @brief Renders line-wrapped wire serialization lines for @p expr.
    /// @param[in] expr Python source expression.
    /// @param[in] desc Type descriptor guiding conversion.
    /// @param[in] indent Leading indentation.
    /// @return Multi-line Python expression lines.
    [[nodiscard]] std::vector<std::string> render_to_wire_lines(
        const std::string& expr, const TypeDescriptor& desc, const std::string& indent
    );

    /// @brief Renders line-wrapped wire deserialization lines for @p expr.
    /// @param[in] expr Python source expression.
    /// @param[in] desc Type descriptor guiding conversion.
    /// @param[in] indent Leading indentation.
    /// @return Multi-line Python expression lines.
    [[nodiscard]] std::vector<std::string> render_from_wire_lines(
        const std::string& expr, const TypeDescriptor& desc, const std::string& indent
    );

    /// @brief Appends a sync or async method signature wrapped to ruff line-length limits.
    /// @param[in,out] lines Output line list to append to.
    /// @param[in] action Sanitized Python method name.
    /// @param[in] sig_parts Ordered parameter tokens including `self` and optional `*`.
    /// @param[in] ret_ann Python return type annotation.
    /// @param[in] trailing_ellipsis True to terminate the header with `: ...` for `.pyi` stubs.
    /// @param[in] is_async True to emit `async def` instead of `def`.
    void append_method_header(
        std::vector<std::string>& lines,
        const std::string& action,
        const std::vector<SigPart>& sig_parts,
        const std::string& ret_ann,
        bool trailing_ellipsis,
        bool is_async
    );

    /// @brief Generates `types.py` and `types.pyi` containing all schema enums and frozen DTOs.
    /// @param[in] schema Parsed contract schema describing enums and DTOs.
    /// @return Rendered source, stub, and exported symbol list.
    [[nodiscard]] RenderedTypes render_types_modules(const Schema& schema);

    /// @brief Generates `__init__.py` and `__init__.pyi` with sync/async clients and namespace proxies.
    /// @param[in] schema Parsed contract schema describing package metadata and RPC methods.
    /// @param[in] exported_types Enum and DTO names exported from `types.py`.
    /// @return Pair of rendered `(__init__.py, __init__.pyi)` contents.
    [[nodiscard]] std::pair<std::string, std::string> render_init_modules(
        const Schema& schema, const std::vector<std::string>& exported_types
    );

    /// @brief Renders the generated package's `pyproject.toml` metadata file.
    /// @param[in] package_name Python import package name.
    /// @return LF-terminated `pyproject.toml` contents.
    [[nodiscard]] std::string render_pyproject_toml(const std::string& package_name);

}  // namespace vivarium::sdk_emitter_internal
