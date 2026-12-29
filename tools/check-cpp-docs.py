"""Verify C++ Doxygen coverage, @-command completeness, and explanatory inline comments.

Checks all C++ headers, implementation files, and tests under ``cpp/`` for:

- Leading ``/// @file <basename>`` and ``/// @brief`` blocks matching the file name.
- Triple-slash ``///`` Doxygen style (forbids ``/**`` and ``/*!``).
- Doxygen coverage for named namespaces (in headers), public ``VIVARIUM_*`` macros,
  enums and every enumerator, classes/structs/unions, aliases, variables/constants,
  member fields (public and private), and non-deleted functions/constructors/destructors/operators.
- Mandatory direction tags (``@param[in]``, ``@param[out]``, or ``@param[in,out]``) on
  every documented parameter; bare ``@param`` is rejected.
- Mandatory ``@tparam`` entries for every template parameter and ``@return`` for
  non-void, non-constructor, non-destructor, non-deleted functions.
- Explanatory inline ``//`` comments inside non-trivial implementation and test files.
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

CPP_ROOTS: tuple[tuple[Path, str], ...] = (
    (Path("cpp/include/vivarium"), "header"),
    (Path("cpp/src"), "src"),
    (Path("cpp/tests"), "test"),
    (Path("samples/Vivarium.CppSample"), "src"),
)

DECL_SPECIFIER_SKIP = frozenset(
    {
        "inline",
        "constexpr",
        "consteval",
        "constinit",
        "static",
        "virtual",
        "explicit",
        "friend",
        "extern",
        "mutable",
        "thread_local",
        "const",
        "volatile",
        "typename",
    }
)

TYPE_MODIFIER_WORDS = frozenset(
    {
        "const",
        "volatile",
        "struct",
        "class",
        "enum",
        "union",
        "typename",
        "signed",
        "unsigned",
        "short",
        "long",
    }
)

BUILTIN_TYPE_WORDS = frozenset(
    {
        "void",
        "bool",
        "char",
        "wchar_t",
        "char8_t",
        "char16_t",
        "char32_t",
        "short",
        "int",
        "long",
        "float",
        "double",
        "auto",
    }
)

MACRO_PAREN_CALLS = frozenset(
    {
        "VIVARIUM_ENUM",
        "VIVARIUM_DTO",
        "VIVARIUM_EMPTY_DTO",
    }
)

PUBLIC_MACRO_RE = re.compile(r"^#\s*define\s+(VIVARIUM_[A-Za-z0-9_]+)(?:\(([^)]*)\))?")
COND_RE = re.compile(r"(?:^|\s)@cond\b")
ENDCOND_RE = re.compile(r"(?:^|\s)@endcond\b")
PRESERVED_COMMENT_PREFIXES = ("// NOLINT", "// clang-format")

MULTI_OPS = (
    "<=>",
    "::",
    "->",
    "<<",
    ">>",
    "==",
    "!=",
    "<=",
    ">=",
    "&&",
    "||",
    "++",
    "--",
    "+=",
    "-=",
    "*=",
    "/=",
    "%=",
    "&=",
    "|=",
    "^=",
    "...",
)


@dataclass(frozen=True)
class Token:
    """Lexical token emitted from C++ source text."""

    kind: str  # PREPROC, DOX, COMMENT, BLANK, IDENT, OP, LIT
    text: str
    line: int


@dataclass
class Scope:
    """Enclosing lexical scope during C++ declaration scanning."""

    kind: str  # global, namespace, class, enum, function_body, braced_init
    name: str = ""
    brace_depth: int = 0
    enum_expect_value: bool = False
    enum_paren_depth: int = 0
    enum_bracket_depth: int = 0
    enum_brace_depth: int = 0


def _infer_mode(path: Path, default_mode: str | None = None) -> str:
    if path.suffix in {".hpp", ".h"}:
        return "header"
    if default_mode is not None:
        return default_mode
    return "test" if "tests" in path.parts else "src"


def _is_raw_string_start(line: str, idx: int) -> str | None:
    for prefix in ('R"', 'u8R"', 'uR"', 'UR"', 'LR"'):
        if line.startswith(prefix, idx):
            return prefix
    return None


def _tokens_on_line_empty(tokens: list[Token], line_no: int) -> bool:
    return not tokens or tokens[-1].line != line_no


def _tokenize_cpp(text: str, rel: str, errors: list[str]) -> list[Token]:
    """Tokenize C++ source into structural tokens, Doxygen blocks, comments, and macros."""
    lines = text.splitlines()
    tokens: list[Token] = []
    in_block_comment = False
    in_raw_string = False
    raw_delim = ""
    dox_lines: list[str] = []
    dox_start_line = 0

    def flush_dox() -> None:
        nonlocal dox_lines, dox_start_line
        if dox_lines:
            tokens.append(Token("DOX", "\n".join(dox_lines), dox_start_line))
            dox_lines = []
            dox_start_line = 0

    line_idx = 0
    total_lines = len(lines)
    while line_idx < total_lines:
        line_no = line_idx + 1
        line = lines[line_idx]
        n = len(line)
        i = 0

        if in_raw_string:
            end_marker = f'){raw_delim}"'
            pos = line.find(end_marker)
            if pos == -1:
                line_idx += 1
                continue
            in_raw_string = False
            i = pos + len(end_marker)
            tokens.append(Token("LIT", '""', line_no))

        if in_block_comment:
            end_pos = line.find("*/")
            if end_pos == -1:
                line_idx += 1
                continue
            in_block_comment = False
            i = end_pos + 2

        while i < n and line[i] in " \t\r":
            i += 1

        if i >= n:
            if not in_block_comment and not in_raw_string:
                flush_dox()
                tokens.append(Token("BLANK", "", line_no))
            line_idx += 1
            continue

        if line[i] == "#" and _tokens_on_line_empty(tokens, line_no):
            flush_dox()
            parts = [line[i:].rstrip()]
            while parts[-1].endswith("\\") and line_idx + 1 < total_lines:
                line_idx += 1
                parts.append(lines[line_idx].rstrip())
            tokens.append(Token("PREPROC", "\n".join(parts), line_no))
            line_idx += 1
            continue

        while i < n:
            ch = line[i]
            if ch in " \t\r":
                i += 1
                continue

            if line.startswith("///", i):
                dox_line = line[i + 3 :].strip()
                if COND_RE.search(dox_line) or ENDCOND_RE.search(dox_line):
                    flush_dox()
                    tokens.append(Token("DOX", dox_line, line_no))
                else:
                    if not dox_lines:
                        dox_start_line = line_no
                    dox_lines.append(dox_line)
                break

            if line.startswith("//", i):
                flush_dox()
                tokens.append(Token("COMMENT", line[i:].strip(), line_no))
                break

            if line.startswith("/*", i):
                flush_dox()
                if line.startswith(("/**", "/*!"), i) and not line.startswith("/**/", i):
                    errors.append(
                        f"{rel}:{line_no}: use '///' Doxygen blocks instead of '/**' or '/*!'"
                    )
                end_pos = line.find("*/", i + 2)
                if end_pos == -1:
                    in_block_comment = True
                    break
                i = end_pos + 2
                continue

            flush_dox()

            raw_prefix = _is_raw_string_start(line, i)
            if raw_prefix is not None:
                paren_pos = line.find("(", i + len(raw_prefix))
                if paren_pos != -1:
                    delim = line[i + len(raw_prefix) : paren_pos]
                    end_marker = f'){delim}"'
                    end_pos = line.find(end_marker, paren_pos + 1)
                    tokens.append(Token("LIT", '""', line_no))
                    if end_pos == -1:
                        in_raw_string = True
                        raw_delim = delim
                        break
                    i = end_pos + len(end_marker)
                    continue

            if ch == '"':
                j = i + 1
                while j < n:
                    if line[j] == "\\":
                        j += 2
                        continue
                    if line[j] == '"':
                        j += 1
                        break
                    j += 1
                tokens.append(Token("LIT", line[i:j], line_no))
                i = j
                continue

            if ch == "'" and (i == 0 or not (line[i - 1].isalnum() or line[i - 1] == "_")):
                j = i + 1
                while j < n:
                    if line[j] == "\\":
                        j += 2
                        continue
                    if line[j] == "'":
                        j += 1
                        break
                    j += 1
                tokens.append(Token("LIT", line[i:j], line_no))
                i = j
                continue

            if ch.isalpha() or ch == "_":
                j = i + 1
                while j < n and (line[j].isalnum() or line[j] == "_"):
                    j += 1
                tokens.append(Token("IDENT", line[i:j], line_no))
                i = j
                continue

            if ch.isdigit():
                j = i + 1
                while j < n and (line[j].isalnum() or line[j] in "._'"):
                    if line[j] in "eEpP" and j + 1 < n and line[j + 1] in "+-":
                        j += 2
                        continue
                    j += 1
                tokens.append(Token("LIT", line[i:j], line_no))
                i = j
                continue

            matched_op: str | None = None
            for op in MULTI_OPS:
                if line.startswith(op, i):
                    matched_op = op
                    break
            if matched_op is not None:
                tokens.append(Token("OP", matched_op, line_no))
                i += len(matched_op)
                continue

            tokens.append(Token("OP", ch, line_no))
            i += 1

        line_idx += 1

    flush_dox()
    return tokens


def _split_top_level(tokens: list[Token], sep: str = ",") -> list[list[Token]]:
    """Split tokens by separator at bracket/paren/angle/brace depth 0."""
    chunks: list[list[Token]] = []
    cur: list[Token] = []
    paren = 0
    bracket = 0
    brace = 0
    angle = 0
    for tok in tokens:
        if tok.kind == "OP":
            if tok.text == "(":
                paren += 1
            elif tok.text == ")":
                paren = max(0, paren - 1)
            elif tok.text == "[":
                bracket += 1
            elif tok.text == "]":
                bracket = max(0, bracket - 1)
            elif tok.text == "{":
                brace += 1
            elif tok.text == "}":
                brace = max(0, brace - 1)
            elif tok.text == "<" and paren == 0 and bracket == 0 and brace == 0:
                angle += 1
            elif tok.text == ">" and paren == 0 and bracket == 0 and brace == 0:
                angle = max(0, angle - 1)
            elif tok.text == ">>" and paren == 0 and bracket == 0 and brace == 0 and angle >= 2:
                angle -= 2
            elif tok.text == sep and paren == 0 and bracket == 0 and brace == 0 and angle == 0:
                chunks.append(cur)
                cur = []
                continue
        cur.append(tok)
    if cur:
        chunks.append(cur)
    return chunks


def _extract_tparam_names(tmpl_tokens: list[Token]) -> list[str]:
    """Extract parameter names from a ``template <...>`` token slice."""
    names: list[str] = []
    for chunk in _split_top_level(tmpl_tokens, ","):
        head: list[Token] = []
        paren = 0
        bracket = 0
        brace = 0
        angle = 0
        for tok in chunk:
            if tok.kind == "OP":
                if tok.text == "(":
                    paren += 1
                elif tok.text == ")":
                    paren = max(0, paren - 1)
                elif tok.text == "[":
                    bracket += 1
                elif tok.text == "]":
                    bracket = max(0, bracket - 1)
                elif tok.text == "{":
                    brace += 1
                elif tok.text == "}":
                    brace = max(0, brace - 1)
                elif tok.text == "<":
                    angle += 1
                elif tok.text == ">":
                    angle = max(0, angle - 1)
                elif tok.text == "=" and paren == 0 and bracket == 0 and brace == 0 and angle == 0:
                    break
            head.append(tok)
        if not head:
            continue
        last = head[-1]
        if last.kind == "IDENT" and last.text not in {"typename", "class"}:
            names.append(last.text)
    return names


def _extract_param_names(param_tokens: list[Token]) -> list[str]:
    """Extract named parameter identifiers from a function parameter list ``( ... )``."""
    if not param_tokens:
        return []
    if len(param_tokens) == 1 and param_tokens[0].text == "void":
        return []
    names: list[str] = []
    for chunk in _split_top_level(param_tokens, ","):
        if not chunk:
            continue
        if len(chunk) == 1 and chunk[0].kind == "OP" and chunk[0].text == "...":
            continue
        # Strip C++ attributes such as [[maybe_unused]].
        filtered: list[Token] = []
        i = 0
        while i < len(chunk):
            if (
                chunk[i].kind == "OP"
                and chunk[i].text == "["
                and i + 1 < len(chunk)
                and chunk[i + 1].kind == "OP"
                and chunk[i + 1].text == "["
            ):
                bdepth = 0
                while i < len(chunk):
                    if chunk[i].kind == "OP" and chunk[i].text == "[":
                        bdepth += 1
                    elif chunk[i].kind == "OP" and chunk[i].text == "]":
                        bdepth -= 1
                        if bdepth == 0:
                            i += 1
                            break
                    i += 1
                continue
            filtered.append(chunk[i])
            i += 1

        # Strip `= default_value`.
        head: list[Token] = []
        paren = 0
        bracket = 0
        brace = 0
        angle = 0
        for tok in filtered:
            if tok.kind == "OP":
                if tok.text == "(":
                    paren += 1
                elif tok.text == ")":
                    paren = max(0, paren - 1)
                elif tok.text == "[":
                    bracket += 1
                elif tok.text == "]":
                    bracket = max(0, bracket - 1)
                elif tok.text == "{":
                    brace += 1
                elif tok.text == "}":
                    brace = max(0, brace - 1)
                elif tok.text == "<":
                    angle += 1
                elif tok.text == ">":
                    angle = max(0, angle - 1)
                elif tok.text == "=" and paren == 0 and bracket == 0 and brace == 0 and angle == 0:
                    break
            head.append(tok)
        if not head:
            continue

        # Detect function pointer / reference declarator `(*name)(...)` or `(&name)(...)`.
        fn_ptr_name: str | None = None
        for idx in range(len(head) - 3):
            if (
                head[idx].kind == "OP"
                and head[idx].text == "("
                and head[idx + 1].kind == "OP"
                and head[idx + 1].text in {"*", "&"}
                and head[idx + 2].kind == "IDENT"
                and head[idx + 3].kind == "OP"
                and head[idx + 3].text == ")"
            ):
                fn_ptr_name = head[idx + 2].text
                break
        if fn_ptr_name is not None:
            names.append(fn_ptr_name)
            continue

        # Strip trailing array brackets `name[N]`.
        while len(head) >= 2 and head[-1].kind == "OP" and head[-1].text == "]":
            b = 0
            while head:
                popped = head.pop()
                if popped.kind == "OP" and popped.text == "]":
                    b += 1
                elif popped.kind == "OP" and popped.text == "[":
                    b -= 1
                    if b == 0:
                        break
        if len(head) < 2:
            continue
        last = head[-1]
        prev = head[-2]
        if (
            last.kind != "IDENT"
            or last.text in BUILTIN_TYPE_WORDS
            or last.text in TYPE_MODIFIER_WORDS
        ):
            continue
        if prev.kind == "OP" and prev.text in {"::", "<", ","}:
            continue
        if (
            prev.kind == "IDENT"
            and prev.text in TYPE_MODIFIER_WORDS
            and prev.text not in {"const", "volatile"}
        ):
            continue
        if prev.kind == "IDENT" and prev.text in {"const", "volatile"}:
            if len(head) == 2:
                continue
            prev2 = head[-3]
            if prev2.kind == "OP" and prev2.text in {"::", "<", ","}:
                continue
            if prev2.kind == "IDENT" and prev2.text in TYPE_MODIFIER_WORDS:
                continue
        names.append(last.text)
    return names


def _strip_leading_attributes(tokens: list[Token]) -> list[Token]:
    out: list[Token] = []
    i = 0
    seen_code = False
    while i < len(tokens):
        tok = tokens[i]
        if (
            not seen_code
            and tok.kind == "OP"
            and tok.text == "["
            and i + 1 < len(tokens)
            and tokens[i + 1].kind == "OP"
            and tokens[i + 1].text == "["
        ):
            depth = 0
            while i < len(tokens):
                if tokens[i].kind == "OP" and tokens[i].text == "[":
                    depth += 1
                elif tokens[i].kind == "OP" and tokens[i].text == "]":
                    depth -= 1
                    if depth == 0:
                        i += 1
                        break
                i += 1
            continue
        seen_code = True
        out.append(tok)
        i += 1
    return out


def _consume_angle_block(tokens: list[Token], start: int) -> tuple[list[Token], int]:
    """Given ``tokens[start]`` is ``<``, return ``(inner_tokens, next_index)``."""
    inner: list[Token] = []
    depth = 1
    paren = 0
    bracket = 0
    i = start + 1
    while i < len(tokens):
        tok = tokens[i]
        if tok.kind == "OP":
            if tok.text == "(":
                paren += 1
            elif tok.text == ")":
                paren = max(0, paren - 1)
            elif tok.text == "[":
                bracket += 1
            elif tok.text == "]":
                bracket = max(0, bracket - 1)
            elif paren == 0 and bracket == 0:
                if tok.text == "<":
                    depth += 1
                elif tok.text == ">":
                    depth -= 1
                    if depth == 0:
                        return inner, i + 1
                elif tok.text == ">>":
                    if depth <= 2:
                        if depth == 2:
                            inner.append(Token("OP", ">", tok.line))
                        return inner, i + 1
                    depth -= 2
                    inner.append(tok)
                    i += 1
                    continue
        inner.append(tok)
        i += 1
    return inner, i


def _find_top_level_open_paren(tokens: list[Token]) -> int:
    """Find index of function parameter-list ``(``, skipping operator/template parens."""
    angle = 0
    bracket = 0
    i = 0
    while i < len(tokens):
        tok = tokens[i]
        if (
            tok.kind == "IDENT"
            and tok.text == "alignas"
            and i + 1 < len(tokens)
            and tokens[i + 1].kind == "OP"
            and tokens[i + 1].text == "("
        ):
            pdepth = 0
            i += 1
            while i < len(tokens):
                if tokens[i].kind == "OP" and tokens[i].text == "(":
                    pdepth += 1
                elif tokens[i].kind == "OP" and tokens[i].text == ")":
                    pdepth -= 1
                    if pdepth == 0:
                        i += 1
                        break
                i += 1
            continue
        if tok.kind == "IDENT" and tok.text == "operator":
            i += 1
            if i < len(tokens) and tokens[i].kind == "OP" and tokens[i].text == "(":
                if i + 1 < len(tokens) and tokens[i + 1].kind == "OP" and tokens[i + 1].text == ")":
                    i += 2
                    continue
            elif i < len(tokens) and tokens[i].kind == "OP" and tokens[i].text == "[":
                if i + 1 < len(tokens) and tokens[i + 1].kind == "OP" and tokens[i + 1].text == "]":
                    i += 2
                    continue
            else:
                while i < len(tokens) and not (tokens[i].kind == "OP" and tokens[i].text == "("):
                    i += 1
                return i if i < len(tokens) else -1
            continue
        if tok.kind == "OP":
            if tok.text == "[":
                bracket += 1
            elif tok.text == "]":
                bracket = max(0, bracket - 1)
            elif bracket == 0:
                if tok.text == "<":
                    angle += 1
                elif tok.text == ">":
                    angle = max(0, angle - 1)
                elif tok.text == ">>" and angle >= 2:
                    angle -= 2
                elif tok.text == "(" and angle == 0:
                    return i
        i += 1
    return -1


def _has_top_level_assign_before(tokens: list[Token], limit_idx: int) -> bool:
    angle = 0
    bracket = 0
    paren = 0
    end = limit_idx if limit_idx >= 0 else len(tokens)
    for k, tok in enumerate(tokens[:end]):
        if tok.kind == "IDENT" and tok.text == "operator":
            return False
        if tok.kind == "OP":
            if tok.text == "(":
                paren += 1
            elif tok.text == ")":
                paren = max(0, paren - 1)
            elif tok.text == "[":
                bracket += 1
            elif tok.text == "]":
                bracket = max(0, bracket - 1)
            elif tok.text == "<" and paren == 0 and bracket == 0:
                angle += 1
            elif tok.text == ">" and paren == 0 and bracket == 0:
                angle = max(0, angle - 1)
            elif tok.text == ">>" and paren == 0 and bracket == 0 and angle >= 2:
                angle -= 2
            elif tok.text == "=" and paren == 0 and bracket == 0 and angle == 0:
                if k > 0 and tokens[k - 1].kind == "IDENT" and tokens[k - 1].text == "operator":
                    continue
                return True
    return False


def _validate_doc_block(
    *,
    doc: Token | None,
    decl_line: int,
    rel: str,
    kind_label: str,
    tparams: list[str],
    params: list[str],
    require_return: bool,
    errors: list[str],
) -> None:
    if doc is None:
        errors.append(f"{rel}:{decl_line}: {kind_label} missing Doxygen comment ('/// @brief ...')")
        return
    if "@brief" not in doc.text:
        errors.append(f"{rel}:{doc.line}: {kind_label} Doxygen block missing '@brief'")
    for tp in tparams:
        if not re.search(rf"@tparam\s+{re.escape(tp)}\b", doc.text):
            errors.append(f"{rel}:{doc.line}: {kind_label} Doxygen block missing '@tparam {tp}'")
    for param in params:
        if re.search(rf"@param\[(?:in|out|in,out)\]\s+{re.escape(param)}\b", doc.text):
            continue
        if re.search(rf"@param\s+{re.escape(param)}\b", doc.text):
            errors.append(
                f"{rel}:{doc.line}: {kind_label} '@param {param}' must specify direction "
                "('@param[in]', '@param[out]', or '@param[in,out]')"
            )
        else:
            errors.append(
                f"{rel}:{doc.line}: {kind_label} Doxygen block missing "
                f"'@param[in|out|in,out] {param}'"
            )
    for m in re.finditer(r"@param(?!\[(?:in|out|in,out)\])\s+([A-Za-z_][A-Za-z0-9_]*)", doc.text):
        p_name = m.group(1)
        if p_name not in params:
            errors.append(
                f"{rel}:{doc.line}: {kind_label} bare '@param {p_name}' without direction tag "
                "([in], [out], or [in,out])"
            )
    if require_return and not re.search(r"@returns?\b", doc.text):
        errors.append(f"{rel}:{doc.line}: {kind_label} Doxygen block missing '@return'")


def check_cpp_file(path: Path, default_mode: str | None = None) -> list[str]:
    """Validate Doxygen coverage, @-commands, and inline comments for a C++ file."""
    rel = path.as_posix()
    mode = _infer_mode(path, default_mode)
    text = path.read_text(encoding="utf-8")
    errors: list[str] = []

    tokens: list[Token] = _tokenize_cpp(text, rel, errors)

    # Verify leading @file <basename> and @brief Doxygen block before first code declaration.
    saw_file_doc = False
    file_name_mismatch: str | None = None
    for tok in tokens:
        if tok.kind in {"PREPROC", "BLANK", "COMMENT"}:
            continue
        if tok.kind == "DOX":
            m_file = re.search(r"(?:^|\s)@file\s+(\S+)", tok.text)
            if m_file and re.search(r"(?:^|\s)@brief\b", tok.text):
                if m_file.group(1) != path.name:
                    file_name_mismatch = m_file.group(1)
                saw_file_doc = True
                break
            continue
        break
    if not saw_file_doc:
        errors.append(
            f"{rel}:1: file missing top-level Doxygen header "
            f"('/// @file {path.name}' and '/// @brief')"
        )
    elif file_name_mismatch is not None:
        errors.append(
            f"{rel}:1: '@file {file_name_mismatch}' does not match file name '{path.name}'"
        )

    scopes: list[Scope] = [Scope("global")]
    pending_doc: Token | None = None
    cond_depth = 0
    inline_comment_count = 0
    func_body_code_lines: set[int] = set()

    n_tok = len(tokens)
    idx = 0

    while idx < n_tok:
        tok = tokens[idx]

        # Skip regions excluded from Doxygen via @cond ... @endcond.
        if tok.kind == "DOX":
            if COND_RE.search(tok.text):
                cond_depth += 1
                pending_doc = None
                idx += 1
                continue
            if ENDCOND_RE.search(tok.text):
                if cond_depth > 0:
                    cond_depth -= 1
                pending_doc = None
                idx += 1
                continue
        if cond_depth > 0:
            idx += 1
            continue

        cur_scope = scopes[-1]

        if cur_scope.kind == "function_body":
            if tok.kind == "COMMENT" and not tok.text.startswith(PRESERVED_COMMENT_PREFIXES):
                inline_comment_count += 1
            elif tok.kind == "OP" and tok.text == "{":
                cur_scope.brace_depth += 1
            elif tok.kind == "OP" and tok.text == "}":
                cur_scope.brace_depth -= 1
                if cur_scope.brace_depth == 0:
                    scopes.pop()
            elif tok.kind not in {"PREPROC", "BLANK", "DOX"}:
                func_body_code_lines.add(tok.line)
            idx += 1
            continue

        if cur_scope.kind == "braced_init":
            if tok.kind == "OP" and tok.text == "{":
                cur_scope.brace_depth += 1
            elif tok.kind == "OP" and tok.text == "}":
                cur_scope.brace_depth -= 1
                if cur_scope.brace_depth == 0:
                    scopes.pop()
            idx += 1
            continue

        if cur_scope.kind == "enum":
            if tok.kind == "DOX":
                pending_doc = tok
                idx += 1
                continue
            if tok.kind in {"BLANK", "PREPROC"}:
                if (
                    tok.kind == "PREPROC"
                    and not tok.text.startswith(("#if", "#else", "#elif", "#endif"))
                ) or tok.kind == "BLANK":
                    pending_doc = None
                idx += 1
                continue
            if tok.kind == "COMMENT":
                if not tok.text.startswith(PRESERVED_COMMENT_PREFIXES):
                    pending_doc = None
                idx += 1
                continue
            if cur_scope.enum_expect_value:
                if tok.kind == "OP":
                    if tok.text == "(":
                        cur_scope.enum_paren_depth += 1
                    elif tok.text == ")":
                        cur_scope.enum_paren_depth = max(0, cur_scope.enum_paren_depth - 1)
                    elif tok.text == "[":
                        cur_scope.enum_bracket_depth += 1
                    elif tok.text == "]":
                        cur_scope.enum_bracket_depth = max(0, cur_scope.enum_bracket_depth - 1)
                    elif tok.text == "{":
                        cur_scope.enum_brace_depth += 1
                    elif tok.text == "}":
                        if (
                            cur_scope.enum_paren_depth == 0
                            and cur_scope.enum_bracket_depth == 0
                            and cur_scope.enum_brace_depth == 0
                        ):
                            cur_scope.enum_expect_value = False
                            pending_doc = None
                            scopes.pop()
                            idx += 1
                            if (
                                idx + 1 < n_tok
                                and tokens[idx].kind == "IDENT"
                                and tokens[idx + 1].kind == "OP"
                                and tokens[idx + 1].text == ";"
                            ):
                                idx += 2
                                continue
                            if idx < n_tok and tokens[idx].kind == "OP" and tokens[idx].text == ";":
                                idx += 1
                            continue
                        cur_scope.enum_brace_depth = max(0, cur_scope.enum_brace_depth - 1)
                    elif (
                        tok.text == ","
                        and cur_scope.enum_paren_depth == 0
                        and cur_scope.enum_bracket_depth == 0
                        and cur_scope.enum_brace_depth == 0
                    ):
                        cur_scope.enum_expect_value = False
                        pending_doc = None
                idx += 1
                continue
            if tok.kind == "OP" and tok.text == "}":
                pending_doc = None
                scopes.pop()
                idx += 1
                if (
                    idx + 1 < n_tok
                    and tokens[idx].kind == "IDENT"
                    and tokens[idx + 1].kind == "OP"
                    and tokens[idx + 1].text == ";"
                ):
                    idx += 2
                    continue
                if idx < n_tok and tokens[idx].kind == "OP" and tokens[idx].text == ";":
                    idx += 1
                continue
            if tok.kind == "IDENT":
                _validate_doc_block(
                    doc=pending_doc,
                    decl_line=tok.line,
                    rel=rel,
                    kind_label=f"enumerator '{tok.text}'",
                    tparams=[],
                    params=[],
                    require_return=False,
                    errors=errors,
                )
                pending_doc = None
                cur_scope.enum_expect_value = True
                idx += 1
                continue
            idx += 1
            continue

        # Scope is global, namespace, or class.
        if tok.kind == "DOX":
            pending_doc = tok
            idx += 1
            continue
        if tok.kind == "COMMENT":
            if not tok.text.startswith(PRESERVED_COMMENT_PREFIXES):
                pending_doc = None
            idx += 1
            continue
        if tok.kind == "PREPROC":
            m_macro = PUBLIC_MACRO_RE.match(tok.text)
            if m_macro is not None:
                macro_name = m_macro.group(1)
                raw_params = m_macro.group(2)
                macro_params = [
                    p.strip()
                    for p in (raw_params.split(",") if raw_params else [])
                    if p.strip() and p.strip() != "..."
                ]
                _validate_doc_block(
                    doc=pending_doc,
                    decl_line=tok.line,
                    rel=rel,
                    kind_label=f"macro '{macro_name}'",
                    tparams=[],
                    params=macro_params,
                    require_return=False,
                    errors=errors,
                )
                pending_doc = None
            elif tok.text.startswith(("#pragma", "#include", "#define")):
                pending_doc = None
            idx += 1
            continue
        if tok.kind == "BLANK":
            pending_doc = None
            idx += 1
            continue
        if tok.kind == "OP" and tok.text == "}":
            pending_doc = None
            if len(scopes) > 1:
                scopes.pop()
            idx += 1
            # Skip optional trailing C typedef alias identifier before ';'.
            if (
                idx + 1 < n_tok
                and tokens[idx].kind == "IDENT"
                and tokens[idx + 1].kind == "OP"
                and tokens[idx + 1].text == ";"
            ):
                idx += 2
                continue
            if idx < n_tok and tokens[idx].kind == "OP" and tokens[idx].text == ";":
                idx += 1
            continue
        if tok.kind == "OP" and tok.text == ";":
            pending_doc = None
            idx += 1
            continue

        if (
            cur_scope.kind == "class"
            and tok.kind == "IDENT"
            and tok.text in {"public", "protected", "private"}
            and idx + 1 < n_tok
            and tokens[idx + 1].kind == "OP"
            and tokens[idx + 1].text == ":"
        ):
            pending_doc = None
            idx += 2
            continue

        decl_doc = pending_doc
        pending_doc = None
        tparams: list[str] = []

        if (
            tok.kind == "IDENT"
            and tok.text == "extern"
            and idx + 1 < n_tok
            and tokens[idx + 1].text == "template"
        ):
            while idx < n_tok and not (tokens[idx].kind == "OP" and tokens[idx].text == ";"):
                idx += 1
            idx += 1
            continue

        if tok.kind == "IDENT" and tok.text == "template":
            if idx + 1 < n_tok and tokens[idx + 1].kind == "OP" and tokens[idx + 1].text == "<":
                tmpl_inner, idx = _consume_angle_block(tokens, idx + 1)
                tparams = _extract_tparam_names(tmpl_inner)
                while idx < n_tok and tokens[idx].kind in {"BLANK", "COMMENT", "PREPROC"}:
                    idx += 1
                if idx >= n_tok:
                    break
                tok = tokens[idx]
            else:
                while idx < n_tok and not (tokens[idx].kind == "OP" and tokens[idx].text == ";"):
                    idx += 1
                idx += 1
                continue

        if tok.kind == "IDENT" and tok.text == "static_assert":
            pdepth = 0
            while idx < n_tok:
                if tokens[idx].kind == "OP" and tokens[idx].text == "(":
                    pdepth += 1
                elif tokens[idx].kind == "OP" and tokens[idx].text == ")":
                    pdepth = max(0, pdepth - 1)
                elif tokens[idx].kind == "OP" and tokens[idx].text == ";" and pdepth == 0:
                    idx += 1
                    break
                idx += 1
            continue

        if tok.kind == "IDENT" and tok.text in MACRO_PAREN_CALLS:
            idx += 1
            while idx < n_tok and tokens[idx].kind in {"BLANK", "COMMENT", "PREPROC"}:
                idx += 1
            if idx < n_tok and tokens[idx].kind == "OP" and tokens[idx].text == "(":
                pdepth = 0
                while idx < n_tok:
                    if tokens[idx].kind == "OP" and tokens[idx].text == "(":
                        pdepth += 1
                    elif tokens[idx].kind == "OP" and tokens[idx].text == ")":
                        pdepth -= 1
                        if pdepth == 0:
                            idx += 1
                            break
                    idx += 1
            if idx < n_tok and tokens[idx].kind == "OP" and tokens[idx].text == ";":
                idx += 1
            continue

        if (
            tok.kind == "IDENT"
            and tok.text == "friend"
            and idx + 1 < n_tok
            and tokens[idx + 1].kind == "IDENT"
            and tokens[idx + 1].text in {"class", "struct", "union"}
        ):
            while idx < n_tok and not (tokens[idx].kind == "OP" and tokens[idx].text == ";"):
                idx += 1
            idx += 1
            continue

        if tok.kind == "IDENT" and tok.text == "namespace":
            ns_tokens: list[Token] = []
            j = idx + 1
            while j < n_tok and not (tokens[j].kind == "OP" and tokens[j].text in {"{", ";"}):
                ns_tokens.append(tokens[j])
                j += 1
            is_named = bool(ns_tokens)
            is_alias = any(t.kind == "OP" and t.text == "=" for t in ns_tokens)
            if is_named and (mode == "header" or is_alias):
                ns_name = "".join(t.text for t in ns_tokens if t.kind != "OP" or t.text == "::")
                _validate_doc_block(
                    doc=decl_doc,
                    decl_line=tok.line,
                    rel=rel,
                    kind_label=f"namespace '{ns_name}'",
                    tparams=[],
                    params=[],
                    require_return=False,
                    errors=errors,
                )
            if j < n_tok and tokens[j].kind == "OP" and tokens[j].text == "{":
                scopes.append(Scope("namespace", brace_depth=1))
            idx = j + 1
            continue

        # Collect header tokens of a general declaration up to `;` or `{` (at depth 0).
        decl_tokens: list[Token] = []
        paren = 0
        bracket = 0
        angle = 0
        end_kind = ""
        while idx < n_tok:
            cur = tokens[idx]
            if cur.kind in {"DOX", "COMMENT", "BLANK", "PREPROC"}:
                idx += 1
                continue
            if cur.kind == "OP":
                if cur.text == "(":
                    paren += 1
                elif cur.text == ")":
                    paren = max(0, paren - 1)
                elif cur.text == "[":
                    bracket += 1
                elif cur.text == "]":
                    bracket = max(0, bracket - 1)
                elif cur.text == "<" and paren == 0 and bracket == 0:
                    angle += 1
                elif cur.text == ">" and paren == 0 and bracket == 0:
                    angle = max(0, angle - 1)
                elif cur.text == ">>" and paren == 0 and bracket == 0 and angle >= 2:
                    angle -= 2
                elif paren == 0 and bracket == 0 and cur.text in {";", "{"}:
                    end_kind = cur.text
                    idx += 1
                    break
            decl_tokens.append(cur)
            idx += 1

        if not decl_tokens:
            continue

        stripped_decl = _strip_leading_attributes(decl_tokens)
        if not stripped_decl:
            if end_kind == "{":
                scopes.append(Scope("braced_init", brace_depth=1))
            continue

        # Handle `extern "C"` prefix on exported C ABI function definitions in `.cpp` files.
        stripped_decl = [
            t
            for idx_t, t in enumerate(stripped_decl)
            if not (
                (t.kind == "IDENT" and t.text == "VIVARIUM_C_API")
                or (
                    t.kind == "IDENT"
                    and t.text == "extern"
                    and idx_t + 1 < len(stripped_decl)
                    and stripped_decl[idx_t + 1].kind == "LIT"
                    and stripped_decl[idx_t + 1].text == '"C"'
                )
                or (
                    t.kind == "LIT"
                    and t.text == '"C"'
                    and idx_t > 0
                    and stripped_decl[idx_t - 1].kind == "IDENT"
                    and stripped_decl[idx_t - 1].text == "extern"
                )
            )
        ]
        if not stripped_decl:
            if end_kind == "{":
                scopes.append(Scope("braced_init", brace_depth=1))
            continue

        decl_line = stripped_decl[0].line
        first_kw = stripped_decl[0].text if stripped_decl[0].kind == "IDENT" else ""

        if first_kw == "typedef":
            td_body = stripped_decl[1:]
            td_kind = td_body[0].text if td_body and td_body[0].kind == "IDENT" else ""
            if td_kind == "enum":
                ename = "enum"
                for t in td_body[1:]:
                    if t.kind == "IDENT":
                        ename = t.text
                        break
                _validate_doc_block(
                    doc=decl_doc,
                    decl_line=decl_line,
                    rel=rel,
                    kind_label=f"enum '{ename}'",
                    tparams=tparams,
                    params=[],
                    require_return=False,
                    errors=errors,
                )
                if end_kind == "{":
                    scopes.append(Scope("enum", name=ename, brace_depth=1))
                continue
            if td_kind in {"struct", "union"}:
                sname = td_kind
                for t in td_body[1:]:
                    if t.kind == "IDENT":
                        sname = t.text
                        break
                _validate_doc_block(
                    doc=decl_doc,
                    decl_line=decl_line,
                    rel=rel,
                    kind_label=f"{td_kind} '{sname}'",
                    tparams=tparams,
                    params=[],
                    require_return=False,
                    errors=errors,
                )
                if end_kind == "{":
                    scopes.append(Scope("class", name=sname, brace_depth=1))
                continue
            # Function-pointer typedef: extract (*name)(params...)
            fp_name = "typedef"
            fp_params: list[str] = []
            for k in range(len(td_body) - 3):
                if (
                    td_body[k].kind == "OP"
                    and td_body[k].text == "("
                    and td_body[k + 1].kind == "OP"
                    and td_body[k + 1].text == "*"
                    and td_body[k + 2].kind == "IDENT"
                    and td_body[k + 3].kind == "OP"
                    and td_body[k + 3].text == ")"
                ):
                    fp_name = td_body[k + 2].text
                    if (
                        k + 4 < len(td_body)
                        and td_body[k + 4].kind == "OP"
                        and td_body[k + 4].text == "("
                    ):
                        p_open = k + 4
                        p_depth = 0
                        p_close = -1
                        for m in range(p_open, len(td_body)):
                            if td_body[m].kind == "OP" and td_body[m].text == "(":
                                p_depth += 1
                            elif td_body[m].kind == "OP" and td_body[m].text == ")":
                                p_depth -= 1
                                if p_depth == 0:
                                    p_close = m
                                    break
                        if p_close != -1:
                            fp_params = _extract_param_names(td_body[p_open + 1 : p_close])
                    break
            _validate_doc_block(
                doc=decl_doc,
                decl_line=decl_line,
                rel=rel,
                kind_label=f"typedef '{fp_name}'",
                tparams=tparams,
                params=fp_params,
                require_return=False,
                errors=errors,
            )
            continue

        if (
            first_kw == "extern"
            and len(stripped_decl) >= 2
            and stripped_decl[1].kind == "LIT"
            and stripped_decl[1].text == '"C"'
            and len(stripped_decl) == 2
        ):
            if end_kind == "{":
                scopes.append(Scope("namespace", brace_depth=1))
            continue

        if first_kw == "using":
            if not (len(stripped_decl) >= 2 and stripped_decl[1].text == "namespace"):
                alias_name = stripped_decl[1].text if len(stripped_decl) >= 2 else "alias"
                _validate_doc_block(
                    doc=decl_doc,
                    decl_line=decl_line,
                    rel=rel,
                    kind_label=f"using '{alias_name}'",
                    tparams=tparams,
                    params=[],
                    require_return=False,
                    errors=errors,
                )
            if end_kind == "{":
                scopes.append(Scope("braced_init", brace_depth=1))
            continue

        if first_kw == "concept":
            cname = stripped_decl[1].text if len(stripped_decl) >= 2 else "concept"
            _validate_doc_block(
                doc=decl_doc,
                decl_line=decl_line,
                rel=rel,
                kind_label=f"concept '{cname}'",
                tparams=tparams,
                params=[],
                require_return=False,
                errors=errors,
            )
            if end_kind == "{":
                bdepth = 1
                while idx < n_tok:
                    if tokens[idx].kind == "OP" and tokens[idx].text == "{":
                        bdepth += 1
                    elif tokens[idx].kind == "OP" and tokens[idx].text == "}":
                        bdepth -= 1
                    elif tokens[idx].kind == "OP" and tokens[idx].text == ";" and bdepth == 0:
                        idx += 1
                        break
                    idx += 1
            continue

        if first_kw == "enum":
            ename = "enum"
            for t in stripped_decl[1:]:
                if t.kind == "IDENT" and t.text not in {"class", "struct"}:
                    ename = t.text
                elif t.kind == "OP" and t.text == ":":
                    break
            _validate_doc_block(
                doc=decl_doc,
                decl_line=decl_line,
                rel=rel,
                kind_label=f"enum '{ename}'",
                tparams=tparams,
                params=[],
                require_return=False,
                errors=errors,
            )
            if end_kind == "{":
                scopes.append(Scope("enum", name=ename, brace_depth=1))
            continue

        non_qual = [
            t for t in stripped_decl if not (t.kind == "IDENT" and t.text in DECL_SPECIFIER_SKIP)
        ]
        open_paren_idx = _find_top_level_open_paren(stripped_decl)
        has_assign = _has_top_level_assign_before(stripped_decl, open_paren_idx)

        if (
            non_qual
            and non_qual[0].kind == "IDENT"
            and non_qual[0].text in {"class", "struct", "union"}
            and (open_paren_idx == -1 and not has_assign)
        ):
            class_name = non_qual[0].text
            for t in non_qual[1:]:
                if t.kind == "IDENT" and t.text != "final":
                    class_name = t.text
                elif t.kind == "OP" and t.text == ":":
                    break
            _validate_doc_block(
                doc=decl_doc,
                decl_line=decl_line,
                rel=rel,
                kind_label=f"{non_qual[0].text} '{class_name}'",
                tparams=tparams,
                params=[],
                require_return=False,
                errors=errors,
            )
            if end_kind == "{":
                scopes.append(Scope("class", name=class_name, brace_depth=1))
            continue

        if open_paren_idx == -1 or has_assign:
            var_name = "member"
            limit = len(stripped_decl)
            for k, t in enumerate(stripped_decl):
                if t.kind == "OP" and t.text == "=":
                    limit = k
                    break
            for t in reversed(stripped_decl[:limit]):
                if t.kind == "IDENT":
                    var_name = t.text
                    break
            _validate_doc_block(
                doc=decl_doc,
                decl_line=decl_line,
                rel=rel,
                kind_label=f"member/variable '{var_name}'",
                tparams=tparams,
                params=[],
                require_return=False,
                errors=errors,
            )
            if end_kind == "{":
                scopes.append(Scope("braced_init", brace_depth=1))
            continue

        # Handle brace-enclosed member initializers before the function body `{`.
        if end_kind == "{":
            pdepth = 0
            close_paren_idx = -1
            for k in range(open_paren_idx, len(stripped_decl)):
                if stripped_decl[k].kind == "OP" and stripped_decl[k].text == "(":
                    pdepth += 1
                elif stripped_decl[k].kind == "OP" and stripped_decl[k].text == ")":
                    pdepth -= 1
                    if pdepth == 0:
                        close_paren_idx = k
                        break
            has_ctor_colon = False
            if close_paren_idx != -1:
                for t in stripped_decl[close_paren_idx + 1 :]:
                    if t.kind == "OP" and t.text == ":":
                        has_ctor_colon = True
                        break
            if has_ctor_colon:
                prev_tok = stripped_decl[-1]
                while prev_tok.kind == "IDENT" or (prev_tok.kind == "OP" and prev_tok.text == ">"):
                    bdepth = 1
                    while idx < n_tok and bdepth > 0:
                        if tokens[idx].kind == "OP" and tokens[idx].text == "{":
                            bdepth += 1
                        elif tokens[idx].kind == "OP" and tokens[idx].text == "}":
                            bdepth -= 1
                        idx += 1
                    last_seen = Token("OP", "}", decl_line)
                    while idx < n_tok:
                        c = tokens[idx]
                        if c.kind in {"DOX", "COMMENT", "BLANK", "PREPROC"}:
                            idx += 1
                            continue
                        if c.kind == "OP" and c.text == "{":
                            idx += 1
                            break
                        last_seen = c
                        idx += 1
                    prev_tok = last_seen

        pdepth = 0
        close_paren_idx = -1
        for k in range(open_paren_idx, len(stripped_decl)):
            if stripped_decl[k].kind == "OP" and stripped_decl[k].text == "(":
                pdepth += 1
            elif stripped_decl[k].kind == "OP" and stripped_decl[k].text == ")":
                pdepth -= 1
                if pdepth == 0:
                    close_paren_idx = k
                    break

        param_slice = (
            stripped_decl[open_paren_idx + 1 : close_paren_idx] if close_paren_idx != -1 else []
        )
        post_paren = stripped_decl[close_paren_idx + 1 :] if close_paren_idx != -1 else []
        is_deleted = (
            len(post_paren) >= 2
            and post_paren[-2].kind == "OP"
            and post_paren[-2].text == "="
            and post_paren[-1].kind == "IDENT"
            and post_paren[-1].text == "delete"
        )
        param_names = [] if is_deleted else _extract_param_names(param_slice)

        pre_paren = stripped_decl[:open_paren_idx]
        is_dtor = any(t.kind == "OP" and t.text == "~" for t in pre_paren)
        is_operator = any(t.kind == "IDENT" and t.text == "operator" for t in pre_paren)

        if is_operator:
            op_idx = next(
                k for k, t in enumerate(pre_paren) if t.kind == "IDENT" and t.text == "operator"
            )
            op_sym = "".join(t.text for t in pre_paren[op_idx + 1 :])
            func_name = f"operator{op_sym or '()'}"
            ret_tokens = [
                t
                for t in pre_paren[:op_idx]
                if not (t.kind == "IDENT" and t.text in DECL_SPECIFIER_SKIP)
            ]
            is_conversion_op = len(ret_tokens) == 0 and bool(op_sym) and op_sym[0].isalpha()
            is_ctor = False
        else:
            func_name = (
                pre_paren[-1].text if pre_paren and pre_paren[-1].kind == "IDENT" else "function"
            )
            enclosing_cls = ""
            name_start = len(pre_paren) - 1
            while (
                name_start >= 2
                and pre_paren[name_start - 1].kind == "OP"
                and pre_paren[name_start - 1].text == "::"
            ):
                q_idx = name_start - 2
                if pre_paren[q_idx].kind == "OP" and pre_paren[q_idx].text in {">", ">>"}:
                    adepth = 2 if pre_paren[q_idx].text == ">>" else 1
                    q_idx -= 1
                    while q_idx >= 0 and adepth > 0:
                        if pre_paren[q_idx].kind == "OP":
                            if pre_paren[q_idx].text == ">":
                                adepth += 1
                            elif pre_paren[q_idx].text == ">>":
                                adepth += 2
                            elif pre_paren[q_idx].text == "<":
                                adepth -= 1
                        q_idx -= 1
                if q_idx >= 0 and pre_paren[q_idx].kind == "IDENT":
                    if not enclosing_cls:
                        enclosing_cls = pre_paren[q_idx].text
                    name_start = q_idx
                else:
                    break
            ret_tokens = [
                t
                for t in pre_paren[:name_start]
                if not (t.kind == "IDENT" and t.text in DECL_SPECIFIER_SKIP)
            ]
            is_ctor = not is_dtor and (
                (cur_scope.kind == "class" and func_name == cur_scope.name and not ret_tokens)
                or (bool(enclosing_cls) and enclosing_cls == func_name and not ret_tokens)
            )
            is_conversion_op = False

        trailing_ret_tokens: list[Token] = []
        for k, t in enumerate(post_paren):
            if t.kind == "OP" and t.text == "->":
                for rt in post_paren[k + 1 :]:
                    if rt.kind == "IDENT" and rt.text == "requires":
                        break
                    trailing_ret_tokens.append(rt)
                break

        effective_ret = trailing_ret_tokens or ret_tokens
        returns_void = (
            len(effective_ret) == 1
            and effective_ret[0].kind == "IDENT"
            and effective_ret[0].text == "void"
        )
        require_return = (
            not is_deleted
            and not is_ctor
            and not is_dtor
            and (is_conversion_op or not returns_void)
        )

        _validate_doc_block(
            doc=decl_doc,
            decl_line=decl_line,
            rel=rel,
            kind_label=f"function '{func_name}'",
            tparams=tparams,
            params=param_names,
            require_return=require_return,
            errors=errors,
        )

        if end_kind == "{":
            scopes.append(Scope("function_body", brace_depth=1))

    if cond_depth != 0:
        errors.append(f"{rel}:1: unmatched '@cond' without closing '@endcond'")

    if mode in {"src", "test"} and len(func_body_code_lines) > 25:
        min_comments = max(1, len(func_body_code_lines) // 80)
        if inline_comment_count < min_comments:
            errors.append(
                f"{rel}:1: implementation file has {len(func_body_code_lines)} body lines "
                f"and {inline_comment_count} inline '//' comments (minimum {min_comments})"
            )

    return errors


def check_cpp_sources(roots: tuple[tuple[Path, str], ...] = CPP_ROOTS) -> list[str]:
    """Check all C++ headers and sources across include, src, and tests."""
    errors: list[str] = []
    for root, default_mode in roots:
        if not root.exists():
            continue
        files = sorted(
            p for p in root.rglob("*") if p.is_file() and p.suffix in {".hpp", ".h", ".cpp"}
        )
        for file_path in files:
            errors.extend(check_cpp_file(file_path, default_mode))
    return errors


def _run_self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        pub = root / "include" / "vivarium"
        src = root / "src"
        pub.mkdir(parents=True)
        src.mkdir(parents=True)

        bad_hpp = pub / "bad.hpp"
        bad_hpp.write_text(
            "/// @brief Missing file tag.\n"
            "namespace vivarium {\n"
            "enum class BadEnum { UndocEnumerator };\n"
            "/// @brief Missing tparam and param and return.\n"
            "template <typename T>\n"
            "int bad_fn(T val);\n"
            "/// @brief Bare param without direction.\n"
            "/// @param x Undirected parameter.\n"
            "/// @return Identity value.\n"
            "int bare_param_fn(int x);\n"
            "#define VIVARIUM_BAD(A, B) \\\n"
            "    ((A) + (B))\n"
            "struct UndocStruct { int x; };\n"
            "}\n",
            encoding="utf-8",
        )
        bad_cpp = src / "bad.cpp"
        bad_cpp.write_text(
            "/// @file wrong.cpp\n"
            "/// @brief Missing inline comments and documented helper.\n"
            "int helper(int a) {\n"
            + "".join("    int v = a;\n" for _ in range(30))
            + "    return a;\n}\n",
            encoding="utf-8",
        )
        good_hpp = pub / "good.hpp"
        good_hpp.write_text(
            "/// @file good.hpp\n"
            "/// @brief Well-documented header.\n"
            "#pragma once\n"
            "/// @brief Root namespace.\n"
            "namespace vivarium\n"
            "{\n"
            "    /// @brief Sample mode enum.\n"
            "    enum class GoodMode\n"
            "    {\n"
            "        /// @brief First option.\n"
            "        First,\n"
            "    };\n"
            "    /// @cond INTERNAL\n"
            "    #define VIVARIUM_DETAIL_HELPER(X) (X)\n"
            "    /// @endcond\n"
            "    /// @brief Registers a sample item.\n"
            "    /// @param[in] Name Item identifier.\n"
            "    #define VIVARIUM_GOOD(Name) \\\n"
            "        static_assert(sizeof(Name) > 0)\n"
            "    /// @brief Sample value struct.\n"
            "    /// @tparam T Value scalar type.\n"
            "    template <typename T>\n"
            "    struct GoodBox\n"
            "    {\n"
            "        /// @brief Stored scalar value.\n"
            "        T value = T{0};\n"
            "        /// @brief Deleted copy constructor.\n"
            "        GoodBox(const GoodBox&) = delete;\n"
            "        /// @brief Deleted copy assignment.\n"
            "        GoodBox& operator=(const GoodBox&) = delete;\n"
            "        /// @brief Checks equality.\n"
            "        /// @param[in] other Value to compare against.\n"
            "        /// @return True when equal.\n"
            "        bool operator==(const GoodBox& other) const = default;\n"
            "        /// @brief Swaps values.\n"
            "        /// @param[in,out] cur Running value updated in place.\n"
            "        /// @param[out]    old Receives prior value.\n"
            "        void swap_double(T& cur, T& old);\n"
            "    };\n"
            "}\n",
            encoding="utf-8",
        )

        hpp_errs = check_cpp_file(bad_hpp, "header")
        cpp_errs = check_cpp_file(bad_cpp, "src")
        good_errs = check_cpp_file(good_hpp, "header")
        if len(hpp_errs) < 10:
            print(f"Self-test expected >= 10 header errors, got {len(hpp_errs)}: {hpp_errs}")
            return 1
        if not any("must specify direction" in e for e in hpp_errs):
            print(f"Self-test expected bare '@param' direction error, got: {hpp_errs}")
            return 1
        if not any("macro 'VIVARIUM_BAD'" in e for e in hpp_errs):
            print(f"Self-test expected VIVARIUM_BAD macro error, got: {hpp_errs}")
            return 1
        if len(cpp_errs) < 3:
            print(f"Self-test expected >= 3 src errors, got {len(cpp_errs)}: {cpp_errs}")
            return 1
        if good_errs:
            print(f"Self-test expected 0 errors for good.hpp, got {good_errs}")
            return 1
    print("C++ Doxygen check self-test passed.")
    return 0


def main(argv: list[str] | None = None) -> int:
    """CLI entrypoint."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--self-test", action="store_true", help="Run built-in C++ Doxygen check self-test."
    )
    parser.add_argument(
        "files",
        nargs="*",
        type=Path,
        help="Optional explicit C++ files to check instead of scanning all roots.",
    )
    args = parser.parse_args(argv)

    if args.self_test:
        return _run_self_test()

    if args.files:
        errors: list[str] = []
        for f in args.files:
            errors.extend(check_cpp_file(f))
    else:
        errors = check_cpp_sources()

    for error in errors:
        print(error)
    if not errors:
        print("C++ Doxygen check passed.")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
