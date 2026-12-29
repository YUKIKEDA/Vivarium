/// @file sdk_emitter_types.cpp
/// @brief Type annotation, wire codec rendering, and `types.py`/`.pyi` generation for the native SDK emitter.

#include <algorithm>
#include <cctype>
#include <map>
#include <vector>

#include "sdk_emitter_internal.hpp"

namespace vivarium::sdk_emitter_internal
{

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
    void append_if_is_none_lines(std::vector<std::string>& lines, const std::string& expr, const std::string& indent)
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
                const std::string val_str =
                    mem.unsigned_value.has_value() ? std::to_string(*mem.unsigned_value) : std::to_string(mem.value);
                const std::string line = "    " + mem.name + " = " + val_str;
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
                dto_summary =
                    dto.name.size() <= 48u ? ("Data transfer object ``" + dto.name + "``.") : "Data transfer object.";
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
                        const std::string single_arg =
                            str_cat(fname, "=(", dlit, " if \"", fld.wire_name, "\" not in raw else ", val_expr, "),");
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
                                const std::string wname_line = str_cat("                    \"", fld.wire_name, "\"");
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

}  // namespace vivarium::sdk_emitter_internal
