use serde::{Deserialize, Serialize};

use crate::error::SchemaError;

pub const SCHEMA_VERSION: &str = "2.0";

/// Normalized, language-neutral schema IR (`schemaVersion: "2.0"`).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SchemaIr {
    pub schema_version: String,
    pub package_name: String,
    pub env_prefix: String,
    pub app_folder: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub enums: Vec<EnumIr>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub structs: Vec<StructIr>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub unions: Vec<UnionIr>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub methods: Vec<MethodIr>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub events: Vec<EventIr>,
    #[serde(default, skip_serializing_if = "std::collections::BTreeMap::is_empty")]
    pub namespace_docs: std::collections::BTreeMap<String, String>,
}

impl SchemaIr {
    /// Serializes the normalized IR to deterministic pretty JSON.
    pub fn to_json_pretty(&self) -> Result<String, SchemaError> {
        Ok(serde_json::to_string_pretty(self)?)
    }

    /// Serializes the normalized IR to compact JSON.
    pub fn to_json_compact(&self) -> Result<String, SchemaError> {
        Ok(serde_json::to_string(self)?)
    }

    /// Parses a normalized IR JSON string.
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

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EnumIr {
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    pub members: Vec<EnumMemberIr>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EnumMemberIr {
    pub name: String,
    pub value: i32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct StructIr {
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    pub fields: Vec<FieldIr>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct UnionIr {
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    pub variants: Vec<UnionVariantIr>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct UnionVariantIr {
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub fields: Vec<FieldIr>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct FieldIr {
    pub name: String,
    #[serde(rename = "type")]
    pub ty: TypeRefIr,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default: Option<DefaultValueIr>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum MethodKindIr {
    Command,
    Query,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct MethodIr {
    pub wire_name: String,
    pub namespace: String,
    pub name: String,
    pub kind: MethodKindIr,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub params: Vec<FieldIr>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub return_type: Option<TypeRefIr>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error_type: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EventIr {
    pub topic: String,
    pub namespace: String,
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    pub payload_type: TypeRefIr,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum TypeRefIr {
    Bool,
    I32,
    I64,
    U32,
    U64,
    F32,
    F64,
    String,
    Bytes,
    JsonValue,
    BlobRef,
    TensorRef,
    Enum { name: String },
    Struct { name: String },
    Union { name: String },
    List { element: Box<TypeRefIr> },
    Map { value: Box<TypeRefIr> },
    Option { inner: Box<TypeRefIr> },
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum DefaultValueIr {
    Bool(bool),
    Int(i64),
    Float(f64),
    String(String),
    None,
    EmptyList,
    EnumVariant {
        #[serde(rename = "enum")]
        enum_name: String,
        member: String,
        int_value: i32,
    },
}
