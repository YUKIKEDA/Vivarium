//! Import resolution, semantic validation, and lowering from [`FileAst`] to [`SchemaIr`].
//!
//! Resolves relative imports via canonical filesystem paths (deduplicating diamonds while
//! rejecting cycles), then performs a two-pass lowering so types may reference one another
//! regardless of declaration or import order.

use std::collections::{HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};

use crate::ast::{
    EnumAst, EventAst, FieldAst, FileAst, ItemAst, LiteralAst, MethodAst, MethodKindAst, StructAst,
    TypeExprAst, UnionAst,
};
use crate::config::ProjectConfig;
use crate::error::{SchemaError, Span};
use crate::ir::{
    DefaultValueIr, EnumIr, EnumMemberIr, EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr,
    StructIr, TypeRefIr, UnionIr, UnionVariantIr, SCHEMA_VERSION,
};
use crate::parser::parse_file;

/// Discriminates user-defined type declarations in the global symbol table.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum UserTypeKind {
    /// Integer-backed `enum`.
    Enum,
    /// Record `struct`.
    Struct,
    /// Tagged `union`.
    Union,
}

/// Parsed AST paired with the canonical (or virtual) path used in validation diagnostics.
struct LoadedFile {
    /// Canonical filesystem path on disk, or the caller-supplied virtual path for in-memory parses.
    path: PathBuf,
    /// Parsed declarations from `path`.
    ast: FileAst,
}

/// Loads a `.viv` schema and all transitive `import`s using metadata from `vivarium.toml`.
///
/// # Errors
///
/// Returns [`SchemaError::Io`], [`SchemaError::ConfigParse`], or
/// [`SchemaError::ConfigValidation`] if reading or validating `config_path` fails, and any
/// syntax, import-cycle, or semantic validation error from [`load_schema`].
pub fn load_project_schema(config_path: &Path) -> Result<(ProjectConfig, SchemaIr), SchemaError> {
    let cfg = ProjectConfig::load(config_path)?;
    let schema_path = cfg.resolve_schema_path(config_path);
    let ir = load_schema(
        &schema_path,
        &cfg.package.name,
        &cfg.package.resolved_env_prefix(),
        &cfg.package.resolved_app_folder(),
    )?;
    Ok((cfg, ir))
}

/// Loads, parses, resolves relative imports, and validates a `.viv` schema file into [`SchemaIr`].
///
/// Duplicate diamond imports are deduplicated by canonical filesystem path.
///
/// # Errors
///
/// Returns [`SchemaError::Io`] if any referenced file cannot be opened or canonicalized,
/// [`SchemaError::ImportCycle`] if circular imports exist, [`SchemaError::Syntax`] on
/// lexer/parser failures, or [`SchemaError::Validation`] on type/name/default violations.
pub fn load_schema(
    entry_path: &Path,
    package_name: &str,
    env_prefix: &str,
    app_folder: &str,
) -> Result<SchemaIr, SchemaError> {
    let canonical_entry = fs::canonicalize(entry_path).map_err(|source| SchemaError::Io {
        path: entry_path.to_path_buf(),
        source,
    })?;
    let root_dir = canonical_entry
        .parent()
        .unwrap_or_else(|| Path::new("."))
        .to_path_buf();
    let mut loaded = Vec::new();
    let mut visited = HashSet::new();
    let mut stack = Vec::new();
    load_recursive(
        &canonical_entry,
        &root_dir,
        &mut loaded,
        &mut visited,
        &mut stack,
    )?;
    validate_and_lower(loaded, package_name, env_prefix, app_folder)
}

/// Parses and validates an in-memory `.viv` schema string without resolving filesystem imports.
///
/// # Errors
///
/// Returns [`SchemaError::Syntax`] on malformed tokens or grammar, or
/// [`SchemaError::Validation`] if the input contains `import` declarations or fails type,
/// duplicate-symbol, or default-value checks.
pub fn parse_schema_str(
    input: &str,
    virtual_path: &Path,
    package_name: &str,
    env_prefix: &str,
    app_folder: &str,
) -> Result<SchemaIr, SchemaError> {
    let ast = parse_file(input, virtual_path)?;
    if let Some(imp) = ast.imports.first() {
        return Err(SchemaError::Validation {
            path: virtual_path.to_path_buf(),
            span: imp.span,
            message: "imports are not supported when parsing an in-memory schema string"
                .to_string(),
        });
    }
    validate_and_lower(
        vec![LoadedFile {
            path: virtual_path.to_path_buf(),
            ast,
        }],
        package_name,
        env_prefix,
        app_folder,
    )
}

/// Lexically normalizes `path` by resolving `.` and `..` without touching the filesystem.
fn normalize_lexical(path: &Path) -> PathBuf {
    use std::path::Component;
    let mut out = PathBuf::new();
    for comp in path.components() {
        match comp {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            other => out.push(other.as_os_str()),
        }
    }
    out
}

/// Recursively loads `path` and its relative imports in post-order, confining imports to `root_dir`.
///
/// Uses `stack` (active DFS ancestors) to report exact import cycles and `visited` (completed
/// canonical paths) to deduplicate diamond imports.
fn load_recursive(
    path: &Path,
    root_dir: &Path,
    loaded: &mut Vec<LoadedFile>,
    visited: &mut HashSet<PathBuf>,
    stack: &mut Vec<PathBuf>,
) -> Result<(), SchemaError> {
    let canonical = fs::canonicalize(path).map_err(|source| SchemaError::Io {
        path: path.to_path_buf(),
        source,
    })?;
    if !canonical.starts_with(root_dir) {
        return Err(SchemaError::Validation {
            path: path.to_path_buf(),
            span: Span::new(1, 1),
            message: format!(
                "import '{}' escapes schema root directory '{}'",
                path.display(),
                root_dir.display()
            ),
        });
    }
    // Check active recursion stack before `visited` so back-edges report the minimal cycle slice.
    if let Some(pos) = stack.iter().position(|p| p == &canonical) {
        let mut chain: Vec<String> = stack[pos..]
            .iter()
            .map(|p| p.display().to_string())
            .collect();
        chain.push(canonical.display().to_string());
        return Err(SchemaError::ImportCycle {
            cycle: chain.join(" -> "),
        });
    }
    if visited.contains(&canonical) {
        return Ok(());
    }

    let text = fs::read_to_string(&canonical).map_err(|source| SchemaError::Io {
        path: canonical.clone(),
        source,
    })?;
    let ast = parse_file(&text, &canonical)?;
    let parent = canonical.parent().unwrap_or_else(|| Path::new("."));

    stack.push(canonical.clone());
    for imp in &ast.imports {
        let imp_path = Path::new(&imp.path);
        if imp_path.is_absolute() {
            return Err(SchemaError::Validation {
                path: canonical.clone(),
                span: imp.span,
                message: format!("absolute import path '{}' is not allowed", imp.path),
            });
        }
        // Reject lexically escaping imports before canonicalizing so external paths are never probed.
        let joined = parent.join(imp_path);
        let lexical = normalize_lexical(&joined);
        if !lexical.starts_with(root_dir) {
            return Err(SchemaError::Validation {
                path: canonical.clone(),
                span: imp.span,
                message: format!("import '{}' escapes schema root directory", imp.path),
            });
        }
        load_recursive(&joined, root_dir, loaded, visited, stack)?;
    }
    stack.pop();

    visited.insert(canonical.clone());
    loaded.push(LoadedFile {
        path: canonical,
        ast,
    });
    Ok(())
}

/// Validates declarations across all loaded files and lowers them into normalized [`SchemaIr`].
fn validate_and_lower(
    files: Vec<LoadedFile>,
    package_name: &str,
    env_prefix: &str,
    app_folder: &str,
) -> Result<SchemaIr, SchemaError> {
    let mut type_kinds: HashMap<String, (UserTypeKind, PathBuf, Span)> = HashMap::new();
    let mut enum_members: HashMap<String, HashMap<String, i32>> = HashMap::new();
    let mut enum_decls: Vec<(PathBuf, EnumAst)> = Vec::new();
    let mut struct_decls: Vec<(PathBuf, StructAst)> = Vec::new();
    let mut union_decls: Vec<(PathBuf, UnionAst)> = Vec::new();
    let mut method_decls: Vec<(PathBuf, String, MethodAst)> = Vec::new();
    let mut event_decls: Vec<(PathBuf, String, EventAst)> = Vec::new();
    // BTreeMap keeps serialized `namespaceDocs` keys deterministically ordered.
    let mut namespace_docs = std::collections::BTreeMap::new();

    // Pass 1: register every user-defined type and enum member map up front so forward
    // references across structs, unions, methods, and events resolve regardless of order.
    for file in files {
        for item in file.ast.items {
            match item {
                ItemAst::Enum(e) => {
                    register_type(
                        &mut type_kinds,
                        &e.name,
                        UserTypeKind::Enum,
                        &file.path,
                        e.span,
                    )?;
                    let map = collect_enum_members(&e, &file.path)?;
                    enum_members.insert(e.name.clone(), map);
                    enum_decls.push((file.path.clone(), e));
                }
                ItemAst::Struct(s) => {
                    register_type(
                        &mut type_kinds,
                        &s.name,
                        UserTypeKind::Struct,
                        &file.path,
                        s.span,
                    )?;
                    struct_decls.push((file.path.clone(), s));
                }
                ItemAst::Union(u) => {
                    register_type(
                        &mut type_kinds,
                        &u.name,
                        UserTypeKind::Union,
                        &file.path,
                        u.span,
                    )?;
                    union_decls.push((file.path.clone(), u));
                }
                ItemAst::Namespace(ns) => {
                    // Retain the first doc comment seen when a namespace is split across imports.
                    if let Some(doc) = ns.summary {
                        namespace_docs.entry(ns.name.clone()).or_insert(doc);
                    }
                    for m in ns.methods {
                        method_decls.push((file.path.clone(), ns.name.clone(), m));
                    }
                    for ev in ns.events {
                        event_decls.push((file.path.clone(), ns.name.clone(), ev));
                    }
                }
                ItemAst::Method(m) => {
                    method_decls.push((file.path.clone(), String::new(), m));
                }
                ItemAst::Event(ev) => {
                    event_decls.push((file.path.clone(), String::new(), ev));
                }
            }
        }
    }

    // Pass 2: lower declarations, resolve type references, and validate defaults/constraints.
    let mut enums = Vec::new();
    for (path, e) in enum_decls {
        let map = &enum_members[&e.name];
        let members = e
            .members
            .into_iter()
            .map(|m| EnumMemberIr {
                value: map[&m.name],
                name: m.name,
                summary: m.summary,
            })
            .collect();
        let _ = path;
        enums.push(EnumIr {
            name: e.name,
            summary: e.summary,
            members,
        });
    }

    let first_type_loc = struct_decls
        .first()
        .map(|(p, s)| (p.clone(), s.span))
        .or_else(|| union_decls.first().map(|(p, u)| (p.clone(), u.span)))
        .unwrap_or_else(|| (PathBuf::from("<schema>"), Span::new(1, 1)));

    let mut structs = Vec::new();
    for (path, s) in struct_decls {
        let fields = lower_fields(&s.fields, &type_kinds, &enum_members, &path, None)?;
        structs.push(StructIr {
            name: s.name,
            summary: s.summary,
            fields,
        });
    }

    let mut unions = Vec::new();
    for (path, u) in union_decls {
        let mut seen_variants = HashSet::new();
        let mut variants = Vec::new();
        for v in u.variants {
            if !seen_variants.insert(v.name.clone()) {
                return Err(SchemaError::Validation {
                    path,
                    span: v.span,
                    message: format!("duplicate variant '{}' in union '{}'", v.name, u.name),
                });
            }
            // Tagged unions serialize as `{"kind":"<Variant>", ...}`, so forbid colliding field names.
            let fields = lower_fields(&v.fields, &type_kinds, &enum_members, &path, Some("kind"))?;
            variants.push(UnionVariantIr {
                name: v.name,
                summary: v.summary,
                fields,
            });
        }
        unions.push(UnionIr {
            name: u.name,
            summary: u.summary,
            variants,
        });
    }

    let mut seen_methods = HashSet::new();
    let mut methods = Vec::new();
    for (path, ns, m) in method_decls {
        let wire_name = if ns.is_empty() {
            m.name.clone()
        } else {
            format!("{ns}.{}", m.name)
        };
        // `rpc.*` and `$/*` are reserved for built-in protocol messages (handshake, tx, cancel).
        if wire_name.starts_with("rpc.") || wire_name.starts_with("$/") {
            return Err(SchemaError::Validation {
                path,
                span: m.span,
                message: format!("method '{wire_name}' uses reserved prefix 'rpc.' or '$/'"),
            });
        }
        if !seen_methods.insert(wire_name.clone()) {
            return Err(SchemaError::Validation {
                path,
                span: m.span,
                message: format!("duplicate method '{wire_name}'"),
            });
        }
        let kind = match m.kind {
            MethodKindAst::Command => MethodKindIr::Command,
            MethodKindAst::Query => MethodKindIr::Query,
        };
        if kind == MethodKindIr::Query && m.return_type.is_none() {
            return Err(SchemaError::Validation {
                path,
                span: m.span,
                message: format!("query '{wire_name}' must declare a return type"),
            });
        }
        let params = lower_fields(&m.params, &type_kinds, &enum_members, &path, None)?;
        let return_type = match &m.return_type {
            Some(t) => Some(resolve_type(t, &type_kinds, &path)?),
            None => None,
        };
        // Typed error payloads are encoded as JSON objects in `error.data`, so only structs/unions qualify.
        let error_type = match m.throws_type {
            Some((err_name, err_span)) => match type_kinds.get(&err_name) {
                Some((UserTypeKind::Struct | UserTypeKind::Union, _, _)) => Some(err_name),
                Some((UserTypeKind::Enum, _, _)) => {
                    return Err(SchemaError::Validation {
                        path,
                        span: err_span,
                        message: format!(
                            "throws type '{err_name}' must be a struct or union, not an enum"
                        ),
                    });
                }
                None => {
                    return Err(SchemaError::Validation {
                        path,
                        span: err_span,
                        message: format!("unknown throws error type '{err_name}'"),
                    });
                }
            },
            None => None,
        };
        methods.push(MethodIr {
            wire_name,
            namespace: ns,
            name: m.name,
            kind,
            summary: m.summary,
            params,
            return_type,
            error_type,
        });
    }

    let mut seen_events = HashSet::new();
    let mut events = Vec::new();
    for (path, ns, ev) in event_decls {
        let topic = if ns.is_empty() {
            ev.name.clone()
        } else {
            format!("{ns}.{}", ev.name)
        };
        if topic.starts_with("rpc.") || topic.starts_with("$/") {
            return Err(SchemaError::Validation {
                path,
                span: ev.span,
                message: format!("event '{topic}' uses reserved prefix 'rpc.' or '$/'"),
            });
        }
        if !seen_events.insert(topic.clone()) {
            return Err(SchemaError::Validation {
                path,
                span: ev.span,
                message: format!("duplicate event '{topic}'"),
            });
        }
        let payload_type = resolve_type(&ev.payload_type, &type_kinds, &path)?;
        events.push(EventIr {
            topic,
            namespace: ns,
            name: ev.name,
            summary: ev.summary,
            payload_type,
        });
    }

    if let Err(cycle_msg) = detect_value_type_cycles(&structs, &unions) {
        let (path, span) = first_type_loc;
        return Err(SchemaError::Validation {
            path,
            span,
            message: cycle_msg,
        });
    }

    Ok(SchemaIr {
        schema_version: SCHEMA_VERSION.to_string(),
        package_name: package_name.to_string(),
        env_prefix: env_prefix.to_string(),
        app_folder: app_folder.to_string(),
        enums,
        structs,
        unions,
        methods,
        events,
        namespace_docs,
    })
}

/// Detects direct and `Option<T>` value-type recursion cycles across structs and unions.
///
/// Heap-indirected containers (`List<T>` and `Map<string, T>`) break infinite value sizes in
/// Rust and C++20, so edges passing through `List` or `Map` are excluded.
pub(crate) fn detect_value_type_cycles(
    structs: &[StructIr],
    unions: &[UnionIr],
) -> Result<(), String> {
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

/// Returns `true` for reserved built-in scalar, reference, and generic type names.
pub(crate) fn is_builtin_name(name: &str) -> bool {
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

/// Inserts a user-defined type into `map`, rejecting built-in shadowing and duplicates.
fn register_type(
    map: &mut HashMap<String, (UserTypeKind, PathBuf, Span)>,
    name: &str,
    kind: UserTypeKind,
    path: &Path,
    span: Span,
) -> Result<(), SchemaError> {
    if is_builtin_name(name) {
        return Err(SchemaError::Validation {
            path: path.to_path_buf(),
            span,
            message: format!("cannot redeclare built-in type '{name}'"),
        });
    }
    if map.contains_key(name) {
        return Err(SchemaError::Validation {
            path: path.to_path_buf(),
            span,
            message: format!("duplicate type declaration '{name}'"),
        });
    }
    map.insert(name.to_string(), (kind, path.to_path_buf(), span));
    Ok(())
}

/// Resolves explicit and auto-incremented enum discriminants into a member-to-`i32` lookup table.
///
/// Tracks `next_val` as `i64` so incrementing past `i32::MAX` reports a clean validation error
/// instead of silently wrapping.
fn collect_enum_members(e: &EnumAst, path: &Path) -> Result<HashMap<String, i32>, SchemaError> {
    let mut by_name = HashMap::new();
    let mut used_values = HashSet::new();
    let mut next_val: i64 = 0;

    for m in &e.members {
        if by_name.contains_key(&m.name) {
            return Err(SchemaError::Validation {
                path: path.to_path_buf(),
                span: m.span,
                message: format!("duplicate member '{}' in enum '{}'", m.name, e.name),
            });
        }
        let raw = m.value.unwrap_or(i128::from(next_val));
        let value = i32::try_from(raw).map_err(|_| SchemaError::Validation {
            path: path.to_path_buf(),
            span: m.span,
            message: format!("enum value {raw} for '{}.{}' overflows i32", e.name, m.name),
        })?;
        if !used_values.insert(value) {
            return Err(SchemaError::Validation {
                path: path.to_path_buf(),
                span: m.span,
                message: format!(
                    "duplicate enum discriminant {value} for '{}.{}'",
                    e.name, m.name
                ),
            });
        }
        by_name.insert(m.name.clone(), value);
        next_val = i64::from(value) + 1;
    }
    Ok(by_name)
}

/// Lowers and validates a slice of struct fields, union variant fields, or method parameters.
///
/// When `forbidden_name` is `Some("kind")`, rejects fields that collide with union tagging.
fn lower_fields(
    fields: &[FieldAst],
    type_kinds: &HashMap<String, (UserTypeKind, PathBuf, Span)>,
    enum_members: &HashMap<String, HashMap<String, i32>>,
    path: &Path,
    forbidden_name: Option<&str>,
) -> Result<Vec<FieldIr>, SchemaError> {
    let mut seen = HashSet::new();
    let mut out = Vec::with_capacity(fields.len());
    for f in fields {
        if forbidden_name == Some(f.name.as_str()) {
            return Err(SchemaError::Validation {
                path: path.to_path_buf(),
                span: f.span,
                message: format!(
                    "field name '{}' is reserved as the union discriminator",
                    f.name
                ),
            });
        }
        if !seen.insert(f.name.clone()) {
            return Err(SchemaError::Validation {
                path: path.to_path_buf(),
                span: f.span,
                message: format!("duplicate field or parameter '{}'", f.name),
            });
        }
        let ty = resolve_type(&f.ty, type_kinds, path)?;
        let default = match &f.default {
            Some(lit) => Some(validate_default(lit, &ty, enum_members, path)?),
            None => None,
        };
        out.push(FieldIr {
            name: f.name.clone(),
            ty,
            default,
            summary: f.summary.clone(),
        });
    }
    Ok(out)
}

/// Resolves a syntactic [`TypeExprAst`] into a validated [`TypeRefIr`].
fn resolve_type(
    ast: &TypeExprAst,
    type_kinds: &HashMap<String, (UserTypeKind, PathBuf, Span)>,
    path: &Path,
) -> Result<TypeRefIr, SchemaError> {
    match ast {
        TypeExprAst::Named { name, span } => match name.as_str() {
            "bool" => Ok(TypeRefIr::Bool),
            "i32" => Ok(TypeRefIr::I32),
            "i64" => Ok(TypeRefIr::I64),
            "u32" => Ok(TypeRefIr::U32),
            "u64" => Ok(TypeRefIr::U64),
            "f32" => Ok(TypeRefIr::F32),
            "f64" => Ok(TypeRefIr::F64),
            "string" => Ok(TypeRefIr::String),
            "bytes" => Ok(TypeRefIr::Bytes),
            "JsonValue" => Ok(TypeRefIr::JsonValue),
            "BlobRef" => Ok(TypeRefIr::BlobRef),
            "TensorRef" => Ok(TypeRefIr::TensorRef),
            _ => match type_kinds.get(name) {
                Some((UserTypeKind::Enum, _, _)) => Ok(TypeRefIr::Enum { name: name.clone() }),
                Some((UserTypeKind::Struct, _, _)) => Ok(TypeRefIr::Struct { name: name.clone() }),
                Some((UserTypeKind::Union, _, _)) => Ok(TypeRefIr::Union { name: name.clone() }),
                None => Err(SchemaError::Validation {
                    path: path.to_path_buf(),
                    span: *span,
                    message: format!("unknown type '{name}'"),
                }),
            },
        },
        TypeExprAst::List { element, .. } => Ok(TypeRefIr::List {
            element: Box::new(resolve_type(element, type_kinds, path)?),
        }),
        TypeExprAst::Map { key, value, .. } => {
            let key_ty = resolve_type(key, type_kinds, path)?;
            // JSON objects only support string keys, so enforce `string` across all targets.
            if key_ty != TypeRefIr::String {
                return Err(SchemaError::Validation {
                    path: path.to_path_buf(),
                    span: key.span(),
                    message: "Map key type must be 'string'".to_string(),
                });
            }
            Ok(TypeRefIr::Map {
                value: Box::new(resolve_type(value, type_kinds, path)?),
            })
        }
        TypeExprAst::Option { inner, span } => {
            let inner_ty = resolve_type(inner, type_kinds, path)?;
            // Double optionality collapses to `null` on JSON and cannot round-trip faithfully.
            if matches!(inner_ty, TypeRefIr::Option { .. }) {
                return Err(SchemaError::Validation {
                    path: path.to_path_buf(),
                    span: *span,
                    message: "nested Option<Option<T>> is not supported".to_string(),
                });
            }
            Ok(TypeRefIr::Option {
                inner: Box::new(inner_ty),
            })
        }
    }
}

/// Type-checks and lowers a field/parameter default literal against the resolved [`TypeRefIr`].
fn validate_default(
    lit: &LiteralAst,
    ty: &TypeRefIr,
    enum_members: &HashMap<String, HashMap<String, i32>>,
    path: &Path,
) -> Result<DefaultValueIr, SchemaError> {
    // Unwrap Option<T>: `none`/`null` is valid directly; any other literal validates against `T`.
    if let TypeRefIr::Option { inner } = ty {
        if matches!(lit, LiteralAst::None(_)) {
            return Ok(DefaultValueIr::None);
        }
        return validate_default(lit, inner, enum_members, path);
    }

    match (lit, ty) {
        (LiteralAst::Bool(b, _), TypeRefIr::Bool) => Ok(DefaultValueIr::Bool(*b)),
        (LiteralAst::Int(v, span), TypeRefIr::I32) => {
            let narrowed = i32::try_from(*v).map_err(|_| SchemaError::Validation {
                path: path.to_path_buf(),
                span: *span,
                message: format!("default value {v} out of range for i32"),
            })?;
            Ok(DefaultValueIr::Int(i64::from(narrowed)))
        }
        (LiteralAst::Int(v, span), TypeRefIr::I64) => {
            let narrowed = i64::try_from(*v).map_err(|_| SchemaError::Validation {
                path: path.to_path_buf(),
                span: *span,
                message: format!("default value {v} out of range for i64"),
            })?;
            Ok(DefaultValueIr::Int(narrowed))
        }
        (LiteralAst::Int(v, span), TypeRefIr::U32) => {
            let narrowed = u32::try_from(*v).map_err(|_| SchemaError::Validation {
                path: path.to_path_buf(),
                span: *span,
                message: format!("default value {v} out of range for u32"),
            })?;
            Ok(DefaultValueIr::Int(i64::from(narrowed)))
        }
        (LiteralAst::Int(v, span), TypeRefIr::U64) => {
            if *v < 0 {
                return Err(SchemaError::Validation {
                    path: path.to_path_buf(),
                    span: *span,
                    message: format!("default value {v} cannot be negative for u64"),
                });
            }
            let narrowed = u64::try_from(*v).map_err(|_| SchemaError::Validation {
                path: path.to_path_buf(),
                span: *span,
                message: format!("default value {v} out of range for u64"),
            })?;
            if let Ok(signed) = i64::try_from(narrowed) {
                Ok(DefaultValueIr::Int(signed))
            } else {
                Ok(DefaultValueIr::UInt(narrowed))
            }
        }
        (LiteralAst::Int(v, _), TypeRefIr::F32 | TypeRefIr::F64) => {
            Ok(DefaultValueIr::Float(*v as f64))
        }
        (LiteralAst::Float(v, _), TypeRefIr::F32 | TypeRefIr::F64) => Ok(DefaultValueIr::Float(*v)),
        (LiteralAst::String(s, _), TypeRefIr::String) => Ok(DefaultValueIr::String(s.clone())),
        (LiteralAst::EmptyList(_), TypeRefIr::List { .. }) => Ok(DefaultValueIr::EmptyList),
        (
            LiteralAst::EnumVariant {
                enum_name,
                member,
                span,
            },
            TypeRefIr::Enum { name },
        ) => {
            if enum_name != name {
                return Err(SchemaError::Validation {
                    path: path.to_path_buf(),
                    span: *span,
                    message: format!(
                        "default enum '{enum_name}' does not match field type '{name}'"
                    ),
                });
            }
            let members = enum_members
                .get(enum_name)
                .ok_or_else(|| SchemaError::Validation {
                    path: path.to_path_buf(),
                    span: *span,
                    message: format!("unknown enum '{enum_name}'"),
                })?;
            let int_value = *members.get(member).ok_or_else(|| SchemaError::Validation {
                path: path.to_path_buf(),
                span: *span,
                message: format!("unknown member '{member}' on enum '{enum_name}'"),
            })?;
            Ok(DefaultValueIr::EnumVariant {
                enum_name: enum_name.clone(),
                member: member.clone(),
                int_value,
            })
        }
        (other, _) => {
            let span = match other {
                LiteralAst::Bool(_, s)
                | LiteralAst::Int(_, s)
                | LiteralAst::Float(_, s)
                | LiteralAst::String(_, s)
                | LiteralAst::None(s)
                | LiteralAst::EmptyList(s)
                | LiteralAst::EnumVariant { span: s, .. } => *s,
            };
            Err(SchemaError::Validation {
                path: path.to_path_buf(),
                span,
                message: format!("default literal does not match expected type {ty:?}"),
            })
        }
    }
}
