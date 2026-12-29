/// @file sdk_emitter_common.cpp
/// @brief Shared string, isort ordering, and Google-style docstring formatting helpers for SDK emission.

#include <algorithm>
#include <cctype>
#include <sstream>

#include "sdk_emitter_internal.hpp"

namespace vivarium::sdk_emitter_internal
{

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
    void append_from_wire_header(std::vector<std::string>& lines, const std::string& dto_name, bool trailing_ellipsis)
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
        const std::optional<std::string>& summary, const std::vector<DocSection>& sections, const std::string& indent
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

}  // namespace vivarium::sdk_emitter_internal
