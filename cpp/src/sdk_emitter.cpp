/// @file sdk_emitter.cpp
/// @brief Implementation of the zero-dependency Python SDK package emitter.
/// @details Generates ruff- and ty-clean Python runtime modules, typed DTO/enum
/// definitions, `.pyi` stub files, `py.typed`, and `pyproject.toml` byte-identical
/// to the C# `VivariumPythonSdkEmitter` and Python `vivarium_codegen` emitters.

#include "vivarium/sdk_emitter.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <tuple>
#include <vector>

#include "sdk_core_embedded.hpp"
#include "utf8_path.hpp"

namespace vivarium
{

    namespace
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

        /// @brief Computes an isort-compatible sort key for a Python import or export identifier.
        /// @details Strips leading underscores and buckets symbols into ALL_CAPS constants (0),
        /// CamelCase/PascalCase names (1), and lowercase/snake_case names (2), matching ruff's
        /// default isort ordering with case-insensitive and exact-string tie-breakers.
        /// @param[in] s Python identifier to classify.
        /// @return Tuple of `(category, lowercase_name, original_name)`.
        std::tuple<int, std::string, std::string> isort_key(const std::string& s)
        {
            std::size_t start = 0;
            while (start < s.size() && s[start] == '_')
            {
                ++start;
            }
            std::string_view trimmed(s.data() + start, s.size() - start);
            bool has_letter = false;
            bool all_upper = true;
            for (char c : trimmed)
            {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
                {
                    has_letter = true;
                    if (c >= 'a' && c <= 'z')
                    {
                        all_upper = false;
                    }
                }
            }
            // isort priority: 0 = ALL_CAPS (>1 char with letters), 1 = UpperCamel/Title, 2 = lower/snake.
            int cat = 2;
            if (trimmed.size() > 1 && has_letter && all_upper)
            {
                cat = 0;
            }
            else if (!trimmed.empty() && trimmed[0] >= 'A' && trimmed[0] <= 'Z')
            {
                cat = 1;
            }
            std::string lower;
            lower.reserve(s.size());
            for (char c : s)
            {
                lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
            return {cat, std::move(lower), s};
        }

        /// @brief Joins a list of strings with the given separator.
        /// @param[in] items Strings to concatenate.
        /// @param[in] sep Separator inserted between adjacent items.
        /// @return Joined string, or an empty string when @p items is empty.
        std::string join_strings(const std::vector<std::string>& items, std::string_view sep)
        {
            std::string out;
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                {
                    out.append(sep);
                }
                out.append(items[i]);
            }
            return out;
        }

        /// @brief Joins source lines using LF (`\n`) line endings.
        /// @param[in] lines Lines to join without trailing newline insertion.
        /// @return Single string with LF separators between adjacent lines.
        std::string join_lines_lf(const std::vector<std::string>& lines)
        {
            std::string out;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                if (i > 0)
                {
                    out.push_back('\n');
                }
                out.append(lines[i]);
            }
            return out;
        }

        /// @brief Writes raw bytes to a file in binary truncation mode.
        /// @param[in] path Destination file path.
        /// @param[in] data Pointer to the byte buffer to write.
        /// @param[in] size Number of bytes to write from @p data.
        /// @throws std::runtime_error If the file cannot be opened or the write fails.
        void write_bytes_file(const std::filesystem::path& path, const unsigned char* data, std::size_t size)
        {
            // Binary mode preserves LF line endings and exact embedded bytes on Windows.
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                throw std::runtime_error("Failed to open output file for writing: " + internal::path_to_utf8(path));
            }
            if (size > 0)
            {
                ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
            }
            if (!ofs)
            {
                throw std::runtime_error("Failed to write output file: " + internal::path_to_utf8(path));
            }
        }

        /// @brief Writes UTF-8 text to a file verbatim without newline translation.
        /// @param[in] path Destination file path.
        /// @param[in] text Text bytes to write.
        /// @throws std::runtime_error If the file cannot be opened or the write fails.
        void write_text_file(const std::filesystem::path& path, std::string_view text)
        {
            write_bytes_file(path, reinterpret_cast<const unsigned char*>(text.data()), text.size());
        }

        /// @brief Appends a `from .types import ...` statement wrapped to ruff's 100-column limit.
        /// @param[in,out] target Output line list to append to.
        /// @param[in] sorted_types Type names already ordered with `isort_key`.
        void append_types_import(std::vector<std::string>& target, const std::vector<std::string>& sorted_types)
        {
            if (sorted_types.empty())
            {
                return;
            }
            const std::string single = "from .types import " + join_strings(sorted_types, ", ");
            // Keep single-line import when within ruff's 100-column limit; otherwise wrap one per line.
            if (single.size() <= 100)
            {
                target.push_back(single);
                return;
            }
            target.push_back("from .types import (");
            for (const std::string& tname : sorted_types)
            {
                target.push_back("    " + tname + ",");
            }
            target.push_back(")");
        }

        /// @brief Appends a multiline `__all__` export list declaration.
        /// @param[in,out] target Output line list to append to.
        /// @param[in] names Exported symbol names in desired output order.
        void append_all_list(std::vector<std::string>& target, const std::vector<std::string>& names)
        {
            target.push_back("__all__ = [");
            for (const std::string& name : names)
            {
                target.push_back("    \"" + name + "\",");
            }
            target.push_back("]");
        }

        /// @brief Appends a DTO `from_wire` classmethod signature wrapped to 100 columns.
        /// @param[in,out] lines Output line list to append to.
        /// @param[in] dto_name Target DTO class name used as the return annotation.
        /// @param[in] trailing_ellipsis True to emit `: ...` for `.pyi` stub declarations.
        void append_from_wire_header(
            std::vector<std::string>& lines, const std::string& dto_name, bool trailing_ellipsis
        )
        {
            const std::string suffix = trailing_ellipsis ? ": ..." : ":";
            const std::string single = "    def from_wire(cls, raw: dict[str, Any]) -> " + dto_name + suffix;
            // Wrap method header across lines when it exceeds ruff's 100-column limit.
            if (single.size() <= 100)
            {
                lines.push_back(single);
                return;
            }
            lines.push_back("    def from_wire(");
            lines.push_back("        cls,");
            lines.push_back("        raw: dict[str, Any],");
            lines.push_back("    ) -> " + dto_name + suffix);
        }

        /// @brief Word-wraps text on ASCII spaces to fit within a maximum column width.
        /// @param[in] text Input line to wrap.
        /// @param[in] max_width Maximum preferred width per wrapped line.
        /// @param[in,out] output Vector receiving the wrapped output lines.
        void wrap_line(const std::string& text, std::size_t max_width, std::vector<std::string>& output)
        {
            if (text.size() <= max_width)
            {
                output.push_back(text);
                return;
            }
            std::string current;
            std::size_t pos = 0;
            while (pos < text.size())
            {
                while (pos < text.size() && text[pos] == ' ')
                {
                    ++pos;
                }
                if (pos >= text.size())
                {
                    break;
                }
                std::size_t end = text.find(' ', pos);
                if (end == std::string::npos)
                {
                    end = text.size();
                }
                std::string word = text.substr(pos, end - pos);
                pos = end;
                if (current.empty())
                {
                    current = std::move(word);
                }
                else if (current.size() + 1 + word.size() <= max_width)
                {
                    current.push_back(' ');
                    current.append(word);
                }
                else
                {
                    output.push_back(std::move(current));
                    current = std::move(word);
                }
            }
            if (!current.empty())
            {
                output.push_back(std::move(current));
            }
        }

        /// @brief Replaces all non-overlapping occurrences of a substring in place.
        /// @param[in] s Source string modified by value.
        /// @param[in] from Substring to search for.
        /// @param[in] to Replacement string.
        /// @return Copy of @p s with all occurrences of @p from replaced by @p to.
        std::string replace_all(std::string s, std::string_view from, std::string_view to)
        {
            std::size_t pos = 0;
            while ((pos = s.find(from, pos)) != std::string::npos)
            {
                s.replace(pos, from.size(), to);
                pos += to.size();
            }
            return s;
        }

        /// @brief Trims leading and trailing ASCII whitespace (` `, `\t`, `\r`, `\n`).
        /// @param[in] s Input string view to trim.
        /// @return Trimmed copy of @p s.
        std::string trim_ascii(std::string_view s)
        {
            std::size_t b = 0;
            while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
            {
                ++b;
            }
            std::size_t e = s.size();
            while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
            {
                --e;
            }
            return std::string(s.substr(b, e - b));
        }

        /// @brief Trims leading and trailing ASCII whitespace from an optional string, returning empty when unset.
        /// @param[in] opt Optional input string.
        /// @return Trimmed string copy, or an empty string if @p opt has no value.
        std::string trimmed_or_empty(const std::optional<std::string>& opt)
        {
            if (!opt.has_value())
            {
                return {};
            }
            return trim_ascii(*opt);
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

        /// @brief Trims and escapes raw documentation text so it embeds safely inside triple-quoted docstrings.
        /// @param[in] text Optional input text.
        /// @return Normalized string with LF newlines, escaped backslashes, and neutralized triple quotes.
        std::string sanitize_doc_text(const std::optional<std::string>& text)
        {
            if (!text.has_value())
            {
                return {};
            }
            std::string raw = trim_ascii(*text);
            if (raw.empty())
            {
                return {};
            }
            std::string safe = replace_all(std::move(raw), "\r\n", "\n");
            safe = replace_all(std::move(safe), "\r", "\n");
            safe = replace_all(std::move(safe), "\\", "\\\\");
            safe = replace_all(std::move(safe), "\"\"\"", "'''");
            return safe;
        }

        /// @brief Word-wraps a single docstring entry with first-line and hanging continuation prefixes.
        /// @param[in] first_prefix Indentation applied to the first emitted line.
        /// @param[in] cont_prefix Indentation applied to continuation lines.
        /// @param[in] head Optional entry label (e.g. `"param:"`).
        /// @param[in] body Description prose for the entry.
        /// @param[in] max_col Target maximum column width before wrapping.
        /// @return Vector of formatted docstring lines.
        std::vector<std::string> wrap_prefixed_entry(
            const std::string& first_prefix,
            const std::string& cont_prefix,
            const std::optional<std::string>& head,
            const std::string& body,
            std::size_t max_col = 94u
        )
        {
            const std::string safe_body = sanitize_doc_text(body);
            std::vector<std::string> paragraphs;
            std::size_t pos = 0;
            while (pos <= safe_body.size())
            {
                const std::size_t nl = safe_body.find('\n', pos);
                const std::string_view raw_line = (nl == std::string::npos)
                    ? std::string_view(safe_body).substr(pos)
                    : std::string_view(safe_body).substr(pos, nl - pos);
                std::string clean = trim_ascii(raw_line);
                if (!clean.empty())
                {
                    paragraphs.push_back(std::move(clean));
                }
                if (nl == std::string::npos)
                {
                    break;
                }
                pos = nl + 1;
            }
            const std::string joined = join_strings(paragraphs, " ");
            std::vector<std::string> out;

            if (!head.has_value())
            {
                if (joined.empty())
                {
                    return out;
                }
                const std::size_t width =
                    first_prefix.size() < max_col ? std::max<std::size_t>(40u, max_col - first_prefix.size()) : 40u;
                std::vector<std::string> wrapped;
                wrap_line(joined, width, wrapped);
                for (std::size_t i = 0; i < wrapped.size(); ++i)
                {
                    const std::string& prefix = (i == 0) ? first_prefix : cont_prefix;
                    const std::string full = prefix + wrapped[i];
                    out.push_back(full.size() <= 100u ? full : full + "  # noqa: E501");
                }
                return out;
            }

            if (joined.empty())
            {
                const std::string full_head = first_prefix + *head;
                out.push_back(full_head.size() <= 100u ? full_head : full_head + "  # noqa: E501");
                return out;
            }

            std::vector<std::string> words;
            std::size_t wpos = 0;
            while (wpos < joined.size())
            {
                while (wpos < joined.size() && joined[wpos] == ' ')
                {
                    ++wpos;
                }
                if (wpos >= joined.size())
                {
                    break;
                }
                std::size_t wend = joined.find(' ', wpos);
                if (wend == std::string::npos)
                {
                    wend = joined.size();
                }
                words.push_back(joined.substr(wpos, wend - wpos));
                wpos = wend;
            }

            const std::string single = first_prefix + *head + " " + joined;
            if (single.size() <= max_col)
            {
                out.push_back(single);
                return out;
            }

            if (first_prefix.size() + head->size() + 1u + words[0].size() > max_col)
            {
                const std::string full_head = first_prefix + *head;
                out.push_back(full_head.size() <= 100u ? full_head : full_head + "  # noqa: E501");
                const std::size_t width =
                    cont_prefix.size() < max_col ? std::max<std::size_t>(40u, max_col - cont_prefix.size()) : 40u;
                std::vector<std::string> wrapped;
                wrap_line(joined, width, wrapped);
                for (const std::string& ln : wrapped)
                {
                    const std::string full = cont_prefix + ln;
                    out.push_back(full.size() <= 100u ? full : full + "  # noqa: E501");
                }
                return out;
            }

            std::string current = first_prefix + *head;
            for (const std::string& w : words)
            {
                if (current.size() + 1u + w.size() <= max_col)
                {
                    current.push_back(' ');
                    current.append(w);
                }
                else
                {
                    out.push_back(current.size() <= 100u ? current : current + "  # noqa: E501");
                    current = cont_prefix + w;
                }
            }
            out.push_back(current.size() <= 100u ? current : current + "  # noqa: E501");
            return out;
        }

        /// @brief Formats a Google-style docstring containing an optional summary and structured sections.
        /// @param[in] summary Optional summary paragraph text.
        /// @param[in] sections Ordered Google-style sections (`Args`, `Attributes`, `Returns`, `Raises`).
        /// @param[in] indent Leading indentation applied to triple quotes and content lines.
        /// @return Formatted docstring lines, or empty when neither summary nor section content exists.
        std::vector<std::string> format_google_docstring(
            const std::optional<std::string>& summary,
            const std::vector<DocSection>& sections,
            const std::string& indent
        )
        {
            const std::string safe_summary = sanitize_doc_text(summary);
            std::vector<std::string> body_lines;
            if (!safe_summary.empty())
            {
                const std::size_t width = indent.size() < 54u ? (94u - indent.size()) : 40u;
                std::vector<std::string> wrapped;
                std::size_t pos = 0;
                while (pos <= safe_summary.size())
                {
                    const std::size_t nl = safe_summary.find('\n', pos);
                    const std::string_view raw_line = (nl == std::string::npos)
                        ? std::string_view(safe_summary).substr(pos)
                        : std::string_view(safe_summary).substr(pos, nl - pos);
                    std::string clean = trim_ascii(raw_line);
                    if (!clean.empty())
                    {
                        wrap_line(clean, width, wrapped);
                    }
                    if (nl == std::string::npos)
                    {
                        break;
                    }
                    pos = nl + 1;
                }
                for (const std::string& ln : wrapped)
                {
                    const std::string full = indent + ln;
                    body_lines.push_back(full.size() <= 100u ? full : full + "  # noqa: E501");
                }
            }

            for (const DocSection& sec : sections)
            {
                if (sec.entries.empty())
                {
                    continue;
                }
                if (!body_lines.empty())
                {
                    body_lines.push_back("");
                }
                body_lines.push_back(indent + sec.title + ":");
                const std::string first_prefix = indent + "    ";
                const std::string cont_prefix = indent + "        ";
                for (const DocEntry& entry : sec.entries)
                {
                    auto lines = wrap_prefixed_entry(first_prefix, cont_prefix, entry.head, entry.text, 94u);
                    body_lines.insert(body_lines.end(), lines.begin(), lines.end());
                }
            }

            if (body_lines.empty())
            {
                return {};
            }
            // Emit compact single-line docstring only when safe from trailing quotes and <=98 cols.
            if (body_lines.size() == 1u && !body_lines[0].ends_with('"') && (body_lines[0].size() + 6u) <= 98u)
            {
                return {indent + "\"\"\"" + body_lines[0].substr(indent.size()) + "\"\"\""};
            }
            std::vector<std::string> out;
            out.reserve(body_lines.size() + 2u);
            out.push_back(indent + "\"\"\"");
            out.insert(out.end(), body_lines.begin(), body_lines.end());
            out.push_back(indent + "\"\"\"");
            return out;
        }

        /// @brief Formats a summary-only Python docstring without sections.
        /// @param[in] summary Optional summary text from the schema.
        /// @param[in] indent Leading indentation string for emitted docstring lines.
        /// @return Formatted docstring lines, or empty when @p summary is blank.
        std::vector<std::string> format_docstring(const std::optional<std::string>& summary, const std::string& indent)
        {
            return format_google_docstring(summary, {}, indent);
        }

        /// @brief Checks whether a type descriptor or any nested element type maps to `typing.Any`.
        /// @param[in] desc Type descriptor pointer to inspect, or `nullptr` for `None`.
        /// @return True if `Any` appears anywhere in the descriptor tree.
        bool descriptor_uses_any(const TypeDescriptor* desc)
        {
            if (desc == nullptr)
            {
                return false;
            }
            if (desc->kind == "any")
            {
                return true;
            }
            return descriptor_uses_any(desc->element_type.get());
        }

        /// @brief Renders a schema type descriptor as a Python type annotation string.
        /// @param[in] desc Type descriptor pointer, or `nullptr` for `None`.
        /// @return Python type annotation (appending `| None` when nullable and not `Any`).
        std::string py_type_annotation(const TypeDescriptor* desc)
        {
            if (desc == nullptr)
            {
                return "None";
            }
            std::string base;
            if (desc->kind == "bool")
            {
                base = "bool";
            }
            else if (desc->kind == "int")
            {
                base = "int";
            }
            else if (desc->kind == "float")
            {
                base = "float";
            }
            else if (desc->kind == "str")
            {
                base = "str";
            }
            else if (desc->kind == "tensor_ref")
            {
                base = "TensorRef";
            }
            else if (desc->kind == "dto" || desc->kind == "enum")
            {
                base = desc->target_name.value_or("Any");
            }
            else if (desc->kind == "array")
            {
                base = "list[" + py_type_annotation(desc->element_type.get()) + "]";
            }
            else if (desc->kind == "dict")
            {
                base = "dict[str, " + py_type_annotation(desc->element_type.get()) + "]";
            }
            else
            {
                base = "Any";
            }
            if (desc->nullable && base != "Any")
            {
                return base + " | None";
            }
            return base;
        }

        /// @brief Builds a single-line Python expression converting a typed value to wire format.
        /// @param[in] expr Python expression referencing the source value.
        /// @param[in] desc Schema descriptor controlling conversion rules.
        /// @return Python expression yielding the JSON-compatible wire representation.
        std::string to_wire_expr(const std::string& expr, const TypeDescriptor& desc)
        {
            if (desc.kind == "bool" || desc.kind == "int" || desc.kind == "float" || desc.kind == "str"
                || desc.kind == "any")
            {
                return expr;
            }
            std::string core;
            if (desc.kind == "enum")
            {
                core = "int(" + expr + ")";
            }
            else if (desc.kind == "tensor_ref" || desc.kind == "dto")
            {
                core = expr + ".to_wire()";
            }
            else if (desc.kind == "array")
            {
                const TypeDescriptor fallback = TypeDescriptor::make_primitive("any");
                const TypeDescriptor& elem = desc.element_type ? *desc.element_type : fallback;
                core = "[" + to_wire_expr("_item", elem) + " for _item in " + expr + "]";
            }
            else if (desc.kind == "dict")
            {
                const TypeDescriptor fallback = TypeDescriptor::make_primitive("any");
                const TypeDescriptor& val = desc.element_type ? *desc.element_type : fallback;
                core = "{str(_k): " + to_wire_expr("_v", val) + " for _k, _v in " + expr + ".items()}";
            }
            else
            {
                core = expr;
            }
            if (desc.nullable)
            {
                return "(None if " + expr + " is None else " + core + ")";
            }
            return core;
        }

        /// @brief Builds a single-line Python expression converting a wire value to its typed form.
        /// @param[in] expr Python expression referencing the raw wire value.
        /// @param[in] desc Schema descriptor controlling conversion rules.
        /// @return Python expression yielding the typed Python value, DTO, enum, or `TensorRef`.
        std::string from_wire_expr(const std::string& expr, const TypeDescriptor& desc)
        {
            std::string core;
            if (desc.kind == "bool")
            {
                core = "bool(" + expr + ")";
            }
            else if (desc.kind == "int")
            {
                core = "int(" + expr + ")";
            }
            else if (desc.kind == "float")
            {
                core = "float(" + expr + ")";
            }
            else if (desc.kind == "str")
            {
                core = "str(" + expr + ")";
            }
            else if (desc.kind == "enum")
            {
                core = desc.target_name.value_or("int") + "(int(" + expr + "))";
            }
            else if (desc.kind == "tensor_ref")
            {
                core = "TensorRef.from_wire(" + expr + ")";
            }
            else if (desc.kind == "dto")
            {
                core = desc.target_name.value_or("dict") + ".from_wire(" + expr + ")";
            }
            else if (desc.kind == "array")
            {
                const TypeDescriptor fallback = TypeDescriptor::make_primitive("any");
                const TypeDescriptor& elem = desc.element_type ? *desc.element_type : fallback;
                core = "[" + from_wire_expr("_item", elem) + " for _item in " + expr + "]";
            }
            else if (desc.kind == "dict")
            {
                const TypeDescriptor fallback = TypeDescriptor::make_primitive("any");
                const TypeDescriptor& val = desc.element_type ? *desc.element_type : fallback;
                core = "{str(_k): " + from_wire_expr("_v", val) + " for _k, _v in " + expr + ".items()}";
            }
            else
            {
                core = expr;
            }
            if (desc.nullable)
            {
                return "(None if " + expr + " is None else " + core + ")";
            }
            return core;
        }

        /// @brief Appends a dataclass field declaration wrapped to ruff's 100-column limit.
        /// @param[in,out] lines Output line list to append to.
        /// @param[in] fname Sanitized Python field name.
        /// @param[in] ann Python type annotation string.
        /// @param[in] default_literal Optional default expression literal (e.g. `...` in `.pyi` stubs).
        void append_field_decl(
            std::vector<std::string>& lines,
            const std::string& fname,
            const std::string& ann,
            const std::optional<std::string>& default_literal
        )
        {
            if (!default_literal.has_value())
            {
                const std::string single = "    " + fname + ": " + ann;
                // Parenthesize the field annotation when the single-line declaration exceeds 100 columns.
                if (single.size() <= 100)
                {
                    lines.push_back(single);
                }
                else
                {
                    lines.push_back("    " + fname + ": (");
                    lines.push_back("        " + ann);
                    lines.push_back("    )");
                }
                return;
            }

            const std::string& dlit = *default_literal;
            const std::string single = "    " + fname + ": " + ann + " = " + dlit;
            // Emit on one line when <=100 columns; otherwise wrap annotation and/or default.
            if (single.size() <= 100)
            {
                lines.push_back(single);
            }
            // Prefer wrapping only the default value unless it is an ellipsis stub marker.
            else if (dlit != "..." && ("    " + fname + ": " + ann + " = (").size() <= 100)
            {
                lines.push_back("    " + fname + ": " + ann + " = (");
                lines.push_back("        " + dlit);
                lines.push_back("    )");
            }
            else if (("    ) = " + dlit).size() <= 100)
            {
                lines.push_back("    " + fname + ": (");
                lines.push_back("        " + ann);
                lines.push_back("    ) = " + dlit);
            }
            else
            {
                lines.push_back("    " + fname + ": (");
                lines.push_back("        " + ann);
                lines.push_back("    ) = (");
                lines.push_back("        " + dlit);
                lines.push_back("    )");
            }
        }

        /// @brief Appends a ternary `if <expr> is None` clause wrapped to 100 columns.
        /// @param[in,out] lines Output line list to append to.
        /// @param[in] expr Python expression being tested against `None`.
        /// @param[in] indent Base indentation matching the enclosing ternary expression.
        void append_if_is_none_lines(
            std::vector<std::string>& lines, const std::string& expr, const std::string& indent
        )
        {
            const std::string single = indent + "if " + expr + " is None";
            // Keep the `if <expr> is None` clause on one line when it fits within 100 columns.
            if (single.size() <= 100)
            {
                lines.push_back(single);
                return;
            }
            const std::string wrapped = indent + "    " + expr;
            lines.push_back(indent + "if (");
            // Annotate unbreakable long expressions with noqa: E501 so ruff accepts the generated file.
            lines.push_back(wrapped.size() <= 100 ? wrapped : wrapped + "  # noqa: E501");
            lines.push_back(indent + "    is None");
            lines.push_back(indent + ")");
        }

        /// @brief Appends a list-comprehension `for _item in <expr>` clause wrapped to 100 columns.
        /// @param[in,out] lines Output line list to append to.
        /// @param[in] expr Iterable Python expression.
        /// @param[in] indent Base indentation matching the enclosing list comprehension.
        void append_for_item_lines(std::vector<std::string>& lines, const std::string& expr, const std::string& indent)
        {
            const std::string single = indent + "    for _item in " + expr;
            // Keep the comprehension loop clause on one line when it fits within 100 columns.
            if (single.size() <= 100)
            {
                lines.push_back(single);
                return;
            }
            const std::string wrapped = indent + "        " + expr;
            lines.push_back(indent + "    for _item in (");
            // Annotate unbreakable long expressions with noqa: E501 so ruff accepts the generated file.
            lines.push_back(wrapped.size() <= 100 ? wrapped : wrapped + "  # noqa: E501");
            lines.push_back(indent + "    )");
        }

        /// @brief Appends a dict-comprehension `for _k, _v in <expr>.items()` clause wrapped to 100 columns.
        /// @param[in,out] lines Output line list to append to.
        /// @param[in] expr Mapping Python expression.
        /// @param[in] indent Base indentation matching the enclosing dict comprehension.
        void append_for_dict_items_lines(
            std::vector<std::string>& lines, const std::string& expr, const std::string& indent
        )
        {
            const std::string single = indent + "    for _k, _v in " + expr + ".items()";
            // Keep the dict comprehension loop clause on one line when it fits within 100 columns.
            if (single.size() <= 100)
            {
                lines.push_back(single);
                return;
            }
            const std::string wrapped_with_items = indent + "        " + expr + ".items()";
            lines.push_back(indent + "    for _k, _v in (");
            if (wrapped_with_items.size() <= 100)
            {
                lines.push_back(wrapped_with_items);
            }
            else
            {
                const std::string wrapped_expr = indent + "        " + expr;
                lines.push_back(wrapped_expr.size() <= 100 ? wrapped_expr : wrapped_expr + "  # noqa: E501");
                lines.push_back(indent + "        .items()");
            }
            lines.push_back(indent + "    )");
        }

        /// @brief Renders a `to_wire` conversion expression split across lines to respect 100 columns.
        /// @details Falls back recursively through nullable guards, array/dict comprehensions, and
        /// enum casts whenever the single-line form from `to_wire_expr` exceeds 100 columns.
        /// @param[in] expr Python expression referencing the source value.
        /// @param[in] desc Schema descriptor controlling conversion rules.
        /// @param[in] indent Leading indentation applied to returned lines.
        /// @return One or more indented Python source lines for the expression.
        std::vector<std::string> render_to_wire_lines(
            const std::string& expr, const TypeDescriptor& desc, const std::string& indent
        )
        {
            const std::string single = to_wire_expr(expr, desc);
            if (indent.size() + single.size() <= 100)
            {
                return {indent + single};
            }

            if (desc.nullable)
            {
                TypeDescriptor non_null = desc;
                non_null.nullable = false;
                const std::string non_null_single = to_wire_expr(expr, non_null);
                std::vector<std::string> lines = {indent + "None"};
                append_if_is_none_lines(lines, expr, indent);
                if (indent.size() + 5 + non_null_single.size() <= 100)
                {
                    lines.push_back(indent + "else " + non_null_single);
                }
                else
                {
                    auto core_lines = render_to_wire_lines(expr, non_null, indent);
                    const std::string first_core = core_lines[0].substr(indent.size());
                    if (indent.size() + 5 + first_core.size() <= 100)
                    {
                        lines.push_back(indent + "else " + first_core);
                        lines.insert(lines.end(), core_lines.begin() + 1, core_lines.end());
                    }
                    else
                    {
                        lines.push_back(indent + "else (");
                        auto inner = render_to_wire_lines(expr, non_null, indent + "    ");
                        lines.insert(lines.end(), inner.begin(), inner.end());
                        lines.push_back(indent + ")");
                    }
                }
                return lines;
            }

            const TypeDescriptor fallback = TypeDescriptor::make_primitive("any");
            const TypeDescriptor& elem = desc.element_type ? *desc.element_type : fallback;
            if (desc.kind == "array")
            {
                std::vector<std::string> lines = {indent + "["};
                auto inner = render_to_wire_lines("_item", elem, indent + "    ");
                lines.insert(lines.end(), inner.begin(), inner.end());
                append_for_item_lines(lines, expr, indent);
                lines.push_back(indent + "]");
                return lines;
            }
            if (desc.kind == "dict")
            {
                const std::string inner_single = to_wire_expr("_v", elem);
                std::vector<std::string> lines = {indent + "{"};
                if (indent.size() + 13 + inner_single.size() <= 100)
                {
                    lines.push_back(indent + "    str(_k): " + inner_single);
                }
                else
                {
                    lines.push_back(indent + "    str(_k): (");
                    auto inner = render_to_wire_lines("_v", elem, indent + "        ");
                    lines.insert(lines.end(), inner.begin(), inner.end());
                    lines.push_back(indent + "    )");
                }
                append_for_dict_items_lines(lines, expr, indent);
                lines.push_back(indent + "}");
                return lines;
            }
            if (desc.kind == "enum")
            {
                return {indent + "int(", indent + "    " + expr, indent + ")"};
            }
            return {indent + single};
        }

        /// @brief Renders a `from_wire` conversion expression split across lines to respect 100 columns.
        /// @details Recursively wraps nullable ternaries, comprehensions, DTO/TensorRef factories,
        /// enum wrappers, and primitive casts whenever the single-line expression exceeds 100 columns.
        /// @param[in] expr Python expression referencing the raw wire value.
        /// @param[in] desc Schema descriptor controlling conversion rules.
        /// @param[in] indent Leading indentation applied to returned lines.
        /// @return One or more indented Python source lines for the expression.
        std::vector<std::string> render_from_wire_lines(
            const std::string& expr, const TypeDescriptor& desc, const std::string& indent
        )
        {
            const std::string single = from_wire_expr(expr, desc);
            if (indent.size() + single.size() <= 100)
            {
                return {indent + single};
            }

            if (desc.nullable)
            {
                TypeDescriptor non_null = desc;
                non_null.nullable = false;
                const std::string non_null_single = from_wire_expr(expr, non_null);
                std::vector<std::string> lines = {indent + "None"};
                append_if_is_none_lines(lines, expr, indent);
                if (indent.size() + 5 + non_null_single.size() <= 100)
                {
                    lines.push_back(indent + "else " + non_null_single);
                }
                else
                {
                    auto core_lines = render_from_wire_lines(expr, non_null, indent);
                    const std::string first_core = core_lines[0].substr(indent.size());
                    if (indent.size() + 5 + first_core.size() <= 100)
                    {
                        lines.push_back(indent + "else " + first_core);
                        lines.insert(lines.end(), core_lines.begin() + 1, core_lines.end());
                    }
                    else
                    {
                        lines.push_back(indent + "else (");
                        auto inner = render_from_wire_lines(expr, non_null, indent + "    ");
                        lines.insert(lines.end(), inner.begin(), inner.end());
                        lines.push_back(indent + ")");
                    }
                }
                return lines;
            }

            const TypeDescriptor fallback = TypeDescriptor::make_primitive("any");
            const TypeDescriptor& elem = desc.element_type ? *desc.element_type : fallback;
            if (desc.kind == "array")
            {
                std::vector<std::string> lines = {indent + "["};
                auto inner = render_from_wire_lines("_item", elem, indent + "    ");
                lines.insert(lines.end(), inner.begin(), inner.end());
                append_for_item_lines(lines, expr, indent);
                lines.push_back(indent + "]");
                return lines;
            }
            if (desc.kind == "dict")
            {
                const std::string inner_single = from_wire_expr("_v", elem);
                std::vector<std::string> lines = {indent + "{"};
                if (indent.size() + 13 + inner_single.size() <= 100)
                {
                    lines.push_back(indent + "    str(_k): " + inner_single);
                }
                else
                {
                    lines.push_back(indent + "    str(_k): (");
                    auto inner = render_from_wire_lines("_v", elem, indent + "        ");
                    lines.insert(lines.end(), inner.begin(), inner.end());
                    lines.push_back(indent + "    )");
                }
                append_for_dict_items_lines(lines, expr, indent);
                lines.push_back(indent + "}");
                return lines;
            }
            if (desc.kind == "dto")
            {
                const std::string target = desc.target_name.value_or("dict");
                return {indent + target + ".from_wire(", indent + "    " + expr, indent + ")"};
            }
            if (desc.kind == "tensor_ref")
            {
                return {indent + "TensorRef.from_wire(", indent + "    " + expr, indent + ")"};
            }
            if (desc.kind == "enum")
            {
                const std::string target = desc.target_name.value_or("int");
                return {indent + target + "(", indent + "    int(" + expr + ")", indent + ")"};
            }
            if (desc.kind == "bool" || desc.kind == "int" || desc.kind == "float" || desc.kind == "str")
            {
                return {indent + desc.kind + "(", indent + "    " + expr, indent + ")"};
            }
            return {indent + single};
        }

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
        )
        {
            const std::string def_kw = is_async ? "async def" : "def";
            const std::string suffix = trailing_ellipsis ? ": ..." : ":";

            std::vector<std::string> formatted;
            formatted.reserve(sig_parts.size());
            for (const SigPart& p : sig_parts)
            {
                if (!p.ann.has_value())
                {
                    formatted.push_back(p.name);
                }
                else if (!p.dlit.has_value())
                {
                    formatted.push_back(p.name + ": " + *p.ann);
                }
                else
                {
                    formatted.push_back(p.name + ": " + *p.ann + " = " + *p.dlit);
                }
            }

            const std::string single =
                "    " + def_kw + " " + action + "(" + join_strings(formatted, ", ") + ") -> " + ret_ann + suffix;
            // Keep single-line method headers <=98 cols; otherwise expand parameters one per line.
            if (single.size() <= 98)
            {
                lines.push_back(single);
                return;
            }

            const std::string open_header = "    " + def_kw + " " + action + "(";
            lines.push_back(open_header.size() <= 100 ? open_header : open_header + "  # noqa: E501");
            for (std::size_t i = 0; i < sig_parts.size(); ++i)
            {
                const SigPart& p = sig_parts[i];
                const std::string single_param = "        " + formatted[i] + ",";
                if (single_param.size() <= 100 || !p.ann.has_value())
                {
                    lines.push_back(single_param);
                }
                else if (!p.dlit.has_value())
                {
                    const std::string open_param = "        " + p.name + ": (";
                    lines.push_back(open_param.size() <= 100 ? open_param : open_param + "  # noqa: E501");
                    lines.push_back("            " + *p.ann);
                    lines.push_back("        ),");
                }
                else if (("        " + p.name + ": " + *p.ann + " = (").size() <= 100)
                {
                    lines.push_back("        " + p.name + ": " + *p.ann + " = (");
                    lines.push_back("            " + *p.dlit);
                    lines.push_back("        ),");
                }
                else if (("        ) = " + *p.dlit + ",").size() <= 100)
                {
                    const std::string open_param = "        " + p.name + ": (";
                    lines.push_back(open_param.size() <= 100 ? open_param : open_param + "  # noqa: E501");
                    lines.push_back("            " + *p.ann);
                    lines.push_back("        ) = " + *p.dlit + ",");
                }
                else
                {
                    const std::string open_param = "        " + p.name + ": (";
                    lines.push_back(open_param.size() <= 100 ? open_param : open_param + "  # noqa: E501");
                    lines.push_back("            " + *p.ann);
                    lines.push_back("        ) = (");
                    lines.push_back("            " + *p.dlit);
                    lines.push_back("        ),");
                }
            }

            const std::string ret_line = "    ) -> " + ret_ann + suffix;
            if (ret_line.size() <= 100)
            {
                lines.push_back(ret_line);
            }
            else
            {
                lines.push_back("    ) -> (");
                lines.push_back("        " + ret_ann);
                lines.push_back("    )" + suffix);
            }
        }

        /// @brief Renders the generated package's `pyproject.toml` metadata file.
        /// @param[in] package_name Python import package name (underscores are hyphenated for PyPI dist name).
        /// @return LF-terminated `pyproject.toml` contents.
        std::string render_pyproject_toml(const std::string& package_name)
        {
            // PEP 503/setuptools convention: normalize underscores to hyphens in distribution name.
            const std::string dist_name = replace_all(package_name, "_", "-");
            std::vector<std::string> lines = {
                "[build-system]",
                "requires = [\"setuptools>=68\"]",
                "build-backend = \"setuptools.build_meta\"",
                "",
                "[project]",
                "name = \"" + dist_name + "\"",
                "version = \"0.1.0\"",
                "description = \"Auto-generated Vivarium Python SDK for " + package_name + ".\"",
                "requires-python = \">=3.11\"",
                "",
                "[tool.setuptools.packages.find]",
                "where = [\".\"]",
                "include = [\"" + package_name + "*\"]",
                "",
                "[tool.setuptools.package-data]",
                "\"" + package_name + "\" = [\"py.typed\", \"*.pyi\"]",
            };
            return join_lines_lf(lines) + "\n";
        }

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

        /// @brief Generates `types.py` and `types.pyi` containing all schema enums and frozen DTOs.
        /// @details Orders required dataclass fields before defaulted fields to satisfy Python's
        /// dataclass rules and emits line-wrapped `to_wire`/`from_wire` serialization helpers.
        /// @param[in] schema Parsed contract schema describing enums and DTOs.
        /// @return Rendered source, stub, and exported symbol list.
        RenderedTypes render_types_modules(const Schema& schema)
        {
            std::vector<std::string> py = {
                "\"\"\"Auto-generated Vivarium DTOs and Enums.\"\"\"",
                "",
                "from __future__ import annotations",
                "",
            };
            std::vector<std::string> pyi;

            if (!schema.dtos.empty())
            {
                py.push_back("from dataclasses import dataclass");
                pyi.push_back("from dataclasses import dataclass");
            }
            if (!schema.enums.empty())
            {
                py.push_back("from enum import IntEnum");
                pyi.push_back("from enum import IntEnum");
            }
            py.push_back("from typing import Any");
            py.push_back("");
            py.push_back("from ._shm import TensorRef");

            pyi.push_back("from typing import Any");
            pyi.push_back("");
            pyi.push_back("from ._shm import TensorRef as TensorRef");

            std::vector<std::string> exported;

            for (const EnumSchema& enum_def : schema.enums)
            {
                exported.push_back(enum_def.name);
                std::vector<DocEntry> mem_attr_entries;
                for (const EnumMemberSchema& mem : enum_def.members)
                {
                    if (mem.summary.has_value() && !trim_ascii(*mem.summary).empty())
                    {
                        mem_attr_entries.push_back(DocEntry{mem.name + ":", *mem.summary});
                    }
                }
                std::vector<DocSection> enum_sections;
                if (!mem_attr_entries.empty())
                {
                    enum_sections.push_back(DocSection{"Attributes", std::move(mem_attr_entries)});
                }
                auto enum_doc = format_google_docstring(enum_def.summary, enum_sections, "    ");

                py.push_back("");
                py.push_back("");
                py.push_back("class " + enum_def.name + "(IntEnum):");
                py.insert(py.end(), enum_doc.begin(), enum_doc.end());

                pyi.push_back("");
                pyi.push_back("class " + enum_def.name + "(IntEnum):");
                pyi.insert(pyi.end(), enum_doc.begin(), enum_doc.end());

                if (enum_def.members.empty())
                {
                    py.push_back("    pass");
                    if (enum_doc.empty())
                    {
                        pyi.push_back("    ...");
                    }
                }
                for (const EnumMemberSchema& mem : enum_def.members)
                {
                    const std::string line = "    " + mem.name + " = " + std::to_string(mem.value);
                    py.push_back(line);
                    pyi.push_back(line);
                    auto mem_doc = format_docstring(mem.summary, "    ");
                    py.insert(py.end(), mem_doc.begin(), mem_doc.end());
                    pyi.insert(pyi.end(), mem_doc.begin(), mem_doc.end());
                }
            }

            for (const DtoSchema& dto : schema.dtos)
            {
                exported.push_back(dto.name);
                // Python dataclasses require all non-default fields to precede defaulted fields.
                std::vector<FieldSchema> fields;
                fields.reserve(dto.fields.size());
                for (const FieldSchema& f : dto.fields)
                {
                    if (!f.has_default)
                    {
                        fields.push_back(f);
                    }
                }
                for (const FieldSchema& f : dto.fields)
                {
                    if (f.has_default)
                    {
                        fields.push_back(f);
                    }
                }

                std::string dto_summary = trimmed_or_empty(dto.summary);
                if (dto_summary.empty())
                {
                    dto_summary = dto.name.size() <= 48u ? ("Data transfer object ``" + dto.name + "``.")
                                                         : "Data transfer object.";
                }
                std::vector<DocEntry> attr_entries;
                for (const FieldSchema& fld : fields)
                {
                    const std::string fname = sanitize_python_ident(fld.python_name, /*avoid_self=*/true);
                    std::string fsum = trimmed_or_empty(fld.summary);
                    if (fsum.empty())
                    {
                        fsum = fld.wire_name.size() <= 48u ? ("Field ``" + fld.wire_name + "``.") : "Field value.";
                    }
                    attr_entries.push_back(DocEntry{fname + ":", std::move(fsum)});
                }
                std::vector<DocSection> dto_sections;
                if (!attr_entries.empty())
                {
                    dto_sections.push_back(DocSection{"Attributes", std::move(attr_entries)});
                }
                auto dto_doc = format_google_docstring(dto_summary, dto_sections, "    ");

                py.push_back("");
                py.push_back("");
                py.push_back("@dataclass(frozen=True, slots=True)");
                py.push_back("class " + dto.name + ":");
                py.insert(py.end(), dto_doc.begin(), dto_doc.end());

                pyi.push_back("");
                pyi.push_back("@dataclass(frozen=True, slots=True)");
                pyi.push_back("class " + dto.name + ":");
                pyi.insert(pyi.end(), dto_doc.begin(), dto_doc.end());

                for (const FieldSchema& fld : fields)
                {
                    const std::string fname = sanitize_python_ident(fld.python_name, /*avoid_self=*/true);
                    const std::string ann = py_type_annotation(&fld.type);
                    if (fld.has_default)
                    {
                        const std::string dlit =
                            (fld.default_python_literal.has_value() && !fld.default_python_literal->empty())
                            ? *fld.default_python_literal
                            : "None";
                        append_field_decl(py, fname, ann, dlit);
                        append_field_decl(pyi, fname, ann, std::string("..."));
                    }
                    else
                    {
                        append_field_decl(py, fname, ann, std::nullopt);
                        append_field_decl(pyi, fname, ann, std::nullopt);
                    }
                    auto fdoc = format_docstring(fld.summary, "    ");
                    py.insert(py.end(), fdoc.begin(), fdoc.end());
                    pyi.insert(pyi.end(), fdoc.begin(), fdoc.end());
                }

                // Emit to_wire() serializer mapping sanitized Python fields back to schema wire keys.
                auto to_wire_doc = format_google_docstring(
                    std::string("Serializes this object into a JSON-RPC wire dictionary."),
                    {
                        DocSection{
                                   "Returns", {DocEntry{std::nullopt, "Dictionary keyed by camelCase wire property names."}}
                        }
                },
                    "        "
                );
                py.push_back("");
                py.push_back("    def to_wire(self) -> dict[str, Any]:");
                py.insert(py.end(), to_wire_doc.begin(), to_wire_doc.end());
                pyi.push_back("    def to_wire(self) -> dict[str, Any]:");
                pyi.insert(pyi.end(), to_wire_doc.begin(), to_wire_doc.end());
                if (fields.empty())
                {
                    py.push_back("        return {}");
                }
                else
                {
                    py.push_back("        return {");
                    for (const FieldSchema& fld : fields)
                    {
                        const std::string fname = sanitize_python_ident(fld.python_name, /*avoid_self=*/true);
                        const std::string conv = to_wire_expr("self." + fname, fld.type);
                        const std::string single_entry = "            \"" + fld.wire_name + "\": " + conv + ",";
                        if (single_entry.size() <= 100)
                        {
                            py.push_back(single_entry);
                        }
                        else
                        {
                            const std::string open_key = "            \"" + fld.wire_name + "\": (";
                            py.push_back(open_key.size() <= 100 ? open_key : open_key + "  # noqa: E501");
                            auto inner = render_to_wire_lines("self." + fname, fld.type, "                ");
                            py.insert(py.end(), inner.begin(), inner.end());
                            py.push_back("            ),");
                        }
                    }
                    py.push_back("        }");
                }

                // Emit from_wire() deserializer preserving defaults on missing keys and None on nullables.
                const std::string decoded_ret =
                    dto.name.size() <= 48u ? ("Decoded ``" + dto.name + "`` instance.") : "Decoded DTO instance.";
                auto from_wire_doc = format_google_docstring(
                    std::string("Deserializes an instance from a JSON-RPC wire dictionary."),
                    {
                        DocSection{
                                   "Args", {DocEntry{std::string("raw:"), "Dictionary keyed by camelCase wire property names."}}   },
                        DocSection{"Returns",                                                 {DocEntry{std::nullopt, decoded_ret}}},
                },
                    "        "
                );
                py.push_back("");
                py.push_back("    @classmethod");
                append_from_wire_header(py, dto.name, /*trailing_ellipsis=*/false);
                py.insert(py.end(), from_wire_doc.begin(), from_wire_doc.end());
                pyi.push_back("    @classmethod");
                append_from_wire_header(pyi, dto.name, /*trailing_ellipsis=*/false);
                pyi.insert(pyi.end(), from_wire_doc.begin(), from_wire_doc.end());
                if (fields.empty())
                {
                    py.push_back("        _ = raw");
                    py.push_back("        return cls()");
                }
                else
                {
                    std::vector<std::string> arg_lines;
                    for (const FieldSchema& fld : fields)
                    {
                        const std::string fname = sanitize_python_ident(fld.python_name, /*avoid_self=*/true);
                        const std::string dlit =
                            (fld.default_python_literal.has_value() && !fld.default_python_literal->empty())
                            ? *fld.default_python_literal
                            : "None";
                        // Non-None default: fall back to the schema literal when the wire key is omitted.
                        if (fld.has_default && dlit != "None")
                        {
                            const std::string raw_expr = str_cat("raw[\"", fld.wire_name, "\"]");
                            const std::string val_expr = from_wire_expr(raw_expr, fld.type);
                            const std::string single_arg = str_cat(
                                fname, "=(", dlit, " if \"", fld.wire_name, "\" not in raw else ", val_expr, "),"
                            );
                            if (12 + single_arg.size() <= 100)
                            {
                                arg_lines.push_back(str_cat("            ", single_arg));
                            }
                            else
                            {
                                const std::string open_arg = str_cat("            ", fname, "=(");
                                arg_lines.push_back(
                                    open_arg.size() <= 100 ? open_arg : str_cat(open_arg, "  # noqa: E501")
                                );
                                arg_lines.push_back(str_cat("                ", dlit));
                                const std::string cond_line =
                                    str_cat("                if \"", fld.wire_name, "\" not in raw");
                                if (cond_line.size() <= 100)
                                {
                                    arg_lines.push_back(cond_line);
                                }
                                else
                                {
                                    const std::string wname_line =
                                        str_cat("                    \"", fld.wire_name, "\"");
                                    arg_lines.push_back("                if (");
                                    arg_lines.push_back(
                                        wname_line.size() <= 100 ? wname_line : str_cat(wname_line, "  # noqa: E501")
                                    );
                                    arg_lines.push_back("                    not in raw");
                                    arg_lines.push_back("                )");
                                }
                                if (21 + val_expr.size() <= 100)
                                {
                                    arg_lines.push_back(str_cat("                else ", val_expr));
                                }
                                else
                                {
                                    arg_lines.push_back("                else (");
                                    auto inner = render_from_wire_lines(raw_expr, fld.type, "                    ");
                                    arg_lines.insert(arg_lines.end(), inner.begin(), inner.end());
                                    arg_lines.push_back("                )");
                                }
                                arg_lines.push_back("            ),");
                            }
                        }
                        // Nullable field: bind raw.get(...) to a temp variable so None is checked once.
                        else if (fld.type.nullable)
                        {
                            const std::string raw_var = str_cat("_raw_", fname);
                            const std::string raw_assign =
                                str_cat("        ", raw_var, " = raw.get(\"", fld.wire_name, "\")");
                            if (raw_assign.size() <= 100)
                            {
                                py.push_back(raw_assign);
                            }
                            else
                            {
                                py.push_back(str_cat("        ", raw_var, " = raw.get("));
                                py.push_back(str_cat("            \"", fld.wire_name, "\""));
                                py.push_back("        )");
                            }
                            const std::string conv = from_wire_expr(raw_var, fld.type);
                            const std::string single_arg = str_cat("            ", fname, "=", conv, ",");
                            if (single_arg.size() <= 100)
                            {
                                arg_lines.push_back(single_arg);
                            }
                            else
                            {
                                const std::string open_arg = str_cat("            ", fname, "=(");
                                arg_lines.push_back(
                                    open_arg.size() <= 100 ? open_arg : str_cat(open_arg, "  # noqa: E501")
                                );
                                auto inner = render_from_wire_lines(raw_var, fld.type, "                ");
                                arg_lines.insert(arg_lines.end(), inner.begin(), inner.end());
                                arg_lines.push_back("            ),");
                            }
                        }
                        else
                        {
                            const std::string raw_expr = str_cat("raw[\"", fld.wire_name, "\"]");
                            const std::string conv = from_wire_expr(raw_expr, fld.type);
                            const std::string single_arg = str_cat("            ", fname, "=", conv, ",");
                            if (single_arg.size() <= 100)
                            {
                                arg_lines.push_back(single_arg);
                            }
                            else
                            {
                                const std::string open_arg = str_cat("            ", fname, "=(");
                                arg_lines.push_back(
                                    open_arg.size() <= 100 ? open_arg : str_cat(open_arg, "  # noqa: E501")
                                );
                                auto inner = render_from_wire_lines(raw_expr, fld.type, "                ");
                                arg_lines.insert(arg_lines.end(), inner.begin(), inner.end());
                                arg_lines.push_back("            ),");
                            }
                        }
                    }
                    py.push_back("        return cls(");
                    py.insert(py.end(), arg_lines.begin(), arg_lines.end());
                    py.push_back("        )");
                }
            }

            std::vector<std::string> all_names = {"TensorRef"};
            all_names.insert(all_names.end(), exported.begin(), exported.end());
            std::ranges::sort(all_names);

            py.push_back("");
            py.push_back("");
            append_all_list(py, all_names);
            py.push_back("");
            pyi.push_back("");

            return RenderedTypes{join_lines_lf(py), join_lines_lf(pyi), std::move(exported)};
        }

        /// @brief Converts a snake_case CQRS namespace into its PascalCase proxy class name.
        /// @param[in] ns Sanitized Python namespace identifier (e.g. `scene_graph`).
        /// @return Class name with `Namespace` suffix (e.g. `SceneGraphNamespace`).
        std::string build_namespace_class_name(const std::string& ns)
        {
            std::string out;
            std::size_t pos = 0;
            while (pos <= ns.size())
            {
                std::size_t sep = ns.find('_', pos);
                std::string_view part = (sep == std::string::npos) ? std::string_view(ns).substr(pos)
                                                                   : std::string_view(ns).substr(pos, sep - pos);
                if (!part.empty())
                {
                    out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(part[0]))));
                    out.append(part.substr(1));
                }
                if (sep == std::string::npos)
                {
                    break;
                }
                pos = sep + 1;
            }
            out.append("Namespace");
            return out;
        }

        /// @brief Generates `__init__.py` and `__init__.pyi` with sync/async clients and namespace proxies.
        /// @details Groups RPC methods by CQRS namespace, sorts type imports and `__all__` exports
        /// with `isort_key`, emits keyword-only typed methods, and wires `connect`/`connect_async`
        /// helpers around session discovery and transport creation.
        /// @param[in] schema Parsed contract schema describing package metadata and RPC methods.
        /// @param[in] exported_types Enum and DTO names exported from `types.py`.
        /// @return Pair of rendered `(__init__.py, __init__.pyi)` contents.
        std::pair<std::string, std::string> render_init_modules(
            const Schema& schema, const std::vector<std::string>& exported_types
        )
        {
            const std::string pkg_name = schema.package_name;
            const std::string env_prefix = schema.env_prefix.empty() ? ascii_to_upper(pkg_name) : schema.env_prefix;
            const std::string app_folder = schema.app_folder_name.empty() ? pkg_name : schema.app_folder_name;

            // Sort exported types with isort rules so generated imports stay ruff-clean.
            std::vector<std::string> sorted_types = exported_types;
            std::ranges::sort(sorted_types, [](const std::string& a, const std::string& b) {
                return isort_key(a) < isort_key(b);
            });

            std::map<std::string, std::vector<const MethodSchema*>> by_ns;
            bool any_in_stub = false;
            for (const MethodSchema& m : schema.methods)
            {
                std::string raw_ns = trim_ascii(m.ns).empty() ? "core" : m.ns;
                std::string ns = sanitize_python_ident(raw_ns);
                by_ns[ns].push_back(&m);
                if (m.return_type.has_value() && descriptor_uses_any(&*m.return_type))
                {
                    any_in_stub = true;
                }
                for (const FieldSchema& p : m.parameters)
                {
                    if (descriptor_uses_any(&p.type))
                    {
                        any_in_stub = true;
                    }
                }
            }

            std::vector<std::string> py = {
                "\"\"\"Auto-generated Vivarium Python SDK for ``" + pkg_name + "``.\"\"\"",
                "",
                "from __future__ import annotations",
                "",
                "import asyncio",
                "import os",
                "from typing import Any",
                "",
                "from ._client import AsyncBaseVivariumClient, BaseVivariumClient",
                "from ._discovery import SessionRecord, discover_sessions, resolve_connection",
                "from ._errors import (",
                "    VivariumAuthError,",
                "    VivariumCancelledError,",
                "    VivariumDiscoveryError,",
                "    VivariumError,",
                "    VivariumHostError,",
                "    VivariumInvalidParamsError,",
                "    VivariumMethodNotFoundError,",
                "    VivariumProtocolError,",
                "    VivariumRpcError,",
                "    VivariumSharedMemoryError,",
                "    VivariumTransactionError,",
                "    VivariumValidationError,",
                ")",
                "from ._shm import SharedTensor, TensorRef",
                "from ._transaction import AsyncTransactionScope, TransactionScope",
                "from ._transport import SyncRpcTransport, VivariumEventMessage",
            };

            std::vector<std::string> pyi = {"import os"};
            if (any_in_stub)
            {
                pyi.push_back("from typing import Any");
            }
            std::vector<std::string> pyi_core = {
                "",
                "from ._client import AsyncBaseVivariumClient as AsyncBaseVivariumClient",
                "from ._client import BaseVivariumClient as BaseVivariumClient",
                "from ._discovery import SessionRecord as SessionRecord",
                "from ._errors import VivariumAuthError as VivariumAuthError",
                "from ._errors import VivariumCancelledError as VivariumCancelledError",
                "from ._errors import VivariumDiscoveryError as VivariumDiscoveryError",
                "from ._errors import VivariumError as VivariumError",
                "from ._errors import VivariumHostError as VivariumHostError",
                "from ._errors import VivariumInvalidParamsError as VivariumInvalidParamsError",
                "from ._errors import VivariumMethodNotFoundError as VivariumMethodNotFoundError",
                "from ._errors import VivariumProtocolError as VivariumProtocolError",
                "from ._errors import VivariumRpcError as VivariumRpcError",
                "from ._errors import VivariumSharedMemoryError as VivariumSharedMemoryError",
                "from ._errors import VivariumTransactionError as VivariumTransactionError",
                "from ._errors import VivariumValidationError as VivariumValidationError",
                "from ._shm import SharedTensor as SharedTensor",
                "from ._shm import TensorRef as TensorRef",
                "from ._transaction import AsyncTransactionScope as AsyncTransactionScope",
                "from ._transaction import TransactionScope as TransactionScope",
                "from ._transport import SyncRpcTransport as SyncRpcTransport",
                "from ._transport import VivariumEventMessage as VivariumEventMessage",
            };
            pyi.insert(pyi.end(), pyi_core.begin(), pyi_core.end());

            append_types_import(py, sorted_types);
            append_types_import(pyi, sorted_types);

            py.push_back("");
            py.push_back("PACKAGE_NAME = \"" + pkg_name + "\"");
            py.push_back("ENV_PREFIX = \"" + env_prefix + "\"");
            py.push_back("APP_FOLDER_NAME = \"" + app_folder + "\"");

            pyi.push_back("");
            pyi.push_back("PACKAGE_NAME: str");
            pyi.push_back("ENV_PREFIX: str");
            pyi.push_back("APP_FOLDER_NAME: str");

            std::vector<std::pair<std::string, std::string>> ns_classes;
            std::vector<std::pair<std::string, std::string>> async_ns_classes;

            // Emit synchronous proxy classes first, then async counterparts for each CQRS namespace.
            for (bool is_async : {false, true})
            {
                for (const auto& [ns, methods] : by_ns)
                {
                    const std::string base_cls = build_namespace_class_name(ns);
                    const std::string cls_name = is_async ? ("Async" + base_cls) : base_cls;
                    const std::string client_type = is_async ? "AsyncBaseVivariumClient" : "BaseVivariumClient";
                    const std::string await_prefix = is_async ? "await " : "";
                    if (is_async)
                    {
                        async_ns_classes.emplace_back(ns, cls_name);
                    }
                    else
                    {
                        ns_classes.emplace_back(ns, cls_name);
                    }

                    const std::string doc_prefix = is_async ? "Async o" : "O";
                    auto ns_doc = format_docstring(
                        str_cat(doc_prefix, "perations under the ``", ns, "`` CQRS namespace."), "    "
                    );
                    auto ns_init_doc = format_google_docstring(
                        std::string("Initializes the namespace proxy."),
                        {
                            DocSection{
                                       "Args", {DocEntry{std::string("client:"), "Owning :class:`" + client_type + "` instance."}}
                            }
                    },
                        "        "
                    );
                    py.push_back("");
                    py.push_back("");
                    py.push_back("class " + cls_name + ":");
                    py.insert(py.end(), ns_doc.begin(), ns_doc.end());
                    py.push_back("");
                    py.push_back(str_cat("    def __init__(self, client: ", client_type, ") -> None:"));
                    py.insert(py.end(), ns_init_doc.begin(), ns_init_doc.end());
                    py.push_back("        self._client = client");

                    pyi.push_back("");
                    pyi.push_back(str_cat("class ", cls_name, ":"));
                    pyi.insert(pyi.end(), ns_doc.begin(), ns_doc.end());
                    pyi.push_back(str_cat("    def __init__(self, client: ", client_type, ") -> None:"));
                    pyi.insert(pyi.end(), ns_init_doc.begin(), ns_init_doc.end());

                    for (const MethodSchema* m : methods)
                    {
                        const std::string action = sanitize_python_ident(m->action_name);
                        const std::string ret_ann =
                            m->return_type.has_value() ? py_type_annotation(&*m->return_type) : "None";

                        std::vector<SigPart> sig_parts;
                        sig_parts.push_back(SigPart{"self", std::nullopt, std::nullopt});
                        // Expose all RPC parameters as keyword-only arguments after '*' for forward compatibility.
                        if (!m->parameters.empty())
                        {
                            sig_parts.push_back(SigPart{"*", std::nullopt, std::nullopt});
                            for (const FieldSchema& p : m->parameters)
                            {
                                const std::string pname = sanitize_python_ident(p.python_name, /*avoid_self=*/true);
                                const std::string pann = py_type_annotation(&p.type);
                                if (p.has_default)
                                {
                                    const std::string dlit =
                                        (p.default_python_literal.has_value() && !p.default_python_literal->empty())
                                        ? *p.default_python_literal
                                        : "None";
                                    sig_parts.push_back(SigPart{pname, pann, dlit});
                                }
                                else
                                {
                                    sig_parts.push_back(SigPart{pname, pann, std::nullopt});
                                }
                            }
                        }

                        std::string m_summary = trimmed_or_empty(m->summary);
                        if (m_summary.empty())
                        {
                            m_summary = m->method.size() <= 48u
                                ? str_cat("Invokes the ``", m->method, "`` ", m->kind, " RPC.")
                                : str_cat("Invokes this ", m->kind, " RPC endpoint.");
                        }
                        std::vector<DocSection> m_sections;
                        if (!m->parameters.empty())
                        {
                            std::vector<DocEntry> p_entries;
                            for (const FieldSchema& p : m->parameters)
                            {
                                const std::string pname = sanitize_python_ident(p.python_name, /*avoid_self=*/true);
                                std::string psum = trimmed_or_empty(p.summary);
                                if (psum.empty())
                                {
                                    psum = p.wire_name.size() <= 48u ? str_cat("Parameter ``", p.wire_name, "``.")
                                                                     : "Parameter value.";
                                }
                                p_entries.push_back(DocEntry{pname + ":", std::move(psum)});
                            }
                            m_sections.push_back(DocSection{"Args", std::move(p_entries)});
                        }
                        if (m->return_type.has_value())
                        {
                            std::string rsum = trimmed_or_empty(m->return_summary);
                            if (rsum.empty())
                            {
                                rsum = "Decoded RPC response payload.";
                            }
                            std::optional<std::string> r_head =
                                ret_ann.size() <= 48u ? std::optional<std::string>(ret_ann + ":") : std::nullopt;
                            m_sections.push_back(DocSection{"Returns", {DocEntry{std::move(r_head), std::move(rsum)}}});
                        }
                        m_sections.push_back(
                            DocSection{
                                "Raises",
                                {
                                  DocEntry{
                                        std::string("VivariumValidationError:"), "If domain validation fails (-32002)."
                                    }, DocEntry{
                                        std::string("VivariumInvalidParamsError:"), "If wire parameters are invalid."
                                    }, DocEntry{
                                        std::string("VivariumCancelledError:"), "If the call is cancelled (-32003)."
                                    }, DocEntry{
                                        std::string("VivariumRpcError:"), "If the host returns another JSON-RPC error."
                                    }, }
                        }
                        );
                        auto m_doc = format_google_docstring(m_summary, m_sections, "        ");

                        py.push_back("");
                        append_method_header(py, action, sig_parts, ret_ann, /*trailing_ellipsis=*/false, is_async);
                        py.insert(py.end(), m_doc.begin(), m_doc.end());

                        append_method_header(
                            pyi, action, sig_parts, ret_ann, /*trailing_ellipsis=*/m_doc.empty(), is_async
                        );
                        pyi.insert(pyi.end(), m_doc.begin(), m_doc.end());

                        if (m->parameters.empty())
                        {
                            py.push_back("        payload: dict[str, Any] = {}");
                        }
                        else
                        {
                            py.push_back("        payload: dict[str, Any] = {");
                            for (const FieldSchema& p : m->parameters)
                            {
                                const std::string pname = sanitize_python_ident(p.python_name, /*avoid_self=*/true);
                                const std::string conv = to_wire_expr(pname, p.type);
                                const std::string single_entry =
                                    str_cat("            \"", p.wire_name, "\": ", conv, ",");
                                if (single_entry.size() <= 100)
                                {
                                    py.push_back(single_entry);
                                }
                                else
                                {
                                    const std::string open_key = str_cat("            \"", p.wire_name, "\": (");
                                    py.push_back(
                                        open_key.size() <= 100 ? open_key : str_cat(open_key, "  # noqa: E501")
                                    );
                                    auto inner = render_to_wire_lines(pname, p.type, "                ");
                                    py.insert(py.end(), inner.begin(), inner.end());
                                    py.push_back("            ),");
                                }
                            }
                            py.push_back("        }");
                        }

                        // Dispatch queries vs commands through their corresponding base client helpers.
                        const bool has_ret = m->return_type.has_value();
                        const std::string call_stmt = (m->kind == "query")
                            ? str_cat(await_prefix, "self._client._call_query(\"", m->method, "\", payload)")
                            : str_cat(
                                  await_prefix, "self._client._call_command(\"", m->method,
                                  "\", payload, has_result=", (has_ret ? "True" : "False"), ")"
                              );

                        if (!has_ret)
                        {
                            const std::string single_call = "        " + call_stmt;
                            if (single_call.size() <= 100)
                            {
                                py.push_back(single_call);
                            }
                            else if (m->kind == "query")
                            {
                                py.push_back("        " + await_prefix + "self._client._call_query(");
                                py.push_back("            \"" + m->method + "\",");
                                py.push_back("            payload,");
                                py.push_back("        )");
                            }
                            else
                            {
                                py.push_back("        " + await_prefix + "self._client._call_command(");
                                py.push_back("            \"" + m->method + "\",");
                                py.push_back("            payload,");
                                py.push_back("            has_result=False,");
                                py.push_back("        )");
                            }
                        }
                        else
                        {
                            const std::string single_assign = "        raw_res = " + call_stmt;
                            if (single_assign.size() <= 100)
                            {
                                py.push_back(single_assign);
                            }
                            else if (m->kind == "query")
                            {
                                py.push_back("        raw_res = " + await_prefix + "self._client._call_query(");
                                py.push_back("            \"" + m->method + "\",");
                                py.push_back("            payload,");
                                py.push_back("        )");
                            }
                            else
                            {
                                py.push_back("        raw_res = " + await_prefix + "self._client._call_command(");
                                py.push_back("            \"" + m->method + "\",");
                                py.push_back("            payload,");
                                py.push_back("            has_result=True,");
                                py.push_back("        )");
                            }

                            const std::string conv_ret = from_wire_expr("raw_res", *m->return_type);
                            const std::string single_ret = "        return " + conv_ret;
                            if (single_ret.size() <= 100)
                            {
                                py.push_back(single_ret);
                            }
                            else
                            {
                                py.push_back("        return (");
                                auto inner = render_from_wire_lines("raw_res", *m->return_type, "            ");
                                py.insert(py.end(), inner.begin(), inner.end());
                                py.push_back("        )");
                            }
                        }
                    }
                }
            }

            std::vector<DocEntry> sync_attr_entries;
            sync_attr_entries.reserve(ns_classes.size());
            for (const auto& [ns, _] : ns_classes)
            {
                sync_attr_entries.push_back(
                    DocEntry{ns + ":", str_cat("Operations under the ``", ns, "`` CQRS namespace.")}
                );
            }
            std::vector<DocSection> sync_client_sections;
            if (!sync_attr_entries.empty())
            {
                sync_client_sections.push_back(DocSection{"Attributes", std::move(sync_attr_entries)});
            }
            auto sync_client_doc = format_google_docstring(
                str_cat("Typed synchronous client for ``", pkg_name, "``."), sync_client_sections, "    "
            );
            auto client_init_doc = format_google_docstring(
                std::string("Initializes the typed client."),
                {
                    DocSection{
                               "Args", {
                            DocEntry{std::string("transport:"), "Connected :class:`SyncRpcTransport` instance."},
                            DocEntry{
                                std::string("default_timeout:"),
                                "Optional default RPC timeout in seconds applied to outgoing calls."
                            },
                        }
                    }
            },
                "        "
            );

            py.push_back("");
            py.push_back("");
            py.push_back("class AppClient(BaseVivariumClient):");
            py.insert(py.end(), sync_client_doc.begin(), sync_client_doc.end());
            py.push_back("");
            py.push_back("    def __init__(");
            py.push_back("        self,");
            py.push_back("        transport: SyncRpcTransport,");
            py.push_back("        *,");
            py.push_back("        default_timeout: float | None = None,");
            py.push_back("    ) -> None:");
            py.insert(py.end(), client_init_doc.begin(), client_init_doc.end());
            py.push_back("        super().__init__(transport, default_timeout=default_timeout)");

            pyi.push_back("");
            pyi.push_back("class AppClient(BaseVivariumClient):");
            pyi.insert(pyi.end(), sync_client_doc.begin(), sync_client_doc.end());
            pyi.push_back("    def __init__(");
            pyi.push_back("        self,");
            pyi.push_back("        transport: SyncRpcTransport,");
            pyi.push_back("        *,");
            pyi.push_back("        default_timeout: float | None = None,");
            pyi.push_back("    ) -> None:");
            pyi.insert(pyi.end(), client_init_doc.begin(), client_init_doc.end());

            for (const auto& [ns, cls_name] : ns_classes)
            {
                py.push_back(str_cat("        self.", ns, " = ", cls_name, "(self)"));
                pyi.push_back(str_cat("    ", ns, ": ", cls_name));
            }

            std::vector<DocEntry> async_attr_entries;
            async_attr_entries.reserve(async_ns_classes.size());
            for (const auto& [ns, _] : async_ns_classes)
            {
                async_attr_entries.push_back(
                    DocEntry{ns + ":", str_cat("Async operations under the ``", ns, "`` CQRS namespace.")}
                );
            }
            std::vector<DocSection> async_client_sections;
            if (!async_attr_entries.empty())
            {
                async_client_sections.push_back(DocSection{"Attributes", std::move(async_attr_entries)});
            }
            auto async_client_doc = format_google_docstring(
                str_cat("Typed async client for ``", pkg_name, "``."), async_client_sections, "    "
            );

            py.push_back("");
            py.push_back("");
            py.push_back("class AsyncAppClient(AsyncBaseVivariumClient):");
            py.insert(py.end(), async_client_doc.begin(), async_client_doc.end());
            py.push_back("");
            py.push_back("    def __init__(");
            py.push_back("        self,");
            py.push_back("        transport: SyncRpcTransport,");
            py.push_back("        *,");
            py.push_back("        default_timeout: float | None = None,");
            py.push_back("    ) -> None:");
            py.insert(py.end(), client_init_doc.begin(), client_init_doc.end());
            py.push_back("        super().__init__(transport, default_timeout=default_timeout)");

            pyi.push_back("");
            pyi.push_back("class AsyncAppClient(AsyncBaseVivariumClient):");
            pyi.insert(pyi.end(), async_client_doc.begin(), async_client_doc.end());
            pyi.push_back("    def __init__(");
            pyi.push_back("        self,");
            pyi.push_back("        transport: SyncRpcTransport,");
            pyi.push_back("        *,");
            pyi.push_back("        default_timeout: float | None = None,");
            pyi.push_back("    ) -> None:");
            pyi.insert(pyi.end(), client_init_doc.begin(), client_init_doc.end());

            for (const auto& [ns, cls_name] : async_ns_classes)
            {
                py.push_back(str_cat("        self.", ns, " = ", cls_name, "(self)"));
                pyi.push_back(str_cat("    ", ns, ": ", cls_name));
            }

            auto list_sessions_doc = format_google_docstring(
                std::string("Discovers live running host sessions on the current machine."),
                {
                    DocSection{
                               "Args",                                                             {
                                                             DocEntry{std::string("pid:"), "Optional host process ID filter."},
                                                             DocEntry{
                                                             std::string("window_title:"),
                                                             "Optional substring filter matched against the host window title."
                                                             },
                                                             DocEntry{
                                                             std::string("session_base_dir:"),
                                                             "Optional root directory overriding the OS default discovery path."
                                                             },
                                                             }                          },
                    DocSection{
                               "Returns", {DocEntry{std::nullopt, "Live :class:`SessionRecord` entries sorted newest first."}}},
            },
                "    "
            );
            const std::vector<DocEntry> connect_args = {
                DocEntry{std::string("endpoint:"),"Optional explicit Named Pipe or Unix Domain Socket path."                                                          },
                DocEntry{           std::string("token:"),                       "Optional explicit authentication token."},
                DocEntry{             std::string("pid:"),        "Optional host process ID filter for session discovery."},
                DocEntry{    std::string("window_title:"), "Optional window title substring filter for session discovery."},
                DocEntry{
                         std::string("session_base_dir:"),
                         "Optional root directory overriding the OS default discovery path."                              },
                DocEntry{
                         std::string("default_timeout:"),
                         "Optional default RPC call timeout in seconds for the returned client."                          },
            };
            const std::vector<DocEntry> connect_raises = {
                DocEntry{std::string("VivariumDiscoveryError:"),  "If no matching live host session can be found."},
                DocEntry{     std::string("VivariumAuthError:"),     "If handshake authentication fails (-32001)."},
                DocEntry{ std::string("VivariumProtocolError:"),  "If the host returns malformed protocol frames."},
                DocEntry{         std::string("VivariumError:"), "If establishing the transport connection fails."},
            };
            const std::string connect_summary = str_cat(
                "Connects to a running host using explicit endpoint/token arguments, ``", env_prefix,
                "_*`` environment variables, or live session discovery."
            );
            auto connect_doc = format_google_docstring(
                connect_summary,
                {
                    DocSection{   "Args",                                                       connect_args},
                    DocSection{"Returns", {DocEntry{std::nullopt, "Connected :class:`AppClient` instance."}}},
                    DocSection{ "Raises",                                                     connect_raises},
            },
                "    "
            );
            auto connect_async_doc = format_google_docstring(
                connect_summary,
                {
                    DocSection{   "Args",                                                            connect_args},
                    DocSection{"Returns", {DocEntry{std::nullopt, "Connected :class:`AsyncAppClient` instance."}}},
                    DocSection{ "Raises",                                                          connect_raises},
            },
                "    "
            );

            py.insert(
                py.end(),
                {
                    "",
                    "",
                    "def list_sessions(",
                    "    *,",
                    "    pid: int | None = None,",
                    "    window_title: str | None = None,",
                    "    session_base_dir: str | os.PathLike[str] | None = None,",
                    ") -> list[SessionRecord]:",
                }
            );
            py.insert(py.end(), list_sessions_doc.begin(), list_sessions_doc.end());
            py.insert(
                py.end(),
                {
                    "    return discover_sessions(",
                    "        APP_FOLDER_NAME,",
                    "        pid=pid,",
                    "        window_title=window_title,",
                    "        session_base_dir=session_base_dir,",
                    "    )",
                    "",
                    "",
                    "def connect(",
                    "    *,",
                    "    endpoint: str | None = None,",
                    "    token: str | None = None,",
                    "    pid: int | None = None,",
                    "    window_title: str | None = None,",
                    "    session_base_dir: str | os.PathLike[str] | None = None,",
                    "    default_timeout: float | None = None,",
                    ") -> AppClient:",
                }
            );
            py.insert(py.end(), connect_doc.begin(), connect_doc.end());
            py.insert(
                py.end(),
                {
                    "    resolved_ep, resolved_token = resolve_connection(",
                    "        ENV_PREFIX,",
                    "        APP_FOLDER_NAME,",
                    "        endpoint=endpoint,",
                    "        token=token,",
                    "        pid=pid,",
                    "        window_title=window_title,",
                    "        session_base_dir=session_base_dir,",
                    "    )",
                    "    if resolved_ep == \"stdio\":",
                    "        return AppClient(",
                    "            SyncRpcTransport.connect_stdio(resolved_token or None),",
                    "            default_timeout=default_timeout,",
                    "        )",
                    "    return AppClient(",
                    "        SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token),",
                    "        default_timeout=default_timeout,",
                    "    )",
                    "",
                    "",
                    "async def connect_async(",
                    "    *,",
                    "    endpoint: str | None = None,",
                    "    token: str | None = None,",
                    "    pid: int | None = None,",
                    "    window_title: str | None = None,",
                    "    session_base_dir: str | os.PathLike[str] | None = None,",
                    "    default_timeout: float | None = None,",
                    ") -> AsyncAppClient:",
                }
            );
            py.insert(py.end(), connect_async_doc.begin(), connect_async_doc.end());
            py.insert(
                py.end(),
                {
                    "    def _connect_blocking() -> SyncRpcTransport:",
                    "        resolved_ep, resolved_token = resolve_connection(",
                    "            ENV_PREFIX,",
                    "            APP_FOLDER_NAME,",
                    "            endpoint=endpoint,",
                    "            token=token,",
                    "            pid=pid,",
                    "            window_title=window_title,",
                    "            session_base_dir=session_base_dir,",
                    "        )",
                    "        if resolved_ep == \"stdio\":",
                    "            return SyncRpcTransport.connect_stdio(resolved_token or None)",
                    "        return SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token)",
                    "",
                    // Offload blocking session discovery and transport setup off the asyncio event loop.
                    "    transport = await asyncio.to_thread(_connect_blocking)",
                    "    return AsyncAppClient(transport, default_timeout=default_timeout)",
                }
            );

            pyi.insert(
                pyi.end(),
                {
                    "",
                    "def list_sessions(",
                    "    *,",
                    "    pid: int | None = None,",
                    "    window_title: str | None = None,",
                    "    session_base_dir: str | os.PathLike[str] | None = None,",
                    ") -> list[SessionRecord]:",
                }
            );
            pyi.insert(pyi.end(), list_sessions_doc.begin(), list_sessions_doc.end());
            pyi.insert(
                pyi.end(),
                {
                    "",
                    "def connect(",
                    "    *,",
                    "    endpoint: str | None = None,",
                    "    token: str | None = None,",
                    "    pid: int | None = None,",
                    "    window_title: str | None = None,",
                    "    session_base_dir: str | os.PathLike[str] | None = None,",
                    "    default_timeout: float | None = None,",
                    ") -> AppClient:",
                }
            );
            pyi.insert(pyi.end(), connect_doc.begin(), connect_doc.end());
            pyi.insert(
                pyi.end(),
                {
                    "",
                    "async def connect_async(",
                    "    *,",
                    "    endpoint: str | None = None,",
                    "    token: str | None = None,",
                    "    pid: int | None = None,",
                    "    window_title: str | None = None,",
                    "    session_base_dir: str | os.PathLike[str] | None = None,",
                    "    default_timeout: float | None = None,",
                    ") -> AsyncAppClient:",
                }
            );
            pyi.insert(pyi.end(), connect_async_doc.begin(), connect_async_doc.end());
            pyi.push_back("");

            std::vector<std::string> all_exports = {
                "APP_FOLDER_NAME",
                "ENV_PREFIX",
                "PACKAGE_NAME",
                "AppClient",
                "AsyncAppClient",
                "AsyncBaseVivariumClient",
                "AsyncTransactionScope",
                "BaseVivariumClient",
                "SessionRecord",
                "SharedTensor",
                "SyncRpcTransport",
                "TensorRef",
                "TransactionScope",
                "VivariumAuthError",
                "VivariumCancelledError",
                "VivariumDiscoveryError",
                "VivariumError",
                "VivariumEventMessage",
                "VivariumHostError",
                "VivariumInvalidParamsError",
                "VivariumMethodNotFoundError",
                "VivariumProtocolError",
                "VivariumRpcError",
                "VivariumSharedMemoryError",
                "VivariumTransactionError",
                "VivariumValidationError",
                "connect",
                "connect_async",
                "list_sessions",
            };
            for (const auto& [_, cls_name] : ns_classes)
            {
                all_exports.push_back(cls_name);
            }
            for (const auto& [_, cls_name] : async_ns_classes)
            {
                all_exports.push_back(cls_name);
            }
            all_exports.insert(all_exports.end(), sorted_types.begin(), sorted_types.end());
            std::ranges::sort(all_exports, [](const std::string& a, const std::string& b) {
                return isort_key(a) < isort_key(b);
            });

            py.push_back("");
            py.push_back("");
            append_all_list(py, all_exports);
            py.push_back("");

            pyi.push_back("");
            append_all_list(pyi, all_exports);
            pyi.push_back("");

            return {join_lines_lf(py), join_lines_lf(pyi)};
        }

    }  // namespace

    /// @brief Emits a zero-dependency, ruff- and ty-clean Python SDK package from a parsed schema.
    /// @details Creates the target package directory, copies all embedded runtime modules from
    /// `embedded_sdk::k_core_files`, writes a PEP 561 `py.typed` marker, renders `types.py`/`.pyi`,
    /// `__init__.py`/`.pyi`, and writes `pyproject.toml` in @p output_directory.
    /// @param[in] schema Validated contract schema describing types, enums, and RPC methods.
    /// @param[in] output_directory UTF-8 path to the directory where the package folder is created.
    /// @return UTF-8 path to the emitted Python package directory.
    /// @throws std::invalid_argument If `schema.package_name` or @p output_directory is empty.
    /// @throws std::runtime_error If writing any generated file fails.
    std::string export_python_sdk(const Schema& schema, std::string_view output_directory)
    {
        if (schema.package_name.empty())
        {
            throw std::invalid_argument("Schema package_name must not be empty.");
        }
        if (output_directory.empty())
        {
            throw std::invalid_argument("output_directory must not be empty.");
        }

        const std::filesystem::path out_dir = internal::path_from_utf8(output_directory);
        const std::filesystem::path pkg_dir = out_dir / internal::path_from_utf8(schema.package_name);
        std::filesystem::create_directories(pkg_dir);

        // Emit embedded runtime helper modules verbatim so the SDK has zero external dependencies.
        for (const auto& ef : embedded_sdk::k_core_files)
        {
            write_bytes_file(pkg_dir / internal::path_from_utf8(ef.name), ef.data, ef.size);
        }

        // Empty PEP 561 marker enabling downstream type checkers to discover inline/stub types.
        write_text_file(pkg_dir / "py.typed", "");

        const RenderedTypes types = render_types_modules(schema);
        write_text_file(pkg_dir / "types.py", types.py);
        write_text_file(pkg_dir / "types.pyi", types.pyi);

        const auto [init_py, init_pyi] = render_init_modules(schema, types.exported);
        write_text_file(pkg_dir / "__init__.py", init_py);
        write_text_file(pkg_dir / "__init__.pyi", init_pyi);

        write_text_file(out_dir / "pyproject.toml", render_pyproject_toml(schema.package_name));
        return internal::path_to_utf8(pkg_dir);
    }

    /// @brief Emits a zero-dependency Python SDK package from a loaded `Contract`.
    /// @param[in] contract Contract instance providing the schema to export.
    /// @param[in] output_directory UTF-8 path to the directory where the package folder is created.
    /// @return UTF-8 path to the emitted Python package directory.
    /// @throws std::invalid_argument If the contract schema's `package_name` or @p output_directory is empty.
    /// @throws std::runtime_error If writing any generated file fails.
    std::string export_python_sdk(const Contract& contract, std::string_view output_directory)
    {
        return export_python_sdk(contract.schema(), output_directory);
    }

}  // namespace vivarium
