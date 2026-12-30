//! Normalized, language-neutral intermediate representation (IR) emitted from `.viv` schemas.
//!
//! All language code generators and the runtime RPC router consume [`SchemaIr`] JSON
//! (`schemaVersion: "0.1"`) rather than parsing `.viv` source directly.

use serde::{Deserialize, Serialize};

use crate::error::SchemaError;

/// Normalized schema IR format version written to [`SchemaIr::schema_version`].
pub const SCHEMA_VERSION: &str = "0.1";

/// Normalized, language-neutral schema IR (`schemaVersion: "0.1"`).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SchemaIr {
    /// IR format version string (matches [`SCHEMA_VERSION`], currently `"0.1"`).
    pub schema_version: String,
    /// Package identifier (`snake_case`).
    pub package_name: String,
    /// Environment variable prefix for IPC discovery.
    pub env_prefix: String,
    /// OS folder name used by session discovery.
    pub app_folder: String,
    /// Declared enum types.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub enums: Vec<EnumIr>,
    /// Declared struct types.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub structs: Vec<StructIr>,
    /// Declared tagged union types.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub unions: Vec<UnionIr>,
    /// Declared RPC commands and queries.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub methods: Vec<MethodIr>,
    /// Declared broadcast events.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub events: Vec<EventIr>,
    /// Optional doc comments attached to namespaces.
    #[serde(default, skip_serializing_if = "std::collections::BTreeMap::is_empty")]
    pub namespace_docs: std::collections::BTreeMap<String, String>,
}

impl SchemaIr {
    /// Serializes the normalized IR to deterministic, pretty-printed JSON.
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::Json`] if `serde_json` fails to serialize any IR field
    /// (for example, a non-finite float default).
    pub fn to_json_pretty(&self) -> Result<String, SchemaError> {
        Ok(serde_json::to_string_pretty(self)?)
    }

    /// Serializes the normalized IR to compact JSON suitable for embedding in host binaries.
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::Json`] if `serde_json` fails to serialize any IR field.
    pub fn to_json_compact(&self) -> Result<String, SchemaError> {
        Ok(serde_json::to_string(self)?)
    }

    /// Parses a normalized IR JSON string produced by [`SchemaIr::to_json_pretty`] or
    /// [`SchemaIr::to_json_compact`].
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::Json`] if `json` is malformed or missing required IR fields.
    pub fn from_json(json: &str) -> Result<Self, SchemaError> {
        Ok(serde_json::from_str(json)?)
    }

    /// Returns the method descriptor matching a wire method name (`"<ns>.<name>"` or `"<name>"`).
    pub fn find_method(&self, wire_name: &str) -> Option<&MethodIr> {
        self.methods.iter().find(|m| m.wire_name == wire_name)
    }

    /// Returns the event descriptor matching a wire topic name.
    pub fn find_event(&self, topic: &str) -> Option<&EventIr> {
        self.events.iter().find(|e| e.topic == topic)
    }
}

/// Integer-backed enum declaration in normalized IR.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EnumIr {
    /// Enum type name.
    pub name: String,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    /// Enum members with explicit `i32` discriminants.
    pub members: Vec<EnumMemberIr>,
}

/// Single member of an [`EnumIr`].
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EnumMemberIr {
    /// Member identifier.
    pub name: String,
    /// Wire `i32` discriminant value.
    pub value: i32,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
}

/// Record struct declaration in normalized IR.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct StructIr {
    /// Struct type name.
    pub name: String,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    /// Ordered struct fields.
    pub fields: Vec<FieldIr>,
}

/// Tagged union declaration (`{"kind":"<Variant>",...}`) in normalized IR.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct UnionIr {
    /// Union type name.
    pub name: String,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    /// Union variants.
    pub variants: Vec<UnionVariantIr>,
}

/// Single variant of a [`UnionIr`].
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct UnionVariantIr {
    /// Variant tag name emitted in `"kind"`.
    pub name: String,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    /// Fields carried by this variant.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub fields: Vec<FieldIr>,
}

/// Field or method parameter descriptor.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct FieldIr {
    /// Field or parameter name.
    pub name: String,
    /// Field or parameter type.
    #[serde(rename = "type")]
    pub ty: TypeRefIr,
    /// Optional default value.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default: Option<DefaultValueIr>,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
}

/// Concurrency classification for an RPC method.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum MethodKindIr {
    /// State-mutating command executed under exclusive writer gate.
    Command,
    /// Read-only query eligible for parallel execution under reader gate.
    Query,
}

/// RPC method descriptor in normalized IR.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct MethodIr {
    /// Full wire method name (`"<ns>.<name>"` or `"<name>"`).
    pub wire_name: String,
    /// Enclosing namespace name (empty when top-level).
    pub namespace: String,
    /// Method local name.
    pub name: String,
    /// Command vs. query concurrency classification.
    pub kind: MethodKindIr,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    /// Method parameters.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub params: Vec<FieldIr>,
    /// Optional return type (`None` for void commands).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub return_type: Option<TypeRefIr>,
    /// Optional typed error type name (`throws <Type>`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error_type: Option<String>,
}

/// Broadcast event descriptor in normalized IR.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EventIr {
    /// Full wire event topic (`"<ns>.<name>"` or `"<name>"`).
    pub topic: String,
    /// Enclosing namespace name (empty when top-level).
    pub namespace: String,
    /// Event local name.
    pub name: String,
    /// Optional doc summary.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    /// Event payload type.
    pub payload_type: TypeRefIr,
}

/// Type reference in normalized IR.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum TypeRefIr {
    /// Boolean value.
    Bool,
    /// Signed 32-bit integer.
    I32,
    /// Signed 64-bit integer.
    I64,
    /// Unsigned 32-bit integer.
    U32,
    /// Unsigned 64-bit integer.
    U64,
    /// 32-bit IEEE 754 float.
    F32,
    /// 64-bit IEEE 754 float.
    F64,
    /// UTF-8 string.
    String,
    /// Raw byte buffer (Base64-encoded on the JSON wire).
    Bytes,
    /// Arbitrary JSON value.
    JsonValue,
    /// Shared-memory blob descriptor.
    BlobRef,
    /// DLPack-aligned shared-memory tensor descriptor.
    TensorRef,
    /// Reference to a declared enum type.
    Enum {
        /// Enum type name.
        name: String,
    },
    /// Reference to a declared struct type.
    Struct {
        /// Struct type name.
        name: String,
    },
    /// Reference to a declared tagged union type.
    Union {
        /// Union type name.
        name: String,
    },
    /// Homogeneous list (`List<T>`).
    List {
        /// Element type.
        element: Box<TypeRefIr>,
    },
    /// String-keyed map (`Map<string, T>`).
    Map {
        /// Value type.
        value: Box<TypeRefIr>,
    },
    /// Nullable optional value (`Option<T>` / `T?`).
    Option {
        /// Inner non-optional type.
        inner: Box<TypeRefIr>,
    },
}

/// Default value literal lowered into normalized IR.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum DefaultValueIr {
    /// Boolean literal default.
    Bool(bool),
    /// Signed integer literal default.
    Int(i64),
    /// Floating-point literal default.
    Float(f64),
    /// String literal default.
    String(String),
    /// Null / absent optional default (`none`).
    None,
    /// Empty list default (`[]`).
    EmptyList,
    /// Enum member default.
    EnumVariant {
        /// Enum type name.
        #[serde(rename = "enum")]
        enum_name: String,
        /// Enum member name.
        member: String,
        /// Numeric `i32` discriminant value.
        int_value: i32,
    },
}
