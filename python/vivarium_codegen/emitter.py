"""Generates a typed, zero-dependency Python SDK package from ``vivarium.schema.json``."""

from __future__ import annotations

import argparse
import json
import keyword
import os
import shutil
from collections import defaultdict
from pathlib import Path
from typing import Any

_CORE_FILES: tuple[str, ...] = (
    "_errors.py",
    "_transport.py",
    "_discovery.py",
    "_transaction.py",
    "_shm.py",
    "_client.py",
)


def _isort_key(s: str) -> tuple[int, str, str]:
    trimmed = s.lstrip("_")
    if len(trimmed) > 1 and trimmed.isupper():
        cat = 0
    elif trimmed and trimmed[0].isupper():
        cat = 1
    else:
        cat = 2
    return (cat, s.lower(), s)


def _append_types_import(target: list[str], sorted_types: list[str]) -> None:
    if not sorted_types:
        return
    single = f"from .types import {', '.join(sorted_types)}"
    if len(single) <= 100:
        target.append(single)
        return
    target.append("from .types import (")
    for tname in sorted_types:
        target.append(f"    {tname},")
    target.append(")")


def _append_all_list(target: list[str], names: list[str]) -> None:
    target.append("__all__ = [")
    for name in names:
        target.append(f'    "{name}",')
    target.append("]")


def _append_from_wire_header(
    lines: list[str],
    dto_name: str,
    *,
    trailing_ellipsis: bool,
) -> None:
    suffix = ": ..." if trailing_ellipsis else ":"
    single = f"    def from_wire(cls, raw: dict[str, Any]) -> {dto_name}{suffix}"
    if len(single) <= 100:
        lines.append(single)
        return
    lines.append("    def from_wire(")
    lines.append("        cls,")
    lines.append("        raw: dict[str, Any],")
    lines.append(f"    ) -> {dto_name}{suffix}")


def _wrap_line(text: str, max_width: int, output: list[str]) -> None:
    if len(text) <= max_width:
        output.append(text)
        return
    words = [w for w in text.split(" ") if w]
    current = ""
    for word in words:
        if not current:
            current = word
        elif len(current) + 1 + len(word) <= max_width:
            current = f"{current} {word}"
        else:
            output.append(current)
            current = word
    if current:
        output.append(current)


def _sanitize_py_ident(name: str, *, avoid_self: bool = False) -> str:
    if not name:
        return name
    if keyword.iskeyword(name) or (avoid_self and name == "self"):
        return f"{name}_"
    return name


def emit_python_sdk_from_file(
    schema_path: str | os.PathLike[str],
    output_dir: str | os.PathLike[str],
) -> Path:
    """Reads a ``vivarium.schema.json`` file and emits the complete Python SDK package."""
    schema_text = Path(schema_path).read_text(encoding="utf-8")
    schema_obj = json.loads(schema_text)
    if not isinstance(schema_obj, dict):
        raise ValueError("Invalid vivarium.schema.json root object.")
    return emit_python_sdk(schema_obj, output_dir)


def emit_python_sdk(
    schema: dict[str, Any],
    output_dir: str | os.PathLike[str],
) -> Path:
    """Emits ``<output_dir>/<packageName>/`` with runtime modules, ``types.py``, and ``.pyi``."""
    pkg_name = str(schema["packageName"])
    env_prefix = str(schema.get("envPrefix") or pkg_name.upper())
    app_folder = str(schema.get("appFolderName") or pkg_name)

    pkg_dir = Path(output_dir) / pkg_name
    pkg_dir.mkdir(parents=True, exist_ok=True)

    core_src_dir = Path(__file__).resolve().parent.parent / "vivarium_sdk_core"
    for fname in _CORE_FILES:
        shutil.copyfile(core_src_dir / fname, pkg_dir / fname)

    (pkg_dir / "py.typed").write_text("", encoding="utf-8", newline="\n")

    types_py, types_pyi, exported_type_names = _render_types_modules(schema)
    (pkg_dir / "types.py").write_text(types_py, encoding="utf-8", newline="\n")
    (pkg_dir / "types.pyi").write_text(types_pyi, encoding="utf-8", newline="\n")

    init_py, init_pyi = _render_init_modules(
        pkg_name=pkg_name,
        env_prefix=env_prefix,
        app_folder=app_folder,
        schema=schema,
        exported_type_names=exported_type_names,
    )
    (pkg_dir / "__init__.py").write_text(init_py, encoding="utf-8", newline="\n")
    (pkg_dir / "__init__.pyi").write_text(init_pyi, encoding="utf-8", newline="\n")

    pyproject_toml = _render_pyproject_toml(pkg_name)
    (Path(output_dir) / "pyproject.toml").write_text(pyproject_toml, encoding="utf-8", newline="\n")
    return pkg_dir


def _render_pyproject_toml(package_name: str) -> str:
    dist_name = package_name.replace("_", "-")
    lines = [
        "[build-system]",
        'requires = ["setuptools>=68"]',
        'build-backend = "setuptools.build_meta"',
        "",
        "[project]",
        f'name = "{dist_name}"',
        'version = "0.1.0"',
        f'description = "Auto-generated Vivarium Python SDK for {package_name}."',
        'requires-python = ">=3.11"',
        "",
        "[tool.setuptools.packages.find]",
        'where = ["."]',
        f'include = ["{package_name}*"]',
        "",
        "[tool.setuptools.package-data]",
        f'"{package_name}" = ["py.typed", "*.pyi"]',
    ]
    return "\n".join(lines) + "\n"


def _descriptor_uses_any(type_desc: dict[str, Any] | None) -> bool:
    if type_desc is None:
        return False
    if str(type_desc.get("kind")) == "any":
        return True
    return _descriptor_uses_any(type_desc.get("elementType"))


def _py_type_annotation(type_desc: dict[str, Any] | None) -> str:
    if type_desc is None:
        return "None"

    kind = str(type_desc["kind"])
    nullable = bool(type_desc.get("nullable", False))

    if kind == "bool":
        base = "bool"
    elif kind == "int":
        base = "int"
    elif kind == "float":
        base = "float"
    elif kind == "str":
        base = "str"
    elif kind == "tensor_ref":
        base = "TensorRef"
    elif kind in ("dto", "enum"):
        base = str(type_desc["targetName"])
    elif kind == "array":
        elem = _py_type_annotation(type_desc.get("elementType"))
        base = f"list[{elem}]"
    elif kind == "dict":
        val = _py_type_annotation(type_desc.get("elementType"))
        base = f"dict[str, {val}]"
    else:
        base = "Any"

    if nullable and base != "Any":
        return f"{base} | None"
    return base


def _to_wire_expr(expr: str, type_desc: dict[str, Any]) -> str:
    kind = str(type_desc["kind"])
    nullable = bool(type_desc.get("nullable", False))

    if kind in ("bool", "int", "float", "str", "any"):
        return expr

    if kind == "enum":
        core = f"int({expr})"
    elif kind in ("tensor_ref", "dto"):
        core = f"{expr}.to_wire()"
    elif kind == "array":
        elem_desc = type_desc.get("elementType") or {"kind": "any"}
        inner = _to_wire_expr("_item", elem_desc)
        core = f"[{inner} for _item in {expr}]"
    elif kind == "dict":
        val_desc = type_desc.get("elementType") or {"kind": "any"}
        inner = _to_wire_expr("_v", val_desc)
        core = f"{{str(_k): {inner} for _k, _v in {expr}.items()}}"
    else:
        core = expr

    if nullable:
        return f"(None if {expr} is None else {core})"
    return core


def _from_wire_expr(expr: str, type_desc: dict[str, Any]) -> str:
    kind = str(type_desc["kind"])
    nullable = bool(type_desc.get("nullable", False))

    if kind == "bool":
        core = f"bool({expr})"
    elif kind == "int":
        core = f"int({expr})"
    elif kind == "float":
        core = f"float({expr})"
    elif kind == "str":
        core = f"str({expr})"
    elif kind == "enum":
        target = str(type_desc["targetName"])
        core = f"{target}(int({expr}))"
    elif kind == "tensor_ref":
        core = f"TensorRef.from_wire({expr})"
    elif kind == "dto":
        target = str(type_desc["targetName"])
        core = f"{target}.from_wire({expr})"
    elif kind == "array":
        elem_desc = type_desc.get("elementType") or {"kind": "any"}
        inner = _from_wire_expr("_item", elem_desc)
        core = f"[{inner} for _item in {expr}]"
    elif kind == "dict":
        val_desc = type_desc.get("elementType") or {"kind": "any"}
        inner = _from_wire_expr("_v", val_desc)
        core = f"{{str(_k): {inner} for _k, _v in {expr}.items()}}"
    else:
        core = expr

    if nullable:
        return f"(None if {expr} is None else {core})"
    return core


def _sanitize_doc_text(text: str | None) -> str:
    raw = (text or "").strip()
    if not raw:
        return ""
    return (
        raw.replace("\r\n", "\n")
        .replace("\r", "\n")
        .replace("\\", "\\\\")
        .replace('"""', "'''")
    )


def _wrap_prefixed_entry(
    first_prefix: str,
    cont_prefix: str,
    head: str | None,
    body: str,
    max_col: int = 94,
) -> list[str]:
    safe_body = _sanitize_doc_text(body)
    paragraphs = [p.strip() for p in safe_body.splitlines() if p.strip()]
    joined = " ".join(paragraphs)
    if head is None:
        if not joined:
            return []
        width = max(40, max_col - len(first_prefix))
        wrapped: list[str] = []
        _wrap_line(joined, width, wrapped)
        out: list[str] = []
        for idx, ln in enumerate(wrapped):
            prefix = first_prefix if idx == 0 else cont_prefix
            full = f"{prefix}{ln}"
            out.append(full if len(full) <= 100 else f"{full}  # noqa: E501")
        return out

    if not joined:
        full_head = f"{first_prefix}{head}"
        return [full_head if len(full_head) <= 100 else f"{full_head}  # noqa: E501"]

    words = [w for w in joined.split(" ") if w]
    single = f"{first_prefix}{head} {joined}"
    if len(single) <= max_col:
        return [single]

    if len(first_prefix) + len(head) + 1 + len(words[0]) > max_col:
        full_head = f"{first_prefix}{head}"
        out = [full_head if len(full_head) <= 100 else f"{full_head}  # noqa: E501"]
        width = max(40, max_col - len(cont_prefix))
        wrapped = []
        _wrap_line(joined, width, wrapped)
        for ln in wrapped:
            full = f"{cont_prefix}{ln}"
            out.append(full if len(full) <= 100 else f"{full}  # noqa: E501")
        return out

    out = []
    current = f"{first_prefix}{head}"
    for word in words:
        if len(current) + 1 + len(word) <= max_col:
            current = f"{current} {word}"
        else:
            out.append(current if len(current) <= 100 else f"{current}  # noqa: E501")
            current = f"{cont_prefix}{word}"
    out.append(current if len(current) <= 100 else f"{current}  # noqa: E501")
    return out


def _format_google_docstring(
    summary: str | None,
    sections: list[tuple[str, list[tuple[str | None, str]]]],
    indent: str,
) -> list[str]:
    safe_summary = _sanitize_doc_text(summary)
    body_lines: list[str] = []
    if safe_summary:
        width = max(40, 94 - len(indent))
        wrapped: list[str] = []
        for raw_line in safe_summary.splitlines():
            clean = raw_line.strip()
            if clean:
                _wrap_line(clean, width, wrapped)
        for ln in wrapped:
            full = f"{indent}{ln}"
            body_lines.append(full if len(full) <= 100 else f"{full}  # noqa: E501")

    for title, entries in sections:
        if not entries:
            continue
        if body_lines:
            body_lines.append("")
        body_lines.append(f"{indent}{title}:")
        first_prefix = f"{indent}    "
        cont_prefix = f"{indent}        "
        for head, text in entries:
            body_lines.extend(_wrap_prefixed_entry(first_prefix, cont_prefix, head, text, 94))

    if not body_lines:
        return []
    if (
        len(body_lines) == 1
        and not body_lines[0].endswith('"')
        and (len(body_lines[0]) + 6) <= 98
    ):
        return [f'{indent}"""{body_lines[0][len(indent):]}"""']
    return [f'{indent}"""', *body_lines, f'{indent}"""']


def _format_docstring(summary: str | None, indent: str) -> list[str]:
    return _format_google_docstring(summary, [], indent)


def _append_field_decl(
    lines: list[str],
    fname: str,
    ann: str,
    default_literal: str | None,
) -> None:
    if default_literal is None:
        single = f"    {fname}: {ann}"
        if len(single) <= 100:
            lines.append(single)
        else:
            lines.append(f"    {fname}: (")
            lines.append(f"        {ann}")
            lines.append("    )")
        return

    single_field = f"    {fname}: {ann} = {default_literal}"
    if len(single_field) <= 100:
        lines.append(single_field)
    elif default_literal != "..." and len(f"    {fname}: {ann} = (") <= 100:
        lines.append(f"    {fname}: {ann} = (")
        lines.append(f"        {default_literal}")
        lines.append("    )")
    elif len(f"    ) = {default_literal}") <= 100:
        lines.append(f"    {fname}: (")
        lines.append(f"        {ann}")
        lines.append(f"    ) = {default_literal}")
    else:
        lines.append(f"    {fname}: (")
        lines.append(f"        {ann}")
        lines.append("    ) = (")
        lines.append(f"        {default_literal}")
        lines.append("    )")


def _append_if_is_none_lines(lines: list[str], expr: str, indent: str) -> None:
    single = f"{indent}if {expr} is None"
    if len(single) <= 100:
        lines.append(single)
        return
    wrapped = f"{indent}    {expr}"
    lines.append(f"{indent}if (")
    lines.append(wrapped if len(wrapped) <= 100 else f"{wrapped}  # noqa: E501")
    lines.append(f"{indent}    is None")
    lines.append(f"{indent})")


def _append_for_item_lines(lines: list[str], expr: str, indent: str) -> None:
    single = f"{indent}    for _item in {expr}"
    if len(single) <= 100:
        lines.append(single)
        return
    wrapped = f"{indent}        {expr}"
    lines.append(f"{indent}    for _item in (")
    lines.append(wrapped if len(wrapped) <= 100 else f"{wrapped}  # noqa: E501")
    lines.append(f"{indent}    )")


def _append_for_dict_items_lines(lines: list[str], expr: str, indent: str) -> None:
    single = f"{indent}    for _k, _v in {expr}.items()"
    if len(single) <= 100:
        lines.append(single)
        return
    wrapped_with_items = f"{indent}        {expr}.items()"
    lines.append(f"{indent}    for _k, _v in (")
    if len(wrapped_with_items) <= 100:
        lines.append(wrapped_with_items)
    else:
        wrapped_expr = f"{indent}        {expr}"
        lines.append(wrapped_expr if len(wrapped_expr) <= 100 else f"{wrapped_expr}  # noqa: E501")
        lines.append(f"{indent}        .items()")
    lines.append(f"{indent}    )")


def _render_to_wire_lines(expr: str, type_desc: dict[str, Any], indent: str) -> list[str]:
    single = _to_wire_expr(expr, type_desc)
    if len(indent) + len(single) <= 100:
        return [f"{indent}{single}"]

    if bool(type_desc.get("nullable", False)):
        non_null = dict(type_desc)
        non_null["nullable"] = False
        non_null_single = _to_wire_expr(expr, non_null)
        lines = [f"{indent}None"]
        _append_if_is_none_lines(lines, expr, indent)
        if len(indent) + 5 + len(non_null_single) <= 100:
            lines.append(f"{indent}else {non_null_single}")
        else:
            core_lines = _render_to_wire_lines(expr, non_null, indent)
            first_core = core_lines[0][len(indent) :]
            if len(indent) + 5 + len(first_core) <= 100:
                lines.append(f"{indent}else {first_core}")
                lines.extend(core_lines[1:])
            else:
                lines.append(f"{indent}else (")
                lines.extend(_render_to_wire_lines(expr, non_null, indent + "    "))
                lines.append(f"{indent})")
        return lines

    kind = str(type_desc["kind"])
    elem_desc = type_desc.get("elementType") or {"kind": "any"}
    if kind == "array":
        lines = [f"{indent}["]
        lines.extend(_render_to_wire_lines("_item", elem_desc, indent + "    "))
        _append_for_item_lines(lines, expr, indent)
        lines.append(f"{indent}]")
        return lines

    if kind == "dict":
        inner_single = _to_wire_expr("_v", elem_desc)
        lines = [f"{indent}{{"]
        if len(indent) + 13 + len(inner_single) <= 100:
            lines.append(f"{indent}    str(_k): {inner_single}")
        else:
            lines.append(f"{indent}    str(_k): (")
            lines.extend(_render_to_wire_lines("_v", elem_desc, indent + "        "))
            lines.append(f"{indent}    )")
        _append_for_dict_items_lines(lines, expr, indent)
        lines.append(f"{indent}}}")
        return lines

    if kind == "enum":
        return [f"{indent}int(", f"{indent}    {expr}", f"{indent})"]

    return [f"{indent}{single}"]


def _render_from_wire_lines(expr: str, type_desc: dict[str, Any], indent: str) -> list[str]:
    single = _from_wire_expr(expr, type_desc)
    if len(indent) + len(single) <= 100:
        return [f"{indent}{single}"]

    if bool(type_desc.get("nullable", False)):
        non_null = dict(type_desc)
        non_null["nullable"] = False
        non_null_single = _from_wire_expr(expr, non_null)
        lines = [f"{indent}None"]
        _append_if_is_none_lines(lines, expr, indent)
        if len(indent) + 5 + len(non_null_single) <= 100:
            lines.append(f"{indent}else {non_null_single}")
        else:
            core_lines = _render_from_wire_lines(expr, non_null, indent)
            first_core = core_lines[0][len(indent) :]
            if len(indent) + 5 + len(first_core) <= 100:
                lines.append(f"{indent}else {first_core}")
                lines.extend(core_lines[1:])
            else:
                lines.append(f"{indent}else (")
                lines.extend(_render_from_wire_lines(expr, non_null, indent + "    "))
                lines.append(f"{indent})")
        return lines

    kind = str(type_desc["kind"])
    elem_desc = type_desc.get("elementType") or {"kind": "any"}
    if kind == "array":
        lines = [f"{indent}["]
        lines.extend(_render_from_wire_lines("_item", elem_desc, indent + "    "))
        _append_for_item_lines(lines, expr, indent)
        lines.append(f"{indent}]")
        return lines

    if kind == "dict":
        inner_single = _from_wire_expr("_v", elem_desc)
        lines = [f"{indent}{{"]
        if len(indent) + 13 + len(inner_single) <= 100:
            lines.append(f"{indent}    str(_k): {inner_single}")
        else:
            lines.append(f"{indent}    str(_k): (")
            lines.extend(_render_from_wire_lines("_v", elem_desc, indent + "        "))
            lines.append(f"{indent}    )")
        _append_for_dict_items_lines(lines, expr, indent)
        lines.append(f"{indent}}}")
        return lines

    if kind == "dto":
        target = str(type_desc["targetName"])
        return [f"{indent}{target}.from_wire(", f"{indent}    {expr}", f"{indent})"]

    if kind == "tensor_ref":
        return [f"{indent}TensorRef.from_wire(", f"{indent}    {expr}", f"{indent})"]

    if kind == "enum":
        target = str(type_desc["targetName"])
        return [f"{indent}{target}(", f"{indent}    int({expr})", f"{indent})"]

    if kind in ("bool", "int", "float", "str"):
        return [f"{indent}{kind}(", f"{indent}    {expr}", f"{indent})"]

    return [f"{indent}{single}"]


def _append_method_header(
    lines: list[str],
    action: str,
    sig_parts: list[tuple[str, str | None, str | None]],
    ret_ann: str,
    *,
    trailing_ellipsis: bool,
    is_async: bool = False,
) -> None:
    def_kw = "async def" if is_async else "def"
    suffix = ": ..." if trailing_ellipsis else ":"
    formatted_parts: list[str] = []
    for name, ann, dlit in sig_parts:
        if ann is None:
            formatted_parts.append(name)
        elif dlit is None:
            formatted_parts.append(f"{name}: {ann}")
        else:
            formatted_parts.append(f"{name}: {ann} = {dlit}")

    single = f"    {def_kw} {action}({', '.join(formatted_parts)}) -> {ret_ann}{suffix}"
    if len(single) <= 98:
        lines.append(single)
        return
    open_header = f"    {def_kw} {action}("
    lines.append(open_header if len(open_header) <= 100 else f"{open_header}  # noqa: E501")
    for (name, ann, dlit), formatted in zip(sig_parts, formatted_parts, strict=True):
        single_param = f"        {formatted},"
        if len(single_param) <= 100 or ann is None:
            lines.append(single_param)
        elif dlit is None:
            open_param = f"        {name}: ("
            lines.append(open_param if len(open_param) <= 100 else f"{open_param}  # noqa: E501")
            lines.append(f"            {ann}")
            lines.append("        ),")
        elif len(f"        {name}: {ann} = (") <= 100:
            lines.append(f"        {name}: {ann} = (")
            lines.append(f"            {dlit}")
            lines.append("        ),")
        elif len(f"        ) = {dlit},") <= 100:
            open_param = f"        {name}: ("
            lines.append(open_param if len(open_param) <= 100 else f"{open_param}  # noqa: E501")
            lines.append(f"            {ann}")
            lines.append(f"        ) = {dlit},")
        else:
            open_param = f"        {name}: ("
            lines.append(open_param if len(open_param) <= 100 else f"{open_param}  # noqa: E501")
            lines.append(f"            {ann}")
            lines.append("        ) = (")
            lines.append(f"            {dlit}")
            lines.append("        ),")
    ret_line = f"    ) -> {ret_ann}{suffix}"
    if len(ret_line) <= 100:
        lines.append(ret_line)
    else:
        lines.append("    ) -> (")
        lines.append(f"        {ret_ann}")
        lines.append(f"    ){suffix}")


def _render_types_modules(schema: dict[str, Any]) -> tuple[str, str, list[str]]:
    enums: list[dict[str, Any]] = list(schema.get("enums") or [])
    dtos: list[dict[str, Any]] = list(schema.get("dtos") or [])

    py_lines: list[str] = [
        '"""Auto-generated Vivarium DTOs and Enums."""',
        "",
        "from __future__ import annotations",
        "",
    ]
    pyi_lines: list[str] = []

    if dtos:
        py_lines.append("from dataclasses import dataclass")
        pyi_lines.append("from dataclasses import dataclass")
    if enums:
        py_lines.append("from enum import IntEnum")
        pyi_lines.append("from enum import IntEnum")

    py_lines.extend(["from typing import Any", "", "from ._shm import TensorRef"])
    pyi_lines.extend(["from typing import Any", "", "from ._shm import TensorRef as TensorRef"])

    exported: list[str] = []

    for enum_def in enums:
        ename = str(enum_def["name"])
        exported.append(ename)
        members = list(enum_def.get("members") or [])
        mem_attr_entries: list[tuple[str | None, str]] = [
            (f"{mem['name']}:", str(mem["summary"]))
            for mem in members
            if str(mem.get("summary") or "").strip()
        ]
        enum_sections: list[tuple[str, list[tuple[str | None, str]]]] = (
            [("Attributes", mem_attr_entries)] if mem_attr_entries else []
        )
        doc = _format_google_docstring(enum_def.get("summary"), enum_sections, "    ")
        py_lines.extend(["", "", f"class {ename}(IntEnum):"])
        pyi_lines.extend(["", f"class {ename}(IntEnum):"])
        py_lines.extend(doc)
        pyi_lines.extend(doc)
        if not members:
            py_lines.append("    pass")
            if not doc:
                pyi_lines.append("    ...")
        for mem in members:
            mname = str(mem["name"])
            mval = int(mem["value"])
            py_lines.append(f"    {mname} = {mval}")
            pyi_lines.append(f"    {mname} = {mval}")
            mdoc = _format_docstring(mem.get("summary"), "    ")
            py_lines.extend(mdoc)
            pyi_lines.extend(mdoc)

    for dto_def in dtos:
        dname = str(dto_def["name"])
        exported.append(dname)
        fields: list[dict[str, Any]] = sorted(
            dto_def.get("fields") or [], key=lambda f: 1 if f.get("hasDefault") else 0
        )

        dto_summary = str(dto_def.get("summary") or "").strip()
        if not dto_summary:
            dto_summary = (
                f"Data transfer object ``{dname}``."
                if len(dname) <= 48
                else "Data transfer object."
            )
        attr_entries: list[tuple[str | None, str]] = []
        for fld in fields:
            fname = _sanitize_py_ident(str(fld["pythonName"]), avoid_self=True)
            wname = str(fld["wireName"])
            fsum = str(fld.get("summary") or "").strip()
            if not fsum:
                fsum = f"Field ``{wname}``." if len(wname) <= 48 else "Field value."
            attr_entries.append((f"{fname}:", fsum))
        dto_sections: list[tuple[str, list[tuple[str | None, str]]]] = (
            [("Attributes", attr_entries)] if attr_entries else []
        )
        doc = _format_google_docstring(dto_summary, dto_sections, "    ")

        py_lines.extend(["", "", "@dataclass(frozen=True, slots=True)", f"class {dname}:"])
        pyi_lines.extend(["", "@dataclass(frozen=True, slots=True)", f"class {dname}:"])
        py_lines.extend(doc)
        pyi_lines.extend(doc)

        for fld in fields:
            fname = _sanitize_py_ident(str(fld["pythonName"]), avoid_self=True)
            ann = _py_type_annotation(fld["type"])
            if fld.get("hasDefault"):
                default_lit = str(fld.get("defaultPythonLiteral") or "None")
                _append_field_decl(py_lines, fname, ann, default_lit)
                _append_field_decl(pyi_lines, fname, ann, "...")
            else:
                _append_field_decl(py_lines, fname, ann, None)
                _append_field_decl(pyi_lines, fname, ann, None)
            fdoc = _format_docstring(fld.get("summary"), "    ")
            py_lines.extend(fdoc)
            pyi_lines.extend(fdoc)

        to_wire_doc = _format_google_docstring(
            "Serializes this object into a JSON-RPC wire dictionary.",
            [("Returns", [(None, "Dictionary keyed by camelCase wire property names.")])],
            "        ",
        )
        py_lines.extend(["", "    def to_wire(self) -> dict[str, Any]:"])
        py_lines.extend(to_wire_doc)
        pyi_lines.append("    def to_wire(self) -> dict[str, Any]:")
        pyi_lines.extend(to_wire_doc)
        if not fields:
            py_lines.append("        return {}")
        else:
            py_lines.append("        return {")
            for fld in fields:
                fname = _sanitize_py_ident(str(fld["pythonName"]), avoid_self=True)
                wname = str(fld["wireName"])
                conv = _to_wire_expr(f"self.{fname}", fld["type"])
                single_entry = f'            "{wname}": {conv},'
                if len(single_entry) <= 100:
                    py_lines.append(single_entry)
                else:
                    open_key = f'            "{wname}": ('
                    py_lines.append(
                        open_key if len(open_key) <= 100 else f"{open_key}  # noqa: E501"
                    )
                    py_lines.extend(
                        _render_to_wire_lines(f"self.{fname}", fld["type"], "                ")
                    )
                    py_lines.append("            ),")
            py_lines.append("        }")

        from_wire_doc = _format_google_docstring(
            "Deserializes an instance from a JSON-RPC wire dictionary.",
            [
                ("Args", [("raw:", "Dictionary keyed by camelCase wire property names.")]),
                (
                    "Returns",
                    [
                        (
                            None,
                            f"Decoded ``{dname}`` instance."
                            if len(dname) <= 48
                            else "Decoded DTO instance.",
                        )
                    ],
                ),
            ],
            "        ",
        )
        py_lines.extend(["", "    @classmethod"])
        _append_from_wire_header(py_lines, dname, trailing_ellipsis=False)
        py_lines.extend(from_wire_doc)
        pyi_lines.append("    @classmethod")
        _append_from_wire_header(pyi_lines, dname, trailing_ellipsis=False)
        pyi_lines.extend(from_wire_doc)
        if not fields:
            py_lines.append("        _ = raw")
            py_lines.append("        return cls()")
        else:
            arg_lines: list[str] = []
            for fld in fields:
                fname = _sanitize_py_ident(str(fld["pythonName"]), avoid_self=True)
                wname = str(fld["wireName"])
                tdesc = fld["type"]
                default_lit = str(fld.get("defaultPythonLiteral") or "None")
                if fld.get("hasDefault") and default_lit != "None":
                    val_expr = _from_wire_expr(f'raw["{wname}"]', tdesc)
                    single_arg = f'{fname}=({default_lit} if "{wname}" not in raw else {val_expr}),'
                    if 12 + len(single_arg) <= 100:
                        arg_lines.append(f"            {single_arg}")
                    else:
                        open_arg = f"            {fname}=("
                        arg_lines.append(
                            open_arg if len(open_arg) <= 100 else f"{open_arg}  # noqa: E501"
                        )
                        arg_lines.append(f"                {default_lit}")
                        cond_line = f'                if "{wname}" not in raw'
                        if len(cond_line) <= 100:
                            arg_lines.append(cond_line)
                        else:
                            wname_line = f'                    "{wname}"'
                            arg_lines.append("                if (")
                            arg_lines.append(
                                wname_line
                                if len(wname_line) <= 100
                                else f"{wname_line}  # noqa: E501"
                            )
                            arg_lines.append("                    not in raw")
                            arg_lines.append("                )")
                        if 21 + len(val_expr) <= 100:
                            arg_lines.append(f"                else {val_expr}")
                        else:
                            arg_lines.append("                else (")
                            arg_lines.extend(
                                _render_from_wire_lines(
                                    f'raw["{wname}"]', tdesc, "                    "
                                )
                            )
                            arg_lines.append("                )")
                        arg_lines.append("            ),")
                elif bool(tdesc.get("nullable")):
                    raw_var = f"_raw_{fname}"
                    raw_assign = f'        {raw_var} = raw.get("{wname}")'
                    if len(raw_assign) <= 100:
                        py_lines.append(raw_assign)
                    else:
                        py_lines.append(f"        {raw_var} = raw.get(")
                        py_lines.append(f'            "{wname}"')
                        py_lines.append("        )")
                    conv = _from_wire_expr(raw_var, tdesc)
                    single_arg = f"            {fname}={conv},"
                    if len(single_arg) <= 100:
                        arg_lines.append(single_arg)
                    else:
                        open_arg = f"            {fname}=("
                        arg_lines.append(
                            open_arg if len(open_arg) <= 100 else f"{open_arg}  # noqa: E501"
                        )
                        arg_lines.extend(
                            _render_from_wire_lines(raw_var, tdesc, "                ")
                        )
                        arg_lines.append("            ),")
                else:
                    conv = _from_wire_expr(f'raw["{wname}"]', tdesc)
                    single_arg = f"            {fname}={conv},"
                    if len(single_arg) <= 100:
                        arg_lines.append(single_arg)
                    else:
                        open_arg = f"            {fname}=("
                        arg_lines.append(
                            open_arg if len(open_arg) <= 100 else f"{open_arg}  # noqa: E501"
                        )
                        arg_lines.extend(
                            _render_from_wire_lines(
                                f'raw["{wname}"]', tdesc, "                "
                            )
                        )
                        arg_lines.append("            ),")
            py_lines.append("        return cls(")
            py_lines.extend(arg_lines)
            py_lines.append("        )")

    all_names = sorted(["TensorRef", *exported])
    py_lines.extend(["", ""])
    _append_all_list(py_lines, all_names)
    py_lines.append("")
    pyi_lines.append("")
    return "\n".join(py_lines), "\n".join(pyi_lines), exported


def _render_init_modules(
    *,
    pkg_name: str,
    env_prefix: str,
    app_folder: str,
    schema: dict[str, Any],
    exported_type_names: list[str],
) -> tuple[str, str]:
    sorted_types = sorted(exported_type_names, key=_isort_key)
    methods: list[dict[str, Any]] = list(schema.get("methods") or [])
    by_ns: dict[str, list[dict[str, Any]]] = defaultdict(list)
    any_in_stub = False

    for m in methods:
        raw_ns = str(m.get("namespace") or "")
        ns = _sanitize_py_ident(raw_ns if raw_ns.strip() else "core")
        by_ns[ns].append(m)
        if _descriptor_uses_any(m.get("returnType")) or any(
            _descriptor_uses_any(p.get("type")) for p in (m.get("parameters") or [])
        ):
            any_in_stub = True

    py_lines: list[str] = [
        f'"""Auto-generated Vivarium Python SDK for ``{pkg_name}``."""',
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
    ]

    pyi_lines: list[str] = ["import os"]
    if any_in_stub:
        pyi_lines.append("from typing import Any")

    pyi_lines.extend(
        [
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
        ]
    )

    _append_types_import(py_lines, sorted_types)
    _append_types_import(pyi_lines, sorted_types)

    py_lines.extend(
        [
            "",
            f'PACKAGE_NAME = "{pkg_name}"',
            f'ENV_PREFIX = "{env_prefix}"',
            f'APP_FOLDER_NAME = "{app_folder}"',
        ]
    )
    pyi_lines.extend(
        [
            "",
            "PACKAGE_NAME: str",
            "ENV_PREFIX: str",
            "APP_FOLDER_NAME: str",
        ]
    )

    ns_class_names: list[tuple[str, str]] = []
    async_ns_class_names: list[tuple[str, str]] = []
    for is_async in (False, True):
        for ns in sorted(by_ns.keys()):
            base_cls = "".join(p[0].upper() + p[1:] for p in ns.split("_") if p) + "Namespace"
            cls_name = f"Async{base_cls}" if is_async else base_cls
            client_type = "AsyncBaseVivariumClient" if is_async else "BaseVivariumClient"
            await_prefix = "await " if is_async else ""
            if is_async:
                async_ns_class_names.append((ns, cls_name))
            else:
                ns_class_names.append((ns, cls_name))

            doc_prefix = "Async o" if is_async else "O"
            ns_doc = _format_docstring(
                f"{doc_prefix}perations under the ``{ns}`` CQRS namespace.", "    "
            )
            ns_init_doc = _format_google_docstring(
                "Initializes the namespace proxy.",
                [("Args", [("client:", f"Owning :class:`{client_type}` instance.")])],
                "        ",
            )
            py_lines.extend(["", "", f"class {cls_name}:"])
            py_lines.extend(ns_doc)
            py_lines.extend(
                [
                    "",
                    f"    def __init__(self, client: {client_type}) -> None:",
                    *ns_init_doc,
                    "        self._client = client",
                ]
            )
            pyi_lines.extend(["", f"class {cls_name}:"])
            pyi_lines.extend(ns_doc)
            pyi_lines.extend(
                [
                    f"    def __init__(self, client: {client_type}) -> None:",
                    *ns_init_doc,
                ]
            )

            for m in by_ns[ns]:
                action = _sanitize_py_ident(str(m["actionName"]))
                wire_method = str(m["method"])
                kind = str(m["kind"])
                params: list[dict[str, Any]] = list(m.get("parameters") or [])
                ret_desc: dict[str, Any] | None = m.get("returnType")
                ret_ann = _py_type_annotation(ret_desc)

                sig_parts: list[tuple[str, str | None, str | None]] = [("self", None, None)]
                if params:
                    sig_parts.append(("*", None, None))
                    for p in params:
                        pname = _sanitize_py_ident(str(p["pythonName"]), avoid_self=True)
                        pann = _py_type_annotation(p["type"])
                        if p.get("hasDefault"):
                            dlit = str(p.get("defaultPythonLiteral") or "None")
                            sig_parts.append((pname, pann, dlit))
                        else:
                            sig_parts.append((pname, pann, None))

                m_summary = str(m.get("summary") or "").strip()
                if not m_summary:
                    m_summary = (
                        f"Invokes the ``{wire_method}`` {kind} RPC."
                        if len(wire_method) <= 48
                        else f"Invokes this {kind} RPC endpoint."
                    )
                m_sections: list[tuple[str, list[tuple[str | None, str]]]] = []
                if params:
                    p_entries: list[tuple[str | None, str]] = []
                    for p in params:
                        pname = _sanitize_py_ident(str(p["pythonName"]), avoid_self=True)
                        wname = str(p["wireName"])
                        psum = str(p.get("summary") or "").strip()
                        if not psum:
                            psum = (
                                f"Parameter ``{wname}``."
                                if len(wname) <= 48
                                else "Parameter value."
                            )
                        p_entries.append((f"{pname}:", psum))
                    m_sections.append(("Args", p_entries))
                if ret_desc is not None:
                    rsum = str(m.get("returnSummary") or "").strip()
                    if not rsum:
                        rsum = "Decoded RPC response payload."
                    r_head = f"{ret_ann}:" if len(ret_ann) <= 48 else None
                    m_sections.append(("Returns", [(r_head, rsum)]))
                m_sections.append(
                    (
                        "Raises",
                        [
                            ("VivariumValidationError:", "If domain validation fails (-32002)."),
                            ("VivariumInvalidParamsError:", "If wire parameters are invalid."),
                            ("VivariumCancelledError:", "If the call is cancelled (-32003)."),
                            ("VivariumRpcError:", "If the host returns another JSON-RPC error."),
                        ],
                    )
                )
                doc = _format_google_docstring(m_summary, m_sections, "        ")
                py_lines.append("")
                _append_method_header(
                    py_lines,
                    action,
                    sig_parts,
                    ret_ann,
                    trailing_ellipsis=False,
                    is_async=is_async,
                )
                py_lines.extend(doc)

                _append_method_header(
                    pyi_lines,
                    action,
                    sig_parts,
                    ret_ann,
                    trailing_ellipsis=(len(doc) == 0),
                    is_async=is_async,
                )
                pyi_lines.extend(doc)

                if not params:
                    py_lines.append("        payload: dict[str, Any] = {}")
                else:
                    py_lines.append("        payload: dict[str, Any] = {")
                    for p in params:
                        pname = _sanitize_py_ident(str(p["pythonName"]), avoid_self=True)
                        wname = str(p["wireName"])
                        conv = _to_wire_expr(pname, p["type"])
                        single_entry = f'            "{wname}": {conv},'
                        if len(single_entry) <= 100:
                            py_lines.append(single_entry)
                        else:
                            open_key = f'            "{wname}": ('
                            py_lines.append(
                                open_key if len(open_key) <= 100 else f"{open_key}  # noqa: E501"
                            )
                            py_lines.extend(
                                _render_to_wire_lines(pname, p["type"], "                ")
                            )
                            py_lines.append("            ),")
                    py_lines.append("        }")

                has_ret = ret_desc is not None
                if kind == "query":
                    call_stmt = f'{await_prefix}self._client._call_query("{wire_method}", payload)'
                else:
                    has_res_lit = "True" if has_ret else "False"
                    call_stmt = (
                        f'{await_prefix}self._client._call_command("{wire_method}", payload, '
                        f"has_result={has_res_lit})"
                    )

                if not has_ret or ret_desc is None:
                    single_call = f"        {call_stmt}"
                    if len(single_call) <= 100:
                        py_lines.append(single_call)
                    elif kind == "query":
                        py_lines.append(f"        {await_prefix}self._client._call_query(")
                        py_lines.append(f'            "{wire_method}",')
                        py_lines.append("            payload,")
                        py_lines.append("        )")
                    else:
                        py_lines.append(f"        {await_prefix}self._client._call_command(")
                        py_lines.append(f'            "{wire_method}",')
                        py_lines.append("            payload,")
                        py_lines.append("            has_result=False,")
                        py_lines.append("        )")
                else:
                    single_assign = f"        raw_res = {call_stmt}"
                    if len(single_assign) <= 100:
                        py_lines.append(single_assign)
                    elif kind == "query":
                        call_q = f"        raw_res = {await_prefix}self._client._call_query("
                        py_lines.append(call_q)
                        py_lines.append(f'            "{wire_method}",')
                        py_lines.append("            payload,")
                        py_lines.append("        )")
                    else:
                        py_lines.append(
                            f"        raw_res = {await_prefix}self._client._call_command("
                        )
                        py_lines.append(f'            "{wire_method}",')
                        py_lines.append("            payload,")
                        py_lines.append("            has_result=True,")
                        py_lines.append("        )")
                    conv_ret = _from_wire_expr("raw_res", ret_desc)
                    single_ret = f"        return {conv_ret}"
                    if len(single_ret) <= 100:
                        py_lines.append(single_ret)
                    else:
                        py_lines.append("        return (")
                        py_lines.extend(
                            _render_from_wire_lines("raw_res", ret_desc, "            ")
                        )
                        py_lines.append("        )")

    sync_attr_entries: list[tuple[str | None, str]] = [
        (f"{ns}:", f"Operations under the ``{ns}`` CQRS namespace.") for ns, _ in ns_class_names
    ]
    sync_client_doc = _format_google_docstring(
        f"Typed synchronous client for ``{pkg_name}``.",
        [("Attributes", sync_attr_entries)] if sync_attr_entries else [],
        "    ",
    )
    client_init_doc = _format_google_docstring(
        "Initializes the typed client.",
        [
            (
                "Args",
                [
                    ("transport:", "Connected :class:`SyncRpcTransport` instance."),
                    (
                        "default_timeout:",
                        "Optional default RPC timeout in seconds applied to outgoing calls.",
                    ),
                ],
            )
        ],
        "        ",
    )
    py_lines.extend(["", "", "class AppClient(BaseVivariumClient):"])
    py_lines.extend(sync_client_doc)
    py_lines.extend(
        [
            "",
            "    def __init__(",
            "        self,",
            "        transport: SyncRpcTransport,",
            "        *,",
            "        default_timeout: float | None = None,",
            "    ) -> None:",
            *client_init_doc,
            "        super().__init__(transport, default_timeout=default_timeout)",
        ]
    )
    pyi_lines.extend(["", "class AppClient(BaseVivariumClient):"])
    pyi_lines.extend(sync_client_doc)
    pyi_lines.extend(
        [
            "    def __init__(",
            "        self,",
            "        transport: SyncRpcTransport,",
            "        *,",
            "        default_timeout: float | None = None,",
            "    ) -> None:",
            *client_init_doc,
        ]
    )
    for ns, cls_name in ns_class_names:
        py_lines.append(f"        self.{ns} = {cls_name}(self)")
        pyi_lines.append(f"    {ns}: {cls_name}")

    async_attr_entries: list[tuple[str | None, str]] = [
        (f"{ns}:", f"Async operations under the ``{ns}`` CQRS namespace.")
        for ns, _ in async_ns_class_names
    ]
    async_client_doc = _format_google_docstring(
        f"Typed async client for ``{pkg_name}``.",
        [("Attributes", async_attr_entries)] if async_attr_entries else [],
        "    ",
    )
    py_lines.extend(["", "", "class AsyncAppClient(AsyncBaseVivariumClient):"])
    py_lines.extend(async_client_doc)
    py_lines.extend(
        [
            "",
            "    def __init__(",
            "        self,",
            "        transport: SyncRpcTransport,",
            "        *,",
            "        default_timeout: float | None = None,",
            "    ) -> None:",
            *client_init_doc,
            "        super().__init__(transport, default_timeout=default_timeout)",
        ]
    )
    pyi_lines.extend(["", "class AsyncAppClient(AsyncBaseVivariumClient):"])
    pyi_lines.extend(async_client_doc)
    pyi_lines.extend(
        [
            "    def __init__(",
            "        self,",
            "        transport: SyncRpcTransport,",
            "        *,",
            "        default_timeout: float | None = None,",
            "    ) -> None:",
            *client_init_doc,
        ]
    )
    for ns, cls_name in async_ns_class_names:
        py_lines.append(f"        self.{ns} = {cls_name}(self)")
        pyi_lines.append(f"    {ns}: {cls_name}")

    list_sessions_doc = _format_google_docstring(
        "Discovers live running host sessions on the current machine.",
        [
            (
                "Args",
                [
                    ("pid:", "Optional host process ID filter."),
                    (
                        "window_title:",
                        "Optional substring filter matched against the host window title.",
                    ),
                    (
                        "session_base_dir:",
                        "Optional root directory overriding the OS default discovery path.",
                    ),
                ],
            ),
            (
                "Returns",
                [(None, "Live :class:`SessionRecord` entries sorted newest first.")],
            ),
        ],
        "    ",
    )
    connect_args: list[tuple[str | None, str]] = [
        ("endpoint:", "Optional explicit Named Pipe or Unix Domain Socket path."),
        ("token:", "Optional explicit authentication token."),
        ("pid:", "Optional host process ID filter for session discovery."),
        ("window_title:", "Optional window title substring filter for session discovery."),
        (
            "session_base_dir:",
            "Optional root directory overriding the OS default discovery path.",
        ),
        (
            "default_timeout:",
            "Optional default RPC call timeout in seconds for the returned client.",
        ),
    ]
    connect_raises: list[tuple[str | None, str]] = [
        ("VivariumDiscoveryError:", "If no matching live host session can be found."),
        ("VivariumAuthError:", "If handshake authentication fails (-32001)."),
        ("VivariumProtocolError:", "If the host returns malformed protocol frames."),
        ("VivariumError:", "If establishing the transport connection fails."),
    ]
    connect_summary = (
        "Connects to a running host using explicit endpoint/token arguments, "
        f"``{env_prefix}_*`` environment variables, or live session discovery."
    )
    connect_doc = _format_google_docstring(
        connect_summary,
        [
            ("Args", connect_args),
            ("Returns", [(None, "Connected :class:`AppClient` instance.")]),
            ("Raises", connect_raises),
        ],
        "    ",
    )
    connect_async_doc = _format_google_docstring(
        connect_summary,
        [
            ("Args", connect_args),
            ("Returns", [(None, "Connected :class:`AsyncAppClient` instance.")]),
            ("Raises", connect_raises),
        ],
        "    ",
    )

    py_lines.extend(
        [
            "",
            "",
            "def list_sessions(",
            "    *,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> list[SessionRecord]:",
            *list_sessions_doc,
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
            *connect_doc,
            "    resolved_ep, resolved_token = resolve_connection(",
            "        ENV_PREFIX,",
            "        APP_FOLDER_NAME,",
            "        endpoint=endpoint,",
            "        token=token,",
            "        pid=pid,",
            "        window_title=window_title,",
            "        session_base_dir=session_base_dir,",
            "    )",
            '    if resolved_ep == "stdio":',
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
            *connect_async_doc,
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
            '        if resolved_ep == "stdio":',
            "            return SyncRpcTransport.connect_stdio(resolved_token or None)",
            "        return SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token)",
            "",
            "    transport = await asyncio.to_thread(_connect_blocking)",
            "    return AsyncAppClient(transport, default_timeout=default_timeout)",
        ]
    )

    pyi_lines.extend(
        [
            "",
            "def list_sessions(",
            "    *,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> list[SessionRecord]:",
            *list_sessions_doc,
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
            *connect_doc,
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
            *connect_async_doc,
            "",
        ]
    )

    all_exports = sorted(
        [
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
            *[cls_name for _, cls_name in ns_class_names],
            *[cls_name for _, cls_name in async_ns_class_names],
            *sorted_types,
        ],
        key=_isort_key,
    )
    py_lines.extend(["", ""])
    _append_all_list(py_lines, all_exports)
    py_lines.append("")

    pyi_lines.append("")
    _append_all_list(pyi_lines, all_exports)
    pyi_lines.append("")

    return "\n".join(py_lines), "\n".join(pyi_lines)


def main(argv: list[str] | None = None) -> int:
    """CLI entry point: ``vivarium-codegen --schema vivarium.schema.json --out ./sdk``."""
    parser = argparse.ArgumentParser(
        description="Generate a typed Vivarium Python SDK from vivarium.schema.json."
    )
    parser.add_argument("--schema", required=True, help="Path to vivarium.schema.json")
    parser.add_argument("--out", required=True, help="Output directory for generated package")
    args = parser.parse_args(argv)
    pkg_dir = emit_python_sdk_from_file(args.schema, args.out)
    print(f"Generated Vivarium Python SDK at: {pkg_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
