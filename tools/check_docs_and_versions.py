"""Verify pre-1.0 version consistency and multi-language doc-comment quality.

Checks every layer that exists on the current branch:

1. Version consistency (`0.1.0` packages, `"0.1"` IR/protocol) and absence of stale
   `Vivarium v2` / `2.0.0` references across tracked text files.
2. C99 (`vivarium_ffi.h`) and C++20 (`vivarium.hpp`, generated contract header) Doxygen
   headers, triple-slash style, directional `@param[in|out|in,out]`, `@tparam`, and
   `@return`/`@retval` tags.
3. Python Google-style docstrings on template runtime modules and generated SDK modules.
4. C# XML documentation comments in compiled `Vivarium.xml` and generated `.g.cs`.
5. Go doc comments (`// Package ...` and exported declarations matching `go.dev/doc/comment`).
6. TypeScript TSDoc (`@packageDocumentation`, multi-line `/** ... */`, `@param name -`,
   `@returns`, and no JSDoc `{Type}` annotations).
"""

from __future__ import annotations

import argparse
import ast
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

FORBIDDEN_VERSION_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("stale 'Vivarium v2' label", re.compile(r"(?i)\bvivarium\s+v2\b")),
    ("stale 'JSON IR v2' label", re.compile(r"(?i)\bjson\s+ir\s+v2")),
    ("stale 2.0.0 package version", re.compile(r"\b2\.0\.0(?:-dev)?\b")),
    (
        "stale schemaVersion 2.0",
        re.compile(r"""schemaVersion["']?\s*[:=]\s*["']2\.0["']"""),
    ),
    (
        "stale protocolVersion 2.0",
        re.compile(r"""protocolVersion["']?\s*[:=]\s*["']2\.0["']"""),
    ),
    ("stale v1/v2 comparison prose", re.compile(r"v[12]\s*では")),
)

TEXT_SUFFIXES = frozenset(
    {
        ".rs",
        ".toml",
        ".h",
        ".hpp",
        ".cpp",
        ".c",
        ".cs",
        ".csproj",
        ".go",
        ".ts",
        ".tsx",
        ".js",
        ".mjs",
        ".json",
        ".py",
        ".pyi",
        ".md",
        ".yml",
        ".yaml",
        ".cmake",
        ".txt",
        ".viv",
    }
)


def _strip_line_comments(line: str) -> str:
    return re.sub(r"//.*", "", line)


def _check_versions(root: Path) -> list[str]:
    errors: list[str] = []

    def expect_match(rel: str, pattern: str, label: str) -> None:
        path = root / rel
        if not path.is_file():
            return
        text = path.read_text(encoding="utf-8")
        if not re.search(pattern, text, re.MULTILINE):
            errors.append(f"{rel}: expected {label}")

    expect_match(
        "Cargo.toml",
        r'\[workspace\.package\][\s\S]*?^version\s*=\s*"0\.1\.0"',
        'workspace version "0.1.0"',
    )
    expect_match(
        "crates/vivarium-schema/src/ir.rs",
        r'pub const SCHEMA_VERSION:\s*&str\s*=\s*"0\.1";',
        'SCHEMA_VERSION = "0.1"',
    )
    expect_match(
        "crates/vivarium-core/src/host.rs",
        r'pub const PROTOCOL_VERSION:\s*&str\s*=\s*"0\.1";',
        'PROTOCOL_VERSION = "0.1"',
    )
    expect_match(
        "crates/vivarium-codegen/templates/python/_runtime.py",
        r'PROTOCOL_VERSION\s*=\s*"0\.1"',
        'Python PROTOCOL_VERSION = "0.1"',
    )
    expect_match(
        "bindings/csharp/Vivarium/Vivarium.csproj",
        r"<Version>0\.1\.0</Version>",
        "<Version>0.1.0</Version>",
    )
    expect_match(
        "bindings/cpp/CMakeLists.txt",
        r"project\(VivariumCpp\s+VERSION\s+0\.1\.0\b",
        "VivariumCpp VERSION 0.1.0",
    )
    expect_match(
        "bindings/typescript/package.json",
        r'"version"\s*:\s*"0\.1\.0"',
        '"version": "0.1.0"',
    )
    expect_match(
        "website/package.json",
        r'"version"\s*:\s*"0\.1\.0"',
        '"version": "0.1.0"',
    )

    try:
        listed = subprocess.check_output(
            ["git", "ls-files"], cwd=root, text=True, encoding="utf-8"
        )
        rel_files = [ln.strip() for ln in listed.splitlines() if ln.strip()]
    except (OSError, subprocess.CalledProcessError):
        rel_files = [
            str(p.relative_to(root)).replace("\\", "/")
            for p in root.rglob("*")
            if p.is_file()
        ]

    for rel in rel_files:
        norm = rel.replace("\\", "/")
        if (
            norm == "Cargo.lock"
            or norm.endswith("/Cargo.lock")
            or norm.endswith("package-lock.json")
            or norm == "tools/check_docs_and_versions.py"
        ):
            continue
        path = root / norm
        if not path.is_file():
            continue
        if path.suffix.lower() not in TEXT_SUFFIXES and path.name != "README.md":
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        for lineno, line in enumerate(text.splitlines(), start=1):
            for desc, rx in FORBIDDEN_VERSION_PATTERNS:
                if rx.search(line):
                    # Allow external Cargo dependency constraint lines such as `thiserror = "2.0"`
                    # and JSON-RPC 2.0 protocol literals (neither matches 2.0.0).
                    errors.append(f"{norm}:{lineno}: {desc}: {line.strip()}")

    return errors


# ---------------------------------------------------------------------------
# C99 / C++20 Doxygen checks
# ---------------------------------------------------------------------------


def _extract_doc_block(lines: list[str], decl_idx: int) -> str:
    block: list[str] = []
    i = decl_idx - 1
    while i >= 0:
        stripped = lines[i].strip()
        if stripped.startswith("///"):
            block.append(stripped[3:].strip())
            i -= 1
            continue
        if stripped.startswith("template") and i == decl_idx - 1:
            i -= 1
            continue
        break
    block.reverse()
    return "\n".join(block)


def _split_c_params(param_text: str) -> list[str]:
    text = param_text.strip()
    if not text or text == "void":
        return []
    parts: list[str] = []
    depth = 0
    cur: list[str] = []
    for ch in text:
        if ch in "<([{":
            depth += 1
        elif ch in ">)]}":
            depth = max(0, depth - 1)
        elif ch == "," and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
            continue
        cur.append(ch)
    if cur:
        parts.append("".join(cur).strip())
    names: list[str] = []
    for p in parts:
        p = re.sub(r"=.*$", "", p).strip()
        if not p or p == "...":
            continue
        # Handle function pointer params like `void (*deleter)(...)`
        fp = re.search(r"\(\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", p)
        if fp:
            names.append(fp.group(1))
            continue
        m = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?$", p)
        if m:
            names.append(m.group(1))
    return names


def _check_doc_params_and_return(
    rel: str,
    lineno: int,
    symbol: str,
    doc: str,
    params: list[str],
    expects_return: bool,
    tparams: list[str] | None = None,
) -> list[str]:
    errs: list[str] = []
    if not doc:
        errs.append(f"{rel}:{lineno}: missing /// Doxygen comment on `{symbol}`")
        return errs
    if re.search(r"@param(?!\[(?:in|out|in,out)\])\s+\w+", doc):
        errs.append(
            f"{rel}:{lineno}: `{symbol}` uses bare @param without [in]/[out]/[in,out]"
        )
    doc_params = set(
        re.findall(r"@param\[(?:in|out|in,out)\]\s+([A-Za-z_][A-Za-z0-9_]*)", doc)
    )
    for pname in params:
        if pname not in doc_params:
            errs.append(
                f"{rel}:{lineno}: `{symbol}` missing @param[in|out|in,out] for `{pname}`"
            )
    if tparams:
        doc_tparams = set(re.findall(r"@tparam\s+([A-Za-z_][A-Za-z0-9_]*)", doc))
        for tp in tparams:
            if tp not in doc_tparams:
                errs.append(f"{rel}:{lineno}: `{symbol}` missing @tparam for `{tp}`")
    if expects_return and not re.search(r"@(?:return|retval)\b", doc):
        errs.append(f"{rel}:{lineno}: `{symbol}` missing @return or @retval")
    return errs


def _check_c_header_doxygen(path: Path, rel: str) -> list[str]:
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    errs: list[str] = []

    if "/**" in text or "/*!" in text:
        errs.append(f"{rel}: use triple-slash `///` Doxygen comments (forbid /** and /*!)")
    head = "\n".join(lines[:20])
    if f"@file {path.name}" not in head or "@brief" not in head:
        errs.append(f"{rel}:1: missing leading `/// @file {path.name}` and `/// @brief` block")

    in_cond = False
    in_enum = False
    in_struct = False
    i = 0
    while i < len(lines):
        stripped = lines[i].strip()
        if "@cond" in stripped:
            in_cond = True
            i += 1
            continue
        if "@endcond" in stripped:
            in_cond = False
            i += 1
            continue
        if in_cond:
            i += 1
            continue

        if re.match(r"^typedef\s+enum\b", stripped):
            doc = _extract_doc_block(lines, i)
            if not doc:
                errs.append(f"{rel}:{i + 1}: missing /// Doxygen comment on enum")
            in_enum = True
            i += 1
            continue
        if in_enum:
            if stripped.startswith("}"):
                in_enum = False
            elif stripped and not stripped.startswith("//") and re.match(r"^[A-Z][A-Z0-9_]*", stripped):
                if not _extract_doc_block(lines, i):
                    name = re.match(r"^([A-Z][A-Z0-9_]*)", stripped).group(1)  # type: ignore[union-attr]
                    errs.append(f"{rel}:{i + 1}: missing /// comment on enumerator `{name}`")
            i += 1
            continue

        if re.match(r"^typedef\s+struct\b.*\{", stripped):
            if not _extract_doc_block(lines, i):
                errs.append(f"{rel}:{i + 1}: missing /// Doxygen comment on struct")
            in_struct = True
            i += 1
            continue
        if in_struct:
            if stripped.startswith("}"):
                in_struct = False
            elif stripped and not stripped.startswith("//") and ";" in stripped:
                if not _extract_doc_block(lines, i):
                    errs.append(f"{rel}:{i + 1}: missing /// comment on struct field `{stripped}`")
            i += 1
            continue

        if re.match(r"^typedef\s+struct\s+\w+\s+\w+;", stripped):
            if not _extract_doc_block(lines, i):
                errs.append(f"{rel}:{i + 1}: missing /// comment on opaque handle `{stripped}`")
            i += 1
            continue

        if stripped.startswith("VIVARIUM_FFI_API "):
            doc = _extract_doc_block(lines, i)
            sig_parts = [stripped]
            j = i
            while ");" not in sig_parts[-1] and j + 1 < len(lines):
                j += 1
                sig_parts.append(lines[j].strip())
            sig = " ".join(sig_parts)
            m = re.match(
                r"^VIVARIUM_FFI_API\s+(.+?)\s+([a-zA-Z_][a-zA-Z0-9_]*)\s*\((.*)\)\s*;",
                sig,
            )
            if m:
                ret_ty, fn_name, param_str = m.group(1).strip(), m.group(2), m.group(3)
                params = _split_c_params(param_str)
                expects_ret = ret_ty != "void"
                errs.extend(
                    _check_doc_params_and_return(rel, i + 1, fn_name, doc, params, expects_ret)
                )
            i = j + 1
            continue

        i += 1

    return errs


def _check_cpp_header_doxygen(path: Path, rel: str) -> list[str]:
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    errs: list[str] = []

    if "/**" in text or "/*!" in text:
        errs.append(f"{rel}: use triple-slash `///` Doxygen comments (forbid /** and /*!)")
    head = "\n".join(lines[:20])
    if f"@file {path.name}" not in head or "@brief" not in head:
        errs.append(f"{rel}:1: missing leading `/// @file {path.name}` and `/// @brief` block")

    in_cond = False
    raw_delim: str | None = None
    in_private = False
    brace_depth = 0
    class_stack: list[tuple[int, bool]] = []  # (brace_depth, is_private)
    pending_tparams: list[str] = []

    for i, raw in enumerate(lines):
        if raw_delim is not None:
            if f"){raw_delim}\"" in raw:
                raw_delim = None
            continue
        raw_m = re.search(r'R"([A-Za-z0-9_]*)\(', raw)
        if raw_m:
            delim = raw_m.group(1)
            after = raw[raw_m.end() :]
            if f"){delim}\"" not in after:
                raw_delim = delim
            continue
        stripped = raw.strip()
        if "@cond" in stripped:
            in_cond = True
            continue
        if "@endcond" in stripped:
            in_cond = False
            continue
        if in_cond:
            continue

        code = _strip_line_comments(stripped).strip()
        if not code:
            continue

        if re.match(r"^public:\s*$", code):
            if class_stack:
                class_stack[-1] = (class_stack[-1][0], False)
            in_private = False
            continue
        if re.match(r"^(?:private|protected):\s*$", code):
            if class_stack:
                class_stack[-1] = (class_stack[-1][0], True)
            in_private = True
            continue

        if re.match(r"^template\s*<", code):
            pending_tparams = re.findall(r"(?:typename|class)\s+([A-Za-z_][A-Za-z0-9_]*)", code)
            continue

        if not in_private:
            ns_m = re.match(r"^namespace\s+([A-Za-z_][A-Za-z0-9_:]*)\s*\{", code)
            if ns_m:
                if not _extract_doc_block(lines, i):
                    errs.append(f"{rel}:{i + 1}: missing /// comment on namespace `{ns_m.group(1)}`")

            ty_m = re.match(r"^(class|struct|enum\s+class|enum)\s+([A-Za-z_][A-Za-z0-9_]*)\b", code)
            if ty_m and not code.endswith(";"):
                doc = _extract_doc_block(lines, i)
                sym = ty_m.group(2)
                if not doc:
                    errs.append(f"{rel}:{i + 1}: missing /// comment on `{sym}`")
                if pending_tparams:
                    doc_tp = set(re.findall(r"@tparam\s+([A-Za-z_][A-Za-z0-9_]*)", doc))
                    for tp in pending_tparams:
                        if tp not in doc_tp:
                            errs.append(f"{rel}:{i + 1}: `{sym}` missing @tparam `{tp}`")
                pending_tparams = []
                if ty_m.group(1) in {"class", "struct"}:
                    class_stack.append((brace_depth + code.count("{"), ty_m.group(1) == "class"))
                    in_private = ty_m.group(1) == "class"
            elif pending_tparams and not re.match(r"^///", stripped):
                pending_tparams = []

        if re.search(r"@param(?!\[(?:in|out|in,out)\])\s+\w+", stripped):
            errs.append(f"{rel}:{i + 1}: bare @param without [in]/[out]/[in,out]: {stripped}")

        # Update brace depth tracking for class/struct visibility.
        brace_depth += code.count("{") - code.count("}")
        while class_stack and brace_depth < class_stack[-1][0]:
            class_stack.pop()
        in_private = class_stack[-1][1] if class_stack else False

    return errs


# ---------------------------------------------------------------------------
# Python Google-style docstring checks
# ---------------------------------------------------------------------------


def _has_section(doc: str, header: str) -> bool:
    return bool(re.search(rf"(?m)^{header}:\s*$", doc))


def _section_body(doc: str, header: str) -> str:
    m = re.search(rf"(?m)^{header}:\s*\n((?:[ \t]+.+\n?|\s*\n)*)", doc)
    return m.group(1) if m else ""


def _check_python_file(path: Path, rel: str) -> list[str]:
    text = path.read_text(encoding="utf-8")
    tree = ast.parse(text, filename=rel)
    errs: list[str] = []

    if not ast.get_docstring(tree):
        errs.append(f"{rel}:1: missing module docstring")

    for node in tree.body:
        if isinstance(node, ast.ClassDef) and not node.name.startswith("_"):
            cdoc = ast.get_docstring(node)
            if not cdoc:
                errs.append(f"{rel}:{node.lineno}: public class `{node.name}` missing docstring")
            else:
                is_dataclass = any(
                    (isinstance(d, ast.Name) and d.id == "dataclass")
                    or (
                        isinstance(d, ast.Call)
                        and isinstance(d.func, ast.Name)
                        and d.func.id == "dataclass"
                    )
                    for d in node.decorator_list
                )
                if is_dataclass:
                    fields = [
                        st.target.id
                        for st in node.body
                        if isinstance(st, ast.AnnAssign)
                        and isinstance(st.target, ast.Name)
                        and not st.target.id.startswith("_")
                    ]
                    if fields:
                        if not _has_section(cdoc, "Attributes"):
                            errs.append(
                                f"{rel}:{node.lineno}: dataclass `{node.name}` missing `Attributes:` section"
                            )
                        else:
                            body = _section_body(cdoc, "Attributes")
                            for f in fields:
                                if not re.search(rf"(?m)^\s+{re.escape(f)}\b", body):
                                    errs.append(
                                        f"{rel}:{node.lineno}: dataclass `{node.name}` missing `{f}` in Attributes:"
                                    )
            for item in node.body:
                if isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)):
                    if item.name.startswith("_"):
                        continue
                    errs.extend(_check_py_callable(item, rel, is_method=True))
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            if node.name.startswith("_"):
                continue
            errs.extend(_check_py_callable(node, rel, is_method=False))
    return errs


def _check_py_callable(
    node: ast.FunctionDef | ast.AsyncFunctionDef, rel: str, *, is_method: bool
) -> list[str]:
    errs: list[str] = []
    doc = ast.get_docstring(node)
    if not doc:
        errs.append(f"{rel}:{node.lineno}: `{node.name}` missing docstring")
        return errs
    first_line = doc.splitlines()[0].strip()
    if not first_line.endswith("."):
        errs.append(f"{rel}:{node.lineno}: `{node.name}` summary line must end with '.'")

    args = [a.arg for a in node.args.posonlyargs + node.args.args + node.args.kwonlyargs]
    if is_method and args and args[0] in {"self", "cls"}:
        args = args[1:]
    if args:
        if not _has_section(doc, "Args"):
            errs.append(f"{rel}:{node.lineno}: `{node.name}` missing `Args:` section")
        else:
            body = _section_body(doc, "Args")
            for a in args:
                if not re.search(rf"(?m)^\s+{re.escape(a)}\b", body):
                    errs.append(f"{rel}:{node.lineno}: `{node.name}` missing `{a}` in Args:")

    ret_ann = ast.unparse(node.returns) if node.returns is not None else "None"
    if ret_ann not in {"None", "NoReturn"}:
        if not (_has_section(doc, "Returns") or _has_section(doc, "Yields")):
            errs.append(f"{rel}:{node.lineno}: `{node.name}` missing `Returns:` section")
    return errs


# ---------------------------------------------------------------------------
# C# XML doc checks
# ---------------------------------------------------------------------------


def _check_csharp_xml(xml_path: Path, rel: str) -> list[str]:
    errs: list[str] = []
    tree = ET.parse(xml_path)
    root = tree.getroot()
    members = root.find("members")
    if members is None:
        return [f"{rel}: XML documentation has no <members>"]

    for mem in members.findall("member"):
        name = mem.attrib.get("name", "")
        summary = mem.find("summary")
        has_inheritdoc = mem.find("inheritdoc") is not None
        if not has_inheritdoc and (summary is None or not "".join(summary.itertext()).strip()):
            errs.append(f"{rel}: missing <summary> on `{name}`")
        if name.startswith("M:") and "(" in name:
            param_part = name.split("(", 1)[1].rstrip(")")
            expected_count = 0 if not param_part else len(_split_c_params(param_part))
            actual_params = mem.findall("param")
            if len(actual_params) < expected_count:
                errs.append(
                    f"{rel}: `{name}` has {len(actual_params)} <param> tag(s), expected {expected_count}"
                )
    return errs


def _check_csharp_generated(cs_path: Path, rel: str) -> list[str]:
    lines = cs_path.read_text(encoding="utf-8").splitlines()
    errs: list[str] = []
    for i, line in enumerate(lines):
        s = line.strip()
        if re.match(r"^public\s+(?:sealed\s+record|abstract\s+record|enum|interface|static\s+class)\s+\w+", s):
            if i == 0 or not lines[i - 1].strip().startswith("///"):
                errs.append(f"{rel}:{i + 1}: missing XML /// doc on `{s}`")
    return errs


# ---------------------------------------------------------------------------
# Go doc comment checks
# ---------------------------------------------------------------------------


def _check_go_file(path: Path, rel: str, *, require_pkg_doc: bool) -> list[str]:
    lines = path.read_text(encoding="utf-8").splitlines()
    errs: list[str] = []

    if require_pkg_doc:
        has_pkg_doc = any(
            re.match(r"^//\s*Package\s+[a-z][a-z0-9_]*\b", ln.strip()) for ln in lines[:15]
        )
        if not has_pkg_doc:
            errs.append(f"{rel}:1: missing `// Package <name> ...` doc comment")

    for i, line in enumerate(lines):
        if line.startswith((" ", "\t")):
            continue
        s = line.strip()
        m_type = re.match(r"^type\s+([A-Z][A-Za-z0-9_]*)\b", s)
        m_func = re.match(r"^func\s+(?:\([^)]*\)\s*)?([A-Z][A-Za-z0-9_]*)\s*\(", s)
        sym = m_type.group(1) if m_type else (m_func.group(1) if m_func else None)
        if not sym:
            continue
        # Walk immediately preceding contiguous // comment lines (no blank line allowed).
        doc_lines: list[str] = []
        j = i - 1
        while j >= 0 and lines[j].strip().startswith("//"):
            doc_lines.append(lines[j].strip()[2:].strip())
            j -= 1
        doc_lines.reverse()
        if not doc_lines:
            errs.append(f"{rel}:{i + 1}: exported `{sym}` missing Go doc comment")
            continue
        first = doc_lines[0]
        if not (
            first.startswith(sym)
            or first.startswith(f"A {sym}")
            or first.startswith(f"An {sym}")
            or first.startswith(f"The {sym}")
        ):
            errs.append(
                f"{rel}:{i + 1}: doc comment for `{sym}` should start with `{sym}` (got: {first!r})"
            )
        if not " ".join(doc_lines).rstrip().endswith("."):
            errs.append(f"{rel}:{i + 1}: doc comment for `{sym}` must end with '.'")
    return errs


# ---------------------------------------------------------------------------
# TypeScript TSDoc checks
# ---------------------------------------------------------------------------


def _extract_tsdoc(lines: list[str], decl_idx: int) -> str | None:
    i = decl_idx - 1
    while i >= 0 and not lines[i].strip():
        return None
    if i < 0 or not lines[i].strip().endswith("*/"):
        return None
    buf: list[str] = []
    while i >= 0:
        buf.append(lines[i])
        if lines[i].strip().startswith("/**"):
            buf.reverse()
            return "\n".join(buf)
        i -= 1
    return None


def _split_ts_params(param_text: str) -> list[str]:
    text = param_text.strip()
    if not text:
        return []
    parts: list[str] = []
    depth = 0
    cur: list[str] = []
    for ch in text:
        if ch in "<([{":
            depth += 1
        elif ch in ">)]}":
            depth = max(0, depth - 1)
        elif ch == "," and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
            continue
        cur.append(ch)
    if cur:
        parts.append("".join(cur).strip())
    names: list[str] = []
    for p in parts:
        p = p.lstrip(".").strip()
        m = re.match(r"^([A-Za-z_$][A-Za-z0-9_$]*)", p)
        if m:
            names.append(m.group(1))
    return names


def _check_ts_file(path: Path, rel: str, *, require_pkg_doc: bool) -> list[str]:
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    errs: list[str] = []

    if require_pkg_doc and "@packageDocumentation" not in text:
        errs.append(f"{rel}:1: missing `@packageDocumentation` TSDoc header")

    if re.search(r"@(?:param|returns)\s*\{[^}]+\}", text):
        errs.append(f"{rel}: TSDoc forbids JSDoc `{{Type}}` annotations in @param/@returns")

    for i, line in enumerate(lines):
        m = re.match(
            r"^export\s+(?:async\s+)?(class|interface|type|enum|const|function)\s+([A-Za-z_][A-Za-z0-9_]*)",
            line,
        )
        if not m:
            continue
        kind, sym = m.group(1), m.group(2)
        doc = _extract_tsdoc(lines, i)
        if doc is None:
            errs.append(f"{rel}:{i + 1}: exported {kind} `{sym}` missing multi-line TSDoc comment")
            continue
        if "\n" not in doc:
            errs.append(
                f"{rel}:{i + 1}: exported {kind} `{sym}` must use multi-line `/** ... */` TSDoc"
            )
        if kind == "function":
            sig_lines = [line]
            j = i
            while "{" not in sig_lines[-1] and ";" not in sig_lines[-1] and j + 1 < len(lines):
                j += 1
                sig_lines.append(lines[j].strip())
            sig = " ".join(sig_lines)
            pm = re.search(r"\((.*)\)\s*:\s*([^{;]+)", sig)
            if pm:
                params = _split_ts_params(pm.group(1))
                for p in params:
                    if p and not re.search(rf"@param\s+{re.escape(p)}\s+-", doc):
                        errs.append(
                            f"{rel}:{i + 1}: function `{sym}` missing `@param {p} - ...` in TSDoc"
                        )
                ret = pm.group(2).strip()
                if ret not in {"void", "Promise<void>"} and "@returns" not in doc:
                    errs.append(f"{rel}:{i + 1}: function `{sym}` missing `@returns` in TSDoc")
    return errs


def run_all_checks(root: Path) -> list[str]:
    errors: list[str] = []
    errors.extend(_check_versions(root))

    ffi_h = root / "crates/vivarium-ffi/include/vivarium_ffi.h"
    if ffi_h.is_file() and "VIVARIUM_FFI_API" in ffi_h.read_text(encoding="utf-8"):
        errors.extend(_check_c_header_doxygen(ffi_h, "crates/vivarium-ffi/include/vivarium_ffi.h"))

    cpp_hpp = root / "bindings/cpp/include/vivarium/vivarium.hpp"
    if cpp_hpp.is_file():
        errors.extend(
            _check_cpp_header_doxygen(cpp_hpp, "bindings/cpp/include/vivarium/vivarium.hpp")
        )

    cpp_gen = root / "tests/e2e/hosts/cpp_host/generated/vivarium_contract.hpp"
    if cpp_gen.is_file():
        errors.extend(
            _check_cpp_header_doxygen(
                cpp_gen, "tests/e2e/hosts/cpp_host/generated/vivarium_contract.hpp"
            )
        )

    py_tpl = root / "crates/vivarium-codegen/templates/python"
    if py_tpl.is_dir():
        for py in sorted(py_tpl.glob("*.py")):
            errors.extend(_check_python_file(py, str(py.relative_to(root)).replace("\\", "/")))

    py_gen = root / "tests/e2e/generated/python/e2e_app"
    if py_gen.is_dir():
        for py in sorted(py_gen.glob("*.py")):
            errors.extend(_check_python_file(py, str(py.relative_to(root)).replace("\\", "/")))

    cs_xml = root / "bindings/csharp/Vivarium/bin/Release/net8.0/Vivarium.xml"
    if cs_xml.is_file():
        errors.extend(
            _check_csharp_xml(cs_xml, "bindings/csharp/Vivarium/bin/Release/net8.0/Vivarium.xml")
        )
    cs_gen = root / "tests/e2e/hosts/csharp_host/Generated/VivariumContract.g.cs"
    if cs_gen.is_file():
        errors.extend(
            _check_csharp_generated(
                cs_gen, "tests/e2e/hosts/csharp_host/Generated/VivariumContract.g.cs"
            )
        )

    go_dir = root / "bindings/go"
    if (go_dir / "host.go").is_file():
        for go_file in sorted(go_dir.glob("*.go")):
            errors.extend(
                _check_go_file(
                    go_file,
                    str(go_file.relative_to(root)).replace("\\", "/"),
                    require_pkg_doc=(go_file.name == "host.go"),
                )
            )
    go_gen = root / "tests/e2e/hosts/go_host/generated/contract.gen.go"
    if go_gen.is_file():
        errors.extend(
            _check_go_file(
                go_gen,
                "tests/e2e/hosts/go_host/generated/contract.gen.go",
                require_pkg_doc=True,
            )
        )

    ts_dir = root / "bindings/typescript/src"
    if (ts_dir / "index.ts").is_file():
        for name in ("index.ts", "types.ts", "shm.ts", "host.ts"):
            p = ts_dir / name
            if p.is_file():
                errors.extend(
                    _check_ts_file(
                        p,
                        str(p.relative_to(root)).replace("\\", "/"),
                        require_pkg_doc=(name == "index.ts"),
                    )
                )
    ts_gen = root / "tests/e2e/hosts/ts_host/src/generated/contract.gen.ts"
    if ts_gen.is_file():
        errors.extend(
            _check_ts_file(
                ts_gen,
                "tests/e2e/hosts/ts_host/src/generated/contract.gen.ts",
                require_pkg_doc=False,
            )
        )

    return errors


def _run_self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        # C99 negative test: bare @param & missing @return
        ch = d / "bad.h"
        ch.write_text(
            "/// @file bad.h\n/// @brief Bad header.\n"
            "/// @brief Adds one.\n/// @param x input.\n"
            "VIVARIUM_FFI_API int32_t add_one(int32_t x);\n",
            encoding="utf-8",
        )
        assert any("bare @param" in e for e in _check_c_header_doxygen(ch, "bad.h"))
        assert any("@return" in e for e in _check_c_header_doxygen(ch, "bad.h"))

        # Python negative test: missing Args & Returns
        py = d / "bad.py"
        py.write_text(
            '"""Mod."""\ndef f(x: int) -> int:\n    """Compute."""\n    return x\n',
            encoding="utf-8",
        )
        py_errs = _check_python_file(py, "bad.py")
        assert any("Args:" in e for e in py_errs) and any("Returns:" in e for e in py_errs)

        # Go negative test: missing package comment and wrong opening word
        go = d / "bad.go"
        go.write_text(
            "package demo\n// Returns zero.\nfunc Zero() int { return 0 }\n",
            encoding="utf-8",
        )
        go_errs = _check_go_file(go, "bad.go", require_pkg_doc=True)
        assert any("Package" in e for e in go_errs) and any("start with `Zero`" in e for e in go_errs)

        # TS negative test: single-line TSDoc & {Type}
        ts = d / "bad.ts"
        ts.write_text(
            "/** Single line. */\nexport function foo(x: number): number { return x; }\n",
            encoding="utf-8",
        )
        ts_errs = _check_ts_file(ts, "bad.ts", require_pkg_doc=True)
        assert any("@packageDocumentation" in e for e in ts_errs)
        assert any("multi-line" in e for e in ts_errs)
        assert any("@param x -" in e for e in ts_errs)
    print("check_docs_and_versions self-test passed.")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit checks.")
    parser.add_argument(
        "--root", type=Path, default=Path("."), help="Repository root directory to scan."
    )
    args = parser.parse_args(argv)
    if args.self_test:
        return _run_self_test()

    errors = run_all_checks(args.root.resolve())
    for e in errors:
        print(e)
    if errors:
        print(f"Found {len(errors)} version/documentation issue(s).")
        return 1
    print("Version and documentation checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
