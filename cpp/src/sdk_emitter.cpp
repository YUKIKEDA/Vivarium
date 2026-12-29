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

        template <typename... Parts> std::string str_cat(const Parts&... parts)
        {
            std::string out;
            out.reserve((std::string_view(parts).size() + ... + 0));
            (out.append(std::string_view(parts)), ...);
            return out;
        }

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

        void write_bytes_file(const std::filesystem::path& path, const unsigned char* data, std::size_t size)
        {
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

        void write_text_file(const std::filesystem::path& path, std::string_view text)
        {
            write_bytes_file(path, reinterpret_cast<const unsigned char*>(text.data()), text.size());
        }

        void append_types_import(std::vector<std::string>& target, const std::vector<std::string>& sorted_types)
        {
            if (sorted_types.empty())
            {
                return;
            }
            const std::string single = "from .types import " + join_strings(sorted_types, ", ");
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

        void append_all_list(std::vector<std::string>& target, const std::vector<std::string>& names)
        {
            target.push_back("__all__ = [");
            for (const std::string& name : names)
            {
                target.push_back("    \"" + name + "\",");
            }
            target.push_back("]");
        }

        void append_from_wire_header(
            std::vector<std::string>& lines, const std::string& dto_name, bool trailing_ellipsis
        )
        {
            const std::string suffix = trailing_ellipsis ? ": ..." : ":";
            const std::string single = "    def from_wire(cls, raw: dict[str, Any]) -> " + dto_name + suffix;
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

        bool append_docstring(
            std::vector<std::string>& lines, const std::optional<std::string>& summary, const std::string& indent
        )
        {
            if (!summary.has_value())
            {
                return false;
            }
            std::string text = trim_ascii(*summary);
            if (text.empty())
            {
                return false;
            }
            std::string safe = replace_all(std::move(text), "\r\n", "\n");
            safe = replace_all(std::move(safe), "\r", "\n");
            safe = replace_all(std::move(safe), "\\", "\\\\");
            safe = replace_all(std::move(safe), "\"\"\"", "'''");

            const std::size_t width = indent.size() < 54 ? (94 - indent.size()) : 40;
            std::vector<std::string> wrapped;
            std::size_t pos = 0;
            while (pos <= safe.size())
            {
                std::size_t nl = safe.find('\n', pos);
                std::string_view raw_line = (nl == std::string::npos) ? std::string_view(safe).substr(pos)
                                                                      : std::string_view(safe).substr(pos, nl - pos);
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
            if (wrapped.empty())
            {
                return false;
            }
            if (wrapped.size() == 1 && !wrapped[0].ends_with('"') && (indent.size() + wrapped[0].size() + 6) <= 98)
            {
                lines.push_back(indent + "\"\"\"" + wrapped[0] + "\"\"\"");
                return true;
            }
            lines.push_back(indent + "\"\"\"");
            for (const std::string& ln : wrapped)
            {
                lines.push_back(indent + ln);
            }
            lines.push_back(indent + "\"\"\"");
            return true;
        }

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
            if (single.size() <= 100)
            {
                lines.push_back(single);
            }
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

        void append_if_is_none_lines(
            std::vector<std::string>& lines, const std::string& expr, const std::string& indent
        )
        {
            const std::string single = indent + "if " + expr + " is None";
            if (single.size() <= 100)
            {
                lines.push_back(single);
                return;
            }
            const std::string wrapped = indent + "    " + expr;
            lines.push_back(indent + "if (");
            lines.push_back(wrapped.size() <= 100 ? wrapped : wrapped + "  # noqa: E501");
            lines.push_back(indent + "    is None");
            lines.push_back(indent + ")");
        }

        void append_for_item_lines(std::vector<std::string>& lines, const std::string& expr, const std::string& indent)
        {
            const std::string single = indent + "    for _item in " + expr;
            if (single.size() <= 100)
            {
                lines.push_back(single);
                return;
            }
            const std::string wrapped = indent + "        " + expr;
            lines.push_back(indent + "    for _item in (");
            lines.push_back(wrapped.size() <= 100 ? wrapped : wrapped + "  # noqa: E501");
            lines.push_back(indent + "    )");
        }

        void append_for_dict_items_lines(
            std::vector<std::string>& lines, const std::string& expr, const std::string& indent
        )
        {
            const std::string single = indent + "    for _k, _v in " + expr + ".items()";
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

        struct SigPart
        {
            std::string name;
            std::optional<std::string> ann;
            std::optional<std::string> dlit;
        };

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

        std::string render_pyproject_toml(const std::string& package_name)
        {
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

        struct RenderedTypes
        {
            std::string py;
            std::string pyi;
            std::vector<std::string> exported;
        };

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
                py.push_back("");
                py.push_back("");
                py.push_back("class " + enum_def.name + "(IntEnum):");

                pyi.push_back("");
                pyi.push_back("class " + enum_def.name + "(IntEnum):");

                const bool has_doc = append_docstring(py, enum_def.summary, "    ");
                append_docstring(pyi, enum_def.summary, "    ");

                if (enum_def.members.empty())
                {
                    py.push_back("    pass");
                    if (!has_doc)
                    {
                        pyi.push_back("    ...");
                    }
                }
                for (const EnumMemberSchema& mem : enum_def.members)
                {
                    const std::string line = "    " + mem.name + " = " + std::to_string(mem.value);
                    py.push_back(line);
                    pyi.push_back(line);
                }
            }

            for (const DtoSchema& dto : schema.dtos)
            {
                exported.push_back(dto.name);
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

                py.push_back("");
                py.push_back("");
                py.push_back("@dataclass(frozen=True, slots=True)");
                py.push_back("class " + dto.name + ":");

                pyi.push_back("");
                pyi.push_back("@dataclass(frozen=True, slots=True)");
                pyi.push_back("class " + dto.name + ":");

                append_docstring(py, dto.summary, "    ");
                append_docstring(pyi, dto.summary, "    ");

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
                }

                py.push_back("");
                py.push_back("    def to_wire(self) -> dict[str, Any]:");
                pyi.push_back("    def to_wire(self) -> dict[str, Any]: ...");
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

                py.push_back("");
                py.push_back("    @classmethod");
                append_from_wire_header(py, dto.name, /*trailing_ellipsis=*/false);
                pyi.push_back("    @classmethod");
                append_from_wire_header(pyi, dto.name, /*trailing_ellipsis=*/true);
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

        std::pair<std::string, std::string> render_init_modules(
            const Schema& schema, const std::vector<std::string>& exported_types
        )
        {
            const std::string pkg_name = schema.package_name;
            const std::string env_prefix = schema.env_prefix.empty() ? ascii_to_upper(pkg_name) : schema.env_prefix;
            const std::string app_folder = schema.app_folder_name.empty() ? pkg_name : schema.app_folder_name;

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
                    py.push_back("");
                    py.push_back("");
                    py.push_back("class " + cls_name + ":");
                    py.push_back(
                        str_cat("    \"\"\"", doc_prefix, "perations under the ``", ns, "`` CQRS namespace.\"\"\"")
                    );
                    py.push_back("");
                    py.push_back(str_cat("    def __init__(self, client: ", client_type, ") -> None:"));
                    py.push_back("        self._client = client");

                    pyi.push_back("");
                    pyi.push_back(str_cat("class ", cls_name, ":"));
                    pyi.push_back(str_cat("    def __init__(self, client: ", client_type, ") -> None: ..."));

                    for (const MethodSchema* m : methods)
                    {
                        const std::string action = sanitize_python_ident(m->action_name);
                        const std::string ret_ann =
                            m->return_type.has_value() ? py_type_annotation(&*m->return_type) : "None";

                        std::vector<SigPart> sig_parts;
                        sig_parts.push_back(SigPart{"self", std::nullopt, std::nullopt});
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

                        py.push_back("");
                        append_method_header(py, action, sig_parts, ret_ann, /*trailing_ellipsis=*/false, is_async);
                        append_docstring(py, m->summary, "        ");

                        std::vector<std::string> pyi_doc;
                        const bool has_doc = append_docstring(pyi_doc, m->summary, "        ");
                        append_method_header(pyi, action, sig_parts, ret_ann, /*trailing_ellipsis=*/!has_doc, is_async);
                        pyi.insert(pyi.end(), pyi_doc.begin(), pyi_doc.end());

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

            py.push_back("");
            py.push_back("");
            py.push_back("class AppClient(BaseVivariumClient):");
            py.push_back("    \"\"\"Typed synchronous client for ``" + pkg_name + "``.\"\"\"");
            py.push_back("");
            py.push_back("    def __init__(self, transport: SyncRpcTransport) -> None:");
            py.push_back("        super().__init__(transport)");

            pyi.push_back("");
            pyi.push_back("class AppClient(BaseVivariumClient):");
            pyi.push_back("    def __init__(self, transport: SyncRpcTransport) -> None: ...");

            for (const auto& [ns, cls_name] : ns_classes)
            {
                py.push_back(str_cat("        self.", ns, " = ", cls_name, "(self)"));
                pyi.push_back(str_cat("    ", ns, ": ", cls_name));
            }

            py.push_back("");
            py.push_back("");
            py.push_back("class AsyncAppClient(AsyncBaseVivariumClient):");
            py.push_back(str_cat("    \"\"\"Typed async client for ``", pkg_name, "``.\"\"\""));
            py.push_back("");
            py.push_back("    def __init__(self, transport: SyncRpcTransport) -> None:");
            py.push_back("        super().__init__(transport)");

            pyi.push_back("");
            pyi.push_back("class AsyncAppClient(AsyncBaseVivariumClient):");
            pyi.push_back("    def __init__(self, transport: SyncRpcTransport) -> None: ...");

            for (const auto& [ns, cls_name] : async_ns_classes)
            {
                py.push_back(str_cat("        self.", ns, " = ", cls_name, "(self)"));
                pyi.push_back(str_cat("    ", ns, ": ", cls_name));
            }

            std::vector<std::string> py_tail = {
                "",
                "",
                "def list_sessions(",
                "    *,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> list[SessionRecord]:",
                "    \"\"\"Discovers live running host sessions on the current machine.\"\"\"",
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
                ") -> AppClient:",
                "    \"\"\"Connects automatically via environment variables or live session discovery.\"\"\"",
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
                "        return AppClient(SyncRpcTransport.connect_stdio(resolved_token or None))",
                "    return AppClient(SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token))",
                "",
                "",
                "async def connect_async(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> AsyncAppClient:",
                "    \"\"\"Connects asynchronously via environment variables or live discovery.\"\"\"",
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
                "    transport = await asyncio.to_thread(_connect_blocking)",
                "    return AsyncAppClient(transport)",
            };
            py.insert(py.end(), py_tail.begin(), py_tail.end());

            std::vector<std::string> pyi_tail = {
                "",
                "def list_sessions(",
                "    *,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> list[SessionRecord]: ...",
                "",
                "def connect(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> AppClient: ...",
                "",
                "async def connect_async(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> AsyncAppClient: ...",
                "",
            };
            pyi.insert(pyi.end(), pyi_tail.begin(), pyi_tail.end());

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

        for (const auto& ef : embedded_sdk::k_core_files)
        {
            write_bytes_file(pkg_dir / internal::path_from_utf8(ef.name), ef.data, ef.size);
        }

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

    std::string export_python_sdk(const Contract& contract, std::string_view output_directory)
    {
        return export_python_sdk(contract.schema(), output_directory);
    }

}  // namespace vivarium
