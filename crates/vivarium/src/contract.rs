//! Native Rust contract builder, wire codecs, declarative DTO macros, and event-loop runner.
//!
//! Defines Vivarium RPC contracts directly in Rust without an external DSL file. Types declared
//! with [`crate::vivarium_enum!`], [`crate::vivarium_struct!`], and [`crate::vivarium_union!`] automatically register
//! normalized [`SchemaIr`] metadata and encode/decode JSON-RPC payloads (including Base64 `bytes`,
//! exact 64-bit integers, tagged unions, and field defaults).

use std::any::TypeId;
use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};
use std::marker::PhantomData;
use std::path::Path;
use std::sync::{Arc, Condvar, Mutex};
use std::thread;

use serde_json::{json, Value};
use vivarium_core::{rpc_code, BlobRef, CoreError, Host, HostConfig, HostEvent, TensorRef};
use vivarium_schema::{EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, SCHEMA_VERSION};

use crate::{export_python_sdk_from_json, CancelToken, RequestContext, RpcError};

/// Built-in type names reserved by `SchemaIr` and Python SDK generation.
const BUILTIN_NAMES: &[&str] = &[
    "bool",
    "i32",
    "i64",
    "u32",
    "u64",
    "f32",
    "f64",
    "string",
    "bytes",
    "JsonValue",
    "BlobRef",
    "TensorRef",
    "List",
    "Map",
    "Option",
];

/// Standard RFC 4648 Base64 alphabet used to encode raw `Vec<u8>` payloads on JSON wire.
const B64_ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/// Encodes raw bytes as standard Base64 with `=` padding.
pub fn encode_base64(input: &[u8]) -> String {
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

/// Maps a single Base64 ASCII character to its 6-bit value.
fn b64_val(b: u8) -> Result<u32, String> {
    match b {
        b'A'..=b'Z' => Ok(u32::from(b - b'A')),
        b'a'..=b'z' => Ok(u32::from(b - b'a') + 26),
        b'0'..=b'9' => Ok(u32::from(b - b'0') + 52),
        b'+' => Ok(62),
        b'/' => Ok(63),
        _ => Err(format!("invalid base64 character '{}'", b as char)),
    }
}

/// Decodes a standard padded Base64 string into raw bytes, rejecting malformed input.
///
/// # Errors
///
/// Returns an error string when length, padding, or characters violate RFC 4648.
pub fn decode_base64(input: &str) -> Result<Vec<u8>, String> {
    let bytes = input.as_bytes();
    if bytes.is_empty() {
        return Ok(Vec::new());
    }
    if !bytes.len().is_multiple_of(4) {
        return Err("base64 length must be a multiple of 4".to_string());
    }
    let mut out = Vec::with_capacity((bytes.len() / 4) * 3);
    for (idx, chunk) in bytes.as_chunks::<4>().0.iter().enumerate() {
        let is_last = idx + 1 == bytes.len() / 4;
        let v0 = b64_val(chunk[0])?;
        let v1 = b64_val(chunk[1])?;
        let pad2 = chunk[2] == b'=';
        let pad3 = chunk[3] == b'=';
        if (pad2 || pad3) && !is_last {
            return Err("unexpected base64 padding before end of input".to_string());
        }
        if pad2 && !pad3 {
            return Err("invalid base64 padding sequence".to_string());
        }
        let v2 = if pad2 { 0 } else { b64_val(chunk[2])? };
        let v3 = if pad3 { 0 } else { b64_val(chunk[3])? };
        let triple = (v0 << 18) | (v1 << 12) | (v2 << 6) | v3;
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

/// Converts a `snake_case` package name into uppercase `ENV_PREFIX` format.
fn default_env_prefix(package_name: &str) -> String {
    package_name.to_ascii_uppercase()
}

/// Converts a `snake_case` package name into `PascalCase` for session discovery folders.
fn default_app_folder(package_name: &str) -> String {
    let mut out = String::new();
    for seg in package_name.split(['_', '-', '.']) {
        let mut chars = seg.chars();
        if let Some(first) = chars.next() {
            out.push(first.to_ascii_uppercase());
            out.push_str(chars.as_str());
        }
    }
    if out.is_empty() {
        package_name.to_string()
    } else {
        out
    }
}

/// Validates and splits a wire RPC or event name into `(namespace, local_name)`.
fn split_wire_name(wire_name: &str) -> Result<(String, String), String> {
    if wire_name.is_empty() || wire_name.starts_with("rpc.") || wire_name.starts_with("$/") {
        return Err(format!("invalid or reserved wire name '{wire_name}'"));
    }
    let parts: Vec<&str> = wire_name.split('.').collect();
    match parts.as_slice() {
        [name] => Ok((String::new(), (*name).to_string())),
        [ns, name] if !ns.is_empty() && !name.is_empty() => {
            Ok(((*ns).to_string(), (*name).to_string()))
        }
        _ => Err(format!(
            "wire name '{wire_name}' must be 'name' or 'namespace.name'"
        )),
    }
}

/// Deduplicated registry collecting enum, struct, and union IR entries for a [`Contract`].
pub struct SchemaRegistry {
    /// Registered enum descriptors in declaration order.
    enums: Vec<EnumIr>,
    /// Registered struct descriptors in declaration order.
    structs: Vec<StructIr>,
    /// Registered union descriptors in declaration order.
    unions: Vec<UnionIr>,
    /// Maps claimed IR type names to their Rust [`TypeId`] to catch cross-module collisions.
    claimed: HashMap<String, TypeId>,
}

impl SchemaRegistry {
    /// Creates an empty schema registry.
    fn new() -> Self {
        Self {
            enums: Vec::new(),
            structs: Vec::new(),
            unions: Vec::new(),
            claimed: HashMap::new(),
        }
    }

    /// Claims `name` for type `T`, returning `true` on first registration or `false` if already registered.
    ///
    /// # Panics
    ///
    /// Panics if `name` collides with a built-in type or a distinct Rust type already claimed `name`.
    pub fn claim<T: 'static>(&mut self, name: &str) -> bool {
        if BUILTIN_NAMES.contains(&name) {
            panic!("IR type name '{name}' collides with a Vivarium built-in type");
        }
        let tid = TypeId::of::<T>();
        if let Some(prev) = self.claimed.get(name) {
            if *prev != tid {
                panic!("duplicate Vivarium IR type name '{name}' claimed by distinct Rust types");
            }
            return false;
        }
        self.claimed.insert(name.to_string(), tid);
        true
    }

    /// Appends a registered [`EnumIr`] definition.
    pub fn push_enum(&mut self, item: EnumIr) {
        self.enums.push(item);
    }

    /// Appends a registered [`StructIr`] definition.
    pub fn push_struct(&mut self, item: StructIr) {
        self.structs.push(item);
    }

    /// Appends a registered [`UnionIr`] definition.
    pub fn push_union(&mut self, item: UnionIr) {
        self.unions.push(item);
    }
}

/// Trait implemented by types that map onto Vivarium `SchemaIr` and JSON wire values.
pub trait VivariumType: Sized + Send + Sync + 'static {
    /// Registers this type and any nested named DTOs in `reg`.
    fn register(reg: &mut SchemaRegistry);

    /// Returns the normalized [`TypeRefIr`] describing this type.
    fn type_ir() -> TypeRefIr;

    /// Encodes `self` into its JSON-RPC wire representation.
    fn to_wire(&self) -> Value;

    /// Decodes a JSON-RPC wire value strictly into `Self`.
    ///
    /// # Errors
    ///
    /// Returns a descriptive message mapped to JSON-RPC `InvalidParams` (`-32602`).
    fn from_wire(value: &Value) -> Result<Self, String>;

    /// Converts `self` into a normalized [`DefaultValueIr`] literal when supported.
    ///
    /// # Errors
    ///
    /// Returns a message if this type or value cannot serve as a `SchemaIr` default.
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        Err("default value is not supported for this type".to_string())
    }

    /// Returns the value to use when a struct or variant field key is omitted on the wire.
    fn absent_value() -> Option<Self> {
        None
    }

    /// Returns `true` when this type is `Option<T>` (used to forbid nested `Option<Option<T>>`).
    const IS_OPTION: bool = false;
}

/// Marker trait distinguishing `Vec<u8>` (Base64 `bytes`) from `Vec<T>` (JSON arrays).
pub trait VivariumVecElement: Sized + Send + Sync + 'static {
    /// Registers the enclosing `Vec<Self>` element type metadata in `reg`.
    fn register_vec(reg: &mut SchemaRegistry);
    /// Returns the normalized [`TypeRefIr`] for `Vec<Self>`.
    fn vec_type_ir() -> TypeRefIr;
    /// Encodes a `Vec<Self>` into JSON.
    fn vec_to_wire(items: &[Self]) -> Value;
    /// Decodes a JSON value into `Vec<Self>`.
    ///
    /// # Errors
    ///
    /// Returns a message on type mismatch or malformed Base64/elements.
    fn vec_from_wire(value: &Value) -> Result<Vec<Self>, String>;
    /// Converts a default `Vec<Self>` to [`DefaultValueIr::EmptyList`] when empty.
    ///
    /// # Errors
    ///
    /// Returns an error if the default slice is non-empty or `Self` is `u8` (`bytes`).
    fn vec_default_ir(items: &[Self]) -> Result<DefaultValueIr, String>;
}

/// Marker trait for types permitted as elements inside a `List<T>` (`Vec<T>`).
pub trait VivariumListElement: VivariumType {}

/// Trait implemented by Rust types returned from contract handlers (including `()`).
pub trait VivariumOutput: Sized + 'static {
    /// Registers the output type in `reg`.
    fn register_output(reg: &mut SchemaRegistry);
    /// Returns the optional [`TypeRefIr`] (`None` for `()`).
    fn output_type_ir() -> Option<TypeRefIr>;
    /// Encodes the return value into JSON (`Value::Null` for `()`).
    fn encode_output(&self) -> Value;
}

/// Trait implemented by error types returned from `Result<T, E>` handlers.
pub trait VivariumError: Sized + 'static {
    /// Registers the error DTO type if applicable and returns its IR name (`None` for [`RpcError`]).
    fn register_error(reg: &mut SchemaRegistry) -> Option<String>;
    /// Converts the error value into a JSON-RPC [`RpcError`].
    fn into_rpc_error(self) -> RpcError;
}

/// Trait implemented by full handler return types (`T`, `()`, or `Result<T, E>`).
pub trait VivariumReturn: Sized + 'static {
    /// Registers return and error types in `reg` and returns `(return_type, error_type)`.
    fn register_return(reg: &mut SchemaRegistry) -> (Option<TypeRefIr>, Option<String>);
    /// Encodes `self` into either JSON result bytes or an [`RpcError`].
    fn into_rpc_result(self) -> Result<Vec<u8>, RpcError>;
}

impl VivariumError for RpcError {
    fn register_error(_reg: &mut SchemaRegistry) -> Option<String> {
        None
    }

    fn into_rpc_error(self) -> RpcError {
        self
    }
}

impl VivariumOutput for () {
    fn register_output(_reg: &mut SchemaRegistry) {}

    fn output_type_ir() -> Option<TypeRefIr> {
        None
    }

    fn encode_output(&self) -> Value {
        Value::Null
    }
}

impl<T: VivariumOutput> VivariumReturn for T {
    fn register_return(reg: &mut SchemaRegistry) -> (Option<TypeRefIr>, Option<String>) {
        T::register_output(reg);
        (T::output_type_ir(), None)
    }

    fn into_rpc_result(self) -> Result<Vec<u8>, RpcError> {
        serde_json::to_vec(&self.encode_output())
            .map_err(|e| RpcError::internal(format!("failed to serialize RPC result: {e}")))
    }
}

impl<T: VivariumOutput, E: VivariumError> VivariumReturn for Result<T, E> {
    fn register_return(reg: &mut SchemaRegistry) -> (Option<TypeRefIr>, Option<String>) {
        T::register_output(reg);
        let err_name = E::register_error(reg);
        (T::output_type_ir(), err_name)
    }

    fn into_rpc_result(self) -> Result<Vec<u8>, RpcError> {
        match self {
            Ok(val) => serde_json::to_vec(&val.encode_output())
                .map_err(|e| RpcError::internal(format!("failed to serialize RPC result: {e}"))),
            Err(err) => Err(err.into_rpc_error()),
        }
    }
}

/// Implements [`VivariumListElement`] and [`VivariumOutput`] for a type implementing [`VivariumType`].
macro_rules! impl_scalar_markers {
    ($($ty:ty),* $(,)?) => {
        $(
            impl VivariumListElement for $ty {}
            impl VivariumOutput for $ty {
                fn register_output(reg: &mut SchemaRegistry) {
                    <Self as VivariumType>::register(reg);
                }
                fn output_type_ir() -> Option<TypeRefIr> {
                    Some(<Self as VivariumType>::type_ir())
                }
                fn encode_output(&self) -> Value {
                    <Self as VivariumType>::to_wire(self)
                }
            }
        )*
    };
}

impl_scalar_markers!(bool, i32, i64, u32, u64, f32, f64, String, Value, BlobRef, TensorRef);

impl VivariumType for bool {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::Bool
    }
    fn to_wire(&self) -> Value {
        Value::Bool(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        value
            .as_bool()
            .ok_or_else(|| "expected JSON boolean".to_string())
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        Ok(DefaultValueIr::Bool(*self))
    }
}

impl VivariumType for i32 {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::I32
    }
    fn to_wire(&self) -> Value {
        json!(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        let raw = value
            .as_i64()
            .ok_or_else(|| "expected JSON integer for i32".to_string())?;
        i32::try_from(raw).map_err(|_| format!("i32 out of range: {raw}"))
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        Ok(DefaultValueIr::Int(i64::from(*self)))
    }
}

impl VivariumType for i64 {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::I64
    }
    fn to_wire(&self) -> Value {
        json!(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        value
            .as_i64()
            .ok_or_else(|| "expected exact JSON integer for i64".to_string())
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        Ok(DefaultValueIr::Int(*self))
    }
}

impl VivariumType for u32 {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::U32
    }
    fn to_wire(&self) -> Value {
        json!(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        let raw = value
            .as_u64()
            .ok_or_else(|| "expected non-negative JSON integer for u32".to_string())?;
        u32::try_from(raw).map_err(|_| format!("u32 out of range: {raw}"))
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        Ok(DefaultValueIr::Int(i64::from(*self)))
    }
}

impl VivariumType for u64 {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::U64
    }
    fn to_wire(&self) -> Value {
        json!(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        value
            .as_u64()
            .ok_or_else(|| "expected non-negative JSON integer for u64".to_string())
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        if *self <= i64::MAX as u64 {
            Ok(DefaultValueIr::Int(*self as i64))
        } else {
            Ok(DefaultValueIr::UInt(*self))
        }
    }
}

impl VivariumType for f32 {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::F32
    }
    fn to_wire(&self) -> Value {
        json!(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        let raw = value
            .as_f64()
            .ok_or_else(|| "expected JSON number for f32".to_string())?;
        if !raw.is_finite() {
            return Err("f32 value must be finite".to_string());
        }
        Ok(raw as f32)
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        if !self.is_finite() {
            return Err("floating-point default value must be finite".to_string());
        }
        Ok(DefaultValueIr::Float(f64::from(*self)))
    }
}

impl VivariumType for f64 {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::F64
    }
    fn to_wire(&self) -> Value {
        json!(*self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        let raw = value
            .as_f64()
            .ok_or_else(|| "expected JSON number for f64".to_string())?;
        if !raw.is_finite() {
            return Err("f64 value must be finite".to_string());
        }
        Ok(raw)
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        if !self.is_finite() {
            return Err("floating-point default value must be finite".to_string());
        }
        Ok(DefaultValueIr::Float(*self))
    }
}

impl VivariumType for String {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::String
    }
    fn to_wire(&self) -> Value {
        Value::String(self.clone())
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        value
            .as_str()
            .map(ToOwned::to_owned)
            .ok_or_else(|| "expected JSON string".to_string())
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        Ok(DefaultValueIr::String(self.clone()))
    }
}

impl VivariumType for Value {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::JsonValue
    }
    fn to_wire(&self) -> Value {
        self.clone()
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        Ok(value.clone())
    }
}

impl VivariumType for BlobRef {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::BlobRef
    }
    fn to_wire(&self) -> Value {
        serde_json::to_value(self).expect("BlobRef serialization is infallible")
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        serde_json::from_value(value.clone()).map_err(|e| format!("invalid BlobRef: {e}"))
    }
}

impl VivariumType for TensorRef {
    fn register(_reg: &mut SchemaRegistry) {}
    fn type_ir() -> TypeRefIr {
        TypeRefIr::TensorRef
    }
    fn to_wire(&self) -> Value {
        serde_json::to_value(self).expect("TensorRef serialization is infallible")
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        serde_json::from_value(value.clone()).map_err(|e| format!("invalid TensorRef: {e}"))
    }
}

impl VivariumVecElement for u8 {
    fn register_vec(_reg: &mut SchemaRegistry) {}
    fn vec_type_ir() -> TypeRefIr {
        TypeRefIr::Bytes
    }
    fn vec_to_wire(items: &[Self]) -> Value {
        Value::String(encode_base64(items))
    }
    fn vec_from_wire(value: &Value) -> Result<Vec<Self>, String> {
        let s = value
            .as_str()
            .ok_or_else(|| "expected Base64 JSON string for bytes".to_string())?;
        decode_base64(s)
    }
    fn vec_default_ir(_items: &[Self]) -> Result<DefaultValueIr, String> {
        Err("SchemaIr does not support default values for bytes".to_string())
    }
}

impl<T: VivariumListElement> VivariumVecElement for T {
    fn register_vec(reg: &mut SchemaRegistry) {
        T::register(reg);
    }
    fn vec_type_ir() -> TypeRefIr {
        TypeRefIr::List {
            element: Box::new(T::type_ir()),
        }
    }
    fn vec_to_wire(items: &[Self]) -> Value {
        Value::Array(items.iter().map(VivariumType::to_wire).collect())
    }
    fn vec_from_wire(value: &Value) -> Result<Vec<Self>, String> {
        let arr = value
            .as_array()
            .ok_or_else(|| "expected JSON array".to_string())?;
        arr.iter().map(T::from_wire).collect()
    }
    fn vec_default_ir(items: &[Self]) -> Result<DefaultValueIr, String> {
        if items.is_empty() {
            Ok(DefaultValueIr::EmptyList)
        } else {
            Err("SchemaIr only supports empty list defaults".to_string())
        }
    }
}

impl<E: VivariumVecElement> VivariumType for Vec<E> {
    fn register(reg: &mut SchemaRegistry) {
        E::register_vec(reg);
    }
    fn type_ir() -> TypeRefIr {
        E::vec_type_ir()
    }
    fn to_wire(&self) -> Value {
        E::vec_to_wire(self)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        E::vec_from_wire(value)
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        E::vec_default_ir(self)
    }
}

impl<E: VivariumVecElement> VivariumListElement for Vec<E> {}

impl<E: VivariumVecElement> VivariumOutput for Vec<E> {
    fn register_output(reg: &mut SchemaRegistry) {
        <Self as VivariumType>::register(reg);
    }
    fn output_type_ir() -> Option<TypeRefIr> {
        Some(<Self as VivariumType>::type_ir())
    }
    fn encode_output(&self) -> Value {
        <Self as VivariumType>::to_wire(self)
    }
}

impl<V: VivariumType> VivariumType for BTreeMap<String, V> {
    fn register(reg: &mut SchemaRegistry) {
        V::register(reg);
    }
    fn type_ir() -> TypeRefIr {
        TypeRefIr::Map {
            value: Box::new(V::type_ir()),
        }
    }
    fn to_wire(&self) -> Value {
        let mut obj = serde_json::Map::with_capacity(self.len());
        for (k, v) in self {
            obj.insert(k.clone(), v.to_wire());
        }
        Value::Object(obj)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        let obj = value
            .as_object()
            .ok_or_else(|| "expected JSON object for map".to_string())?;
        let mut out = BTreeMap::new();
        for (k, v) in obj {
            out.insert(k.clone(), V::from_wire(v)?);
        }
        Ok(out)
    }
}

impl<V: VivariumType> VivariumListElement for BTreeMap<String, V> {}

impl<V: VivariumType> VivariumOutput for BTreeMap<String, V> {
    fn register_output(reg: &mut SchemaRegistry) {
        <Self as VivariumType>::register(reg);
    }
    fn output_type_ir() -> Option<TypeRefIr> {
        Some(<Self as VivariumType>::type_ir())
    }
    fn encode_output(&self) -> Value {
        <Self as VivariumType>::to_wire(self)
    }
}

impl<V: VivariumType> VivariumType for HashMap<String, V> {
    fn register(reg: &mut SchemaRegistry) {
        V::register(reg);
    }
    fn type_ir() -> TypeRefIr {
        TypeRefIr::Map {
            value: Box::new(V::type_ir()),
        }
    }
    fn to_wire(&self) -> Value {
        let mut obj = serde_json::Map::with_capacity(self.len());
        for (k, v) in self {
            obj.insert(k.clone(), v.to_wire());
        }
        Value::Object(obj)
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        let obj = value
            .as_object()
            .ok_or_else(|| "expected JSON object for map".to_string())?;
        let mut out = HashMap::with_capacity(obj.len());
        for (k, v) in obj {
            out.insert(k.clone(), V::from_wire(v)?);
        }
        Ok(out)
    }
}

impl<V: VivariumType> VivariumListElement for HashMap<String, V> {}

impl<V: VivariumType> VivariumOutput for HashMap<String, V> {
    fn register_output(reg: &mut SchemaRegistry) {
        <Self as VivariumType>::register(reg);
    }
    fn output_type_ir() -> Option<TypeRefIr> {
        Some(<Self as VivariumType>::type_ir())
    }
    fn encode_output(&self) -> Value {
        <Self as VivariumType>::to_wire(self)
    }
}

impl<T: VivariumType> VivariumType for Option<T> {
    const IS_OPTION: bool = true;

    fn register(reg: &mut SchemaRegistry) {
        assert!(
            !T::IS_OPTION,
            "nested Option<Option<T>> is not supported in Vivarium SchemaIr"
        );
        T::register(reg);
    }
    fn type_ir() -> TypeRefIr {
        TypeRefIr::Option {
            inner: Box::new(T::type_ir()),
        }
    }
    fn to_wire(&self) -> Value {
        match self {
            Some(inner) => inner.to_wire(),
            None => Value::Null,
        }
    }
    fn from_wire(value: &Value) -> Result<Self, String> {
        if value.is_null() {
            Ok(None)
        } else {
            T::from_wire(value).map(Some)
        }
    }
    fn to_default_ir(&self) -> Result<DefaultValueIr, String> {
        match self {
            None => Ok(DefaultValueIr::None),
            Some(inner) => inner.to_default_ir(),
        }
    }
    fn absent_value() -> Option<Self> {
        Some(None)
    }
}

impl<T: VivariumType> VivariumListElement for Option<T> {}

impl<T: VivariumType> VivariumOutput for Option<T> {
    fn register_output(reg: &mut SchemaRegistry) {
        <Self as VivariumType>::register(reg);
    }
    fn output_type_ir() -> Option<TypeRefIr> {
        Some(<Self as VivariumType>::type_ir())
    }
    fn encode_output(&self) -> Value {
        <Self as VivariumType>::to_wire(self)
    }
}

/// Decodes a required or defaulted field from a JSON object `map`.
///
/// # Errors
///
/// Returns an error string when a required key is missing or decoding fails.
#[doc(hidden)]
pub fn decode_object_field<T: VivariumType>(
    map: &serde_json::Map<String, Value>,
    name: &str,
    default_fn: Option<fn() -> T>,
) -> Result<T, String> {
    match map.get(name) {
        Some(raw) => T::from_wire(raw).map_err(|e| format!("field '{name}': {e}")),
        None => {
            if let Some(f) = default_fn {
                Ok(f())
            } else if let Some(v) = T::absent_value() {
                Ok(v)
            } else {
                Err(format!("missing required field '{name}'"))
            }
        }
    }
}

/// Builds a [`FieldIr`] entry for a macro-declared struct or union variant field.
#[doc(hidden)]
pub fn build_field_ir<T: VivariumType>(
    reg: &mut SchemaRegistry,
    name: &str,
    default_fn: Option<fn() -> T>,
    forbid_kind: bool,
) -> FieldIr {
    if forbid_kind && name == "kind" {
        panic!("union variant field cannot be named 'kind'");
    }
    T::register(reg);
    let default = default_fn.map(|f| {
        let val = f();
        val.to_default_ir()
            .unwrap_or_else(|e| panic!("invalid default for field '{name}': {e}"))
    });
    FieldIr {
        name: name.to_string(),
        ty: T::type_ir(),
        default,
        summary: None,
    }
}

/// Declares a `#[repr(i32)]` enum implementing [`VivariumType`] and [`VivariumOutput`].
#[macro_export]
macro_rules! vivarium_enum {
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $(
                $(#[$vmeta:meta])*
                $variant:ident = $val:expr
            ),* $(,)?
        }
    ) => {
        $(#[$meta])*
        #[repr(i32)]
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
        $vis enum $name {
            $(
                $(#[$vmeta])*
                $variant = $val,
            )*
        }

        impl $crate::contract::VivariumType for $name {
            fn register(reg: &mut $crate::contract::SchemaRegistry) {
                if !reg.claim::<Self>(stringify!($name)) {
                    return;
                }
                let members = vec![
                    $(
                        $crate::contract::EnumMemberIr {
                            name: stringify!($variant).to_string(),
                            value: $val,
                            summary: None,
                        },
                    )*
                ];
                reg.push_enum($crate::contract::EnumIr {
                    name: stringify!($name).to_string(),
                    summary: None,
                    members,
                });
            }

            fn type_ir() -> $crate::contract::TypeRefIr {
                $crate::contract::TypeRefIr::Enum {
                    name: stringify!($name).to_string(),
                }
            }

            fn to_wire(&self) -> serde_json::Value {
                serde_json::json!(*self as i32)
            }

            fn from_wire(value: &serde_json::Value) -> Result<Self, String> {
                let raw = value
                    .as_i64()
                    .ok_or_else(|| format!("expected integer discriminant for {}", stringify!($name)))?;
                let disc = i32::try_from(raw)
                    .map_err(|_| format!("{} discriminant out of range: {raw}", stringify!($name)))?;
                match disc {
                    $(
                        $val => Ok(Self::$variant),
                    )*
                    _ => Err(format!("unknown {} discriminant: {disc}", stringify!($name))),
                }
            }

            fn to_default_ir(&self) -> Result<$crate::contract::DefaultValueIr, String> {
                let member = match self {
                    $(
                        Self::$variant => stringify!($variant),
                    )*
                };
                Ok($crate::contract::DefaultValueIr::EnumVariant {
                    enum_name: stringify!($name).to_string(),
                    member: member.to_string(),
                    int_value: *self as i32,
                })
            }
        }

        impl $crate::contract::VivariumListElement for $name {}

        impl $crate::contract::VivariumOutput for $name {
            fn register_output(reg: &mut $crate::contract::SchemaRegistry) {
                <Self as $crate::contract::VivariumType>::register(reg);
            }
            fn output_type_ir() -> Option<$crate::contract::TypeRefIr> {
                Some(<Self as $crate::contract::VivariumType>::type_ir())
            }
            fn encode_output(&self) -> serde_json::Value {
                <Self as $crate::contract::VivariumType>::to_wire(self)
            }
        }
    };
}

/// Declares a DTO struct with optional field defaults implementing [`VivariumType`], [`VivariumOutput`], and [`VivariumError`].
#[macro_export]
macro_rules! vivarium_struct {
    (
        $(#[$meta:meta])*
        $vis:vis struct $name:ident {
            $($body:tt)*
        }
    ) => {
        $crate::vivarium_struct!(@parse [$(#[$meta])*] $vis $name [] $($body)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*]) => {
        $crate::vivarium_struct!(@emit [$($meta)*] $vis $name $($acc)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty = $fdef:expr , $($rest:tt)*) => {
        $crate::vivarium_struct!(@parse [$($meta)*] $vis $name [$($acc)* ([$(#[$fmeta])*] $fvis $field : $fty = ($fdef))] $($rest)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty = $fdef:expr) => {
        $crate::vivarium_struct!(@emit [$($meta)*] $vis $name $($acc)* ([$(#[$fmeta])*] $fvis $field : $fty = ($fdef)));
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty , $($rest:tt)*) => {
        $crate::vivarium_struct!(@parse [$($meta)*] $vis $name [$($acc)* ([$(#[$fmeta])*] $fvis $field : $fty)] $($rest)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty) => {
        $crate::vivarium_struct!(@emit [$($meta)*] $vis $name $($acc)* ([$(#[$fmeta])*] $fvis $field : $fty));
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), Some(|| $fdef), false)
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), None, false)
    };
    (@field_dec $map:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), Some(|| $fdef))?
    };
    (@field_dec $map:expr, $field:ident : $fty:ty) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), None)?
    };
    (@emit [$($meta:tt)*] $vis:vis $name:ident $( ( [$(#[$fmeta:meta])*] $fvis:vis $field:ident : $fty:ty $(= ($fdef:expr))? ) )*) => {
        $($meta)*
        #[derive(Debug, Clone, PartialEq)]
        $vis struct $name {
            $(
                $(#[$fmeta])*
                $fvis $field: $fty,
            )*
        }

        impl $crate::contract::VivariumType for $name {
            fn register(reg: &mut $crate::contract::SchemaRegistry) {
                if !reg.claim::<Self>(stringify!($name)) {
                    return;
                }
                let fields = vec![
                    $(
                        $crate::vivarium_struct!(@field_ir reg, $field : $fty $(= ($fdef))?),
                    )*
                ];
                reg.push_struct($crate::contract::StructIr {
                    name: stringify!($name).to_string(),
                    summary: None,
                    fields,
                });
            }

            fn type_ir() -> $crate::contract::TypeRefIr {
                $crate::contract::TypeRefIr::Struct {
                    name: stringify!($name).to_string(),
                }
            }

            fn to_wire(&self) -> serde_json::Value {
                let mut map = serde_json::Map::new();
                $(
                    map.insert(
                        stringify!($field).to_string(),
                        $crate::contract::VivariumType::to_wire(&self.$field),
                    );
                )*
                serde_json::Value::Object(map)
            }

            fn from_wire(value: &serde_json::Value) -> Result<Self, String> {
                let map = value
                    .as_object()
                    .ok_or_else(|| format!("expected JSON object for struct {}", stringify!($name)))?;
                Ok(Self {
                    $(
                        $field: $crate::vivarium_struct!(@field_dec map, $field : $fty $(= ($fdef))?),
                    )*
                })
            }
        }

        impl $crate::contract::VivariumListElement for $name {}

        impl $crate::contract::VivariumOutput for $name {
            fn register_output(reg: &mut $crate::contract::SchemaRegistry) {
                <Self as $crate::contract::VivariumType>::register(reg);
            }
            fn output_type_ir() -> Option<$crate::contract::TypeRefIr> {
                Some(<Self as $crate::contract::VivariumType>::type_ir())
            }
            fn encode_output(&self) -> serde_json::Value {
                <Self as $crate::contract::VivariumType>::to_wire(self)
            }
        }

        impl $crate::contract::VivariumError for $name {
            fn register_error(reg: &mut $crate::contract::SchemaRegistry) -> Option<String> {
                <Self as $crate::contract::VivariumType>::register(reg);
                Some(stringify!($name).to_string())
            }
            fn into_rpc_error(self) -> $crate::RpcError {
                $crate::RpcError::domain(
                    "domain error",
                    &<Self as $crate::contract::VivariumType>::to_wire(&self),
                )
            }
        }
    };
}

/// Declares a tagged discriminated union (`{"kind":"Variant",...}`) implementing [`VivariumType`], [`VivariumOutput`], and [`VivariumError`].
#[macro_export]
macro_rules! vivarium_union {
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $($body:tt)*
        }
    ) => {
        $crate::vivarium_union!(@parse_vars [$(#[$meta])*] $vis $name [] $($body)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*]) => {
        $crate::vivarium_union!(@emit [$($meta)*] $vis $name $($acc)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident { $($fields:tt)* } , $($rest:tt)*) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$(#[$vmeta])*] $variant [] [$($rest)*] $($fields)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident { $($fields:tt)* }) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$(#[$vmeta])*] $variant [] [] $($fields)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident , $($rest:tt)*) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (unit [$(#[$vmeta])*] $variant)] $($rest)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident) => {
        $crate::vivarium_union!(@emit [$($meta)*] $vis $name $($acc)* (unit [$(#[$vmeta])*] $variant));
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*]) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (struct [$($vmeta)*] $variant [$($facc)*])] $($rest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty = $fdef:expr , $($frest:tt)*) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty = ($fdef))] [$($rest)*] $($frest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty = $fdef:expr) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (struct [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty = ($fdef))])] $($rest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty , $($frest:tt)*) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty)] [$($rest)*] $($frest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (struct [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty)])] $($rest)*);
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), Some(|| $fdef), true)
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), None, true)
    };
    (@field_dec $map:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), Some(|| $fdef))?
    };
    (@field_dec $map:expr, $field:ident : $fty:ty) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), None)?
    };
    (@var_ir $reg:expr, unit $variant:ident) => {
        $crate::contract::UnionVariantIr {
            name: stringify!($variant).to_string(),
            summary: None,
            fields: Vec::new(),
        }
    };
    (@var_ir $reg:expr, struct $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) => {
        $crate::contract::UnionVariantIr {
            name: stringify!($variant).to_string(),
            summary: None,
            fields: vec![
                $(
                    $crate::vivarium_union!(@field_ir $reg, $field : $fty $(= ($fdef))?),
                )*
            ],
        }
    };
    (@build_enc $self:expr, [$($arms:tt)*]) => {
        match $self {
            $($arms)*
        }
    };
    (@build_enc $self:expr, [$($arms:tt)*] (unit $variant:ident) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enc $self, [
            $($arms)*
            Self::$variant => {
                let mut map = serde_json::Map::new();
                map.insert("kind".to_string(), serde_json::Value::String(stringify!($variant).to_string()));
                serde_json::Value::Object(map)
            }
        ] $($rest)*)
    };
    (@build_enc $self:expr, [$($arms:tt)*] (struct $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enc $self, [
            $($arms)*
            Self::$variant { $($field),* } => {
                let mut map = serde_json::Map::new();
                map.insert("kind".to_string(), serde_json::Value::String(stringify!($variant).to_string()));
                $(
                    map.insert(
                        stringify!($field).to_string(),
                        $crate::contract::VivariumType::to_wire($field),
                    );
                )*
                serde_json::Value::Object(map)
            }
        ] $($rest)*)
    };
    (@var_dec $map:expr, unit $variant:ident) => {
        Ok(Self::$variant)
    };
    (@var_dec $map:expr, struct $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) => {
        Ok(Self::$variant {
            $(
                $field: $crate::vivarium_union!(@field_dec $map, $field : $fty $(= ($fdef))?),
            )*
        })
    };
    (@emit [$($meta:tt)*] $vis:vis $name:ident $($vars:tt)*) => {
        $crate::vivarium_union!(@build_enum [$($meta)*] $vis $name [] [$($vars)*] $($vars)*);
    };
    (@build_enum [$($meta:tt)*] $vis:vis $name:ident [$($enum_body:tt)*] [$($all_vars:tt)*]) => {
        $($meta)*
        #[derive(Debug, Clone, PartialEq)]
        $vis enum $name {
            $($enum_body)*
        }
        $crate::vivarium_union!(@emit_impls $name $($all_vars)*);
    };
    (@build_enum [$($meta:tt)*] $vis:vis $name:ident [$($enum_body:tt)*] [$($all_vars:tt)*] (unit [$(#[$vmeta:meta])*] $variant:ident) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enum [$($meta)*] $vis $name [$($enum_body)* $(#[$vmeta])* $variant,] [$($all_vars)*] $($rest)*);
    };
    (@build_enum [$($meta:tt)*] $vis:vis $name:ident [$($enum_body:tt)*] [$($all_vars:tt)*] (struct [$(#[$vmeta:meta])*] $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enum [$($meta)*] $vis $name [$($enum_body)* $(#[$vmeta])* $variant { $( $(#[$fmeta])* $field: $fty, )* },] [$($all_vars)*] $($rest)*);
    };
    (@emit_impls $name:ident $( ( $kind:ident [$($vmeta:tt)*] $variant:ident $( [$($fields:tt)*] )? ) )*) => {
        impl $crate::contract::VivariumType for $name {
            fn register(reg: &mut $crate::contract::SchemaRegistry) {
                if !reg.claim::<Self>(stringify!($name)) {
                    return;
                }
                let variants = vec![
                    $(
                        $crate::vivarium_union!(@var_ir reg, $kind $variant $( [$($fields)*] )?),
                    )*
                ];
                reg.push_union($crate::contract::UnionIr {
                    name: stringify!($name).to_string(),
                    summary: None,
                    variants,
                });
            }

            fn type_ir() -> $crate::contract::TypeRefIr {
                $crate::contract::TypeRefIr::Union {
                    name: stringify!($name).to_string(),
                }
            }

            fn to_wire(&self) -> serde_json::Value {
                $crate::vivarium_union!(@build_enc self, [] $( ( $kind $variant $( [$($fields)*] )? ) )*)
            }

            fn from_wire(value: &serde_json::Value) -> Result<Self, String> {
                let map = value
                    .as_object()
                    .ok_or_else(|| format!("expected JSON object for union {}", stringify!($name)))?;
                let kind = map
                    .get("kind")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| format!("missing string discriminator 'kind' on {}", stringify!($name)))?;
                match kind {
                    $(
                        stringify!($variant) => {
                            $crate::vivarium_union!(@var_dec map, $kind $variant $( [$($fields)*] )?)
                        }
                    )*
                    _ => Err(format!("unknown {} variant kind '{kind}'", stringify!($name))),
                }
            }
        }

        impl $crate::contract::VivariumListElement for $name {}

        impl $crate::contract::VivariumOutput for $name {
            fn register_output(reg: &mut $crate::contract::SchemaRegistry) {
                <Self as $crate::contract::VivariumType>::register(reg);
            }
            fn output_type_ir() -> Option<$crate::contract::TypeRefIr> {
                Some(<Self as $crate::contract::VivariumType>::type_ir())
            }
            fn encode_output(&self) -> serde_json::Value {
                <Self as $crate::contract::VivariumType>::to_wire(self)
            }
        }

        impl $crate::contract::VivariumError for $name {
            fn register_error(reg: &mut $crate::contract::SchemaRegistry) -> Option<String> {
                <Self as $crate::contract::VivariumType>::register(reg);
                Some(stringify!($name).to_string())
            }
            fn into_rpc_error(self) -> $crate::RpcError {
                $crate::RpcError::domain(
                    "domain error",
                    &<Self as $crate::contract::VivariumType>::to_wire(&self),
                )
            }
        }
    };
}

/// Re-exports used by macro expansions so callers need no extra `vivarium-schema` imports.
pub use vivarium_schema::{
    DefaultValueIr, EnumIr, EnumMemberIr, StructIr, TypeRefIr, UnionIr, UnionVariantIr,
};

/// Wire parameter descriptor pairing a parameter name with an optional typed default.
pub struct ArgSpec<T: VivariumType> {
    /// Wire JSON parameter name.
    name: &'static str,
    /// Optional default value emitted into `SchemaIr` and used when omitted on the wire.
    default: Option<T>,
    /// Optional documentation summary forwarded to the Python guest SDK.
    summary: Option<&'static str>,
}

impl<T: VivariumType> ArgSpec<T> {
    /// Attaches a documentation summary to this parameter.
    pub fn doc(mut self, summary: &'static str) -> Self {
        self.summary = Some(summary);
        self
    }

    /// Decodes this parameter from a JSON-RPC `params` object map.
    fn decode(&self, map: &serde_json::Map<String, Value>) -> Result<T, String> {
        match map.get(self.name) {
            Some(raw) => {
                // Match C# / C++ semantics: explicit null on a defaulted non-Option parameter keeps the default.
                if raw.is_null() && !T::IS_OPTION {
                    if let Some(def) = &self.default {
                        return Ok(def.to_wire_clone());
                    }
                }
                T::from_wire(raw).map_err(|e| format!("parameter '{}': {e}", self.name))
            }
            None => {
                if let Some(def) = &self.default {
                    Ok(def.to_wire_clone())
                } else {
                    Err(format!("missing parameter '{}'", self.name))
                }
            }
        }
    }
}

/// Internal clone helper via wire round-trip so `ArgSpec<T>` does not require `Clone` bounds.
trait WireClone: VivariumType {
    /// Produces an independent copy of `self` by encoding and decoding its wire value.
    fn to_wire_clone(&self) -> Self {
        Self::from_wire(&self.to_wire()).expect("wire clone of validated default must succeed")
    }
}

impl<T: VivariumType> WireClone for T {}

/// Declares a required RPC parameter descriptor.
pub fn arg<T: VivariumType>(name: &'static str) -> ArgSpec<T> {
    ArgSpec {
        name,
        default: None,
        summary: None,
    }
}

/// Declares an optional RPC parameter descriptor with a typed default value.
pub fn arg_default<T: VivariumType>(name: &'static str, default_value: T) -> ArgSpec<T> {
    ArgSpec {
        name,
        default: Some(default_value),
        summary: None,
    }
}

/// Type-erased request dispatcher closure stored per wire method name.
type DispatchFn<H> = Arc<
    dyn Fn(&H, &RequestContext<'_>, &serde_json::Map<String, Value>) -> Result<Vec<u8>, RpcError>
        + Send
        + Sync,
>;

/// Callback invoked when a batch or interactive transaction begins.
pub type TxBeginFn<H> = Box<dyn Fn(&H, u64, &str) -> Result<(), String> + Send>;

/// Callback invoked when a transaction commits or rolls back.
pub type TxEndFn<H> = Box<dyn Fn(&H, u64) -> Result<(), String> + Send>;

/// Optional transaction lifecycle callbacks executed on the FIFO writer lane of [`Contract::run`].
pub struct TransactionCallbacks<H> {
    /// Invoked when a batch or interactive transaction begins.
    pub on_begin: TxBeginFn<H>,
    /// Invoked when a transaction commits.
    pub on_commit: TxEndFn<H>,
    /// Invoked when a transaction rolls back.
    pub on_rollback: TxEndFn<H>,
}

/// Internal work item dispatched onto the serialized FIFO writer lane.
enum SerialWork {
    /// Mutating command or transactional query request.
    Request {
        /// Native request token.
        req_id: u64,
        /// Active transaction ID (`0` outside a transaction).
        tx_id: u64,
        /// Originating session ID.
        session_id: u64,
        /// Wire RPC method name.
        method: String,
        /// Raw UTF-8 JSON parameter bytes.
        payload: Vec<u8>,
        /// Cancellation token registered for `req_id`.
        cancel: CancelToken,
    },
    /// Transaction begin event.
    TxBegin {
        /// Native request token to acknowledge.
        req_id: u64,
        /// Transaction identifier.
        tx_id: u64,
        /// Human-readable transaction label.
        label: String,
    },
    /// Transaction commit event.
    TxCommit {
        /// Native request token to acknowledge.
        req_id: u64,
        /// Transaction identifier.
        tx_id: u64,
    },
    /// Transaction rollback event.
    TxRollback {
        /// Native request token to acknowledge.
        req_id: u64,
        /// Transaction identifier.
        tx_id: u64,
    },
}

/// Shared FIFO queue state connecting the Poll thread to the serialized writer thread.
#[derive(Default)]
struct SerialQueueState {
    /// Pending serialized commands and transaction lifecycle events.
    items: VecDeque<SerialWork>,
    /// Set to `true` once the Poll loop finishes so the writer drains remaining items and exits.
    closed: bool,
}

/// Native Rust RPC contract builder, schema exporter, dispatcher, and event-loop runner.
pub struct Contract<H: Send + Sync + 'static> {
    /// Snake-case Python guest package identifier.
    package_name: String,
    /// Uppercase environment variable prefix.
    env_prefix: String,
    /// Session discovery folder name.
    app_folder: String,
    /// Deduplicated enum, struct, and union IR registry.
    registry: SchemaRegistry,
    /// Registered method IR entries.
    methods: Vec<MethodIr>,
    /// Registered broadcast event IR entries.
    events: Vec<EventIr>,
    /// Fast lookup set of wire method names classified as read-only queries.
    queries: HashSet<String>,
    /// Registered dispatchers keyed by wire method name.
    dispatchers: HashMap<String, DispatchFn<H>>,
    /// Marker tying this contract builder to handler type `H`.
    _marker: PhantomData<fn() -> H>,
}

impl<H: Send + Sync + 'static> Contract<H> {
    /// Creates a new contract builder for `package_name`.
    pub fn new(package_name: impl Into<String>) -> Self {
        let pkg = package_name.into();
        let env_prefix = default_env_prefix(&pkg);
        let app_folder = default_app_folder(&pkg);
        Self {
            package_name: pkg,
            env_prefix,
            app_folder,
            registry: SchemaRegistry::new(),
            methods: Vec::new(),
            events: Vec::new(),
            queries: HashSet::new(),
            dispatchers: HashMap::new(),
            _marker: PhantomData,
        }
    }

    /// Overrides the uppercase environment variable prefix.
    pub fn env_prefix(mut self, prefix: impl Into<String>) -> Self {
        self.env_prefix = prefix.into();
        self
    }

    /// Overrides the session discovery directory name.
    pub fn app_folder(mut self, folder: impl Into<String>) -> Self {
        self.app_folder = folder.into();
        self
    }

    /// Declares a typed broadcast event topic on this contract.
    ///
    /// # Panics
    ///
    /// Panics if `topic` is malformed, reserved, or already registered.
    pub fn event<P: VivariumType>(mut self, topic: &str, summary: &str) -> Self {
        let (ns, name) = split_wire_name(topic).unwrap_or_else(|e| panic!("{e}"));
        if self.events.iter().any(|ev| ev.topic == topic) {
            panic!("duplicate event topic '{topic}'");
        }
        P::register(&mut self.registry);
        self.events.push(EventIr {
            topic: topic.to_string(),
            namespace: ns,
            name,
            summary: if summary.is_empty() {
                None
            } else {
                Some(summary.to_string())
            },
            payload_type: P::type_ir(),
        });
        self
    }

    /// Internal helper registering a command or query dispatcher and its normalized [`MethodIr`].
    fn register_method(
        &mut self,
        kind: MethodKindIr,
        wire_name: &str,
        params: Vec<FieldIr>,
        return_type: Option<TypeRefIr>,
        error_type: Option<String>,
        dispatcher: DispatchFn<H>,
    ) {
        let (ns, name) = split_wire_name(wire_name).unwrap_or_else(|e| panic!("{e}"));
        if self.dispatchers.contains_key(wire_name) {
            panic!("duplicate RPC method wire name '{wire_name}'");
        }
        if kind == MethodKindIr::Query {
            self.queries.insert(wire_name.to_string());
        }
        self.methods.push(MethodIr {
            wire_name: wire_name.to_string(),
            namespace: ns,
            name,
            kind,
            summary: None,
            params,
            return_type,
            error_type,
        });
        self.dispatchers.insert(wire_name.to_string(), dispatcher);
    }

    /// Builds and validates the normalized [`SchemaIr`] represented by this contract.
    ///
    /// # Errors
    ///
    /// Returns a descriptive validation error if any invariant fails.
    pub fn schema_ir(&self) -> Result<SchemaIr, String> {
        let ir = SchemaIr {
            schema_version: SCHEMA_VERSION.to_string(),
            package_name: self.package_name.clone(),
            env_prefix: self.env_prefix.clone(),
            app_folder: self.app_folder.clone(),
            enums: self.registry.enums.clone(),
            structs: self.registry.structs.clone(),
            unions: self.registry.unions.clone(),
            methods: self.methods.clone(),
            events: self.events.clone(),
            namespace_docs: BTreeMap::new(),
        };
        ir.validate().map_err(|e| e.to_string())?;
        Ok(ir)
    }

    /// Serializes the validated normalized [`SchemaIr`] to compact JSON.
    ///
    /// # Errors
    ///
    /// Returns a descriptive error if schema validation or JSON serialization fails.
    pub fn schema_json(&self) -> Result<String, String> {
        self.schema_ir()?
            .to_json_compact()
            .map_err(|e| e.to_string())
    }

    /// Exports the zero-dependency Python guest SDK generated from this contract under `out_dir`.
    ///
    /// # Errors
    ///
    /// Returns an error if schema validation, SDK generation, or filesystem writes fail.
    pub fn export_python_sdk(&self, out_dir: impl AsRef<Path>) -> Result<(), String> {
        export_python_sdk_from_json(&self.schema_json()?, out_dir)
    }

    /// Returns `true` when `method` is registered as a read-only query.
    pub fn is_query(&self, method: &str) -> bool {
        self.queries.contains(method)
    }

    /// Creates an unstarted [`Host`] configured with this contract's `SchemaIr`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidArgument`] when schema validation fails or listener setup errors.
    pub fn create_host(&self, mut config: HostConfig) -> Result<Host, CoreError> {
        config.schema_json = self.schema_json().map_err(CoreError::InvalidArgument)?;
        Host::create(config)
    }

    /// Serializes and broadcasts a typed event payload over `host`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError`] when serialization or publishing fails.
    pub fn publish_event<P: VivariumType>(
        &self,
        host: &Host,
        topic: &str,
        payload: &P,
    ) -> Result<(), CoreError> {
        let bytes = serde_json::to_vec(&payload.to_wire())
            .map_err(|e| CoreError::InvalidArgument(e.to_string()))?;
        host.publish_event(topic, &bytes)
    }

    /// Decodes `payload` and dispatches `method` to `handler`.
    ///
    /// Parse errors, non-object `params`, missing required arguments, type mismatches, and
    /// unknown method names return appropriate JSON-RPC error codes (`-32602` / `-32601`).
    pub fn dispatch(
        &self,
        handler: &H,
        ctx: &RequestContext<'_>,
        method: &str,
        payload: &[u8],
    ) -> Result<Vec<u8>, RpcError> {
        let Some(entry) = self.dispatchers.get(method) else {
            return Err(RpcError::new(
                rpc_code::METHOD_NOT_FOUND,
                format!("unknown method '{method}'"),
            ));
        };
        let params_map = if payload.is_empty() {
            serde_json::Map::new()
        } else {
            let parsed: Value = serde_json::from_slice(payload)
                .map_err(|e| RpcError::invalid_params(format!("invalid JSON params: {e}")))?;
            match parsed {
                Value::Null => serde_json::Map::new(),
                Value::Object(map) => map,
                _ => return Err(RpcError::invalid_params("RPC params must be a JSON object")),
            }
        };
        entry(handler, ctx, &params_map)
    }

    /// Runs the blocking event loop routing queries in parallel and commands/transactions in FIFO order.
    ///
    /// Returns once [`Host::stop`] drains the event queue and every in-flight worker completes.
    pub fn run(
        &self,
        host: &Host,
        handler: Arc<H>,
        tx: Option<TransactionCallbacks<H>>,
        mut on_other_event: impl FnMut(vivarium_core::HostEvent),
    ) {
        let cancels: Arc<Mutex<HashMap<u64, CancelToken>>> = Arc::new(Mutex::new(HashMap::new()));
        let serial_pair = Arc::new((Mutex::new(SerialQueueState::default()), Condvar::new()));
        let query_pair = Arc::new((Mutex::new(QueryQueueState::default()), Condvar::new()));
        let query_worker_count = thread::available_parallelism()
            .map_or(4, |n| n.get().saturating_mul(2))
            .clamp(4, 32);

        thread::scope(|scope| {
            // Bounded query pool prevents OS thread exhaustion under concurrent read bursts.
            for _ in 0..query_worker_count {
                let q_pair = Arc::clone(&query_pair);
                let h_q = Arc::clone(&handler);
                let c_q = Arc::clone(&cancels);
                scope.spawn(move || loop {
                    let task = {
                        let (mu, cv) = &*q_pair;
                        let mut st = lock_unpoisoned(mu);
                        while st.items.is_empty() && !st.closed {
                            st = cv.wait(st).unwrap_or_else(|e| e.into_inner());
                        }
                        st.items.pop_front()
                    };
                    let Some(task) = task else {
                        break;
                    };
                    let ctx = RequestContext {
                        host,
                        req_id: task.req_id,
                        tx_id: task.tx_id,
                        session_id: task.session_id,
                        cancel: task.cancel,
                    };
                    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                        self.dispatch(&h_q, &ctx, &task.method, &task.payload)
                    }))
                    .unwrap_or_else(|p| {
                        Err(RpcError::internal(format!(
                            "handler panicked: {}",
                            panic_payload_message(p.as_ref())
                        )))
                    });
                    lock_unpoisoned(&c_q).remove(&task.req_id);
                    send_reply(host, task.req_id, res);
                });
            }

            // Dedicated writer lane preserves FIFO ordering across commands and tx boundaries.
            let q_worker = Arc::clone(&serial_pair);
            let h_worker = Arc::clone(&handler);
            let c_worker = Arc::clone(&cancels);
            let tx_ref = tx;
            scope.spawn(move || loop {
                let work = {
                    let (mu, cv) = &*q_worker;
                    let mut st = lock_unpoisoned(mu);
                    while st.items.is_empty() && !st.closed {
                        st = cv.wait(st).unwrap_or_else(|e| e.into_inner());
                    }
                    st.items.pop_front()
                };
                let Some(item) = work else {
                    break;
                };
                match item {
                    SerialWork::Request {
                        req_id,
                        tx_id,
                        session_id,
                        method,
                        payload,
                        cancel,
                    } => {
                        let ctx = RequestContext {
                            host,
                            req_id,
                            tx_id,
                            session_id,
                            cancel,
                        };
                        // Contain handler panics so the serial writer lane keeps serving subsequent requests.
                        let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            self.dispatch(&h_worker, &ctx, &method, &payload)
                        }))
                        .unwrap_or_else(|p| {
                            Err(RpcError::internal(format!(
                                "handler panicked: {}",
                                panic_payload_message(p.as_ref())
                            )))
                        });
                        lock_unpoisoned(&c_worker).remove(&req_id);
                        send_reply(host, req_id, res);
                    }
                    SerialWork::TxBegin {
                        req_id,
                        tx_id,
                        label,
                    } => {
                        let res = if let Some(cb) = &tx_ref {
                            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                (cb.on_begin)(&h_worker, tx_id, &label)
                            }))
                            .unwrap_or_else(|p| {
                                Err(format!(
                                    "transaction callback panicked: {}",
                                    panic_payload_message(p.as_ref())
                                ))
                            })
                        } else {
                            Ok(())
                        };
                        send_tx_reply(host, req_id, res);
                    }
                    SerialWork::TxCommit { req_id, tx_id } => {
                        let res = if let Some(cb) = &tx_ref {
                            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                (cb.on_commit)(&h_worker, tx_id)
                            }))
                            .unwrap_or_else(|p| {
                                Err(format!(
                                    "transaction callback panicked: {}",
                                    panic_payload_message(p.as_ref())
                                ))
                            })
                        } else {
                            Ok(())
                        };
                        send_tx_reply(host, req_id, res);
                    }
                    SerialWork::TxRollback { req_id, tx_id } => {
                        let res = if let Some(cb) = &tx_ref {
                            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                (cb.on_rollback)(&h_worker, tx_id)
                            }))
                            .unwrap_or_else(|p| {
                                Err(format!(
                                    "transaction callback panicked: {}",
                                    panic_payload_message(p.as_ref())
                                ))
                            })
                        } else {
                            Ok(())
                        };
                        send_tx_reply(host, req_id, res);
                    }
                }
            });

            // Block on the OS wakeup handle until an event arrives or Host::stop returns None.
            while let Some(ev) = host.wait_event(None) {
                match ev {
                    HostEvent::Request {
                        req_id,
                        tx_id,
                        session_id,
                        method,
                        payload_json: payload,
                        is_query,
                    } => {
                        let cancel = CancelToken::new();
                        lock_unpoisoned(&cancels).insert(req_id, cancel.clone());
                        if is_query && tx_id == 0 {
                            let (mu, cv) = &*query_pair;
                            lock_unpoisoned(mu).items.push_back(QueryWork {
                                req_id,
                                tx_id,
                                session_id,
                                method,
                                payload,
                                cancel,
                            });
                            cv.notify_one();
                        } else {
                            let (mu, cv) = &*serial_pair;
                            lock_unpoisoned(mu).items.push_back(SerialWork::Request {
                                req_id,
                                tx_id,
                                session_id,
                                method,
                                payload,
                                cancel,
                            });
                            cv.notify_one();
                        }
                    }
                    HostEvent::Cancel { target_req_id, .. } => {
                        if let Some(tok) = lock_unpoisoned(&cancels).get(&target_req_id) {
                            tok.cancel();
                        }
                    }
                    HostEvent::TxBegin {
                        req_id,
                        tx_id,
                        label,
                        ..
                    } => {
                        let (mu, cv) = &*serial_pair;
                        lock_unpoisoned(mu).items.push_back(SerialWork::TxBegin {
                            req_id,
                            tx_id,
                            label,
                        });
                        cv.notify_one();
                    }
                    HostEvent::TxCommit { req_id, tx_id, .. } => {
                        let (mu, cv) = &*serial_pair;
                        lock_unpoisoned(mu)
                            .items
                            .push_back(SerialWork::TxCommit { req_id, tx_id });
                        cv.notify_one();
                    }
                    HostEvent::TxRollback { req_id, tx_id, .. } => {
                        let (mu, cv) = &*serial_pair;
                        lock_unpoisoned(mu)
                            .items
                            .push_back(SerialWork::TxRollback { req_id, tx_id });
                        cv.notify_one();
                    }
                    other => on_other_event(other),
                }
            }

            {
                let (mu, cv) = &*serial_pair;
                lock_unpoisoned(mu).closed = true;
                cv.notify_all();
            }
            {
                let (mu, cv) = &*query_pair;
                lock_unpoisoned(mu).closed = true;
                cv.notify_all();
            }
        });
    }
}

/// Concurrent read-only query work item dispatched to the bounded worker pool.
struct QueryWork {
    /// Core request ID passed to reply/progress calls.
    req_id: u64,
    /// Active transaction ID (always `0` for pool-dispatched queries).
    tx_id: u64,
    /// Originating guest session ID.
    session_id: u64,
    /// Wire RPC method name.
    method: String,
    /// Raw UTF-8 JSON parameter bytes.
    payload: Vec<u8>,
    /// Per-request cooperative cancellation token.
    cancel: CancelToken,
}

/// Shared FIFO queue state coordinating [`Contract::run`] query worker shutdown.
#[derive(Default)]
struct QueryQueueState {
    /// Pending query invocations waiting for a free pool worker.
    items: VecDeque<QueryWork>,
    /// Signals workers to exit once `items` drains after `Host::stop`.
    closed: bool,
}

/// Acquires `mutex`, recovering the inner guard if another thread panicked while holding it.
fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|e| e.into_inner())
}

/// Extracts a readable message from a caught `std::panic::catch_unwind` payload.
fn panic_payload_message(payload: &(dyn std::any::Any + Send)) -> String {
    if let Some(msg) = payload.downcast_ref::<&str>() {
        (*msg).to_string()
    } else if let Some(msg) = payload.downcast_ref::<String>() {
        msg.clone()
    } else {
        "unknown panic".to_string()
    }
}

/// Replies to a standard RPC request with serialized JSON bytes or an error payload.
fn send_reply(host: &Host, req_id: u64, res: Result<Vec<u8>, RpcError>) {
    match res {
        Ok(bytes) => {
            if let Err(err) = host.reply_ok(req_id, &bytes) {
                if !matches!(err, vivarium_core::CoreError::NotFound(_)) {
                    let _ = host.reply_err(
                        req_id,
                        rpc_code::INTERNAL_ERROR,
                        &format!("failed to send RPC reply: {err}"),
                        None,
                    );
                }
            }
        }
        Err(err) => {
            let _ = host.reply_err(req_id, err.code, &err.message, err.data_json.as_deref());
        }
    }
}

/// Replies to a transaction lifecycle event with JSON `null` or `TRANSACTION_ABORTED`.
fn send_tx_reply(host: &Host, req_id: u64, res: Result<(), String>) {
    match res {
        Ok(()) => {
            let _ = host.reply_ok(req_id, b"null");
        }
        Err(msg) => {
            let _ = host.reply_err(req_id, rpc_code::TRANSACTION_ABORTED, &msg, None);
        }
    }
}

/// Generates clean `command*` / `query*` methods capturing `ArgSpec` values directly for dispatch.
macro_rules! impl_contract_methods {
    ($cmd_name:ident, $qry_name:ident $(, ($arg_id:ident, $spec_id:ident, $ty_id:ident))*) => {
        impl<H: Send + Sync + 'static> Contract<H> {
            /// Registers a state-mutating RPC command executed on the serialized writer lane.
            pub fn $cmd_name<$($ty_id,)* R, F>(
                mut self,
                wire_name: &str,
                specs: ($(ArgSpec<$ty_id>,)*),
                handler: F,
            ) -> Self
            where
                $($ty_id: VivariumType,)*
                R: VivariumReturn,
                F: Fn(&H, &RequestContext<'_> $(, $ty_id)*) -> R + Send + Sync + 'static,
            {
                let ($($spec_id,)*) = specs;
                let params = vec![$(
                    {
                        <$ty_id as VivariumType>::register(&mut self.registry);
                        let default = $spec_id.default.as_ref().map(|d| {
                            d.to_default_ir().unwrap_or_else(|e| {
                                panic!("invalid default for parameter '{}': {e}", $spec_id.name)
                            })
                        });
                        FieldIr {
                            name: $spec_id.name.to_string(),
                            ty: <$ty_id as VivariumType>::type_ir(),
                            default,
                            summary: $spec_id.summary.map(ToOwned::to_owned),
                        }
                    },
                )*];
                let (ret_ty, err_ty) = R::register_return(&mut self.registry);
                let dispatcher: DispatchFn<H> = Arc::new(move |h, ctx, map| {
                    $(
                        let $arg_id = $spec_id.decode(map).map_err(RpcError::invalid_params)?;
                    )*
                    let _ = map;
                    handler(h, ctx $(, $arg_id)*).into_rpc_result()
                });
                self.register_method(MethodKindIr::Command, wire_name, params, ret_ty, err_ty, dispatcher);
                self
            }

            /// Registers a read-only RPC query eligible for parallel execution outside transactions.
            pub fn $qry_name<$($ty_id,)* R, F>(
                mut self,
                wire_name: &str,
                specs: ($(ArgSpec<$ty_id>,)*),
                handler: F,
            ) -> Self
            where
                $($ty_id: VivariumType,)*
                R: VivariumReturn,
                F: Fn(&H, &RequestContext<'_> $(, $ty_id)*) -> R + Send + Sync + 'static,
            {
                let ($($spec_id,)*) = specs;
                let params = vec![$(
                    {
                        <$ty_id as VivariumType>::register(&mut self.registry);
                        let default = $spec_id.default.as_ref().map(|d| {
                            d.to_default_ir().unwrap_or_else(|e| {
                                panic!("invalid default for parameter '{}': {e}", $spec_id.name)
                            })
                        });
                        FieldIr {
                            name: $spec_id.name.to_string(),
                            ty: <$ty_id as VivariumType>::type_ir(),
                            default,
                            summary: $spec_id.summary.map(ToOwned::to_owned),
                        }
                    },
                )*];
                let (ret_ty, err_ty) = R::register_return(&mut self.registry);
                assert!(
                    ret_ty.is_some(),
                    "query method '{wire_name}' must return a non-void value"
                );
                let dispatcher: DispatchFn<H> = Arc::new(move |h, ctx, map| {
                    $(
                        let $arg_id = $spec_id.decode(map).map_err(RpcError::invalid_params)?;
                    )*
                    let _ = map;
                    handler(h, ctx $(, $arg_id)*).into_rpc_result()
                });
                self.register_method(MethodKindIr::Query, wire_name, params, ret_ty, err_ty, dispatcher);
                self
            }
        }
    };
}

impl_contract_methods!(command0, query0);
impl_contract_methods!(command1, query1, (a0, s0, T0));
impl_contract_methods!(command2, query2, (a0, s0, T0), (a1, s1, T1));
impl_contract_methods!(command3, query3, (a0, s0, T0), (a1, s1, T1), (a2, s2, T2));
impl_contract_methods!(
    command4,
    query4,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3)
);
impl_contract_methods!(
    command5,
    query5,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4)
);
impl_contract_methods!(
    command6,
    query6,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5)
);

/// Unit tests exercising Rust contract schema registration, codecs, defaults, and error mapping.
#[cfg(test)]
mod tests {
    use super::*;

    vivarium_enum! {
        /// Test enum kind.
        pub enum SampleKind {
            /// First variant.
            Alpha = 0,
            /// Second variant.
            Beta = 1,
        }
    }

    vivarium_struct! {
        /// Test packet DTO covering defaults, Base64 bytes, and optional numbers.
        pub struct SamplePacket {
            /// Defaulted string label.
            pub label: String = "pkt".to_string(),
            /// Raw binary payload.
            pub payload: Vec<u8>,
            /// Defaulted empty list of binary chunks.
            pub chunks: Vec<Vec<u8>> = Vec::new(),
            /// Defaulted optional integer.
            pub tag_num: Option<i32> = Some(42),
            /// Optional binary trailer with absent default.
            pub extra: Option<Vec<u8>> = None,
        }
    }

    vivarium_union! {
        /// Test tagged union error.
        pub enum SampleErr {
            /// Named failure reason.
            Invalid {
                /// Error message.
                reason: String,
            },
            /// Unit variant without fields.
            Empty,
        }
    }

    /// Empty test handler struct.
    struct DummyHandler;

    /// Verifies Base64 round-trip encoding and rejection of malformed inputs.
    #[test]
    fn base64_roundtrip_and_errors() {
        let data = b"\x00\x01hello\xff";
        let encoded = encode_base64(data);
        assert_eq!(decode_base64(&encoded).unwrap(), data);
        assert!(decode_base64("abc").is_err());
        assert!(decode_base64("a=aa").is_err());
        assert!(decode_base64("aa=a").is_err());
        assert!(decode_base64("a?aa").is_err());
    }

    /// Verifies contract schema export, field defaults, union errors, and invalid params mapping.
    #[test]
    fn contract_schema_dispatch_and_python_export() {
        let contract = Contract::<DummyHandler>::new("rs_contract_demo")
            .query1(
                "ops.echo",
                (arg::<SamplePacket>("pkt"),),
                |_h, _ctx, pkt: SamplePacket| Ok::<SamplePacket, SampleErr>(pkt),
            )
            .query1(
                "ops.kind",
                (arg_default("kind", SampleKind::Beta),),
                |_h, _ctx, k: SampleKind| k,
            );

        let ir = contract.schema_ir().expect("valid schema IR");
        assert_eq!(ir.env_prefix, "RS_CONTRACT_DEMO");
        assert_eq!(ir.app_folder, "RsContractDemo");

        let dir = std::env::temp_dir().join(format!(
            "vivarium_rs_contract_export_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        contract.export_python_sdk(&dir).expect("export succeeds");
        assert!(dir.join("rs_contract_demo/__init__.py").is_file());
        let _ = std::fs::remove_dir_all(&dir);

        let host = contract
            .create_host(HostConfig::new(contract.schema_json().unwrap()))
            .expect("host creation succeeds");
        let ctx = RequestContext {
            host: &host,
            req_id: 1,
            tx_id: 0,
            session_id: 0,
            cancel: CancelToken::new(),
        };
        let out = contract
            .dispatch(
                &DummyHandler,
                &ctx,
                "ops.echo",
                br#"{"pkt":{"payload":"AAEC"}}"#,
            )
            .expect("dispatch succeeds");
        let decoded: Value = serde_json::from_slice(&out).unwrap();
        assert_eq!(decoded["label"], "pkt");
        assert_eq!(decoded["payload"], "AAEC");
        assert_eq!(decoded["chunks"], json!([]));
        assert_eq!(decoded["tag_num"], 42);
        assert!(decoded["extra"].is_null());

        // Malformed array params must return InvalidParams (-32602).
        let err = contract
            .dispatch(&DummyHandler, &ctx, "ops.kind", b"[1,2]")
            .unwrap_err();
        assert_eq!(err.code, rpc_code::INVALID_PARAMS);

        // Explicit null on a defaulted non-Option parameter keeps the default.
        let k_out = contract
            .dispatch(&DummyHandler, &ctx, "ops.kind", br#"{"kind":null}"#)
            .expect("null keeps default");
        assert_eq!(serde_json::from_slice::<Value>(&k_out).unwrap(), 1);
    }

    /// Ensures duplicate event topic registration panics immediately at builder time.
    #[test]
    #[should_panic(expected = "duplicate event topic")]
    fn rejects_duplicate_event_topic() {
        let _ = Contract::<DummyHandler>::new("dup_ev")
            .event::<SampleKind>("ev.dup", "first")
            .event::<SampleKind>("ev.dup", "second");
    }

    /// Verifies `Contract::run` isolates panics in commands and queries into `-32603` responses
    /// without killing the serial writer lane or hanging callers.
    #[test]
    fn contract_run_isolates_handler_panics() {
        use std::io::BufReader;
        use vivarium_core::lsp::{read_frame, write_frame};
        use vivarium_core::transport::connect_client;

        let contract = Contract::<DummyHandler>::new("panic_demo")
            .command0("ops.boom_cmd", (), |_h, _ctx| -> i32 { panic!("cmd-boom") })
            .query0("ops.boom_qry", (), |_h, _ctx| -> i32 { panic!("qry-boom") })
            .command0("ops.ok_cmd", (), |_h, _ctx| -> i32 { 42 });
        let host = Arc::new(
            contract
                .create_host(HostConfig::new(String::new()))
                .expect("create host"),
        );
        host.start().expect("start host");

        let h_loop = Arc::clone(&host);
        let loop_thread = thread::spawn(move || {
            contract.run(&h_loop, Arc::new(DummyHandler), None, |_| {});
        });

        let split = connect_client(&host.endpoint()).expect("connect client");
        let mut reader = BufReader::new(split.reader);
        let mut writer = split.writer;
        let call = |reader: &mut BufReader<_>, writer: &mut _, id: u64, method: &str, params| {
            let body = serde_json::to_vec(&json!({
                "jsonrpc": "2.0",
                "id": id,
                "method": method,
                "params": params,
            }))
            .unwrap();
            write_frame(writer, &body).unwrap();
            let raw = read_frame(reader, 1024 * 1024)
                .unwrap()
                .expect("response frame");
            serde_json::from_slice::<Value>(&raw).unwrap()
        };

        let hs = call(
            &mut reader,
            &mut writer,
            1,
            "rpc.handshake",
            json!({
                "protocolVersion": vivarium_core::PROTOCOL_VERSION,
                "token": host.auth_token(),
                "clientName": "panic-test",
                "clientPid": std::process::id(),
            }),
        );
        assert!(hs.get("result").is_some(), "handshake failed: {hs}");

        let cmd_err = call(&mut reader, &mut writer, 2, "ops.boom_cmd", json!({}));
        assert_eq!(cmd_err["error"]["code"], rpc_code::INTERNAL_ERROR);
        assert!(cmd_err["error"]["message"]
            .as_str()
            .unwrap()
            .contains("cmd-boom"));

        let qry_err = call(&mut reader, &mut writer, 3, "ops.boom_qry", json!({}));
        assert_eq!(qry_err["error"]["code"], rpc_code::INTERNAL_ERROR);
        assert!(qry_err["error"]["message"]
            .as_str()
            .unwrap()
            .contains("qry-boom"));

        // Writer lane must still process subsequent commands cleanly after the panic.
        let ok_res = call(&mut reader, &mut writer, 4, "ops.ok_cmd", json!({}));
        assert_eq!(ok_res["result"], 42);

        host.stop();
        loop_thread.join().unwrap();
    }
}
