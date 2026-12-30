use std::collections::BTreeMap;
use std::fmt::Write as _;

use vivarium_schema::{
    DefaultValueIr, EnumIr, EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr,
    TypeRefIr, UnionIr,
};

use crate::naming::{py_string_literal, python_ident, to_pascal_case, GeneratedFile};
use crate::CodegenError;

const ERRORS_PY: &str = include_str!("../templates/python/_errors.py");
const SHM_PY: &str = include_str!("../templates/python/_shm.py");
const RUNTIME_PY: &str = include_str!("../templates/python/_runtime.py");

/// Generates a complete, zero-PyPI-dependency Python 3.11+ guest SDK package.
pub fn generate_python_sdk(ir: &SchemaIr) -> Result<Vec<GeneratedFile>, CodegenError> {
    let pkg = &ir.package_name;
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
        let _ = writeln!(out, "        return cls(message, {decoder}, data)");
    }

    out
}

fn emit_enum(out: &mut String, e: &EnumIr) {
    let _ = writeln!(out);
    let _ = writeln!(out, "class {}(IntEnum):", e.name);
    if let Some(doc) = &e.summary {
        emit_docstring(out, doc, "    ");
    }
    if e.members.is_empty() {
        let _ = writeln!(out, "    pass");
        return;
    }
    for m in &e.members {
        let _ = writeln!(out, "    {} = {}", m.name, m.value);
    }
}

fn emit_struct(out: &mut String, s: &StructIr) {
    let _ = writeln!(out);
    let _ = writeln!(out, "@dataclass(slots=True)");
    let _ = writeln!(out, "class {}:", s.name);
    if let Some(doc) = &s.summary {
        emit_docstring(out, doc, "    ");
    }
    if s.fields.is_empty() {
        let _ = writeln!(out, "    pass");
    } else {
        // Order required fields before defaulted fields to satisfy Python @dataclass rules.
        let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
            s.fields.iter().partition(|f| f.default.is_none());
        for f in req.into_iter().chain(opt) {
            let py_name = python_ident(&f.name);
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
    let _ = writeln!(out, "        return {{");
    for f in &s.fields {
        let py_name = python_ident(&f.name);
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
    let _ = writeln!(out, "        return cls(");
    for f in &s.fields {
        let py_name = python_ident(&f.name);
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

fn emit_union(out: &mut String, u: &UnionIr) {
    let mut variant_class_names = Vec::new();
    for v in &u.variants {
        let cls_name = format!("{}{}", u.name, v.name);
        variant_class_names.push(cls_name.clone());
        let _ = writeln!(out);
        let _ = writeln!(out, "@dataclass(slots=True)");
        let _ = writeln!(out, "class {cls_name}:");
        if let Some(doc) = &v.summary {
            emit_docstring(out, doc, "    ");
        }
        let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
            v.fields.iter().partition(|f| f.default.is_none());
        for f in req.into_iter().chain(opt) {
            let py_name = python_ident(&f.name);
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
        let _ = writeln!(out, "        return {{");
        let _ = writeln!(out, "            \"kind\": {tag_lit},");
        for f in &v.fields {
            let py_name = python_ident(&f.name);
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
        let _ = writeln!(out, "        return cls(");
        for f in &v.fields {
            let py_name = python_ident(&f.name);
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
    let _ = writeln!(out, "    return value.to_wire()");
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "def {}_from_wire(raw: dict[str, Any]) -> {}:",
        u.name, u.name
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

fn emit_init_py(ir: &SchemaIr) -> String {
    let mut out = String::new();
    let _ = writeln!(
        out,
        "\"\"\"Auto-generated Vivarium v2 Python guest SDK for `{}`.\"\"\"",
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

    // Sync namespace classes
    for (ns, methods) in &ns_methods {
        let cls = format!("{}Namespace", to_pascal_case(ns));
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class {cls}:");
        if let Some(doc) = ir.namespace_docs.get(ns) {
            emit_docstring(&mut out, doc, "    ");
        }
        let _ = writeln!(out, "    def __init__(self, conn: RpcConnection) -> None:");
        let _ = writeln!(out, "        self._conn = conn");
        for m in methods {
            let _ = writeln!(out);
            emit_method_py(&mut out, m, false);
        }
    }

    // Async namespace classes
    for (ns, methods) in &ns_methods {
        let cls = format!("Async{}Namespace", to_pascal_case(ns));
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class {cls}:");
        if let Some(doc) = ir.namespace_docs.get(ns) {
            emit_docstring(&mut out, doc, "    ");
        }
        let _ = writeln!(out, "    def __init__(self, conn: RpcConnection) -> None:");
        let _ = writeln!(out, "        self._conn = conn");
        for m in methods {
            let _ = writeln!(out);
            emit_method_py(&mut out, m, true);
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
        let attr = python_ident(ns);
        let cls = format!("{}Namespace", to_pascal_case(ns));
        let _ = writeln!(out, "        self.{attr} = {cls}(conn)");
    }
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "    def transaction(self, label: str = \"\", *, interactive: bool = False) -> TransactionContext:\n\
         \x20       return TransactionContext(self._conn, label, interactive=interactive)\n\n\
         \x20   def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:\n\
         \x20       return self._conn.alloc_blob(byte_length, read_only=read_only)\n\n\
         \x20   def alloc_tensor(self, shape: list[int] | tuple[int, ...], dtype: str = \"f32\", *, read_only: bool = False) -> SharedTensor:\n\
         \x20       return self._conn.alloc_tensor(shape, dtype, read_only=read_only)\n\n\
         \x20   def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:\n\
         \x20       return self._conn.open_blob(ref, release=release)\n\n\
         \x20   def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:\n\
         \x20       return self._conn.open_tensor(ref, release=release)\n\n\
         \x20   def release_shm(self, lease_id: str) -> bool:\n\
         \x20       return self._conn.release_shm(lease_id)\n\n\
         \x20   def add_event_listener(self, callback: EventCallback) -> None:\n\
         \x20       self._conn.add_event_listener(callback)\n\n\
         \x20   def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:\n\
         \x20       return self._conn.poll_event(timeout=timeout)\n\n\
         \x20   def ping(self) -> dict[str, Any]:\n\
         \x20       return dict(self._conn.call_raw(\"rpc.ping\", {{}}))\n\n\
         \x20   def schema(self) -> dict[str, Any]:\n\
         \x20       return dict(self._conn.call_raw(\"rpc.schema\", {{}}))\n\n\
         \x20   def close(self) -> None:\n\
         \x20       self._conn.close()\n\n\
         \x20   def __enter__(self) -> Self:\n\
         \x20       return self\n\n\
         \x20   def __exit__(self, *_exc: object) -> None:\n\
         \x20       self.close()"
    );
    for m in &top_methods {
        let _ = writeln!(out);
        emit_method_py(&mut out, m, false);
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
        let attr = python_ident(ns);
        let cls = format!("Async{}Namespace", to_pascal_case(ns));
        let _ = writeln!(out, "        self.{attr} = {cls}(conn)");
    }
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "    def transaction(self, label: str = \"\", *, interactive: bool = False) -> AsyncTransactionContext:\n\
         \x20       return AsyncTransactionContext(self._conn, label, interactive=interactive)\n\n\
         \x20   async def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:\n\
         \x20       return await asyncio.to_thread(self._conn.alloc_blob, byte_length, read_only=read_only)\n\n\
         \x20   async def alloc_tensor(self, shape: list[int] | tuple[int, ...], dtype: str = \"f32\", *, read_only: bool = False) -> SharedTensor:\n\
         \x20       return await asyncio.to_thread(self._conn.alloc_tensor, shape, dtype, read_only=read_only)\n\n\
         \x20   def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:\n\
         \x20       return self._conn.open_blob(ref, release=release)\n\n\
         \x20   def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:\n\
         \x20       return self._conn.open_tensor(ref, release=release)\n\n\
         \x20   async def release_shm(self, lease_id: str) -> bool:\n\
         \x20       return await asyncio.to_thread(self._conn.release_shm, lease_id)\n\n\
         \x20   def add_event_listener(self, callback: EventCallback) -> None:\n\
         \x20       self._conn.add_event_listener(callback)\n\n\
         \x20   async def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:\n\
         \x20       return await asyncio.to_thread(self._conn.poll_event, timeout)\n\n\
         \x20   async def ping(self) -> dict[str, Any]:\n\
         \x20       return dict(await asyncio.to_thread(self._conn.call_raw, \"rpc.ping\", {{}}))\n\n\
         \x20   async def schema(self) -> dict[str, Any]:\n\
         \x20       return dict(await asyncio.to_thread(self._conn.call_raw, \"rpc.schema\", {{}}))\n\n\
         \x20   async def close(self) -> None:\n\
         \x20       await asyncio.to_thread(self._conn.close)\n\n\
         \x20   async def __aenter__(self) -> Self:\n\
         \x20       return self\n\n\
         \x20   async def __aexit__(self, *_exc: object) -> None:\n\
         \x20       await self.close()"
    );
    for m in &top_methods {
        let _ = writeln!(out);
        emit_method_py(&mut out, m, true);
    }

    // Event topic constants
    if !ir.events.is_empty() {
        let _ = writeln!(out);
        let _ = writeln!(out);
        let _ = writeln!(out, "class Events:");
        for ev in &ir.events {
            let const_name = event_const_name(ev);
            let _ = writeln!(out, "    {const_name} = {}", py_string_literal(&ev.topic));
        }
    }

    // connect / connect_async
    let _ = writeln!(out);
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "def connect(*, endpoint: str | None = None, token: str | None = None) -> Client:\n\
         \x20   \"\"\"Connects synchronously via env vars or live session discovery.\"\"\"\n\
         \x20   ep, tok = resolve_connection(ENV_PREFIX, APP_FOLDER, PACKAGE_NAME, endpoint=endpoint, token=token)\n\
         \x20   return Client(RpcConnection(ep, tok, PACKAGE_NAME))\n\n\n\
         async def connect_async(*, endpoint: str | None = None, token: str | None = None) -> AsyncClient:\n\
         \x20   \"\"\"Connects asynchronously (`asyncio`) via env vars or live session discovery.\"\"\"\n\
         \x20   ep, tok = resolve_connection(ENV_PREFIX, APP_FOLDER, PACKAGE_NAME, endpoint=endpoint, token=token)\n\
         \x20   conn = await asyncio.to_thread(RpcConnection, ep, tok, PACKAGE_NAME)\n\
         \x20   return AsyncClient(conn)\n\n\n\
         def list_sessions() -> list[dict[str, Any]]:\n\
         \x20   return discover_sessions(APP_FOLDER, PACKAGE_NAME)"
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

fn emit_init_pyi(ir: &SchemaIr) -> String {
    let mut out = String::new();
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
    for (ns, methods) in &ns_methods {
        let cls = format!("{}Namespace", to_pascal_case(ns));
        let _ = writeln!(out, "\nclass {cls}:");
        for m in methods {
            emit_method_stub(&mut out, m, false);
        }
        let acls = format!("Async{}Namespace", to_pascal_case(ns));
        let _ = writeln!(out, "\nclass {acls}:");
        for m in methods {
            emit_method_stub(&mut out, m, true);
        }
    }

    let _ = writeln!(out, "\nclass Client:");
    for ns in ns_methods.keys() {
        let _ = writeln!(
            out,
            "    {}: {}Namespace",
            python_ident(ns),
            to_pascal_case(ns)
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
         \x20   def add_event_listener(self, callback: EventCallback) -> None: ...\n\
         \x20   def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None: ...\n\
         \x20   def ping(self) -> dict[str, Any]: ...\n\
         \x20   def schema(self) -> dict[str, Any]: ...\n\
         \x20   def close(self) -> None: ...\n\
         \x20   def __enter__(self) -> Self: ...\n\
         \x20   def __exit__(self, *exc: object) -> None: ..."
    );
    for m in &top_methods {
        emit_method_stub(&mut out, m, false);
    }

    let _ = writeln!(out, "\nclass AsyncClient:");
    for ns in ns_methods.keys() {
        let _ = writeln!(
            out,
            "    {}: Async{}Namespace",
            python_ident(ns),
            to_pascal_case(ns)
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
         \x20   def add_event_listener(self, callback: EventCallback) -> None: ...\n\
         \x20   async def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None: ...\n\
         \x20   async def ping(self) -> dict[str, Any]: ...\n\
         \x20   async def schema(self) -> dict[str, Any]: ...\n\
         \x20   async def close(self) -> None: ...\n\
         \x20   async def __aenter__(self) -> Self: ...\n\
         \x20   async def __aexit__(self, *exc: object) -> None: ..."
    );
    for m in &top_methods {
        emit_method_stub(&mut out, m, true);
    }
    if !ir.events.is_empty() {
        let _ = writeln!(out, "\nclass Events:");
        for ev in &ir.events {
            let _ = writeln!(out, "    {}: str", event_const_name(ev));
        }
    }
    let _ = writeln!(
        out,
        "\ndef connect(*, endpoint: str | None = None, token: str | None = None) -> Client: ...\n\
         async def connect_async(*, endpoint: str | None = None, token: str | None = None) -> AsyncClient: ...\n\
         def list_sessions() -> list[dict[str, Any]]: ..."
    );
    out
}

fn emit_method_py(out: &mut String, m: &MethodIr, is_async: bool) {
    let fn_name = python_ident(&m.name);
    let ret_ty = m
        .return_type
        .as_ref()
        .map_or_else(|| "None".to_string(), py_type);
    let prefix = if is_async { "async def" } else { "def" };
    let mut sig_parts = vec!["self".to_string()];
    let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
        m.params.iter().partition(|p| p.default.is_none());
    for p in req.into_iter().chain(opt) {
        let pname = python_ident(&p.name);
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
    if let Some(doc) = &m.summary {
        emit_docstring(out, doc, "        ");
    }
    for p in &m.params {
        if matches!(p.default, Some(DefaultValueIr::EmptyList)) {
            let pname = python_ident(&p.name);
            let _ = writeln!(out, "        if {pname} is None:");
            let _ = writeln!(out, "            {pname} = []");
        }
    }
    let _ = writeln!(out, "        params: dict[str, Any] = {{");
    for p in &m.params {
        let pname = python_ident(&p.name);
        let wkey = py_string_literal(&p.name);
        let enc = encode_wire_expr(&p.ty, &pname);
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
            "        raw = await asyncio.to_thread(\n\
             \x20           lambda: self._conn.{invoker}(\n\
             \x20               {wire_lit}, params, timeout=timeout, on_progress=on_progress, error_decoder={err_dec}\n\
             \x20           )\n\
             \x20       )"
        );
    } else {
        let _ = writeln!(
            out,
            "        raw = self._conn.{invoker}({wire_lit}, params, timeout=timeout, on_progress=on_progress, error_decoder={err_dec})"
        );
    }
    match &m.return_type {
        None => {
            let _ = writeln!(out, "        return None");
        }
        Some(ty) => {
            if m.kind == MethodKindIr::Command {
                let _ = writeln!(out, "        if raw is None:");
                let _ = writeln!(out, "            return cast(Any, None)");
            }
            let _ = writeln!(out, "        return {}", decode_wire_expr(ty, "raw"));
        }
    }
}

fn emit_method_stub(out: &mut String, m: &MethodIr, is_async: bool) {
    let fn_name = python_ident(&m.name);
    let ret_ty = m
        .return_type
        .as_ref()
        .map_or_else(|| "None".to_string(), py_type);
    let prefix = if is_async { "async def" } else { "def" };
    let mut sig_parts = vec!["self".to_string()];
    let (req, opt): (Vec<&FieldIr>, Vec<&FieldIr>) =
        m.params.iter().partition(|p| p.default.is_none());
    for p in req.into_iter().chain(opt) {
        let pname = python_ident(&p.name);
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

fn py_default_expr(def: &DefaultValueIr) -> String {
    match def {
        DefaultValueIr::EmptyList => "field(default_factory=list)".to_string(),
        other => py_default_value_expr(other),
    }
}

fn py_default_value_expr(def: &DefaultValueIr) -> String {
    match def {
        DefaultValueIr::Bool(true) => "True".to_string(),
        DefaultValueIr::Bool(false) => "False".to_string(),
        DefaultValueIr::Int(v) => v.to_string(),
        DefaultValueIr::Float(v) => {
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

fn event_const_name(ev: &EventIr) -> String {
    ev.topic.replace('.', "_").to_ascii_uppercase()
}

fn ty_uses_bytes(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::Bytes => true,
        TypeRefIr::List { element } => ty_uses_bytes(element),
        TypeRefIr::Map { value } => ty_uses_bytes(value),
        TypeRefIr::Option { inner } => ty_uses_bytes(inner),
        _ => false,
    }
}

fn ty_uses_blob(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::BlobRef => true,
        TypeRefIr::List { element } => ty_uses_blob(element),
        TypeRefIr::Map { value } => ty_uses_blob(value),
        TypeRefIr::Option { inner } => ty_uses_blob(inner),
        _ => false,
    }
}

fn ty_uses_tensor(ty: &TypeRefIr) -> bool {
    match ty {
        TypeRefIr::TensorRef => true,
        TypeRefIr::List { element } => ty_uses_tensor(element),
        TypeRefIr::Map { value } => ty_uses_tensor(value),
        TypeRefIr::Option { inner } => ty_uses_tensor(inner),
        _ => false,
    }
}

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
