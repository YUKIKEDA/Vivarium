"""Generate C99 header, Rust layout tests, and C#/Go/TS FFI bindings from `abi.json`.

Pure Python 3.11+ standard library; no external dependencies required.

Usage:
    python tools/generate_ffi_bindings.py              # write generated FFI files
    python tools/generate_ffi_bindings.py --check      # fail with exit code 1 if stale
    python tools/generate_ffi_bindings.py --self-test  # verify layout calculation & error checks
"""

from __future__ import annotations

import argparse
import difflib
import json
import sys
from pathlib import Path
from typing import Any
from xml.sax import saxutils

REPO_ROOT = Path(__file__).resolve().parent.parent
ABI_JSON = REPO_ROOT / "crates" / "vivarium-ffi" / "abi.json"


# ---------------------------------------------------------------------------
# 64-bit C ABI layout calculator
# ---------------------------------------------------------------------------


def _scalar_layout(abi_type: str, struct_layouts: dict[str, tuple[int, int, dict[str, int]]]) -> tuple[int, int]:
    """Returns ``(size, align)`` in bytes on 64-bit LLP64/LP64 platforms.

    Args:
        abi_type: Abstract type identifier from ``abi.json``.
        struct_layouts: Previously computed ``(size, align, offsets)`` map.

    Returns:
        ``(byte_size, byte_alignment)`` tuple.
    """
    if abi_type == "u8":
        return (1, 1)
    if abi_type == "u16":
        return (2, 2)
    if abi_type == "i32":
        return (4, 4)
    if abi_type in {"i64", "u64", "f64", "usize", "cstr", "mut_cstr", "cstr_array", "mut_void_ptr", "mut_i64_ptr", "const_i64_ptr", "mut_u8_ptr", "const_u8_ptr", "out_cstr", "out_void_ptr", "out_usize", "out_i32", "out_u64", "dl_deleter_fn"}:
        return (8, 8)
    if abi_type.startswith(("handle:", "const_handle:", "out_handle:", "const_ptr:", "mut_ptr:", "out_struct_ptr:")):
        return (8, 8)
    if abi_type.startswith("struct:"):
        sname = abi_type.split(":", 1)[1]
        size, align, _ = struct_layouts[sname]
        return (size, align)
    raise ValueError(f"Unsupported ABI type for layout calculation: {abi_type}")


def compute_struct_layouts(abi: dict[str, Any]) -> dict[str, tuple[int, int, dict[str, int]]]:
    """Computes exact 64-bit C99 ABI sizes, alignments, and field offsets.

    Args:
        abi: Parsed ``abi.json`` dictionary.

    Returns:
        Mapping from struct ``cName`` to ``(size, align, field_offsets)``.
    """
    layouts: dict[str, tuple[int, int, dict[str, int]]] = {}
    for st in abi["structs"]:
        offset = 0
        max_align = 1
        offsets: dict[str, int] = {}
        for field in st["fields"]:
            size, align = _scalar_layout(field["type"], layouts)
            rem = offset % align
            if rem != 0:
                offset += align - rem
            offsets[field["cName"]] = offset
            offset += size
            max_align = max(max_align, align)
        tail_rem = offset % max_align
        if tail_rem != 0:
            offset += max_align - tail_rem
        layouts[st["cName"]] = (offset, max_align, offsets)
    return layouts


def _c_type(abi_type: str) -> str:
    """Maps an abstract ``abi.json`` type to its C99 declaration string.

    Args:
        abi_type: Abstract type identifier from ``abi.json``.

    Returns:
        C99 type string.
    """
    table = {
        "void": "void",
        "u8": "uint8_t",
        "u16": "uint16_t",
        "i32": "int32_t",
        "i64": "int64_t",
        "u64": "uint64_t",
        "f64": "double",
        "usize": "size_t",
        "cstr": "const char*",
        "mut_cstr": "char*",
        "cstr_array": "const char* const*",
        "mut_void_ptr": "void*",
        "mut_i64_ptr": "int64_t*",
        "const_i64_ptr": "const int64_t*",
        "mut_u8_ptr": "uint8_t*",
        "const_u8_ptr": "const uint8_t*",
        "out_cstr": "char**",
        "out_void_ptr": "void**",
        "out_usize": "uintptr_t*",
        "out_i32": "int32_t*",
        "out_u64": "uint64_t*",
    }
    if abi_type in table:
        return table[abi_type]
    if abi_type.startswith("struct:"):
        return abi_type.split(":", 1)[1]
    if abi_type.startswith(("handle:", "mut_ptr:")):
        return f"{abi_type.split(':', 1)[1]}*"
    if abi_type.startswith(("const_handle:", "const_ptr:")):
        return f"const {abi_type.split(':', 1)[1]}*"
    if abi_type.startswith(("out_handle:", "out_struct_ptr:")):
        return f"{abi_type.split(':', 1)[1]}**"
    raise ValueError(f"Unsupported C type mapping: {abi_type}")


def _cs_type(abi_type: str) -> str:
    """Maps an abstract ``abi.json`` type to its C# blittable struct field type.

    Args:
        abi_type: Abstract type identifier from ``abi.json``.

    Returns:
        C# unsafe field type string.
    """
    return {
        "u8": "byte",
        "u16": "ushort",
        "i32": "int",
        "i64": "long",
        "u64": "ulong",
        "usize": "nuint",
        "cstr": "byte*",
        "mut_cstr": "byte*",
        "mut_u8_ptr": "byte*",
        "cstr_array": "byte**",
    }[abi_type]


def _ts_koffi_type(abi_type: str, override: str | None = None) -> str:
    """Maps an abstract ``abi.json`` type to its ``koffi`` C type descriptor.

    Args:
        abi_type: Abstract type identifier from ``abi.json``.
        override: Optional explicit ``koffi`` descriptor overriding the default.

    Returns:
        ``koffi`` type string.
    """
    if override:
        return override
    return {
        "u8": "uint8",
        "u16": "uint16",
        "i32": "int32",
        "i64": "int64",
        "u64": "uint64",
        "usize": "size_t",
        "cstr": "const char*",
        "mut_cstr": "char*",
        "mut_u8_ptr": "uint8_t*",
        "cstr_array": "const char**",
    }[abi_type]


def _xml_escape(text: str) -> str:
    """Escapes plain text for C# XML doc comments.

    Args:
        text: Raw documentation string from ``abi.json``.

    Returns:
        XML-safe text with backticks stripped to ``<c>`` spans.
    """
    parts = text.split("`")
    out: list[str] = []
    for idx, part in enumerate(parts):
        esc = saxutils.escape(part)
        out.append(f"<c>{esc}</c>" if idx % 2 == 1 else esc)
    return "".join(out)


# ---------------------------------------------------------------------------
# Generators
# ---------------------------------------------------------------------------


def generate_c_header(abi: dict[str, Any]) -> str:
    """Renders ``crates/vivarium-ffi/include/vivarium_ffi.h`` from ``abi.json``.

    Args:
        abi: Parsed ABI specification dictionary.

    Returns:
        Complete C99 header source with Doxygen comments.
    """
    lines: list[str] = [
        "/// @file vivarium_ffi.h",
        f"/// @brief {abi['fileBrief']}",
        f"/// @details {abi['fileDetails'][0]}",
    ]
    for detail in abi["fileDetails"][1:]:
        lines.append(f"/// {detail}")
    lines.append("///")
    lines.append("/// Generated from `crates/vivarium-ffi/abi.json` by `tools/generate_ffi_bindings.py`.")
    lines.append("/// Do not edit manually.")
    lines.append("///")
    lines.append("/// Ownership rules:")
    for rule in abi["ownershipRules"]:
        lines.append(f"/// - {rule}")
    guard = abi["headerGuard"]
    lines.extend(
        [
            "",
            f"#ifndef {guard}",
            f"#define {guard}",
            "",
            "#include <stddef.h>",
            "#include <stdint.h>",
            "",
            "/// @cond INTERNAL",
            "#ifdef _WIN32",
            "#    ifdef VIVARIUM_FFI_BUILD_SHARED",
            "#        define VIVARIUM_FFI_API __declspec(dllexport)",
            "#    elif defined(VIVARIUM_FFI_STATIC)",
            "#        define VIVARIUM_FFI_API",
            "#    else",
            "#        define VIVARIUM_FFI_API __declspec(dllimport)",
            "#    endif",
            "#elif defined(__GNUC__) || defined(__clang__)",
            '#    define VIVARIUM_FFI_API __attribute__((visibility("default")))',
            "#else",
            "#    define VIVARIUM_FFI_API",
            "#endif",
            "",
            "#ifdef __cplusplus",
            'extern "C" {',
            "#endif",
            "/// @endcond",
        ]
    )

    for enum in abi["enums"]:
        lines.extend(["", f"/// @brief {enum['doc']}", f"typedef enum {enum['enumTag']} {{"])
        for idx, var in enumerate(enum["variants"]):
            comma = "," if idx + 1 < len(enum["variants"]) else ""
            lines.append(f"    /// @brief {var['doc']}")
            lines.append(f"    {var['cName']} = {var['value']}{comma}")
        lines.append(f"}} {enum['cName']};")

    lines.append("")
    for handle in abi["handles"]:
        lines.append(f"/// @brief {handle['doc']}")
        lines.append(f"typedef struct {handle['structTag']} {handle['cName']};")

    for st in abi["structs"]:
        lines.extend(["", f"/// @brief {st['doc']}", f"typedef struct {st['structTag']} {{"])
        for field in st["fields"]:
            lines.append(f"    /// @brief {field['doc']}")
            if field["type"] == "dl_deleter_fn":
                lines.append(f"    void (*{field['cName']})(struct {st['structTag']}* self);")
            else:
                lines.append(f"    {_c_type(field['type'])} {field['cName']};")
        lines.append(f"}} {st['cName']};")

    for fn in abi["functions"]:
        lines.extend(["", f"/// @brief {fn['brief']}"])
        for p in fn["params"]:
            lines.append(f"/// @param[{p['dir']}] {p['name']} {p['doc']}")
        if "returnDoc" in fn:
            lines.append(f"/// @return {fn['returnDoc']}")
        for code, msg in fn.get("retvals", []):
            lines.append(f"/// @retval {code} {msg}")
        ret_c = _c_type(fn["ret"])
        # Keep parameter type override for `vivarium_host_reply_ok` etc. matching `vivarium_ffi.h`.
        if not fn["params"]:
            lines.append(f"VIVARIUM_FFI_API {ret_c} {fn['cName']}(void);")
        else:
            p_lines = []
            for p in fn["params"]:
                pt = p["type"]
                if p["name"] == "out_byte_length" and pt == "out_usize":
                    pc = "size_t*"
                else:
                    pc = _c_type(pt)
                p_lines.append(f"    {pc} {p['name']}")
            lines.append(f"VIVARIUM_FFI_API {ret_c} {fn['cName']}(")
            lines.append(",\n".join(p_lines))
            lines.append(");")

    lines.extend(["", "/// @cond INTERNAL", "#ifdef __cplusplus", "}", "#endif", "/// @endcond", "", f"#endif /* {guard} */"])
    return "\n".join(lines) + "\n"


def generate_rust_layout_test(abi: dict[str, Any], layouts: dict[str, tuple[int, int, dict[str, int]]]) -> str:
    """Renders ``crates/vivarium-ffi/tests/abi_layout.rs`` asserting sizes, offsets, and symbols.

    Args:
        abi: Parsed ABI specification dictionary.
        layouts: Precomputed 64-bit struct layouts.

    Returns:
        Complete Rust integration test source code.
    """
    lines = [
        "//! Automated C99 ABI layout and symbol verification generated from `abi.json`.",
        "//!",
        "//! Generated by `tools/generate_ffi_bindings.py`. Do not edit manually.",
        "",
        "/// Verifies enum discriminants match `abi.json`.",
        "#[test]",
        "fn abi_enum_discriminants_match_spec() {",
    ]
    for enum in abi["enums"]:
        re_path = enum["rustEnum"]
        for var in enum["variants"]:
            lines.append(f"    assert_eq!({re_path}::{var['rustVariant']} as i32, {var['value']});")
    lines.extend(
        [
            "}",
            "",
            "/// Verifies 64-bit C struct sizes, alignments, and field byte offsets match `abi.json`.",
            '#[cfg(target_pointer_width = "64")]',
            "#[test]",
            "#[rustfmt::skip]",
            "fn abi_struct_layouts_match_spec() {",
        ]
    )
    for st in abi["structs"]:
        size, align, offsets = layouts[st["cName"]]
        rt = st["rustType"]
        lines.append(f"    assert_eq!(std::mem::size_of::<{rt}>(), {size}, \"{st['cName']} size\");")
        lines.append(f"    assert_eq!(std::mem::align_of::<{rt}>(), {align}, \"{st['cName']} align\");")
        for field in st["fields"]:
            off = offsets[field["cName"]]
            lines.append(
                f"    assert_eq!(std::mem::offset_of!({rt}, {field['rustName']}), {off}, "
                f"\"{st['cName']}.{field['cName']} offset\");"
            )
    lines.extend(
        [
            "}",
            "",
            "/// Confirms every symbol declared in `abi.json` is exported with a callable address.",
            "#[test]",
            "fn abi_exports_all_declared_symbols() {",
            "    let ptrs: &[usize] = &[",
        ]
    )
    for fn in abi["functions"]:
        lines.append(f"        vivarium_ffi::{fn['cName']} as *const () as usize,")
    lines.extend(
        [
            "    ];",
            "    assert!(ptrs.iter().all(|&p| p != 0));",
            f"    assert_eq!(ptrs.len(), {len(abi['functions'])});",
            "}",
        ]
    )
    return "\n".join(lines) + "\n"


def generate_csharp_ffi(abi: dict[str, Any], layouts: dict[str, tuple[int, int, dict[str, int]]]) -> str:
    """Renders ``bindings/csharp/Vivarium/NativeFfi.g.cs`` from ``abi.json``.

    Args:
        abi: Parsed ABI specification dictionary.
        layouts: Precomputed 64-bit struct layouts.

    Returns:
        Complete C# partial class/constants/structs/layout-check source file.
    """
    lines = [
        "// <auto-generated>",
        "// Generated from crates/vivarium-ffi/abi.json by tools/generate_ffi_bindings.py.",
        "// Do not edit manually.",
        "// </auto-generated>",
        "using System.Runtime.InteropServices;",
        "",
        "namespace Vivarium;",
    ]
    for enum in abi["enums"]:
        lines.extend(["", f"/// <summary>{_xml_escape(enum['doc'])}</summary>", f"internal static class {enum['csName']}", "{"])
        for var in enum["variants"]:
            lines.append(f"    /// <summary>{_xml_escape(var['doc'])}</summary>")
            lines.append(f"    public const int {var['short']} = {var['value']};")
        lines.append("}")

    for st in abi["structs"]:
        if not st.get("emitBindings"):
            continue
        lines.extend(
            [
                "",
                f"/// <summary>{_xml_escape(st['doc'])}</summary>",
                "[StructLayout(LayoutKind.Sequential)]",
                f"internal unsafe struct {st['csName']}",
                "{",
            ]
        )
        for field in st["fields"]:
            lines.append(f"    /// <summary>{_xml_escape(field['doc'])}</summary>")
            lines.append(f"    public {_cs_type(field['type'])} {field['csName']};")
        lines.append("}")

    lines.extend(
        [
            "",
            "/// <summary>Source-generated P/Invoke entry points matching <c>crates/vivarium-ffi/abi.json</c>.</summary>",
            "internal static unsafe partial class NativeMethods",
            "{",
        ]
    )
    for fn in abi["functions"]:
        if not fn["bindings"]["csharp"]:
            continue
        lines.append(f"    /// <summary>{_xml_escape(fn['brief'])}</summary>")
        for p in fn["params"]:
            lines.append(f"    /// <param name=\"{p['csName']}\">{_xml_escape(p['doc'])}</param>")
        if fn["ret"] != "void":
            ret_doc = fn.get("returnDoc", "Status code from `vivarium_status_t`.")
            lines.append(f"    /// <returns>{_xml_escape(ret_doc)}</returns>")
        cs_ret = {"void": "void", "i32": "int", "cstr": "byte*"}[fn["ret"]]
        params_cs = ", ".join(f"{p['csType']} {p['csName']}" for p in fn["params"])
        lines.append(f'    [LibraryImport(LibName, EntryPoint = "{fn["cName"]}")]')
        lines.append(f"    internal static partial {cs_ret} {fn['csName']}({params_cs});")
        lines.append("")

    lines.extend(
        [
            "    /// <summary>Verifies 64-bit C ABI struct sizes and field offsets match <c>abi.json</c>.</summary>",
            "    internal static void VerifyAbiLayout()",
            "    {",
            "        if (!Environment.Is64BitProcess)",
            "        {",
            "            return;",
            "        }",
        ]
    )
    for st in abi["structs"]:
        if not st.get("emitBindings"):
            continue
        size, _, offsets = layouts[st["cName"]]
        cs_name = st["csName"]
        lines.append(f"        if (sizeof({cs_name}) != {size}) throw new InvalidOperationException($\"{cs_name} size mismatch: {{sizeof({cs_name})}} != {size}\");")
        for field in st["fields"]:
            off = offsets[field["cName"]]
            fn = field["csName"]
            lines.append(
                f'        if (Marshal.OffsetOf<{cs_name}>(nameof({cs_name}.{fn})).ToInt32() != {off}) '
                f'throw new InvalidOperationException("{cs_name}.{fn} offset mismatch");'
            )
    lines.extend(["    }", "}"])
    return "\n".join(lines) + "\n"


def generate_go_ffi(abi: dict[str, Any], layouts: dict[str, tuple[int, int, dict[str, int]]]) -> str:
    """Renders ``bindings/go/ffi_abi_gen.go`` from ``abi.json``.

    Args:
        abi: Parsed ABI specification dictionary.
        layouts: Precomputed 64-bit struct layouts.

    Returns:
        Complete Go generated ABI source file.
    """
    lines = [
        "// Code generated from crates/vivarium-ffi/abi.json by tools/generate_ffi_bindings.py. DO NOT EDIT.",
        "",
        "package vivarium",
        "",
        'import (',
        '\t"fmt"',
        '\t"unsafe"',
        ')',
    ]
    for enum in abi["enums"]:
        lines.extend(["", f"// {enum['doc']}", "const ("])
        for var in enum["variants"]:
            lines.append(f"\t// {var['goName']}: {var['doc']}")
            lines.append(f"\t{var['goName']} int32 = {var['value']}")
        lines.append(")")

    for st in abi["structs"]:
        if not st.get("emitBindings"):
            continue
        lines.extend(["", f"// {st['goName']} mirrors {st['cName']} from vivarium_ffi.h.", f"type {st['goName']} struct {{"])
        cursor = 0
        pad_idx = 0
        for field in st["fields"]:
            size, align = _scalar_layout(field["type"], layouts)
            rem = cursor % align
            if rem != 0:
                pad_size = align - rem
                pad_ty = {1: "byte", 2: "uint16", 4: "int32"}[pad_size]
                lines.append(f"\t// _pad{pad_idx} aligns {field['goName']} to a {align}-byte C ABI boundary.")
                lines.append(f"\t_pad{pad_idx} {pad_ty}")
                cursor += pad_size
                pad_idx += 1
            lines.append(f"\t// {field['goName']}: {field['doc']}")
            lines.append(f"\t{field['goName']} {field['goType']}")
            cursor += size
        total_size, _ , _ = layouts[st["cName"]]
        if cursor < total_size:
            pad_size = total_size - cursor
            pad_ty = {1: "byte", 2: "uint16", 4: "int32"}[pad_size]
            lines.append(f"\t// _pad{pad_idx} pads {st['goName']} to {total_size} bytes matching C99 ABI rules.")
            lines.append(f"\t_pad{pad_idx} {pad_ty}")
        lines.append("}")

    lines.extend(
        [
            "",
            "// ffiAPI holds purego-bound function slots for every symbol imported from vivarium_ffi.",
            "type ffiAPI struct {",
        ]
    )
    for fn in abi["functions"]:
        if not fn["bindings"]["go"]:
            continue
        go_params = ", ".join(p["goType"] for p in fn["params"])
        go_ret = fn.get("goRet") or {"void": "", "i32": " int32"}[fn["ret"]]
        if fn.get("goRet"):
            go_ret = " " + go_ret
        lines.append(f"\t// {fn['goName']} maps to {fn['cName']}.")
        lines.append(f"\t{fn['goName']} func({go_params}){go_ret}")
    lines.extend(
        [
            "}",
            "",
            "// bindPuregoSymbols registers all generated vivarium_ffi symbols via the caller's loader callback.",
            "func bindPuregoSymbols(register func(fnPtr any, symbol string)) *ffiAPI {",
            "\tapi := &ffiAPI{}",
        ]
    )
    for fn in abi["functions"]:
        if not fn["bindings"]["go"]:
            continue
        lines.append(f'\tregister(&api.{fn["goName"]}, "{fn["cName"]}")')
    lines.extend(
        [
            "\treturn api",
            "}",
            "",
            "// verifyABILayout checks 64-bit struct sizes and field byte offsets against abi.json.",
            "func verifyABILayout() error {",
            "\tif unsafe.Sizeof(uintptr(0)) != 8 {",
            "\t\treturn nil",
            "\t}",
        ]
    )
    for st in abi["structs"]:
        if not st.get("emitBindings"):
            continue
        size, _, offsets = layouts[st["cName"]]
        gn = st["goName"]
        lines.append(f"\tvar v{gn} {gn}")
        lines.append(f"\tif got := unsafe.Sizeof(v{gn}); got != {size} {{")
        lines.append(f'\t\treturn fmt.Errorf("{gn} size %d != {size}", got)')
        lines.append("\t}")
        for field in st["fields"]:
            off = offsets[field["cName"]]
            gfn = field["goName"]
            lines.append(f"\tif got := unsafe.Offsetof(v{gn}.{gfn}); got != {off} {{")
            lines.append(f'\t\treturn fmt.Errorf("{gn}.{gfn} offset %d != {off}", got)')
            lines.append("\t}")
    lines.extend(["\treturn nil", "}"])
    return "\n".join(lines) + "\n"


def generate_ts_ffi(abi: dict[str, Any]) -> str:
    """Renders ``bindings/typescript/src/ffi_abi.gen.ts`` from ``abi.json``.

    Args:
        abi: Parsed ABI specification dictionary.

    Returns:
        Complete TypeScript generated ABI constants and ``koffi`` registration module.
    """
    lines = [
        "/**",
        " * Generated from `crates/vivarium-ffi/abi.json` by `tools/generate_ffi_bindings.py`.",
        " * Do not edit manually.",
        " * @packageDocumentation",
        " */",
        "",
        'import type koffi from "koffi";',
    ]
    for enum in abi["enums"]:
        lines.extend(["", "/**", f" * {enum['doc']}", " */", f"export const {enum['tsName']} = {{"])
        for var in enum["variants"]:
            lines.append(f"  /** {var['doc']} */")
            lines.append(f"  {var['short']}: {var['value']},")
        lines.append("} as const;")

    lines.extend(
        [
            "",
            "/**",
            " * Registered `koffi` struct types and raw C99 entry points returned by {@link registerGeneratedFfi}.",
            " */",
            "export interface GeneratedFfiSymbols {",
            "  /** Registered `koffi` descriptor for `vivarium_event_t`. */",
            "  eventType: koffi.IKoffiCType;",
        ]
    )
    for fn in abi["functions"]:
        if not fn["bindings"]["ts"]:
            continue
        lines.append(f"  /** Bound native entry point `{fn['cName']}`. */")
        lines.append(f"  {fn['tsName']}: koffi.KoffiFunction;")
    lines.extend(
        [
            "}",
            "",
            "/**",
            " * Registers all C99 structs and entry points from `abi.json` against a loaded `koffi` library.",
            " *",
            " * @param koffiMod - Loaded `koffi` runtime module.",
            " * @param lib - Open `vivarium_ffi` native library handle.",
            " * @returns Struct descriptor and raw bound native functions.",
            " */",
            "export function registerGeneratedFfi(koffiMod: typeof koffi, lib: koffi.IKoffiLib): GeneratedFfiSymbols {",
        ]
    )
    for st in abi["structs"]:
        if not st.get("emitBindings"):
            continue
        var_name = st["cName"] + "Type"
        lines.append(f'  const {var_name} = koffiMod.struct("{st["cName"]}", {{')
        for field in st["fields"]:
            k_ty = _ts_koffi_type(field["type"], field.get("tsStructType"))
            lines.append(f'    {field["cName"]}: "{k_ty}",')
        lines.append("  });")
        if st["cName"] != "vivarium_event_t":
            lines.append(f"  void {var_name};")

    for fn in abi["functions"]:
        if not fn["bindings"]["ts"]:
            continue
        ret_ts = fn.get("tsRet") or _c_type(fn["ret"])
        params_ts = ", ".join(f"{p['tsType']} {p['name']}" for p in fn["params"])
        lines.append(f'  const {fn["tsName"]} = lib.func("{ret_ts} {fn["cName"]}({params_ts})");')

    lines.extend(["  return {", "    eventType: vivarium_event_tType,"])
    for fn in abi["functions"]:
        if not fn["bindings"]["ts"]:
            continue
        lines.append(f"    {fn['tsName']},")
    lines.extend(["  };", "}"])
    return "\n".join(lines) + "\n"


def build_outputs(abi: dict[str, Any]) -> dict[Path, str]:
    """Builds the deterministic mapping of output paths to generated FFI files.

    Args:
        abi: Parsed ``abi.json`` dictionary.

    Returns:
        Mapping from destination file paths to UTF-8 text contents.
    """
    layouts = compute_struct_layouts(abi)
    return {
        REPO_ROOT / "crates/vivarium-ffi/include/vivarium_ffi.h": generate_c_header(abi),
        REPO_ROOT / "crates/vivarium-ffi/tests/abi_layout.rs": generate_rust_layout_test(abi, layouts),
        REPO_ROOT / "bindings/csharp/Vivarium/NativeFfi.g.cs": generate_csharp_ffi(abi, layouts),
        REPO_ROOT / "bindings/go/ffi_abi_gen.go": generate_go_ffi(abi, layouts),
        REPO_ROOT / "bindings/typescript/src/ffi_abi.gen.ts": generate_ts_ffi(abi),
    }


def _run_self_test() -> int:
    """Checks 64-bit struct alignment math and validates `abi.json` integrity.

    Returns:
        ``0`` on success, ``1`` on failure.
    """
    abi = json.loads(ABI_JSON.read_text(encoding="utf-8"))
    layouts = compute_struct_layouts(abi)
    # Spot-check critical 64-bit padded sizes and offsets.
    assert layouts["vivarium_host_config_t"][0] == 112, layouts["vivarium_host_config_t"]
    assert layouts["vivarium_host_config_t"][2]["session_discovery_base_dir"] == 40
    assert layouts["vivarium_event_t"][0] == 72, layouts["vivarium_event_t"]
    assert layouts["vivarium_event_t"][2]["req_id"] == 8
    assert layouts["vivarium_event_t"][2]["text_utf8"] == 48
    assert layouts["vivarium_python_bundle_options_t"][0] == 112, layouts["vivarium_python_bundle_options_t"]
    # Confirm status code regression guard (NotFound == 4, Unauthorized == 3).
    status = next(e for e in abi["enums"] if e["cName"] == "vivarium_status_t")
    by_short = {v["short"]: v["value"] for v in status["variants"]}
    assert by_short["Unauthorized"] == 3 and by_short["NotFound"] == 4
    print("generate_ffi_bindings self-test passed.")
    return 0


def main() -> int:
    """CLI entry point supporting generation, ``--check``, and ``--self-test``.

    Returns:
        Process exit code (``0`` on success, ``1`` if stale or invalid).
    """
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true", help="Fail if generated FFI files are out of date")
    parser.add_argument("--self-test", action="store_true", help="Run ABI layout self-tests")
    args = parser.parse_args()

    if args.self_test:
        return _run_self_test()

    abi = json.loads(ABI_JSON.read_text(encoding="utf-8"))
    outputs = build_outputs(abi)
    if args.check:
        stale: list[str] = []
        for path, expected in outputs.items():
            rel = str(path.relative_to(REPO_ROOT)).replace("\\", "/")
            if not path.is_file():
                stale.append(f"{rel}: missing")
                continue
            actual = path.read_text(encoding="utf-8")
            if actual != expected:
                diff = "".join(
                    difflib.unified_diff(
                        actual.splitlines(keepends=True),
                        expected.splitlines(keepends=True),
                        fromfile=rel,
                        tofile=rel + " (generated)",
                        n=2,
                    )
                )
                stale.append(diff[:1200])
        if stale:
            for item in stale:
                print(item, file=sys.stderr)
            print("FFI bindings are out of date. Run: python tools/generate_ffi_bindings.py", file=sys.stderr)
            return 1
        print(f"FFI bindings check passed ({len(outputs)} files up to date).")
        return 0

    for path, content in outputs.items():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8", newline="\n")
    print(f"Generated {len(outputs)} FFI files from {ABI_JSON.relative_to(REPO_ROOT)}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
