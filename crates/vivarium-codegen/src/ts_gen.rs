//! TypeScript host contract code generator.
//!
//! Emits a single strict `contract.gen.ts` module containing TypeScript enums, interfaces,
//! discriminated union types, recursive Base64-aware wire codecs, a handler interface, an async
//! JSON-RPC dispatcher, and the embedded Python guest SDK exporter.

use std::collections::BTreeSet;
use std::fmt::Write as _;

use vivarium_schema::{
    DefaultValueIr, EnumIr, MethodIr, MethodKindIr, SchemaIr, StructIr, TypeRefIr, UnionIr,
};

use crate::naming::{to_camel_case, to_pascal_case, GeneratedFile};
use crate::python::generate_python_sdk;
use crate::{CodegenError, CodegenOptions};

/// Generates a strict TypeScript contract module (`contract.gen.ts`).
pub fn generate_ts_host(ir: &SchemaIr) -> Result<Vec<GeneratedFile>, CodegenError> {
    // Pre-generate normalized IR JSON and Python SDK files so both are embedded directly in the module.
    let schema_json = ir.to_json_compact()?;
    let py_files = generate_python_sdk(ir)?;

    let mut out = String::new();
    let _ = writeln!(
        out,
        "/**\n * Auto-generated TypeScript host contract for `{}`.\n *\n * @packageDocumentation\n */",
        ir.package_name
    );
    let _ = writeln!(out, "import fs from \"node:fs\";");
    let _ = writeln!(out, "import path from \"node:path\";");
    let _ = writeln!(
        out,
        "import {{ VivariumDomainError, VivariumErrorCodes, VivariumRpcError, decodeI64, decodeU64, decodeUtf8Json, encodeUtf8Json, type BlobRef, type TensorRef, type VivariumRequestContext }} from \"@vivarium/host\";"
    );
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "/**\n * Contract package name declared in the `.viv` schema.\n */\nexport const PACKAGE_NAME = {};",
        ts_str(&ir.package_name)
    );
    let _ = writeln!(
        out,
        "/**\n * Environment variable prefix used for endpoint and token discovery.\n */\nexport const ENV_PREFIX = {};",
        ts_str(&ir.env_prefix)
    );
    let _ = writeln!(
        out,
        "/**\n * Normalized `SchemaIr` JSON embedded for `rpc.schema` responses.\n */\nexport const SCHEMA_JSON = {};",
        ts_str(&schema_json)
    );

    if !ir.events.is_empty() {
        let _ = writeln!(
            out,
            "\n/**\n * Broadcast event topic name constants.\n */\nexport const Events = {{"
        );
        for ev in &ir.events {
            let cname = to_pascal_case(&ev.topic.replace('.', "_"));
            let _ = writeln!(out, "  {cname}: {},", ts_str(&ev.topic));
        }
        let _ = writeln!(out, "}} as const;");
    }

    // Emit `make<Name>Error` constructors for structs referenced by method `throws` clauses.
    let struct_errors: BTreeSet<&str> = ir
        .methods
        .iter()
        .filter_map(|m| m.error_type.as_deref())
        .filter(|name| ir.structs.iter().any(|s| s.name == *name))
        .collect();

    for e in &ir.enums {
        let _ = writeln!(out);
        emit_enum(&mut out, e);
    }
    for s in &ir.structs {
        let _ = writeln!(out);
        emit_struct(&mut out, s, struct_errors.contains(s.name.as_str()));
    }
    for u in &ir.unions {
        let _ = writeln!(out);
        emit_union(&mut out, u);
    }

    // Bytes Base64 helpers + recursive struct/union wire codecs
    let _ = writeln!(
        out,
        "\nfunction _toBase64(bytes: Uint8Array): string {{ return Buffer.from(bytes).toString(\"base64\"); }}\n\
         function _fromBase64(b64: string): Uint8Array {{ return new Uint8Array(Buffer.from(b64, \"base64\")); }}"
    );

    for s in &ir.structs {
        emit_struct_codecs(&mut out, s);
    }
    for u in &ir.unions {
        emit_union_codecs(&mut out, u);
    }

    // Handler interface
    let iface = format!("{}Handler", to_pascal_case(&ir.package_name));
    let _ = writeln!(
        out,
        "\n/**\n * Host handler interface implementing all RPC methods for `{}`.\n */\nexport interface {iface} {{",
        ir.package_name
    );
    for m in &ir.methods {
        let mname = method_ts_name(m);
        let mut params = vec!["ctx: VivariumRequestContext".to_string()];
        for p in &m.params {
            params.push(format!("{}: {}", ts_param_name(&p.name), ts_type(&p.ty)));
        }
        let ret = m
            .return_type
            .as_ref()
            .map_or_else(|| "void".to_string(), ts_type);
        let _ = writeln!(
            out,
            "  {mname}({}): Promise<{ret}> | {ret};",
            params.join(", ")
        );
    }
    let _ = writeln!(out, "}}");

    // isQuery
    let _ = writeln!(
        out,
        "\n/**\n * Returns `true` when `method` is declared as a read-only query.\n *\n * @param method - Fully qualified RPC method name.\n * @returns Whether the method is read-only.\n */\nexport function isQuery(method: string): boolean {{"
    );
    let _ = writeln!(out, "  switch (method) {{");
    for m in ir.methods.iter().filter(|m| m.kind == MethodKindIr::Query) {
        let _ = writeln!(out, "    case {}: return true;", ts_str(&m.wire_name));
    }
    let _ = writeln!(out, "    default: return false;");
    let _ = writeln!(out, "  }}");
    let _ = writeln!(out, "}}");

    // dispatchRequest
    let _ = writeln!(
        out,
        "\n/**\n * Decodes JSON parameters and dispatches an RPC request to `handler`.\n *\n * @param handler - Host handler implementation.\n * @param ctx - Per-request execution context.\n * @param method - Fully qualified RPC method name.\n * @param payload - Raw UTF-8 JSON parameter bytes.\n * @returns UTF-8 JSON response bytes.\n */\nexport async function dispatchRequest(handler: {iface}, ctx: VivariumRequestContext, method: string, payload: Uint8Array): Promise<Uint8Array> {{"
    );
    let _ = writeln!(
        out,
        "  const params: Record<string, unknown> = payload.byteLength > 0 ? (decodeUtf8Json(payload) as Record<string, unknown>) : {{}};"
    );
    let _ = writeln!(out, "  switch (method) {{");
    for m in &ir.methods {
        let mname = method_ts_name(m);
        let _ = writeln!(out, "    case {}: {{", ts_str(&m.wire_name));
        let mut args = vec!["ctx".to_string()];
        for p in &m.params {
            let vn = ts_param_name(&p.name);
            let k = ts_str(&p.name);
            let decoded = ts_decode_expr(&p.ty, &format!("params[{k}]"));
            if let Some(def) = &p.default {
                let d_expr = ts_default_expr(&p.ty, def);
                let _ = writeln!(
                    out,
                    "      const {vn}: {} = Object.prototype.hasOwnProperty.call(params, {k}) ? {decoded} : {d_expr};",
                    ts_type(&p.ty)
                );
            } else {
                let _ = writeln!(
                    out,
                    "      if (!Object.prototype.hasOwnProperty.call(params, {k})) throw new VivariumRpcError(VivariumErrorCodes.InvalidParams, {});",
                    ts_str(&format!("missing parameter '{}'", p.name))
                );
                let _ = writeln!(out, "      const {vn}: {} = {decoded};", ts_type(&p.ty));
            }
            args.push(vn);
        }
        if let Some(ret_ty) = &m.return_type {
            let _ = writeln!(
                out,
                "      const _res = await handler.{mname}({});",
                args.join(", ")
            );
            let _ = writeln!(
                out,
                "      return encodeUtf8Json({});",
                ts_encode_expr(ret_ty, "_res")
            );
        } else {
            let _ = writeln!(out, "      await handler.{mname}({});", args.join(", "));
            let _ = writeln!(out, "      return encodeUtf8Json(null);");
        }
        let _ = writeln!(out, "    }}");
    }
    let _ = writeln!(out, "    default:");
    let _ = writeln!(
        out,
        "      throw new VivariumRpcError(VivariumErrorCodes.MethodNotFound, `unknown method '${{method}}'`);"
    );
    let _ = writeln!(out, "  }}");
    let _ = writeln!(out, "}}");

    // exportPythonSdk
    let _ = writeln!(
        out,
        "\n/**\n * Writes the embedded Python guest SDK package to `outDir`.\n *\n * @param outDir - Destination directory for the generated Python package.\n */\nexport function exportPythonSdk(outDir: string): void {{"
    );
    for pf in &py_files {
        let _ = writeln!(
            out,
            "  _writeGeneratedFile(path.join(outDir, {}), {});",
            ts_str(&pf.relative_path),
            ts_str(&pf.content)
        );
    }
    let _ = writeln!(out, "}}");
    let _ = writeln!(
        out,
        "\nfunction _writeGeneratedFile(filePath: string, content: string): void {{\n\
         \x20 fs.mkdirSync(path.dirname(filePath), {{ recursive: true }});\n\
         \x20 fs.writeFileSync(filePath, content, \"utf8\");\n\
         }}"
    );

    Ok(vec![GeneratedFile {
        relative_path: "contract.gen.ts".to_string(),
        content: out,
    }])
}

/// Normalizes an optional schema summary into a single JSDoc-safe line.
fn ts_doc_line(raw: Option<&str>, fallback: String) -> String {
    let text = raw.unwrap_or("").trim();
    if text.is_empty() {
        return fallback;
    }
    // Escape `*/` so schema prose cannot prematurely close a generated JSDoc comment block.
    text.lines()
        .map(str::trim)
        .collect::<Vec<_>>()
        .join(" ")
        .replace("*/", "*\\/")
}

/// Emits a numeric TypeScript `enum` matching the schema's wire values.
fn emit_enum(out: &mut String, e: &EnumIr) {
    let doc = ts_doc_line(
        e.summary.as_deref(),
        format!("Integer enumeration `{}`.", e.name),
    );
    let _ = writeln!(out, "/**\n * {doc}\n */\nexport enum {} {{", e.name);
    for m in &e.members {
        let _ = writeln!(out, "  {} = {},", m.name, m.value);
    }
    let _ = writeln!(out, "}}");
}

/// Emits a TypeScript `interface` for `s`, plus a typed error constructor when `is_error` is `true`.
fn emit_struct(out: &mut String, s: &StructIr, is_error: bool) {
    let doc = ts_doc_line(s.summary.as_deref(), format!("Data record `{}`.", s.name));
    let _ = writeln!(out, "/**\n * {doc}\n */\nexport interface {} {{", s.name);
    for f in &s.fields {
        let _ = writeln!(out, "  {}: {};", f.name, ts_type(&f.ty));
    }
    let _ = writeln!(out, "}}");
    if is_error {
        let _ = writeln!(
            out,
            "/**\n * Constructs a typed validation error wrapping `{}`.\n *\n * @param message - Human-readable error message.\n * @param detail - Structured `{}` error payload.\n * @returns Typed domain error ready to throw from handlers.\n */\nexport function make{}Error(message: string, detail: {}): VivariumDomainError<{}> {{\n\
             \x20 return new VivariumDomainError(message, detail, encodeUtf8Json(_encode_{}(detail)));\n\
             }}",
            s.name, s.name, s.name, s.name, s.name, s.name
        );
    }
}

/// Emits a TypeScript discriminated union keyed by `"kind"` plus its typed error constructor.
fn emit_union(out: &mut String, u: &UnionIr) {
    let doc = ts_doc_line(
        u.summary.as_deref(),
        format!("Discriminated union `{}`.", u.name),
    );
    let mut parts = Vec::new();
    for v in &u.variants {
        let mut fields = vec![format!("kind: {}", ts_str(&v.name))];
        for f in &v.fields {
            fields.push(format!("{}: {}", f.name, ts_type(&f.ty)));
        }
        parts.push(format!("{{ {} }}", fields.join("; ")));
    }
    let _ = writeln!(
        out,
        "/**\n * {doc}\n */\nexport type {} = {};",
        u.name,
        parts.join(" | ")
    );
    let _ = writeln!(
        out,
        "/**\n * Constructs a typed validation error wrapping `{}`.\n *\n * @param message - Human-readable error message.\n * @param detail - Structured `{}` union variant payload.\n * @returns Typed domain error ready to throw from handlers.\n */\nexport function make{}Error(message: string, detail: {}): VivariumDomainError<{}> {{\n\
         \x20 return new VivariumDomainError(message, detail, encodeUtf8Json(_encode_{}(detail)));\n\
         }}",
        u.name, u.name, u.name, u.name, u.name, u.name
    );
}

/// Emits recursive `_decode_<Name>` and `_encode_<Name>` helpers for struct `s`.
fn emit_struct_codecs(out: &mut String, s: &StructIr) {
    // Check `!== undefined` rather than truthiness so valid falsy wire values (`0`, `""`, `false`)
    // are preserved instead of falling back to defaults.
    let _ = writeln!(
        out,
        "function _decode_{}(raw: unknown): {} {{\n\
         \x20 const _o = (raw ?? {{}}) as Record<string, unknown>;\n\
         \x20 return {{",
        s.name, s.name
    );
    for f in &s.fields {
        let k = ts_str(&f.name);
        let decoded = ts_decode_expr(&f.ty, &format!("_o[{k}]"));
        if let Some(def) = &f.default {
            let d = ts_default_expr(&f.ty, def);
            let _ = writeln!(
                out,
                "    {}: _o[{k}] !== undefined ? {decoded} : {d},",
                f.name
            );
        } else {
            let _ = writeln!(out, "    {}: {decoded},", f.name);
        }
    }
    let _ = writeln!(out, "  }};\n}}");

    let _ = writeln!(
        out,
        "function _encode_{}(val: {}): Record<string, unknown> {{\n\
         \x20 return {{",
        s.name, s.name
    );
    for f in &s.fields {
        let enc = ts_encode_expr(&f.ty, &format!("val.{}", f.name));
        let _ = writeln!(out, "    {}: {enc},", f.name);
    }
    let _ = writeln!(out, "  }};\n}}");
}

/// Emits recursive `_decode_<Name>` and `_encode_<Name>` helpers dispatching on the `"kind"` tag.
fn emit_union_codecs(out: &mut String, u: &UnionIr) {
    let _ = writeln!(
        out,
        "function _decode_{}(raw: unknown): {} {{\n\
         \x20 const _o = (raw ?? {{}}) as Record<string, unknown>;\n\
         \x20 switch (_o.kind) {{",
        u.name, u.name
    );
    for v in &u.variants {
        let mut fields = vec![format!("kind: {}", ts_str(&v.name))];
        for f in &v.fields {
            let k = ts_str(&f.name);
            let decoded = ts_decode_expr(&f.ty, &format!("_o[{k}]"));
            if let Some(def) = &f.default {
                let d = ts_default_expr(&f.ty, def);
                fields.push(format!(
                    "{}: _o[{k}] !== undefined ? {decoded} : {d}",
                    f.name
                ));
            } else {
                fields.push(format!("{}: {decoded}", f.name));
            }
        }
        let _ = writeln!(
            out,
            "    case {}: return {{ {} }};",
            ts_str(&v.name),
            fields.join(", ")
        );
    }
    let _ = writeln!(
        out,
        "    default: throw new Error(`unknown {} variant: ${{String(_o.kind)}}`);",
        u.name
    );
    let _ = writeln!(out, "  }}\n}}");

    let _ = writeln!(
        out,
        "function _encode_{}(val: {}): Record<string, unknown> {{\n\
         \x20 switch (val.kind) {{",
        u.name, u.name
    );
    for v in &u.variants {
        let mut fields = vec![format!("kind: {}", ts_str(&v.name))];
        for f in &v.fields {
            let enc = ts_encode_expr(&f.ty, &format!("val.{}", f.name));
            fields.push(format!("{}: {enc}", f.name));
        }
        let _ = writeln!(
            out,
            "    case {}: return {{ {} }};",
            ts_str(&v.name),
            fields.join(", ")
        );
    }
    let _ = writeln!(out, "  }}\n}}");
}

/// Maps a schema [`TypeRefIr`] to its strict TypeScript type spelling.
fn ts_type(ty: &TypeRefIr) -> String {
    match ty {
        TypeRefIr::Bool => "boolean".to_string(),
        TypeRefIr::I32 | TypeRefIr::U32 | TypeRefIr::F32 | TypeRefIr::F64 => "number".to_string(),
        // Preserve full 64-bit integer precision via JS bigint and the lossless JSON codec.
        TypeRefIr::I64 | TypeRefIr::U64 => "bigint".to_string(),
        TypeRefIr::String => "string".to_string(),
        TypeRefIr::Bytes => "Uint8Array".to_string(),
        TypeRefIr::JsonValue => "unknown".to_string(),
        TypeRefIr::BlobRef => "BlobRef".to_string(),
        TypeRefIr::TensorRef => "TensorRef".to_string(),
        TypeRefIr::Enum { name } | TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            name.clone()
        }
        TypeRefIr::List { element } => format!("Array<{}>", ts_type(element)),
        TypeRefIr::Map { value } => format!("Record<string, {}>", ts_type(value)),
        TypeRefIr::Option { inner } => format!("{} | null", ts_type(inner)),
    }
}

/// Builds a TypeScript expression decoding raw JSON `expr` into `ty` (including Base64 `Uint8Array` and exact 64-bit `bigint`).
fn ts_decode_expr(ty: &TypeRefIr, expr: &str) -> String {
    // Recurse through options, arrays, and records so nested `bytes`, `i64`/`u64`, and structs are decoded cleanly.
    match ty {
        TypeRefIr::I64 => format!("decodeI64({expr})"),
        TypeRefIr::U64 => format!("decodeU64({expr})"),
        TypeRefIr::F32 | TypeRefIr::F64 => {
            format!("(typeof {expr} === \"bigint\" ? Number({expr}) : ({expr} as number))")
        }
        TypeRefIr::Bytes => format!("_fromBase64(String({expr} ?? \"\"))"),
        TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            format!("_decode_{name}({expr})")
        }
        TypeRefIr::Option { inner } => {
            format!("({expr} == null ? null : {})", ts_decode_expr(inner, expr))
        }
        TypeRefIr::List { element } => {
            let inner = ts_decode_expr(element, "_it");
            format!("(Array.isArray({expr}) ? ({expr} as unknown[]).map((_it) => {inner}) : [])")
        }
        TypeRefIr::Map { value } => {
            let inner = ts_decode_expr(value, "_v");
            format!("Object.fromEntries(Object.entries(({expr} ?? {{}}) as Record<string, unknown>).map(([_k, _v]) => [_k, {inner}]))")
        }
        _ => format!("({expr} as {})", ts_type(ty)),
    }
}

/// Builds a TypeScript expression encoding typed value `expr` into JSON-safe values (Base64 for `Uint8Array`).
fn ts_encode_expr(ty: &TypeRefIr, expr: &str) -> String {
    match ty {
        TypeRefIr::Bytes => format!("_toBase64({expr})"),
        TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            format!("_encode_{name}({expr})")
        }
        TypeRefIr::Option { inner } => {
            format!("({expr} == null ? null : {})", ts_encode_expr(inner, expr))
        }
        TypeRefIr::List { element } => {
            let inner = ts_encode_expr(element, "_it");
            format!("({expr}).map((_it) => {inner})")
        }
        TypeRefIr::Map { value } => {
            let inner = ts_encode_expr(value, "_v");
            format!("Object.fromEntries(Object.entries({expr}).map(([_k, _v]) => [_k, {inner}]))")
        }
        _ => expr.to_string(),
    }
}

/// Formats a schema [`DefaultValueIr`] as a TypeScript literal or enum member expression.
fn ts_default_expr(ty: &TypeRefIr, def: &DefaultValueIr) -> String {
    let is_bigint = matches!(ty, TypeRefIr::I64 | TypeRefIr::U64)
        || matches!(
            ty,
            TypeRefIr::Option { inner } if matches!(inner.as_ref(), TypeRefIr::I64 | TypeRefIr::U64)
        );
    match def {
        DefaultValueIr::Bool(b) => b.to_string(),
        DefaultValueIr::Int(i) => {
            if is_bigint {
                format!("{i}n")
            } else {
                i.to_string()
            }
        }
        DefaultValueIr::UInt(u) => {
            if is_bigint {
                format!("{u}n")
            } else {
                u.to_string()
            }
        }
        DefaultValueIr::Float(f) => format!("{f:?}"),
        DefaultValueIr::String(s) => ts_str(s),
        DefaultValueIr::None => "null".to_string(),
        DefaultValueIr::EmptyList => "[]".to_string(),
        DefaultValueIr::EnumVariant {
            enum_name, member, ..
        } => format!("{enum_name}.{member}"),
    }
}

/// Converts `raw` to `camelCase` and appends `_` on JS/TS strict keywords or dispatch locals.
fn ts_param_name(raw: &str) -> String {
    let base = to_camel_case(raw);
    match base.as_str() {
        "break" | "case" | "catch" | "class" | "const" | "continue" | "debugger" | "default"
        | "delete" | "do" | "else" | "enum" | "export" | "extends" | "false" | "finally"
        | "for" | "function" | "if" | "import" | "in" | "instanceof" | "new" | "null"
        | "return" | "super" | "switch" | "this" | "throw" | "true" | "try" | "typeof" | "var"
        | "void" | "while" | "with" | "implements" | "interface" | "let" | "package"
        | "private" | "protected" | "public" | "static" | "yield" | "await" | "arguments"
        | "eval" | "handler" | "ctx" | "method" | "payload" | "params" => format!("{base}_"),
        _ => base,
    }
}

/// Computes the `camelCase` TypeScript method name for `m`, prefixing its namespace if non-empty.
fn method_ts_name(m: &MethodIr) -> String {
    if m.namespace.is_empty() {
        to_camel_case(&m.name)
    } else {
        format!("{}{}", to_camel_case(&m.namespace), to_pascal_case(&m.name))
    }
}

/// Quotes `s` as a valid JSON/TypeScript double-quoted string literal.
fn ts_str(s: &str) -> String {
    // Delegate to `serde_json` to handle Unicode, control chars, quotes, and backslashes uniformly.
    serde_json::to_string(s).unwrap_or_else(|_| "\"\"".to_string())
}

/// Placeholder referencing [`CodegenOptions`] to keep the import alive for future TS options.
#[allow(dead_code)]
fn _unused_opts(_: &CodegenOptions) {}
