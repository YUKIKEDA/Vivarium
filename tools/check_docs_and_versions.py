"""Verify pre-1.0 version consistency, full doc coverage, and inline comments.

Checks every layer that exists on the current branch:

1. Version consistency (`0.1.0` packages, `"0.1"` IR/protocol) and absence of stale
   `Vivarium v2` / `2.0.0` references across tracked text files.
2. C99 (`vivarium_ffi.h`) and C++20 (`vivarium.hpp`, `contract.hpp`, samples, E2E host)
   Doxygen headers, triple-slash style, directional `@param[in|out|in,out]`, `@tparam`,
   `@return`/`@retval` tags, and non-public/private class & struct docs.
3. Python Google-style docstrings on every module, public AND `_private` class, and
   public AND `_private` callable across templates, generated SDK, plugins, tools, and E2E tests.
4. C# XML documentation comments in compiled `Vivarium.xml` and hand-written
   bindings, generator, console sample, WPF desktop sample, and E2E host (including internal/private items).
5. Go doc comments (`// Package ...`, strict exported comments, and non-empty comments on
   unexported top-level declarations) across bindings, sample, and E2E host.
6. TypeScript TSDoc (`@packageDocumentation`, multi-line `/** ... */`, `@param name -`,
   `@returns`, no JSDoc `{Type}`, and non-exported/private declaration & method coverage).
7. Substantive explanatory inline comments (`//` or `#`) inside non-trivial hand-written files.
"""

from __future__ import annotations

import argparse
import ast
import json
import re
import subprocess
import sys
import tempfile
import tomllib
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
    }
)

# Pure declarative schema/error/type files contain mostly doc comments rather than control flow.
INLINE_COMMENT_EXEMPT_NAMES = frozenset(
    {
        "types.ts",
        "types.go",
        "Types.cs",
        "NativeMethods.cs",
        "NativeFfi.g.cs",
        "ffi_abi_gen.go",
        "ffi_abi.gen.ts",
        "abi_layout.rs",
        "ir.rs",
        "error.rs",
        "event.rs",
        "lib.rs",
    }
)

INLINE_MIN_CODE_LINES = 80
INLINE_MIN_COMMENTS = 2


def _strip_line_comments(line: str) -> str:
    """Removes trailing unquoted ``//`` line comments while preserving string literals.

    Args:
        line: Single source text line.

    Returns:
        Line text with any unquoted ``//`` comment suffix removed.
    """
    in_quote: str | None = None
    escaped = False
    for idx, ch in enumerate(line):
        if in_quote is not None:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == in_quote:
                in_quote = None
            continue
        if ch in {'"', "'"}:
            in_quote = ch
        elif ch == "/" and idx + 1 < len(line) and line[idx + 1] == "/":
            return line[:idx]
    return line


def _check_versions(root: Path) -> list[str]:
    """Checks package/protocol version constants and forbids stale v2 references.

    Args:
        root: Repository root directory.

    Returns:
        List of diagnostic error strings.
    """
    errors: list[str] = []

    def expect_match(rel: str, pattern: str, label: str) -> None:
        """Asserts that ``pattern`` matches inside ``root / rel`` when the file exists.

        Args:
            rel: Repository-relative file path.
            pattern: Multiline regular expression expected to match.
            label: Human-readable label describing the expected constant.
        """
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

    # Validate local `@vivarium/host` versions and `koffi` presence inside npm lockfiles so
    # `npm ci` cannot drift from `bindings/typescript/package.json` on clean runners.
    for lock_rel in (
        "bindings/typescript/package-lock.json",
        "samples/typescript/package-lock.json",
        "tests/e2e/hosts/ts_host/package-lock.json",
    ):
        lock_path = root / lock_rel
        if not lock_path.is_file():
            continue
        try:
            lock_data = json.loads(lock_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            errors.append(f"{lock_rel}: invalid JSON: {exc}")
            continue
        packages = lock_data.get("packages") or {}
        root_pkg = packages.get("") or {}
        if root_pkg.get("version") != "0.1.0":
            errors.append(
                f"{lock_rel}: expected packages[''].version == '0.1.0' (got {root_pkg.get('version')!r})"
            )
        for pkg_key, pkg_entry in packages.items():
            if (
                isinstance(pkg_entry, dict)
                and pkg_entry.get("name") == "@vivarium/host"
                and pkg_entry.get("version") != "0.1.0"
            ):
                errors.append(
                    f"{lock_rel}: expected {pkg_key} (@vivarium/host) version '0.1.0' "
                    f"(got {pkg_entry.get('version')!r})"
                )
        root_deps = root_pkg.get("dependencies") or {}
        if "@vivarium/host" in root_deps and "node_modules/koffi" not in packages:
            errors.append(
                f"{lock_rel}: missing 'node_modules/koffi' entry required for clean npm ci"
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
        # Skip lockfiles and this script itself (which embeds the forbidden regex literals).
        if (
            norm in {"Cargo.lock", "tools/check_docs_and_versions.py"}
            or norm.endswith(("/Cargo.lock", "package-lock.json"))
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
                    # Allow external dependency constraints (e.g. `thiserror = "2.0"`) and
                    # JSON-RPC 2.0 literals because neither matches `2.0.0`.
                    errors.append(f"{norm}:{lineno}: {desc}: {line.strip()}")

    return errors


# ---------------------------------------------------------------------------
# C99 / C++20 Doxygen checks
# ---------------------------------------------------------------------------


def _extract_doc_block(lines: list[str], decl_idx: int) -> str:
    """Collects contiguous ``///`` doc comment lines immediately preceding ``decl_idx``.

    Args:
        lines: Source lines of the file.
        decl_idx: Zero-based index of the declaration line.

    Returns:
        Joined comment text stripped of leading ``///`` markers.
    """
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
    """Splits a C/C++ or C# XML parameter list at top-level commas.

    Args:
        param_text: Text inside the enclosing parameter parentheses.

    Returns:
        Extracted parameter identifier names.
    """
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
        # Handle function pointer params such as `void (*deleter)(...)`.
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
    """Validates directional ``@param``, ``@tparam``, and ``@return`` tags in Doxygen text.

    Args:
        rel: Repository-relative file path.
        lineno: One-based declaration line number.
        symbol: Name of the documented symbol.
        doc: Extracted triple-slash Doxygen text.
        params: Expected parameter names from the signature.
        expects_return: Whether a ``@return`` or ``@retval`` tag is required.
        tparams: Optional list of expected template parameter names.

    Returns:
        List of diagnostic error strings.
    """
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
    """Checks Doxygen completeness across a C99 header file.

    Args:
        path: Filesystem path to the header.
        rel: Repository-relative path used in diagnostics.

    Returns:
        List of diagnostic error strings.
    """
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
            if not _extract_doc_block(lines, i):
                errs.append(f"{rel}:{i + 1}: missing /// Doxygen comment on enum")
            in_enum = True
            i += 1
            continue
        if in_enum:
            if stripped.startswith("}"):
                in_enum = False
            elif (
                stripped
                and not stripped.startswith("//")
                and re.match(r"^[A-Z][A-Z0-9_]*", stripped)
                and not _extract_doc_block(lines, i)
            ):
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
            elif (
                stripped
                and not stripped.startswith("//")
                and ";" in stripped
                and not _extract_doc_block(lines, i)
            ):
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
                errs.extend(
                    _check_doc_params_and_return(rel, i + 1, fn_name, doc, params, ret_ty != "void")
                )
            i = j + 1
            continue

        i += 1

    return errs


def _check_cpp_header_doxygen(path: Path, rel: str, *, check_private: bool = True) -> list[str]:
    """Checks Doxygen style and coverage across C++ headers and implementation files.

    Args:
        path: Filesystem path to the C++ source or header.
        rel: Repository-relative path used in diagnostics.
        check_private: When ``True``, enforces docs inside ``private:``/``protected:`` sections too.

    Returns:
        List of diagnostic error strings.
    """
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
    class_stack: list[tuple[int, bool]] = []
    pending_tparams: list[str] = []

    for i, raw in enumerate(lines):
        # Skip raw string literals (`R"delim(...)delim"`) so embedded SDK templates do not confuse parsing.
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

        if check_private or not in_private:
            ns_m = re.match(r"^namespace\s+([A-Za-z_][A-Za-z0-9_:]*)\s*\{", code)
            if ns_m and not _extract_doc_block(lines, i):
                errs.append(f"{rel}:{i + 1}: missing /// comment on namespace `{ns_m.group(1)}`")

            ty_m = re.match(r"^(class|struct|enum\s+class|enum)\s+([A-Za-z_][A-Za-z0-9_]*)\b", code)
            if ty_m and ("{" in code or not code.endswith(";")) and not re.match(r"^struct\s+Guard\b", code):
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

        brace_depth += code.count("{") - code.count("}")
        while class_stack and brace_depth < class_stack[-1][0]:
            class_stack.pop()
        in_private = class_stack[-1][1] if class_stack else False

    return errs


# ---------------------------------------------------------------------------
# Python Google-style docstring checks
# ---------------------------------------------------------------------------


def _has_section(doc: str, header: str) -> bool:
    """Checks whether a Google-style docstring contains ``<header>:``.

    Args:
        doc: Docstring content.
        header: Section name such as ``Args``, ``Returns``, or ``Attributes``.

    Returns:
        ``True`` if the section heading is present.
    """
    return bool(re.search(rf"(?m)^{header}:\s*$", doc))


def _section_body(doc: str, header: str) -> str:
    """Extracts the indented body beneath a Google-style docstring section.

    Args:
        doc: Docstring content.
        header: Section heading to locate.

    Returns:
        Indented text following ``<header>:``, or an empty string if missing.
    """
    m = re.search(rf"(?m)^{header}:\s*\n((?:[ \t]+.+\n?|\s*\n)*)", doc)
    return m.group(1) if m else ""


def _check_python_file(path: Path, rel: str, *, strict_sections: bool = True) -> list[str]:
    """Checks docstrings on module, public/private classes, and callables in a Python file.

    Args:
        path: Filesystem path to the Python module.
        rel: Repository-relative path used in diagnostics.
        strict_sections: When ``True``, requires ``Attributes:``, ``Args:``, and ``Returns:``.

    Returns:
        List of diagnostic error strings.
    """
    text = path.read_text(encoding="utf-8")
    tree = ast.parse(text, filename=rel)
    errs: list[str] = []

    if not ast.get_docstring(tree):
        errs.append(f"{rel}:1: missing module docstring")

    for node in tree.body:
        if isinstance(node, ast.ClassDef):
            cdoc = ast.get_docstring(node)
            if not cdoc:
                errs.append(f"{rel}:{node.lineno}: class `{node.name}` missing docstring")
            elif strict_sections and not node.name.startswith("_"):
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
                    # Skip magic dunder methods (`__init__`, `__enter__`, etc.); document public and `_private`.
                    if item.name.startswith("__") and item.name.endswith("__"):
                        continue
                    is_public = not node.name.startswith("_") and not item.name.startswith("_")
                    errs.extend(
                        _check_py_callable(
                            item,
                            rel,
                            is_method=True,
                            require_sections=strict_sections and is_public,
                        )
                    )
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            is_public = not node.name.startswith("_")
            errs.extend(
                _check_py_callable(
                    node,
                    rel,
                    is_method=False,
                    require_sections=strict_sections and is_public,
                )
            )
    return errs


def _check_py_callable(
    node: ast.FunctionDef | ast.AsyncFunctionDef,
    rel: str,
    *,
    is_method: bool,
    require_sections: bool,
) -> list[str]:
    """Validates a Python function or method docstring.

    Args:
        node: AST node for the callable definition.
        rel: Repository-relative path used in diagnostics.
        is_method: Whether ``self``/``cls`` should be ignored in ``Args:``.
        require_sections: Whether ``Args:`` and ``Returns:`` sections are mandatory.

    Returns:
        List of diagnostic error strings.
    """
    errs: list[str] = []
    doc = ast.get_docstring(node)
    if not doc:
        errs.append(f"{rel}:{node.lineno}: `{node.name}` missing docstring")
        return errs
    first_line = doc.splitlines()[0].strip()
    if not first_line.endswith("."):
        errs.append(f"{rel}:{node.lineno}: `{node.name}` summary line must end with '.'")

    if not require_sections:
        return errs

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
    if ret_ann not in {"None", "NoReturn"} and not (
        _has_section(doc, "Returns") or _has_section(doc, "Yields")
    ):
        errs.append(f"{rel}:{node.lineno}: `{node.name}` missing `Returns:` section")
    return errs


# ---------------------------------------------------------------------------
# C# XML doc checks (public, internal, and private)
# ---------------------------------------------------------------------------


def _check_csharp_xml(xml_path: Path, rel: str) -> list[str]:
    """Validates compiled C# XML documentation output (``Vivarium.xml``).

    Args:
        xml_path: Filesystem path to the generated XML doc file.
        rel: Repository-relative path used in diagnostics.

    Returns:
        List of diagnostic error strings.
    """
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


def _has_preceding_xml_doc(lines: list[str], decl_idx: int) -> bool:
    """Checks whether a C# declaration is preceded by a ``///`` doc block (skipping attributes).

    Args:
        lines: Source lines of the C# file.
        decl_idx: Zero-based index of the declaration line.

    Returns:
        ``True`` if at least one ``///`` line precedes the declaration.
    """
    i = decl_idx - 1
    while i >= 0:
        s = lines[i].strip()
        if s.startswith("[") and s.endswith("]"):
            i -= 1
            continue
        return s.startswith("///")
    return False


def _check_csharp_source(cs_path: Path, rel: str) -> list[str]:
    """Verifies XML ``///`` doc coverage on public, internal, protected, and private C# declarations.

    Args:
        cs_path: Filesystem path to the C# source file.
        rel: Repository-relative path used in diagnostics.

    Returns:
        List of diagnostic error strings.
    """
    lines = cs_path.read_text(encoding="utf-8").splitlines()
    errs: list[str] = []
    type_rx = re.compile(
        r"^(?:public|internal|protected|private)\s+"
        r"(?:sealed\s+|abstract\s+|static\s+|partial\s+|unsafe\s+|readonly\s+)*"
        r"(?:class|struct|record|interface|enum)\s+([A-Za-z_][A-Za-z0-9_]*)"
    )
    member_rx = re.compile(
        r"^(?:public|internal|protected|private)\s+"
        r"(?:static\s+|readonly\s+|const\s+|unsafe\s+|async\s+|override\s+|virtual\s+|required\s+|partial\s+)*"
        r"(?!class\b|struct\b|record\b|interface\b|enum\b)"
        r"([A-Za-z0-9_<>,?.\[\]\s*]+?)\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\(|=>|\{|;|=)"
    )

    in_raw_str = False
    for i, line in enumerate(lines):
        indent = len(line) - len(line.lstrip(" "))
        s = line.strip()
        triple_count = s.count('"""')
        if in_raw_str:
            if triple_count % 2 == 1:
                in_raw_str = False
            continue
        if triple_count % 2 == 1 and not s.startswith(("//", "/*")):
            in_raw_str = True
            continue
        if s.startswith(("//", "/*")):
            continue
        tm = type_rx.match(s)
        if tm:
            if not _has_preceding_xml_doc(lines, i):
                errs.append(f"{rel}:{i + 1}: missing XML /// doc on type `{tm.group(1)}`")
            continue
        mm = member_rx.match(s)
        if mm and indent >= 4 and not _has_preceding_xml_doc(lines, i):
            errs.append(f"{rel}:{i + 1}: missing XML /// doc on member `{mm.group(2)}`")
    return errs


# ---------------------------------------------------------------------------
# Go doc comment checks (exported and unexported)
# ---------------------------------------------------------------------------


def _check_go_file(
    path: Path,
    rel: str,
    *,
    require_pkg_doc: bool,
    check_unexported: bool = True,
) -> list[str]:
    """Checks Go doc comments on exported and unexported top-level declarations.

    Args:
        path: Filesystem path to the Go source file.
        rel: Repository-relative path used in diagnostics.
        require_pkg_doc: Whether a ``// Package <name>`` comment is required.
        check_unexported: Whether unexported top-level ``type`` and ``func`` require docs.

    Returns:
        List of diagnostic error strings.
    """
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
        m_type = re.match(r"^type\s+([A-Za-z_][A-Za-z0-9_]*)\b", s)
        m_func = re.match(
            r"^func\s+(?:\([^)]*\)\s*)?([A-Za-z_][A-Za-z0-9_]*)(?:\[[^\]]*\])?\s*\(", s
        )
        sym = m_type.group(1) if m_type else (m_func.group(1) if m_func else None)
        if not sym:
            continue
        is_exported = sym[0].isupper()
        if not is_exported and not check_unexported:
            continue

        # Walk immediately preceding contiguous // lines (no blank line allowed by go doc).
        doc_lines: list[str] = []
        j = i - 1
        while j >= 0 and lines[j].strip().startswith("//"):
            doc_lines.append(lines[j].strip()[2:].strip())
            j -= 1
        doc_lines.reverse()
        if not doc_lines:
            label = "exported" if is_exported else "unexported"
            errs.append(f"{rel}:{i + 1}: {label} `{sym}` missing Go doc comment")
            continue
        if is_exported:
            first = doc_lines[0]
            if not first.startswith((sym, f"A {sym}", f"An {sym}", f"The {sym}")):
                errs.append(
                    f"{rel}:{i + 1}: doc comment for `{sym}` should start with `{sym}` (got: {first!r})"
                )
            if not " ".join(doc_lines).rstrip().endswith("."):
                errs.append(f"{rel}:{i + 1}: doc comment for `{sym}` must end with '.'")
    return errs


# ---------------------------------------------------------------------------
# TypeScript TSDoc checks (exported, non-exported, and private)
# ---------------------------------------------------------------------------


def _extract_tsdoc(lines: list[str], decl_idx: int) -> str | None:
    """Extracts a contiguous ``/** ... */`` TSDoc block immediately above ``decl_idx``.

    Args:
        lines: Source lines of the TypeScript file.
        decl_idx: Zero-based index of the declaration line.

    Returns:
        Full TSDoc block string, or ``None`` if no block immediately precedes it.
    """
    i = decl_idx - 1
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
    """Splits a TypeScript parameter list into bare parameter names.

    Args:
        param_text: Text inside the function signature parentheses.

    Returns:
        List of parameter names stripped of types and defaults.
    """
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


def _check_ts_file(
    path: Path,
    rel: str,
    *,
    require_pkg_doc: bool,
    check_private: bool = True,
) -> list[str]:
    """Validates TSDoc coverage on exported, non-exported, and private TypeScript declarations.

    Args:
        path: Filesystem path to the TypeScript file.
        rel: Repository-relative path used in diagnostics.
        require_pkg_doc: Whether ``@packageDocumentation`` must appear in the file.
        check_private: Whether non-exported top-level and ``private`` class methods need TSDoc.

    Returns:
        List of diagnostic error strings.
    """
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    errs: list[str] = []

    if require_pkg_doc and "@packageDocumentation" not in text:
        errs.append(f"{rel}:1: missing `@packageDocumentation` TSDoc header")

    if re.search(r"@(?:param|returns)\s*\{[^}]+\}", text):
        errs.append(f"{rel}: TSDoc forbids JSDoc `{{Type}}` annotations in @param/@returns")

    top_decl_rx = re.compile(
        r"^(export\s+)?(?:async\s+)?(class|interface|type|enum|const|function)\s+([A-Za-z_][A-Za-z0-9_]*)"
    )
    priv_method_rx = re.compile(
        r"^\s+(private|protected)\s+(?:static\s+|readonly\s+|async\s+)*([A-Za-z_][A-Za-z0-9_]*)\s*\("
    )

    for i, line in enumerate(lines):
        m = top_decl_rx.match(line)
        if m:
            is_export = bool(m.group(1))
            kind, sym = m.group(2), m.group(3)
            if not is_export and not check_private:
                continue
            doc = _extract_tsdoc(lines, i)
            if doc is None:
                vis = "exported" if is_export else "internal"
                errs.append(f"{rel}:{i + 1}: {vis} {kind} `{sym}` missing multi-line TSDoc comment")
                continue
            if is_export and "\n" not in doc:
                errs.append(
                    f"{rel}:{i + 1}: exported {kind} `{sym}` must use multi-line `/** ... */` TSDoc"
                )
            if is_export and kind == "function":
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
            continue

        if check_private:
            pm = priv_method_rx.match(line)
            if pm and _extract_tsdoc(lines, i) is None:
                errs.append(
                    f"{rel}:{i + 1}: {pm.group(1)} method `{pm.group(2)}` missing TSDoc comment"
                )
    return errs


# ---------------------------------------------------------------------------
# Explanatory inline comment checks
# ---------------------------------------------------------------------------


def _count_code_and_inline_comments(path: Path) -> tuple[int, int]:
    """Counts non-blank code lines and explanatory inline comment lines in a source file.

    Args:
        path: Filesystem path to the source file.

    Returns:
        Tuple ``(code_lines, inline_comment_lines)``.
    """
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    suffix = path.suffix.lower()
    code_lines = 0
    inline_comments = 0
    in_block_comment = False

    for line in lines:
        s = line.strip()
        if not s:
            continue
        if suffix == ".py":
            if s.startswith("#"):
                inline_comments += 1
            else:
                code_lines += 1
            continue
        if suffix == ".go":
            # Indented `//` lines inside functions/blocks count as explanatory inline comments.
            if s.startswith("//"):
                if line.startswith((" ", "\t")):
                    inline_comments += 1
            else:
                code_lines += 1
            continue
        if suffix == ".ts":
            if s.startswith("/**"):
                in_block_comment = "*/" not in s
                continue
            if in_block_comment:
                if "*/" in s:
                    in_block_comment = False
                continue
            if s.startswith("//"):
                inline_comments += 1
            else:
                code_lines += 1
            continue
        # Rust, C#, and C++ use `///` / `//!` for doc comments and `//` for inline comments.
        if s.startswith(("///", "//!")):
            continue
        if s.startswith("//"):
            inline_comments += 1
        else:
            code_lines += 1
    return code_lines, inline_comments


def _check_inline_comments(root: Path) -> list[str]:
    """Ensures every non-trivial hand-written source file carries explanatory inline comments.

    Args:
        root: Repository root directory.

    Returns:
        List of diagnostic error strings for files lacking inline comments.
    """
    errs: list[str] = []
    exts = {".rs", ".cs", ".hpp", ".cpp", ".go", ".ts", ".py"}
    skip_dirs = {
        "generated",
        "Generated",
        "node_modules",
        "bin",
        "obj",
        "dist",
        "target",
        "__pycache__",
        "build",
        "CMakeFiles",
        "out",
        ".vs",
        "artifacts",
        "build-files",
        ".docusaurus",
    }

    for top in ("crates", "bindings", "samples", "tools", "tests"):
        base = root / top
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in exts:
                continue
            if any(part in skip_dirs or part.startswith("cmake-build-") for part in path.parts):
                continue
            if path.name in INLINE_COMMENT_EXEMPT_NAMES:
                continue
            code_lines, inline_comments = _count_code_and_inline_comments(path)
            if code_lines >= INLINE_MIN_CODE_LINES and inline_comments < INLINE_MIN_COMMENTS:
                rel = str(path.relative_to(root)).replace("\\", "/")
                errs.append(
                    f"{rel}: has {code_lines} code lines but only {inline_comments} explanatory "
                    f"inline comment(s) (minimum {INLINE_MIN_COMMENTS})"
                )
    return errs


def run_all_checks(root: Path, require_built_artifacts: bool = False) -> list[str]:
    """Executes all version, doc-comment, and inline-comment verification checks.

    Args:
        root: Repository root directory.
        require_built_artifacts: When ``True``, fail if generated SDKs or ``Vivarium.xml`` are missing.

    Returns:
        Aggregated list of diagnostic error strings.
    """
    errors: list[str] = []
    if require_built_artifacts:
        required_artifacts = (
            "bindings/csharp/Vivarium/bin/Release/net8.0/Vivarium.xml",
            "tests/e2e/generated/python/e2e_app/__init__.py",
        )
        for rel in required_artifacts:
            if not (root / rel).is_file():
                errors.append(f"{rel}: missing required built artifact (--require-built-artifacts)")

    errors.extend(_check_versions(root))

    ffi_h = root / "crates/vivarium-ffi/include/vivarium_ffi.h"
    if ffi_h.is_file() and "VIVARIUM_FFI_API" in ffi_h.read_text(encoding="utf-8"):
        errors.extend(_check_c_header_doxygen(ffi_h, "crates/vivarium-ffi/include/vivarium_ffi.h"))

    for cpp_rel, check_priv in (
        ("bindings/cpp/include/vivarium/vivarium.hpp", True),
        ("bindings/cpp/include/vivarium/contract.hpp", True),
        ("bindings/cpp/tests/cpp_binding_tests.cpp", True),
        ("samples/cpp/main.cpp", True),
        ("tests/e2e/hosts/cpp_host/main.cpp", True),
    ):
        cpp_path = root / cpp_rel
        if cpp_path.is_file():
            errors.extend(_check_cpp_header_doxygen(cpp_path, cpp_rel, check_private=check_priv))

    for py_glob, strict in (
        ("crates/vivarium-codegen/templates/python/*.py", True),
        ("tests/e2e/generated/python/e2e_app/*.py", True),
        ("samples/plugins/*.py", False),
        ("samples/Vivarium.DesktopSample/Plugins/*.py", False),
        ("tools/*.py", False),
        ("tests/e2e/test_e2e.py", False),
        ("tests/e2e/test_python_runtime.py", False),
    ):
        for py in sorted(root.glob(py_glob)):
            if py.is_file():
                errors.extend(
                    _check_python_file(
                        py,
                        str(py.relative_to(root)).replace("\\", "/"),
                        strict_sections=strict,
                    )
                )

    cs_xml = root / "bindings/csharp/Vivarium/bin/Release/net8.0/Vivarium.xml"
    if cs_xml.is_file():
        errors.extend(
            _check_csharp_xml(cs_xml, "bindings/csharp/Vivarium/bin/Release/net8.0/Vivarium.xml")
        )
    for cs_glob in (
        "bindings/csharp/Vivarium/*.cs",
        "bindings/csharp/Vivarium.Generator/*.cs",
        "bindings/csharp/Vivarium.Generator.Tests/*.cs",
        "samples/csharp/*.cs",
        "samples/Vivarium.DesktopSample/*.cs",
        "tests/e2e/hosts/csharp_host/*.cs",
    ):
        for cs_file in sorted(root.glob(cs_glob)):
            if cs_file.is_file():
                errors.extend(
                    _check_csharp_source(cs_file, str(cs_file.relative_to(root)).replace("\\", "/"))
                )

    go_dir = root / "bindings/go"
    if (go_dir / "host.go").is_file():
        for go_file in sorted(go_dir.glob("*.go")):
            errors.extend(
                _check_go_file(
                    go_file,
                    str(go_file.relative_to(root)).replace("\\", "/"),
                    require_pkg_doc=(go_file.name == "host.go"),
                    check_unexported=True,
                )
            )
    for go_rel, req_pkg, check_unexp in (
        ("samples/go/main.go", False, True),
        ("tests/e2e/hosts/go_host/main.go", False, True),
    ):
        go_path = root / go_rel
        if go_path.is_file():
            errors.extend(
                _check_go_file(
                    go_path,
                    go_rel,
                    require_pkg_doc=req_pkg,
                    check_unexported=check_unexp,
                )
            )

    ts_dir = root / "bindings/typescript/src"
    if (ts_dir / "index.ts").is_file():
        for name in ("index.ts", "types.ts", "json.ts", "shm.ts", "host.ts", "contract.ts", "ffi.ts"):
            p = ts_dir / name
            if p.is_file():
                errors.extend(
                    _check_ts_file(
                        p,
                        str(p.relative_to(root)).replace("\\", "/"),
                        require_pkg_doc=(name == "index.ts"),
                        check_private=True,
                    )
                )
    for ts_rel, check_priv in (
        ("samples/typescript/src/main.ts", True),
        ("tests/e2e/hosts/ts_host/src/main.ts", True),
    ):
        ts_path = root / ts_rel
        if ts_path.is_file():
            errors.extend(
                _check_ts_file(ts_path, ts_rel, require_pkg_doc=False, check_private=check_priv)
            )

    _check_abi_and_config_parity(root, errors)
    _check_cargo_metadata(root, errors)
    errors.extend(_check_inline_comments(root))
    return errors


def _check_cargo_metadata(root: Path, errors: list[str]) -> None:
    """Validates crates.io packaging metadata across the workspace and all 7 crates.

    Args:
        root: Repository root directory containing ``Cargo.toml`` and ``crates/``.
        errors: Accumulator list receiving human-readable metadata diagnostics.
    """
    ws_path = root / "Cargo.toml"
    if not ws_path.is_file():
        return
    with ws_path.open("rb") as fh:
        ws = tomllib.load(fh)
    ws_pkg = ws.get("workspace", {}).get("package", {})
    ws_deps = ws.get("workspace", {}).get("dependencies", {})
    for internal in ("vivarium-schema", "vivarium-core", "vivarium-python", "vivarium-codegen"):
        entry = ws_deps.get(internal)
        if isinstance(entry, dict) and not entry.get("version"):
            errors.append(f"Cargo.toml: internal workspace dependency `{internal}` is missing `version`")
    required_keys = (
        "description",
        "license",
        "repository",
        "homepage",
        "documentation",
        "readme",
        "keywords",
        "categories",
    )
    for member in ws.get("workspace", {}).get("members", []):
        crate_toml = root / member / "Cargo.toml"
        if not crate_toml.is_file():
            continue
        with crate_toml.open("rb") as fh:
            data = tomllib.load(fh)
        pkg = data.get("package", {})
        for key in required_keys:
            val = pkg.get(key)
            if isinstance(val, dict) and val.get("workspace") is True:
                if not ws_pkg.get(key):
                    errors.append(f"{member}/Cargo.toml: inherited `{key}` is missing from [workspace.package]")
            elif not val:
                errors.append(f"{member}/Cargo.toml: missing crates.io metadata field `{key}`")


def _snake_to_pascal(name: str) -> str:
    """Converts a ``snake_case`` identifier into ``PascalCase``.

    Args:
        name: Lowercase underscore-delimited field name.

    Returns:
        Converted ``PascalCase`` identifier.
    """
    return "".join(part[:1].upper() + part[1:] for part in name.split("_") if part)


def _snake_to_camel(name: str) -> str:
    """Converts a ``snake_case`` identifier into ``camelCase``.

    Args:
        name: Lowercase underscore-delimited field name.

    Returns:
        Converted ``camelCase`` identifier.
    """
    pascal = _snake_to_pascal(name)
    return pascal[:1].lower() + pascal[1:] if pascal else ""


def _check_abi_and_config_parity(root: Path, errors: list[str]) -> None:
    """Verifies C99 ABI symbol and ``vivarium_host_config_t`` parity across all 4 non-Rust bindings.

    Args:
        root: Repository root directory containing header and binding source files.
        errors: Accumulator list receiving human-readable parity diagnostics.
    """
    header = root / "crates/vivarium-ffi/include/vivarium_ffi.h"
    if not header.is_file():
        return
    h_text = header.read_text(encoding="utf-8")
    symbols = re.findall(r"VIVARIUM_FFI_API\s+[\w\s\*]+?\b(vivarium_[a-z0-9_]+)\s*\(", h_text)
    m_cfg = re.search(r"typedef\s+struct\s+vivarium_host_config\s*\{(.*?)\}\s*vivarium_host_config_t;", h_text, re.DOTALL)
    cfg_fields: list[str] = []
    if m_cfg:
        for line in m_cfg.group(1).splitlines():
            clean = line.split("//", 1)[0].strip()
            mf = re.match(r"[\w\s\*]+?\b([a-z][a-z0-9_]*)\s*;", clean)
            if mf and mf.group(1) != "schema_json":
                cfg_fields.append(mf.group(1))

    # Documented intentional omissions: pump loops own try_pop_event; managed/sandboxed runtimes omit DLPack pointers.
    sym_allowlist = {
        "csharp": {"vivarium_host_try_pop_event", "vivarium_shm_export_dlpack"},
        "cpp": {"vivarium_host_try_pop_event"},
        "go": {"vivarium_host_try_pop_event", "vivarium_shm_export_dlpack"},
        "ts": {"vivarium_host_try_pop_event", "vivarium_shm_export_dlpack"},
    }
    sym_targets = {
        "csharp": root / "bindings/csharp/Vivarium/NativeFfi.g.cs",
        "cpp": root / "bindings/cpp/include/vivarium/vivarium.hpp",
        "go": root / "bindings/go/ffi_abi_gen.go",
        "ts": root / "bindings/typescript/src/ffi_abi.gen.ts",
    }
    texts = {k: p.read_text(encoding="utf-8") for k, p in sym_targets.items() if p.is_file()}
    for lang, key in (("csharp", "csharp"), ("cpp", "cpp"), ("go", "go"), ("ts", "ts")):
        if key not in texts:
            continue
        allowed = sym_allowlist[lang]
        for sym in symbols:
            if sym in allowed:
                continue
            if f'"{sym}"' not in texts[key] and re.search(rf"\b{re.escape(sym)}\b", texts[key]) is None:
                errors.append(f"ABI parity ({key}): missing binding for `{sym}`")

    opt_targets = {
        "csharp": (root / "bindings/csharp/Vivarium/VivariumHost.cs", _snake_to_pascal),
        "cpp": (root / "bindings/cpp/include/vivarium/vivarium.hpp", lambda f: f),
        "go": (root / "bindings/go/types.go", _snake_to_pascal),
        "ts": (root / "bindings/typescript/src/types.ts", _snake_to_camel),
        "docs": (root / "docs/guide/reference/cli-and-config.md", lambda f: f),
    }
    for key, (path, conv) in opt_targets.items():
        if not path.is_file():
            continue
        content = path.read_text(encoding="utf-8")
        for field in cfg_fields:
            expected = conv(field)
            if not re.search(rf"\b{re.escape(expected)}\b", content):
                errors.append(f"HostConfig parity ({key}): missing `{expected}` (from `{field}`)")

    ts_host = root / "bindings/typescript/src/host.ts"
    if ts_host.is_file():
        ts_text = ts_host.read_text(encoding="utf-8")
        if re.search(r"\bexport\s+function\s+exportPythonSdk\b", ts_text) is None:
            errors.append("API parity (ts): missing exported `exportPythonSdk` wrapper in bindings/typescript/src/host.ts")


def _run_self_test() -> int:
    """Runs built-in negative tests proving every checker catches undocumented items.

    Returns:
        Exit code ``0`` when all self-tests pass.
    """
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

        # C++ negative test: undocumented private nested struct
        cpp = d / "bad.hpp"
        cpp.write_text(
            "/// @file bad.hpp\n/// @brief Bad C++ header.\n"
            "/// @brief Outer class.\nclass Outer {\nprivate:\nstruct Hidden {};\n};\n",
            encoding="utf-8",
        )
        assert any("Hidden" in e for e in _check_cpp_header_doxygen(cpp, "bad.hpp", check_private=True))

        # Python negative test: missing Args & Returns on public + missing doc on private helper
        py = d / "bad.py"
        py.write_text(
            '"""Mod."""\ndef f(x: int) -> int:\n    """Compute."""\n    return x\n'
            "def _helper() -> int:\n    return 1\n",
            encoding="utf-8",
        )
        py_errs = _check_python_file(py, "bad.py")
        assert any("Args:" in e for e in py_errs) and any("Returns:" in e for e in py_errs)
        assert any("_helper" in e for e in py_errs)

        # C# negative test: undocumented private method
        cs = d / "Bad.cs"
        cs.write_text(
            "/// <summary>Host.</summary>\ninternal sealed class Bad {\n    private void Hidden() {}\n}\n",
            encoding="utf-8",
        )
        assert any("Hidden" in e for e in _check_csharp_source(cs, "Bad.cs"))

        # Go negative test: missing package comment, bad exported start, missing unexported doc
        go = d / "bad.go"
        go.write_text(
            "package demo\n// Returns zero.\nfunc Zero() int { return 0 }\nfunc helper() {}\n",
            encoding="utf-8",
        )
        go_errs = _check_go_file(go, "bad.go", require_pkg_doc=True, check_unexported=True)
        assert any("Package" in e for e in go_errs)
        assert any("start with `Zero`" in e for e in go_errs)
        assert any("helper" in e for e in go_errs)

        # TS negative test: single-line TSDoc, missing @param, and undocumented private method
        ts = d / "bad.ts"
        ts.write_text(
            "/** Single line. */\nexport function foo(x: number): number { return x; }\n"
            "/** Class doc.\n */\nexport class Bar {\n  private helper(): void {}\n}\n",
            encoding="utf-8",
        )
        ts_errs = _check_ts_file(ts, "bad.ts", require_pkg_doc=True, check_private=True)
        assert any("@packageDocumentation" in e for e in ts_errs)
        assert any("multi-line" in e for e in ts_errs)
        assert any("@param x -" in e for e in ts_errs)
        assert any("helper" in e for e in ts_errs)

        # Inline comment negative test: >= 80 code lines with zero inline comments
        src = d / "crates" / "demo" / "big.rs"
        src.parent.mkdir(parents=True)
        src.write_text("\n".join(f"let x{i} = {i};" for i in range(90)) + "\n", encoding="utf-8")
        assert any("inline comment" in e for e in _check_inline_comments(d))

        # Quote-aware line comment stripping must preserve `//` inside string literals.
        stripped = _strip_line_comments('const url = "https://example.com//path"; // real comment')
        assert stripped == 'const url = "https://example.com//path"; '

        # Deeply nested C# members (> 8 spaces) must still be checked for XML docs.
        cs_nested = d / "Nested.cs"
        cs_nested.write_text(
            "/// <summary>Outer.</summary>\ninternal sealed class Outer {\n"
            "    /// <summary>Inner.</summary>\n    private sealed class Inner {\n"
            "            private void DeepMethod() {}\n    }\n}\n",
            encoding="utf-8",
        )
        assert any("DeepMethod" in e for e in _check_csharp_source(cs_nested, "Nested.cs"))

        # TS protected methods must also carry TSDoc comments.
        ts_prot = d / "prot.ts"
        ts_prot.write_text(
            "/** Class doc.\n */\nexport class Base {\n    protected helper(): void {}\n}\n",
            encoding="utf-8",
        )
        assert any("protected method `helper`" in e for e in _check_ts_file(ts_prot, "prot.ts", require_pkg_doc=False, check_private=True))

        # CMake build output directories must be ignored by inline-comment scanning.
        cmake_cpp = d / "samples" / "cpp" / "build" / "CMakeFiles" / "CompilerIdCXX" / "CMakeCXXCompilerId.cpp"
        cmake_cpp.parent.mkdir(parents=True)
        cmake_cpp.write_text("\n".join(f"int v{i} = {i};" for i in range(90)) + "\n", encoding="utf-8")
        assert not any("CMakeCXXCompilerId.cpp" in e for e in _check_inline_comments(d))

        # --require-built-artifacts must fail when generated/compiled artifacts are absent.
        req_errs = run_all_checks(d, require_built_artifacts=True)
        assert any("Vivarium.xml" in e for e in req_errs)

        # ABI & HostConfig parity check must flag missing symbol and config field.
        hdr = d / "crates/vivarium-ffi/include/vivarium_ffi.h"
        hdr.parent.mkdir(parents=True)
        hdr.write_text(
            "typedef struct vivarium_host_config {\n"
            "    const char* schema_json;\n"
            "    const char* xdg_runtime_dir;\n"
            "} vivarium_host_config_t;\n"
            "VIVARIUM_FFI_API int32_t vivarium_sample_fn(void);\n",
            encoding="utf-8",
        )
        cs_nm = d / "bindings/csharp/Vivarium/NativeFfi.g.cs"
        cs_nm.parent.mkdir(parents=True)
        cs_nm.write_text("", encoding="utf-8")
        cs_host = d / "bindings/csharp/Vivarium/VivariumHost.cs"
        cs_host.write_text("", encoding="utf-8")
        parity_errs: list[str] = []
        _check_abi_and_config_parity(d, parity_errs)
        assert any("vivarium_sample_fn" in e for e in parity_errs)
        assert any("XdgRuntimeDir" in e for e in parity_errs)

    print("check_docs_and_versions self-test passed.")
    return 0


def main(argv: list[str] | None = None) -> int:
    """CLI entry point for version, doc-comment, and inline-comment verification.

    Args:
        argv: Optional argument list overriding ``sys.argv[1:]``.

    Returns:
        Exit code ``0`` when all checks pass, ``1`` otherwise.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit checks.")
    parser.add_argument(
        "--require-built-artifacts",
        action="store_true",
        help="Fail if required generated contracts or Vivarium.xml are missing.",
    )
    parser.add_argument(
        "--root", type=Path, default=Path("."), help="Repository root directory to scan."
    )
    args = parser.parse_args(argv)
    if args.self_test:
        return _run_self_test()

    errors = run_all_checks(args.root.resolve(), require_built_artifacts=args.require_built_artifacts)
    for e in errors:
        print(e)
    if errors:
        print(f"Found {len(errors)} version/documentation issue(s).")
        return 1
    print("Version and documentation checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
