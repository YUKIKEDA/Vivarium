//! Bidirectional runtime JSON wire validator and normalizer driven by [`SchemaIr`].
//!
//! Enforcing parameter, result, domain-error, and event shapes once at the Rust core boundary
//! keeps validation and default-fill behavior identical across every host language binding.

use serde_json::{Map, Number, Value};

use crate::ir::{DefaultValueIr, FieldIr, MethodIr, SchemaIr, TypeRefIr};

/// Canonical DLPack-aligned tensor dtype names accepted on the wire.
const VALID_DTYPES: &[&str] = &[
    "bool", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f16", "bf16", "f32", "f64",
];

/// Maximum container nesting depth permitted during recursive wire validation.
const MAX_WIRE_NESTING_DEPTH: usize = 64;

impl SchemaIr {
    /// Validates and normalizes incoming RPC `params` against `method`.
    ///
    /// Top-level `null` params normalize to an empty object. Missing parameters and explicit
    /// `null` on defaulted non-`Option` top-level parameters receive their schema default; missing
    /// `Option` parameters normalize to `null`. Non-object params (such as arrays or scalars) are
    /// always rejected.
    ///
    /// # Errors
    ///
    /// Returns a human-readable diagnostic describing the first violated schema invariant.
    pub fn validate_and_normalize_params(
        &self,
        method: &MethodIr,
        params: &Value,
    ) -> Result<Value, String> {
        let empty = Map::new();
        let obj = if params.is_null() {
            &empty
        } else {
            params.as_object().ok_or_else(|| {
                format!(
                    "method '{}': expected JSON object for params",
                    method.wire_name
                )
            })?
        };
        let mut out = obj.clone();
        for param in &method.params {
            let path = format!("{}.{}", method.wire_name, param.name);
            match obj.get(&param.name) {
                None => {
                    if let Some(def) = &param.default {
                        out.insert(param.name.clone(), default_value_to_wire(def)?);
                    } else if matches!(param.ty, TypeRefIr::Option { .. }) {
                        out.insert(param.name.clone(), Value::Null);
                    } else {
                        return Err(format!("missing required parameter '{path}'"));
                    }
                }
                Some(raw) => {
                    // Top-level RPC params coerce explicit null to the schema default for
                    // Python SDK optional kwargs; struct/union fields enforce strict nullability.
                    if raw.is_null() && !matches!(param.ty, TypeRefIr::Option { .. }) {
                        if let Some(def) = &param.default {
                            out.insert(param.name.clone(), default_value_to_wire(def)?);
                        } else {
                            return Err(format!("parameter '{path}': expected non-null value"));
                        }
                    } else {
                        let norm = self.validate_and_normalize_value(&param.ty, raw, &path)?;
                        out.insert(param.name.clone(), norm);
                    }
                }
            }
        }
        Ok(Value::Object(out))
    }

    /// Validates and normalizes an outgoing RPC `result` against `method.return_type`.
    ///
    /// Void methods (`return_type: None`) accept only JSON `null`.
    ///
    /// # Errors
    ///
    /// Returns a human-readable diagnostic if `result` does not conform to the declared type.
    pub fn validate_and_normalize_result(
        &self,
        method: &MethodIr,
        result: &Value,
    ) -> Result<Value, String> {
        match &method.return_type {
            None => {
                if result.is_null() {
                    Ok(Value::Null)
                } else {
                    Err(format!(
                        "method '{}': void command must return null",
                        method.wire_name
                    ))
                }
            }
            Some(ty) => self.validate_and_normalize_value(
                ty,
                result,
                &format!("{}.return", method.wire_name),
            ),
        }
    }

    /// Validates and normalizes structured `error.data` against `method.error_type` when declared.
    ///
    /// Methods without a declared `error_type` pass `data` through unchanged.
    ///
    /// # Errors
    ///
    /// Returns a human-readable diagnostic if `data` violates the declared error struct or union.
    pub fn validate_and_normalize_error_data(
        &self,
        method: &MethodIr,
        data: &Value,
    ) -> Result<Value, String> {
        let Some(err_name) = &method.error_type else {
            return Ok(data.clone());
        };
        let err_ty = if self.unions.iter().any(|u| &u.name == err_name) {
            TypeRefIr::Union {
                name: err_name.clone(),
            }
        } else {
            TypeRefIr::Struct {
                name: err_name.clone(),
            }
        };
        self.validate_and_normalize_value(&err_ty, data, &format!("{}.error", method.wire_name))
    }

    /// Validates and normalizes an outgoing broadcast event payload for `topic`.
    ///
    /// # Errors
    ///
    /// Returns a diagnostic if `topic` is undeclared or `payload` violates its payload schema.
    pub fn validate_and_normalize_event(
        &self,
        topic: &str,
        payload: &Value,
    ) -> Result<Value, String> {
        let ev = self
            .find_event(topic)
            .ok_or_else(|| format!("undeclared event topic '{topic}'"))?;
        self.validate_and_normalize_value(&ev.payload_type, payload, topic)
    }

    /// Recursively validates and normalizes `val` against `ty`, reporting errors at `path`.
    ///
    /// # Errors
    ///
    /// Returns a diagnostic describing the first type, range, encoding, or structural mismatch.
    pub fn validate_and_normalize_value(
        &self,
        ty: &TypeRefIr,
        val: &Value,
        path: &str,
    ) -> Result<Value, String> {
        self.validate_value_depth(ty, val, path, 0)
    }

    /// Recursively validates `val` against `ty` while enforcing [`MAX_WIRE_NESTING_DEPTH`].
    fn validate_value_depth(
        &self,
        ty: &TypeRefIr,
        val: &Value,
        path: &str,
        depth: usize,
    ) -> Result<Value, String> {
        if depth > MAX_WIRE_NESTING_DEPTH {
            return Err(format!(
                "{path}: nesting depth exceeds maximum ({MAX_WIRE_NESTING_DEPTH})"
            ));
        }
        match ty {
            TypeRefIr::Bool => {
                if val.is_boolean() {
                    Ok(val.clone())
                } else {
                    Err(format!("{path}: expected bool"))
                }
            }
            TypeRefIr::I32 => {
                let v = val
                    .as_i64()
                    .ok_or_else(|| format!("{path}: expected i32 integer"))?;
                if !(i64::from(i32::MIN)..=i64::from(i32::MAX)).contains(&v) {
                    return Err(format!("{path}: i32 value {v} out of range"));
                }
                Ok(val.clone())
            }
            TypeRefIr::I64 => {
                if val.as_i64().is_some() {
                    Ok(val.clone())
                } else {
                    Err(format!("{path}: expected i64 integer"))
                }
            }
            TypeRefIr::U32 => {
                let v = val
                    .as_u64()
                    .ok_or_else(|| format!("{path}: expected u32 integer"))?;
                if v > u64::from(u32::MAX) {
                    return Err(format!("{path}: u32 value {v} out of range"));
                }
                Ok(val.clone())
            }
            TypeRefIr::U64 => {
                if val.as_u64().is_some() {
                    Ok(val.clone())
                } else {
                    Err(format!("{path}: expected u64 integer"))
                }
            }
            TypeRefIr::F32 => {
                let v = val
                    .as_f64()
                    .ok_or_else(|| format!("{path}: expected finite f32 number"))?;
                if !v.is_finite() || !(v as f32).is_finite() {
                    return Err(format!("{path}: f32 value must be finite"));
                }
                Ok(val.clone())
            }
            TypeRefIr::F64 => {
                let v = val
                    .as_f64()
                    .ok_or_else(|| format!("{path}: expected finite f64 number"))?;
                if !v.is_finite() {
                    return Err(format!("{path}: f64 value must be finite"));
                }
                Ok(val.clone())
            }
            TypeRefIr::String => {
                if val.is_string() {
                    Ok(val.clone())
                } else {
                    Err(format!("{path}: expected string"))
                }
            }
            TypeRefIr::Bytes => {
                let s = val
                    .as_str()
                    .ok_or_else(|| format!("{path}: expected base64 string"))?;
                if !is_valid_standard_base64(s) {
                    return Err(format!("{path}: invalid standard base64 string"));
                }
                Ok(val.clone())
            }
            TypeRefIr::JsonValue => {
                check_raw_json_depth(val, path, depth)?;
                Ok(val.clone())
            }
            TypeRefIr::BlobRef => validate_blob_ref(val, path),
            TypeRefIr::TensorRef => validate_tensor_ref(val, path),
            TypeRefIr::Enum { name } => {
                let e = self
                    .enums
                    .iter()
                    .find(|item| &item.name == name)
                    .ok_or_else(|| format!("{path}: unknown enum '{name}'"))?;
                let v = val
                    .as_i64()
                    .ok_or_else(|| format!("{path}: expected integer enum value for '{name}'"))?;
                if !e.members.iter().any(|m| i64::from(m.value) == v) {
                    return Err(format!(
                        "{path}: value {v} is not a valid member of '{name}'"
                    ));
                }
                Ok(val.clone())
            }
            TypeRefIr::Struct { name } => {
                let s = self
                    .structs
                    .iter()
                    .find(|item| &item.name == name)
                    .ok_or_else(|| format!("{path}: unknown struct '{name}'"))?;
                let obj = val
                    .as_object()
                    .ok_or_else(|| format!("{path}: expected JSON object for struct '{name}'"))?;
                self.validate_field_map(obj, &s.fields, path, depth + 1)
            }
            TypeRefIr::Union { name } => {
                let u = self
                    .unions
                    .iter()
                    .find(|item| &item.name == name)
                    .ok_or_else(|| format!("{path}: unknown union '{name}'"))?;
                let obj = val
                    .as_object()
                    .ok_or_else(|| format!("{path}: expected JSON object for union '{name}'"))?;
                let kind = obj
                    .get("kind")
                    .and_then(Value::as_str)
                    .ok_or_else(|| format!("{path}: union '{name}' requires string 'kind'"))?;
                let variant = u.variants.iter().find(|v| v.name == kind).ok_or_else(|| {
                    format!("{path}: unknown variant '{kind}' for union '{name}'")
                })?;
                let mut out = self.validate_field_map(obj, &variant.fields, path, depth + 1)?;
                if let Some(map) = out.as_object_mut() {
                    map.insert("kind".to_string(), Value::String(kind.to_string()));
                }
                Ok(out)
            }
            TypeRefIr::List { element } => {
                let arr = val
                    .as_array()
                    .ok_or_else(|| format!("{path}: expected JSON array"))?;
                let mut out = Vec::with_capacity(arr.len());
                for (idx, item) in arr.iter().enumerate() {
                    out.push(self.validate_value_depth(
                        element,
                        item,
                        &format!("{path}[{idx}]"),
                        depth + 1,
                    )?);
                }
                Ok(Value::Array(out))
            }
            TypeRefIr::Map { value } => {
                let obj = val
                    .as_object()
                    .ok_or_else(|| format!("{path}: expected JSON object map"))?;
                let mut out = Map::with_capacity(obj.len());
                for (k, entry) in obj {
                    out.insert(
                        k.clone(),
                        self.validate_value_depth(value, entry, &format!("{path}.{k}"), depth + 1)?,
                    );
                }
                Ok(Value::Object(out))
            }
            TypeRefIr::Option { inner } => {
                if val.is_null() {
                    Ok(Value::Null)
                } else {
                    self.validate_value_depth(inner, val, path, depth + 1)
                }
            }
        }
    }

    /// Validates and fills omitted defaults for a struct or union variant field object.
    ///
    /// Unlike top-level RPC `params`, explicit `null` on a non-`Option` field is always rejected
    /// even when the field declares a default value.
    fn validate_field_map(
        &self,
        obj: &Map<String, Value>,
        fields: &[FieldIr],
        path: &str,
        depth: usize,
    ) -> Result<Value, String> {
        let mut out = obj.clone();
        for field in fields {
            let fpath = format!("{path}.{}", field.name);
            match obj.get(&field.name) {
                None => {
                    if let Some(def) = &field.default {
                        out.insert(field.name.clone(), default_value_to_wire(def)?);
                    } else if matches!(field.ty, TypeRefIr::Option { .. }) {
                        out.insert(field.name.clone(), Value::Null);
                    } else {
                        return Err(format!("missing required field '{fpath}'"));
                    }
                }
                Some(raw) => {
                    let norm = self.validate_value_depth(&field.ty, raw, &fpath, depth)?;
                    out.insert(field.name.clone(), norm);
                }
            }
        }
        Ok(Value::Object(out))
    }
}

/// Ensures arbitrary `JsonValue` trees do not exceed [`MAX_WIRE_NESTING_DEPTH`].
fn check_raw_json_depth(val: &Value, path: &str, depth: usize) -> Result<(), String> {
    if depth > MAX_WIRE_NESTING_DEPTH {
        return Err(format!(
            "{path}: nesting depth exceeds maximum ({MAX_WIRE_NESTING_DEPTH})"
        ));
    }
    match val {
        Value::Array(items) => {
            for (idx, item) in items.iter().enumerate() {
                check_raw_json_depth(item, &format!("{path}[{idx}]"), depth + 1)?;
            }
        }
        Value::Object(map) => {
            for (k, entry) in map {
                check_raw_json_depth(entry, &format!("{path}.{k}"), depth + 1)?;
            }
        }
        _ => {}
    }
    Ok(())
}

/// Converts a schema [`DefaultValueIr`] literal into its canonical JSON wire representation.
fn default_value_to_wire(def: &DefaultValueIr) -> Result<Value, String> {
    match def {
        DefaultValueIr::Bool(b) => Ok(Value::Bool(*b)),
        DefaultValueIr::Int(v) => Ok(Value::Number(Number::from(*v))),
        DefaultValueIr::UInt(v) => Ok(Value::Number(Number::from(*v))),
        DefaultValueIr::Float(v) => Number::from_f64(*v)
            .map(Value::Number)
            .ok_or_else(|| "default float value must be finite".to_string()),
        DefaultValueIr::String(s) => Ok(Value::String(s.clone())),
        DefaultValueIr::None => Ok(Value::Null),
        DefaultValueIr::EmptyList => Ok(Value::Array(Vec::new())),
        DefaultValueIr::EnumVariant { int_value, .. } => {
            Ok(Value::Number(Number::from(*int_value)))
        }
    }
}

/// Validates a canonical `BlobRef` JSON descriptor, defaulting omitted `sessionOwned` to `false`.
fn validate_blob_ref(val: &Value, path: &str) -> Result<Value, String> {
    let obj = val
        .as_object()
        .ok_or_else(|| format!("{path}: expected JSON object for BlobRef"))?;
    let mut out = obj.clone();
    match obj.get("leaseId").and_then(Value::as_str) {
        Some(_) => {}
        None => return Err(format!("{path}.leaseId: expected string")),
    }
    match obj.get("mapKind").and_then(Value::as_str) {
        Some(s) if !s.is_empty() => {}
        _ => return Err(format!("{path}.mapKind: expected non-empty string")),
    }
    match obj.get("mapPath").and_then(Value::as_str) {
        Some(_) => {}
        None => return Err(format!("{path}.mapPath: expected string")),
    }
    if obj.get("offsetBytes").and_then(Value::as_u64).is_none() {
        return Err(format!("{path}.offsetBytes: expected unsigned integer"));
    }
    if obj.get("byteLength").and_then(Value::as_u64).is_none() {
        return Err(format!("{path}.byteLength: expected unsigned integer"));
    }
    if !obj.get("readOnly").is_some_and(Value::is_boolean) {
        return Err(format!("{path}.readOnly: expected bool"));
    }
    match obj.get("sessionOwned") {
        None => {
            out.insert("sessionOwned".to_string(), Value::Bool(false));
        }
        Some(v) if v.is_boolean() => {}
        Some(_) => return Err(format!("{path}.sessionOwned: expected bool")),
    }
    Ok(Value::Object(out))
}

/// Validates a canonical `TensorRef` JSON descriptor and ensures matching rank lengths.
fn validate_tensor_ref(val: &Value, path: &str) -> Result<Value, String> {
    let obj = val
        .as_object()
        .ok_or_else(|| format!("{path}: expected JSON object for TensorRef"))?;
    let mut out = obj.clone();
    let blob = obj
        .get("blob")
        .ok_or_else(|| format!("{path}.blob: missing required BlobRef"))?;
    out.insert(
        "blob".to_string(),
        validate_blob_ref(blob, &format!("{path}.blob"))?,
    );
    match obj.get("dtype").and_then(Value::as_str) {
        Some(d) if VALID_DTYPES.contains(&d) => {}
        _ => return Err(format!("{path}.dtype: unsupported tensor dtype")),
    }
    let shape = obj
        .get("shape")
        .and_then(Value::as_array)
        .ok_or_else(|| format!("{path}.shape: expected array of non-negative integers"))?;
    for (idx, item) in shape.iter().enumerate() {
        if !item.as_i64().is_some_and(|v| v >= 0) {
            return Err(format!(
                "{path}.shape[{idx}]: expected non-negative integer"
            ));
        }
    }
    let strides = obj
        .get("byteStrides")
        .and_then(Value::as_array)
        .ok_or_else(|| format!("{path}.byteStrides: expected array of non-negative integers"))?;
    for (idx, item) in strides.iter().enumerate() {
        if !item.as_i64().is_some_and(|v| v >= 0) {
            return Err(format!(
                "{path}.byteStrides[{idx}]: expected non-negative integer"
            ));
        }
    }
    if shape.len() != strides.len() {
        return Err(format!(
            "{path}: shape length ({}) must match byteStrides length ({})",
            shape.len(),
            strides.len()
        ));
    }
    Ok(Value::Object(out))
}

/// Decodes a single RFC 4648 standard Base64 ASCII character into its 6-bit value.
fn base64_sextet(b: u8) -> Option<u8> {
    match b {
        b'A'..=b'Z' => Some(b - b'A'),
        b'a'..=b'z' => Some(b - b'a' + 26),
        b'0'..=b'9' => Some(b - b'0' + 52),
        b'+' => Some(62),
        b'/' => Some(63),
        _ => None,
    }
}

/// Standard RFC 4648 Base64 alphabet.
const B64_ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/// Encodes raw bytes as RFC 4648 standard Base64 with `=` padding.
pub fn encode_standard_base64(input: &[u8]) -> String {
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4);
    for chunk in input.chunks(3) {
        let b0 = u32::from(chunk[0]);
        let b1 = if chunk.len() > 1 {
            u32::from(chunk[1])
        } else {
            0
        };
        let b2 = if chunk.len() > 2 {
            u32::from(chunk[2])
        } else {
            0
        };
        let triple = (b0 << 16) | (b1 << 8) | b2;
        out.push(B64_ALPHABET[((triple >> 18) & 0x3f) as usize] as char);
        out.push(B64_ALPHABET[((triple >> 12) & 0x3f) as usize] as char);
        if chunk.len() > 1 {
            out.push(B64_ALPHABET[((triple >> 6) & 0x3f) as usize] as char);
        } else {
            out.push('=');
        }
        if chunk.len() > 2 {
            out.push(B64_ALPHABET[(triple & 0x3f) as usize] as char);
        } else {
            out.push('=');
        }
    }
    out
}

/// Validates RFC 4648 standard Base64 syntax without allocating.
fn validate_standard_base64(bytes: &[u8]) -> Result<(), String> {
    if bytes.is_empty() {
        return Ok(());
    }
    if !bytes.len().is_multiple_of(4) {
        return Err("base64 length must be a multiple of 4".to_string());
    }
    let pad = if bytes.ends_with(b"==") {
        2
    } else if bytes.ends_with(b"=") {
        1
    } else {
        0
    };
    let body = &bytes[..bytes.len() - pad];
    for (idx, chunk) in bytes.as_chunks::<4>().0.iter().enumerate() {
        let is_last = idx + 1 == bytes.len() / 4;
        if base64_sextet(chunk[0]).is_none() || base64_sextet(chunk[1]).is_none() {
            return Err("invalid base64 character".to_string());
        }
        let pad2 = chunk[2] == b'=';
        let pad3 = chunk[3] == b'=';
        if (pad2 || pad3) && !is_last {
            return Err("unexpected base64 padding before end of input".to_string());
        }
        if pad2 && !pad3 {
            return Err("invalid base64 padding sequence".to_string());
        }
        if !pad2 && base64_sextet(chunk[2]).is_none() {
            return Err("invalid base64 character".to_string());
        }
        if !pad3 && base64_sextet(chunk[3]).is_none() {
            return Err("invalid base64 character".to_string());
        }
    }
    // RFC 4648 §3.5 requires unused bits immediately before '=' or '==' padding to be zero.
    if pad > 0 {
        let last = body
            .last()
            .copied()
            .and_then(base64_sextet)
            .ok_or_else(|| "invalid base64 padding sequence".to_string())?;
        let mask = if pad == 1 { 0b00_0011 } else { 0b00_1111 };
        if (last & mask) != 0 {
            return Err("non-zero base64 trailing padding bits (RFC 4648 §3.5)".to_string());
        }
    }
    Ok(())
}

/// Decodes RFC 4648 standard Base64 into raw bytes, enforcing length, padding position,
/// alphabet validity, and canonical zero trailing pad bits per §3.5.
///
/// # Errors
///
/// Returns a descriptive error string when the input violates RFC 4648.
pub fn decode_standard_base64(input: &str) -> Result<Vec<u8>, String> {
    let bytes = input.as_bytes();
    validate_standard_base64(bytes)?;
    if bytes.is_empty() {
        return Ok(Vec::new());
    }
    let mut out = Vec::with_capacity((bytes.len() / 4) * 3);
    for chunk in bytes.as_chunks::<4>().0 {
        let v0 = base64_sextet(chunk[0]).unwrap_or(0);
        let v1 = base64_sextet(chunk[1]).unwrap_or(0);
        let pad2 = chunk[2] == b'=';
        let pad3 = chunk[3] == b'=';
        let v2 = if pad2 {
            0
        } else {
            base64_sextet(chunk[2]).unwrap_or(0)
        };
        let v3 = if pad3 {
            0
        } else {
            base64_sextet(chunk[3]).unwrap_or(0)
        };
        let triple =
            (u32::from(v0) << 18) | (u32::from(v1) << 12) | (u32::from(v2) << 6) | u32::from(v3);
        out.push(((triple >> 16) & 0xff) as u8);
        if !pad2 {
            out.push(((triple >> 8) & 0xff) as u8);
        }
        if !pad3 {
            out.push((triple & 0xff) as u8);
        }
    }
    Ok(out)
}

/// Checks strict RFC 4648 standard Base64 syntax (length multiple of 4, canonical padding
/// with zeroed trailing pad bits per §3.5).
fn is_valid_standard_base64(s: &str) -> bool {
    validate_standard_base64(s.as_bytes()).is_ok()
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use crate::SchemaIr;

    /// Builds a representative schema covering structs, unions, defaults, bytes, blobs, and tensors.
    fn sample_ir() -> SchemaIr {
        let raw = json!({
            "schemaVersion": "0.1",
            "packageName": "fw",
            "envPrefix": "FW",
            "appFolder": "Fw",
            "enums": [
                {
                    "name": "Mode",
                    "members": [
                        { "name": "Fast", "value": 0 },
                        { "name": "Slow", "value": 1 }
                    ]
                }
            ],
            "structs": [
                {
                    "name": "Packet",
                    "fields": [
                        { "name": "label", "type": { "kind": "string" }, "default": { "kind": "string", "value": "pkt" } },
                        { "name": "payload", "type": { "kind": "bytes" } }
                    ]
                }
            ],
            "unions": [
                {
                    "name": "AppErr",
                    "variants": [
                        { "name": "Bad", "fields": [{ "name": "reason", "type": { "kind": "string" } }] }
                    ]
                }
            ],
            "methods": [
                {
                    "wireName": "m.opt",
                    "namespace": "m",
                    "name": "opt",
                    "kind": "command",
                    "params": [
                        { "name": "count", "type": { "kind": "i32" }, "default": { "kind": "int", "value": 7 } },
                        { "name": "note", "type": { "kind": "option", "inner": { "kind": "string" } } }
                    ],
                    "returnType": { "kind": "struct", "name": "Packet" },
                    "errorType": "AppErr"
                },
                {
                    "wireName": "m.dto",
                    "namespace": "m",
                    "name": "dto",
                    "kind": "query",
                    "params": [
                        { "name": "pkt", "type": { "kind": "struct", "name": "Packet" } }
                    ],
                    "returnType": { "kind": "bytes" }
                },
                {
                    "wireName": "m.tensor",
                    "namespace": "m",
                    "name": "tensor",
                    "kind": "command",
                    "params": [
                        { "name": "t", "type": { "kind": "tensor_ref" } }
                    ]
                }
            ],
            "events": [
                {
                    "topic": "m.ev",
                    "namespace": "m",
                    "name": "ev",
                    "payloadType": { "kind": "struct", "name": "Packet" }
                }
            ]
        });
        SchemaIr::from_json(&raw.to_string()).expect("valid sample IR")
    }

    /// Rejects non-object params, normalizes top-level null defaults, and rejects null struct fields.
    #[test]
    fn enforces_param_and_struct_nullability_rules() {
        let ir = sample_ir();
        let m_opt = ir.find_method("m.opt").expect("m.opt");
        assert!(ir
            .validate_and_normalize_params(m_opt, &json!([1, 2]))
            .is_err());

        let norm = ir
            .validate_and_normalize_params(m_opt, &json!({ "count": null }))
            .expect("top-level null fills default");
        assert_eq!(norm["count"], json!(7));
        assert!(norm["note"].is_null());

        let m_dto = ir.find_method("m.dto").expect("m.dto");
        assert!(ir
            .validate_and_normalize_params(m_dto, &json!({ "pkt": 123 }))
            .is_err());
        assert!(ir
            .validate_and_normalize_params(
                m_dto,
                &json!({ "pkt": { "label": null, "payload": "AA==" } })
            )
            .is_err());

        let dto_ok = ir
            .validate_and_normalize_params(m_dto, &json!({ "pkt": { "payload": "AA==" } }))
            .expect("omitted struct default fills");
        assert_eq!(dto_ok["pkt"]["label"], json!("pkt"));
    }

    /// Enforces strict Base64, BlobRef/TensorRef shape checks, result, error.data, and event checks.
    #[test]
    fn enforces_bytes_refs_results_errors_and_events() {
        let ir = sample_ir();
        let m_dto = ir.find_method("m.dto").expect("m.dto");
        assert!(ir
            .validate_and_normalize_params(m_dto, &json!({ "pkt": { "payload": "not!b64" } }))
            .is_err());
        assert!(ir
            .validate_and_normalize_result(m_dto, &json!("bad"))
            .is_err());
        assert!(ir
            .validate_and_normalize_result(m_dto, &json!("AQID"))
            .is_ok());

        let m_tensor = ir.find_method("m.tensor").expect("m.tensor");
        assert!(ir
            .validate_and_normalize_params(
                m_tensor,
                &json!({ "t": { "blob": null, "dtype": "f32", "shape": [1], "byteStrides": [4] } })
            )
            .is_err());
        assert!(ir
            .validate_and_normalize_params(
                m_tensor,
                &json!({
                    "t": {
                        "blob": { "leaseId": "l1", "mapKind": "file", "mapPath": "/tmp/a", "offsetBytes": 0, "byteLength": 4, "readOnly": false },
                        "dtype": "f99",
                        "shape": [1],
                        "byteStrides": [4]
                    }
                })
            )
            .is_err());
        let ok_t = ir
            .validate_and_normalize_params(
                m_tensor,
                &json!({
                    "t": {
                        "blob": { "leaseId": "l1", "mapKind": "file", "mapPath": "/tmp/a", "offsetBytes": 0, "byteLength": 4, "readOnly": false },
                        "dtype": "f32",
                        "shape": [1],
                        "byteStrides": [4]
                    }
                })
            )
            .expect("valid tensor ref");
        assert_eq!(ok_t["t"]["blob"]["sessionOwned"], json!(false));
        assert!(ir
            .validate_and_normalize_result(m_tensor, &json!(1))
            .is_err());

        let m_opt = ir.find_method("m.opt").expect("m.opt");
        assert!(ir
            .validate_and_normalize_error_data(m_opt, &json!({ "kind": "Unknown" }))
            .is_err());
        assert!(ir
            .validate_and_normalize_error_data(m_opt, &json!({ "kind": "Bad", "reason": "nope" }))
            .is_ok());
        assert!(ir
            .validate_and_normalize_event("m.ev", &json!({ "payload": "bad!" }))
            .is_err());
        let ev_ok = ir
            .validate_and_normalize_event("m.ev", &json!({ "payload": "AA==" }))
            .expect("valid event");
        assert_eq!(ev_ok["label"], json!("pkt"));
    }

    /// Rejects non-canonical RFC 4648 §3.5 Base64 pad bits while accepting canonical padding.
    #[test]
    fn enforces_canonical_base64_pad_bits() {
        let ir = sample_ir();
        let m_dto = ir.find_method("m.dto").expect("m.dto");
        // Canonical zero pad bits succeed.
        assert!(ir
            .validate_and_normalize_result(m_dto, &json!("AA=="))
            .is_ok());
        assert!(ir
            .validate_and_normalize_result(m_dto, &json!("AAA="))
            .is_ok());
        // Non-zero trailing pad bits must be rejected.
        assert!(ir
            .validate_and_normalize_result(m_dto, &json!("AB=="))
            .is_err());
        assert!(ir
            .validate_and_normalize_result(m_dto, &json!("AAB="))
            .is_err());
    }

    /// Rejects wire payloads nested deeper than `MAX_WIRE_NESTING_DEPTH`.
    #[test]
    fn enforces_max_wire_nesting_depth() {
        let ir = sample_ir();
        let mut deep = json!(0);
        for _ in 0..70 {
            deep = json!([deep]);
        }
        let err = ir
            .validate_and_normalize_value(&crate::TypeRefIr::JsonValue, &deep, "root")
            .expect_err("deep JsonValue must fail");
        assert!(err.contains("nesting depth"), "unexpected error: {err}");
    }
}
