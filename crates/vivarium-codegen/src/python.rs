//! Python 3.11+ guest SDK code generator.
//!
//! Emits a zero-PyPI-dependency installable package (`pyproject.toml`, `py.typed`, embedded runtime
//! templates `_errors.py`, `_shm.py`, `_runtime.py`, generated `_models.py`, `__init__.py`, and
//! PEP 561 stub file `__init__.pyi`) supporting both synchronous and `asyncio` clients.

use std::collections::{BTreeMap, HashSet};
use std::fmt::Write as _;

use vivarium_schema::{
    DefaultValueIr, EnumIr, EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr,
    TypeRefIr, UnionIr,
};

use crate::naming::{py_string_literal, python_ident, to_pascal_case, GeneratedFile};
use crate::CodegenError;

/// Static Python template implementing the Vivarium exception hierarchy.
const ERRORS_PY: &str = include_str!("../templates/python/_errors.py");
/// Static Python template implementing shared-memory `BlobRef`/`TensorRef` and NumPy/DLPack views.
const SHM_PY: &str = include_str!("../templates/python/_shm.py");
/// Static Python template implementing IPC transport, session discovery, and transaction contexts.
const RUNTIME_PY: &str = include_str!("../templates/python/_runtime.py");

/// Generates a complete, zero-PyPI-dependency Python 3.11+ guest SDK package.
pub fn generate_python_sdk(ir: &SchemaIr) -> Result<Vec<GeneratedFile>, CodegenError> {
    let pkg = &ir.package_name;
    // Normalize PEP 503 distribution name with hyphens while keeping the import package name intact.
    let pyproject = format!(
        "[build-system]\nrequires = [\"setuptools>=61\"]\nbuild-backend = \"setuptools.build_meta\"\n\n\
         [project]\nname = \"{}\"\nversion = \"0.1.0\"\nrequires-python = \">=3.11\"\ndependencies = []\n\n\
         [tool.setuptools.packages.find]\ninclude = [\"{}*\"]\n",
        pkg.replace('_', "-"),
        pkg
    );

    let models_py = emit_models_py(ir);
    let init_py = emit_init_py(ir);
    let init_pyi = emit_init_pyi(ir);

    Ok(vec![
        GeneratedFile {
            relative_path: "pyproject.toml".to_string(),
            content: pyproject,
        },
        GeneratedFile {
            relative_path: format!("{pkg}/py.typed"),
            content: String::new(),
        },
        GeneratedFile {
            relative_path: format!("{pkg}/_errors.py"),
            content: ERRORS_PY.to_string(),
        },
        GeneratedFile {
            relative_path: format!("{pkg}/_shm.py"),
            content: SHM_PY.to_string(),
        },
        GeneratedFile {
            relative_path: format!("{pkg}/_runtime.py"),
            content: RUNTIME_PY.to_string(),
        },
        GeneratedFile {
            relative_path: format!("{pkg}/_models.py"),
            content: models_py,
        },
        GeneratedFile {
            relative_path: format!("{pkg}/__init__.py"),
            content: init_py,
        },
        GeneratedFile {
            relative_path: format!("{pkg}/__init__.pyi"),
            content: init_pyi,
        },
    ])
}

/// Emits `<pkg>/_models.py` containing enums, dataclass records, tagged unions, and domain errors.
fn emit_models_py(ir: &SchemaIr) -> String {
    let mut out = String::new();
    let _ = writeln!(
        out,
        "\"\"\"Generated data models for `{}`.\"\"\"",
        ir.package_name
    );
    let _ = writeln!(out);
    let _ = writeln!(out, "from __future__ import annotations");
    let _ = writeln!(out);
    // Compute exact minimal imports so `ruff`/`pyflakes` report zero unused imports in generated code.
    let uses_bytes = ir
        .structs
        .iter()
        .any(|s| s.fields.iter().any(|f| ty_uses_bytes(&f.ty)))
        || ir.unions.iter().any(|u| {
            u.variants
                .iter()
                .any(|v| v.fields.iter().any(|f| ty_uses_bytes(&f.ty)))
        });
    let uses_blob = ir
        .structs
        .iter()
        .any(|s| s.fields.iter().any(|f| ty_uses_blob(&f.ty)))
        || ir.unions.iter().any(|u| {
            u.variants
                .iter()
                .any(|v| v.fields.iter().any(|f| ty_uses_blob(&f.ty)))
        });
    let uses_tensor = ir
        .structs
        .iter()
        .any(|s| s.fields.iter().any(|f| ty_uses_tensor(&f.ty)))
        || ir.unions.iter().any(|u| {
            u.variants
                .iter()
                .any(|v| v.fields.iter().any(|f| ty_uses_tensor(&f.ty)))
        });
    let uses_list_default = ir.structs.iter().any(|s| {
        s.fields
            .iter()
            .any(|f| matches!(f.default, Some(DefaultValueIr::EmptyList)))
    }) || ir.unions.iter().any(|u| {
        u.variants.iter().any(|v| {
            v.fields
                .iter()
                .any(|f| matches!(f.default, Some(DefaultValueIr::EmptyList)))
        })
    });
    let uses_enum = !ir.enums.is_empty();
    let uses_literal = !ir.unions.is_empty();
    let uses_domain_err = ir.methods.iter().any(|m| m.error_type.is_some());

    if uses_bytes {
        let _ = writeln!(out, "import base64");
    }
    if uses_list_default {
        let _ = writeln!(out, "from dataclasses import dataclass, field");
    } else if !ir.structs.is_empty() || !ir.unions.is_empty() {
        let _ = writeln!(out, "from dataclasses import dataclass");
    }
    if uses_enum {
        let _ = writeln!(out, "from enum import IntEnum");
    }
    if uses_literal {
        let _ = writeln!(out, "from typing import Any, Literal");
    } else {
        let _ = writeln!(out, "from typing import Any");
    }
    let _ = writeln!(out);
    if uses_domain_err {
        let _ = writeln!(out, "from ._errors import VivariumDomainError");
    }
    let mut shm_imports = Vec::new();
    if uses_blob {
        shm_imports.push("BlobRef");
    }
    if uses_tensor {
        shm_imports.push("TensorRef");
    }
    if !shm_imports.is_empty() {
        let _ = writeln!(out, "from ._shm import {}", shm_imports.join(", "));
    }

    for e in &ir.enums {
        let _ = writeln!(out);
        emit_enum(&mut out, e);
    }

    for s in &ir.structs {
        let _ = writeln!(out);
        emit_struct(&mut out, s);
    }

    for u in &ir.unions {
        let _ = writeln!(out);
        emit_union(&mut out, u);
    }

    // Typed domain exception wrappers for every referenced `throws` type.
    let mut error_types: Vec<String> = ir
        .methods
        .iter()
        .filter_map(|m| m.error_type.clone())
        .collect();
    error_types.sort();
    error_types.dedup();
    for err_name in error_types {
        // Tagged unions expose module-level `<Name>_from_wire` functions, whereas structs use a classmethod.
        let is_union = ir.unions.iter().any(|u| u.name == err_name);
        let decoder = if is_union {
            format!("{err_name}_from_wire(data)")
        } else {
            format!("{err_name}.from_wire(data)")
        };
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class {err_name}Error(VivariumDomainError):");
        let _ = writeln!(
            out,
            "    \"\"\"Typed domain error wrapping `{err_name}`.\"\"\""
        );
        let _ = writeln!(out);
        let _ = writeln!(
            out,
            "    def __init__(self, message: str, detail: {err_name}, data: Any = None) -> None:"
        );
        let _ = writeln!(out, "        super().__init__(message, detail, data)");
        let _ = writeln!(out, "        self.detail: {err_name} = detail");
        let _ = writeln!(out);
        let _ = writeln!(out, "    @classmethod");
        let _ = writeln!(
            out,
            "    def from_rpc(cls, message: str, data: Any) -> {err_name}Error:"
        );
        let _ = writeln!(
            out,
            "        \"\"\"Constructs this exception from a JSON-RPC error payload.\n\n\
             \x20       Args:\n\
             \x20           message: Human-readable RPC error message.\n\
             \x20           data: Raw ``error.data`` dictionary matching ``{err_name}``.\n\n\
             \x20       Returns:\n\
             \x20           Initialized ``{err_name}Error`` wrapping the decoded detail.\n\
             \x20       \"\"\""
        );
        let _ = writeln!(out, "        return cls(message, {decoder}, data)");
    }

    out
}

/// Emits a Python `IntEnum` class preserving integer wire values.
fn emit_enum(out: &mut String, e: &EnumIr) {
    let _ = writeln!(out);
    let _ = writeln!(out, "class {}(IntEnum):", e.name);
    let summary = doc_sentence(
        e.summary.as_deref(),
        &format!("Integer enumeration `{}`.", e.name),
    );
    emit_docstring(out, &summary, "    ");
    if e.members.is_empty() {
        let _ = writeln!(out, "    pass");
        return;
    }
    for m in &e.members {
        if let Some(mdoc) = &m.summary {
            let first = mdoc.lines().next().unwrap_or("").trim();
            if !first.is_empty() {
                let _ = writeln!(out, "    # {first}");
            }
        }
        let _ = writeln!(out, "    {} = {}", m.name, m.value);
    }
}

/// Deterministic per-scope Python identifier allocator preventing collisions with reserved
/// names or previously emitted identifiers (for example `on_progress` and `on_progress_`).
struct PyIdentScope {
    /// Set of Python identifiers already reserved or emitted in this scope.
    used: HashSet<String>,
}

impl PyIdentScope {
    /// Initializes a scope pre-seeded with `reserved` identifiers.
    fn with_reserved(reserved: &[&str]) -> Self {
        Self {
            used: reserved.iter().map(|s| (*s).to_string()).collect(),
        }
    }

    /// Sanitizes `raw` via `python_ident` and appends `_` until unique in this scope.
    fn alloc(&mut self, raw: &str) -> String {
        let mut cand = python_ident(raw);
        while !self.used.insert(cand.clone()) {
            cand.push('_');
        }
        cand
    }

    /// Appends `_` to a pre-formatted identifier until unique in this scope.
    fn alloc_raw(&mut self, base: String) -> String {
        let mut cand = base;
        while !self.used.insert(cand.clone()) {
            cand.push('_');
        }
        cand
    }
}

/// Maps each field wire name to a collision-free Python attribute identifier.
fn alloc_field_names(fields: &[FieldIr], reserved: &[&str]) -> BTreeMap<String, String> {
    let mut scope = PyIdentScope::with_reserved(reserved);
    let mut map = BTreeMap::new();
    for f in fields {
        map.insert(f.name.clone(), scope.alloc(&f.name));
    }
    map
}

/// Maps each method parameter wire name to a collision-free Python parameter identifier.
fn alloc_param_names(params: &[FieldIr]) -> BTreeMap<String, String> {
    // Rename generated locals to `_wire_params`/`_raw_res` so user params named `params` or `raw`
    // stay unmangled while still preventing collisions with `self`, `timeout`, and `on_progress`.
    alloc_field_names(
        params,
        &["self", "timeout", "on_progress", "_wire_params", "_raw_res"],
    )
}

/// Pre-allocates collision-free namespace class names, root client attribute names, and event constants.
struct InitNames {
    /// Maps raw namespace name to its sync class stem (e.g. `Canvas` -> `CanvasNamespace`).
    ns_class_stems: BTreeMap<String, String>,
    /// Maps raw namespace name to its attribute name on `Client` / `AsyncClient`.
    ns_attrs: BTreeMap<String, String>,
    /// Maps top-level method wire name to its method name on `Client` / `AsyncClient`.
    top_method_names: BTreeMap<String, String>,
    /// Maps namespace method wire name to its method name on the namespace wrapper class.
    ns_method_names: BTreeMap<String, String>,
    /// Maps event topic to its constant name on `Events`.
    event_consts: BTreeMap<String, String>,
}

/// Builds deterministic collision-free names shared between `__init__.py` and `__init__.pyi`.
fn compute_init_names(
    ns_methods: &BTreeMap<String, Vec<&MethodIr>>,
    top_methods: &[&MethodIr],
    events: &[EventIr],
) -> InitNames {
    let mut cls_scope = PyIdentScope::with_reserved(&[]);
    let mut ns_class_stems = BTreeMap::new();
    for ns in ns_methods.keys() {
        let stem = cls_scope.alloc_raw(to_pascal_case(ns));
        ns_class_stems.insert(ns.clone(), stem);
    }

    let mut client_scope = PyIdentScope::with_reserved(CLIENT_RESERVED_ATTRS);
    let mut ns_attrs = BTreeMap::new();
    for ns in ns_methods.keys() {
        ns_attrs.insert(ns.clone(), client_scope.alloc(ns));
    }
    let mut top_method_names = BTreeMap::new();
    for m in top_methods {
        top_method_names.insert(m.wire_name.clone(), client_scope.alloc(&m.name));
    }

    let mut ns_method_names = BTreeMap::new();
    for methods in ns_methods.values() {
        let mut m_scope = PyIdentScope::with_reserved(&["_conn"]);
        for m in methods {
            ns_method_names.insert(m.wire_name.clone(), m_scope.alloc(&m.name));
        }
    }

    let mut ev_scope = PyIdentScope::with_reserved(&[]);
    let mut event_consts = BTreeMap::new();
    for ev in events {
        event_consts.insert(ev.topic.clone(), ev_scope.alloc_raw(event_const_name(ev)));
    }

    InitNames {
        ns_class_stems,
        ns_attrs,
        top_method_names,
        ns_method_names,
        event_consts,
    }
}

/// Emits a `@dataclass(slots=True)` class with `to_wire` and `from_wire` serialization helpers.
fn emit_struct(out: &mut String, s: &StructIr) {
    let field_names = alloc_field_names(&s.fields, &["to_wire", "from_wire"]);
    let _ = writeln!(out);
    let _ = writeln!(out, "@dataclass(slots=True)");
    let _ = writeln!(out, "class {}:", s.name);
    let summary = doc_sentence(s.summary.as_deref(), &format!("Data record `{}`.", s.name));
    // Reorder required fields before defaulted ones to satisfy Python dataclass field-ordering rules.
    let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
        s.fields.iter().partition(|f| f.default.is_none());
    let ordered: Vec<&FieldIr> = req.into_iter().chain(opt).collect();
    if ordered.is_empty() {
        emit_docstring(out, &summary, "    ");
        let _ = writeln!(out, "    pass");
    } else {
        let attrs: Vec<(String, String)> = ordered
            .iter()
            .map(|f| {
                (
                    field_names[&f.name].clone(),
                    doc_sentence(f.summary.as_deref(), &format!("Wire field `{}`.", f.name)),
                )
            })
            .collect();
        emit_google_docstring(out, &summary, "Attributes", &attrs, None, "    ");
        for f in &ordered {
            let py_name = &field_names[&f.name];
            let py_ty = py_type(&f.ty);
            if let Some(def) = &f.default {
                let expr = py_default_expr(def);
                let _ = writeln!(out, "    {py_name}: {py_ty} = {expr}");
            } else {
                let _ = writeln!(out, "    {py_name}: {py_ty}");
            }
        }
    }

    let _ = writeln!(out);
    let _ = writeln!(out, "    def to_wire(self) -> dict[str, Any]:");
    emit_google_docstring(
        out,
        &format!("Serializes `{}` to a JSON-RPC wire dictionary.", s.name),
        "Args",
        &[],
        Some("Dictionary representation matching the wire schema."),
        "        ",
    );
    let _ = writeln!(out, "        return {{");
    for f in &s.fields {
        let py_name = &field_names[&f.name];
        let wire_key = py_string_literal(&f.name);
        let encoded = encode_wire_expr(&f.ty, &format!("self.{py_name}"));
        let _ = writeln!(out, "            {wire_key}: {encoded},");
    }
    let _ = writeln!(out, "        }}");

    let _ = writeln!(out);
    let _ = writeln!(out, "    @classmethod");
    let _ = writeln!(
        out,
        "    def from_wire(cls, raw: dict[str, Any]) -> {}:",
        s.name
    );
    emit_google_docstring(
        out,
        &format!("Deserializes `{}` from a JSON-RPC wire dictionary.", s.name),
        "Args",
        &[(
            "raw".to_string(),
            "Raw wire dictionary decoded from JSON.".to_string(),
        )],
        Some(&format!("Constructed `{}` instance.", s.name)),
        "        ",
    );
    let _ = writeln!(out, "        return cls(");
    for f in &s.fields {
        let py_name = &field_names[&f.name];
        let wire_key = py_string_literal(&f.name);
        let decoded = decode_wire_expr(&f.ty, &format!("raw[{wire_key}]"));
        if let Some(def) = &f.default {
            let def_expr = py_default_value_expr(def);
            let _ = writeln!(
                out,
                "            {py_name}={def_expr} if {wire_key} not in raw else {decoded},"
            );
        } else {
            let _ = writeln!(out, "            {py_name}={decoded},");
        }
    }
    let _ = writeln!(out, "        )");
}

/// Emits per-variant dataclasses, a `|` union type alias, and `<Name>_to_wire`/`<Name>_from_wire` helpers.
fn emit_union(out: &mut String, u: &UnionIr) {
    let mut variant_class_names = Vec::new();
    for v in &u.variants {
        let field_names = alloc_field_names(&v.fields, &["kind", "to_wire", "from_wire"]);
        let cls_name = format!("{}{}", u.name, v.name);
        variant_class_names.push(cls_name.clone());
        let _ = writeln!(out);
        let _ = writeln!(out, "@dataclass(slots=True)");
        let _ = writeln!(out, "class {cls_name}:");
        let summary = doc_sentence(
            v.summary.as_deref(),
            &format!("Variant `{}` of tagged union `{}`.", v.name, u.name),
        );
        // Place required fields before defaulted fields and append the `Literal` `kind` discriminator last.
        let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
            v.fields.iter().partition(|f| f.default.is_none());
        let ordered: Vec<&FieldIr> = req.into_iter().chain(opt).collect();
        let mut attrs: Vec<(String, String)> = ordered
            .iter()
            .map(|f| {
                (
                    field_names[&f.name].clone(),
                    doc_sentence(f.summary.as_deref(), &format!("Wire field `{}`.", f.name)),
                )
            })
            .collect();
        attrs.push((
            "kind".to_string(),
            format!("Discriminator tag ``\"{}\"``.", v.name),
        ));
        emit_google_docstring(out, &summary, "Attributes", &attrs, None, "    ");
        for f in &ordered {
            let py_name = &field_names[&f.name];
            let py_ty = py_type(&f.ty);
            if let Some(def) = &f.default {
                let _ = writeln!(out, "    {py_name}: {py_ty} = {}", py_default_expr(def));
            } else {
                let _ = writeln!(out, "    {py_name}: {py_ty}");
            }
        }
        let tag_lit = py_string_literal(&v.name);
        let _ = writeln!(out, "    kind: Literal[{tag_lit}] = {tag_lit}");

        let _ = writeln!(out);
        let _ = writeln!(out, "    def to_wire(self) -> dict[str, Any]:");
        emit_google_docstring(
            out,
            &format!("Serializes `{cls_name}` to its tagged wire dictionary."),
            "Args",
            &[],
            Some("Dictionary containing ``kind`` and variant fields."),
            "        ",
        );
        let _ = writeln!(out, "        return {{");
        let _ = writeln!(out, "            \"kind\": {tag_lit},");
        for f in &v.fields {
            let py_name = &field_names[&f.name];
            let wire_key = py_string_literal(&f.name);
            let encoded = encode_wire_expr(&f.ty, &format!("self.{py_name}"));
            let _ = writeln!(out, "            {wire_key}: {encoded},");
        }
        let _ = writeln!(out, "        }}");

        let _ = writeln!(out);
        let _ = writeln!(out, "    @classmethod");
        let _ = writeln!(
            out,
            "    def from_wire(cls, raw: dict[str, Any]) -> {cls_name}:"
        );
        emit_google_docstring(
            out,
            &format!("Deserializes `{cls_name}` from a tagged wire dictionary."),
            "Args",
            &[(
                "raw".to_string(),
                "Raw wire dictionary decoded from JSON.".to_string(),
            )],
            Some(&format!("Constructed `{cls_name}` instance.")),
            "        ",
        );
        let _ = writeln!(out, "        return cls(");
        for f in &v.fields {
            let py_name = &field_names[&f.name];
            let wire_key = py_string_literal(&f.name);
            let decoded = decode_wire_expr(&f.ty, &format!("raw[{wire_key}]"));
            if let Some(def) = &f.default {
                let def_expr = py_default_value_expr(def);
                let _ = writeln!(
                    out,
                    "            {py_name}={def_expr} if {wire_key} not in raw else {decoded},"
                );
            } else {
                let _ = writeln!(out, "            {py_name}={decoded},");
            }
        }
        let _ = writeln!(out, "        )");
        let _ = writeln!(out);
    }

    let alias_rhs = variant_class_names.join(" | ");
    let _ = writeln!(out);
    let _ = writeln!(out, "{} = {}", u.name, alias_rhs);
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "def {}_to_wire(value: {}) -> dict[str, Any]:",
        u.name, u.name
    );
    emit_google_docstring(
        out,
        &format!(
            "Serializes a `{}` union variant to its wire dictionary.",
            u.name
        ),
        "Args",
        &[(
            "value".to_string(),
            format!("Instance of `{}` to serialize.", u.name),
        )],
        Some("Tagged JSON-RPC wire dictionary."),
        "    ",
    );
    let _ = writeln!(out, "    return value.to_wire()");
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "def {}_from_wire(raw: dict[str, Any]) -> {}:",
        u.name, u.name
    );
    emit_google_docstring(
        out,
        &format!(
            "Deserializes a `{}` union variant from a tagged wire dictionary.",
            u.name
        ),
        "Args",
        &[(
            "raw".to_string(),
            "Raw wire dictionary containing a ``kind`` tag.".to_string(),
        )],
        Some(&format!("Matching `{}` variant instance.", u.name)),
        "    ",
    );
    let _ = writeln!(out, "    tag = raw.get(\"kind\")");
    for v in &u.variants {
        let cls_name = format!("{}{}", u.name, v.name);
        let tag_lit = py_string_literal(&v.name);
        let _ = writeln!(out, "    if tag == {tag_lit}:");
        let _ = writeln!(out, "        return {cls_name}.from_wire(raw)");
    }
    let _ = writeln!(
        out,
        "    raise ValueError(f\"unknown {} variant tag: {{tag!r}}\")",
        u.name
    );
}

/// Emits `<pkg>/__init__.py` containing sync/async clients, namespace wrappers, event constants, and connection helpers.
fn emit_init_py(ir: &SchemaIr) -> String {
    let mut out = String::new();
    let _ = writeln!(
        out,
        "\"\"\"Auto-generated Vivarium Python guest SDK for `{}`.\"\"\"",
        ir.package_name
    );
    let _ = writeln!(out);
    let _ = writeln!(out, "from __future__ import annotations");
    let _ = writeln!(out);
    let _ = writeln!(out, "import asyncio");
    let init_uses_bytes = ir.methods.iter().any(|m| {
        m.params.iter().any(|p| ty_uses_bytes(&p.ty))
            || m.return_type.as_ref().is_some_and(ty_uses_bytes)
    });
    if init_uses_bytes {
        let _ = writeln!(out, "import base64");
    }
    // Needed for `os.PathLike[str]` annotations on `connect`, `connect_async`, and `list_sessions`.
    let _ = writeln!(out, "import os");
    let _ = writeln!(out, "from collections.abc import Callable");
    let _ = writeln!(out, "from typing import Any, Self, cast");
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "from ._errors import (\n\
         \x20   VivariumAuthError,\n\
         \x20   VivariumCancelledError,\n\
         \x20   VivariumConnectionError,\n\
         \x20   VivariumDomainError,\n\
         \x20   VivariumError,\n\
         \x20   VivariumHostError,\n\
         \x20   VivariumInvalidParamsError,\n\
         \x20   VivariumMethodNotFoundError,\n\
         \x20   VivariumRpcError,\n\
         \x20   VivariumSharedMemoryError,\n\
         \x20   VivariumTransactionError,\n\
         \x20   VivariumValidationError,\n\
         )"
    );
    let mut model_imports = collect_model_imports(ir);
    model_imports.sort_by_key(|s| (s.to_ascii_lowercase(), s.clone()));
    model_imports.dedup();
    if !model_imports.is_empty() {
        let _ = writeln!(out, "from ._models import (");
        for name in &model_imports {
            let _ = writeln!(out, "    {name},");
        }
        let _ = writeln!(out, ")");
    }
    let _ = writeln!(
        out,
        "from ._runtime import (\n\
         \x20   DEFAULT_MAX_BUFFERED_EVENTS,\n\
         \x20   DEFAULT_MAX_FRAME_BYTES,\n\
         \x20   AsyncTransactionContext,\n\
         \x20   EventCallback,\n\
         \x20   ProgressCallback,\n\
         \x20   RpcConnection,\n\
         \x20   TransactionContext,\n\
         \x20   discover_sessions,\n\
         \x20   resolve_connection,\n\
         )"
    );
    let _ = writeln!(
        out,
        "from ._shm import BlobRef, SharedBlob, SharedTensor, TensorRef"
    );

    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "PACKAGE_NAME = {}",
        py_string_literal(&ir.package_name)
    );
    let _ = writeln!(out, "ENV_PREFIX = {}", py_string_literal(&ir.env_prefix));
    let _ = writeln!(out, "APP_FOLDER = {}", py_string_literal(&ir.app_folder));

    let mut ns_methods: BTreeMap<String, Vec<&MethodIr>> = BTreeMap::new();
    let mut top_methods: Vec<&MethodIr> = Vec::new();
    for m in &ir.methods {
        if m.namespace.is_empty() {
            top_methods.push(m);
        } else {
            ns_methods.entry(m.namespace.clone()).or_default().push(m);
        }
    }

    let init_names = compute_init_names(&ns_methods, &top_methods, &ir.events);

    // Sync namespace classes
    for (ns, methods) in &ns_methods {
        let cls = format!("{}Namespace", init_names.ns_class_stems[ns]);
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class {cls}:");
        let summary = doc_sentence(
            ir.namespace_docs.get(ns).map(String::as_str),
            &format!("Synchronous RPC methods in the `{ns}` namespace."),
        );
        emit_docstring(&mut out, &summary, "    ");
        let _ = writeln!(out, "    def __init__(self, conn: RpcConnection) -> None:");
        let _ = writeln!(out, "        self._conn = conn");
        for m in methods {
            let _ = writeln!(out);
            emit_method_py(
                &mut out,
                m,
                false,
                &init_names.ns_method_names[&m.wire_name],
            );
        }
    }

    // Async namespace classes
    for (ns, methods) in &ns_methods {
        let cls = format!("Async{}Namespace", init_names.ns_class_stems[ns]);
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class {cls}:");
        let summary = doc_sentence(
            ir.namespace_docs.get(ns).map(String::as_str),
            &format!("Asynchronous RPC methods in the `{ns}` namespace."),
        );
        emit_docstring(&mut out, &summary, "    ");
        let _ = writeln!(out, "    def __init__(self, conn: RpcConnection) -> None:");
        let _ = writeln!(out, "        self._conn = conn");
        for m in methods {
            let _ = writeln!(out);
            emit_method_py(&mut out, m, true, &init_names.ns_method_names[&m.wire_name]);
        }
    }

    // Sync Client
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(out, "class Client:");
    let _ = writeln!(
        out,
        "    \"\"\"Synchronous client for `{}`.\"\"\"",
        ir.package_name
    );
    let _ = writeln!(out);
    let _ = writeln!(out, "    def __init__(self, conn: RpcConnection) -> None:");
    let _ = writeln!(out, "        self._conn = conn");
    for ns in ns_methods.keys() {
        let attr = &init_names.ns_attrs[ns];
        let cls = format!("{}Namespace", init_names.ns_class_stems[ns]);
        let _ = writeln!(out, "        self.{attr} = {cls}(conn)");
    }
    let _ = writeln!(out);
    out.push_str(CLIENT_SYNC_BUILTINS);
    for m in &top_methods {
        let _ = writeln!(out);
        emit_method_py(
            &mut out,
            m,
            false,
            &init_names.top_method_names[&m.wire_name],
        );
    }

    // Async Client
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(out, "class AsyncClient:");
    let _ = writeln!(
        out,
        "    \"\"\"Asynchronous (`asyncio`) client for `{}`.\"\"\"",
        ir.package_name
    );
    let _ = writeln!(out);
    let _ = writeln!(out, "    def __init__(self, conn: RpcConnection) -> None:");
    let _ = writeln!(out, "        self._conn = conn");
    for ns in ns_methods.keys() {
        let attr = &init_names.ns_attrs[ns];
        let cls = format!("Async{}Namespace", init_names.ns_class_stems[ns]);
        let _ = writeln!(out, "        self.{attr} = {cls}(conn)");
    }
    let _ = writeln!(out);
    out.push_str(CLIENT_ASYNC_BUILTINS);
    for m in &top_methods {
        let _ = writeln!(out);
        emit_method_py(
            &mut out,
            m,
            true,
            &init_names.top_method_names[&m.wire_name],
        );
    }

    // Event topic constants
    if !ir.events.is_empty() {
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class Events:");
        let _ = writeln!(out, "    \"\"\"Broadcast event topic name constants.\"\"\"");
        for ev in &ir.events {
            if let Some(doc) = &ev.summary {
                let first = doc.lines().next().unwrap_or("").trim();
                if !first.is_empty() {
                    let _ = writeln!(out, "    # {first}");
                }
            }
            let const_name = &init_names.event_consts[&ev.topic];
            let _ = writeln!(out, "    {const_name} = {}", py_string_literal(&ev.topic));
        }
    }

    // connect / connect_async
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "def connect(\n\
         \x20   *,\n\
         \x20   endpoint: str | None = None,\n\
         \x20   token: str | None = None,\n\
         \x20   pid: int | None = None,\n\
         \x20   window_title: str | None = None,\n\
         \x20   session_base_dir: str | os.PathLike[str] | None = None,\n\
         \x20   max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,\n\
         \x20   max_buffered_events: int = DEFAULT_MAX_BUFFERED_EVENTS,\n\
         ) -> Client:\n\
         \x20   \"\"\"Connects synchronously via env vars or live session discovery.\n\n\
         \x20   Args:\n\
         \x20       endpoint: Optional explicit Named Pipe or Unix Domain Socket path.\n\
         \x20       token: Optional explicit authentication token.\n\
         \x20       pid: Optional host process ID filter for session discovery.\n\
         \x20       window_title: Optional substring filter matched against host window titles.\n\
         \x20       session_base_dir: Optional root directory overriding the OS session directory.\n\
         \x20       max_frame_bytes: Maximum incoming LSP frame body size in bytes.\n\
         \x20       max_buffered_events: Maximum buffered events kept for ``poll_event``.\n\n\
         \x20   Returns:\n\
         \x20       Connected synchronous ``Client`` instance.\n\
         \x20   \"\"\"\n\
         \x20   ep, tok = resolve_connection(\n\
         \x20       ENV_PREFIX,\n\
         \x20       APP_FOLDER,\n\
         \x20       PACKAGE_NAME,\n\
         \x20       endpoint=endpoint,\n\
         \x20       token=token,\n\
         \x20       pid=pid,\n\
         \x20       window_title=window_title,\n\
         \x20       session_base_dir=session_base_dir,\n\
         \x20   )\n\
         \x20   return Client(\n\
         \x20       RpcConnection(\n\
         \x20           ep,\n\
         \x20           tok,\n\
         \x20           PACKAGE_NAME,\n\
         \x20           max_frame_bytes=max_frame_bytes,\n\
         \x20           max_buffered_events=max_buffered_events,\n\
         \x20       )\n\
         \x20   )\n\n\n\
         async def connect_async(\n\
         \x20   *,\n\
         \x20   endpoint: str | None = None,\n\
         \x20   token: str | None = None,\n\
         \x20   pid: int | None = None,\n\
         \x20   window_title: str | None = None,\n\
         \x20   session_base_dir: str | os.PathLike[str] | None = None,\n\
         \x20   max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,\n\
         \x20   max_buffered_events: int = DEFAULT_MAX_BUFFERED_EVENTS,\n\
         ) -> AsyncClient:\n\
         \x20   \"\"\"Connects asynchronously via env vars or live session discovery.\n\n\
         \x20   Args:\n\
         \x20       endpoint: Optional explicit Named Pipe or Unix Domain Socket path.\n\
         \x20       token: Optional explicit authentication token.\n\
         \x20       pid: Optional host process ID filter for session discovery.\n\
         \x20       window_title: Optional substring filter matched against host window titles.\n\
         \x20       session_base_dir: Optional root directory overriding the OS session directory.\n\
         \x20       max_frame_bytes: Maximum incoming LSP frame body size in bytes.\n\
         \x20       max_buffered_events: Maximum buffered events kept for ``poll_event``.\n\n\
         \x20   Returns:\n\
         \x20       Connected ``AsyncClient`` instance.\n\
         \x20   \"\"\"\n\
         \x20   ep, tok = await asyncio.to_thread(\n\
         \x20       resolve_connection,\n\
         \x20       ENV_PREFIX,\n\
         \x20       APP_FOLDER,\n\
         \x20       PACKAGE_NAME,\n\
         \x20       endpoint=endpoint,\n\
         \x20       token=token,\n\
         \x20       pid=pid,\n\
         \x20       window_title=window_title,\n\
         \x20       session_base_dir=session_base_dir,\n\
         \x20   )\n\
         \x20   conn = await asyncio.to_thread(\n\
         \x20       RpcConnection,\n\
         \x20       ep,\n\
         \x20       tok,\n\
         \x20       PACKAGE_NAME,\n\
         \x20       max_frame_bytes=max_frame_bytes,\n\
         \x20       max_buffered_events=max_buffered_events,\n\
         \x20   )\n\
         \x20   return AsyncClient(conn)\n\n\n\
         def list_sessions(\n\
         \x20   *,\n\
         \x20   pid: int | None = None,\n\
         \x20   window_title: str | None = None,\n\
         \x20   session_base_dir: str | os.PathLike[str] | None = None,\n\
         ) -> list[dict[str, Any]]:\n\
         \x20   \"\"\"Returns live host session descriptors matching this contract package.\n\n\
         \x20   Args:\n\
         \x20       pid: Optional host process ID filter.\n\
         \x20       window_title: Optional substring filter matched against host window titles.\n\
         \x20       session_base_dir: Optional root directory overriding the OS session directory.\n\n\
         \x20   Returns:\n\
         \x20       List of active session metadata dictionaries.\n\
         \x20   \"\"\"\n\
         \x20   return discover_sessions(\n\
         \x20       APP_FOLDER,\n\
         \x20       PACKAGE_NAME,\n\
         \x20       pid=pid,\n\
         \x20       window_title=window_title,\n\
         \x20       session_base_dir=session_base_dir,\n\
         \x20   )"
    );

    let mut all_exports = vec![
        "APP_FOLDER",
        "AsyncClient",
        "BlobRef",
        "Client",
        "ENV_PREFIX",
        "PACKAGE_NAME",
        "SharedBlob",
        "SharedTensor",
        "TensorRef",
        "VivariumAuthError",
        "VivariumCancelledError",
        "VivariumConnectionError",
        "VivariumDomainError",
        "VivariumError",
        "VivariumHostError",
        "VivariumInvalidParamsError",
        "VivariumMethodNotFoundError",
        "VivariumRpcError",
        "VivariumSharedMemoryError",
        "VivariumTransactionError",
        "VivariumValidationError",
        "connect",
        "connect_async",
        "list_sessions",
    ]
    .into_iter()
    .map(str::to_string)
    .collect::<Vec<_>>();
    if !ir.events.is_empty() {
        all_exports.push("Events".to_string());
    }
    for name in &model_imports {
        if !name.ends_with("_from_wire") && !name.ends_with("_to_wire") {
            all_exports.push(name.clone());
        }
    }
    // Sort `__all__` in Ruff RUF022 order: SCREAMING_CASE constants, PascalCase classes, then snake_case functions.
    all_exports.sort_by_key(|s| {
        if s.bytes()
            .all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b == b'_')
        {
            (0, s.clone())
        } else if s.bytes().next().is_some_and(|b| b.is_ascii_uppercase()) {
            (1, s.clone())
        } else {
            (2, s.clone())
        }
    });
    all_exports.dedup();
    let _ = writeln!(out);
    let _ = writeln!(out, "__all__ = [");
    for sym in all_exports {
        let _ = writeln!(out, "    {},", py_string_literal(&sym));
    }
    let _ = writeln!(out, "]");

    out
}

/// Emits the PEP 561 type stub file `<pkg>/__init__.pyi` mirroring all public runtime exports.
fn emit_init_pyi(ir: &SchemaIr) -> String {
    let mut out = String::new();
    let _ = writeln!(out, "import os");
    let _ = writeln!(out, "from collections.abc import Callable");
    let _ = writeln!(out, "from typing import Any, Self");
    let _ = writeln!(out);
    for name in [
        "VivariumAuthError",
        "VivariumCancelledError",
        "VivariumConnectionError",
        "VivariumDomainError",
        "VivariumError",
        "VivariumHostError",
        "VivariumInvalidParamsError",
        "VivariumMethodNotFoundError",
        "VivariumRpcError",
        "VivariumSharedMemoryError",
        "VivariumTransactionError",
        "VivariumValidationError",
    ] {
        let _ = writeln!(out, "from ._errors import {name} as {name}");
    }
    let mut stub_models: Vec<String> = collect_model_imports(ir)
        .into_iter()
        .filter(|n| !n.ends_with("_from_wire") && !n.ends_with("_to_wire"))
        .collect();
    stub_models.sort();
    stub_models.dedup();
    for name in stub_models {
        let _ = writeln!(out, "from ._models import {name} as {name}");
    }
    for name in [
        "DEFAULT_MAX_BUFFERED_EVENTS",
        "DEFAULT_MAX_FRAME_BYTES",
        "AsyncTransactionContext",
        "EventCallback",
        "ProgressCallback",
        "TransactionContext",
    ] {
        let _ = writeln!(out, "from ._runtime import {name} as {name}");
    }
    for name in ["BlobRef", "SharedBlob", "SharedTensor", "TensorRef"] {
        let _ = writeln!(out, "from ._shm import {name} as {name}");
    }
    let _ = writeln!(out);
    let _ = writeln!(out, "PACKAGE_NAME: str");
    let _ = writeln!(out, "ENV_PREFIX: str");
    let _ = writeln!(out, "APP_FOLDER: str");

    let mut ns_methods: BTreeMap<String, Vec<&MethodIr>> = BTreeMap::new();
    let mut top_methods: Vec<&MethodIr> = Vec::new();
    for m in &ir.methods {
        if m.namespace.is_empty() {
            top_methods.push(m);
        } else {
            ns_methods.entry(m.namespace.clone()).or_default().push(m);
        }
    }
    let init_names = compute_init_names(&ns_methods, &top_methods, &ir.events);
    for (ns, methods) in &ns_methods {
        let cls = format!("{}Namespace", init_names.ns_class_stems[ns]);
        let _ = writeln!(out, "\nclass {cls}:");
        for m in methods {
            emit_method_stub(
                &mut out,
                m,
                false,
                &init_names.ns_method_names[&m.wire_name],
            );
        }
        let acls = format!("Async{}Namespace", init_names.ns_class_stems[ns]);
        let _ = writeln!(out, "\nclass {acls}:");
        for m in methods {
            emit_method_stub(&mut out, m, true, &init_names.ns_method_names[&m.wire_name]);
        }
    }

    let _ = writeln!(out, "\nclass Client:");
    for ns in ns_methods.keys() {
        let _ = writeln!(
            out,
            "    {}: {}Namespace",
            init_names.ns_attrs[ns], init_names.ns_class_stems[ns]
        );
    }
    let _ = writeln!(
        out,
        "    def transaction(self, label: str = \"\", *, interactive: bool = False) -> TransactionContext: ...\n\
         \x20   def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob: ...\n\
         \x20   def alloc_tensor(self, shape: list[int] | tuple[int, ...], dtype: str = \"f32\", *, read_only: bool = False) -> SharedTensor: ...\n\
         \x20   def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob: ...\n\
         \x20   def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor: ...\n\
         \x20   def release_shm(self, lease_id: str) -> bool: ...\n\
         \x20   def add_event_listener(self, callback: EventCallback) -> Callable[[], None]: ...\n\
         \x20   def remove_event_listener(self, callback: EventCallback) -> bool: ...\n\
         \x20   def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None: ...\n\
         \x20   def ping(self) -> dict[str, Any]: ...\n\
         \x20   def schema(self) -> dict[str, Any]: ...\n\
         \x20   def close(self) -> None: ...\n\
         \x20   def __enter__(self) -> Self: ...\n\
         \x20   def __exit__(self, *exc: object) -> None: ..."
    );
    for m in &top_methods {
        emit_method_stub(
            &mut out,
            m,
            false,
            &init_names.top_method_names[&m.wire_name],
        );
    }

    let _ = writeln!(out, "\nclass AsyncClient:");
    for ns in ns_methods.keys() {
        let _ = writeln!(
            out,
            "    {}: Async{}Namespace",
            init_names.ns_attrs[ns], init_names.ns_class_stems[ns]
        );
    }
    let _ = writeln!(
        out,
        "    def transaction(self, label: str = \"\", *, interactive: bool = False) -> AsyncTransactionContext: ...\n\
         \x20   async def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob: ...\n\
         \x20   async def alloc_tensor(self, shape: list[int] | tuple[int, ...], dtype: str = \"f32\", *, read_only: bool = False) -> SharedTensor: ...\n\
         \x20   def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob: ...\n\
         \x20   def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor: ...\n\
         \x20   async def release_shm(self, lease_id: str) -> bool: ...\n\
         \x20   def add_event_listener(self, callback: EventCallback) -> Callable[[], None]: ...\n\
         \x20   def remove_event_listener(self, callback: EventCallback) -> bool: ...\n\
         \x20   async def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None: ...\n\
         \x20   async def ping(self) -> dict[str, Any]: ...\n\
         \x20   async def schema(self) -> dict[str, Any]: ...\n\
         \x20   async def close(self) -> None: ...\n\
         \x20   async def __aenter__(self) -> Self: ...\n\
         \x20   async def __aexit__(self, *exc: object) -> None: ..."
    );
    for m in &top_methods {
        emit_method_stub(
            &mut out,
            m,
            true,
            &init_names.top_method_names[&m.wire_name],
        );
    }
    if !ir.events.is_empty() {
        let _ = writeln!(out, "\nclass Events:");
        for ev in &ir.events {
            let _ = writeln!(out, "    {}: str", init_names.event_consts[&ev.topic]);
        }
    }
    let _ = writeln!(
        out,
        "\ndef connect(\n\
         \x20   *,\n\
         \x20   endpoint: str | None = None,\n\
         \x20   token: str | None = None,\n\
         \x20   pid: int | None = None,\n\
         \x20   window_title: str | None = None,\n\
         \x20   session_base_dir: str | os.PathLike[str] | None = None,\n\
         \x20   max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,\n\
         \x20   max_buffered_events: int = DEFAULT_MAX_BUFFERED_EVENTS,\n\
         ) -> Client: ...\n\
         async def connect_async(\n\
         \x20   *,\n\
         \x20   endpoint: str | None = None,\n\
         \x20   token: str | None = None,\n\
         \x20   pid: int | None = None,\n\
         \x20   window_title: str | None = None,\n\
         \x20   session_base_dir: str | os.PathLike[str] | None = None,\n\
         \x20   max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,\n\
         \x20   max_buffered_events: int = DEFAULT_MAX_BUFFERED_EVENTS,\n\
         ) -> AsyncClient: ...\n\
         def list_sessions(\n\
         \x20   *,\n\
         \x20   pid: int | None = None,\n\
         \x20   window_title: str | None = None,\n\
         \x20   session_base_dir: str | os.PathLike[str] | None = None,\n\
         ) -> list[dict[str, Any]]: ..."
    );
    out
}

/// Client attribute names reserved by generated `Client` / `AsyncClient` built-ins.
const CLIENT_RESERVED_ATTRS: &[&str] = &[
    "_conn",
    "transaction",
    "alloc_blob",
    "alloc_tensor",
    "open_blob",
    "open_tensor",
    "release_shm",
    "add_event_listener",
    "remove_event_listener",
    "poll_event",
    "ping",
    "schema",
    "close",
];

/// Emits a synchronous or `asyncio` RPC method wrapper with Google-style docstring and wire codecs.
fn emit_method_py(out: &mut String, m: &MethodIr, is_async: bool, fn_name: &str) {
    let param_names = alloc_param_names(&m.params);
    let ret_ty = m
        .return_type
        .as_ref()
        .map_or_else(|| "None".to_string(), py_type);
    let prefix = if is_async { "async def" } else { "def" };
    let mut sig_parts = vec!["self".to_string()];
    // Order required parameters before defaulted ones; map empty-list defaults to `None` to avoid
    // mutable default argument bugs (ruff B006).
    let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
        m.params.iter().partition(|p| p.default.is_none());
    for p in req.into_iter().chain(opt) {
        let pname = &param_names[&p.name];
        let pty = py_type(&p.ty);
        if let Some(def) = &p.default {
            if matches!(def, DefaultValueIr::EmptyList) {
                sig_parts.push(format!("{pname}: {pty} | None = None"));
            } else {
                sig_parts.push(format!("{pname}: {pty} = {}", py_default_value_expr(def)));
            }
        } else {
            sig_parts.push(format!("{pname}: {pty}"));
        }
    }
    sig_parts.push("*".to_string());
    sig_parts.push("timeout: float | None = None".to_string());
    sig_parts.push("on_progress: ProgressCallback | None = None".to_string());
    let _ = writeln!(
        out,
        "    {prefix} {fn_name}({}) -> {ret_ty}:",
        sig_parts.join(", ")
    );
    let summary = doc_sentence(
        m.summary.as_deref(),
        &format!("Invokes RPC method `{}`.", m.wire_name),
    );
    let (req_doc, opt_doc): (Vec<&FieldIr>, Vec<&FieldIr>) =
        m.params.iter().partition(|p| p.default.is_none());
    let mut doc_args: Vec<(String, String)> = req_doc
        .into_iter()
        .chain(opt_doc)
        .map(|p| {
            (
                param_names[&p.name].clone(),
                doc_sentence(p.summary.as_deref(), &format!("Parameter `{}`.", p.name)),
            )
        })
        .collect();
    doc_args.push((
        "timeout".to_string(),
        "Optional wait timeout in seconds before sending cancellation.".to_string(),
    ));
    doc_args.push((
        "on_progress".to_string(),
        "Optional callback invoked for `$/progress` notifications.".to_string(),
    ));
    let returns_doc = m
        .return_type
        .as_ref()
        .map(|_| format!("Decoded result returned by `{}`.", m.wire_name));
    emit_google_docstring(
        out,
        &summary,
        "Args",
        &doc_args,
        returns_doc.as_deref(),
        "        ",
    );
    for p in &m.params {
        if matches!(p.default, Some(DefaultValueIr::EmptyList)) {
            let pname = &param_names[&p.name];
            let _ = writeln!(out, "        if {pname} is None:");
            let _ = writeln!(out, "            {pname} = []");
        }
    }
    let _ = writeln!(out, "        _wire_params: dict[str, Any] = {{");
    for p in &m.params {
        let pname = &param_names[&p.name];
        let wkey = py_string_literal(&p.name);
        let enc = encode_wire_expr(&p.ty, pname);
        let _ = writeln!(out, "            {wkey}: {enc},");
    }
    let _ = writeln!(out, "        }}");
    let err_dec = m
        .error_type
        .as_ref()
        .map_or_else(|| "None".to_string(), |e| format!("{e}Error.from_rpc"));
    let invoker = if m.kind == MethodKindIr::Query {
        "invoke_query"
    } else {
        "invoke_command"
    };
    let wire_lit = py_string_literal(&m.wire_name);
    if is_async {
        let _ = writeln!(
            out,
            "        _raw_res = await asyncio.to_thread(\n\
             \x20           lambda: self._conn.{invoker}(\n\
             \x20               {wire_lit}, _wire_params, timeout=timeout, on_progress=on_progress, error_decoder={err_dec}\n\
             \x20           )\n\
             \x20       )"
        );
    } else {
        let _ = writeln!(
            out,
            "        _raw_res = self._conn.{invoker}({wire_lit}, _wire_params, timeout=timeout, on_progress=on_progress, error_decoder={err_dec})"
        );
    }
    match &m.return_type {
        None => {
            let _ = writeln!(out, "        return None");
        }
        Some(ty) => {
            // Batch transactions enqueue commands and return `None` until commit; preserve the declared
            // return type with `cast(Any, None)` so strict type checkers stay quiet.
            if m.kind == MethodKindIr::Command {
                let _ = writeln!(out, "        if _raw_res is None:");
                let _ = writeln!(out, "            return cast(Any, None)");
            }
            let _ = writeln!(out, "        return {}", decode_wire_expr(ty, "_raw_res"));
        }
    }
}

/// Emits a `.pyi` stub method signature matching `emit_method_py`.
fn emit_method_stub(out: &mut String, m: &MethodIr, is_async: bool, fn_name: &str) {
    let param_names = alloc_param_names(&m.params);
    let ret_ty = m
        .return_type
        .as_ref()
        .map_or_else(|| "None".to_string(), py_type);
    let prefix = if is_async { "async def" } else { "def" };
    let mut sig_parts = vec!["self".to_string()];
    let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
        m.params.iter().partition(|p| p.default.is_none());
    for p in req.into_iter().chain(opt) {
        let pname = &param_names[&p.name];
        let pty = py_type(&p.ty);
        if let Some(def) = &p.default {
            if matches!(def, DefaultValueIr::EmptyList) {
                sig_parts.push(format!("{pname}: {pty} | None = None"));
            } else {
                sig_parts.push(format!("{pname}: {pty} = {}", py_default_value_expr(def)));
            }
        } else {
            sig_parts.push(format!("{pname}: {pty}"));
        }
    }
    sig_parts.push("*".to_string());
    sig_parts.push("timeout: float | None = None".to_string());
    sig_parts.push("on_progress: ProgressCallback | None = None".to_string());
    let _ = writeln!(
        out,
        "    {prefix} {fn_name}({}) -> {ret_ty}: ...",
        sig_parts.join(", ")
    );
}

/// Collects model classes, union variant classes, union wire helpers, and domain error imports needed by `__init__.py`.
fn collect_model_imports(ir: &SchemaIr) -> Vec<String> {
    let mut names = Vec::new();
    for e in &ir.enums {
        names.push(e.name.clone());
    }
    for s in &ir.structs {
        names.push(s.name.clone());
    }
    for u in &ir.unions {
        names.push(u.name.clone());
        // Import `<Union>_to_wire` / `<Union>_from_wire` only when referenced by method signatures
        // so generated `__init__.py` has no unused imports.
        let used_in_param = ir
            .methods
            .iter()
            .any(|m| m.params.iter().any(|p| ty_references_name(&p.ty, &u.name)));
        let used_in_return = ir.methods.iter().any(|m| {
            m.return_type
                .as_ref()
                .is_some_and(|t| ty_references_name(t, &u.name))
        });
        if used_in_return {
            names.push(format!("{}_from_wire", u.name));
        }
        if used_in_param {
            names.push(format!("{}_to_wire", u.name));
        }
        for v in &u.variants {
            names.push(format!("{}{}", u.name, v.name));
        }
    }
    let mut err_types: Vec<String> = ir
        .methods
        .iter()
        .filter_map(|m| m.error_type.clone())
        .collect();
    err_types.sort();
    err_types.dedup();
    for e in err_types {
        names.push(format!("{e}Error"));
    }
    names
}

/// Maps a schema [`TypeRefIr`] to its Python 3.11+ type annotation string.
fn py_type(ty: &TypeRefIr) -> String {
    match ty {
        TypeRefIr::Bool => "bool".to_string(),
        TypeRefIr::I32 | TypeRefIr::I64 | TypeRefIr::U32 | TypeRefIr::U64 => "int".to_string(),
        TypeRefIr::F32 | TypeRefIr::F64 => "float".to_string(),
        TypeRefIr::String => "str".to_string(),
        TypeRefIr::Bytes => "bytes".to_string(),
        TypeRefIr::JsonValue => "Any".to_string(),
        TypeRefIr::BlobRef => "BlobRef".to_string(),
        TypeRefIr::TensorRef => "TensorRef".to_string(),
        TypeRefIr::Enum { name } | TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            name.clone()
        }
        TypeRefIr::List { element } => format!("list[{}]", py_type(element)),
        TypeRefIr::Map { value } => format!("dict[str, {}]", py_type(value)),
        TypeRefIr::Option { inner } => format!("{} | None", py_type(inner)),
    }
}

/// Formats a dataclass field default expression, using `field(default_factory=list)` for empty lists.
fn py_default_expr(def: &DefaultValueIr) -> String {
    match def {
        DefaultValueIr::EmptyList => "field(default_factory=list)".to_string(),
        other => py_default_value_expr(other),
    }
}

/// Formats a schema [`DefaultValueIr`] as a plain Python runtime expression (for signatures and fallbacks).
fn py_default_value_expr(def: &DefaultValueIr) -> String {
    match def {
        DefaultValueIr::Bool(true) => "True".to_string(),
        DefaultValueIr::Bool(false) => "False".to_string(),
        DefaultValueIr::Int(v) => v.to_string(),
        DefaultValueIr::UInt(v) => v.to_string(),
        DefaultValueIr::Float(v) => {
            if !v.is_finite() {
                return "0.0".to_string();
            }
            // Ensure integral floats keep `.0` so Python treats them as `float` literals.
            let s = format!("{v:?}");
            if s.contains('.') || s.contains('e') || s.contains('E') {
                s
            } else {
                format!("{s}.0")
            }
        }
        DefaultValueIr::String(s) => py_string_literal(s),
        DefaultValueIr::None => "None".to_string(),
        DefaultValueIr::EmptyList => "[]".to_string(),
        DefaultValueIr::EnumVariant {
            enum_name, member, ..
        } => format!("{enum_name}.{member}"),
    }
}

/// Builds a Python expression converting typed value `expr` into JSON-RPC wire form (Base64 for `bytes`).
fn encode_wire_expr(ty: &TypeRefIr, expr: &str) -> String {
    match ty {
        TypeRefIr::Bool
        | TypeRefIr::I32
        | TypeRefIr::I64
        | TypeRefIr::U32
        | TypeRefIr::U64
        | TypeRefIr::F32
        | TypeRefIr::F64
        | TypeRefIr::String
        | TypeRefIr::JsonValue => expr.to_string(),
        TypeRefIr::Bytes => format!("base64.b64encode({expr}).decode(\"ascii\")"),
        TypeRefIr::BlobRef | TypeRefIr::TensorRef | TypeRefIr::Struct { .. } => {
            format!("({expr}).to_wire()")
        }
        TypeRefIr::Enum { .. } => format!("int({expr})"),
        TypeRefIr::Union { name } => format!("{name}_to_wire({expr})"),
        TypeRefIr::List { element } => {
            let inner = encode_wire_expr(element, "_item");
            format!("[{inner} for _item in {expr}]")
        }
        TypeRefIr::Map { value } => {
            let inner = encode_wire_expr(value, "_v");
            format!("{{_k: {inner} for _k, _v in ({expr}).items()}}")
        }
        TypeRefIr::Option { inner } => {
            let enc = encode_wire_expr(inner, expr);
            format!("(None if {expr} is None else {enc})")
        }
    }
}

/// Builds a Python expression converting decoded JSON value `expr` into typed Python value `ty`.
fn decode_wire_expr(ty: &TypeRefIr, expr: &str) -> String {
    match ty {
        TypeRefIr::Bool => format!("bool({expr})"),
        TypeRefIr::I32 | TypeRefIr::I64 | TypeRefIr::U32 | TypeRefIr::U64 => {
            format!("int({expr})")
        }
        TypeRefIr::F32 | TypeRefIr::F64 => format!("float({expr})"),
        TypeRefIr::String => format!("str({expr})"),
        TypeRefIr::Bytes => format!("base64.b64decode({expr})"),
        TypeRefIr::JsonValue => expr.to_string(),
        TypeRefIr::BlobRef => format!("BlobRef.from_wire({expr})"),
        TypeRefIr::TensorRef => format!("TensorRef.from_wire({expr})"),
        TypeRefIr::Enum { name } => format!("{name}(int({expr}))"),
        TypeRefIr::Struct { name } => format!("{name}.from_wire({expr})"),
        TypeRefIr::Union { name } => format!("{name}_from_wire({expr})"),
        TypeRefIr::List { element } => {
            let inner = decode_wire_expr(element, "_item");
            format!("[{inner} for _item in {expr}]")
        }
        TypeRefIr::Map { value } => {
            let inner = decode_wire_expr(value, "_v");
            format!("{{str(_k): {inner} for _k, _v in ({expr}).items()}}")
        }
        TypeRefIr::Option { inner } => {
            let dec = decode_wire_expr(inner, expr);
            format!("(None if {expr} is None else {dec})")
        }
    }
}

/// Normalizes an optional schema summary into a single period-terminated sentence.
fn doc_sentence(raw: Option<&str>, fallback: &str) -> String {
    let text = raw.unwrap_or("").trim();
    if text.is_empty() {
        return fallback.to_string();
    }
    let single = text.lines().map(str::trim).collect::<Vec<_>>().join(" ");
    if single.ends_with('.') || single.ends_with('。') {
        single
    } else {
        format!("{single}.")
    }
}

/// Emits a Google-style Python docstring with optional `Args`/`Attributes` and `Returns` sections.
fn emit_google_docstring(
    out: &mut String,
    summary: &str,
    section_name: &str,
    entries: &[(String, String)],
    returns: Option<&str>,
    indent: &str,
) {
    // Escape triple double quotes inside schema text so generated docstrings stay syntactically valid.
    let esc_summary = summary.replace("\"\"\"", "\\\"\\\"\\\"");
    if entries.is_empty() && returns.is_none() {
        let _ = writeln!(out, "{indent}\"\"\"{esc_summary}\"\"\"");
        return;
    }
    let _ = writeln!(out, "{indent}\"\"\"{esc_summary}");
    if !entries.is_empty() {
        let _ = writeln!(out);
        let _ = writeln!(out, "{indent}{section_name}:");
        for (name, desc) in entries {
            let esc_desc = desc.replace("\"\"\"", "\\\"\\\"\\\"");
            let _ = writeln!(out, "{indent}    {name}: {esc_desc}");
        }
    }
    if let Some(ret) = returns {
        let esc_ret = ret.replace("\"\"\"", "\\\"\\\"\\\"");
        let _ = writeln!(out);
        let _ = writeln!(out, "{indent}Returns:");
        let _ = writeln!(out, "{indent}    {esc_ret}");
    }
    let _ = writeln!(out, "{indent}\"\"\"");
}

/// Emits a single-line or multi-line triple-quoted Python docstring at `indent`.
fn emit_docstring(out: &mut String, doc: &str, indent: &str) {
    let lines: Vec<&str> = doc.lines().collect();
    if lines.len() == 1 {
        let escaped = lines[0].replace("\"\"\"", "\\\"\\\"\\\"");
        let _ = writeln!(out, "{indent}\"\"\"{escaped}\"\"\"");
    } else {
        let _ = writeln!(out, "{indent}\"\"\"");
        for l in lines {
            let _ = writeln!(out, "{indent}{}", l.replace("\"\"\"", "\\\"\\\"\\\""));
        }
        let _ = writeln!(out, "{indent}\"\"\"");
    }
}

/// Built-in synchronous methods spliced into the generated Python `Client` class body.
const CLIENT_SYNC_BUILTINS: &str = "\
\x20   def transaction(self, label: str = \"\", *, interactive: bool = False) -> TransactionContext:
        \"\"\"Opens a batch or interactive transaction context.

        Args:
            label: Human-readable transaction label.
            interactive: When ``True``, executes commands immediately and permits queries.

        Returns:
            Synchronous transaction context manager.
        \"\"\"
        return TransactionContext(self._conn, label, interactive=interactive)

    def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:
        \"\"\"Allocates a session-owned shared-memory byte buffer.

        Args:
            byte_length: Buffer size in bytes.
            read_only: Whether to mark the guest view read-only.

        Returns:
            Opened ``SharedBlob`` handle.
        \"\"\"
        return self._conn.alloc_blob(byte_length, read_only=read_only)

    def alloc_tensor(self, shape: list[int] | tuple[int, ...], dtype: str = \"f32\", *, read_only: bool = False) -> SharedTensor:
        \"\"\"Allocates a session-owned DLPack-aligned shared-memory tensor.

        Args:
            shape: Dimension extents of the tensor.
            dtype: Canonical scalar dtype name.
            read_only: Whether to mark the guest view read-only.

        Returns:
            Opened ``SharedTensor`` handle.
        \"\"\"
        return self._conn.alloc_tensor(shape, dtype, read_only=read_only)

    def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:
        \"\"\"Opens an existing ``BlobRef`` for zero-copy access.

        Args:
            ref: Wire descriptor returned by the host.
            release: Overrides auto-release on close (defaults to ``ref.session_owned``).

        Returns:
            Opened ``SharedBlob`` handle.
        \"\"\"
        return self._conn.open_blob(ref, release=release)

    def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:
        \"\"\"Opens an existing ``TensorRef`` for zero-copy NumPy and DLPack access.

        Args:
            ref: Wire descriptor returned by the host.
            release: Overrides auto-release on close (defaults to ``ref.blob.session_owned``).

        Returns:
            Opened ``SharedTensor`` handle.
        \"\"\"
        return self._conn.open_tensor(ref, release=release)

    def release_shm(self, lease_id: str) -> bool:
        \"\"\"Releases a session-owned shared-memory lease by ID.

        Args:
            lease_id: Lease identifier from a ``BlobRef`` or ``TensorRef``.

        Returns:
            ``True`` if the lease was released, ``False`` otherwise.
        \"\"\"
        return self._conn.release_shm(lease_id)

    def add_event_listener(self, callback: EventCallback) -> Callable[[], None]:
        \"\"\"Registers a callback invoked for broadcast host events.

        Args:
            callback: Callable accepting ``(topic, payload)``.

        Returns:
            Idempotent unsubscribe callable removing ``callback``.
        \"\"\"
        return self._conn.add_event_listener(callback)

    def remove_event_listener(self, callback: EventCallback) -> bool:
        \"\"\"Removes a previously registered broadcast event callback.

        Args:
            callback: Callback originally passed to ``add_event_listener``.

        Returns:
            ``True`` if removed, ``False`` if it was not registered.
        \"\"\"
        return self._conn.remove_event_listener(callback)

    def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:
        \"\"\"Dequeues the next broadcast event from the host.

        Args:
            timeout: Wait timeout in seconds (``0`` is non-blocking, ``None`` waits forever).

        Returns:
            Tuple of ``(topic, payload)``, or ``None`` on timeout.
        \"\"\"
        return self._conn.poll_event(timeout=timeout)

    def ping(self) -> dict[str, Any]:
        \"\"\"Queries host liveness metadata via ``rpc.ping``.

        Returns:
            Host ping response dictionary.
        \"\"\"
        return dict(self._conn.call_raw(\"rpc.ping\", {}))

    def schema(self) -> dict[str, Any]:
        \"\"\"Fetches the normalized ``SchemaIr`` JSON document from the host.

        Returns:
            Parsed schema dictionary.
        \"\"\"
        return dict(self._conn.call_raw(\"rpc.schema\", {}))

    def close(self) -> None:
        \"\"\"Closes the underlying IPC connection.\"\"\"
        self._conn.close()

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()
";

/// Built-in `asyncio` methods spliced into the generated Python `AsyncClient` class body.
const CLIENT_ASYNC_BUILTINS: &str = "\
\x20   def transaction(self, label: str = \"\", *, interactive: bool = False) -> AsyncTransactionContext:
        \"\"\"Opens an asynchronous batch or interactive transaction context.

        Args:
            label: Human-readable transaction label.
            interactive: When ``True``, executes commands immediately and permits queries.

        Returns:
            Asynchronous transaction context manager.
        \"\"\"
        return AsyncTransactionContext(self._conn, label, interactive=interactive)

    async def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:
        \"\"\"Allocates a session-owned shared-memory byte buffer asynchronously.

        Args:
            byte_length: Buffer size in bytes.
            read_only: Whether to mark the guest view read-only.

        Returns:
            Opened ``SharedBlob`` handle.
        \"\"\"
        return await asyncio.to_thread(self._conn.alloc_blob, byte_length, read_only=read_only)

    async def alloc_tensor(self, shape: list[int] | tuple[int, ...], dtype: str = \"f32\", *, read_only: bool = False) -> SharedTensor:
        \"\"\"Allocates a session-owned DLPack-aligned tensor asynchronously.

        Args:
            shape: Dimension extents of the tensor.
            dtype: Canonical scalar dtype name.
            read_only: Whether to mark the guest view read-only.

        Returns:
            Opened ``SharedTensor`` handle.
        \"\"\"
        return await asyncio.to_thread(self._conn.alloc_tensor, shape, dtype, read_only=read_only)

    def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:
        \"\"\"Opens an existing ``BlobRef`` for zero-copy access.

        Args:
            ref: Wire descriptor returned by the host.
            release: Overrides auto-release on close (defaults to ``ref.session_owned``).

        Returns:
            Opened ``SharedBlob`` handle.
        \"\"\"
        return self._conn.open_blob(ref, release=release)

    def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:
        \"\"\"Opens an existing ``TensorRef`` for zero-copy NumPy and DLPack access.

        Args:
            ref: Wire descriptor returned by the host.
            release: Overrides auto-release on close (defaults to ``ref.blob.session_owned``).

        Returns:
            Opened ``SharedTensor`` handle.
        \"\"\"
        return self._conn.open_tensor(ref, release=release)

    async def release_shm(self, lease_id: str) -> bool:
        \"\"\"Releases a session-owned shared-memory lease asynchronously.

        Args:
            lease_id: Lease identifier from a ``BlobRef`` or ``TensorRef``.

        Returns:
            ``True`` if the lease was released, ``False`` otherwise.
        \"\"\"
        return await asyncio.to_thread(self._conn.release_shm, lease_id)

    def add_event_listener(self, callback: EventCallback) -> Callable[[], None]:
        \"\"\"Registers a callback invoked for broadcast host events.

        Args:
            callback: Callable accepting ``(topic, payload)``.

        Returns:
            Idempotent unsubscribe callable removing ``callback``.
        \"\"\"
        return self._conn.add_event_listener(callback)

    def remove_event_listener(self, callback: EventCallback) -> bool:
        \"\"\"Removes a previously registered broadcast event callback.

        Args:
            callback: Callback originally passed to ``add_event_listener``.

        Returns:
            ``True`` if removed, ``False`` if it was not registered.
        \"\"\"
        return self._conn.remove_event_listener(callback)

    async def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:
        \"\"\"Dequeues the next broadcast event asynchronously.

        Args:
            timeout: Wait timeout in seconds (``0`` is non-blocking, ``None`` waits forever).

        Returns:
            Tuple of ``(topic, payload)``, or ``None`` on timeout.
        \"\"\"
        return await asyncio.to_thread(self._conn.poll_event, timeout)

    async def ping(self) -> dict[str, Any]:
        \"\"\"Queries host liveness metadata asynchronously via ``rpc.ping``.

        Returns:
            Host ping response dictionary.
        \"\"\"
        return dict(await asyncio.to_thread(self._conn.call_raw, \"rpc.ping\", {}))

    async def schema(self) -> dict[str, Any]:
        \"\"\"Fetches the normalized ``SchemaIr`` JSON document asynchronously.

        Returns:
            Parsed schema dictionary.
        \"\"\"
        return dict(await asyncio.to_thread(self._conn.call_raw, \"rpc.schema\", {}))

    async def close(self) -> None:
        \"\"\"Closes the underlying IPC connection asynchronously.\"\"\"
        await asyncio.to_thread(self._conn.close)

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, *_exc: object) -> None:
        await self.close()
";

/// Converts an event topic such as `doc.updated` into its `UPPER_SNAKE_CASE` constant name.
fn event_const_name(ev: &EventIr) -> String {
    ev.topic.replace('.', "_").to_ascii_uppercase()
}

/// Returns `true` if `ty` contains `Bytes` directly or inside optional, list, or map wrappers.
fn ty_uses_bytes(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::Bytes => true,
        TypeRefIr::List { element } => ty_uses_bytes(element),
        TypeRefIr::Map { value } => ty_uses_bytes(value),
        TypeRefIr::Option { inner } => ty_uses_bytes(inner),
        _ => false,
    }
}

/// Returns `true` if `ty` contains `BlobRef` directly or inside optional, list, or map wrappers.
fn ty_uses_blob(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::BlobRef => true,
        TypeRefIr::List { element } => ty_uses_blob(element),
        TypeRefIr::Map { value } => ty_uses_blob(value),
        TypeRefIr::Option { inner } => ty_uses_blob(inner),
        _ => false,
    }
}

/// Returns `true` if `ty` contains `TensorRef` directly or inside optional, list, or map wrappers.
fn ty_uses_tensor(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::TensorRef => true,
        TypeRefIr::List { element } => ty_uses_tensor(element),
        TypeRefIr::Map { value } => ty_uses_tensor(value),
        TypeRefIr::Option { inner } => ty_uses_tensor(inner),
        _ => false,
    }
}

/// Returns `true` if `ty` references the named enum, struct, or union directly or inside containers.
fn ty_references_name(ty: &TypeRefIr, target: &str) -> bool {
    match ty {
        TypeRefIr::Enum { name } | TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            name == target
        }
        TypeRefIr::List { element } => ty_references_name(element, target),
        TypeRefIr::Map { value } => ty_references_name(value, target),
        TypeRefIr::Option { inner } => ty_references_name(inner, target),
        _ => false,
    }
}
