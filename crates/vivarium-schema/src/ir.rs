//! Normalized, language-neutral intermediate representation (IR) shared across Vivarium hosts.
//!
//! Host-language contract definitions emit [`SchemaIr`] JSON (`schemaVersion: "0.1"`), which is
//! validated here and consumed by the runtime RPC router and Python guest SDK generator.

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

    /// Parses and validates a normalized IR JSON string produced by [`SchemaIr::to_json_pretty`]
    /// or [`SchemaIr::to_json_compact`].
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::Json`] if `json` is malformed or missing required IR fields, or
    /// [`SchemaError::IrValidation`] if any structural/type/default/cycle invariant fails.
    pub fn from_json(json: &str) -> Result<Self, SchemaError> {
        let ir: Self = serde_json::from_str(json)?;
        ir.validate()?;
        Ok(ir)
    }

    /// Validates all structural, reference, default-value, and value-type cycle invariants.
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::IrValidation`] describing the first violated invariant.
    pub fn validate(&self) -> Result<(), SchemaError> {
        use std::collections::{HashMap, HashSet};

        /// Helper wrapping an IR validation message into [`SchemaError::IrValidation`].
        fn err(msg: impl Into<String>) -> SchemaError {
            SchemaError::IrValidation {
                message: msg.into(),
            }
        }
        /// Returns `true` for valid non-empty ASCII identifiers (`[A-Za-z_][A-Za-z0-9_]*`).
        fn is_ident(s: &str) -> bool {
            let mut chars = s.chars();
            match chars.next() {
                Some(c) if c.is_ascii_alphabetic() || c == '_' => {}
                _ => return false,
            }
            chars.all(|c| c.is_ascii_alphanumeric() || c == '_')
        }
        /// Distinguishes user-defined IR type kinds for validation checks.
        #[derive(Clone, Copy, PartialEq, Eq)]
        enum Kind {
            /// Integer-backed enum.
            Enum,
            /// Record struct.
            Struct,
            /// Tagged union.
            Union,
        }

        if self.schema_version != SCHEMA_VERSION {
            return Err(err(format!(
                "unsupported schemaVersion '{}' (expected '{SCHEMA_VERSION}')",
                self.schema_version
            )));
        }
        if !is_valid_package_name(&self.package_name) {
            return Err(err(format!("invalid packageName '{}'", self.package_name)));
        }
        if self.env_prefix.is_empty()
            || !self
                .env_prefix
                .bytes()
                .all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b == b'_')
        {
            return Err(err(format!("invalid envPrefix '{}'", self.env_prefix)));
        }
        if !is_valid_app_folder(&self.app_folder) {
            return Err(err(format!("invalid appFolder '{}'", self.app_folder)));
        }

        let mut types: HashMap<&str, Kind> = HashMap::new();
        let mut enum_members: HashMap<&str, HashMap<&str, i32>> = HashMap::new();
        for e in &self.enums {
            if !is_ident(&e.name) || is_builtin_name(&e.name) {
                return Err(err(format!("invalid enum name '{}'", e.name)));
            }
            if types.insert(&e.name, Kind::Enum).is_some() {
                return Err(err(format!("duplicate type '{}'", e.name)));
            }
            let mut by_name = HashMap::new();
            let mut used_vals = HashSet::new();
            for m in &e.members {
                if !is_ident(&m.name) || by_name.insert(m.name.as_str(), m.value).is_some() {
                    return Err(err(format!(
                        "invalid or duplicate enum member '{}.{}'",
                        e.name, m.name
                    )));
                }
                if !used_vals.insert(m.value) {
                    return Err(err(format!(
                        "duplicate discriminant {} in enum '{}'",
                        m.value, e.name
                    )));
                }
            }
            enum_members.insert(&e.name, by_name);
        }
        for s in &self.structs {
            if !is_ident(&s.name) || is_builtin_name(&s.name) {
                return Err(err(format!("invalid struct name '{}'", s.name)));
            }
            if types.insert(&s.name, Kind::Struct).is_some() {
                return Err(err(format!("duplicate type '{}'", s.name)));
            }
        }
        for u in &self.unions {
            if !is_ident(&u.name) || is_builtin_name(&u.name) {
                return Err(err(format!("invalid union name '{}'", u.name)));
            }
            if types.insert(&u.name, Kind::Union).is_some() {
                return Err(err(format!("duplicate type '{}'", u.name)));
            }
        }

        /// Validates a [`TypeRefIr`] recursively against declared types and forbids `Option<Option<T>>`.
        fn check_type(
            ty: &TypeRefIr,
            types: &HashMap<&str, Kind>,
            in_option: bool,
        ) -> Result<(), SchemaError> {
            match ty {
                TypeRefIr::Enum { name } => match types.get(name.as_str()) {
                    Some(Kind::Enum) => Ok(()),
                    _ => Err(err(format!("unknown enum type '{name}'"))),
                },
                TypeRefIr::Struct { name } => match types.get(name.as_str()) {
                    Some(Kind::Struct) => Ok(()),
                    _ => Err(err(format!("unknown struct type '{name}'"))),
                },
                TypeRefIr::Union { name } => match types.get(name.as_str()) {
                    Some(Kind::Union) => Ok(()),
                    _ => Err(err(format!("unknown union type '{name}'"))),
                },
                TypeRefIr::List { element } => check_type(element, types, false),
                TypeRefIr::Map { value } => check_type(value, types, false),
                TypeRefIr::Option { inner } => {
                    if in_option {
                        return Err(err("nested Option<Option<T>> is not allowed"));
                    }
                    check_type(inner, types, true)
                }
                _ => Ok(()),
            }
        }

        /// Validates a [`DefaultValueIr`] against its declared [`TypeRefIr`].
        fn check_default(
            def: &DefaultValueIr,
            ty: &TypeRefIr,
            enum_members: &HashMap<&str, HashMap<&str, i32>>,
        ) -> Result<(), SchemaError> {
            if let TypeRefIr::Option { inner } = ty {
                if matches!(def, DefaultValueIr::None) {
                    return Ok(());
                }
                return check_default(def, inner, enum_members);
            }
            match (def, ty) {
                (DefaultValueIr::Bool(_), TypeRefIr::Bool)
                | (DefaultValueIr::String(_), TypeRefIr::String)
                | (DefaultValueIr::EmptyList, TypeRefIr::List { .. }) => Ok(()),
                (DefaultValueIr::Int(v), TypeRefIr::I32) if i32::try_from(*v).is_ok() => Ok(()),
                (DefaultValueIr::Int(_), TypeRefIr::I64) => Ok(()),
                (DefaultValueIr::Int(v), TypeRefIr::U32) if u32::try_from(*v).is_ok() => Ok(()),
                (DefaultValueIr::Int(v), TypeRefIr::U64) if *v >= 0 => Ok(()),
                (DefaultValueIr::UInt(_), TypeRefIr::U64) => Ok(()),
                (DefaultValueIr::Float(v), TypeRefIr::F32)
                    if v.is_finite() && (*v as f32).is_finite() =>
                {
                    Ok(())
                }
                (DefaultValueIr::Float(v), TypeRefIr::F64) if v.is_finite() => Ok(()),
                (
                    DefaultValueIr::EnumVariant {
                        enum_name,
                        member,
                        int_value,
                    },
                    TypeRefIr::Enum { name },
                ) if enum_name == name => match enum_members
                    .get(enum_name.as_str())
                    .and_then(|m| m.get(member.as_str()))
                {
                    Some(&v) if v == *int_value => Ok(()),
                    _ => Err(err(format!(
                        "invalid enum default '{enum_name}.{member}' = {int_value}"
                    ))),
                },
                _ => Err(err(format!(
                    "default value {def:?} does not match type {ty:?}"
                ))),
            }
        }

        /// Validates field names, types, defaults, and optional forbidden discriminator name.
        fn check_fields(
            fields: &[FieldIr],
            types: &HashMap<&str, Kind>,
            enum_members: &HashMap<&str, HashMap<&str, i32>>,
            forbidden: Option<&str>,
        ) -> Result<(), SchemaError> {
            let mut seen = HashSet::new();
            for f in fields {
                if !is_ident(&f.name) || forbidden == Some(f.name.as_str()) {
                    return Err(err(format!("invalid field or parameter name '{}'", f.name)));
                }
                if !seen.insert(f.name.as_str()) {
                    return Err(err(format!("duplicate field or parameter '{}'", f.name)));
                }
                check_type(&f.ty, types, false)?;
                if let Some(d) = &f.default {
                    check_default(d, &f.ty, enum_members)?;
                }
            }
            Ok(())
        }

        for s in &self.structs {
            check_fields(&s.fields, &types, &enum_members, None)?;
        }
        for u in &self.unions {
            let mut seen_v = HashSet::new();
            for v in &u.variants {
                if !is_ident(&v.name) || !seen_v.insert(v.name.as_str()) {
                    return Err(err(format!(
                        "invalid or duplicate variant '{}.{}'",
                        u.name, v.name
                    )));
                }
                check_fields(&v.fields, &types, &enum_members, Some("kind"))?;
            }
        }

        detect_value_type_cycles(&self.structs, &self.unions).map_err(err)?;

        let mut seen_methods = HashSet::new();
        for m in &self.methods {
            let expected_wire = if m.namespace.is_empty() {
                m.name.clone()
            } else {
                format!("{}.{}", m.namespace, m.name)
            };
            if !is_ident(&m.name)
                || (!m.namespace.is_empty() && !is_ident(&m.namespace))
                || m.wire_name != expected_wire
            {
                return Err(err(format!("invalid method wireName '{}'", m.wire_name)));
            }
            if m.wire_name.starts_with("rpc.") || m.wire_name.starts_with("$/") {
                return Err(err(format!("reserved method prefix '{}'", m.wire_name)));
            }
            if !seen_methods.insert(m.wire_name.as_str()) {
                return Err(err(format!("duplicate method '{}'", m.wire_name)));
            }
            if m.kind == MethodKindIr::Query && m.return_type.is_none() {
                return Err(err(format!(
                    "query '{}' must have a return type",
                    m.wire_name
                )));
            }
            check_fields(&m.params, &types, &enum_members, None)?;
            if let Some(rt) = &m.return_type {
                check_type(rt, &types, false)?;
            }
            if let Some(et) = &m.error_type {
                match types.get(et.as_str()) {
                    Some(Kind::Struct | Kind::Union) => {}
                    _ => {
                        return Err(err(format!(
                            "throws type '{et}' on '{}' must be a struct or union",
                            m.wire_name
                        )));
                    }
                }
            }
        }

        let mut seen_events = HashSet::new();
        for ev in &self.events {
            let expected_topic = if ev.namespace.is_empty() {
                ev.name.clone()
            } else {
                format!("{}.{}", ev.namespace, ev.name)
            };
            if !is_ident(&ev.name)
                || (!ev.namespace.is_empty() && !is_ident(&ev.namespace))
                || ev.topic != expected_topic
            {
                return Err(err(format!("invalid event topic '{}'", ev.topic)));
            }
            if ev.topic.starts_with("rpc.") || ev.topic.starts_with("$/") {
                return Err(err(format!("reserved event prefix '{}'", ev.topic)));
            }
            if !seen_events.insert(ev.topic.as_str()) {
                return Err(err(format!("duplicate event '{}'", ev.topic)));
            }
            check_type(&ev.payload_type, &types, false)?;
        }
        Ok(())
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
    /// Signed integer literal default (`i64::MIN..=i64::MAX`).
    Int(i64),
    /// Unsigned 64-bit integer literal default (`> i64::MAX`).
    #[serde(rename = "uint")]
    UInt(u64),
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

/// Returns `true` when `name` is a non-empty ASCII snake_case identifier (`[a-z_][a-z0-9_]*`).
fn is_valid_package_name(name: &str) -> bool {
    let mut chars = name.chars();
    // Require a leading letter or underscore so generated Python identifiers never start with a digit.
    match chars.next() {
        Some(c) if c.is_ascii_lowercase() || c == '_' => {}
        _ => return false,
    }
    chars.all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '_')
}

/// Returns `true` when `folder` is a safe single-segment directory name across POSIX and Windows.
fn is_valid_app_folder(folder: &str) -> bool {
    if folder.is_empty() || folder == "." || folder == ".." || folder.ends_with('.') {
        return false;
    }
    if !folder
        .chars()
        .all(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.'))
    {
        return false;
    }
    let stem = folder.split('.').next().unwrap_or("").to_ascii_uppercase();
    !matches!(
        stem.as_str(),
        "CON"
            | "PRN"
            | "AUX"
            | "NUL"
            | "COM1"
            | "COM2"
            | "COM3"
            | "COM4"
            | "COM5"
            | "COM6"
            | "COM7"
            | "COM8"
            | "COM9"
            | "LPT1"
            | "LPT2"
            | "LPT3"
            | "LPT4"
            | "LPT5"
            | "LPT6"
            | "LPT7"
            | "LPT8"
            | "LPT9"
    )
}

/// Returns `true` for reserved built-in scalar, reference, and generic type names.
fn is_builtin_name(name: &str) -> bool {
    matches!(
        name,
        "bool"
            | "i32"
            | "i64"
            | "u32"
            | "u64"
            | "f32"
            | "f64"
            | "string"
            | "bytes"
            | "JsonValue"
            | "BlobRef"
            | "TensorRef"
            | "List"
            | "Map"
            | "Option"
    )
}

/// Detects direct and `Option<T>` value-type recursion cycles across structs and unions.
///
/// Heap-indirected containers (`List<T>` and `Map<string, T>`) break infinite value sizes in
/// Rust and C++20, so edges passing through `List` or `Map` are excluded.
fn detect_value_type_cycles(structs: &[StructIr], unions: &[UnionIr]) -> Result<(), String> {
    use std::collections::HashMap;

    /// Collects directly embedded `Struct` / `Union` names through optional wrappers.
    fn collect_value_deps<'a>(ty: &'a TypeRefIr, out: &mut Vec<&'a str>) {
        match ty {
            TypeRefIr::Struct { name } | TypeRefIr::Union { name } => out.push(name.as_str()),
            TypeRefIr::Option { inner } => collect_value_deps(inner, out),
            _ => {}
        }
    }

    let mut graph: HashMap<&str, Vec<&str>> = HashMap::new();
    for s in structs {
        let deps = graph.entry(s.name.as_str()).or_default();
        for f in &s.fields {
            collect_value_deps(&f.ty, deps);
        }
    }
    for u in unions {
        let deps = graph.entry(u.name.as_str()).or_default();
        for v in &u.variants {
            for f in &v.fields {
                collect_value_deps(&f.ty, deps);
            }
        }
    }

    /// 3-color DFS node visit state.
    #[derive(Clone, Copy, PartialEq, Eq)]
    enum Color {
        /// Currently on the active recursion stack.
        Visiting,
        /// Fully explored with no reachable cycle.
        Visited,
    }

    /// Depth-first cycle search recording the minimal cycle chain on back-edges.
    fn dfs<'a>(
        node: &'a str,
        graph: &HashMap<&'a str, Vec<&'a str>>,
        colors: &mut HashMap<&'a str, Color>,
        stack: &mut Vec<&'a str>,
    ) -> Result<(), String> {
        colors.insert(node, Color::Visiting);
        stack.push(node);
        if let Some(deps) = graph.get(node) {
            for &dep in deps {
                match colors.get(dep).copied() {
                    Some(Color::Visiting) => {
                        let start = stack.iter().position(|&n| n == dep).unwrap_or(0);
                        let mut chain: Vec<&str> = stack[start..].to_vec();
                        chain.push(dep);
                        return Err(format!(
                            "recursive value-type cycle detected: {}",
                            chain.join(" -> ")
                        ));
                    }
                    Some(Color::Visited) => {}
                    None => dfs(dep, graph, colors, stack)?,
                }
            }
        }
        stack.pop();
        colors.insert(node, Color::Visited);
        Ok(())
    }

    let mut colors: HashMap<&str, Color> = HashMap::new();
    let mut stack: Vec<&str> = Vec::new();
    let mut nodes: Vec<&str> = graph.keys().copied().collect();
    nodes.sort_unstable();
    for node in nodes {
        if !colors.contains_key(node) {
            dfs(node, &graph, &mut colors, &mut stack)?;
        }
    }
    Ok(())
}
