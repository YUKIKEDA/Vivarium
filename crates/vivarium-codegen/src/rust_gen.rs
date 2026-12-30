//! Pure-Rust host contract code generator.
//!
//! Emits a single self-contained `mod.rs` containing typed enums, structs, internally tagged
//! unions, a handler trait, a static JSON-RPC dispatcher with explicit Base64 handling for
//! `bytes` fields and parameters, normalized `SCHEMA_JSON`, and the embedded Python guest SDK.

use std::fmt::Write as _;

use vivarium_schema::{
    DefaultValueIr, EnumIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr, TypeRefIr, UnionIr,
};

use crate::naming::{rust_ident, rust_string_literal, to_pascal_case, GeneratedFile};
use crate::python::generate_python_sdk;
use crate::CodegenError;

/// Embedded pure-Rust Base64 codec and `serde` adapter submodules emitted into generated hosts
/// so `bytes` fields stay dependency-free without requiring an external `base64` crate.
const B64_MODULE: &str = r#"/// Internal dependency-free Base64 codec and `serde` adapter modules.
mod __vivarium_b64 {
    /// RFC 4648 standard Base64 encoding alphabet.
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    /// Encodes raw bytes as standard padded Base64 text.
    pub fn encode(data: &[u8]) -> String {
        let mut out = String::with_capacity(data.len().div_ceil(3) * 4);
        let mut i = 0;
        while i < data.len() {
            let b0 = data[i];
            let has1 = i + 1 < data.len();
            let has2 = i + 2 < data.len();
            let b1 = if has1 { data[i + 1] } else { 0 };
            let b2 = if has2 { data[i + 2] } else { 0 };
            out.push(TABLE[(b0 >> 2) as usize] as char);
            out.push(TABLE[(((b0 & 0x03) << 4) | (b1 >> 4)) as usize] as char);
            out.push(if has1 {
                TABLE[(((b1 & 0x0f) << 2) | (b2 >> 6)) as usize] as char
            } else {
                '='
            });
            out.push(if has2 {
                TABLE[(b2 & 0x3f) as usize] as char
            } else {
                '='
            });
            i += 3;
        }
        out
    }

    /// Maps one Base64 ASCII character to its 6-bit value.
    fn val(c: u8) -> Option<u8> {
        match c {
            b'A'..=b'Z' => Some(c - b'A'),
            b'a'..=b'z' => Some(c - b'a' + 26),
            b'0'..=b'9' => Some(c - b'0' + 52),
            b'+' => Some(62),
            b'/' => Some(63),
            _ => None,
        }
    }

    /// Decodes standard padded Base64 text into raw bytes.
    pub fn decode(s: &str) -> Result<Vec<u8>, String> {
        let filtered: Vec<u8> = s.bytes().filter(|b| !b.is_ascii_whitespace()).collect();
        if filtered.is_empty() {
            return Ok(Vec::new());
        }
        if filtered.len() % 4 != 0 {
            return Err("invalid base64 length".to_string());
        }
        let mut out = Vec::with_capacity((filtered.len() / 4) * 3);
        let mut i = 0;
        while i < filtered.len() {
            let c0 = val(filtered[i]).ok_or_else(|| "invalid base64 character".to_string())?;
            let c1 = val(filtered[i + 1]).ok_or_else(|| "invalid base64 character".to_string())?;
            let p2 = filtered[i + 2] == b'=';
            let p3 = filtered[i + 3] == b'=';
            if p2 && !p3 {
                return Err("invalid base64 padding".to_string());
            }
            let c2 = if p2 {
                0
            } else {
                val(filtered[i + 2]).ok_or_else(|| "invalid base64 character".to_string())?
            };
            let c3 = if p3 {
                0
            } else {
                val(filtered[i + 3]).ok_or_else(|| "invalid base64 character".to_string())?
            };
            out.push((c0 << 2) | (c1 >> 4));
            if !p2 {
                out.push(((c1 & 0x0f) << 4) | (c2 >> 2));
            }
            if !p3 {
                out.push(((c2 & 0x03) << 6) | c3);
            }
            i += 4;
        }
        Ok(out)
    }

    /// `serde` adapter encoding `Vec<u8>` as a Base64 string.
    pub mod serde_bytes {
        use serde::{Deserialize, Deserializer, Serializer};

        /// Serializes raw bytes as a Base64 string.
        pub fn serialize<S: Serializer>(data: &[u8], s: S) -> Result<S::Ok, S::Error> {
            s.serialize_str(&super::encode(data))
        }

        /// Deserializes a Base64 string into raw bytes.
        pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<Vec<u8>, D::Error> {
            let raw = String::deserialize(d)?;
            super::decode(&raw).map_err(serde::de::Error::custom)
        }
    }

    /// `serde` adapter encoding `Option<Vec<u8>>` as a nullable Base64 string.
    pub mod serde_opt_bytes {
        use serde::{Deserialize, Deserializer, Serializer};

        /// Serializes optional bytes as a nullable Base64 string.
        pub fn serialize<S: Serializer>(data: &Option<Vec<u8>>, s: S) -> Result<S::Ok, S::Error> {
            match data {
                Some(bytes) => s.serialize_some(&super::encode(bytes)),
                None => s.serialize_none(),
            }
        }

        /// Deserializes a nullable Base64 string into optional bytes.
        pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<Option<Vec<u8>>, D::Error> {
            let raw = Option::<String>::deserialize(d)?;
            match raw {
                Some(v) => super::decode(&v).map(Some).map_err(serde::de::Error::custom),
                None => Ok(None),
            }
        }
    }

    /// `serde` adapter encoding `Vec<Vec<u8>>` as a list of Base64 strings.
    pub mod serde_vec_bytes {
        use serde::ser::SerializeSeq;
        use serde::{Deserialize, Deserializer, Serializer};

        /// Serializes a slice of byte vectors as a JSON array of Base64 strings.
        pub fn serialize<S: Serializer>(data: &[Vec<u8>], s: S) -> Result<S::Ok, S::Error> {
            let mut seq = s.serialize_seq(Some(data.len()))?;
            for item in data {
                seq.serialize_element(&super::encode(item))?;
            }
            seq.end()
        }

        /// Deserializes a JSON array of Base64 strings into byte vectors.
        pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<Vec<Vec<u8>>, D::Error> {
            let items = Vec::<String>::deserialize(d)?;
            items
                .into_iter()
                .map(|raw| super::decode(&raw).map_err(serde::de::Error::custom))
                .collect()
        }
    }

    /// `serde` adapter encoding `BTreeMap<String, Vec<u8>>` as a map of Base64 strings.
    pub mod serde_map_bytes {
        use std::collections::BTreeMap;

        use serde::ser::SerializeMap;
        use serde::{Deserialize, Deserializer, Serializer};

        /// Serializes a string-keyed byte map as a JSON object of Base64 strings.
        pub fn serialize<S: Serializer>(
            data: &BTreeMap<String, Vec<u8>>,
            s: S,
        ) -> Result<S::Ok, S::Error> {
            let mut map = s.serialize_map(Some(data.len()))?;
            for (k, v) in data {
                map.serialize_entry(k, &super::encode(v))?;
            }
            map.end()
        }

        /// Deserializes a JSON object of Base64 strings into a byte map.
        pub fn deserialize<'de, D: Deserializer<'de>>(
            d: D,
        ) -> Result<BTreeMap<String, Vec<u8>>, D::Error> {
            let items = BTreeMap::<String, String>::deserialize(d)?;
            items
                .into_iter()
                .map(|(k, raw)| {
                    super::decode(&raw)
                        .map(|b| (k, b))
                        .map_err(serde::de::Error::custom)
                })
                .collect()
        }
    }

    /// Borrowed Base64 serializer wrapper enabling arbitrarily nested `bytes` containers.
    pub struct B64Ref<'a>(
        /// Borrowed raw byte slice encoded as a Base64 JSON string.
        pub &'a [u8],
    );

    impl serde::Serialize for B64Ref<'_> {
        fn serialize<S: serde::Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
            s.serialize_str(&encode(self.0))
        }
    }

    /// Owned Base64 deserializer wrapper enabling arbitrarily nested `bytes` containers.
    pub struct B64Owned(
        /// Decoded byte buffer populated from a Base64 JSON string.
        pub Vec<u8>,
    );

    impl<'de> serde::Deserialize<'de> for B64Owned {
        fn deserialize<D: serde::Deserializer<'de>>(d: D) -> Result<Self, D::Error> {
            let raw = <String as serde::Deserialize>::deserialize(d)?;
            decode(&raw).map(Self).map_err(serde::de::Error::custom)
        }
    }
}
"#;

/// Generates a pure-Rust host contract module (`mod.rs`) embedding normalized `SCHEMA_JSON`
/// and pre-generated Python guest SDK files.
pub fn generate_rust_host(ir: &SchemaIr) -> Result<Vec<GeneratedFile>, CodegenError> {
    // Pre-serialize the normalized IR and build the Python guest SDK before emitting host code
    // so both artifacts can be embedded as string constants.
    let schema_json = ir.to_json_compact()?;
    let py_files = generate_python_sdk(ir)?;

    let mut out = String::new();
    let _ = writeln!(
        out,
        "//! Auto-generated Vivarium Rust host contract for `{}`.",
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
        "/// Contract package name declared in the `.viv` schema.\npub const PACKAGE_NAME: &str = {};",
        rust_string_literal(&ir.package_name)
    );
    let _ = writeln!(
        out,
        "/// Environment variable prefix used for endpoint and token discovery.\npub const ENV_PREFIX: &str = {};",
        rust_string_literal(&ir.env_prefix)
    );
    let _ = writeln!(
        out,
        "/// Normalized `SchemaIr` JSON embedded for `rpc.schema` responses.\npub const SCHEMA_JSON: &str = {};",
        rust_string_literal(&schema_json)
    );
    let _ = writeln!(out);
    out.push_str(B64_MODULE);

    // Collect serde default-value helper functions separately and emit them after type definitions.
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
    let _ = writeln!(
        out,
        "/// Host handler trait implementing all RPC methods for `{}`.",
        ir.package_name
    );
    let _ = writeln!(out, "pub trait {trait_name} {{");
    for m in &ir.methods {
        if let Some(doc) = &m.summary {
            for line in doc.lines() {
                let _ = writeln!(out, "    /// {line}");
            }
        } else {
            let _ = writeln!(out, "    /// Handles RPC method `{}`.", m.wire_name);
        }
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
        "/// Dispatches an incoming JSON-RPC request to the matching method on `handler`."
    );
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
            let decode_expr = rust_from_json_expr(&p.ty, "v");
            if let Some(def) = &p.default {
                let def_expr = rust_default_expr(&p.ty, def);
                let _ = writeln!(
                    out,
                    "            let {var}: {pty} = match raw.get({wkey}) {{ Some(v) => {decode_expr}, None => {def_expr} }};"
                );
            } else {
                let _ = writeln!(
                    out,
                    "            let {var}: {pty} = match raw.get({wkey}) {{ Some(v) => {decode_expr}, None => return Err(RpcError::invalid_params(format!(\"missing parameter {}\"))) }};",
                    p.name
                );
            }
            args.push(var);
        }
        let call = format!("handler.{fn_name}({})", args.join(", "));
        // Domain-typed `throws` errors are wrapped via `RpcError::domain` so clients can decode
        // structured `error.data`; untyped errors propagate as raw `RpcError`.
        if m.error_type.is_some() {
            let _ = writeln!(
                out,
                "            let res = {call}.map_err(|e| RpcError::domain(\"domain error\", &e))?;"
            );
        } else {
            let _ = writeln!(out, "            let res = {call}?;");
        }
        if let Some(ret_ty) = &m.return_type {
            let enc = rust_to_json_expr(ret_ty, "&res");
            let _ = writeln!(out, "            let json_val: serde_json::Value = {enc};");
            let _ = writeln!(
                out,
                "            serde_json::to_vec(&json_val).map_err(|e| RpcError::internal(e.to_string()))"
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
    let _ = writeln!(
        out,
        "/// Returns `true` when `method` is a read-only query in this contract."
    );
    let _ = writeln!(out, "pub fn is_query(method: &str) -> bool {{");
    let _ = writeln!(out, "    matches!(method,");
    let mut query_names: Vec<String> = ir
        .methods
        .iter()
        .filter(|m| m.kind == MethodKindIr::Query)
        .map(|m| rust_string_literal(&m.wire_name))
        .collect();
    // Keep `matches!` syntactically valid when a contract declares no query methods.
    if query_names.is_empty() {
        query_names.push("\"__never__\"".to_string());
    }
    let _ = writeln!(out, "        {}", query_names.join(" | "));
    let _ = writeln!(out, "    )");
    let _ = writeln!(out, "}}");

    // Event topic constants
    if !ir.events.is_empty() {
        let _ = writeln!(out);
        let _ = writeln!(out, "/// Broadcast event topic name constants.");
        let _ = writeln!(out, "pub mod events {{");
        for ev in &ir.events {
            if let Some(doc) = &ev.summary {
                for line in doc.lines() {
                    let _ = writeln!(out, "    /// {line}");
                }
            } else {
                let _ = writeln!(out, "    /// Topic name for event `{}`.", ev.topic);
            }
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
    let _ = writeln!(
        out,
        "/// Pre-generated Python guest SDK `(relative_path, contents)` pairs."
    );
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
        "/// Writes all embedded Python guest SDK files under `out_dir`.\n\
         pub fn export_python_sdk(out_dir: &Path) -> std::io::Result<()> {{\n\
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

/// Emits a `#[repr]`-free integer-serialized Rust enum mirroring the schema's wire values.
fn emit_enum(out: &mut String, e: &EnumIr) {
    if let Some(doc) = &e.summary {
        for line in doc.lines() {
            let _ = writeln!(out, "/// {line}");
        }
    }
    let _ = writeln!(out, "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]");
    let _ = writeln!(out, "pub enum {} {{", e.name);
    for m in &e.members {
        if let Some(mdoc) = &m.summary {
            for line in mdoc.lines() {
                let _ = writeln!(out, "    /// {line}");
            }
        }
        let _ = writeln!(out, "    {} = {},", m.name, m.value);
    }
    let _ = writeln!(out, "}}");
    // Emit manual `Serialize`/`Deserialize` so enums travel as `i32` integers on the wire rather
    // than serde's default string variant names.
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

/// Emits a `Serialize`/`Deserialize` Rust struct for `s`, appending field default helpers to `default_fns`.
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

/// Emits an internally tagged (`#[serde(tag = "kind")]`) Rust enum for discriminated union `u`.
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
    // Match the cross-language wire discriminator convention (`{"kind": "<Variant>", ...}`).
    let _ = writeln!(out, "#[serde(tag = \"kind\")]");
    let _ = writeln!(out, "pub enum {} {{", u.name);
    for v in &u.variants {
        if let Some(vdoc) = &v.summary {
            for line in vdoc.lines() {
                let _ = writeln!(out, "    /// {line}");
            }
        } else {
            let _ = writeln!(out, "    /// Variant `{}` of `{}`.", v.name, u.name);
        }
        if v.fields.is_empty() {
            let v_ident = crate::naming::rust_raw_ident(&v.name);
            if v_ident != v.name {
                let _ = writeln!(
                    out,
                    "    #[serde(rename = {})]",
                    rust_string_literal(&v.name)
                );
            }
            let _ = writeln!(out, "    {v_ident},");
        } else {
            let v_ident = crate::naming::rust_raw_ident(&v.name);
            if v_ident != v.name {
                let _ = writeln!(
                    out,
                    "    #[serde(rename = {})]",
                    rust_string_literal(&v.name)
                );
            }
            let _ = writeln!(out, "    {v_ident} {{");
            // Qualify default-helper names with `<Union>_<Variant>` to prevent collisions across variants.
            let scope = format!("{}_{}", u.name, v.name);
            for f in &v.fields {
                emit_field(out, default_fns, &scope, f, "");
            }
            let _ = writeln!(out, "    }},");
        }
    }
    let _ = writeln!(out, "}}");
}

/// Returns the `__vivarium_b64` serde adapter path for `bytes` and single-level container shapes.
fn serde_bytes_mod(ty: &TypeRefIr) -> Option<&'static str> {
    // Serde attributes cover direct `bytes`, `Option<bytes>`, `Vec<bytes>`, and `Map<string, bytes>`.
    match ty {
        TypeRefIr::Bytes => Some("__vivarium_b64::serde_bytes"),
        TypeRefIr::Option { inner } if matches!(inner.as_ref(), TypeRefIr::Bytes) => {
            Some("__vivarium_b64::serde_opt_bytes")
        }
        TypeRefIr::List { element } if matches!(element.as_ref(), TypeRefIr::Bytes) => {
            Some("__vivarium_b64::serde_vec_bytes")
        }
        TypeRefIr::Map { value } if matches!(value.as_ref(), TypeRefIr::Bytes) => {
            Some("__vivarium_b64::serde_map_bytes")
        }
        _ => None,
    }
}

/// Builds a Rust expression converting `&T` to a `Serialize` wrapper using `B64Ref` for `bytes`.
fn rust_b64_wrap_expr(ty: &TypeRefIr, expr: &str) -> String {
    match ty {
        TypeRefIr::Bytes => format!("__vivarium_b64::B64Ref({expr}.as_slice())"),
        TypeRefIr::Option { inner } => format!(
            "{expr}.as_ref().map(|_v| {})",
            rust_b64_wrap_expr(inner, "_v")
        ),
        TypeRefIr::List { element } => format!(
            "{expr}.iter().map(|_v| {}).collect::<Vec<_>>()",
            rust_b64_wrap_expr(element, "_v")
        ),
        TypeRefIr::Map { value } => format!(
            "{expr}.iter().map(|(_k, _v)| (_k.as_str(), {})).collect::<BTreeMap<_, _>>()",
            rust_b64_wrap_expr(value, "_v")
        ),
        _ => expr.to_string(),
    }
}

/// Returns the Rust `Deserialize` wrapper type using `B64Owned` in place of `Vec<u8>`.
fn rust_b64_owned_type(ty: &TypeRefIr) -> String {
    match ty {
        TypeRefIr::Bytes => "__vivarium_b64::B64Owned".to_string(),
        TypeRefIr::Option { inner } => format!("Option<{}>", rust_b64_owned_type(inner)),
        TypeRefIr::List { element } => format!("Vec<{}>", rust_b64_owned_type(element)),
        TypeRefIr::Map { value } => {
            format!("BTreeMap<String, {}>", rust_b64_owned_type(value))
        }
        other => rust_type(other),
    }
}

/// Builds a Rust expression unwrapping `rust_b64_owned_type(ty)` back into `rust_type(ty)`.
fn rust_b64_unwrap_expr(ty: &TypeRefIr, expr: &str) -> String {
    match ty {
        TypeRefIr::Bytes => format!("{expr}.0"),
        TypeRefIr::Option { inner } => {
            format!("{expr}.map(|_v| {})", rust_b64_unwrap_expr(inner, "_v"))
        }
        TypeRefIr::List { element } => format!(
            "{expr}.into_iter().map(|_v| {}).collect::<Vec<_>>()",
            rust_b64_unwrap_expr(element, "_v")
        ),
        TypeRefIr::Map { value } => format!(
            "{expr}.into_iter().map(|(_k, _v)| (_k, {})).collect::<BTreeMap<_, _>>()",
            rust_b64_unwrap_expr(value, "_v")
        ),
        _ => expr.to_string(),
    }
}

/// Emits a single struct or union-variant field with `rename`, `default`, and Base64 serde attributes.
fn emit_field(out: &mut String, default_fns: &mut String, scope: &str, f: &FieldIr, vis: &str) {
    if let Some(fdoc) = &f.summary {
        for line in fdoc.lines() {
            let _ = writeln!(out, "    /// {line}");
        }
    } else {
        let _ = writeln!(out, "    /// Field `{}` of `{scope}`.", f.name);
    }
    let ident = rust_ident(&f.name);
    let ty = rust_type(&f.ty);
    let mut serde_attrs = Vec::new();
    // Preserve the exact schema wire key whenever casing or raw-identifier escaping alters the Rust name.
    if ident != f.name || ident.starts_with("r#") {
        serde_attrs.push(format!("rename = {}", rust_string_literal(&f.name)));
    }
    if let Some(def) = &f.default {
        // Serde requires a zero-argument function path for non-`Default::default()` field defaults.
        let fn_name = format!(
            "__default_{}_{}",
            scope.to_ascii_lowercase(),
            f.name.to_ascii_lowercase()
        );
        let expr = rust_default_expr(&f.ty, def);
        let _ = writeln!(
            default_fns,
            "/// Default value helper for `{scope}.{}`.\nfn {fn_name}() -> {ty} {{ {expr} }}",
            f.name
        );
        serde_attrs.push(format!("default = \"{fn_name}\""));
    }
    if let Some(with_mod) = serde_bytes_mod(&f.ty) {
        serde_attrs.push(format!("with = \"{with_mod}\""));
    } else if ty_contains_bytes(&f.ty) {
        // Generate recursive Base64 serde helpers for arbitrarily nested `bytes` containers
        // (for example `Vec<Option<Vec<u8>>>`).
        let ser_fn = format!(
            "__b64_ser_{}_{}",
            scope.to_ascii_lowercase(),
            f.name.to_ascii_lowercase()
        );
        let de_fn = format!(
            "__b64_de_{}_{}",
            scope.to_ascii_lowercase(),
            f.name.to_ascii_lowercase()
        );
        let wrap = rust_b64_wrap_expr(&f.ty, "_data");
        let owned_ty = rust_b64_owned_type(&f.ty);
        let unwrap = rust_b64_unwrap_expr(&f.ty, "_raw");
        let _ = writeln!(
            default_fns,
            "/// Recursive Base64 serializer helper for `{scope}.{}`.\n\
             fn {ser_fn}<S: serde::Serializer>(_data: &{ty}, _s: S) -> Result<S::Ok, S::Error> {{ serde::Serialize::serialize(&({wrap}), _s) }}\n\
             /// Recursive Base64 deserializer helper for `{scope}.{}`.\n\
             fn {de_fn}<'de, D: serde::Deserializer<'de>>(_d: D) -> Result<{ty}, D::Error> {{ let _raw = <{owned_ty} as serde::Deserialize>::deserialize(_d)?; Ok({unwrap}) }}",
            f.name, f.name
        );
        serde_attrs.push(format!("serialize_with = \"{ser_fn}\""));
        serde_attrs.push(format!("deserialize_with = \"{de_fn}\""));
    }
    if !serde_attrs.is_empty() {
        let _ = writeln!(out, "    #[serde({})]", serde_attrs.join(", "));
    }
    let _ = writeln!(out, "    {vis}{ident}: {ty},");
}

/// Returns `true` if `ty` is `Bytes` or recursively contains `Bytes` inside options, lists, or maps.
fn ty_contains_bytes(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::Bytes => true,
        TypeRefIr::Option { inner } => ty_contains_bytes(inner),
        TypeRefIr::List { element } => ty_contains_bytes(element),
        TypeRefIr::Map { value } => ty_contains_bytes(value),
        _ => false,
    }
}

/// Builds a Rust expression decoding JSON value `expr` into `ty`, applying Base64 decoding for `bytes`.
fn rust_from_json_expr(ty: &TypeRefIr, expr: &str) -> String {
    // Fast path when no nested `bytes` appear: delegate directly to `serde_json::from_value`.
    if !ty_contains_bytes(ty) {
        return format!(
            "serde_json::from_value({expr}.clone()).map_err(|e| RpcError::invalid_params(e.to_string()))?"
        );
    }
    // Recursively decode Base64 strings inside top-level and arbitrarily nested containers.
    match ty {
        TypeRefIr::Bytes => format!(
            "__vivarium_b64::decode({expr}.as_str().ok_or_else(|| RpcError::invalid_params(\"expected base64 string\"))?).map_err(RpcError::invalid_params)?"
        ),
        TypeRefIr::Option { inner } => format!(
            "if ({expr}).is_null() {{ None }} else {{ Some({}) }}",
            rust_from_json_expr(inner, expr)
        ),
        TypeRefIr::List { element } => format!(
            "({expr}).as_array().ok_or_else(|| RpcError::invalid_params(\"expected array\"))?.iter().map(|_item| Ok::<_, RpcError>({})).collect::<Result<Vec<_>, RpcError>>()?",
            rust_from_json_expr(element, "_item")
        ),
        TypeRefIr::Map { value } => format!(
            "({expr}).as_object().ok_or_else(|| RpcError::invalid_params(\"expected object\"))?.iter().map(|(_k, _v)| Ok::<_, RpcError>((_k.clone(), {}))).collect::<Result<BTreeMap<String, _>, RpcError>>()?",
            rust_from_json_expr(value, "_v")
        ),
        _ => format!(
            "serde_json::from_value({expr}.clone()).map_err(|e| RpcError::invalid_params(e.to_string()))?"
        ),
    }
}

/// Builds a Rust expression encoding `expr` of type `ty` into `serde_json::Value` with Base64 for `bytes`.
fn rust_to_json_expr(ty: &TypeRefIr, expr: &str) -> String {
    // Fast path when no nested `bytes` appear: rely on generated `Serialize` implementations.
    if !ty_contains_bytes(ty) {
        return format!(
            "serde_json::to_value({expr}).map_err(|e| RpcError::internal(e.to_string()))?"
        );
    }
    // Mirror `rust_from_json_expr` so `bytes` return values always emit Base64 strings.
    match ty {
        TypeRefIr::Bytes => format!("serde_json::Value::String(__vivarium_b64::encode({expr}))"),
        TypeRefIr::Option { inner } => format!(
            "match {expr} {{ Some(_v) => {}, None => serde_json::Value::Null }}",
            rust_to_json_expr(inner, "_v")
        ),
        TypeRefIr::List { element } => format!(
            "serde_json::Value::Array(({expr}).iter().map(|_item| Ok::<_, RpcError>({})).collect::<Result<Vec<_>, RpcError>>()?)",
            rust_to_json_expr(element, "_item")
        ),
        TypeRefIr::Map { value } => format!(
            "serde_json::Value::Object(({expr}).iter().map(|(_k, _v)| Ok::<_, RpcError>((_k.clone(), {}))).collect::<Result<serde_json::Map<String, _>, RpcError>>()?)",
            rust_to_json_expr(value, "_v")
        ),
        _ => format!(
            "serde_json::to_value({expr}).map_err(|e| RpcError::internal(e.to_string()))?"
        ),
    }
}

/// Maps a schema [`TypeRefIr`] to its idiomatic Rust type spelling.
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
        TypeRefIr::Bytes => "Vec<u8>".to_string(),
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

/// Formats a schema [`DefaultValueIr`] as a Rust expression matching `ty`.
fn rust_default_expr(ty: &TypeRefIr, def: &DefaultValueIr) -> String {
    // Wrap non-null defaults inside `Some(...)` when the target field or parameter is `Option<T>`.
    if let TypeRefIr::Option { inner } = ty {
        if matches!(def, DefaultValueIr::None) {
            return "None".to_string();
        }
        return format!("Some({})", rust_default_expr(inner, def));
    }
    match def {
        DefaultValueIr::Bool(b) => b.to_string(),
        DefaultValueIr::Int(v) => v.to_string(),
        DefaultValueIr::UInt(v) => format!("{v}u64"),
        DefaultValueIr::Float(v) => {
            // Ensure whole-number floats include `.0` so Rust infers a floating-point literal.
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

/// Computes the keyword-safe Rust trait method name for `m`, prefixing its namespace if non-empty.
fn method_rust_name(m: &MethodIr) -> String {
    if m.namespace.is_empty() {
        rust_ident(&m.name)
    } else {
        rust_ident(&format!("{}_{}", m.namespace, m.name))
    }
}
