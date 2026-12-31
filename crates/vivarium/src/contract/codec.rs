//! Wire codecs, `SchemaRegistry`, and built-in primitive/container `VivariumType` implementations.

use std::any::TypeId;
use std::collections::{BTreeMap, HashMap};

use serde_json::{json, Value};
use vivarium_core::{BlobRef, TensorRef};
use vivarium_schema::{DefaultValueIr, EnumIr, FieldIr, StructIr, TypeRefIr, UnionIr};

use crate::RpcError;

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

/// Encodes raw bytes as RFC 4648 standard Base64 with `=` padding.
pub fn encode_base64(input: &[u8]) -> String {
    vivarium_schema::wire::encode_standard_base64(input)
}

/// Decodes an RFC 4648 standard Base64 string into raw bytes, enforcing canonical zero pad bits.
///
/// # Errors
///
/// Returns an error string when length, padding, pad bits, or characters violate RFC 4648.
pub fn decode_base64(input: &str) -> Result<Vec<u8>, String> {
    vivarium_schema::wire::decode_standard_base64(input)
}

/// Converts a `snake_case` package name into uppercase `ENV_PREFIX` format.
pub(super) fn default_env_prefix(package_name: &str) -> String {
    package_name.to_ascii_uppercase()
}

/// Converts a `snake_case` package name into `PascalCase` for session discovery folders.
pub(super) fn default_app_folder(package_name: &str) -> String {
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
pub(super) fn split_wire_name(wire_name: &str) -> Result<(String, String), String> {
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

/// Deduplicated registry collecting enum, struct, and union IR entries for a [`super::Contract`].
pub struct SchemaRegistry {
    /// Registered enum descriptors in declaration order.
    pub(super) enums: Vec<EnumIr>,
    /// Registered struct descriptors in declaration order.
    pub(super) structs: Vec<StructIr>,
    /// Registered union descriptors in declaration order.
    pub(super) unions: Vec<UnionIr>,
    /// Maps claimed IR type names to their Rust [`TypeId`] to catch cross-module collisions.
    claimed: HashMap<String, TypeId>,
}

impl SchemaRegistry {
    /// Creates an empty schema registry.
    pub(super) fn new() -> Self {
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
        // Key deduplication by Rust TypeId so identical types register once while collisions panic.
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
        // Callers guard duplicates via `claim` before pushing into declaration-order lists.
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
        if !raw.is_finite() || !(raw as f32).is_finite() {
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
