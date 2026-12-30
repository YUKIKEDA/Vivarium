use std::fmt::Write as _;

use vivarium_schema::{
    DefaultValueIr, EnumIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr, TypeRefIr, UnionIr,
};

use crate::naming::{rust_ident, rust_string_literal, to_pascal_case, GeneratedFile};
use crate::python::generate_python_sdk;
use crate::CodegenError;

/// Generates a pure-Rust host contract module (`mod.rs`) embedding normalized `SCHEMA_JSON`
/// and pre-generated Python guest SDK files.
pub fn generate_rust_host(ir: &SchemaIr) -> Result<Vec<GeneratedFile>, CodegenError> {
    let schema_json = ir.to_json_compact()?;
    let py_files = generate_python_sdk(ir)?;

    let mut out = String::new();
    let _ = writeln!(
        out,
        "//! Auto-generated Vivarium v2 Rust host contract for `{}`.",
        ir.package_name
    );
    let _ = writeln!(out, "#![allow(dead_code, unused_imports, clippy::all)]");
    let _ = writeln!(out);
    let _ = writeln!(out, "use std::collections::BTreeMap;");
    let _ = writeln!(out, "use std::path::Path;");
    let _ = writeln!(out, "use serde::{{Deserialize, Serialize}};");
    let _ = writeln!(
        out,
        "use vivarium::{{BlobRef, RequestContext, RpcError, TensorRef}};"
    );
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "pub const PACKAGE_NAME: &str = {};",
        rust_string_literal(&ir.package_name)
    );
    let _ = writeln!(
        out,
        "pub const ENV_PREFIX: &str = {};",
        rust_string_literal(&ir.env_prefix)
    );
    let _ = writeln!(
        out,
        "pub const SCHEMA_JSON: &str = {};",
        rust_string_literal(&schema_json)
    );

    let mut default_fns = String::new();
    for e in &ir.enums {
        let _ = writeln!(out);
        emit_enum(&mut out, e);
    }
    for s in &ir.structs {
        let _ = writeln!(out);
        emit_struct(&mut out, &mut default_fns, s);
    }
    for u in &ir.unions {
        let _ = writeln!(out);
        emit_union(&mut out, &mut default_fns, u);
    }
    if !default_fns.is_empty() {
        let _ = writeln!(out);
        out.push_str(&default_fns);
    }

    // Handler trait
    let trait_name = format!("{}Handler", to_pascal_case(&ir.package_name));
    let _ = writeln!(out);
    let _ = writeln!(out, "pub trait {trait_name} {{");
    for m in &ir.methods {
        let fn_name = method_rust_name(m);
        let ret_ty = m
            .return_type
            .as_ref()
            .map_or_else(|| "()".to_string(), rust_type);
        let err_ty = m
            .error_type
            .as_ref()
            .cloned()
            .unwrap_or_else(|| "RpcError".to_string());
        let mut params = vec![
            "&mut self".to_string(),
            "ctx: &RequestContext<'_>".to_string(),
        ];
        for p in &m.params {
            params.push(format!("{}: {}", rust_ident(&p.name), rust_type(&p.ty)));
        }
        let _ = writeln!(
            out,
            "    fn {fn_name}({}) -> Result<{ret_ty}, {err_ty}>;",
            params.join(", ")
        );
    }
    let _ = writeln!(out, "}}");

    // Static dispatcher
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "pub fn dispatch_request<H: {trait_name}>(\n\
         \x20   handler: &mut H,\n\
         \x20   ctx: &RequestContext<'_>,\n\
         \x20   method: &str,\n\
         \x20   payload_json: &[u8],\n\
         ) -> Result<Vec<u8>, RpcError> {{"
    );
    let _ = writeln!(out, "    match method {{");
    for m in &ir.methods {
        let fn_name = method_rust_name(m);
        let wire_lit = rust_string_literal(&m.wire_name);
        let _ = writeln!(out, "        {wire_lit} => {{");
        if !m.params.is_empty() {
            let _ = writeln!(
                out,
                "            let raw: serde_json::Map<String, serde_json::Value> = if payload_json.is_empty() {{ serde_json::Map::new() }} else {{ serde_json::from_slice(payload_json).map_err(|e| RpcError::invalid_params(e.to_string()))? }};"
            );
        }
        let mut args = vec!["ctx".to_string()];
        for p in &m.params {
            let var = rust_ident(&p.name);
            let wkey = rust_string_literal(&p.name);
            let pty = rust_type(&p.ty);
            if let Some(def) = &p.default {
                let def_expr = rust_default_expr(&p.ty, def);
                let _ = writeln!(
                    out,
                    "            let {var}: {pty} = match raw.get({wkey}) {{ Some(v) => serde_json::from_value(v.clone()).map_err(|e| RpcError::invalid_params(e.to_string()))?, None => {def_expr} }};"
                );
            } else {
                let _ = writeln!(
                    out,
                    "            let {var}: {pty} = match raw.get({wkey}) {{ Some(v) => serde_json::from_value(v.clone()).map_err(|e| RpcError::invalid_params(e.to_string()))?, None => return Err(RpcError::invalid_params(format!(\"missing parameter {}\"))) }};",
                    p.name
                );
            }
            args.push(var);
        }
        let call = format!("handler.{fn_name}({})", args.join(", "));
        if m.error_type.is_some() {
            let _ = writeln!(
                out,
                "            let res = {call}.map_err(|e| RpcError::domain(\"domain error\", &e))?;"
            );
        } else {
            let _ = writeln!(out, "            let res = {call}?;");
        }
        if m.return_type.is_some() {
            let _ = writeln!(
                out,
                "            serde_json::to_vec(&res).map_err(|e| RpcError::internal(e.to_string()))"
            );
        } else {
            let _ = writeln!(out, "            Ok(b\"null\".to_vec())");
        }
        let _ = writeln!(out, "        }}");
    }
    let _ = writeln!(
        out,
        "        _ => Err(RpcError::new(vivarium::rpc_code::METHOD_NOT_FOUND, format!(\"unknown method '{{method}}'\"))),"
    );
    let _ = writeln!(out, "    }}");
    let _ = writeln!(out, "}}");

    // Method kind lookup helper
    let _ = writeln!(out);
    let _ = writeln!(out, "pub fn is_query(method: &str) -> bool {{");
    let _ = writeln!(out, "    matches!(method,");
    let mut query_names: Vec<String> = ir
        .methods
        .iter()
        .filter(|m| m.kind == MethodKindIr::Query)
        .map(|m| rust_string_literal(&m.wire_name))
        .collect();
    if query_names.is_empty() {
        query_names.push("\"__never__\"".to_string());
    }
    let _ = writeln!(out, "        {}", query_names.join(" | "));
    let _ = writeln!(out, "    )");
    let _ = writeln!(out, "}}");

    // Event topic constants
    if !ir.events.is_empty() {
        let _ = writeln!(out);
        let _ = writeln!(out, "pub mod events {{");
        for ev in &ir.events {
            let cname = ev.topic.replace('.', "_").to_ascii_uppercase();
            let _ = writeln!(
                out,
                "    pub const {cname}: &str = {};",
                rust_string_literal(&ev.topic)
            );
        }
        let _ = writeln!(out, "}}");
    }

    // Embedded Python SDK exporter
    let _ = writeln!(out);
    let _ = writeln!(out, "pub const PYTHON_SDK_FILES: &[(&str, &str)] = &[");
    for pf in &py_files {
        let _ = writeln!(
            out,
            "    ({}, {}),",
            rust_string_literal(&pf.relative_path),
            rust_string_literal(&pf.content)
        );
    }
    let _ = writeln!(out, "];");
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "pub fn export_python_sdk(out_dir: &Path) -> std::io::Result<()> {{\n\
         \x20   for &(rel, content) in PYTHON_SDK_FILES {{\n\
         \x20       let dest = out_dir.join(rel);\n\
         \x20       if let Some(parent) = dest.parent() {{\n\
         \x20           std::fs::create_dir_all(parent)?;\n\
         \x20       }}\n\
         \x20       std::fs::write(dest, content)?;\n\
         \x20   }}\n\
         \x20   Ok(())\n\
         }}"
    );

    Ok(vec![GeneratedFile {
        relative_path: "mod.rs".to_string(),
        content: out,
    }])
}

fn emit_enum(out: &mut String, e: &EnumIr) {
    if let Some(doc) = &e.summary {
        for line in doc.lines() {
            let _ = writeln!(out, "/// {line}");
        }
    }
    let _ = writeln!(out, "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]");
    let _ = writeln!(out, "pub enum {} {{", e.name);
    for m in &e.members {
        let _ = writeln!(out, "    {} = {},", m.name, m.value);
    }
    let _ = writeln!(out, "}}");
    let _ = writeln!(out, "impl Serialize for {} {{", e.name);
    let _ = writeln!(
        out,
        "    fn serialize<S: serde::Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {{ s.serialize_i32(*self as i32) }}"
    );
    let _ = writeln!(out, "}}");
    let _ = writeln!(out, "impl<'de> Deserialize<'de> for {} {{", e.name);
    let _ = writeln!(
        out,
        "    fn deserialize<D: serde::Deserializer<'de>>(d: D) -> Result<Self, D::Error> {{"
    );
    let _ = writeln!(out, "        let v = i32::deserialize(d)?;");
    let _ = writeln!(out, "        match v {{");
    for m in &e.members {
        let _ = writeln!(out, "            {} => Ok(Self::{}),", m.value, m.name);
    }
    let _ = writeln!(
        out,
        "            other => Err(serde::de::Error::custom(format!(\"invalid {} value {{other}}\"))),"
        , e.name
    );
    let _ = writeln!(out, "        }}");
    let _ = writeln!(out, "    }}");
    let _ = writeln!(out, "}}");
}

fn emit_struct(out: &mut String, default_fns: &mut String, s: &StructIr) {
    if let Some(doc) = &s.summary {
        for line in doc.lines() {
            let _ = writeln!(out, "/// {line}");
        }
    }
    let _ = writeln!(
        out,
        "#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"
    );
    let _ = writeln!(out, "pub struct {} {{", s.name);
    for f in &s.fields {
        emit_field(out, default_fns, &s.name, f, "pub ");
    }
    let _ = writeln!(out, "}}");
}

fn emit_union(out: &mut String, default_fns: &mut String, u: &UnionIr) {
    if let Some(doc) = &u.summary {
        for line in doc.lines() {
            let _ = writeln!(out, "/// {line}");
        }
    }
    let _ = writeln!(
        out,
        "#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"
    );
    let _ = writeln!(out, "#[serde(tag = \"kind\")]");
    let _ = writeln!(out, "pub enum {} {{", u.name);
    for v in &u.variants {
        if v.fields.is_empty() {
            let _ = writeln!(out, "    {},", v.name);
        } else {
            let _ = writeln!(out, "    {} {{", v.name);
            let scope = format!("{}_{}", u.name, v.name);
            for f in &v.fields {
                emit_field(out, default_fns, &scope, f, "");
            }
            let _ = writeln!(out, "    }},");
        }
    }
    let _ = writeln!(out, "}}");
}

fn emit_field(out: &mut String, default_fns: &mut String, scope: &str, f: &FieldIr, vis: &str) {
    let ident = rust_ident(&f.name);
    let ty = rust_type(&f.ty);
    if ident != f.name || ident.starts_with("r#") {
        let _ = writeln!(
            out,
            "    #[serde(rename = {})]",
            rust_string_literal(&f.name)
        );
    }
    if let Some(def) = &f.default {
        let fn_name = format!(
            "__default_{}_{}",
            scope.to_ascii_lowercase(),
            f.name.to_ascii_lowercase()
        );
        let expr = rust_default_expr(&f.ty, def);
        let _ = writeln!(default_fns, "fn {fn_name}() -> {ty} {{ {expr} }}");
        let _ = writeln!(out, "    #[serde(default = \"{fn_name}\")]");
    }
    let _ = writeln!(out, "    {vis}{ident}: {ty},");
}

fn rust_type(ty: &TypeRefIr) -> String {
    match ty {
        TypeRefIr::Bool => "bool".to_string(),
        TypeRefIr::I32 => "i32".to_string(),
        TypeRefIr::I64 => "i64".to_string(),
        TypeRefIr::U32 => "u32".to_string(),
        TypeRefIr::U64 => "u64".to_string(),
        TypeRefIr::F32 => "f32".to_string(),
        TypeRefIr::F64 => "f64".to_string(),
        TypeRefIr::String => "String".to_string(),
        TypeRefIr::Bytes => "String".to_string(), // Base64 string wire format
        TypeRefIr::JsonValue => "serde_json::Value".to_string(),
        TypeRefIr::BlobRef => "BlobRef".to_string(),
        TypeRefIr::TensorRef => "TensorRef".to_string(),
        TypeRefIr::Enum { name } | TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            name.clone()
        }
        TypeRefIr::List { element } => format!("Vec<{}>", rust_type(element)),
        TypeRefIr::Map { value } => format!("BTreeMap<String, {}>", rust_type(value)),
        TypeRefIr::Option { inner } => format!("Option<{}>", rust_type(inner)),
    }
}

fn rust_default_expr(ty: &TypeRefIr, def: &DefaultValueIr) -> String {
    if let TypeRefIr::Option { inner } = ty {
        if matches!(def, DefaultValueIr::None) {
            return "None".to_string();
        }
        return format!("Some({})", rust_default_expr(inner, def));
    }
    match def {
        DefaultValueIr::Bool(b) => b.to_string(),
        DefaultValueIr::Int(v) => v.to_string(),
        DefaultValueIr::Float(v) => {
            let s = format!("{v:?}");
            if s.contains('.') || s.contains('e') || s.contains('E') {
                s
            } else {
                format!("{s}.0")
            }
        }
        DefaultValueIr::String(s) => format!("{}.to_string()", rust_string_literal(s)),
        DefaultValueIr::None => "None".to_string(),
        DefaultValueIr::EmptyList => "Vec::new()".to_string(),
        DefaultValueIr::EnumVariant {
            enum_name, member, ..
        } => format!("{enum_name}::{member}"),
    }
}

fn method_rust_name(m: &MethodIr) -> String {
    if m.namespace.is_empty() {
        rust_ident(&m.name)
    } else {
        rust_ident(&format!("{}_{}", m.namespace, m.name))
    }
}
